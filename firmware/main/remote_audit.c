// ---------------------------------------------------------------------------
// remote_audit.c - see remote_audit.h. Pure stdio/POSIX, no ESP-IDF, no RAM
// ring: every note is one fixed-size record appended to the current file.
// ---------------------------------------------------------------------------
#include "remote_audit.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define REC_SIZE ((long)sizeof(remote_audit_rec_t))

static int  s_cur_n;         // whole records in REMOTE_AUDIT_PATH
static int  s_old_n;         // whole records in REMOTE_AUDIT_OLD_PATH
// Set when the current file ends in a partial record (power lost mid-append,
// or a short write): appending after it would misalign every later record,
// so the next note rotates first. Whole records before the tail still read.
static bool s_rotate_next;

static long file_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (long)st.st_size;
}

static int min_int(int a, int b) { return a < b ? a : b; }

static uint16_t crc16_update(uint16_t crc, const uint8_t *p, size_t n)
{
    while (n--) {
        crc ^= (uint16_t)(*p++ << 8);
        for (int b = 0; b < 8; b++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}

static uint16_t rec_crc(const remote_audit_rec_t *r)
{
    uint16_t crc = 0xFFFF;
    crc = crc16_update(crc, (const uint8_t *)&r->day, sizeof(r->day));
    crc = crc16_update(crc, (const uint8_t *)&r->minute, sizeof(r->minute));
    crc = crc16_update(crc, (const uint8_t *)r->text, sizeof(r->text));
    return crc;
}

// --- v2 ring file conversion ---------------------------------------------
#define LEGACY_MAGIC 0x52415532u   // "RAU2"
typedef struct { uint32_t magic; uint16_t count; uint16_t head; } legacy_hdr_t;
// v2's record layout: text at offset 6 (the new record puts crc there and
// text at 8). Same 88-byte size, so slot offsets match.
typedef struct {
    int32_t  day;
    uint16_t minute;
    char     text[REMOTE_AUDIT_TEXT_MAX];
} legacy_rec_t;

// Copies the ring oldest-first into a temp file, renames that to .old, then
// removes the ring. Every step is safe to repeat: a power cut before the
// rename leaves the ring (and a stray temp, removed first next time); after
// the rename but before the unlink, the next load converts the same ring
// again into the same .old. Nothing is appended before load returns.
static int convert_legacy(void)
{
    FILE *in = fopen(REMOTE_AUDIT_LEGACY_PATH, "rb");
    if (!in) return REMOTE_AUDIT_NO_LEGACY;

    legacy_hdr_t h;
    if (fread(&h, sizeof(h), 1, in) != 1 || h.magic != LEGACY_MAGIC ||
        h.count > REMOTE_AUDIT_MAX || h.head >= REMOTE_AUDIT_MAX) {
        fclose(in);
        unlink(REMOTE_AUDIT_LEGACY_PATH);
        return REMOTE_AUDIT_LEGACY_UNREADABLE;
    }

    unlink(REMOTE_AUDIT_TMP_PATH);
    FILE *out = fopen(REMOTE_AUDIT_TMP_PATH, "wb");
    bool ok = (out != NULL);
    int start = ((int)h.head - (int)h.count + REMOTE_AUDIT_MAX) % REMOTE_AUDIT_MAX;
    for (int k = 0; ok && k < h.count; k++) {
        int slot = (start + k) % REMOTE_AUDIT_MAX;
        legacy_rec_t lr;
        ok = fseek(in, (long)sizeof(h) + (long)slot * (long)sizeof(lr), SEEK_SET) == 0 &&
             fread(&lr, sizeof(lr), 1, in) == 1;
        if (!ok) break;
        remote_audit_rec_t r;
        memset(&r, 0, sizeof(r));
        r.day = lr.day;
        r.minute = lr.minute;
        memcpy(r.text, lr.text, sizeof(r.text));
        r.text[REMOTE_AUDIT_TEXT_MAX - 1] = 0;
        r.crc = rec_crc(&r);
        ok = fwrite(&r, sizeof(r), 1, out) == 1;
    }
    if (out) fclose(out);
    fclose(in);

    if (ok && rename(REMOTE_AUDIT_TMP_PATH, REMOTE_AUDIT_OLD_PATH) == 0) {
        unlink(REMOTE_AUDIT_LEGACY_PATH);
        return h.count;
    }
    unlink(REMOTE_AUDIT_TMP_PATH);
    return REMOTE_AUDIT_LEGACY_KEPT;
}

int remote_audit_load(void)
{
    s_cur_n = 0;
    s_old_n = 0;
    s_rotate_next = false;

    int result = convert_legacy();

    long cur = file_size(REMOTE_AUDIT_PATH);
    if (cur > 0) {
        s_cur_n = (int)(cur / REC_SIZE);
        if (cur % REC_SIZE) s_rotate_next = true;
    }
    long old = file_size(REMOTE_AUDIT_OLD_PATH);
    if (old > 0) s_old_n = (int)(old / REC_SIZE);
    return result;
}

void remote_audit_note_ts(int32_t day, uint16_t minute, const char *text)
{
    remote_audit_rec_t r;
    memset(&r, 0, sizeof(r));
    r.day = day;
    r.minute = minute;
    snprintf(r.text, sizeof(r.text), "%s", text ? text : "");
    r.crc = rec_crc(&r);

    if (s_rotate_next || s_cur_n >= REMOTE_AUDIT_MAX) {
        if (file_size(REMOTE_AUDIT_PATH) < 0) {
            // A power cut after the rename but before this file's first
            // append: .old already holds the previous records. Nothing to move.
            s_cur_n = 0;
            s_rotate_next = false;
        } else {
            bool torn = s_rotate_next;
            // Rename straight over .old first (LittleFS replaces the target
            // atomically); only if that fails, remove .old and try once more -
            // which also frees space if the disk is full. .old is never
            // deleted unless a rename actually needs it gone.
            bool renamed = rename(REMOTE_AUDIT_PATH, REMOTE_AUDIT_OLD_PATH) == 0;
            if (!renamed) {
                if (unlink(REMOTE_AUDIT_OLD_PATH) == 0) s_old_n = 0;
                renamed = rename(REMOTE_AUDIT_PATH, REMOTE_AUDIT_OLD_PATH) == 0;
            }
            if (renamed) {
                s_old_n = s_cur_n;
                s_cur_n = 0;
                s_rotate_next = false;
            } else if (torn) {
                // The file may end in a partial record (a short write - on
                // LittleFS that usually means the disk is full, which is also
                // when a rename fails). Appending after it would misalign
                // every later record, so drop THIS entry and retry the
                // rotation on the next note: a lost entry beats a corrupted
                // log. s_rotate_next stays set.
                return;
            }
            // A plain full file (ends on a record boundary) whose rename
            // failed: keep appending and retry next time - an over-full file
            // still reads correctly (get() indexes from its end).
        }
    }

    FILE *f = fopen(REMOTE_AUDIT_PATH, "ab");
    if (!f) return;
    bool ok = (fwrite(&r, sizeof(r), 1, f) == 1);
    if (fclose(f) != 0) ok = false;
    if (ok) s_cur_n++;
    else    s_rotate_next = true;   // may have left a partial record
}

int remote_audit_count(void)
{
    return min_int(s_cur_n, REMOTE_AUDIT_MAX) + min_int(s_old_n, REMOTE_AUDIT_MAX);
}

static bool read_rec_at(FILE *f, int idx, remote_audit_rec_t *out)
{
    bool ok = fseek(f, (long)idx * REC_SIZE, SEEK_SET) == 0 &&
              fread(out, sizeof(*out), 1, f) == 1;
    if (!ok) return false;
    if (out->crc != rec_crc(out)) {
        memset(out->text, 0, sizeof(out->text));
        snprintf(out->text, sizeof(out->text), "(damaged entry)");
    }
    return true;
}

static bool read_rec(const char *path, int idx, remote_audit_rec_t *out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    bool ok = read_rec_at(f, idx, out);
    fclose(f);
    return ok;
}

// Newest-first over one file: records n-1 .. n-vis. Returns entries delivered.
static int walk_file(const char *path, int n, int vis, int budget,
                     void (*fn)(const remote_audit_rec_t *, void *), void *ctx)
{
    if (vis <= 0 || budget <= 0) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    int done = 0;
    remote_audit_rec_t r;
    for (int k = 0; k < vis && done < budget; k++) {
        if (!read_rec_at(f, n - 1 - k, &r)) break;
        fn(&r, ctx);
        done++;
    }
    fclose(f);
    return done;
}

int remote_audit_foreach(int max, void (*fn)(const remote_audit_rec_t *r, void *ctx), void *ctx)
{
    if (!fn) return 0;
    int total = remote_audit_count();
    int budget = (max > 0 && max < total) ? max : total;
    int done = walk_file(REMOTE_AUDIT_PATH, s_cur_n, min_int(s_cur_n, REMOTE_AUDIT_MAX), budget, fn, ctx);
    done += walk_file(REMOTE_AUDIT_OLD_PATH, s_old_n, min_int(s_old_n, REMOTE_AUDIT_MAX), budget - done, fn, ctx);
    return done;
}

bool remote_audit_get(int i, remote_audit_rec_t *out)
{
    if (!out || i < 0) return false;
    // Newest records are at the END of each file; index from there, so a
    // file that grew past the cap (a failed rotation) still shows its newest.
    int cur_vis = min_int(s_cur_n, REMOTE_AUDIT_MAX);
    if (i < cur_vis) return read_rec(REMOTE_AUDIT_PATH, s_cur_n - 1 - i, out);
    int j = i - cur_vis;
    if (j < min_int(s_old_n, REMOTE_AUDIT_MAX)) return read_rec(REMOTE_AUDIT_OLD_PATH, s_old_n - 1 - j, out);
    return false;
}
