// ---------------------------------------------------------------------------
// audiovar.c - which clips answer to a name, and the memory that makes asking
// cheap. Split out of audio.c so the host tests can run it against the fake
// filesystem (it touches nothing but stdio, dirent and stat).
//
// Why the memory exists (Ben, 9 Dec 2026: "when I tap, it takes 3 seconds for
// the device to respond"). Every clip in a sentence asked audio_variants(),
// and audio_variants() read the clip's whole directory - Santa's set/1 holds
// 77 files, and on this LittleFS listing it costs a third of a second or more.
// cd_logical() asks once to choose the folder and audio_pick_variant() asks
// again to draw, so a five-clip countdown spent ~2.3 s just listing folders.
//
// So a folder's audio stems are kept after the first read, in a few small
// entries with a fixed byte budget. They are trusted only while the storage
// GENERATION they were read under is current, and every code path that writes
// to storage calls audio_fs_changed() afterwards to move it on (see the list
// in audio.h). Two nets under that, so a write path that forgets degrades to
// the old behaviour rather than to silence:
//   - a drawn variant that does not resolve on disk drops its folder and the
//     draw is made again from a fresh read (audio_pick_variant);
//   - a clip that cannot be opened at play time drops its folder
//     (audio_forget_dir, from the player), so the next tap reads it fresh.
// ---------------------------------------------------------------------------
#include "audio.h"
#include "countdown.h"          // CD_PATH_MAX

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/stat.h>
#include <dirent.h>
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define PATH_MAX_LEN CD_PATH_MAX

// ---------------------------------------------------------------------------
// Extension in a stored path is a logical name, not a promise. The build script
// decides per folder whether a clip ships as WAV or MP3, and bands enrolled
// months ago have "/spiffs/chime.wav" sitting in NVS. Resolving here means
// re-encoding the media never invalidates a saved path.
// ---------------------------------------------------------------------------
bool audio_resolve(const char *path, char *out, size_t out_sz)
{
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 0) {
        if (out && out_sz) { strncpy(out, path, out_sz - 1); out[out_sz - 1] = '\0'; }
        return true;
    }
    const char *dot = strrchr(path, '.');
    if (!dot || strchr(dot, '/')) return false;          // no extension to swap
    const char *alt = (strcasecmp(dot, ".wav") == 0) ? ".mp3"
                    : (strcasecmp(dot, ".mp3") == 0) ? ".wav" : NULL;
    if (!alt) return false;

    char cand[PATH_MAX_LEN];
    size_t stem = (size_t)(dot - path);
    if (stem + 5 > sizeof(cand)) return false;
    memcpy(cand, path, stem);
    strcpy(cand + stem, alt);
    if (stat(cand, &st) != 0 || st.st_size <= 0) return false;
    if (out && out_sz) { strncpy(out, cand, out_sz - 1); out[out_sz - 1] = '\0'; }
    return true;
}

// --- variant selection ------------------------------------------------------
// Split a logical path into its directory and its base name (extension removed,
// "-N" suffix KEPT - see the header for why pinning depends on that).
static void split_logical(const char *logical, char *dir, size_t dir_sz,
                          char *base, size_t base_sz)
{
    const char *slash = strrchr(logical, '/');
    if (slash) {
        size_t n = (size_t)(slash - logical);
        if (n >= dir_sz) n = dir_sz - 1;
        memcpy(dir, logical, n);
        dir[n] = '\0';
        if (dir[0] == '\0') strncpy(dir, "/", dir_sz);   // file at the root
        snprintf(base, base_sz, "%s", slash + 1);
    } else {
        snprintf(dir, dir_sz, ".");
        snprintf(base, base_sz, "%s", logical);
    }
    char *dot = strrchr(base, '.');
    if (dot) *dot = '\0';
}

// Does `name` (already extension-stripped) belong to the family `base`?
// Returns the variant number, or -1 for no.
static int variant_of(const char *name, const char *base)
{
    size_t bl = strlen(base);
    if (strcmp(name, base) == 0) return 0;                  // the bare name
    if (strncmp(name, base, bl) != 0 || name[bl] != '-') return -1;

    const char *num = name + bl + 1;
    if (!*num) return -1;
    for (const char *c = num; *c; c++)
        if (*c < '0' || *c > '9') return -1;                // "be-our-guest": not digits
    long v = strtol(num, NULL, 10);
    return (v >= 0 && v < AUDIO_VARIANT_MAX) ? (int)v : -1;
}

// A directory entry's audio stem: the name cut to 63 characters, which must
// end in .wav or .mp3 (any case), with that extension removed. False for
// anything that is not audio. The same rule the uncached read always used.
static bool audio_stem(const char *d_name, char stem[64])
{
    snprintf(stem, 64, "%.63s", d_name);
    char *dot = strrchr(stem, '.');
    if (!dot) return false;                                  // audio always has one
    if (strcasecmp(dot, ".wav") != 0 && strcasecmp(dot, ".mp3") != 0) return false;
    *dot = '\0';
    return true;
}

// --- the folder memory --------------------------------------------------------
typedef struct {
    char    *dir;         // NULL: free entry
    char    *stems;       // NUL-separated audio stems; NULL when the folder is empty or absent
    size_t   len;         // bytes in `stems`
    size_t   bytes;       // what this entry holds on the heap, dir included
    uint32_t gen;         // storage generation it was read under
    uint32_t used;        // LRU clock
} vc_ent_t;

static vc_ent_t           s_ent[AUDIO_VC_SLOTS];
static size_t             s_bytes;
static uint32_t           s_gen = 1;
static uint32_t           s_clock;
static audio_vc_stats_t   s_stats;
static bool               s_enabled = true;
static SemaphoreHandle_t  s_lock;

static void lock(void)
{
    // Created on first use, before any task can race it: the first lookups run
    // from app_main's start-up, long before the web server or the tap path.
    if (!s_lock) s_lock = xSemaphoreCreateRecursiveMutex();
    if (s_lock) xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
}
static void unlock(void)
{
    if (s_lock) xSemaphoreGiveRecursive(s_lock);
}

static void ent_free(vc_ent_t *e)
{
    if (!e->dir) return;
    s_bytes -= e->bytes;
    free(e->dir);
    free(e->stems);
    memset(e, 0, sizeof(*e));
}

static vc_ent_t *ent_find(const char *dir)
{
    for (int i = 0; i < AUDIO_VC_SLOTS; i++) {
        vc_ent_t *e = &s_ent[i];
        if (!e->dir) continue;
        if (e->gen != s_gen) { ent_free(e); continue; }      // read before a write: gone
        if (strcmp(e->dir, dir) == 0) return e;
    }
    return NULL;
}

// Make room for `need` bytes and return a free entry, evicting the least
// recently used. NULL if `need` could never fit.
static vc_ent_t *ent_room(size_t need)
{
    if (need > AUDIO_VC_ENTRY_MAX || need > AUDIO_VC_BUDGET) return NULL;
    for (;;) {
        vc_ent_t *free_e = NULL, *lru = NULL;
        for (int i = 0; i < AUDIO_VC_SLOTS; i++) {
            vc_ent_t *e = &s_ent[i];
            if (!e->dir) { if (!free_e) free_e = e; continue; }
            if (!lru || e->used < lru->used) lru = e;
        }
        if (free_e && s_bytes + need <= AUDIO_VC_BUDGET) return free_e;
        if (!lru) return NULL;
        ent_free(lru);
        s_stats.evictions++;
    }
}

// Read `dir` from storage. Writes the stems into a fresh heap buffer
// (*stems, *len), or leaves *stems NULL for an empty or absent folder.
// Returns false only when the listing did not fit and must not be kept; the
// bitmap for `base` is always filled from the read itself.
static bool dir_read(const char *dir, const char *base, uint32_t *seen,
                     char **stems, size_t *len)
{
    *stems = NULL; *len = 0; *seen = 0;
    s_stats.reads++;

    DIR *d = opendir(dir);
    if (!d) return true;                                     // absent: remembered as empty

    size_t cap = 0;
    bool keep = true;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char stem[64];
        if (!audio_stem(e->d_name, stem)) continue;

        int v = variant_of(stem, base);
        if (v >= 0) *seen |= (1u << v);

        if (!keep) continue;
        size_t n = strlen(stem) + 1;
        if (*len + n > AUDIO_VC_ENTRY_MAX) { keep = false; continue; }
        if (*len + n > cap) {
            size_t ncap = cap ? cap * 2 : 256;
            while (ncap < *len + n) ncap *= 2;
            if (ncap > AUDIO_VC_ENTRY_MAX) ncap = AUDIO_VC_ENTRY_MAX;
            char *nb = realloc(*stems, ncap);
            if (!nb) { keep = false; continue; }
            *stems = nb; cap = ncap;
        }
        memcpy(*stems + *len, stem, n);
        *len += n;
    }
    closedir(d);

    if (!keep) { free(*stems); *stems = NULL; *len = 0; return false; }
    if (*stems && cap > *len) {                              // hand back the slack
        char *nb = realloc(*stems, *len);
        if (nb) *stems = nb;
    }
    return true;
}

static uint32_t stems_match(const char *stems, size_t len, const char *base)
{
    uint32_t seen = 0;
    for (size_t off = 0; off < len; off += strlen(stems + off) + 1) {
        int v = variant_of(stems + off, base);
        if (v >= 0) seen |= (1u << v);
    }
    return seen;
}

// The variants of `base` in `dir`, as a bitmap - from memory when it is
// current, from storage otherwise (and then remembered).
static uint32_t dir_variants(const char *dir, const char *base)
{
    lock();
    uint32_t seen = 0;

    vc_ent_t *e = s_enabled ? ent_find(dir) : NULL;
    if (e) {
        e->used = ++s_clock;
        s_stats.hits++;
        seen = stems_match(e->stems, e->len, base);
        unlock();
        return seen;
    }

    char *stems; size_t len;
    bool keepable = dir_read(dir, base, &seen, &stems, &len);
    if (!s_enabled || !keepable) { free(stems); unlock(); return seen; }

    size_t dlen = strlen(dir) + 1;
    vc_ent_t *slot = ent_room(len + dlen);
    char *dcopy = slot ? malloc(dlen) : NULL;
    if (!slot || !dcopy) { free(dcopy); free(stems); s_stats.too_big++; unlock(); return seen; }

    memcpy(dcopy, dir, dlen);
    slot->dir   = dcopy;
    slot->stems = stems;
    slot->len   = len;
    slot->bytes = len + dlen;
    slot->gen   = s_gen;
    slot->used  = ++s_clock;
    s_bytes    += slot->bytes;
    unlock();
    return seen;
}

void audio_fs_changed(void)
{
    lock();
    s_gen++;
    if (s_gen == 0) s_gen = 1;
    // Freed now rather than lazily, so the heap a sync is about to want is back.
    for (int i = 0; i < AUDIO_VC_SLOTS; i++) ent_free(&s_ent[i]);
    s_stats.invalidations++;
    unlock();
}

void audio_forget_dir(const char *path_or_dir)
{
    if (!path_or_dir) return;
    char dir[PATH_MAX_LEN], base[PATH_MAX_LEN];
    split_logical(path_or_dir, dir, sizeof(dir), base, sizeof(base));
    lock();
    for (int i = 0; i < AUDIO_VC_SLOTS; i++) {
        vc_ent_t *e = &s_ent[i];
        // Both spellings: a file path's folder, or a folder given as itself.
        if (e->dir && (strcmp(e->dir, dir) == 0 || strcmp(e->dir, path_or_dir) == 0)) {
            ent_free(e);
            s_stats.forgets++;
        }
    }
    unlock();
}

void audio_vc_enable(bool on)
{
    lock();
    s_enabled = on;
    if (!on) for (int i = 0; i < AUDIO_VC_SLOTS; i++) ent_free(&s_ent[i]);
    unlock();
}

void audio_vc_stats(audio_vc_stats_t *out)
{
    if (!out) return;
    lock();
    *out = s_stats;
    out->bytes = s_bytes;
    out->entries = 0;
    for (int i = 0; i < AUDIO_VC_SLOTS; i++) if (s_ent[i].dir && s_ent[i].gen == s_gen) out->entries++;
    out->generation = s_gen;
    unlock();
}

void audio_vc_reset_stats(void)
{
    lock();
    memset(&s_stats, 0, sizeof(s_stats));
    unlock();
}

// --- the public calls ---------------------------------------------------------
static int bitmap_list(uint32_t seen, uint8_t *out, int max)
{
    // Ascending, so variant numbers stay stable identities: countdown persists
    // "the clip I used last" as this number, and it has to keep meaning the
    // same clip across a pack that adds or retires others.
    int n = 0;
    for (int v = 0; v < AUDIO_VARIANT_MAX && n < max; v++)
        if (seen & (1u << v)) out[n++] = (uint8_t)v;
    return n;
}

int audio_variants(const char *logical, uint8_t *out, int max)
{
    if (!logical || !logical[0] || !out || max <= 0) return 0;

    char dir[PATH_MAX_LEN], base[PATH_MAX_LEN];
    split_logical(logical, dir, sizeof(dir), base, sizeof(base));
    return bitmap_list(dir_variants(dir, base), out, max);
}

bool audio_variant_path(const char *logical, uint8_t variant, char *out, size_t out_sz)
{
    if (!logical || !out || !out_sz) return false;

    char dir[PATH_MAX_LEN], base[PATH_MAX_LEN];
    // Sized so the compiler can PROVE no truncation: dir + '/' + base +
    // "-NN.wav" can't reach this even at both buffers' worst case. It only
    // has to survive as far as audio_resolve, which does its own bounds check.
    char want[PATH_MAX_LEN * 3];
    split_logical(logical, dir, sizeof(dir), base, sizeof(base));

    if (variant == 0) snprintf(want, sizeof(want), "%s/%s.wav", dir, base);
    else              snprintf(want, sizeof(want), "%s/%s-%u.wav", dir, base, (unsigned)variant);

    return audio_resolve(want, out, out_sz);   // .wav here is logical; may land on .mp3
}

static int pick_once(const char *logical, uint8_t avoid, char *out, size_t out_sz, bool *stale)
{
    uint8_t v[AUDIO_VARIANT_MAX];
    int n = audio_variants(logical, v, AUDIO_VARIANT_MAX);
    if (n <= 0) return -1;

    // Draw from n-1 and step past the avoided one, rather than re-rolling.
    // Re-rolling can spin on a family of two; stepping without the draw
    // adjustment would make the clip after it twice as likely. This stays
    // uniform over what's allowed.
    int idx;
    int avoid_idx = -1;
    for (int i = 0; i < n; i++) if (v[i] == avoid) { avoid_idx = i; break; }

    if (n > 1 && avoid_idx >= 0) {
        idx = (int)(esp_random() % (uint32_t)(n - 1));
        if (idx >= avoid_idx) idx++;
    } else {
        idx = (int)(esp_random() % (uint32_t)n);
    }

    if (!audio_variant_path(logical, v[idx], out, out_sz)) { *stale = true; return -1; }
    return v[idx];
}

int audio_pick_variant(const char *logical, uint8_t avoid, char *out, size_t out_sz)
{
    bool stale = false;
    int got = pick_once(logical, avoid, out, out_sz, &stale);
    if (got >= 0 || !stale) return got;

    // The folder's memory named a clip that is not there: a write path that did
    // not call audio_fs_changed(). Forget the folder and draw again from a fresh
    // read - which is exactly what every draw did before there was a memory.
    lock(); s_stats.stale++; unlock();
    audio_forget_dir(logical);
    stale = false;
    return pick_once(logical, avoid, out, out_sz, &stale);
}
