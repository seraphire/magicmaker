#include "binflag.h"
#include "audio.h"      // audio_fs_changed() - a binned clip leaves its folder
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include "esp_log.h"
#include "assets.h"     // assets_record_lists - is a pak/ file really a leftover

static const char *TAG = "binflag";

#define BIN_FULL    FSPATH_ROOT "/" BIN_REL
#define FLAGS_FULL  FSPATH_ROOT "/" FLAGS_REL
#define FLAGS_TMP   FLAGS_FULL ".new"
#define SEQ_DIGITS  6
#define SEQ_LIMIT   999999L

// Sized for the bin's own paths: the bin directory, a slash, an id, ".from.new".
#define BIN_PATH_MAX (sizeof(BIN_FULL) + 1 + BIN_ID_MAX + 12)

static void set_why(const char **why, const char *msg) { if (why) *why = msg; }

// Create a directory and every missing parent. Existing ones are fine.
static void mkdir_p(const char *full)
{
    char tmp[FSPATH_FULL_MAX + 16];
    snprintf(tmp, sizeof(tmp), "%s", full);
    for (char *s = tmp + 1; *s; s++) {
        if (*s == '/') { *s = '\0'; mkdir(tmp, 0777); *s = '/'; }
    }
    mkdir(tmp, 0777);
}

static void mkdir_parent(const char *full)
{
    char tmp[FSPATH_FULL_MAX + 16];
    snprintf(tmp, sizeof(tmp), "%s", full);
    char *slash = strrchr(tmp, '/');
    if (slash && slash != tmp) { *slash = '\0'; mkdir_p(tmp); }
}

bool bin_is_sidecar(const char *name)
{
    size_t n = name ? strlen(name) : 0;
    return n > 5 && strcmp(name + n - 5, ".from") == 0;
}

// The sequence number at the front of a bin entry (item or sidecar), or -1.
static long seq_of(const char *name)
{
    if (!name) return -1;
    for (int i = 0; i < SEQ_DIGITS; i++) if (!isdigit((unsigned char)name[i])) return -1;
    if (name[SEQ_DIGITS] != '-') return -1;
    return strtol(name, NULL, 10);
}

bool bin_id_ok(const char *id)
{
    if (!id || seq_of(id) < 0) return false;
    size_t n = strlen(id);
    if (n <= (size_t)SEQ_DIGITS + 1 || n >= BIN_ID_MAX) return false;
    for (size_t i = SEQ_DIGITS + 1; i < n; i++) {
        char c = id[i];
        if (!(isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-')) return false;
    }
    // Any file type: a leftover from pak/ can be a json as easily as a clip. Not
    // a sidecar, and not a temporary a power cut left mid-write.
    size_t idl = strlen(id);
    bool tmp = idl > 4 && strcmp(id + idl - 4, ".new") == 0;
    return !bin_is_sidecar(id) && !tmp;
}

// One pass over the bin: the highest sequence in use (items AND sidecars, so a
// sidecar left behind by a power cut still reserves its number), and the name
// of the oldest item. Nothing is collected - the bin can hold hundreds.
static void bin_scan(long *max_seq, char *oldest, size_t oldest_sz)
{
    *max_seq = 0;
    if (oldest && oldest_sz) oldest[0] = '\0';
    long min = -1;
    DIR *d = opendir(BIN_FULL);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        long s = seq_of(e->d_name);
        if (s < 0) continue;
        if (s > *max_seq) *max_seq = s;
        if (oldest && bin_id_ok(e->d_name) && (min < 0 || s < min)) {
            min = s;
            snprintf(oldest, oldest_sz, "%s", e->d_name);
        }
    }
    closedir(d);
}

// The last number handed out, kept in my/.bin/.next so it survives the bin
// being emptied or restored down to nothing. A dot name, so bin_scan (digits
// first) and bin_empty (sequence names only) both pass over it.
#define COUNTER_FULL     BIN_FULL "/.next"
#define COUNTER_TMP      BIN_FULL "/.next.new"

static long counter_read(void)
{
    FILE *f = fopen(COUNTER_FULL, "r");
    if (!f) return 0;
    char buf[16];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    long v = strtol(buf, NULL, 10);
    return (v > 0 && v <= SEQ_LIMIT) ? v : 0;
}

static void counter_write(long v)
{
    char buf[16];
    int n = snprintf(buf, sizeof(buf), "%ld", v);
    FILE *f = fopen(COUNTER_TMP, "w");
    if (!f) return;
    bool ok = fwrite(buf, 1, (size_t)n, f) == (size_t)n;
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(COUNTER_TMP, COUNTER_FULL) != 0) unlink(COUNTER_TMP);
}

bf_rc_t bin_move(const char *rel, char *id, size_t id_sz, const char **why)
{
    set_why(why, NULL);
    if (id && id_sz) id[0] = '\0';

    // Two kinds of thing go to the bin: a recording under my/, and a LEFTOVER
    // under pak/ - a file no installed pack lists, so no sync would restore it
    // (Ben, 13 Sep: leftovers are cleared through the bin, checked on the way in).
    char full[FSPATH_FULL_MAX];
    bool pak = rel && strncmp(rel, "pak/", 4) == 0;
    fspath_rc_t rc = fspath_check(rel, pak ? FSPATH_LEFTOVER : FSPATH_DELETE, full, sizeof(full), why);
    if (rc == FSPATH_BAD)    return BF_BAD;
    if (rc == FSPATH_DENIED) return BF_DENIED;
    if (strncmp(rel, BIN_REL "/", sizeof(BIN_REL)) == 0) {
        set_why(why, "already in the bin - delete it from there to remove it for good");
        return BF_DENIED;
    }

    struct stat st;
    if (stat(full, &st) != 0 || S_ISDIR(st.st_mode)) { set_why(why, "no such file"); return BF_NOT_FOUND; }

    if (pak) {
        // The same rule `audit` uses for an orphan, asked of the record a block
        // at a time. "Cannot tell" is a no: a damaged record is exactly what
        // once made 71 pack files look like orphans on magic2.
        int listed = assets_record_lists(rel);
        if (listed != 0) {
            set_why(why, listed > 0
                ? "the installed pack still lists this - a sync would put it back"
                : "the install record can't be read, so this can't be confirmed as a leftover");
            return BF_DENIED;
        }
    }

    mkdir_p(BIN_FULL);
    long max = 0;
    bin_scan(&max, NULL, 0);
    // The counter outranks the directory: an emptied or fully-restored bin has
    // no numbers left in it, and restarting at 1 would hand a page still
    // showing the old 000001 a different recording under the same id.
    long last = counter_read();
    if (last > max) max = last;
    if (max >= SEQ_LIMIT) { set_why(why, "the bin's numbering is full - empty the bin"); return BF_FULL; }

    const char *base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    char nid[BIN_ID_MAX];
    int n = snprintf(nid, sizeof(nid), "%06ld-%s", max + 1, base);
    if (n < 0 || (size_t)n >= sizeof(nid)) { set_why(why, "that name is too long for the bin"); return BF_BAD; }

    char dst[BIN_PATH_MAX], side[BIN_PATH_MAX + 16], stmp[BIN_PATH_MAX + 16];
    snprintf(dst,  sizeof(dst),  "%s/%s", BIN_FULL, nid);
    snprintf(side, sizeof(side), "%s.from", dst);
    snprintf(stmp, sizeof(stmp), "%s.from.new", dst);

    // Where it came from is written FIRST, whole, and only then is the file
    // moved. A power cut between the two leaves a sidecar with no item - which
    // bin_empty tidies - never an item with no way home.
    FILE *f = fopen(stmp, "w");
    if (!f) { set_why(why, "cannot write to the bin"); return BF_IO; }
    size_t rl = strlen(rel);
    bool ok = fwrite(rel, 1, rl, f) == rl;
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(stmp, side) != 0) {
        unlink(stmp);
        set_why(why, "cannot write to the bin");
        return BF_IO;
    }
    bool moved = rename(full, dst) == 0;
    audio_fs_changed();
    if (!moved) {
        unlink(side);
        set_why(why, "could not move the file into the bin");
        return BF_IO;
    }

    // After the move, so a failed move never burns a number. If this write
    // fails the item is still safe; the next move may reuse nothing in the bin,
    // because bin_scan still sees this item's number.
    counter_write(max + 1);
    ESP_LOGI(TAG, "binned %s as %s", rel, nid);
    if (id && id_sz) snprintf(id, id_sz, "%s", nid);
    return BF_OK;
}

bool bin_origin(const char *id, char *from, size_t sz)
{
    if (from && sz) from[0] = '\0';
    if (!bin_id_ok(id) || !from || sz < 2) return false;
    char side[BIN_PATH_MAX];
    snprintf(side, sizeof(side), "%s/%s.from", BIN_FULL, id);
    FILE *f = fopen(side, "r");
    if (!f) return false;
    size_t n = fread(from, 1, sz - 1, f);
    fclose(f);
    from[n] = '\0';
    while (n && (from[n - 1] == '\n' || from[n - 1] == '\r' || from[n - 1] == ' ')) from[--n] = '\0';
    return n > 0;
}

// The same take under the other extension. The resolver treats joe-0.wav and
// joe-0.mp3 as one clip, so restoring one beside the other is a duplicate take,
// not a free path.
static bool twin_exists(const char *full)
{
    char alt[FSPATH_FULL_MAX + 4];
    snprintf(alt, sizeof(alt), "%s", full);
    char *dot = strrchr(alt, '.');
    if (!dot) return false;
    if      (strcasecmp(dot, ".wav") == 0) strcpy(dot, ".mp3");
    else if (strcasecmp(dot, ".mp3") == 0) strcpy(dot, ".wav");
    else return false;
    struct stat st;
    return stat(alt, &st) == 0;
}

bf_rc_t bin_restore(const char *id, char *to, size_t to_sz, const char **why)
{
    set_why(why, NULL);
    if (to && to_sz) to[0] = '\0';
    if (!bin_id_ok(id)) { set_why(why, "not a bin item"); return BF_BAD; }

    char src[BIN_PATH_MAX];
    snprintf(src, sizeof(src), "%s/%s", BIN_FULL, id);
    struct stat st;
    if (stat(src, &st) != 0) { set_why(why, "no such item in the bin"); return BF_NOT_FOUND; }

    char from[FSPATH_REL_MAX + 2];
    if (!bin_origin(id, from, sizeof(from))) {
        set_why(why, "the bin has no record of where this came from");
        return BF_IO;
    }

    // The recorded origin is checked exactly like a client's path: a damaged
    // or hand-edited sidecar must not be able to put a file into sys/.
    char full[FSPATH_FULL_MAX];
    bool pak_origin = strncmp(from, "pak/", 4) == 0;
    if (fspath_check(from, pak_origin ? FSPATH_LEFTOVER : FSPATH_DELETE, full, sizeof(full), NULL) != FSPATH_OK
        || strncmp(from, BIN_REL "/", sizeof(BIN_REL)) == 0) {
        set_why(why, "the recorded origin is not somewhere a recording can go");
        return BF_BAD;
    }
    if (stat(full, &st) == 0 || twin_exists(full)) {
        set_why(why, "something is already at that path - a new take may have taken its place");
        return BF_CONFLICT;
    }

    mkdir_parent(full);
    bool moved = rename(src, full) == 0;
    audio_fs_changed();
    if (!moved) { set_why(why, "could not move the file back"); return BF_IO; }

    char side[BIN_PATH_MAX + 16];
    snprintf(side, sizeof(side), "%s.from", src);
    unlink(side);
    ESP_LOGI(TAG, "restored %s to %s", id, from);
    if (to && to_sz) snprintf(to, to_sz, "%s", from);
    return BF_OK;
}

bf_rc_t bin_delete(const char *id, const char **why)
{
    set_why(why, NULL);
    if (!bin_id_ok(id)) { set_why(why, "not a bin item"); return BF_BAD; }
    char path[BIN_PATH_MAX], side[BIN_PATH_MAX + 16];
    snprintf(path, sizeof(path), "%s/%s", BIN_FULL, id);
    snprintf(side, sizeof(side), "%s.from", path);
    if (unlink(path) != 0) { set_why(why, "no such item in the bin"); return BF_NOT_FOUND; }
    unlink(side);
    ESP_LOGI(TAG, "deleted %s from the bin for good", id);
    return BF_OK;
}

size_t bin_purge_for(size_t bytes_needed)
{
    size_t freed = 0;
    char oldest[BIN_ID_MAX];
    while (freed < bytes_needed) {
        long max;
        bin_scan(&max, oldest, sizeof(oldest));
        if (!oldest[0]) break;
        char path[BIN_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", BIN_FULL, oldest);
        struct stat st;
        size_t sz = (stat(path, &st) == 0) ? (size_t)st.st_size : 0;
        if (bin_delete(oldest, NULL) != BF_OK) break;      // cannot make progress
        freed += sz;
        ESP_LOGW(TAG, "made room: %s removed from the bin (%u bytes)", oldest, (unsigned)sz);
    }
    return freed;
}

int bin_empty(void)
{
    int removed = 0;
    char oldest[BIN_ID_MAX];
    for (;;) {
        long max;
        bin_scan(&max, oldest, sizeof(oldest));
        if (!oldest[0] || bin_delete(oldest, NULL) != BF_OK) break;
        removed++;
    }

    // Sidecars with no item: what a power cut between the two writes in
    // bin_move leaves. One at a time, re-reading the directory after each, so
    // nothing is removed from under a readdir in progress.
    for (;;) {
        char orphan[BIN_ID_MAX + 8] = "";
        DIR *d = opendir(BIN_FULL);
        if (!d) break;
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
            if (seq_of(e->d_name) >= 0) {
                // Bounded explicitly: a name this long is not one the bin wrote,
                // and its unlink below fails and ends the loop rather than spin.
                snprintf(orphan, sizeof(orphan), "%.*s", (int)sizeof(orphan) - 1, e->d_name);
                break;
            }
        closedir(d);
        if (!orphan[0]) break;
        char path[BIN_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", BIN_FULL, orphan);
        if (unlink(path) != 0) break;
    }
    if (removed) ESP_LOGW(TAG, "bin emptied: %d item(s) removed for good", removed);
    return removed;
}

// --- flags --------------------------------------------------------------------

// Lines from a file through fread, a block at a time. A line longer than the
// buffer is cut, and a cut line cannot equal a real path: those are shorter
// than the buffer by construction.
typedef struct { FILE *f; char buf[128]; size_t len, pos; bool eof; } lines_t;

static bool next_line(lines_t *r, char *out, size_t sz)
{
    size_t o = 0;
    bool any = false;
    for (;;) {
        if (r->pos >= r->len) {
            if (r->eof) break;
            r->len = fread(r->buf, 1, sizeof(r->buf), r->f);
            r->pos = 0;
            if (r->len == 0) { r->eof = true; break; }
        }
        char c = r->buf[r->pos++];
        any = true;
        if (c == '\n') break;
        if (c == '\r') continue;
        if (o + 1 < sz) out[o++] = c;
    }
    out[o] = '\0';
    return any;
}

bf_rc_t flag_set(const char *rel, bool on, const char **why)
{
    set_why(why, NULL);
    char full[FSPATH_FULL_MAX];
    bool pak = rel && strncmp(rel, "pak/", 4) == 0;
    // A pack file of any kind can be a leftover (pak/2/anim.json was one); a
    // system file only as audio, which is all sys/ holds.
    fspath_rc_t rc = fspath_check(rel, pak ? FSPATH_LEFTOVER : FSPATH_READ, full, sizeof(full), why);
    if (rc == FSPATH_BAD)    return BF_BAD;
    if (rc == FSPATH_DENIED) return BF_DENIED;
    if (!pak && strncmp(rel, "sys/", 4) != 0) {
        set_why(why, "only pack and system clips are flagged - a recording under my/ is simply deleted");
        return BF_DENIED;
    }

    mkdir_p(FSPATH_ROOT "/my");
    FILE *out = fopen(FLAGS_TMP, "w");
    if (!out) { set_why(why, "cannot write the flag list"); return BF_IO; }

    // Rewritten whole, a line at a time: every other flag copied across, this
    // one dropped, and added back at the end when it is being set.
    int kept = 0;
    bool ok = true;
    char line[FSPATH_REL_MAX + 8];
    FILE *in = fopen(FLAGS_FULL, "r");
    if (in) {
        lines_t r = { .f = in };
        while (next_line(&r, line, sizeof(line))) {
            if (!line[0] || strcmp(line, rel) == 0) continue;
            size_t l = strlen(line);
            ok = ok && fwrite(line, 1, l, out) == l && fwrite("\n", 1, 1, out) == 1;
            kept++;
        }
        fclose(in);
    }
    if (on) {
        if (kept >= FLAGS_MAX) {
            fclose(out);
            unlink(FLAGS_TMP);
            set_why(why, "the flag list is full (200) - clear some first");
            return BF_FULL;
        }
        size_t l = strlen(rel);
        ok = ok && fwrite(rel, 1, l, out) == l && fwrite("\n", 1, 1, out) == 1;
    }
    ok = (fclose(out) == 0) && ok;
    if (!ok || rename(FLAGS_TMP, FLAGS_FULL) != 0) {
        unlink(FLAGS_TMP);
        set_why(why, "cannot write the flag list");
        return BF_IO;
    }
    ESP_LOGI(TAG, "%s %s", on ? "flagged" : "unflagged", rel);
    return BF_OK;
}

int flag_each(void (*cb)(const char *rel, void *arg), void *arg)
{
    FILE *in = fopen(FLAGS_FULL, "r");
    if (!in) return 0;
    lines_t r = { .f = in };
    char line[FSPATH_REL_MAX + 8];
    int n = 0;
    while (next_line(&r, line, sizeof(line))) {
        if (!line[0]) continue;
        if (cb) cb(line, arg);
        n++;
    }
    fclose(in);
    return n;
}

bool flag_is(const char *rel)
{
    if (!rel) return false;
    FILE *in = fopen(FLAGS_FULL, "r");
    if (!in) return false;
    lines_t r = { .f = in };
    char line[FSPATH_REL_MAX + 8];
    bool found = false;
    while (!found && next_line(&r, line, sizeof(line))) found = (strcmp(line, rel) == 0);
    fclose(in);
    return found;
}
