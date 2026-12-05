#include "cuepack.h"
#include <string.h>
#include <stdio.h>

#define SRC_MAX 64      // OCC_SLOT_MAX: one source per occasion slot at most

static bool slug_ok(const char *s)
{
    if (!s || !s[0] || strlen(s) >= CUEPACK_SLUG_MAX) return false;
    for (const char *p = s; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-')) return false;
    return true;
}

// Entry n of a stored csv. Stored lists are written only by cuepack_from_json,
// so there is no whitespace or empty entry to tolerate here.
static bool csv_at(const char *csv, int n, char *dst, size_t sz)
{
    if (!csv) return false;
    const char *p = csv;
    for (int i = 0; *p; i++) {
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (i == n) {
            if (len == 0 || len >= sz) return false;
            memcpy(dst, p, len);
            dst[len] = '\0';
            return true;
        }
        if (!end) break;
        p = end + 1;
    }
    return false;
}

static bool csv_has(const char *csv, const char *slug)
{
    char have[CUEPACK_SLUG_MAX];
    for (int i = 0; csv_at(csv, i, have, sizeof(have)); i++)
        if (strcmp(have, slug) == 0) return true;
    return false;
}

int cuepack_from_json(const cJSON *arr, char *csv, size_t sz, int *bad, int *over)
{
    if (bad)  *bad = 0;
    if (over) *over = 0;
    if (!csv || sz == 0) return 0;
    csv[0] = '\0';
    if (!cJSON_IsArray(arr)) return 0;

    int kept = 0;
    size_t used = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        if (!cJSON_IsString(it) || !slug_ok(it->valuestring)) {
            if (bad) (*bad)++;
            continue;
        }
        if (csv_has(csv, it->valuestring)) continue;
        if (kept >= CUEPACK_MAX) {
            if (over) (*over)++;
            continue;
        }
        size_t len = strlen(it->valuestring);
        if (used + len + (used ? 1u : 0u) + 1u > sz) {
            if (over) (*over)++;
            continue;
        }
        if (used) csv[used++] = ',';
        memcpy(csv + used, it->valuestring, len);
        used += len;
        csv[used] = '\0';
        kept++;
    }
    return kept;
}

// --- the cue link's own window ----------------------------------------------

static int win_clamp(const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItem(obj, key);
    if (!cJSON_IsNumber(v)) return 0;
    int n = (int)v->valuedouble;
    if (n < 0) return 0;
    if (n > CUEPACK_WIN_DAYS_MAX) return CUEPACK_WIN_DAYS_MAX;
    return n;
}

void cuepack_window_from_json(const cJSON *obj, int *lead, int *trail)
{
    int l = 0, t = 0;
    if (cJSON_IsObject(obj)) {
        l = win_clamp(obj, "cue_lead_days");
        t = win_clamp(obj, "cue_trail_days");
    }
    if (lead)  *lead  = l;
    if (trail) *trail = t;
}

size_t cuepack_store(int lead, int trail, const char *csv, char *out, size_t sz)
{
    if (!out || sz == 0) return 0;
    out[0] = '\0';
    if (!csv || !csv[0]) return 0;          // no packs: nothing to store at all

    if (lead  < 0) lead  = 0;
    if (trail < 0) trail = 0;
    if (lead  > CUEPACK_WIN_DAYS_MAX) lead  = CUEPACK_WIN_DAYS_MAX;
    if (trail > CUEPACK_WIN_DAYS_MAX) trail = CUEPACK_WIN_DAYS_MAX;

    int n = snprintf(out, sz, "%d,%d|%s", lead, trail, csv);
    if (n < 0 || (size_t)n >= sz) { out[0] = '\0'; return 0; }
    return (size_t)n;
}

const char *cuepack_split(const char *stored, int *lead, int *trail)
{
    if (lead)  *lead  = CUEPACK_WINDOW_ALL;
    if (trail) *trail = 0;
    if (!stored) return "";

    // The bar has to be near the front. Scanning the whole value for one would
    // find a '|' that a future format put somewhere else and read the text in
    // front of it as a window, which is the kind of tolerance that turns a
    // format change into a silent misreading.
    const char *bar = NULL;
    for (const char *p = stored; *p && (size_t)(p - stored) < CUEPACK_WIN_MAX; p++)
        if (*p == '|') { bar = p; break; }
    if (!bar) return stored;               // written before windows existed

    int l = 0, t = 0;
    if (sscanf(stored, "%d,%d", &l, &t) != 2) return stored;   // unreadable: as if none
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (lead)  *lead  = l;
    if (trail) *trail = t;
    return bar + 1;
}

bool cuepack_window_open(int lead, int trail, int days, int span)
{
    if (lead == CUEPACK_WINDOW_ALL) return true;
    if (span < 0) span = 0;
    if (trail < 0) trail = 0;
    return days <= lead && days >= -(span + trail);
}

// Does source a beat source b?
static bool beats(const cuepack_src_t *a, const cuepack_src_t *b)
{
    if (a->feed_prio != b->feed_prio) return a->feed_prio > b->feed_prio;
    if (a->days_abs  != b->days_abs)  return a->days_abs  < b->days_abs;
    return a->feed_num < b->feed_num;
}

int cuepack_order(const cuepack_src_t *src, int n, char out[][CUEPACK_SLUG_MAX], int max)
{
    if (!src || !out || max <= 0 || n <= 0) return 0;
    if (n > SRC_MAX) n = SRC_MAX;

    // Insertion sort on indices, stable, so two sources that tie on everything
    // keep the order they were given in (slot order) rather than a shuffled one.
    int idx[SRC_MAX];
    for (int i = 0; i < n; i++) {
        int j = i;
        while (j > 0 && beats(&src[i], &src[idx[j - 1]])) { idx[j] = idx[j - 1]; j--; }
        idx[j] = i;
    }

    int count = 0;
    for (int k = 0; k < n && count < max; k++) {
        char slug[CUEPACK_SLUG_MAX];
        for (int e = 0; count < max && csv_at(src[idx[k]].csv, e, slug, sizeof(slug)); e++) {
            bool dup = false;
            for (int c = 0; c < count && !dup; c++) dup = (strcmp(out[c], slug) == 0);
            if (dup) continue;
            snprintf(out[count], CUEPACK_SLUG_MAX, "%s", slug);
            count++;
        }
    }
    return count;
}
