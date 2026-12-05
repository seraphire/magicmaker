#include "media.h"
#include "config.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include "esp_log.h"
#include "cJSON.h"

static const char *TAG = "media";

#define PAK_ROOT   "/spiffs/pak"
#define NEXT_PATH  "/spiffs/sys/next-pack"
#define PACK_MAX   8       // installed packs. Eight is already more voices than
                           // a 9.9 MB partition can hold; the cap exists so the
                           // table is a fixed array rather than an allocation on
                           // a path that runs at boot.
#define SET_MAX    8       // themes per pack

typedef struct {
    char id[THEME_ID_LEN];
    int  n;
} numbered_t;

typedef struct {
    char       id[32];
    int        n;
    numbered_t set[SET_MAX];
    int        sets;
    bool       occasion_only;   // pack.json "occasion_only": true - see media.h
} pack_t;

static pack_t s_pack[PACK_MAX];
static int    s_packs = 0;
static int    s_next  = 1;

// The household's preferred pack order, kept as the SLUG LIST it was given
// rather than as resolved indices. media_init() rebuilds s_pack[] from scratch
// on every sync that installs or removes a pack, which invalidates any index
// held anywhere - so the order is re-derived at the end of that scan, from the
// text, which cannot go stale. Holding indices here instead is the same class
// of bug as the pack map that was only built at boot: correct until the first
// sync, then quietly pointing at the wrong character.
static char    s_order_csv[MEDIA_VOICE_ORDER_LEN] = "";
static uint8_t s_order[PACK_MAX];       // indices into s_pack[], preferred first
static int     s_order_n = 0;

// Index of the installed pack with this slug, or -1.
static int pack_by_slug(const char *slug, size_t len)
{
    if (!slug || !len) return -1;
    for (int i = 0; i < s_packs; i++)
        if (strlen(s_pack[i].id) == len && strncmp(s_pack[i].id, slug, len) == 0)
            return i;
    return -1;
}

// Named packs first in the order given, then everything else in install order.
//
// A slug naming a pack that is not installed is SKIPPED, not an error: removing
// a pack must not invalidate the list, or a household that uninstalls a voice
// for a month loses the ordering it set up for the others. The list is a
// preference, and a preference about something absent is simply not consulted.
static void rebuild_order(void)
{
    bool taken[PACK_MAX] = { false };
    s_order_n = 0;

    const char *p = s_order_csv;
    while (*p && s_order_n < s_packs) {
        while (*p == ',' || *p == ' ') p++;
        const char *start = p;
        while (*p && *p != ',') p++;
        size_t len = (size_t)(p - start);
        while (len && (start[len - 1] == ' ')) len--;   // tolerate "a, b"

        int idx = pack_by_slug(start, len);
        if (idx >= 0 && !taken[idx]) { taken[idx] = true; s_order[s_order_n++] = (uint8_t)idx; }
    }

    for (int i = 0; i < s_packs; i++)
        if (!taken[i]) s_order[s_order_n++] = (uint8_t)i;
}

void media_set_voice_order(const char *csv)
{
    snprintf(s_order_csv, sizeof(s_order_csv), "%s", csv ? csv : "");
    rebuild_order();
}

int media_pack_num_pref(int i)
{
    if (i < 0 || i >= s_order_n) return -1;
    return s_pack[s_order[i]].n;
}

bool media_pack_slug(int num, char *out, size_t sz)
{
    if (sz) out[0] = '\0';
    for (int i = 0; i < s_packs; i++)
        if (s_pack[i].n == num) { snprintf(out, sz, "%s", s_pack[i].id); return true; }
    return false;
}

int media_pack_num_by_slug(const char *slug)
{
    int i = slug ? pack_by_slug(slug, strlen(slug)) : -1;
    return (i >= 0) ? s_pack[i].n : -1;
}

bool media_pack_occasion_only(int num)
{
    for (int i = 0; i < s_packs; i++)
        if (s_pack[i].n == num) return s_pack[i].occasion_only;
    return false;
}

int media_dir_pack_num(const char *dir)
{
    if (!dir || !dir[0]) return -1;
    const char *p = strstr(dir, "/pak/");
    if (!p) return -1;
    char *end = NULL;
    long n = strtol(p + 5, &end, 10);
    // An end check, not atoi: "/pak/1abc" is not pack 1, and a path that is not
    // one of ours should read as "no pack" rather than as a plausible number.
    if (end == p + 5 || n <= 0 || n > 9999) return -1;
    return (int)n;
}

// Read one pak/<n>/pack.json into the table. Small (a few hundred bytes) and
// read once at boot, so there is no streaming case and no partial state.
static bool read_pack(int num)
{
    if (s_packs >= PACK_MAX) return false;

    char path[48];
    snprintf(path, sizeof(path), PAK_ROOT "/%d/pack.json", num);

    FILE *f = fopen(path, "rb");
    if (!f) {
        // A numbered directory with no pack.json. Not fatal and not silent: the
        // clips are there but nothing can say what they are, so the pack is
        // unusable and somebody should know why.
        ESP_LOGW(TAG, "pak/%d has no pack.json - ignoring it", num);
        return false;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0 || len > 4096) { fclose(f); ESP_LOGW(TAG, "pak/%d/pack.json is %ld bytes - ignoring", num, len); return false; }

    char *buf = malloc((size_t)len + 1);
    if (!buf) { fclose(f); ESP_LOGE(TAG, "out of memory reading pak/%d", num); return false; }
    size_t got = fread(buf, 1, (size_t)len, f);
    fclose(f);
    buf[got] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) { ESP_LOGE(TAG, "pak/%d/pack.json is not valid JSON - ignoring", num); return false; }

    cJSON *id = cJSON_GetObjectItem(root, "id");
    if (!cJSON_IsString(id)) { cJSON_Delete(root); ESP_LOGW(TAG, "pak/%d has no id", num); return false; }

    pack_t *dst = &s_pack[s_packs];
    memset(dst, 0, sizeof(*dst));
    snprintf(dst->id, sizeof(dst->id), "%s", id->valuestring);

    // The DIRECTORY is the number. `n` inside the file is a convenience for a
    // human reading it, and if the two ever disagree the directory wins - it is
    // the thing every path is built from, and believing the file instead would
    // resolve clips into a folder that is not there.
    dst->n = num;

    // Only a literal true. A pack this build cannot tell apart from an ordinary
    // cue pack plays all year, so "true-ish" is not worth guessing at.
    dst->occasion_only = cJSON_IsTrue(cJSON_GetObjectItem(root, "occasion_only"));

    cJSON *sets = cJSON_GetObjectItem(root, "sets"), *s;
    cJSON_ArrayForEach(s, sets) {
        if (dst->sets >= SET_MAX) break;
        cJSON *sid = cJSON_GetObjectItem(s, "id");
        cJSON *sn  = cJSON_GetObjectItem(s, "n");
        if (!cJSON_IsString(sid) || !cJSON_IsNumber(sn)) continue;
        snprintf(dst->set[dst->sets].id, THEME_ID_LEN, "%s", sid->valuestring);
        dst->set[dst->sets].n = sn->valueint;
        dst->sets++;
    }
    cJSON_Delete(root);
    s_packs++;
    return true;
}

// Scan pak/ and let each pack say what it is. Nothing central describes them,
// deliberately - see media.h.
void media_init(void)
{
    s_packs = 0;
    s_next  = 1;

    DIR *d = opendir(PAK_ROOT);
    if (!d) {
        // No pak/ at all is a reader with the floor and nothing else: it can
        // still speak its prompts, chime, and count, because all of that is
        // sys/. Logged plainly rather than warned - on a device that has never
        // synced, this is simply what a new reader looks like.
        ESP_LOGI(TAG, "no %s - floor only, no packs", PAK_ROOT);
    } else {
        struct dirent *e;
        int highest = 0;
        while ((e = readdir(d)) != NULL) {
            // Directory names here are numbers and only numbers. strtol with an
            // end check rather than atoi, so "1abc" is rejected rather than
            // quietly read as 1 and then used to build paths that do not exist.
            char *end = NULL;
            long num = strtol(e->d_name, &end, 10);
            if (!end || *end != '\0' || num <= 0 || num > 9999) continue;
            if ((int)num > highest) highest = (int)num;
            read_pack((int)num);
        }
        closedir(d);
        s_next = highest + 1;

        // readdir returns entries in whatever order the filesystem holds them,
        // which is not ascending and not stable across a rewrite. Sort, because
        // media_set_dir() resolves a duplicate theme id by taking the FIRST
        // pack that carries it - and "the one you installed first" is only a
        // rule if the order is actually install order. Unsorted, two packs both
        // offering `birthday` would pick whichever the directory happened to
        // list first, which could change after any unrelated write.
        for (int i = 1; i < s_packs; i++) {
            pack_t tmp = s_pack[i];
            int j = i - 1;
            while (j >= 0 && s_pack[j].n > tmp.n) { s_pack[j + 1] = s_pack[j]; j--; }
            s_pack[j + 1] = tmp;
        }
    }

    // The counter is the ONE fact a scan cannot recover, because numbers are
    // never reused: remove pak/3 and the highest on disk is 2, so a scan alone
    // would hand 3 to the next pack installed and every reference that survived
    // the removal would point at a different character.
    //
    // Take whichever is greater. That way a lost or truncated counter cannot
    // hand out a number that is already occupied, and a counter ahead of the
    // disk - which is the normal state after any removal - is respected.
    FILE *nf = fopen(NEXT_PATH, "rb");
    if (nf) {
        char b[16] = { 0 };
        size_t got = fread(b, 1, sizeof(b) - 1, nf);
        fclose(nf);
        b[got] = '\0';
        int stored = atoi(b);
        if (stored > s_next) s_next = stored;
    }

    // LAST, and inside this function rather than beside its caller: every path
    // that rebuilds the table - boot and every post-sync rescan - has to end
    // with the order re-derived, and there is exactly one of those paths if it
    // happens here. The config sets the TEXT whenever it likes; the indices are
    // only ever made here, against a table that was just built.
    rebuild_order();

    ESP_LOGI(TAG, "%d pack(s) installed, next number %d:", s_packs, s_next);
    for (int i = 0; i < s_packs; i++) {
        ESP_LOGI(TAG, "  pak/%d = %s (%d set(s))", s_pack[i].n, s_pack[i].id, s_pack[i].sets);
    }
    if (s_order_csv[0]) ESP_LOGI(TAG, "  voice order: %s", s_order_csv);
}

int media_next_num(void) { return s_next; }

int media_pack_count(void) { return s_packs; }

int media_pack_num(int i)
{
    if (i < 0 || i >= s_packs) return -1;
    return s_pack[i].n;
}

bool media_pack_dir(int num, char *out, size_t sz)
{
    if (num < 0) { if (sz) out[0] = '\0'; return false; }
    snprintf(out, sz, "/spiffs/pak/%d", num);
    return true;
}

// Does pack `i` carry `theme`? Writes the directory if so.
static bool pack_has_theme(int i, const char *theme, char *out, size_t sz)
{
    for (int j = 0; j < s_pack[i].sets; j++) {
        if (strcmp(s_pack[i].set[j].id, theme) == 0) {
            snprintf(out, sz, "/spiffs/pak/%d/set/%d", s_pack[i].n, s_pack[i].set[j].n);
            return true;
        }
    }
    return false;
}

// First pack that carries this theme wins - now in VOICE order rather than
// install order, with `pack` promoted ahead of all of it for this one call.
//
// THE WALK IS THE FALLBACK. There is no separate "what if the preferred voice
// doesn't have this theme" mechanism, and there must not be: the Caretaker has
// no anniversary set, so an October anniversary asks him, misses, and continues
// to whoever is next. A first-hit-wins walk over an ordered list answers "who
// speaks" and "who speaks INSTEAD" with the same three lines.
//
// A promoted pack that does not carry the theme is therefore not an error and
// not a fallback to the floor - it is simply skipped, exactly as an unlisted
// pack is.
bool media_set_dir_pref(const char *pack, const char *theme, char *out, size_t sz)
{
    if (sz) out[0] = '\0';
    if (!theme || !theme[0]) return false;

    if (pack && pack[0]) {
        int idx = pack_by_slug(pack, strlen(pack));
        if (idx >= 0 && pack_has_theme(idx, theme, out, sz)) return true;
    }

    for (int i = 0; i < s_order_n; i++)
        if (pack_has_theme(s_order[i], theme, out, sz)) return true;

    return false;   // `out` is still the empty string set on entry: pack_has_theme
                    // writes only on a match, so a miss cannot leave a half path
}

bool media_set_dir(const char *theme, char *out, size_t sz)
{
    return media_set_dir_pref(NULL, theme, out, sz);
}

// The voice order, as a table, run by `selftest`.
//
// Here for the reason occ_owners_selftest() gives: this is string parsing whose
// failures are SILENT. A dropped or misparsed slug does not crash - the device
// simply answers a theme in the wrong character's voice, which nobody sees and
// somebody eventually hears. And the table it resolves against is rebuilt on
// every sync, so "correct at boot" is not the same as correct.
//
// It stands the real pack table aside and puts a known one in place, then
// restores it. Rebuilding from the filesystem afterwards would be the honest
// alternative and needs a mounted partition; this needs nothing, which is why
// it can run on a bench unit with no packs installed at all.
void media_order_selftest(int *pass, int *total)
{
    pack_t  saved_pack[PACK_MAX];
    int     saved_packs = s_packs;
    char    saved_csv[MEDIA_VOICE_ORDER_LEN];
    memcpy(saved_pack, s_pack, sizeof(saved_pack));
    snprintf(saved_csv, sizeof(saved_csv), "%s", s_order_csv);

    #define CHK(label, cond) do { (*total)++; bool _ok = (cond); \
        printf("  order  %-30s -> %s\n", (label), _ok ? "ok" : "FAIL"); \
        if (_ok) (*pass)++; } while (0)

    memset(s_pack, 0, sizeof(s_pack));
    s_packs = 2;
    snprintf(s_pack[0].id, sizeof(s_pack[0].id), "walt-imagineering");
    s_pack[0].n = 1; s_pack[0].sets = 2;
    snprintf(s_pack[0].set[0].id, THEME_ID_LEN, "trip");     s_pack[0].set[0].n = 1;
    snprintf(s_pack[0].set[1].id, THEME_ID_LEN, "birthday"); s_pack[0].set[1].n = 2;
    snprintf(s_pack[1].id, sizeof(s_pack[1].id), "halloween-caretaker");
    s_pack[1].n = 3; s_pack[1].sets = 2;
    snprintf(s_pack[1].set[0].id, THEME_ID_LEN, "birthday");  s_pack[1].set[0].n = 1;
    snprintf(s_pack[1].set[1].id, THEME_ID_LEN, "halloween"); s_pack[1].set[1].n = 2;

    char dir[MEDIA_DIR_MAX];

    // Empty order is install order - what every device did before this existed.
    media_set_voice_order("");
    CHK("empty = install order", media_pack_num_pref(0) == 1 && media_pack_num_pref(1) == 3);
    CHK("empty: birthday is Walter", media_set_dir("birthday", dir, sizeof(dir)) &&
        !strcmp(dir, "/spiffs/pak/1/set/2"));

    // Naming one pack promotes it and leaves the rest in install order.
    media_set_voice_order("halloween-caretaker");
    CHK("one named, rest follow", media_pack_num_pref(0) == 3 && media_pack_num_pref(1) == 1);
    CHK("caretaker: birthday is his", media_set_dir("birthday", dir, sizeof(dir)) &&
        !strcmp(dir, "/spiffs/pak/3/set/1"));

    // THE FALLBACK. He has no trip set, so the walk continues to Walter rather
    // than giving up - this is the anniversary case, and the whole reason the
    // order is a list and not a single preferred pack.
    CHK("falls through for a theme he lacks", media_set_dir("trip", dir, sizeof(dir)) &&
        !strcmp(dir, "/spiffs/pak/1/set/1"));

    // A slug for a pack that is not installed is skipped, not fatal: removing a
    // voice for a month must not invalidate the ordering of the others.
    media_set_voice_order("not-installed,halloween-caretaker");
    CHK("unknown slug skipped", media_pack_num_pref(0) == 3 && media_pack_num_pref(1) == 1);

    media_set_voice_order(" walt-imagineering , halloween-caretaker ");
    CHK("tolerates spaces", media_pack_num_pref(0) == 1 && media_pack_num_pref(1) == 3);

    // Every installed pack appears exactly once, however the list repeats.
    media_set_voice_order("walt-imagineering,walt-imagineering");
    CHK("no duplicates", media_pack_num_pref(0) == 1 && media_pack_num_pref(1) == 3 &&
        media_pack_num_pref(2) == -1);

    // The per-tap promotion, which is what a seasonal rule and a theme card use.
    // It must NOT disturb the stored order.
    media_set_voice_order("walt-imagineering");
    CHK("pref promotes for one call", media_set_dir_pref("halloween-caretaker", "birthday", dir, sizeof(dir)) &&
        !strcmp(dir, "/spiffs/pak/3/set/1"));
    CHK("pref left the order alone", media_set_dir("birthday", dir, sizeof(dir)) &&
        !strcmp(dir, "/spiffs/pak/1/set/2"));
    // Promoting a pack that lacks the theme is a skip, not a failure.
    CHK("pref that lacks it falls through", media_set_dir_pref("halloween-caretaker", "trip", dir, sizeof(dir)) &&
        !strcmp(dir, "/spiffs/pak/1/set/1"));
    CHK("nothing carries it", !media_set_dir("anniv", dir, sizeof(dir)) && dir[0] == '\0');

    #undef CHK

    memcpy(s_pack, saved_pack, sizeof(s_pack));
    s_packs = saved_packs;
    media_set_voice_order(saved_csv);
}
