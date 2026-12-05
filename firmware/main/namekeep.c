// namekeep.c - see namekeep.h. Pure: no NVS, no filesystem, host-testable.
#include "namekeep.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>

#define ID_MAX 40

static uint64_t s_hash[NAMEKEEP_MAX];
static size_t   s_n;
static bool     s_building;
static bool     s_overflow;
static bool     s_ready;

static uint64_t fnv(const char *s)
{
    uint64_t h = 1469598103934665603ULL;               // FNV-1a, as assets.c
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

// "-poss" off the end, if that is what ends it and something is left before it.
static void strip_poss(char *s)
{
    size_t n = strlen(s);
    if (n > 5 && strcmp(s + n - 5, "-poss") == 0) s[n - 5] = '\0';
}

// Lower-case slug: letters and digits kept, space/'_'/'-' become one '-',
// everything else dropped, no leading or trailing '-'.
static void slug(const char *in, char *out, size_t sz)
{
    size_t o = 0;
    bool dash = false;
    for (const char *p = in; *p && o + 1 < sz; p++) {
        char c = *p;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            if (dash && o > 0 && o + 2 < sz) out[o++] = '-';
            dash = false;
            out[o++] = c;
        } else if (c == ' ' || c == '_' || c == '-') {
            dash = true;
        }
    }
    out[o] = '\0';
}

void namekeep_begin(void)
{
    s_n = 0;
    s_overflow = false;
    s_ready = false;
    s_building = true;
}

void namekeep_add(const char *id)
{
    if (!s_building || !id) return;
    char s[ID_MAX];
    slug(id, s, sizeof(s));
    strip_poss(s);
    if (!s[0]) return;
    uint64_t h = fnv(s);
    for (size_t i = 0; i < s_n; i++) if (s_hash[i] == h) return;
    if (s_n == NAMEKEEP_MAX) { s_overflow = true; return; }
    s_hash[s_n++] = h;
}

void namekeep_add_csv(const char *csv)
{
    if (!csv) return;
    char part[ID_MAX];
    while (*csv) {
        const char *comma = strchr(csv, ',');
        size_t len = comma ? (size_t)(comma - csv) : strlen(csv);
        if (len >= sizeof(part)) len = sizeof(part) - 1;
        memcpy(part, csv, len);
        part[len] = '\0';
        namekeep_add(part);
        if (!comma) break;
        csv = comma + 1;
    }
}

void namekeep_end(void)
{
    if (!s_building) return;
    namekeep_add("somebody");                // never filtered - see namekeep.h
    s_building = false;
    s_ready = !s_overflow;                   // a set we could not hold keeps everything
}

void namekeep_off(void)
{
    s_n = 0;
    s_building = false;
    s_overflow = false;
    s_ready = false;
}

bool namekeep_ready(void) { return s_ready; }

bool namekeep_clip_id(const char *rel, char *id, size_t sz)
{
    if (!rel || strncmp(rel, "pak/", 4) != 0) return false;

    // pak/<n>/name/<file>  or  pak/<n>/set/<s>/name/<file>
    const char *p = strchr(rel + 4, '/');
    if (!p) return false;
    p++;
    if (strncmp(p, "set/", 4) == 0) {
        p = strchr(p + 4, '/');
        if (!p) return false;
        p++;
    }
    if (strncmp(p, "name/", 5) != 0) return false;
    const char *file = p + 5;
    if (!file[0] || strchr(file, '/')) return false;   // a deeper tree is not a clip

    const char *dot = strrchr(file, '.');
    if (!dot || (strcasecmp(dot, ".mp3") != 0 && strcasecmp(dot, ".wav") != 0)) return false;

    char s[ID_MAX];
    size_t len = (size_t)(dot - file);
    if (len == 0 || len >= sizeof(s)) return false;
    memcpy(s, file, len);
    s[len] = '\0';

    // A trailing "-N" is a variant (audio.h): only when it is ALL digits.
    char *dash = strrchr(s, '-');
    if (dash && dash > s && dash[1]) {
        bool digits = true;
        for (char *q = dash + 1; *q; q++) if (*q < '0' || *q > '9') digits = false;
        if (digits) *dash = '\0';
    }
    strip_poss(s);

    if (id && sz) snprintf(id, sz, "%s", s);
    return true;
}

bool namekeep_wanted(const char *rel)
{
    if (!s_ready) return true;
    char id[ID_MAX];
    if (!namekeep_clip_id(rel, id, sizeof(id))) return true;
    char norm[ID_MAX];
    slug(id, norm, sizeof(norm));
    uint64_t h = fnv(norm);
    for (size_t i = 0; i < s_n; i++) if (s_hash[i] == h) return true;
    return false;
}

void namekeep_fingerprint(char out[17])
{
    out[0] = '\0';
    if (!s_ready) return;
    // Order-independent: a sum of well-mixed hashes, then mixed once more.
    uint64_t acc = 0;
    for (size_t i = 0; i < s_n; i++) {
        uint64_t x = s_hash[i];
        x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
        acc += x;
    }
    acc ^= (uint64_t)s_n * 0x9e3779b97f4a7c15ULL;
    snprintf(out, 17, "%016llx", (unsigned long long)acc);
}
