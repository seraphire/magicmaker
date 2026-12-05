#include "instrec.h"
#include "heapstat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdint.h>
#include <unistd.h>
#include "esp_heap_caps.h"

#define F_SHORT   0x01   // stored as an IR_HEX-character prefix
#define F_BAD     0x02   // listed, but not a hash this build can read: never matches
#define F_DELETED 0x04   // retired this run; the save leaves it out
#define F_ADDED   0x08   // not in the file yet; `path` holds its text
#define F_WRITTEN 0x10   // transient, during a save

typedef struct {
    uint64_t h;
    uint8_t  pre[8];
    uint8_t  flags;
    char    *path;       // F_ADDED only
} ir_entry_t;

struct ir_table {
    ir_entry_t *e;          // sorted by h
    size_t      n, cap, pending;
    bool        oom;        // the load could not hold the table: never save over the file
    bool        old_usable; // the file on flash is a record a save may copy from
    bool        has_pack;
    char        pack[IR_PACK_MAX];
};

#define SLACK    32         // room for adds before the first growth
#define GROW     64
#define KEY_MAX  192
#define VAL_MAX  72

// --- the window --------------------------------------------------------------
typedef struct {
    FILE  *f;
    char   buf[256];
    size_t pos, len;
} rd_t;

static int rd_get(rd_t *r)
{
    if (r->pos == r->len) {
        r->len = fread(r->buf, 1, sizeof(r->buf), r->f);
        r->pos = 0;
        if (r->len == 0) return -1;
    }
    return (unsigned char)r->buf[r->pos++];
}

static int rd_peek(rd_t *r)
{
    int c = rd_get(r);
    if (c >= 0) r->pos--;
    return c;
}

static int rd_ws(rd_t *r)
{
    int c;
    do c = rd_get(r); while (c == ' ' || c == '\n' || c == '\r' || c == '\t');
    return c;
}

// After the opening quote: read to the closing one. `out` gets the text; *plain
// is false if it held an escape, a character outside printable ASCII, or did
// not fit - such a string cannot be written back as it stands, so a key like
// that is dropped (as rec_key_plain always did). False only for malformed text.
static bool rd_string(rd_t *r, char *out, size_t sz, bool *plain)
{
    size_t n = 0;
    *plain = true;
    for (;;) {
        int c = rd_get(r);
        if (c < 0x20) return false;                 // end of file (-1) or a raw control char
        if (c == '"') break;
        if (c == '\\') {
            int d = rd_get(r);
            if (d == 'u') {
                for (int i = 0; i < 4; i++) {
                    int x = rd_get(r);
                    if (x < 0 || !isxdigit(x)) return false;
                }
            } else if (d <= 0 || !strchr("\"\\/bfnrt", d)) {
                return false;
            }
            *plain = false;
            continue;
        }
        if (c > 0x7e) *plain = false;
        if (n + 1 < sz) out[n++] = (char)c;
        else *plain = false;
    }
    if (sz) out[n] = '\0';
    return true;
}

// A value that is not a string, `first` already read: an object or array
// (brackets matched, strings respected) or a number or literal. Copied into
// `out` when it fits.
static bool rd_raw(rd_t *r, int first, char *out, size_t sz, bool *fits)
{
    size_t n = 0;
    *fits = true;
    #define PUT(ch) do { if (n + 1 < sz) out[n++] = (char)(ch); else *fits = false; } while (0)

    if (first == '{' || first == '[') {
        char stack[16];
        int  depth = 0;
        stack[depth++] = (char)first;
        PUT(first);
        while (depth > 0) {
            int c = rd_get(r);
            if (c < 0) return false;
            PUT(c);
            if (c == '"') {
                for (;;) {
                    int s = rd_get(r);
                    if (s < 0x20) return false;
                    PUT(s);
                    if (s == '"') break;
                    if (s == '\\') { int e = rd_get(r); if (e < 0) return false; PUT(e); }
                }
            } else if (c == '{' || c == '[') {
                if (depth >= (int)sizeof(stack)) return false;
                stack[depth++] = (char)c;
            } else if (c == '}' || c == ']') {
                char open = (c == '}') ? '{' : '[';
                if (stack[--depth] != open) return false;
            }
        }
    } else if (first == '-' || (first >= '0' && first <= '9') ||
               first == 't' || first == 'f' || first == 'n') {
        PUT(first);
        for (;;) {
            int c = rd_peek(r);
            if (c < 0 || c == ',' || c == '}' || c == ']' ||
                c == ' ' || c == '\n' || c == '\r' || c == '\t') break;
            if (!(isalnum(c) || c == '.' || c == '+' || c == '-')) return false;
            rd_get(r);
            PUT(c);
        }
    } else {
        return false;
    }
    #undef PUT
    if (sz) out[n] = '\0';
    return true;
}

// --- one top-level object, an entry at a time ----------------------------------
typedef struct {
    rd_t r;
    int  state;             // 0 before '{', 1 inside, 2 finished
} it_t;

typedef struct {
    char key[KEY_MAX];
    bool key_plain;
    bool is_string;
    char val[VAL_MAX];      // is_string
    bool val_plain;
    char raw[IR_PACK_MAX];  // !is_string
    bool raw_fits;
} item_t;

static void it_open(it_t *it, FILE *f)
{
    memset(it, 0, sizeof(*it));
    it->r.f = f;
}

// 1 = an entry in *x, 0 = the object ended with nothing after it, -1 = malformed.
static int it_next(it_t *it, item_t *x)
{
    int c;
    if (it->state == 2) return 0;
    if (it->state == 0) {
        if (rd_ws(&it->r) != '{') return -1;
        c = rd_ws(&it->r);
        if (c == '}') goto finished;
        it->state = 1;
    } else {
        c = rd_ws(&it->r);
        if (c == '}') goto finished;
        if (c != ',') return -1;
        c = rd_ws(&it->r);
    }
    if (c != '"') return -1;
    if (!rd_string(&it->r, x->key, sizeof(x->key), &x->key_plain)) return -1;
    if (rd_ws(&it->r) != ':') return -1;
    c = rd_ws(&it->r);
    if (c == '"') {
        x->is_string = true;
        x->raw[0] = '\0';
        if (!rd_string(&it->r, x->val, sizeof(x->val), &x->val_plain)) return -1;
    } else {
        x->is_string = false;
        x->val[0] = '\0';
        if (!rd_raw(&it->r, c, x->raw, sizeof(x->raw), &x->raw_fits)) return -1;
    }
    return 1;

finished:
    it->state = 2;
    return (rd_ws(&it->r) < 0) ? 0 : -1;        // nothing may follow the record
}

// --- small helpers -----------------------------------------------------------
static uint64_t path_hash(const char *s)
{
    uint64_t h = 1469598103934665603ULL;         // FNV-1a
    while (*s) { h ^= (uint8_t)*s++; h *= 1099511628211ULL; }
    return h;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// The first IR_HEX characters of `s` as 8 bytes. False unless all are hex.
static bool hex_pre(const char *s, uint8_t pre[8])
{
    if (!s) return false;
    for (int i = 0; i < 8; i++) {
        int hi = hexval((unsigned char)s[2 * i]);
        int lo = (hi < 0) ? -1 : hexval((unsigned char)s[2 * i + 1]);
        if (lo < 0) return false;
        pre[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

static void pre_hex(const uint8_t pre[8], char out[IR_HEX + 1])
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) { out[2 * i] = hx[pre[i] >> 4]; out[2 * i + 1] = hx[pre[i] & 0xF]; }
    out[IR_HEX] = '\0';
}

static size_t lower_bound(const ir_table_t *t, uint64_t h)
{
    size_t lo = 0, hi = t->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (t->e[mid].h < h) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static long find(const ir_table_t *t, uint64_t h)
{
    if (!t || !t->e) return -1;
    size_t i = lower_bound(t, h);
    return (i < t->n && t->e[i].h == h) ? (long)i : -1;
}

// Room for `cap` entries, asked of the heap before trying: on a device that
// matters more than the answer being slightly conservative.
static bool grow(ir_table_t *t, size_t cap)
{
    size_t need = cap * sizeof(ir_entry_t);
    if (heap_int_largest() < need + 256) return false;
    ir_entry_t *ne = realloc(t->e, need);
    if (!ne) return false;
    t->e = ne;
    t->cap = cap;
    return true;
}

static bool insert(ir_table_t *t, const ir_entry_t *e)
{
    if (t->n == t->cap && !grow(t, t->cap + GROW)) return false;
    size_t pos = lower_bound(t, e->h);
    memmove(&t->e[pos + 1], &t->e[pos], (t->n - pos) * sizeof(ir_entry_t));
    t->e[pos] = *e;
    t->n++;
    return true;
}

// --- load --------------------------------------------------------------------
ir_status_t ir_load(const char *path, size_t max, ir_table_t **out, long *bytes)
{
    if (bytes) *bytes = 0;
    ir_table_t *t = calloc(1, sizeof(*t));
    *out = t;
    if (!t) return IR_NOMEM;

    FILE *f = fopen(path, "r");
    if (!f) return IR_ABSENT;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (bytes) *bytes = sz;
    if (sz <= 0)            { fclose(f); return IR_EMPTY; }
    if ((size_t)sz >= max)  { fclose(f); return IR_TOO_BIG; }

    // Pass 1: is it a record at all, and how many entries does it hold? Costs
    // a second read of a small file and saves guessing the table's size.
    it_t   it;
    item_t *x = malloc(sizeof(item_t));
    if (!x) { fclose(f); t->oom = true; return IR_NOMEM; }
    size_t count = 0;
    int k;
    it_open(&it, f);
    while ((k = it_next(&it, x)) == 1) count++;
    if (k < 0) { free(x); fclose(f); return IR_MALFORMED; }

    if (!grow(t, count + SLACK)) {
        free(x);
        fclose(f);
        t->oom = true;
        return IR_NOMEM;
    }

    // Pass 2: the entries.
    fseek(f, 0, SEEK_SET);
    it_open(&it, f);
    while ((k = it_next(&it, x)) == 1) {
        if (!x->key_plain) continue;                     // cannot be written back as-is
        if (strcmp(x->key, IR_PACK_KEY) == 0) {
            if (!x->is_string && x->raw_fits && x->raw[0] == '{') {
                snprintf(t->pack, sizeof(t->pack), "%s", x->raw);
                t->has_pack = true;
            }
            continue;
        }
        ir_entry_t e = { .h = path_hash(x->key) };
        size_t vlen = x->is_string ? strlen(x->val) : 0;
        if (x->is_string && x->val_plain && (vlen == IR_HEX || vlen == 64) && hex_pre(x->val, e.pre)) {
            bool all_hex = true;
            for (size_t i = IR_HEX; i < vlen && all_hex; i++) all_hex = hexval((unsigned char)x->val[i]) >= 0;
            e.flags = all_hex ? ((vlen == IR_HEX) ? F_SHORT : 0) : F_BAD;
        } else {
            e.flags = F_BAD;
        }
        long have = find(t, e.h);
        if (have >= 0) t->e[have] = e;                   // a repeated key: the later one
        else if (!insert(t, &e)) { k = -2; break; }
    }
    free(x);
    fclose(f);
    if (k == -2) { t->n = 0; t->oom = true; return IR_NOMEM; }
    if (k < 0)   { t->n = 0; t->has_pack = false; return IR_MALFORMED; }  // changed between passes
    t->old_usable = true;
    return IR_OK;
}

void ir_free(ir_table_t *t)
{
    if (!t) return;
    for (size_t i = 0; i < t->n; i++) free(t->e[i].path);
    free(t->e);
    free(t);
}

size_t ir_count(const ir_table_t *t)
{
    if (!t) return 0;
    size_t n = 0;
    for (size_t i = 0; i < t->n; i++) if (!(t->e[i].flags & F_DELETED)) n++;
    return n;
}

size_t ir_pending(const ir_table_t *t) { return t ? t->pending : 0; }

// --- lookups and changes -----------------------------------------------------
int ir_match(const ir_table_t *t, const char *path, const char *sha, bool *short_form)
{
    if (short_form) *short_form = false;
    if (!path) return -1;
    long i = find(t, path_hash(path));
    if (i < 0 || (t->e[i].flags & F_DELETED)) return -1;
    const ir_entry_t *e = &t->e[i];
    if (short_form) *short_form = (e->flags & F_SHORT) != 0;
    uint8_t want[8];
    if ((e->flags & F_BAD) || !sha || strlen(sha) < IR_HEX || !hex_pre(sha, want)) return 0;
    return memcmp(e->pre, want, sizeof(want)) == 0 ? 1 : 0;
}

bool ir_has(const ir_table_t *t, const char *path)
{
    long i = path ? find(t, path_hash(path)) : -1;
    return i >= 0 && !(t->e[i].flags & F_DELETED);
}

bool ir_set(ir_table_t *t, const char *path, const char *sha)
{
    if (!t || t->oom || !path || !sha || strlen(sha) < IR_HEX) return false;
    uint8_t pre[8];
    if (!hex_pre(sha, pre)) return false;
    uint64_t h = path_hash(path);
    long i = find(t, h);
    if (i >= 0) {
        ir_entry_t *e = &t->e[i];
        memcpy(e->pre, pre, sizeof(pre));
        e->flags = (uint8_t)((e->flags & F_ADDED) | F_SHORT);   // clears BAD and DELETED
        return true;
    }
    char *copy = strdup(path);
    if (!copy) return false;
    ir_entry_t e = { .h = h, .flags = F_SHORT | F_ADDED, .path = copy };
    memcpy(e.pre, pre, sizeof(pre));
    if (!insert(t, &e)) { free(copy); return false; }
    t->pending++;
    return true;
}

void ir_del(ir_table_t *t, const char *path)
{
    long i = path ? find(t, path_hash(path)) : -1;
    if (i < 0) return;
    ir_entry_t *e = &t->e[i];
    if (e->flags & F_ADDED) {                            // never reached the file: just forget it
        free(e->path);
        memmove(e, e + 1, (t->n - (size_t)i - 1) * sizeof(ir_entry_t));
        t->n--;
        if (t->pending) t->pending--;
    } else {
        e->flags |= F_DELETED;
    }
}

bool ir_pack(const ir_table_t *t, char *json, size_t sz)
{
    if (json && sz) json[0] = '\0';
    if (!t || !t->has_pack) return false;
    if (json && sz) snprintf(json, sz, "%s", t->pack);
    return true;
}

bool ir_pack_set(ir_table_t *t, const char *json)
{
    if (!t) return false;
    if (!json) { t->has_pack = false; return true; }
    if (strlen(json) >= sizeof(t->pack) || json[0] != '{') return false;
    snprintf(t->pack, sizeof(t->pack), "%s", json);
    t->has_pack = true;
    return true;
}

// --- save --------------------------------------------------------------------
static bool put(FILE *f, const char *s, size_t n, size_t *total)
{
    *total += n;
    return fwrite(s, 1, n, f) == n;
}

static bool put_entry(FILE *f, bool *first, const char *key, const uint8_t pre[8], size_t *total)
{
    char hx[IR_HEX + 1];
    pre_hex(pre, hx);
    bool ok = (*first || put(f, ",", 1, total)) &&
              put(f, "\"", 1, total) && put(f, key, strlen(key), total) &&
              put(f, "\":\"", 3, total) && put(f, hx, IR_HEX, total) && put(f, "\"", 1, total);
    *first = false;
    return ok;
}

static bool put_pack(FILE *f, bool *first, const char *pack, size_t *total)
{
    bool ok = (*first || put(f, ",", 1, total)) &&
              put(f, "\"" IR_PACK_KEY "\":", sizeof("\"" IR_PACK_KEY "\":") - 1, total) &&
              put(f, pack, strlen(pack), total);
    *first = false;
    return ok;
}

ir_save_t ir_save(ir_table_t *t, const char *path, const char *tmp, size_t max, size_t *bytes)
{
    if (bytes) *bytes = 0;
    if (!t || t->oom) return IR_REFUSED_NOMEM;
    for (size_t i = 0; i < t->n; i++) t->e[i].flags &= (uint8_t)~F_WRITTEN;

    FILE *out = fopen(tmp, "w");
    if (!out) return IR_SAVE_FAILED;
    size_t total = 0;
    bool first = true, pack_done = false;
    bool ok = put(out, "{", 1, &total);

    // What was on flash, in its own order, with this table's answers.
    if (ok && t->old_usable) {
        FILE *in = fopen(path, "r");
        item_t *x = malloc(sizeof(item_t));
        if (!in || !x) {
            ok = false;
        } else {
            it_t it;
            int k = 0;
            it_open(&it, in);
            while (ok && (k = it_next(&it, x)) == 1) {
                if (!x->key_plain) continue;
                if (strcmp(x->key, IR_PACK_KEY) == 0) {
                    if (t->has_pack && !pack_done) { ok = put_pack(out, &first, t->pack, &total); pack_done = true; }
                    continue;
                }
                long i = find(t, path_hash(x->key));
                if (i < 0) continue;
                ir_entry_t *e = &t->e[i];
                if (e->flags & (F_DELETED | F_BAD | F_WRITTEN)) continue;
                ok = put_entry(out, &first, x->key, e->pre, &total);
                e->flags |= F_WRITTEN;
            }
            if (ok && k < 0) ok = false;                 // changed since it was read: keep it
        }
        free(x);
        if (in) fclose(in);
    }

    // Then what this run added, and the pack state if the file had none.
    for (size_t i = 0; ok && i < t->n; i++) {
        ir_entry_t *e = &t->e[i];
        if (!(e->flags & F_ADDED) || (e->flags & (F_DELETED | F_BAD | F_WRITTEN))) continue;
        ok = put_entry(out, &first, e->path, e->pre, &total);
        e->flags |= F_WRITTEN;
    }
    if (ok && t->has_pack && !pack_done) ok = put_pack(out, &first, t->pack, &total);
    ok = ok && put(out, "}", 1, &total);
    ok = (fclose(out) == 0) && ok;

    // Never write what cannot be read back: over the ceiling, keep the pack
    // state and drop the per-file cache. The price is a hash pass next time.
    bool slim = false;
    if (ok && total >= max) {
        slim = true;
        total = 0;
        first = true;
        out = fopen(tmp, "w");
        ok = out && put(out, "{", 1, &total);
        if (ok && t->has_pack) ok = put_pack(out, &first, t->pack, &total);
        ok = ok && put(out, "}", 1, &total);
        if (out) ok = (fclose(out) == 0) && ok;
    }

    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return IR_SAVE_FAILED;
    }

    // Committed. The table now describes the file.
    if (slim) {
        for (size_t i = 0; i < t->n; i++) free(t->e[i].path);
        t->n = 0;
    } else {
        size_t w = 0;
        for (size_t i = 0; i < t->n; i++) {
            ir_entry_t e = t->e[i];
            if (e.flags & F_DELETED) { free(e.path); continue; }
            if (e.flags & F_ADDED) { free(e.path); e.path = NULL; }
            e.flags &= (uint8_t)~(F_ADDED | F_WRITTEN);
            t->e[w++] = e;
        }
        t->n = w;
    }
    t->pending = 0;
    t->old_usable = true;
    if (bytes) *bytes = total;
    return slim ? IR_SAVED_SLIM : IR_SAVED;
}

// --- walk --------------------------------------------------------------------
int ir_each(const char *path, size_t max, void (*cb)(const char *key, void *ctx), void *ctx)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || (size_t)sz >= max) { fclose(f); return -1; }

    item_t *x = malloc(sizeof(item_t));
    if (!x) { fclose(f); return -1; }
    it_t it;
    int k, n = 0;
    it_open(&it, f);
    while ((k = it_next(&it, x)) == 1) {
        if (!x->key_plain || strcmp(x->key, IR_PACK_KEY) == 0) continue;
        n++;
        if (cb) cb(x->key, ctx);
    }
    free(x);
    fclose(f);
    return (k < 0) ? -1 : n;
}
