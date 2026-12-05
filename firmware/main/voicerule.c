#include "voicerule.h"
#include <stdio.h>
#include <string.h>

static bool fail(char *why, size_t sz, const char *fmt, const char *seg, size_t seglen)
{
    if (why && sz) snprintf(why, sz, fmt, (int)seglen, seg);
    return false;
}

static bool slug_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
}

// 1 or 2 digits into *out; returns characters used, 0 if none.
static size_t digits(const char *p, size_t n, int *out)
{
    size_t i = 0;
    int v = 0;
    while (i < n && i < 2 && p[i] >= '0' && p[i] <= '9') v = v * 10 + (p[i++] - '0');
    *out = v;
    return i;
}

static bool date_ok(int m, int d)
{
    static const int mdays[13] = { 0, 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return m >= 1 && m <= 12 && d >= 1 && d <= mdays[m];
}

// One rule, exactly "M-D..M-D=slug" with nothing either side. `slug` gets where
// the slug starts.
static bool rule_ok(const char *s, size_t n, char *why, size_t sz, const char **slug)
{
    int m1, d1, m2, d2;
    size_t i = 0, k;
    if (!(k = digits(s + i, n - i, &m1))) goto shape;
    i += k;
    if (i >= n || s[i] != '-') goto shape;
    i++;
    if (!(k = digits(s + i, n - i, &d1))) goto shape;
    i += k;
    if (i + 1 >= n || s[i] != '.' || s[i + 1] != '.') goto shape;
    i += 2;
    if (!(k = digits(s + i, n - i, &m2))) goto shape;
    i += k;
    if (i >= n || s[i] != '-') goto shape;
    i++;
    if (!(k = digits(s + i, n - i, &d2))) goto shape;
    i += k;
    if (i >= n || s[i] != '=') goto shape;
    i++;

    if (!date_ok(m1, d1) || !date_ok(m2, d2))
        return fail(why, sz, "\"%.*s\": no such date", s, n);

    size_t sl = n - i;
    if (sl == 0)
        return fail(why, sz, "\"%.*s\": no pack named after the =", s, n);
    if (sl >= VOICE_RULE_SLUG_MAX)
        return fail(why, sz, "\"%.*s\": pack name is longer than 31 characters", s, n);
    for (size_t j = i; j < n; j++)
        if (!slug_char(s[j]))
            return fail(why, sz, "\"%.*s\": a pack name is a-z, 0-9 and dashes only", s, n);
    if (slug) *slug = s + i;
    return true;

shape:
    return fail(why, sz, "\"%.*s\": expected MM-DD..MM-DD=pack", s, n);
}

// Walk rules the way season_pack_at does: skip ';' and ' ' before a rule, the
// rule runs to the next ';'.
static bool walk_season(const char *rules, char *why, size_t sz,
                        void (*cb)(const char *, void *), void *arg, int *count)
{
    const char *p = rules;
    while (*p) {
        while (*p == ';' || *p == ' ') p++;
        if (!*p) break;
        const char *end = strchr(p, ';');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        const char *slug = NULL;
        if (!rule_ok(p, n, why, sz, &slug)) return false;
        if (cb) {
            char buf[VOICE_RULE_SLUG_MAX];
            snprintf(buf, sizeof(buf), "%.*s", (int)(n - (size_t)(slug - p)), slug);
            cb(buf, arg);
        }
        if (count) (*count)++;
        if (!end) break;
        p = end + 1;
    }
    return true;
}

bool voice_season_ok(const char *rules, char *why, size_t sz)
{
    if (why && sz) why[0] = '\0';
    if (!rules) return fail(why, sz, "%.*sno season given", "", 0);
    if (strlen(rules) >= VOICE_RULE_TEXT_MAX)
        return fail(why, sz, "%.*sthe season is longer than 127 characters", "", 0);
    return walk_season(rules, why, sz, NULL, NULL, NULL);
}

// Walk an order the way rebuild_order does: skip ',' and ' ', an entry runs to
// the next ',', trailing spaces trimmed.
static bool walk_order(const char *csv, char *why, size_t sz,
                       void (*cb)(const char *, void *), void *arg, int *count)
{
    const char *p = csv;
    while (*p) {
        while (*p == ',' || *p == ' ') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',') p++;
        size_t n = (size_t)(p - start);
        while (n && start[n - 1] == ' ') n--;
        if (n >= VOICE_RULE_SLUG_MAX)
            return fail(why, sz, "\"%.*s\": pack name is longer than 31 characters", start, n);
        for (size_t j = 0; j < n; j++)
            if (!slug_char(start[j]))
                return fail(why, sz, "\"%.*s\": a pack name is a-z, 0-9 and dashes only", start, n);
        if (cb) {
            char buf[VOICE_RULE_SLUG_MAX];
            snprintf(buf, sizeof(buf), "%.*s", (int)n, start);
            cb(buf, arg);
        }
        if (count) (*count)++;
    }
    return true;
}

bool voice_order_ok(const char *csv, char *why, size_t sz)
{
    if (why && sz) why[0] = '\0';
    if (!csv) return fail(why, sz, "%.*sno order given", "", 0);
    if (strlen(csv) >= VOICE_RULE_TEXT_MAX)
        return fail(why, sz, "%.*sthe voice order is longer than 127 characters", "", 0);
    return walk_order(csv, why, sz, NULL, NULL, NULL);
}

int voice_slugs(const char *text, bool season,
                void (*cb)(const char *slug, void *arg), void *arg)
{
    int n = 0;
    if (!text) return 0;
    if (season) walk_season(text, NULL, 0, cb, arg, &n);
    else        walk_order(text, NULL, 0, cb, arg, &n);
    return n;
}
