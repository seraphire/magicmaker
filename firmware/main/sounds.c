#include "sounds.h"
#include "media.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_random.h"
#include "audio.h"
#include "config.h"      // THEME_ID_LEN
#include "countdown.h"   // countdown_audio_set - cues layer over the active theme
#include "cJSON.h"       // pak/<n>/anim.json
#include <limits.h>
#include "esp_timer.h"
#include "occasions.h"   // which windows are open
#include "cuepack.h"     // the packs they name, winner first

static const char *TAG = "sounds";

#define SOUND_DIR   "/spiffs/"
#define GROUP_MAX   32        // assignable groups. 24 before core and theme cues
                              // merged into one table, then 48 for headroom; 32 on
                              // 15 Sep 2026 (RAM audit) - the largest pack has 13
                              // cue ids and magic2 lists 14, and renditions and
                              // occasion packs re-dress existing groups rather
                              // than adding them. Overflow is logged and skipped.

// One assignable action. A GROUP, not a file: "chime" covers chime.wav plus any
// chime-1, chime-2 ... beside it, and a tap picks between them.
// Where a cue was found. Higher wins, and the winner replaces rather than
// unions: a theme's `chime` is a RENDITION of chime, not a second one to draw
// from at random (#57).
#define LAYER_CORE  0         // /spiffs/ and /spiffs/cues/
#define LAYER_THEME 1         // the active set's cues/
#define LAYER_OCCASION 2      // a calendar-linked cue pack, while its window is
                              // open (cuepack.h). Above the theme: a theme follows
                              // whichever occasion last spoke, the date does not.
                              // Below my/: see `mine`.

typedef struct {
    char      id[24];         // stable storage key, from the filename stem
    // No label: it is a pure function of the id (KNOWN[], else derive_label)
    // and only a web page asks for it, so sound_label() builds it on demand.
    // Logical base path - need not exist as a file. CD_PATH_MAX because a
    // themed cue is far longer than a core one: the deployed shape is
    // "/spiffs/pak/<n>/set/<m>/cue/<id>.wav", and the old 48 truncated it
    // silently into a path that resolved to nothing. A tap then fell back and
    // sounded fine, which is exactly the kind of "wrong but plausible" this
    // project keeps having to hunt. countdown.h carries the arithmetic, derived
    // from media.h so the layout is described in one place - the example here
    // used to say "/spiffs/cd/sets/<theme>/cues/", which was a third spelling
    // of a directory that no longer exists.
    char      path[CD_PATH_MAX];
    anim_id_t anim;           // default at enrollment; the band stores its own
    uint32_t  rgb;            // paired colour, from the owning pack's
                               // anim.json; 0 = none decorated (see sound_rgb)
    uint8_t   variants;       // how many clips are actually behind it
    uint8_t   layer;          // LAYER_* it was found in
    // Somebody recorded this id on the device (my/cue, my/set/<m>/cue). An open
    // occasion pack does not replace it: a personal recording wins, and anybody
    // who wants Halloween's instead removes or renames theirs (Ben, 14 Sep 2026).
    bool      mine;
    bool      occasion;       // re-costumed by an open occasion pack
} group_t;

static group_t s_g[GROUP_MAX];
static int     s_n = 0;

// The pool: clips from open occasion packs whose names match no known cue. The
// random action draws from these as well as the groups; nothing is assigned to
// one, so nothing is left bound to it when the window closes.
// Stored as (pack, id) rather than a path: static RAM is heap this device does
// not get back, and 24 full paths cost ~2 KB that the install record's parse
// was already short of (magic2, 15 Sep 2026). The path is built on demand.
#define POOL_MAX 24
typedef struct { int16_t pack; char id[24]; } pool_t;
static pool_t s_pool[POOL_MAX];
static int    s_pool_n = 0;

#define OCC_ORDER_MAX (CUEPACK_MAX * 2)
#define OCC_LIST_LEN  (OCC_ORDER_MAX * CUEPACK_SLUG_MAX)
static char s_occ_named[OCC_LIST_LEN] = "";   // what the open windows name (poll compares this)
static char s_occ_packs[OCC_LIST_LEN] = "";   // what was installed and layered

// Names worth keeping when derivation would do worse. Everything else gets a
// label from its filename, which is why "be-our-guest" needs no entry here.
static const struct { const char *id; const char *label; anim_id_t anim; } KNOWN[] = {
    { "startours",    "Star Tours",              ANIM_RAINBOW    },  // not "Startours"
    { "walt-welcome", "Walt's Welcome",          ANIM_WELCOME    },  // apostrophe
    { "operational",  "All Systems Operational", ANIM_CELEBRATE  },
    { "foolish",      "Foolish Mortals",         ANIM_ENCHANTED  },
    { "excellent",    "Excellent!",              ANIM_FIREWORKS  },
    { "beourguest",   "Be Our Guest",            ANIM_BEOURGUEST },  // legacy id
    { "be-our-guest", "Be Our Guest",            ANIM_BEOURGUEST },
    { "hello",        "Hello World",             ANIM_WELCOME    },
    { "chime",        "Chime",                   ANIM_CELEBRATE  },
};
#define KNOWN_N ((int)(sizeof(KNOWN) / sizeof(KNOWN[0])))

// --- small helpers ----------------------------------------------------------
// "/spiffs/chime-2.wav" -> "chime". Drops the directory, the extension, and a
// trailing "-<digits>" so a variant answers as its group. Without that last
// step a pinned variant would match nothing and silently lose its animation.
static void base_id(const char *path, char *out, size_t sz)
{
    const char *s = strrchr(path, '/');
    s = s ? s + 1 : path;

    size_t n = strlen(s);
    const char *dot = strrchr(s, '.');
    if (dot && dot > s) n = (size_t)(dot - s);

    // Peel a trailing "-<digits>", but only if something is left in front of it
    // ("mile-1" is a variant of "mile"; "-3" alone is not a name).
    size_t k = n;
    while (k > 0 && isdigit((unsigned char)s[k - 1])) k--;
    if (k > 1 && k < n && s[k - 1] == '-') n = k - 1;

    if (n >= sz) n = sz - 1;
    memcpy(out, s, n);
    out[n] = '\0';
}

// "be-our-guest" -> "Be Our Guest". Good enough that only oddities need KNOWN.
static void derive_label(const char *id, char *out, size_t sz)
{
    size_t o = 0;
    bool start = true;
    for (const char *p = id; *p && o < sz - 1; p++) {
        char c = *p;
        if (c == '-' || c == '_') { out[o++] = ' '; start = true; continue; }
        out[o++] = start ? (char)toupper((unsigned char)c) : c;
        start = false;
    }
    out[o] = '\0';
}

// The friendly name for an id: KNOWN[]'s, else derived from the id.
static void label_for(const char *id, char *out, size_t sz)
{
    for (int k = 0; k < KNOWN_N; k++)
        if (strcmp(KNOWN[k].id, id) == 0) { snprintf(out, sz, "%s", KNOWN[k].label); return; }
    derive_label(id, out, sz);
}

static int find_group(const char *id)
{
    for (int i = 0; i < s_n; i++) if (strcmp(s_g[i].id, id) == 0) return i;
    return -1;
}

// --- discovery --------------------------------------------------------------
// Scan one directory into the table. `layer` decides what happens on a clash:
// a higher layer REPLACES the group's path and variant count rather than adding
// to it, because a theme's `chime` is a rendition of chime, not an alternative
// to draw from at random (#57).
static void scan_dir(const char *dir, uint8_t layer)
{
    DIR *d = opendir(dir);
    if (!d) return;                      // absent layers are normal, not errors

    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        // The image is built with --name-max=64, so a name cannot exceed that;
        // the precision is stated anyway because dirent declares d_name far
        // larger and the compiler is right not to take our word for it.
        char full[160];
        snprintf(full, sizeof(full), "%s%.64s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;

        const char *dot = strrchr(e->d_name, '.');
        if (!dot) continue;
        if (strcasecmp(dot, ".wav") != 0 && strcasecmp(dot, ".mp3") != 0) continue;

        char id[24];
        base_id(e->d_name, id, sizeof(id));
        if (id[0] == '\0') continue;

        int i = find_group(id);
        if (i >= 0 && strncmp(dir, SOUND_DIR "my/", sizeof(SOUND_DIR "my/") - 1) == 0)
            s_g[i].mine = true;
        if (i < 0) {
            if (s_n >= GROUP_MAX) { ESP_LOGW(TAG, "more than %d groups; ignoring %s", GROUP_MAX, id); continue; }
            i = s_n++;
            memset(&s_g[i], 0, sizeof(s_g[i]));
            snprintf(s_g[i].id, sizeof(s_g[i].id), "%s", id);
            s_g[i].anim  = ANIM_CELEBRATE;
            s_g[i].layer = layer;
            s_g[i].mine  = strncmp(dir, SOUND_DIR "my/", sizeof(SOUND_DIR "my/") - 1) == 0;
            for (int k = 0; k < KNOWN_N; k++) {
                if (strcmp(KNOWN[k].id, id) == 0) {
                    s_g[i].anim = KNOWN[k].anim;
                    break;
                }
            }
            // The stored path is the LOGICAL base - ".wav" is a logical
            // extension too (audio_resolve accepts the .mp3 the build made), and
            // the base file need not exist: a pack may ship only mansion-1..3.
            snprintf(s_g[i].path, sizeof(s_g[i].path), "%s%s.wav", dir, id);
        } else if (layer > s_g[i].layer) {
            // First file of a higher layer: this id is re-costumed. Take over
            // the path and start the variant count again, so a theme shipping
            // one chime doesn't inherit the core's three.
            s_g[i].layer    = layer;
            s_g[i].variants = 0;
            snprintf(s_g[i].path, sizeof(s_g[i].path), "%s%s.wav", dir, id);
            // The LABEL and ANIMATION stay. A rendition is the same cue wearing
            // a costume - it is still "Be Our Guest" in the dropdown, and a band
            // pinned to it keeps meaning what its owner chose.
        } else if (layer < s_g[i].layer) {
            continue;                    // already overridden; core is just backup
        }
        if (s_g[i].variants < 255) s_g[i].variants++;
    }
    closedir(d);
}

// --- pak/<n>/anim.json -------------------------------------------------------
// Decorates cue ids with an animation and/or a colour, without declaring which
// cues exist - scan_dir() above already derives that from the filesystem, and
// a second document listing the same set of ids would be a second source of
// truth about it (docs/animation-cues.md 3a). Applied right after the scan
// call that owns `dir`, so it can only touch groups THIS pack's scan actually
// won: within LAYER_CORE the first pack in voice order to claim an id keeps
// its path (see scan_dir's comment), and a later pack sharing the id only adds
// to the variant pool - its anim.json has no business redecorating a rendition
// it didn't supply.
//
// A theme's cue/ folder DOES get to redecorate a core cue it re-dresses: the
// theme takes over the group's path (scan_dir's "re-costumed" branch) while
// keeping the core's label and animation, and the SAME pack's own anim.json is
// then free to say something different for its themed rendition - narrower
// wins, same as everywhere else this design touches (script.json's day rules,
// the show block below). Recorded here because it was a real choice, not an
// oversight: the alternative (only the pack that first won LAYER_CORE may ever
// decorate an id) would make a theme's anim.json useless for any cue it
// inherited rather than recorded itself.
//
// Absent file, oversized file, invalid JSON, an unrecognised format version,
// an id naming no clip this pack owns, an unknown animation name, or a
// malformed colour are all ignored rather than fatal - an older build meeting
// a pack authored for a newer one has to degrade, not refuse it whole
// (the same rule script.json's own "v" field enforces).
#define ANIM_JSON_VER  1
#define ANIM_JSON_MAX  8192

// The parse, split out from the file read so `selftest` can drive it with an
// in-memory string - a real anim.json lives under an installed pack, which
// selftest has neither. `dir` is the directory this pack's scan just wrote
// into s_g[].path; only groups still pointing there are this pack's to
// decorate (see the ownership note above).
static void apply_anim_json_buf(const char *buf, const char *dir, const char *log_path)
{
    cJSON *root = cJSON_Parse(buf);
    if (!root) { ESP_LOGW(TAG, "%s is not valid JSON - ignoring", log_path); return; }

    cJSON *v = cJSON_GetObjectItem(root, "v");
    if (!cJSON_IsNumber(v) || v->valueint != ANIM_JSON_VER) {
        ESP_LOGW(TAG, "%s is format v%s, this build speaks v%d - ignoring the file",
                 log_path, cJSON_IsNumber(v) ? "?" : "(none)", ANIM_JSON_VER);
        cJSON_Delete(root);
        return;
    }

    size_t dir_len = strlen(dir);
    cJSON *cues = cJSON_GetObjectItem(root, "cues"), *entry;
    cJSON_ArrayForEach(entry, cues) {
        if (!entry->string) continue;
        int i = find_group(entry->string);
        if (i < 0) {
            ESP_LOGW(TAG, "%s: '%s' names no cue - ignoring", log_path, entry->string);
            continue;
        }
        // Owned by a DIFFERENT scan (a different pack, or a layer this one
        // didn't win) - not this document's to decorate.
        if (strncmp(s_g[i].path, dir, dir_len) != 0) continue;

        cJSON *a = cJSON_GetObjectItem(entry, "anim");
        if (cJSON_IsString(a)) {
            int id = anim_from_name(a->valuestring);
            if (id >= 0) s_g[i].anim = (anim_id_t)id;
            else ESP_LOGW(TAG, "%s: '%s' names an unknown animation '%s' - ignoring",
                           log_path, entry->string, a->valuestring);
        }
        cJSON *c = cJSON_GetObjectItem(entry, "color");
        if (cJSON_IsString(c)) {
            uint32_t rgb;
            if (leds_parse_color(c->valuestring, &rgb)) s_g[i].rgb = rgb;
            else ESP_LOGW(TAG, "%s: '%s' has a bad colour '%s' - ignoring",
                           log_path, entry->string, c->valuestring);
        }
    }
    cJSON_Delete(root);
}

static void apply_anim_json(int pak_num, const char *dir)
{
    char pdir[MEDIA_DIR_MAX];
    if (!media_pack_dir(pak_num, pdir, sizeof(pdir))) return;
    char path[MEDIA_DIR_MAX + 16];
    snprintf(path, sizeof(path), "%s/anim.json", pdir);

    FILE *f = fopen(path, "rb");
    if (!f) return;                       // absent is today's behaviour
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0 || len > ANIM_JSON_MAX) {
        fclose(f);
        ESP_LOGW(TAG, "%s is %ld bytes - ignoring", path, len);
        return;
    }
    char *buf = malloc((size_t)len + 1);
    if (!buf) { fclose(f); ESP_LOGE(TAG, "out of memory reading %s", path); return; }
    size_t got = fread(buf, 1, (size_t)len, f);
    fclose(f);
    buf[got] = '\0';

    apply_anim_json_buf(buf, dir, path);
    free(buf);
}

// --- calendar-linked cue packs ----------------------------------------------
// The packs every open window names, winner first (cuepack_order). Subscription
// slots only - the side record exists nowhere else. Returns the count; `named`
// gets them as a csv, the signature the poll compares.
// Four open occasions naming cue packs AT ONCE is already more than a calendar
// produces; a fifth is logged and skipped rather than paid for in static RAM.
#define OCC_SRC_MAX 4
static int occasion_order(char out[][CUEPACK_SLUG_MAX], int max, char *named, size_t named_sz)
{
    // Static, not stack: this runs inside sounds_init(), which is reached from
    // httpd handlers whose stacks have overflowed on less (GET /api/time).
    static char          csvs[OCC_SRC_MAX][CUEPACK_STORE_MAX];
    static cuepack_src_t src[OCC_SRC_MAX];
    int n = 0;

    for (int slot = OCC_USER_MAX; slot < OCC_SLOT_MAX; slot++) {
        if (n >= OCC_SRC_MAX) {
            ESP_LOGW(TAG, "more than %d open occasions name cue packs - the rest wait", OCC_SRC_MAX);
            break;
        }
        if (!occ_cues_get(slot, csvs[n], sizeof(csvs[n]))) continue;   // cheap miss first
        occasion_t o;
        if (!occ_effective_get(slot, &o)) continue;                    // shadowed: not theirs
        if (!(o.flags & OCC_F_ENABLED) || (o.flags & OCC_F_USER_OFF)) continue;
        if (!occ_in_window(slot)) continue;
        int d = occ_days_remaining(slot);
        if (d == INT_MIN) continue;

        // The CUE window, which is narrower than the countdown's unless the
        // publisher said otherwise (cuepack.h). Checked after occ_in_window so
        // the countdown's gate still bounds everything: a cue window cannot
        // open a pack for an occasion that is not speaking at all.
        int cl, ct;
        const char *slugs = cuepack_split(csvs[n], &cl, &ct);
        if (!cuepack_window_open(cl, ct, d, (int)o.span_days)) continue;
        if (!slugs[0]) continue;

        src[n].csv       = slugs;
        src[n].feed_prio = o.feed_prio;
        src[n].days_abs  = (d < 0) ? -d : d;
        src[n].feed_num  = o.feed_num;
        n++;
    }

    int count = cuepack_order(src, n, out, max);
    if (named && named_sz) {
        size_t used = 0;
        named[0] = '\0';
        for (int k = 0; k < count; k++)
            used += (size_t)snprintf(named + used, named_sz - used, "%s%s", k ? "," : "", out[k]);
    }
    return count;
}

// One open occasion pack's cue/ folder. `known` is how many groups existed
// before any occasion pack was layered, so a name another occasion pack merely
// POOLED is not mistaken for a cue this device has.
static void scan_occasion_dir(const char *dir, int num, int known)
{
    DIR *d = opendir(dir);
    if (!d) return;
    size_t dir_len = strlen(dir);

    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char full[160];
        snprintf(full, sizeof(full), "%s%.64s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        const char *dot = strrchr(e->d_name, '.');
        if (!dot || (strcasecmp(dot, ".wav") != 0 && strcasecmp(dot, ".mp3") != 0)) continue;

        char id[24];
        base_id(e->d_name, id, sizeof(id));
        if (id[0] == '\0') continue;

        int i = find_group(id);
        if (i >= 0 && i < known) {
            // A NAME MATCH REPLACES, for every card bound to this id.
            if (s_g[i].mine) continue;                   // their own recording wins
            if (s_g[i].layer < LAYER_OCCASION) {
                s_g[i].layer    = LAYER_OCCASION;
                s_g[i].occasion = true;
                s_g[i].variants = 0;
                snprintf(s_g[i].path, sizeof(s_g[i].path), "%s%s.wav", dir, id);
            } else if (strncmp(s_g[i].path, dir, dir_len) != 0) {
                continue;                                // a winning pack already has it
            }
            if (s_g[i].variants < 255) s_g[i].variants++;
            continue;
        }

        // ANYTHING ELSE JOINS THE POOL - once per id per pack; its variants
        // expand at play, the same as a group's.
        bool have = false;
        for (int p = 0; p < s_pool_n && !have; p++)
            have = (s_pool[p].pack == num && strcmp(s_pool[p].id, id) == 0);
        if (have) continue;
        if (s_pool_n >= POOL_MAX) { ESP_LOGW(TAG, "occasion pool full (%d); ignoring %s%s", POOL_MAX, dir, id); continue; }
        s_pool[s_pool_n].pack = (int16_t)num;
        snprintf(s_pool[s_pool_n].id, sizeof(s_pool[s_pool_n].id), "%s", id);
        s_pool_n++;
    }
    closedir(d);
}

void sounds_init(void)
{
    s_n = 0;
    s_pool_n = 0;

    // Core first, lowest precedence. Two directories because the layout is
    // moving: cues live at the partition root today and under cues/ after the
    // media move, and one firmware has to read BOTH so it works against the old
    // pack and the new one (SHIPPING, section C). The root scan goes away a
    // release after the move, not in the same one.
    // The floor first, lowest precedence. sys/cue/ is where chime lives, and
    // chime is where every unresolvable cue lands - miss this and the fallback
    // in celebrate() has nothing to fall back TO, so an unknown id becomes a
    // silent tap on a device whose whole promise is that a tap makes a sound.
    scan_dir(SOUND_DIR "sys/cue/", LAYER_CORE);

    // Then each installed pack, in VOICE order rather than install order, so
    // "the Caretaker outranks Walter" settles a duplicated cue id the same way
    // it settles a duplicated theme id. Within LAYER_CORE the FIRST scan to
    // register an id keeps it, so walking the order forward gives the preferred
    // pack the win - the same direction media_set_dir() resolves in.
    //
    // A card stays bound to its cue ID through all of this. The id is what the
    // band stores; the order only decides which recording of that id answers,
    // and the theme layer below can re-dress it again.
    for (int i = 0; ; i++) {
        int num = media_pack_num_pref(i);
        if (num < 0) break;
        // A calendar-linked pack speaks only in a window, below - never here,
        // or its Halloween sounds would answer taps in March.
        if (media_pack_occasion_only(num)) continue;
        char dir[MEDIA_DIR_MAX + 8];
        snprintf(dir, sizeof(dir), SOUND_DIR "pak/%d/cue/", num);
        scan_dir(dir, LAYER_CORE);
        apply_anim_json(num, dir);   // decorate what THIS scan just won
    }

    // Then anything recorded here, which outranks every pack. This is the
    // root-major rule: your own recording of a chime beats the pack's, which
    // is what people expect of a personal recording. Names invert it and only
    // names - see cd_name().
    scan_dir(SOUND_DIR "my/cue/", LAYER_CORE);

    // Then the active theme, which overrides by id. A theme may re-dress a tap
    // sound and that is a ROLE, not a special case: while Christmas is active,
    // a card assigned `chime` plays Christmas's chime, and a theme that ships
    // none leaves every tap alone. It is what lets a pack be a "cue pack"
    // without also being a voice.
    char sdir[MEDIA_DIR_MAX];
    if (media_set_dir(countdown_audio_set(), sdir, sizeof(sdir))) {
        char dir[MEDIA_DIR_MAX + 8];
        snprintf(dir, sizeof(dir), "%s/cue/", sdir);
        scan_dir(dir, LAYER_THEME);
        // The same pack's anim.json, applied a second time against the
        // rendition it just re-dressed - see apply_anim_json_buf()'s comment
        // on why a theme is allowed to redecorate a core cue.
        int pnum = media_dir_pack_num(sdir);
        if (pnum >= 0) apply_anim_json(pnum, dir);

        const char *tail = strstr(sdir, "/set/");
        if (tail) {
            snprintf(dir, sizeof(dir), SOUND_DIR "my/set/%s/cue/", tail + 5);
            scan_dir(dir, LAYER_THEME);
        }
    }

    // Last, the calendar: every pack an open window names, winner first. The
    // table as it stands is what "a cue this device already has" means.
    {
        char order[OCC_ORDER_MAX][CUEPACK_SLUG_MAX];
        int  on = occasion_order(order, OCC_ORDER_MAX, s_occ_named, sizeof(s_occ_named));
        int  known = s_n;
        size_t used = 0;
        s_occ_packs[0] = '\0';
        for (int k = 0; k < on; k++) {
            int num = media_pack_num_by_slug(order[k]);
            if (num < 0) {
                ESP_LOGW(TAG, "an open occasion names cue pack '%s', which is not installed", order[k]);
                continue;
            }
            char dir[MEDIA_DIR_MAX + 8];
            snprintf(dir, sizeof(dir), SOUND_DIR "pak/%d/cue/", num);
            scan_occasion_dir(dir, num, known);
            apply_anim_json(num, dir);           // decorate what THIS pack replaced
            used += (size_t)snprintf(s_occ_packs + used, sizeof(s_occ_packs) - used,
                                     "%s%s", used ? "," : "", order[k]);
        }
    }

    const char *set = countdown_audio_set();
    ESP_LOGI(TAG, "%d assignable sound(s) found (theme '%s'%s%s):", s_n, (set && set[0]) ? set : "-",
             s_occ_packs[0] ? ", occasion packs " : "", s_occ_packs);
    for (int i = 0; i < s_n; i++) {
        char label[32];
        label_for(s_g[i].id, label, sizeof(label));
        ESP_LOGI(TAG, "  %-14s %-26s x%u%s", s_g[i].id, label, s_g[i].variants,
                 s_g[i].layer == LAYER_OCCASION ? "  <- occasion" :
                 s_g[i].layer == LAYER_THEME    ? "  <- themed"   : "");
    }
    for (int p = 0; p < s_pool_n; p++)
        ESP_LOGI(TAG, "  pool: %s", sound_pool_path(p));
}

// --- the poll ---------------------------------------------------------------
static volatile bool s_occ_force = true;
static int64_t       s_occ_checked_us = 0;
#define OCC_POLL_US  (60LL * 1000 * 1000)

void sounds_occasions_mark_dirty(void) { s_occ_force = true; }

void sounds_occasions_poll(void)
{
    int64_t now = esp_timer_get_time();
    bool force = s_occ_force;
    if (!force && now - s_occ_checked_us < OCC_POLL_US) return;
    s_occ_force = false;
    s_occ_checked_us = now;

    // A minute is the resolution a date needs; the dirty flag covers the
    // moments somebody is watching (a sync, a dev date).
    static char named[OCC_LIST_LEN];
    char order[OCC_ORDER_MAX][CUEPACK_SLUG_MAX];
    occasion_order(order, OCC_ORDER_MAX, named, sizeof(named));
    if (!force && strcmp(named, s_occ_named) == 0) return;

    ESP_LOGI(TAG, "occasion cue packs now '%s' (were '%s') - rescanning", named, s_occ_named);
    sounds_init();
}

const char *sounds_occasion_packs(void) { return s_occ_packs; }
int         sound_pool_count(void)      { return s_pool_n; }
// One shared buffer, rewritten per call: callers copy or use it at once.
const char *sound_pool_path(int i)
{
    if (i < 0 || i >= s_pool_n) return NULL;
    static char path[CD_PATH_MAX];
    snprintf(path, sizeof(path), SOUND_DIR "pak/%d/cue/%s.wav", s_pool[i].pack, s_pool[i].id);
    return path;
}
bool        sound_is_occasion(int i)    { return i >= 0 && i < s_n && s_g[i].occasion; }
int         sound_random_count(void)    { return s_n + s_pool_n; }
const char *sound_random_path(int i)
{
    if (i >= 0 && i < s_n) return s_g[i].path;
    return sound_pool_path(i - s_n);
}

// --- the list ---------------------------------------------------------------
int         sound_count(void)  { return s_n; }
const char *sound_path(int i)  { return (i >= 0 && i < s_n) ? s_g[i].path  : NULL; }
const char *sound_id(int i)    { return (i >= 0 && i < s_n) ? s_g[i].id    : NULL; }
// Built on demand into one shared buffer: its only caller copies it at once.
const char *sound_label(int i)
{
    if (i < 0 || i >= s_n) return NULL;
    static char label[32];
    label_for(s_g[i].id, label, sizeof(label));
    return label;
}
int         sound_variants(int i) { return (i >= 0 && i < s_n) ? s_g[i].variants : 0; }

// Matching goes through base_id, so a band pinned to "/spiffs/chime-2.wav"
// still answers as "chime" and keeps its animation. Matching on the exact path
// meant a pinned variant fell through to ANIM_CELEBRATE, which looks like a
// lighting bug rather than a naming one.
anim_id_t sound_anim(const char *path)
{
    if (!path || !path[0]) return ANIM_CELEBRATE;
    char id[24];
    base_id(path, id, sizeof(id));
    int i = find_group(id);
    if (i >= 0) return s_g[i].anim;
    for (int k = 0; k < KNOWN_N; k++)          // still answer for a file that
        if (strcmp(KNOWN[k].id, id) == 0) return KNOWN[k].anim;   // has since gone
    return ANIM_CELEBRATE;
}

// The colour decorated alongside that animation, or 0 (no colour) for
// anything not in the group table - including the KNOWN[]-only fallback case
// above, which by definition has no anim.json entry to have carried one.
uint32_t sound_rgb(const char *path)
{
    if (!path || !path[0]) return 0;
    char id[24];
    base_id(path, id, sizeof(id));
    int i = find_group(id);
    return (i >= 0) ? s_g[i].rgb : 0;
}

// Ids the compiled table used before discovery derived them from filenames.
// The files are walt-welcome.wav and be-our-guest.wav, so discovery now calls
// them that; a page loaded before the update would still POST the old id.
// Enrollments are unaffected either way - those store the path, not the id.
static const struct { const char *was; const char *now; } LEGACY_ID[] = {
    { "walt",       "walt-welcome" },
    { "beourguest", "be-our-guest" },
};

bool sound_path_for_id(const char *id, char *out, size_t sz)
{
    if (!id) return false;
    if (strcmp(id, SOUND_RANDOM_ID) == 0) { if (sz) out[0] = '\0'; return true; }
    int i = find_group(id);
    for (int k = 0; i < 0 && k < (int)(sizeof(LEGACY_ID)/sizeof(LEGACY_ID[0])); k++)
        if (strcmp(LEGACY_ID[k].was, id) == 0) i = find_group(LEGACY_ID[k].now);
    if (i < 0) return false;
    snprintf(out, sz, "%s", s_g[i].path);
    return true;
}

// --- the resolution chain ---------------------------------------------------
// Step 1, and the only rung not built.
//
// A theme is meant to be able to DECLARE its stand-in: while Christmas is
// active, an id that resolves to nothing should sound like sleigh bells rather
// than like the house chime, because the whole promise of a theme is that the
// device sounds like the season even when it is coping. That declaration
// belongs in the set's set.json, beside its label and its cue list.
//
// There is no set.json parser in this firmware - not a partial one, not a
// stubbed one, none at all. Writing one to serve this single field would drag
// the entire theme-metadata phase in behind it (schema, validation, a cache,
// and a re-read on every set change - which lands on the tap path, exactly the
// flash-latency risk data-model §1 warns about) for a field no published pack
// ships yet. So the rung is left explicitly empty rather than quietly dropped
// out of the chain: the shape of the answer is here, and the day the parser
// exists this is the one function that changes.
//
// What it will need: read `default` from the active set's set.json
// (media_set_dir() already finds the directory), treat the value as a cue ID
// resolved through this same table - never as a file path, or a set document
// becomes a way to name arbitrary files - and cache it alongside the scan in
// sounds_init() rather than touching flash from here. Returning false must stay
// a valid, ordinary answer: most themes will declare nothing, and that is not a
// failure, it is the normal case falling through to the floor.
static bool theme_default_cue(char *out, size_t sz)
{
    (void)out; (void)sz;
    return false;
}

cue_why_t sound_resolve_cue(const char *id, char *out, size_t sz)
{
    // Everything below reads out[0] to tell "wrote a path" from "wrote
    // nothing", so a zero-length buffer has to leave before that, not be
    // half-handled by each step.
    if (!out || sz == 0) return CUE_NONE;
    out[0] = '\0';
    if (!id || !id[0]) return CUE_NONE;

    // "Surprise me" is an ACTION somebody chose, not a failure to resolve. It
    // leaves here separated from everything below because the two used to be
    // the same line of code, and that is precisely how a broken assignment came
    // to be indistinguishable from a deliberate one.
    if (strcmp(id, SOUND_RANDOM_ID) == 0) return CUE_RANDOM;

    // Step 0: the id itself, including the legacy spellings. sound_path_for_id
    // leaves `out` alone when it fails, so the empty string above survives.
    if (sound_path_for_id(id, out, sz) && out[0]) return CUE_EXACT;

    if (theme_default_cue(out, sz) && out[0]) return CUE_THEME_DEFAULT;

    // The floor. Present because assets.c cannot let a pack retire it - but
    // checked anyway, because a device part-way through the v1 -> v2 filesystem
    // migration genuinely has no sys/ yet, and that state is real hardware in
    // somebody's house rather than a hypothetical.
    int i = find_group(SOUND_FLOOR_ID);
    if (i >= 0) { snprintf(out, sz, "%s", s_g[i].path); return CUE_FLOOR; }

    out[0] = '\0';
    return CUE_NONE;
}

// Phrased to follow the id, so one string serves the log line and the page and
// the two cannot describe the same condition differently.
const char *sound_cue_why_text(cue_why_t why)
{
    switch (why) {
    case CUE_EXACT:         return "is installed";
    case CUE_RANDOM:        return "is the surprise-me action";
    case CUE_THEME_DEFAULT: return "is not installed - the theme's default is standing in";
    case CUE_FLOOR:         return "is not installed - the floor cue is standing in";
    case CUE_NONE:          return "is not installed, and neither is the floor cue";
    }
    return "is in an unknown state";
}

bool sound_id_for_path(const char *path, char *out, size_t sz)
{
    if (!path || path[0] == '\0') { snprintf(out, sz, "%s", SOUND_RANDOM_ID); return true; }
    char id[24];
    base_id(path, id, sizeof(id));
    if (find_group(id) < 0) return false;
    snprintf(out, sz, "%s", id);
    return true;
}

// --- what actually plays ----------------------------------------------------
// A stored path is a logical base: "/spiffs/chime.wav" means chime OR any of
// its numbered variants. Expand HERE rather than at enrollment, or the band is
// locked to whichever clip existed the day it was set up.
//
// A pinned variant costs nothing extra: "/spiffs/chime-2.wav" probes
// "chime-2-1", finds none, and comes back a pool of one - so grouped-random and
// play-exactly-this are the same code path with no flag to store.
void sound_pick(const char *logical, char *out, size_t sz)
{
    if (!logical || !logical[0]) { if (sz) out[0] = '\0'; return; }
    snprintf(out, sz, "%s", logical);          // fall back to what we were given

    char path[CD_PATH_MAX];   // one number everywhere: a longer buffer here
                              // than the caller's just truncates on the way out
    if (audio_pick_variant(logical, 0xFF, path, sizeof(path)) >= 0)
        snprintf(out, sz, "%s", path);
}

// --- selftest ----------------------------------------------------------------
// anim.json's parse, and the precedence it sits in (anim.json > KNOWN[] >
// CELEBRATE), against synthetic groups rather than a real pack - a real
// anim.json lives under an installed pack, which selftest has neither, and the
// interesting failures here are all in the PARSE, not on the filesystem.
//
// "Band's own anim > anim.json" is not re-proven here: it holds by
// construction, because main.c's resolve_tag() reads a band's stored anim
// straight out of NVS and never calls sound_anim()/sound_rgb() at all when
// one is on record (main.c:294-303) - there is no code path here for a
// per-card override to lose to. What COULD break that is resolve_tag calling
// sound_anim() unconditionally; that is a main.c change, outside this file's
// reach to mutate-test.
void sounds_anim_selftest(int *pass, int *total)
{
    #define CHK(label, cond) do { (*total)++; bool _ok = (cond); \
        printf("  anim.json  %-32s -> %s\n", (label), _ok ? "ok" : "FAIL"); \
        if (_ok) (*pass)++; } while (0)

    // Snapshot, so this can run after a real sounds_init() without disturbing
    // the live table - selftest runs on the CLI, which is reachable any time.
    // Heap, taken only while the test runs: not the console task's stack (not
    // sized for ~8 KB), and not static either - a static copy held 7.9 KB of
    // RAM on every boot for a command almost nobody types, on a device whose
    // install-record parse runs out of heap.
    group_t *saved = malloc(sizeof(s_g));
    if (!saved) {
        printf("  anim.json  (skipped: no memory for a snapshot of the cue table)\n");
        return;
    }
    int     saved_n = s_n;
    memcpy(saved, s_g, sizeof(s_g));

    // A tiny synthetic table, standing in for what scan_dir() would have
    // built from pak/9/cue/: one id KNOWN[] recognises (startours -> RAINBOW),
    // one it doesn't (tower-of-terror -> the CELEBRATE default).
    const char *DIR = "/spiffs/pak/9/cue/";
    s_n = 0;
    memset(s_g, 0, sizeof(s_g));
    snprintf(s_g[0].id, sizeof(s_g[0].id), "startours");
    snprintf(s_g[0].path, sizeof(s_g[0].path), "%sstartours.wav", DIR);
    s_g[0].anim = ANIM_RAINBOW;                 // seeded from KNOWN[], as scan_dir would
    snprintf(s_g[1].id, sizeof(s_g[1].id), "tower-of-terror");
    snprintf(s_g[1].path, sizeof(s_g[1].path), "%stower-of-terror.wav", DIR);
    s_g[1].anim = ANIM_CELEBRATE;                // the undecorated default
    s_n = 2;

    CHK("KNOWN[] stands with no doc",
        sound_anim("startours") == ANIM_RAINBOW && sound_rgb("startours") == 0);
    CHK("undecorated default stands",
        sound_anim("tower-of-terror") == ANIM_CELEBRATE && sound_rgb("tower-of-terror") == 0);

    // Valid: anim.json overrides KNOWN[] for one id and the default for
    // another, each with a colour.
    apply_anim_json_buf(
        "{\"v\":1,\"cues\":{"
        "\"startours\":{\"anim\":\"welcome\",\"color\":\"#112233\"},"
        "\"tower-of-terror\":{\"anim\":\"enchanted\",\"color\":\"#3A1B6B\"}"
        "}}", DIR, "test:valid");
    CHK("doc overrides KNOWN[]",
        sound_anim("startours") == ANIM_WELCOME && sound_rgb("startours") == 0x112233);
    CHK("doc overrides the default",
        sound_anim("tower-of-terror") == ANIM_ENCHANTED && sound_rgb("tower-of-terror") == 0x3A1B6B);

    // Reset, then: unknown anim name ignored - the anim field is dropped, but
    // it is a per-field ignore, not a whole-entry one, so a valid colour
    // alongside it is untouched (unlike script.json's `show` block, where a
    // rule with no usable animation is dropped whole - see
    // countdown_show_selftest's mirror-image case and its comment on why the
    // two documents make different choices there).
    s_g[0].anim = ANIM_RAINBOW; s_g[0].rgb = 0;
    apply_anim_json_buf(
        "{\"v\":1,\"cues\":{\"startours\":{\"anim\":\"lightsaber\",\"color\":\"#112233\"}}}",
        DIR, "test:unknown-anim");
    CHK("unknown anim name ignored, sibling colour still applies",
        sound_anim("startours") == ANIM_RAINBOW && sound_rgb("startours") == 0x112233);

    // Bad colour ignored, anim still applied.
    s_g[0].anim = ANIM_RAINBOW; s_g[0].rgb = 0;
    apply_anim_json_buf(
        "{\"v\":1,\"cues\":{\"startours\":{\"anim\":\"welcome\",\"color\":\"orange\"}}}",
        DIR, "test:bad-color");
    CHK("bad colour ignored, anim still applied",
        sound_anim("startours") == ANIM_WELCOME && sound_rgb("startours") == 0);

    // An id naming no clip - ignored, nothing else in the doc affected.
    s_g[0].anim = ANIM_RAINBOW; s_g[0].rgb = 0;
    apply_anim_json_buf(
        "{\"v\":1,\"cues\":{"
        "\"nonexistent-cue\":{\"anim\":\"welcome\"},"
        "\"startours\":{\"anim\":\"pulse\"}"
        "}}", DIR, "test:unknown-id");
    CHK("unknown id ignored, sibling still applies",
        sound_anim("startours") == ANIM_PULSE);

    // A pack's document may not redecorate an id it doesn't own - here
    // "startours" is claimed by a DIFFERENT directory than DIR.
    s_g[0].anim = ANIM_RAINBOW; s_g[0].rgb = 0;
    apply_anim_json_buf(
        "{\"v\":1,\"cues\":{\"startours\":{\"anim\":\"pulse\"}}}",
        "/spiffs/pak/4/cue/", "test:wrong-owner");
    CHK("a pack cannot redecorate an id it doesn't own",
        sound_anim("startours") == ANIM_RAINBOW);

    // Malformed whole file: bad JSON, unknown version, oversized - each
    // ignored whole, leaving the table exactly as it was.
    s_g[0].anim = ANIM_RAINBOW; s_g[0].rgb = 0;
    apply_anim_json_buf("{not json", DIR, "test:bad-json");
    CHK("bad JSON ignored whole", sound_anim("startours") == ANIM_RAINBOW);

    apply_anim_json_buf(
        "{\"v\":2,\"cues\":{\"startours\":{\"anim\":\"pulse\"}}}", DIR, "test:bad-version");
    CHK("unknown version ignored whole", sound_anim("startours") == ANIM_RAINBOW);

    apply_anim_json_buf(
        "{\"cues\":{\"startours\":{\"anim\":\"pulse\"}}}", DIR, "test:no-version");
    CHK("missing version ignored whole", sound_anim("startours") == ANIM_RAINBOW);

    // Restore the live table.
    s_n = saved_n;
    memcpy(s_g, saved, sizeof(s_g));
    free(saved);

    #undef CHK
}
