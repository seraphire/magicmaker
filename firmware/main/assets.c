#include "assets.h"
#include "audio.h"        // audio_fs_changed() - the clip folders' memory
#include "heapstat.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "cJSON.h"
#include "mbedtls/sha256.h"
#include "ota.h"          // ota_http_get - one HTTP fetch helper, not two
#include "verscmp.h"
#include "needhelp.h"
#include "app.h"          // app_media_mark_stale - the pack map outlives a sync
#include "config.h"       // STORAGE_LAYOUT - the tree this image carries
#include "esp_heap_caps.h" // heap figures in the log
#include "instrec.h"      // installed.json, a piece at a time
#include "namekeep.h"     // which name clips this device has any use for
#include "remote.h"        // remote_heavy_work_begin(), ESP_ERR_REMOTE_BUSY - see assets_sync_pack() below
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"   // assets_heavy_lock()'s recursive mutex

// Longest a sync waits for a clip to end before carrying on anyway.
#define SYNC_AUDIO_WAIT_MS 15000

static const char *TAG = "assets";

// See the www-local note in the fetch path below, and SHIPPING. RAM only: a
// development override that survived a reboot would eventually be the reason
// somebody's page never updated, months later, on a device nobody suspects.
static bool s_www_local = false;

bool assets_www_local(void)        { return s_www_local; }
void assets_set_www_local(bool on) { s_www_local = on; }

// The firmware version the last DEFERRED sync asked for; "" when nothing is
// being held back. RAM only - it is a fact about the last sync, not a setting,
// and the next sync is the authority on whether it is still true.
static char s_requires[24] = "";
static int  s_names_skipped;      // name clips this run left on the server (namekeep.h)

// The "needs a person" state is raised and cleared HERE rather than by each
// caller, because there is more than one caller - the periodic network task and
// the `sync-media` console command - and the first version only did it in one.
// The console sync then succeeded while the reader carried on asking for help
// about a problem it had just confirmed was gone. A fact belongs to the code
// that establishes it, not to whoever remembers to ask.
//
// A FAILED fetch deliberately changes nothing: unreachable is not "needs a
// person", and a previously known deferral is still true while the host is
// down. Only a sync that actually read the manifest gets an opinion.

#define MOUNT          "/spiffs"
#define INSTALLED_PATH MOUNT "/installed.json"
#define INSTALLED_TMP  MOUNT "/installed.json.new"
// Sanity cap on a manifest's file list. 128 rather than a rounder, smaller
// number because a complete bank is bigger than it looks: the countdown alone
// is a clip per number per unit, and the real device already carries 111 files.
// A cap a full pack can't fit under isn't a safety net, it's a bug. Crossing it
// REFUSES the document rather than trimming it - see sync_root, where the
// reasoning lives, and note that both publishing tools refuse at this same
// number, so a change here is a change in three places.
#define MAX_FILES      128
// Pack bookkeeping shares installed.json rather than adding a second state file
// - one atomic write, one thing to lose. It hangs off a key no file path can
// take (path_ok rejects it), so it can't collide with a tracked asset.
#define PACK_KEY       "_pack"
// A pack manifest carries no firmware section, but it carries every file: at
// ~105 bytes per compact entry, 128 files is ~13 KB. The buffer is freed before
// the downloads start, so this doesn't stack with the TLS session.
#define PACK_MAX       16384
#define FREE_SLACK     (64 * 1024)        // keep this much FS headroom spare

// --- small helpers ----------------------------------------------------------
static void to_hex(const unsigned char *in, size_t n, char *out)
{
    static const char *hx = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[i*2] = hx[in[i] >> 4]; out[i*2+1] = hx[in[i] & 0xF]; }
    out[n*2] = '\0';
}

// A manifest-supplied path must stay inside the FS and use a safe charset.
static bool path_ok(const char *p)
{
    if (!p || !*p || p[0] == '/') return false;
    if (strstr(p, "..")) return false;
    if (strcmp(p, "installed.json") == 0) return false;    // don't let it clobber our state
    if (strcmp(p, PACK_KEY) == 0) return false;            // reserved: pack state lives under this key
    for (const char *c = p; *c; c++) {
        if (!(isalnum((unsigned char)*c) || *c == '/' || *c == '.' || *c == '-' || *c == '_'))
            return false;
    }
    return true;
}

// The floor: assets a manifest may never retire, however it is spelled.
//
// `chime` is where every unresolvable cue lands (#57), and `Program/` is how
// the device asks for help - the prompts that explain Wi-Fi setup, a failed
// update, and the fact that it needs a hand. A pack that removes either leaves
// a device that cannot tell anyone what is wrong with it, and the removal
// arrives from the network, on hardware in someone else's house.
//
// A floor a download can take away is not a floor. `remove` is otherwise
// deliberately trusted (it is the only way to retire a baked-in file), so the
// exception is narrow and stated rather than general.
//
// Matched on the STEM, so chime.wav, chime.mp3 and chime-2.mp3 are all covered
// - the pooling rules mean a pack could otherwise retire the variants and
// leave a `chime` id that resolves to nothing.
static bool is_protected(const char *p)
{
    // The whole point of sys/: the floor is a PLACE, not a list of names. A
    // system sound added later is covered without touching this check, and
    // there is no way to spell a path that smuggles one past it.
    if (strncmp(p, "sys/", 4) == 0) return true;

    // my/ is not the floor, but it is the one thing here that cannot be got
    // back. Everything else a manifest retires can be re-downloaded; a clip
    // somebody recorded of their own child saying a name exists nowhere else,
    // and a feed has no business naming it at all.
    if (strncmp(p, "my/", 3) == 0) return true;

    return false;
}

// mkdir -p for the directory part of a full "/spiffs/a/b/file" path.
static void ensure_parent_dirs(const char *fullpath)
{
    char tmp[192];
    strncpy(tmp, fullpath, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    for (char *s = tmp + 1; *s; s++) {                     // skip the leading '/'
        if (*s == '/') { *s = '\0'; mkdir(tmp, 0777); *s = '/'; }
    }
    audio_fs_changed();
}

static size_t fs_free_bytes(void)
{
    size_t total = 0, used = 0;
    if (esp_littlefs_info("storage", &total, &used) != ESP_OK) return 0;
    return (total > used) ? (total - used) : 0;
}

// --- installed.json (path -> sha256 we currently have) ----------------------
//
// A CACHE, NOT THE TRUTH - see file_sha256() below, which is what makes that
// true. Losing this record costs re-hashing the bank, never a re-download, so
// every degradation here is a slowdown rather than a data loss.
//
// THE CEILING IS REAL AND IT HAS TEETH. This was `sz < 16384` with no `else`,
// so a record one byte over read back as "nothing is installed" - no log, no
// warning, nothing. Measured on 20 Aug against the shipping tree: **15,448
// bytes for 167 files, 936 bytes of headroom - about ten files.** The audio
// still to be recorded (the anniversary set, the trip's `during` set, the
// disclosure line, two trip tails) is comfortably more than ten.
//
// And the failure is self-perpetuating, which is what makes it worth this much
// comment. Once the record reads empty the `_pack` short-circuit never fires,
// so every six-hourly check re-hashes the whole bank, re-adds every entry, and
// writes the same oversized document straight back. Forever, silently, on
// hardware nobody can attach a cable to - and `assets_pack_version()` reports
// EMPTY the whole time, so the one number that would have shown it is the
// number that lies.
//
// Three rules now:
//   1. Every way this can fail says so. Oversize, out of memory and malformed
//      are three different problems and were one silent `return {}`.
//   2. `_pack` outranks the per-file cache. If the document will not fit, the
//      version state is kept and the per-file entries are dropped - the sync
//      then costs a hash pass instead of losing track of which pack it applied.
//   3. Nothing is written that cannot be read back. A save that would exceed
//      the ceiling degrades to rule 2 rather than producing a file whose next
//      load is the silent failure above.
#define INSTALLED_MAX  24576                       // read/write ceiling
#define INSTALLED_WARN (INSTALLED_MAX * 3 / 4)     // start complaining here

// 13 Sep 2026: THE CEILING WAS NOT THE LIMIT - THE HEAP WAS. A 243-file pack
// made the record 22,420 bytes, under the ceiling, and magic2 still lost it:
// the parsed tree, the manifest being applied and the print buffer do not fit
// together in what a sync leaves (low-water ~600 bytes). The print failed and
// installed_save() returned without a word; the next load's parse failed and
// was reported as corruption; and the empty record that load returned was then
// SAVED over the real one, one manifest at a time - 174 of 243 tracked, 71
// false orphans, and a re-hash every boot, while the sync said "all verified".
//
// So, a fourth and fifth rule:
//   4. The record keeps a PREFIX of each hash, REC_HEX characters. It is a
//      cache of "these bytes are already here", confirmed by hashing the file
//      on any doubt, so 64 bits decide nothing on their own. The record roughly
//      halves (243 files: 22,420 -> ~10,800 bytes) and its tree with it. A
//      full hash left by an older build still matches, and is shortened the
//      next time that file is confirmed.
//   5. A record that could not be read FOR LACK OF MEMORY is never saved over.
//      The load says so, the save refuses, and the next sync with room reads
//      the record that was there all along. Only a record that is really
//      malformed is rebuilt.
#define REC_HEX        16
#define REC_ENTRY_EST  44        // bytes per record entry, measured on the 243-file pack
static bool s_installed_oom = false;   // the LAST load gave up for lack of memory

// Heap as a sync sees it. Logged at the start and end of every manifest, so the
// next time memory is the problem the log says so instead of a parse error.
static void heap_note(const char *what)
{
    ESP_LOGI(TAG, "%s: heap %u free, %u largest block, %u low-water", what,
             (unsigned)heap_int_free(),
             (unsigned)heap_int_largest(),
             (unsigned)heap_int_lowwater());
}

// Whether the LAST installed_load() actually read the record, as opposed to
// handing back an empty object because it could not. The sync path does not
// care - every failure above degrades to a hash pass - but assets_receipt()
// does: "no receipt" and "could not read the receipt" go out over telemetry
// as different things, and only one of them is allowed to be a value.
static bool s_installed_ok = true;

// --- is this text JSON at all? ------------------------------------------------
// cJSON_Parse returns NULL for malformed text AND for running out of memory
// part-way through building the tree, and the two need opposite answers: a
// malformed record is rebuilt, a record that merely could not be read this time
// must be left alone (rule 5). The heap check before the parse cannot settle it
// - on magic2 it passed, the parse then ran out, and the record was rebuilt from
// one file and saved over the real one.
//
// So a failed parse asks this: a syntax check that allocates nothing. Well-formed
// text that did not parse was memory. Depth-capped, since the record is a flat
// object with one small nested value and anything deeper is not ours.
#define JW_DEPTH 16

static const char *jw_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

static const char *jw_string(const char *p)          // p at the opening quote
{
    for (p++; *p != '"'; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\0' || c < 0x20) return NULL;
        if (c != '\\') continue;
        p++;
        if (*p == 'u') {
            for (int i = 1; i <= 4; i++) if (!isxdigit((unsigned char)p[i])) return NULL;
            p += 4;
        } else if (*p == '\0' || !strchr("\"\\/bfnrt", *p)) {
            return NULL;
        }
    }
    return p + 1;
}

static const char *jw_number(const char *p)
{
    if (*p == '-') p++;
    if (*p == '0') p++;
    else if (*p >= '1' && *p <= '9') while (isdigit((unsigned char)*p)) p++;
    else return NULL;
    if (*p == '.') {
        p++;
        if (!isdigit((unsigned char)*p)) return NULL;
        while (isdigit((unsigned char)*p)) p++;
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        if (!isdigit((unsigned char)*p)) return NULL;
        while (isdigit((unsigned char)*p)) p++;
    }
    return p;
}

static const char *jw_value(const char *p, int depth)
{
    if (depth > JW_DEPTH) return NULL;
    p = jw_ws(p);
    if (*p == '"') return jw_string(p);
    if (*p == '{' || *p == '[') {
        char close = (*p == '{') ? '}' : ']';
        bool object = (*p == '{');
        p = jw_ws(p + 1);
        if (*p == close) return p + 1;
        for (;;) {
            if (object) {
                if (*p != '"' || !(p = jw_string(p))) return NULL;
                p = jw_ws(p);
                if (*p != ':') return NULL;
                p++;
            }
            if (!(p = jw_value(p, depth + 1))) return NULL;
            p = jw_ws(p);
            if (*p == close) return p + 1;
            if (*p != ',') return NULL;
            p = jw_ws(p + 1);
        }
    }
    if (strncmp(p, "true", 4) == 0)  return p + 4;
    if (strncmp(p, "false", 5) == 0) return p + 5;
    if (strncmp(p, "null", 4) == 0)  return p + 4;
    return jw_number(p);
}

bool assets_json_well_formed(const char *s)
{
    if (!s) return false;
    const char *p = jw_value(s, 0);
    return p && *jw_ws(p) == '\0';
}

// 15 Sep 2026: THE RECORD IS NO LONGER PARSED WHOLE. cJSON's tree of a 244-file
// record cost ~30 KB of small allocations plus the text in one block, at the
// moment the boot sync already holds a manifest, and a quiet boot on magic2 hit
// 180 bytes of heap. instrec.c streams it instead and keeps a table of ~24 bytes
// per file. Rules 1-5 above still hold; they are now kept by the status codes
// below. PSRAM stays reserved for the voice assistant, so this is the fix.
static ir_table_t *installed_load(void)
{
    // Reading the record is a run of flash reads, and every flash read pauses
    // the other core too - the decoder with it (bench, 14 Dec: one 231 ms
    // stall, 7 dropouts, right here). Let a playing clip finish first.
    audio_wait_quiet(SYNC_AUDIO_WAIT_MS);
    s_installed_ok = true;
    s_installed_oom = false;
    ir_table_t *t = NULL;
    long sz = 0;
    switch (ir_load(INSTALLED_PATH, INSTALLED_MAX, &t, &sz)) {
    case IR_OK:
        if (sz > INSTALLED_WARN)
            ESP_LOGW(TAG, "installed.json is %ld of %d bytes - roughly %ld "
                          "more files before the cache stops fitting",
                     sz, INSTALLED_MAX, (INSTALLED_MAX - sz) / REC_ENTRY_EST);
        break;
    case IR_ABSENT:                                        // first run: not a fault
        break;
    case IR_EMPTY:
        ESP_LOGW(TAG, "installed.json is empty - treating the bank as unknown");
        break;
    case IR_TOO_BIG:
        // The one that used to be silent.
        ESP_LOGE(TAG, "installed.json is %ld bytes, over the %d ceiling - the "
                      "file cache is being ignored and every sync will re-hash "
                      "the bank until it is rebuilt", sz, INSTALLED_MAX);
        s_installed_ok = false;
        break;
    case IR_MALFORMED:
        // Malformed means the TEXT: the reader allocates nothing while it
        // decides, so running out of memory can no longer masquerade as this.
        ESP_LOGE(TAG, "installed.json did not parse - it will be rebuilt "
                      "(heap %u free, %u largest block)",
                 (unsigned)heap_int_free(),
                 (unsigned)heap_int_largest());
        s_installed_ok = false;
        break;
    case IR_NOMEM:
        // Rule 5. Not a parse error and not corruption: say which, and make
        // sure nothing this run does replaces the record we could not read.
        ESP_LOGE(TAG, "installed.json (%ld bytes) not read: heap %u free, %u largest block - "
                      "that is memory, not corruption; the record on flash is left alone",
                 sz, (unsigned)heap_int_free(),
                 (unsigned)heap_int_largest());
        s_installed_ok = false;
        s_installed_oom = true;
        break;
    }
    return t;
}

// True when the record on flash now matches the table. Every false is logged.
//
// Streamed by instrec.c: the old file is copied into the new one with this
// run's changes applied, so no allocation bigger than one small entry is ever
// needed - heap fragmentation cannot stop a save (the 13 Sep failure, where a
// whole-record print needed a block twice the record's size and got 3,316 B).
static bool installed_save(ir_table_t *t)
{
    size_t bytes = 0;
    // A save erases flash, which stalls everything running from it - the
    // audio decoder included. Let a clip finish first (bounded: a reader
    // played on a loop must still get its record written).
    audio_wait_quiet(SYNC_AUDIO_WAIT_MS);
    switch (ir_save(t, INSTALLED_PATH, INSTALLED_TMP, INSTALLED_MAX, &bytes)) {
    case IR_SAVED:
        if (bytes > INSTALLED_WARN)
            ESP_LOGW(TAG, "installed.json at %u of %d bytes", (unsigned)bytes, INSTALLED_MAX);
        return true;
    case IR_SAVED_SLIM:
        // Rule 3: keep the pack state, drop the per-file cache, and say so - a
        // hash pass next sync is a price; forgetting which pack version applied
        // is a fault.
        ESP_LOGE(TAG, "installed.json would be over the %d ceiling - "
                      "keeping the pack version and dropping the per-file cache", INSTALLED_MAX);
        return true;
    case IR_REFUSED_NOMEM:
        ESP_LOGE(TAG, "installed.json NOT saved: it could not be read for lack of memory, "
                      "and saving now would replace it with this run's entries alone");
        return false;
    case IR_SAVE_FAILED:
    default:
        ESP_LOGE(TAG, "installed.json NOT saved: short write - keeping the old one");
        return false;
    }
}

// Files recorded this run but not yet on flash keep their path text in RAM
// until the next save. A reflash-and-adopt run records every file, so it saves
// every REC_FLUSH_AT of them rather than holding a bank's worth of paths.
#define REC_FLUSH_AT 32

static void installed_set(ir_table_t *t, const char *path, const char *sha)
{
    if (!ir_set(t, path, sha)) {
        if (!s_installed_oom)
            ESP_LOGW(TAG, "installed.json: no memory to record %s - it is re-hashed next time", path);
        return;
    }
    if (ir_pending(t) >= REC_FLUSH_AT) installed_save(t);
}

// --- streaming download with on-the-fly sha256 ------------------------------
typedef struct { FILE *f; mbedtls_sha256_context sha; size_t written; bool err; } dl_ctx_t;

static esp_err_t dl_event(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_DATA) {
        dl_ctx_t *c = (dl_ctx_t *)e->user_data;
        if (c && !c->err && c->f && e->data_len > 0) {
            if (fwrite(e->data, 1, e->data_len, c->f) != (size_t)e->data_len) { c->err = true; return ESP_FAIL; }
            mbedtls_sha256_update(&c->sha, (const unsigned char *)e->data, e->data_len);
            c->written += e->data_len;
        }
    }
    return ESP_OK;
}

// Download `url` to `tmp`, hashing as it writes; verify the hash matches
// `expect_hex` (case-insensitive) before returning OK. Deletes `tmp` on any
// failure so no partial/corrupt file survives.
static esp_err_t download_verify(const char *url, const char *tmp, const char *expect_hex)
{
    FILE *f = fopen(tmp, "wb");
    if (!f) { ESP_LOGE(TAG, "cannot open %s for write", tmp); return ESP_FAIL; }

    dl_ctx_t c = { .f = f, .written = 0, .err = false };
    mbedtls_sha256_init(&c.sha);
    mbedtls_sha256_starts(&c.sha, 0);                      // 0 = SHA-256 (not 224)

    esp_http_client_config_t cfg = {
        .url               = url,
        .event_handler     = dl_event,
        .user_data         = &c,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = 20000,
        // Same reason as the firmware download: a redirect to a signed CDN link
        // (GitHub releases, S3, ...) overflows the default 512-byte TX buffer.
        .buffer_size       = 2048,
        .buffer_size_tx    = 2048,
    };
    esp_http_client_handle_t cl = esp_http_client_init(&cfg);
    esp_err_t r = cl ? esp_http_client_perform(cl) : ESP_FAIL;
    int code = cl ? esp_http_client_get_status_code(cl) : -1;
    if (cl) esp_http_client_cleanup(cl);

    unsigned char digest[32];
    mbedtls_sha256_finish(&c.sha, digest);
    mbedtls_sha256_free(&c.sha);
    fclose(f);

    if (r != ESP_OK || code != 200 || c.err) {
        ESP_LOGE(TAG, "download %s failed (err=%s http=%d io_err=%d)",
                 url, esp_err_to_name(r), code, c.err);
        unlink(tmp);
        return ESP_FAIL;
    }

    char got[65];
    to_hex(digest, 32, got);
    if (expect_hex && *expect_hex && strcasecmp(got, expect_hex) != 0) {
        ESP_LOGE(TAG, "sha256 mismatch for %s: got %.16s.. want %.16s..", tmp, got, expect_hex);
        unlink(tmp);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "fetched %s (%u bytes, sha ok)", url, (unsigned)c.written);
    return ESP_OK;
}

// Hash a file already on flash. Returns false if it can't be read at all.
//
// This is what lets installed.json be a *cache* rather than the only truth.
// The record and the files can disagree - `idf.py flash` rewrites the storage
// partition, so a reflash wipes the record while leaving every file intact, and
// the device would otherwise re-download a bank it already has, byte for byte.
// The bytes on disk are the fact; the record is just a way to avoid re-reading
// them.
static bool file_sha256(const char *fullpath, char out_hex[65])
{
    FILE *f = fopen(fullpath, "rb");
    if (!f) return false;

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);

    // 512 at a time: this runs on the network task's stack, and the point is to
    // be cheap enough that checking is never the expensive option.
    unsigned char buf[512];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        mbedtls_sha256_update(&sha, buf, n);

    bool ok = !ferror(f);
    unsigned char digest[32];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    fclose(f);

    if (ok) to_hex(digest, 32, out_hex);
    return ok;
}

// --- one file --------------------------------------------------------------
// Returns: 1 = downloaded, 0 = already up to date (skipped), -1 = failed.
// ---------------------------------------------------------------------------
// Retiring a file a pack stopped listing - the tombstone.
//
// THE PROBLEM. The `remove` list is the only way a pack retires a file, and it
// is the right mechanism: "delete anything not in files" would let a partial or
// wrong manifest wipe the device's audio. But a publisher that simply DROPS a
// path says nothing, and the file then lives on the reader forever - taking
// flash, and still audible, because a clip is found by scanning directories
// rather than by consulting the record. A line somebody retired still plays.
//
// BEN'S DESIGN (19 Sep 2026), and it is better than deleting:
//
//   "flag obsolete files and maybe not remove them but treat them as being in
//    a recycle bin... we reserve removal until there is some sort of pressure?
//    Then if another file brings it back, it's just removing the tombstone?"
//
// So retiring is a RENAME, not an unlink: `x.mp3` becomes `x.mp3.gone`.
//
// That one move does all of it. Every scanner in the firmware matches on the
// final extension - `.wav` or `.mp3`, nothing else (sounds.c:176, sounds.c:386,
// countdown.c:641) - so a tombstoned clip is instantly inaudible with no change
// to any player. The bytes are still there, so bringing it back is a rename and
// costs no download. Nothing is destroyed until the flash is actually short,
// which is the only moment the space is worth more than the file.
//
// It is also power-cut safe by construction, which is why there is no index and
// no flag file: a rename either happened or it did not, and the FILESYSTEM is
// the record of what is retired. There is no second copy of the truth to get
// out of step with the first.
// ---------------------------------------------------------------------------
// How far a filesystem walk will represent a path. Shared by the audit and by
// the reclaim below, which walk the same tree under the same rules.
#define AUDIT_REL_MAX  160
#define AUDIT_NAME_MAX 64

#define TOMB_EXT     ".gone"
#define TOMB_EXT_LEN 5

// Never retire more than this share of the record in one run. A safety net
// against a code path nobody thought of - a document that parsed to nothing, a
// run that believed it was clean while having read almost nothing. Retiring is
// reversible, but a device that silently went quiet in another state is not a
// thing to find out about later. Over the line it retires NOTHING and says so.
#define TOMB_MAX_SHARE 4          // at most a quarter of the record...
#define TOMB_MIN_ALLOW 4          // ...but always allow at least this many

// The floor is not a rounding convenience, it is the rule the share alone gets
// wrong. Found by the coordinator, 19 Sep, when every "should retire" case
// failed and every "should not" passed: one file dropped from a three-file pack
// IS more than a quarter, exactly, so a cap stated purely as a share cannot
// express "a small pack dropped one clip". A six-clip cue pack that retires one
// is an ordinary shape, and without this it would be refused - and refused with
// an error telling the publisher to publish again, which would send somebody
// looking for a manifest fault that does not exist. The share is there to catch
// a manifest that has gone wrong WHOLESALE; a handful of files was never the
// thing it was guarding against.

static bool tomb_path(const char *rel, char *out, size_t sz)
{
    int n = snprintf(out, sz, MOUNT "/%s" TOMB_EXT, rel);
    return n > 0 && (size_t)n < sz;
}

// Retire `rel`: rename it aside. False if it was not there to retire.
static bool tomb_put(const char *rel)
{
    char live[192], gone[192];
    if (snprintf(live, sizeof(live), MOUNT "/%s", rel) >= (int)sizeof(live)) return false;
    if (!tomb_path(rel, gone, sizeof(gone))) return false;

    struct stat st;
    if (stat(live, &st) != 0) return false;            // already gone: nothing to do
    unlink(gone);                                      // an older tombstone of the same path
    bool moved = rename(live, gone) == 0;
    audio_fs_changed();                                // a clip just left its folder
    if (!moved) {
        ESP_LOGW(TAG, "could not retire %s (errno %d)", rel, errno);
        return false;
    }
    return true;
}

// Bring `rel` back if it is only retired. Called before the disk is hashed, so
// a pack that lists a file again gets it back for the price of a rename - the
// bytes never left, and the hash check that follows still has the last word.
static bool tomb_take(const char *rel)
{
    char live[192], gone[192];
    if (snprintf(live, sizeof(live), MOUNT "/%s", rel) >= (int)sizeof(live)) return false;
    if (!tomb_path(rel, gone, sizeof(gone))) return false;

    struct stat st;
    if (stat(live, &st) == 0)  return false;           // present: not our business
    if (stat(gone, &st) != 0)  return false;           // no tombstone either
    bool moved = rename(gone, live) == 0;
    audio_fs_changed();                                // and this one came back
    if (!moved) {
        ESP_LOGW(TAG, "could not restore %s (errno %d)", rel, errno);
        return false;
    }
    ESP_LOGI(TAG, "restored from the bin: %s (%u B, no download)", rel, (unsigned)st.st_size);
    return true;
}

// --- what this run has seen -------------------------------------------------
// The set of paths every document in ONE pack run listed, as 64-bit hashes of
// the path text. Only the pack path fills it; a lone document sync leaves it
// closed, and nothing is ever retired on the strength of a partial view.
//
// Hashes and not the text: 270 paths is about 2 KB this way and about 16 KB the
// other, and this is allocated during a sync, which is where this project's
// heap has always been tightest. A 64-bit collision would keep one abandoned
// file, never retire a live one, and instrec.c accepts the same odds for the
// same reason.
static uint64_t *s_seen;
static size_t    s_seen_n, s_seen_cap;
static bool      s_seen_open;

static uint64_t path_hash(const char *s)
{
    uint64_t h = 1469598103934665603ULL;               // FNV-1a
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

static void seen_begin(void)
{
    s_seen_n = 0;
    s_seen_cap = 64;
    s_seen = malloc(s_seen_cap * sizeof(*s_seen));
    s_seen_open = (s_seen != NULL);                    // no memory: no retiring
}

static void seen_end(void)
{
    free(s_seen);
    s_seen = NULL;
    s_seen_n = s_seen_cap = 0;
    s_seen_open = false;
}

static void seen_add(const char *rel)
{
    if (!s_seen_open) return;
    if (s_seen_n == s_seen_cap) {
        size_t cap = s_seen_cap * 2;
        uint64_t *g = realloc(s_seen, cap * sizeof(*g));
        if (!g) { s_seen_open = false; return; }       // a partial set retires nothing
        s_seen = g; s_seen_cap = cap;
    }
    s_seen[s_seen_n++] = path_hash(rel);
}

static bool seen_has(const char *rel)
{
    uint64_t h = path_hash(rel);
    for (size_t i = 0; i < s_seen_n; i++) if (s_seen[i] == h) return true;
    return false;
}

// --- pressure: the only thing that actually destroys a retired file ---------
// Ben: "we reserve removal until there is some sort of pressure". So a
// tombstone is kept indefinitely and reclaimed here, at the one moment the
// space is worth more than the file - a download that will not otherwise fit.
//
// NO ORDERING. The my/ bin purges oldest-first because those are a household's
// own recordings and the newest mistake is the one most likely to be undone.
// These are not that: every tombstone is a file the current pack does not list,
// so they are equally expendable, and a sequence number would be state to keep
// correct for no decision it would change.
//
// Bounded walk, one directory entry at a time, no allocation beyond a path -
// the same rule the rest of this file works under.
#define TOMB_WALK_DEPTH 6

static void tomb_reclaim_walk(const char *rel, int depth, size_t want, size_t *freed)
{
    if (depth == 0) audio_wait_quiet(SYNC_AUDIO_WAIT_MS);   // flash reads, see installed_load()
    if (depth > TOMB_WALK_DEPTH || *freed >= want) return;

    // Joined with memcpy and an explicit length check, not snprintf, for the
    // reason audit_walk gives: -Wformat-truncation cannot prove a bound on
    // `rel + d_name` and fails the build, and a truncated join here would name
    // a DIFFERENT file - which for a function whose job is unlink() is not a
    // cosmetic difference.
    size_t rlen = strlen(rel);
    if (rlen >= AUDIT_REL_MAX) return;

    char full[sizeof(MOUNT) + AUDIT_REL_MAX + 2];
    memcpy(full, MOUNT, sizeof(MOUNT) - 1);
    full[sizeof(MOUNT) - 1] = '/';
    memcpy(full + sizeof(MOUNT), rel, rlen + 1);

    DIR *d = opendir(full);
    if (!d) return;

    struct dirent *e;
    while (*freed < want && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;

        size_t nlen = strlen(e->d_name);
        if (nlen == 0 || nlen >= AUDIT_NAME_MAX) continue;
        if (rlen + 1 + nlen >= AUDIT_REL_MAX) continue;

        char child[AUDIT_REL_MAX];
        memcpy(child, rel, rlen);
        child[rlen] = '/';
        memcpy(child + rlen + 1, e->d_name, nlen + 1);

        char childfull[sizeof(MOUNT) + AUDIT_REL_MAX + 2];
        memcpy(childfull, MOUNT, sizeof(MOUNT) - 1);
        childfull[sizeof(MOUNT) - 1] = '/';
        memcpy(childfull + sizeof(MOUNT), child, rlen + 1 + nlen + 1);

        struct stat st;
        if (stat(childfull, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { tomb_reclaim_walk(child, depth + 1, want, freed); continue; }

        if (nlen <= TOMB_EXT_LEN ||
            strcmp(e->d_name + nlen - TOMB_EXT_LEN, TOMB_EXT) != 0) continue;

        if (unlink(childfull) == 0) {
            audio_fs_changed();
            *freed += (size_t)st.st_size;
            ESP_LOGW(TAG, "reclaimed %s (%u B) - the flash needed the room",
                     child, (unsigned)st.st_size);
        }
    }
    closedir(d);
}

// Destroy retired files until `want` bytes have been recovered. Returns what it
// actually got, which may be nothing: an empty bin is the normal case.
static size_t tomb_reclaim(size_t want)
{
    // Every root a tombstone can appear under. pak/ is where the sweep works;
    // www/ and Program/ are reachable through a published `remove`. sys/ and
    // my/ are absent because is_protected() refuses to retire them at all, so
    // there is nothing of theirs to reclaim.
    static const char *const ROOTS[] = { "pak", "www", "Program" };
    size_t freed = 0;
    for (size_t i = 0; i < sizeof(ROOTS) / sizeof(ROOTS[0]) && freed < want; i++)
        tomb_reclaim_walk(ROOTS[i], 0, want, &freed);
    if (freed) ESP_LOGW(TAG, "reclaimed %u B from retired files", (unsigned)freed);
    return freed;
}

static int sync_one(const char *base_url, cJSON *entry, ir_table_t *installed, bool force)
{
    cJSON *jp   = cJSON_GetObjectItem(entry, "path");
    cJSON *jsha = cJSON_GetObjectItem(entry, "sha256");
    cJSON *jby  = cJSON_GetObjectItem(entry, "bytes");
    if (!cJSON_IsString(jp) || !cJSON_IsString(jsha)) {
        ESP_LOGW(TAG, "asset entry missing path/sha256 - skipping");
        return -1;
    }
    const char *path = jp->valuestring;
    const char *sha  = jsha->valuestring;
    if (!path_ok(path)) { ESP_LOGW(TAG, "unsafe asset path '%s' - skipping", path); return -1; }

    // This run has now SEEN this path, whatever happens to it below - listed is
    // listed, and a file that was up to date is every bit as current as one
    // just downloaded. Only the whole-pack path opens this set; see seen_begin.
    seen_add(path);

    // A name clip nobody on this device is called. Not fetched, and not a
    // failure: the run stays clean, so the version and the receipt are claimed
    // exactly as before. Marked SEEN above on purpose - retire_unlisted() must
    // not count these against its share cap; names_sweep() clears them instead,
    // by the positive rule rather than by absence. See namekeep.h.
    if (!namekeep_wanted(path)) {
        s_names_skipped++;
        ESP_LOGD(TAG, "not a name used here, skipped: %s", path);
        return 0;
    }

    // Development override: leave a hand-flashed web page alone.
    //
    // www/index.html is pinned to the release tag (see SHIPPING), so a flashed
    // page is normally downloaded back over within seconds - correct in the
    // field, and it makes page work cost a release per iteration. This is the
    // escape hatch: off by default, never set on a shipped device, and shown in
    // `status` so it can never be a silent explanation for a stale page.
    if (assets_www_local() && strncmp(path, "www/", 4) == 0) {
        ESP_LOGW(TAG, "www-local: keeping the local %s", path);
        return 0;                       // "already current" - not an error
    }

    // Already have this exact content, according to the record?
    //
    // Under `force` this fast path is skipped entirely, and that is the whole
    // difference between the two modes. The record can be wrong in BOTH
    // directions: it can forget files that are present (a reflash wipes it),
    // and it can remember files that are gone (deleted through the web UI, or
    // lost to a corrupt filesystem). The version short-circuit alone only
    // covered the first. Trusting this entry is what made a deleted sound
    // invisible to a sync run specifically to get it back.
    // A prefix written by this build, or a full hash an older one left. Anything
    // else is not a match, and costs a hash of the file, never a wrong answer.
    bool short_form = false;
    int  listed = ir_match(installed, path, sha, &short_form);
    if (!force && listed == 1) {
        ESP_LOGD(TAG, "up to date: %s", path);
        return 0;
    }

    // Ask the disk. The bytes are the fact; the record is only a way to avoid
    // re-reading them.
    //
    // Bounded by construction in the normal case: only files that were *about*
    // to be downloaded get hashed, so the check costs a local read where the
    // alternative was a TLS handshake and a transfer. Under `force` every file
    // is hashed - measured at about five seconds for the full 111-file bank,
    // against seven minutes to re-download it.
    // Listed again after being retired? Take it out of the bin first. The
    // rename is all it costs - the bytes never left - and the hash check
    // immediately below still has the last word on whether they are the right
    // ones. Reached only when the record did NOT short-circuit above, which is
    // guaranteed for a retired file: retiring drops its record entry.
    // Real work from here on - a hash, a rename, a download, a write. Step
    // around a clip that is playing rather than through it: the read lock and
    // the flash erases are what made start-up speech stutter.
    audio_wait_quiet(SYNC_AUDIO_WAIT_MS);
    tomb_take(path);

    char full[192];
    snprintf(full, sizeof(full), MOUNT "/%s", path);
    char have_hex[65];
    if (file_sha256(full, have_hex) && strcasecmp(have_hex, sha) == 0) {
        // Re-recorded when absent, different, or still an old full hash.
        if (listed != 1 || !short_form) {
            ESP_LOGI(TAG, "already on flash, adopting: %s", path);
            installed_set(installed, path, sha);
        }
        return 0;
    }

    // Free-space guard (best effort; needs the "bytes" hint).
    if (cJSON_IsNumber(jby)) {
        size_t need = (size_t)jby->valuedouble + FREE_SLACK;
        size_t have = fs_free_bytes();
        if (need > have) {
            // Before giving up: the bin is holding files this pack no longer
            // lists, and THIS is the pressure that was being waited for. Ask
            // for what is missing plus the slack again, so one reclaim is
            // usually enough for the files that follow as well.
            if (tomb_reclaim(need - have + FREE_SLACK) > 0) have = fs_free_bytes();
        }
        if (need > have) {
            ESP_LOGE(TAG, "no room for %s (need ~%u, free %u) - skipping",
                     path, (unsigned)need, (unsigned)have);
            return -1;
        }
    }

    char url[320], dst[192], tmp[200];
    snprintf(url, sizeof(url), "%s%s", base_url, path);
    snprintf(dst, sizeof(dst), MOUNT "/%s", path);
    snprintf(tmp, sizeof(tmp), "%s.new", dst);

    ensure_parent_dirs(dst);
    if (download_verify(url, tmp, sha) != ESP_OK) return -1;

    bool moved = rename(tmp, dst) == 0;                    // atomic replace on LittleFS
    if (!moved) unlink(tmp);
    audio_fs_changed();                                    // a new or replaced clip
    if (!moved) {
        ESP_LOGE(TAG, "rename %s -> %s failed", tmp, dst);
        return -1;
    }
    installed_set(installed, path, sha);
    installed_save(installed);                             // persist per-file, so a crash resumes
    ESP_LOGI(TAG, "installed asset: %s", path);
    return 1;
}

// --- public: sync the whole "assets" section --------------------------------
// Apply the "assets" section of an already-parsed manifest. Does NOT take
// ownership of `root` - the caller frees it. Split out so the pack path can
// drop the raw JSON buffer before the downloads (and their TLS session) begin.
static esp_err_t sync_root(cJSON *root, int *n_updated, bool force)
{
    if (n_updated) *n_updated = 0;

    cJSON *assets = cJSON_GetObjectItem(root, "assets");
    if (!cJSON_IsObject(assets))                           // firmware-only manifest: nothing to do
        return ESP_OK;
    cJSON *base  = cJSON_GetObjectItem(assets, "base_url");
    cJSON *files = cJSON_GetObjectItem(assets, "files");

    // files is optional (a "remove"-only manifest is valid); base_url is only
    // required when there are files to fetch.
    int count = cJSON_IsArray(files) ? cJSON_GetArraySize(files) : 0;
    if (count > 0 && !cJSON_IsString(base)) {
        ESP_LOGW(TAG, "assets has files but no base_url");
        return ESP_FAIL;
    }
    // Over the cap: refuse the whole document, apply nothing, and say so.
    //
    // This used to take the first MAX_FILES entries and report success, which
    // is the failure mode this project keeps having to hunt - a wrong answer
    // wearing a right one's clothes. Two things make it worse here than in the
    // general case. The files that get dropped are whichever ones sorted LAST,
    // so the selection is made by cJSON's array order and by nobody. And the
    // next thing to travel down this path is the v1 -> v2 filesystem migration,
    // onto a device with no serial port in somebody else's house: a truncated
    // migration reports "applied", records its version so the next check
    // short-circuits, and leaves a partial audio tree that nothing will ever go
    // back and finish.
    //
    // Refusing is recoverable in a way truncating is not. The version is not
    // claimed, so every later check retries, and the fix is to republish the
    // document - split it across `include`s, which is exactly what that
    // mechanism is for and what a full bank already does.
    //
    // Both publishing tools already refuse at this same 128 - make-pack.ps1:190
    // for the document and :249 for each set, make-migration-pack.py:353/:383,
    // which SPLITS a 166-file tree across includes for exactly this reason and
    // says in its own comments that it cannot depend on the device complaining.
    // Now the device agrees with them instead of quietly disagreeing. That
    // matters because a tool is not always in the loop: a hand-edited manifest,
    // and later a feed, produce documents nobody ran a script over.
    if (count > MAX_FILES) {
        ESP_LOGE(TAG, "manifest lists %d assets, over the %d cap - refusing the whole document "
                      "(split it with \"include\"); nothing applied", count, MAX_FILES);
        return ESP_ERR_ASSETS_TOO_MANY_FILES;
    }

    ir_table_t *installed = installed_load();
    heap_note("asset sync start");
    int updated = 0, failed = 0, skipped = 0, removed = 0;

    for (int i = 0; i < count; i++) {
        int r = sync_one(base->valuestring, cJSON_GetArrayItem(files, i), installed, force);
        if (r == 1) updated++;
        else if (r == 0) skipped++;
        else failed++;
    }

    // Optional "remove": retire files no longer needed (incl. baked-in ones).
    // Explicit list, NOT "delete anything not in files" - a partial/wrong
    // manifest must never be able to wipe the device's audio.
    cJSON *rm = cJSON_GetObjectItem(assets, "remove");
    if (cJSON_IsArray(rm)) {
        cJSON *it;
        cJSON_ArrayForEach(it, rm) {
            if (!cJSON_IsString(it)) continue;
            const char *path = it->valuestring;
            if (!path_ok(path)) { ESP_LOGW(TAG, "unsafe remove path '%s' - skipping", path); continue; }
            if (is_protected(path)) {
                ESP_LOGW(TAG, "refusing to remove protected asset '%s'", path);
                continue;
            }

            // RETIRED, not destroyed - the same treatment a file gets when a
            // pack simply stops listing it (see the tombstone section above).
            //
            // These two used to disagree: an unreviewed drop got a recoverable
            // tombstone while an explicitly published `remove` was permanent,
            // which is backwards, and the audit was telling operators to reach
            // for the destructive one. The reading that justified it - that a
            // person reviewed this, so deletion is the point - does not survive
            // contact with how removals are actually produced: the publisher
            // DIFFS two packs and emits the list itself, so nobody reviewed
            // these any more closely than the dropped ones.
            //
            // Ben's rule holds for both: "we reserve removal until there is
            // some sort of pressure". Nothing here frees a byte, and nothing
            // needs to - the free-space guard in sync_one reclaims tombstones
            // before it gives up, so the space is still there for the download
            // that actually needs it.
            bool gone = tomb_put(path);
            ir_del(installed, path);                       // drop tracking either way
            if (gone) { removed++; ESP_LOGI(TAG, "retired to the bin: %s (recoverable)", path); }
            else ESP_LOGD(TAG, "remove: %s was not there", path);
        }
    }

    heap_note("asset sync end");
    bool recorded = installed_save(installed);
    ir_free(installed);

    ESP_LOGI(TAG, "asset sync: %d updated, %d up-to-date, %d removed, %d failed%s",
             updated, skipped, removed, failed,
             recorded ? "" : " - files are on flash but the RECORD WAS NOT SAVED (see above)");
    if (n_updated) *n_updated = updated;
    return failed ? ESP_FAIL : ESP_OK;
}

esp_err_t assets_sync_json(const char *manifest_json, int *n_updated)
{
    if (n_updated) *n_updated = 0;
    cJSON *root = cJSON_Parse(manifest_json);
    if (!root) { ESP_LOGW(TAG, "manifest is not valid JSON"); return ESP_FAIL; }
    esp_err_t r = sync_root(root, n_updated, false);
    cJSON_Delete(root);
    return r;
}

// --- audio packs (a manifest of their own, at their own URL) ----------------
// A manifest's "layout" claim, or 0 when it makes none / an unusable one. The
// range check is not pedantry: the number becomes a shift count in
// assets_receipt(), and a manifest is a document from the network.
static int layout_claim(const cJSON *n)
{
    if (!cJSON_IsNumber(n)) return 0;
    int l = n->valueint;
    return (l >= 1 && l <= ASSETS_LAYOUT_MAX) ? l : 0;
}

// `layout` (optional) receives what the receipt claims, 0 for no claim.
// Reads `s_installed_ok` as a side effect - see assets_receipt().
static void pack_state_get(char *url, size_t usz, char *ver, size_t vsz, int *layout)
{
    if (url && usz) url[0] = '\0';
    if (ver && vsz) ver[0] = '\0';
    if (layout) *layout = 0;

    // Only the small _pack object is parsed; the table around it is freed first.
    ir_table_t *inst = installed_load();
    char pj[IR_PACK_MAX];
    bool have = ir_pack(inst, pj, sizeof(pj));
    ir_free(inst);
    cJSON *p = have ? cJSON_Parse(pj) : NULL;
    if (cJSON_IsObject(p)) {
        cJSON *u = cJSON_GetObjectItem(p, "url");
        cJSON *v = cJSON_GetObjectItem(p, "version");
        if (url && usz && cJSON_IsString(u)) { strncpy(url, u->valuestring, usz - 1); url[usz - 1] = '\0'; }
        if (ver && vsz && cJSON_IsString(v)) { strncpy(ver, v->valuestring, vsz - 1); ver[vsz - 1] = '\0'; }
        if (layout) *layout = layout_claim(cJSON_GetObjectItem(p, "layout"));
    }
    cJSON_Delete(p);
}

// Read-modify-write, deliberately separate from the sync's own save: the file
// list must be persisted per file (so an interrupted sync resumes), whereas the
// version may only be claimed once the whole pack landed. Merging the two would
// mean recording "version 4 applied" partway through applying it.
//
// The layout claim travels with the version, by the same clean-run-only path
// and for the same reason: "this flash now holds a layout-2 tree" is exactly
// as true as "version 4 applied", and exactly as false part-way through.
// Absent from the manifest means absent here - no claim, which is the safe
// reading, not a claim of 0.
static void pack_state_set(const char *url, const char *ver, int layout)
{
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "url", url);
    cJSON_AddStringToObject(p, "version", ver);
    if (layout > 0) cJSON_AddNumberToObject(p, "layout", layout);
    // Which names this run kept. A different set next time - somebody added,
    // an alias typed - must not short-circuit on "same version". See namekeep.h.
    char names[17];
    namekeep_fingerprint(names);
    if (names[0]) cJSON_AddStringToObject(p, "names", names);
    char *txt = cJSON_PrintUnformatted(p);
    cJSON_Delete(p);

    ir_table_t *inst = installed_load();
    if (!txt || !ir_pack_set(inst, txt))
        ESP_LOGE(TAG, "installed.json: pack state for %s not recorded (no memory, or longer than %d bytes)",
                 ver ? ver : "?", IR_PACK_MAX - 1);
    else
        installed_save(inst);
    ir_free(inst);
    free(txt);
}

// The name set the last clean run was made with, "" when it filtered nothing.
static void pack_state_names(char out[17])
{
    out[0] = '\0';
    ir_table_t *inst = installed_load();
    char pj[IR_PACK_MAX];
    bool have = ir_pack(inst, pj, sizeof(pj));
    ir_free(inst);
    cJSON *p = have ? cJSON_Parse(pj) : NULL;
    cJSON *n = cJSON_IsObject(p) ? cJSON_GetObjectItem(p, "names") : NULL;
    if (cJSON_IsString(n)) snprintf(out, 17, "%s", n->valuestring);
    cJSON_Delete(p);
}

const char *assets_pack_requires(void) { return s_requires; }

void assets_pack_version(char *out, size_t sz)
{
    pack_state_get(NULL, 0, out, sz, NULL);
}

// See assets.h for the three sources and why each is the one it is. Nothing
// here is cached: the answer is rebuilt from the record and the filesystem on
// every call, so it cannot outlive a sync, a reflash, or a deleted file.
// A witness is a regular file at `stem` + ".wav" or ".mp3". Both, because the
// audio path plays either (audio_resolve) and a tree may hold either.
static bool witness_file(const char *stem)
{
    static const char *const ext[] = { ".wav", ".mp3" };
    for (size_t i = 0; i < sizeof(ext) / sizeof(ext[0]); i++) {
        char p[96];
        snprintf(p, sizeof(p), "%s%s", stem, ext[i]);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) return true;
    }
    return false;
}

void assets_receipt(assets_receipt_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));

    pack_state_get(NULL, 0, out->version, sizeof(out->version), &out->layout);
    out->readable = s_installed_ok;
    if (!out->readable) {
        // Say nothing rather than "none": the record is there and unreadable,
        // and the pack it names may well have applied. The version is blank
        // so no caller can mistake it for a value.
        out->version[0] = '\0';
        out->layout = 0;
    }

    unsigned m = 0;

    // What the last clean run said it built.
    if (out->layout >= 1 && out->layout <= ASSETS_LAYOUT_MAX) m |= ASSETS_LAYOUT_BIT(out->layout);

    // Each tree by its one unambiguous witness, as a FILE: a directory that a
    // pack once wrote into and nothing ever removes would set the bit forever.
    // Layout 2 is probed too, not taken from STORAGE_LAYOUT - an OTA'd unit
    // runs this image on storage it never flashed (see assets.h).
    if (witness_file(ASSETS_LAYOUT1_WITNESS)) m |= ASSETS_LAYOUT_BIT(1);
    if (witness_file(ASSETS_LAYOUT2_WITNESS)) m |= ASSETS_LAYOUT_BIT(2);

    out->layouts = m;
}

// Resolve an include against its parent's URL and apply it.
//
// Relative paths are resolved against the parent manifest's directory, so a
// pack moves host without editing every include. An absolute URL is honoured as
// given - occasionally useful, and refusing it would be arbitrary since the
// parent document is already trusted to name files.
static esp_err_t sync_include(const char *parent_url, const char *ref, int *n_updated)
{
    if (n_updated) *n_updated = 0;
    if (!ref || !ref[0]) return ESP_OK;
    if (strstr(ref, "..")) { ESP_LOGW(TAG, "include escapes its base: %s", ref); return ESP_FAIL; }

    char sub[256];
    if (strncmp(ref, "http://", 7) == 0 || strncmp(ref, "https://", 8) == 0) {
        snprintf(sub, sizeof(sub), "%s", ref);
    } else {
        const char *slash = strrchr(parent_url, '/');
        int dirlen = slash ? (int)(slash - parent_url) : (int)strlen(parent_url);
        snprintf(sub, sizeof(sub), "%.*s/%s", dirlen, parent_url, ref);
    }

    char *json = malloc(PACK_MAX);
    if (!json) {
        // Said out loud: this returned ESP_FAIL silently, so a sub-pack failed
        // with no reason in the log (seen with remote support fragmenting the
        // heap, 15 Sep 2026). Retried next cycle like any other failure.
        ESP_LOGW(TAG, "sub-pack buffer alloc failed (%u B, largest block %u): %s",
                 (unsigned)PACK_MAX, (unsigned)heap_int_largest(), sub);
        return ESP_FAIL;
    }
    int n = ota_http_get(sub, json, PACK_MAX);
    if (n <= 0) { ESP_LOGW(TAG, "sub-pack fetch failed: %s", sub); free(json); return ESP_FAIL; }

    cJSON *root = cJSON_Parse(json);
    free(json);
    if (!root) { ESP_LOGW(TAG, "sub-pack is not valid JSON: %s", sub); return ESP_FAIL; }

    // Always force inside a sub-pack: the version short-circuit belongs to the
    // top-level document, and a sub-pack carries no version of its own to
    // compare. Its files are checked against flash, which is cheap.
    esp_err_t r = sync_root(root, n_updated, true);
    cJSON_Delete(root);
    ESP_LOGI(TAG, "sub-pack %s: %d file(s) updated", ref, n_updated ? *n_updated : 0);
    return r;
}

// Whether a pack sync (including the installed.json load/re-hash it can
// trigger above) is running right now - added for remote.c, which must not
// start a connection or allocate its buffers while this heap-heavy path is
// active (a hardware run measured low-water heap at 4 KB during it). Set for
// the entire duration of assets_sync_pack() below; nothing about the parse
// path itself changes.
static volatile bool s_sync_busy = false;
bool assets_sync_busy(void) { return s_sync_busy; }

// ---------------------------------------------------------------------------
// After a CLEAN whole-pack run: retire what the pack stopped listing.
//
// The condition is not "a sync happened" - it is that every document in the
// pack was fetched, parsed and applied with nothing failing, which is the same
// bar the version claim already has to clear. Anything less and the set of
// paths this run saw is a partial view of the pack, and a partial view is
// exactly how an abandonment and a missed sub-pack look identical.
//
// Scoped to pak/ for the reason the orphan audit gives: pak/ is populated by
// manifests and by nothing else, so a recorded file there that no document
// lists really has been abandoned. sys/ is the floor and my/ is the household's
// own recordings; neither is a manifest's to account for, and is_protected()
// refuses both anyway.
//
// Nothing is deleted. Each file is renamed aside and dropped from the record,
// which is what makes the next publish that lists it again free.
// ---------------------------------------------------------------------------
typedef struct {
    ir_table_t *t;
    int         n;          // retired
    int         skipped;    // over the share cap, or refused
    size_t      bytes;
} retire_ctx_t;

static void retire_one(const char *key, void *ctx)
{
    retire_ctx_t *c = ctx;
    if (strncmp(key, "pak/", 4) != 0) return;     // only where manifests write
    if (is_protected(key))            return;     // belt and braces
    if (seen_has(key))                return;     // the pack still lists it

    char full[192];
    struct stat st;
    size_t sz = 0;
    if (snprintf(full, sizeof(full), MOUNT "/%s", key) < (int)sizeof(full) &&
        stat(full, &st) == 0)
        sz = (size_t)st.st_size;

    if (tomb_put(key)) {
        ir_del(c->t, key);
        c->n++;
        c->bytes += sz;
        ESP_LOGI(TAG, "retired to the bin: %s (%u B, recoverable)", key, (unsigned)sz);
    } else {
        // Recorded but not on disk: the record is simply stale. Drop the entry
        // so the audit stops carrying it, and do not count it as a retirement.
        ir_del(c->t, key);
        c->skipped++;
    }
}

// The same test as retire_one's, with nothing done about it - so the cap below
// is judged on the whole picture rather than discovered halfway through.
static void retire_count(const char *key, void *ctx)
{
    retire_ctx_t *c = ctx;
    if (strncmp(key, "pak/", 4) != 0) return;
    if (is_protected(key))            return;
    if (seen_has(key))                return;
    c->n++;
}

static void retire_unlisted(void)
{
    audio_wait_quiet(SYNC_AUDIO_WAIT_MS);   // a directory walk: flash reads, see installed_load()
    if (!s_seen_open || s_seen_n == 0) return;    // no view, or an empty one

    ir_table_t *t = installed_load();
    if (!t) return;

    // The share cap needs the size of the record BEFORE anything is dropped.
    size_t total = ir_count(t);
    if (total == 0) { ir_free(t); return; }

    // Count first, act second, so the cap is judged on the whole picture rather
    // than discovered halfway through.
    retire_ctx_t probe = { .t = NULL };
    ir_each(INSTALLED_PATH, INSTALLED_MAX, retire_count, &probe);

    size_t cap = total / TOMB_MAX_SHARE;
    if (cap < TOMB_MIN_ALLOW) cap = TOMB_MIN_ALLOW;
    if (probe.n > 0 && (size_t)probe.n > cap) {
        ESP_LOGE(TAG, "refusing to retire: %d of %u recorded files are unlisted, "
                      "over this run's limit of %u. NOTHING was retired. Either "
                      "the pack really did drop them all, in which case publish "
                      "it again and this will pass, or a document is wrong or "
                      "was not read.", probe.n, (unsigned)total, (unsigned)cap);
        ir_free(t);
        return;
    }
    if (probe.n == 0) { ir_free(t); return; }

    retire_ctx_t c = { .t = t };
    ir_each(INSTALLED_PATH, INSTALLED_MAX, retire_one, &c);
    if (c.n || c.skipped) {
        installed_save(t);
        ESP_LOGI(TAG, "pack no longer lists %d file(s): retired to the bin "
                      "(%u B, kept until the flash needs the room)%s",
                 c.n, (unsigned)c.bytes,
                 c.skipped ? " - and some stale record entries dropped" : "");
    }
    ir_free(t);
}

// --- name clips nobody here is called ---------------------------------------
// Ben, 3 Dec 2026: names that drop out must actually clear, not linger. The
// record-driven retire above cannot do it alone - a leftover from an older pack
// (the bench's deloris.mp3) is not in the record at all - so this walks the
// name directories themselves and retires every clip namekeep says is unused.
//
// Retired, not destroyed: the same bin as every other pack file, reclaimed when
// a download needs the room, and restored for a rename if the name comes back
// (an alias typed again, a person re-added). Only after a CLEAN run, and only
// under pak/ - my/ is never touched (is_protected, and the path never matches).
typedef struct { ir_table_t *t; int n; size_t bytes; } sweep_ctx_t;

static void sweep_dir(const char *rel, sweep_ctx_t *c)
{
    char full[192];
    if (snprintf(full, sizeof(full), MOUNT "/%s", rel) >= (int)sizeof(full)) return;
    DIR *d = opendir(full);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char clip[192];
        if (snprintf(clip, sizeof(clip), "%s/%s", rel, e->d_name) >= (int)sizeof(clip)) continue;
        if (namekeep_wanted(clip) || is_protected(clip)) continue;   // not a clip, or wanted
        char cf[200];
        struct stat st;
        size_t sz = 0;
        if (snprintf(cf, sizeof(cf), MOUNT "/%s", clip) < (int)sizeof(cf) && stat(cf, &st) == 0)
            sz = (size_t)st.st_size;
        if (tomb_put(clip)) {
            if (c->t) ir_del(c->t, clip);
            c->n++;
            c->bytes += sz;
            ESP_LOGI(TAG, "retired to the bin: %s (%u B) - nobody here is called that", clip, (unsigned)sz);
        }
    }
    closedir(d);
}

static void names_sweep(void)
{
    audio_wait_quiet(SYNC_AUDIO_WAIT_MS);   // a directory walk: flash reads, see installed_load()
    if (!namekeep_ready()) return;

    DIR *pd = opendir(MOUNT "/pak");
    if (!pd) return;
    sweep_ctx_t c = { .t = installed_load() };
    struct dirent *pe;
    while ((pe = readdir(pd)) != NULL) {
        if (pe->d_name[0] == '.') continue;
        char rel[96];
        snprintf(rel, sizeof(rel), "pak/%.40s/name", pe->d_name);
        sweep_dir(rel, &c);

        char sets[96], full[128];
        snprintf(sets, sizeof(sets), "pak/%.40s/set", pe->d_name);
        snprintf(full, sizeof(full), MOUNT "/%s", sets);
        DIR *sd = opendir(full);
        if (!sd) continue;
        struct dirent *se;
        while ((se = readdir(sd)) != NULL) {
            if (se->d_name[0] == '.') continue;
            char srel[160];
            if (snprintf(srel, sizeof(srel), "%s/%.40s/name", sets, se->d_name) < (int)sizeof(srel))
                sweep_dir(srel, &c);
        }
        closedir(sd);
    }
    closedir(pd);

    if (c.n) {
        if (c.t) installed_save(c.t);
        app_media_mark_stale();                  // the boot-time map listed them
        ESP_LOGI(TAG, "%d name clip(s) nobody here is called retired to the bin (%u B)",
                 c.n, (unsigned)c.bytes);
    }
    ir_free(c.t);
}

static esp_err_t assets_sync_pack_impl(const char *url, const char *cur_fw,
                                       int *n_updated, bool *deferred, bool force)
{
    if (n_updated) *n_updated = 0;
    if (deferred) *deferred = false;

    // No pack configured: nothing can be held back, so nothing to ask about.
    if (!url || !url[0]) { needhelp_clear(HELP_PACK_FW); return ESP_OK; }

    char *json = malloc(PACK_MAX);
    if (!json) {
        ESP_LOGW(TAG, "pack buffer alloc failed (%u B, largest block %u): %s",
                 (unsigned)PACK_MAX, (unsigned)heap_int_largest(), url);
        return ESP_FAIL;
    }

    int n = ota_http_get(url, json, PACK_MAX);
    if (n <= 0) { ESP_LOGW(TAG, "pack fetch failed: %s", url); free(json); return ESP_FAIL; }

    cJSON *root = cJSON_Parse(json);
    free(json);                                            // parsed: the raw text is dead weight
    json = NULL;
    if (!root) { ESP_LOGW(TAG, "pack is not valid JSON"); return ESP_FAIL; }

    // Firmware floor. DEFERRED, not failed - see assets.h.
    cJSON *req = cJSON_GetObjectItem(root, "requires_fw");
    if (cJSON_IsString(req) && cur_fw && version_cmp(cur_fw, req->valuestring) < 0) {
        ESP_LOGW(TAG, "pack needs firmware %s (running %s) - skipping until we qualify",
                 req->valuestring, cur_fw);
        snprintf(s_requires, sizeof(s_requires), "%s", req->valuestring);
        if (deferred) *deferred = true;
        needhelp_set(HELP_PACK_FW, s_requires, true);
        cJSON_Delete(root);
        return ESP_OK;
    }
    s_requires[0] = '\0';      // we qualify: nothing is being held back

    // Who lives here, read fresh: it decides which name clips this run fetches
    // and whether "same version" is still the same answer.
    namekeep_refresh();
    s_names_skipped = 0;
    // Only OUR reason. It used to clear the lot, which quietly cancelled the
    // clock's "I have lost track of the date" every time a pack synced.
    needhelp_clear(HELP_PACK_FW);

    // Version short-circuit. Only meaningful paired with the URL it came from,
    // and only sound when nothing has changed on the device: it says "the
    // manifest is the same one", not "the files still match it". Skipped under
    // `force`, so a person who noticed a missing sound gets a real check.
    char ver[33] = "";
    // The layout this document claims to build. Parsed beside the version and
    // recorded with it, on the same clean-run-only path - see pack_state_set.
    int layout = layout_claim(cJSON_GetObjectItem(root, "layout"));
    cJSON *v = cJSON_GetObjectItem(root, "version");
    if (cJSON_IsString(v)) {
        strncpy(ver, v->valuestring, sizeof(ver) - 1);
        char had_url[129], had_ver[33];
        pack_state_get(had_url, sizeof(had_url), had_ver, sizeof(had_ver), NULL);
        char had_names[17], names[17];
        pack_state_names(had_names);
        namekeep_fingerprint(names);
        if (!force && had_ver[0] && strcmp(had_ver, ver) == 0 && strcmp(had_url, url) == 0 &&
            strcmp(had_names, names) == 0) {
            ESP_LOGI(TAG, "pack %s already applied (version %s)", url, ver);
            cJSON_Delete(root);
            return ESP_OK;
        }
    }

    // Start recording what this run sees, from here - past the fetch, the parse,
    // the firmware floor and the version short-circuit, all of which return
    // without applying anything. Only the whole-pack path does this: a lone
    // document sync cannot know whether the files it did not mention belong to
    // a sub-pack it was never shown.
    seen_begin();

    int updated = 0;
    esp_err_t r = sync_root(root, &updated, force);

    // A refused top-level document takes its includes down with it. "Refuse the
    // whole manifest" has to mean the whole manifest, or a pack whose main file
    // list is unapplied but whose sets all landed is precisely the half-migrated
    // tree the refusal exists to prevent - and it would look, from the outside,
    // like a pack that mostly worked. The version is not claimed either way, so
    // the next check retries the corrected document from the top.
    if (r == ESP_ERR_ASSETS_TOO_MANY_FILES) {
        ESP_LOGE(TAG, "pack %s refused; its sub-packs are not applied either", url);
        cJSON_Delete(root);
        seen_end();
        return r;
    }

    // Sub-packs. Three themed occasions take the bank past 270 files, against a
    // 128-entry cap and a 16 KB parse buffer - so split the document rather
    // than grow the parser. Each include is ~54 entries / ~6 KB and is applied
    // on its own, so PEAK MEMORY DOESN'T MOVE however many sets exist.
    //
    // Depth 1 only: an include inside an include is ignored, because a bounded
    // fetch graph is worth more here than the generality. Nothing about audio
    // sets needs a tree.
    //
    // The top-level tree's last use is this include list, so the references are
    // copied out and the tree freed BEFORE the sub-packs run. It used to stay
    // alive through every one of them - each a fetch, a parse and its own
    // downloads - and that overlap is where magic2's boot sync kept finding its
    // lowest heap (RAM audit, 15 Sep 2026).
    char *refs  = NULL;                                    // NUL-separated include refs
    int   nrefs = 0;
    {
        cJSON *inc = cJSON_GetObjectItem(root, "include");
        cJSON *it;
        size_t total = 0;
        if (cJSON_IsArray(inc))
            cJSON_ArrayForEach(it, inc)
                if (cJSON_IsString(it)) total += strlen(it->valuestring) + 1;
        if (total) {
            refs = malloc(total);
            if (!refs) {
                ESP_LOGE(TAG, "no memory for %s's include list - sub-packs not applied this run", url);
                cJSON_Delete(root);
                seen_end();
                return ESP_FAIL;                           // the version is not claimed; the next check retries
            }
            size_t used = 0;
            cJSON_ArrayForEach(it, inc) {
                if (!cJSON_IsString(it)) continue;
                size_t len = strlen(it->valuestring) + 1;
                memcpy(refs + used, it->valuestring, len);
                used += len;
                nrefs++;
            }
        }
    }
    cJSON_Delete(root);
    root = NULL;

    {
        const char *ref = refs;
        for (int k = 0; k < nrefs; k++, ref += strlen(ref) + 1) {
            int sub_updated = 0;
            esp_err_t sr = sync_include(url, ref, &sub_updated);
            if (sr != ESP_OK) {
                // One bad sub-pack costs its own set, not the bank. Carry on so
                // the others still land, and fail the whole run so the version
                // isn't recorded and the next check retries.
                //
                // The FIRST failure's code is what comes back, not the last:
                // "this set lists too many files" and "that set's host was
                // down" want opposite responses from whoever is reading, and
                // flattening both to ESP_FAIL was how the over-cap case became
                // invisible in the first place. Every failure is logged
                // regardless, so nothing is lost by keeping only one code.
                //
                // Logged as a number, not through esp_err_to_name(): our own
                // codes are not in IDF's table and would come back as the
                // uniquely unhelpful "UNKNOWN ERROR".
                ESP_LOGW(TAG, "sub-pack failed (0x%x): %s", (unsigned)sr, ref);
                if (r == ESP_OK) r = sr;
            }
            updated += sub_updated;
        }
    }
    free(refs);

    if (n_updated) *n_updated = updated;

    // Claim the version only on a clean run. A failed file means the next check
    // must try again rather than short-circuit on a pack it didn't fully apply.
    if (r == ESP_OK && ver[0]) pack_state_set(url, ver, layout);
    if (r == ESP_OK) ESP_LOGI(TAG, "pack applied: %s%s%s (%d file(s) downloaded)",
                              url, ver[0] ? " version " : "", ver, updated);

    // Anything landed under pak/ and the map media_init() scanned at boot is
    // now wrong. Flagged on ANY change, not just a clean run: a partial apply
    // leaves the map every bit as stale as a complete one, and the device that
    // half-installed a pack is exactly the one that should not also be
    // resolving against a stale table.
    //
    // Deliberately not rescanned here - the main loop does it when no moment is
    // running. See app.h.
    if (updated > 0) app_media_mark_stale();

    // Only now, and only on a clean run. `r` is the same bar the version claim
    // above has to clear: every document fetched, parsed and applied with
    // nothing failing. Anything less and what this run saw is a partial view of
    // the pack, which is indistinguishable from an abandonment.
    if (r == ESP_OK) retire_unlisted();
    if (r == ESP_OK) names_sweep();
    if (s_names_skipped)
        ESP_LOGI(TAG, "pack %s: %d name clip(s) left on the server - nobody here is called that",
                 url, s_names_skipped);
    seen_end();
    return r;
}

// ---------------------------------------------------------------------------
// assets_heavy_lock()/assets_heavy_unlock() - see assets.h. Created lazily
// (first caller wins) rather than from an init function this file doesn't
// otherwise have.
//
// s_heavy_depth: how many of THIS task's nested assets_heavy_lock() calls
// are currently held - not a count of waiting tasks, a count of the one
// holder's own recursion (ota.c's wrapper takes it, then nests into
// assets_sync_pack()'s own take on the same task). >0 for the entire span
// either wrapper is inside its lock, which is exactly what remote.c's
// heavy_work_now() wants (assets_heavy_active(), below) - a plain "is the
// mutex held" bool would be wrong here: FreeRTOS recursive mutexes don't
// expose that directly, and this counter is cheaper than asking anyway.
// ---------------------------------------------------------------------------
static SemaphoreHandle_t   s_heavy_mutex = NULL;
static portMUX_TYPE        s_heavy_mux   = portMUX_INITIALIZER_UNLOCKED;
static volatile int        s_heavy_depth = 0;

// Lazy creation has to be ATOMIC without allocating inside the critical
// section (FreeRTOS heap calls aren't safe there): build a candidate mutex
// OUTSIDE any lock, then decide who actually gets to install it inside a
// short one. Whichever candidate loses (another task's, or this call's own
// if it lost the race) is deleted afterward, never a mutex still in use.
static SemaphoreHandle_t heavy_mutex(void)
{
    if (s_heavy_mutex) return s_heavy_mutex;   // fast path: already created

    SemaphoreHandle_t candidate = xSemaphoreCreateRecursiveMutex();
    SemaphoreHandle_t loser = NULL;

    portENTER_CRITICAL(&s_heavy_mux);
    if (!s_heavy_mutex) s_heavy_mutex = candidate;
    else                loser = candidate;   // someone else already won
    portEXIT_CRITICAL(&s_heavy_mux);

    if (loser) vSemaphoreDelete(loser);
    return s_heavy_mutex;
}

bool assets_heavy_lock(int wait_ms)
{
    SemaphoreHandle_t m = heavy_mutex();
    // Couldn't even create it (a one-time heap failure) - fail OPEN rather
    // than wedge every sync forever over that: heavy_work_now() and
    // remote_heavy_work_begin() are still the real safety net against
    // running heavy work alongside a live remote session. Counted the same
    // as a real lock so assets_heavy_active() still reflects it.
    if (!m) { s_heavy_depth++; return true; }
    if (xSemaphoreTakeRecursive(m, pdMS_TO_TICKS(wait_ms)) != pdTRUE) return false;
    s_heavy_depth++;
    return true;
}

void assets_heavy_unlock(void)
{
    // Decrement BEFORE the give: a task that reads assets_heavy_active()
    // right as this runs must never see depth>0 with the mutex already
    // released to somebody else.
    if (s_heavy_depth > 0) s_heavy_depth--;
    if (s_heavy_mutex) xSemaphoreGiveRecursive(s_heavy_mutex);
}

bool assets_heavy_active(void) { return s_heavy_depth > 0; }

esp_err_t assets_sync_pack(const char *url, const char *cur_fw,
                           int *n_updated, bool *deferred, bool force)
{
    // Serialise first: two heavy-work callers (periodic housekeeping vs. a
    // person's own `sync-media`) must never run at once. Short wait (this is
    // a lock between two things that are each seconds long, not a fast
    // path), and ota.c's wrapper may already hold it on this SAME task via
    // its own nested call into this function - recursive, so that doesn't
    // deadlock.
    if (!assets_heavy_lock(1000)) {
        ESP_LOGW(TAG, "another sync/update is in progress - skipped (0x%x)", ESP_ERR_REMOTE_BUSY);
        if (n_updated) *n_updated = 0;
        return ESP_ERR_REMOTE_BUSY;
    }

    s_sync_busy = true;   // heavy_work_now() (remote.c) is true from here on -
                           // covers the whole window below, every exit path

    esp_err_t r;
    // Hand-off to remote.c: end any live session/socket before this task
    // spends heap on the fetch+parse below (docs/remote-support.md §13/§14).
    // A false return means the worker could not confirm teardown within its
    // 2 s budget - proceeding anyway would re-create exactly the measured
    // failure (two sub-packs failing their HTTP GET), so this sync is
    // skipped rather than run alongside a still-live remote session.
    if (!remote_heavy_work_begin()) {
        ESP_LOGW(TAG, "pack sync skipped: remote support has not released memory yet - will retry (0x%x)",
                 ESP_ERR_REMOTE_BUSY);
        if (n_updated) *n_updated = 0;
        // *deferred is left untouched: this is not the requires_fw
        // deferral, and must not be confused with it downstream.
        r = ESP_ERR_REMOTE_BUSY;
    } else {
        r = assets_sync_pack_impl(url, cur_fw, n_updated, deferred, force);
    }

    s_sync_busy = false;   // every exit path above (the two skips, plus
                           // every _impl exit: TOO_MANY_FILES, the
                           // requires_fw deferral, fetch/parse failures, a
                           // clean run) is covered by clearing it here,
                           // never inside _impl.
    assets_heavy_unlock();   // …and by releasing the lock here, outside _impl
    return r;
}

// --- audit ------------------------------------------------------------------
// See assets.h for why this exists and why it never deletes.

// Recursive walk. Depth-bounded rather than trusted: the tree is three levels
// deep by design (pak/<n>/set/<m>/) and a symlink loop or a corrupt directory
// entry should cost a bounded walk, not the stack.
// Paths are joined with memcpy and an explicit length check rather than
// snprintf. Two reasons, and the second is the real one: -Wformat-truncation
// cannot prove a bound on `rel + d_name` and fails the build, and a path this
// walk cannot represent is a path it must not silently claim to have audited.
// A truncated join would look like a shorter, different file - which under
// these rules is exactly how a tracked file becomes an "orphan".

typedef void (*audit_cb_t)(const char *path, size_t bytes, void *ctx);

static void audit_walk(const char *rel, int depth, const ir_table_t *inst,
                       assets_audit_t *a, audit_cb_t cb, void *ctx)
{
    if (depth > 4) return;

    size_t rlen = strlen(rel);
    if (rlen >= AUDIT_REL_MAX) return;

    char full[sizeof(MOUNT) + AUDIT_REL_MAX + 2];
    memcpy(full, MOUNT, sizeof(MOUNT) - 1);
    full[sizeof(MOUNT) - 1] = '/';
    memcpy(full + sizeof(MOUNT), rel, rlen + 1);

    DIR *d = opendir(full);
    if (!d) return;

    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;

        size_t nlen = strlen(e->d_name);
        if (nlen == 0 || nlen >= AUDIT_NAME_MAX) continue;
        if (rlen + 1 + nlen >= AUDIT_REL_MAX) continue;

        char child[AUDIT_REL_MAX];
        memcpy(child, rel, rlen);
        child[rlen] = '/';
        memcpy(child + rlen + 1, e->d_name, nlen + 1);

        char childfull[sizeof(MOUNT) + AUDIT_REL_MAX + 2];
        memcpy(childfull, MOUNT, sizeof(MOUNT) - 1);
        childfull[sizeof(MOUNT) - 1] = '/';
        memcpy(childfull + sizeof(MOUNT), child, rlen + 1 + nlen + 1);

        struct stat st;
        if (stat(childfull, &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            audit_walk(child, depth + 1, inst, a, cb, ctx);
            continue;
        }

        a->on_disk++;
        a->bytes_disk += (size_t)st.st_size;

        // Retired, not abandoned. A tombstone is in no manifest BY DEFINITION -
        // that is why it was retired - so without this it would be reported as
        // an orphan, and the one action anybody takes about an orphan is to
        // delete it. The device put these here on purpose and can give them
        // back for the price of a rename.
        {
            size_t kl = strlen(child);
            if (kl > TOMB_EXT_LEN &&
                strcmp(child + kl - TOMB_EXT_LEN, TOMB_EXT) == 0) {
                a->retired++;
                a->bytes_retired += (size_t)st.st_size;
                continue;
            }
        }

        // Protected by PLACE, the same rule is_protected() uses. sys/ is the
        // floor and my/ is the one thing that cannot be got back; neither is
        // ever an orphan, however it arrived, because neither is a manifest's
        // to account for.
        if (is_protected(child)) { a->protected_n++; continue; }

        // Not in the record. That is TWO different facts and the first version
        // of this conflated them - it reported www/favicon.ico and www/logo.png
        // as orphans on the first run, which was wrong in the dangerous
        // direction: acting on it would have put the page's own icon and logo
        // in a `remove` list.
        //
        // Those two ship inside the flashed storage image and were never
        // delivered by a manifest, so they are legitimately present and
        // legitimately unlisted. Nothing on the device can tell them apart from
        // a file some migration abandoned - the baked image leaves no record of
        // what it contained.
        //
        // So split on the one thing that IS knowable: `pak/` is populated by
        // manifests and by nothing else, so an unlisted file there really has
        // been abandoned. Everywhere else, unlisted means "this audit cannot
        // say", and it is reported as exactly that rather than as a verdict.
        if (!ir_has(inst, child)) {
            bool in_pack = (strncmp(child, "pak/", 4) == 0);
            if (in_pack) {
                a->orphans++;
                a->bytes_orphan += (size_t)st.st_size;
                if (cb) cb(child, (size_t)st.st_size, ctx);
            } else {
                a->untracked++;
                a->bytes_untracked += (size_t)st.st_size;
            }
        }
    }
    closedir(d);
}

static bool span_has(const char *h, size_t hl, const char *n, size_t nl)
{
    if (nl == 0 || hl < nl) return false;
    for (size_t i = 0; i + nl <= hl; i++)
        if (h[i] == n[0] && memcmp(h + i, n, nl) == 0) return true;
    return false;
}

// Does the install record list `rel`? 1 = listed, 0 = not, -1 = cannot tell.
//
// The same question `audit` asks to call a pak/ file an orphan, answered
// WITHOUT parsing the record: read a block at a time, looking for the exact key
// "rel": - keys are path_ok() paths, never escaped, and no value contains ":",
// so that text occurs only as that key. A record that is missing, empty, not
// closed by '}' or without its _pack state cannot vouch for anything, and says
// -1; binflag.c treats that as "not a leftover".
int assets_record_lists(const char *rel)
{
    if (!rel || !rel[0]) return -1;
    // Not an asset path at all (the pack key, the record itself, a climb): the
    // record lists no FILE by that name, whatever text it happens to contain.
    if (!path_ok(rel)) return 0;
    char needle[AUDIT_REL_MAX + 4];
    int nl = snprintf(needle, sizeof(needle), "\"%s\":", rel);
    if (nl <= 0 || (size_t)nl >= sizeof(needle)) return -1;
    static const char pack_needle[] = "\"" PACK_KEY "\":{";
    size_t pl = sizeof(pack_needle) - 1;

    // A file inside an installed pack is vouched for only by a record that
    // knows THAT PACK: one listing its pak/<n>/pack.json. A record rebuilt from
    // a handful of files, or started over after a failed read, still has its
    // `_pack` key and a closing brace, and without this it would call every
    // clip in every pack it has not re-met yet a leftover - offering to bin a
    // household's whole voice (seen on magic2, 15 Sep 2026).
    char own[AUDIT_REL_MAX + 16] = "";
    int  ol = 0;
    if (strncmp(rel, "pak/", 4) == 0) {
        const char *d = rel + 4, *e = d;
        while (*e >= '0' && *e <= '9') e++;
        if (e > d && *e == '/')
            ol = snprintf(own, sizeof(own), "\"pak/%.*s/pack.json\":", (int)(e - d), d);
        if (ol < 0 || (size_t)ol >= sizeof(own)) return -1;
    }
    size_t overlap = (size_t)nl > pl ? (size_t)nl : pl;
    if ((size_t)ol > overlap) overlap = (size_t)ol;
    overlap -= 1;

    FILE *f = fopen(INSTALLED_PATH, "r");
    if (!f) return -1;
    char buf[384 + AUDIT_REL_MAX + 4];
    size_t keep = 0, total = 0;
    bool found = false, have_pack = false, have_own = (ol == 0);
    char last = 0;
    for (;;) {
        size_t n = fread(buf + keep, 1, 384, f);
        if (n == 0) break;
        total += n;
        size_t len = keep + n;
        last = buf[len - 1];
        if (!found)     found     = span_has(buf, len, needle, (size_t)nl);
        if (!have_pack) have_pack = span_has(buf, len, pack_needle, pl);
        if (!have_own)  have_own  = span_has(buf, len, own, (size_t)ol);
        keep = len < overlap ? len : overlap;            // a key may straddle two blocks
        memmove(buf, buf + len - keep, keep);
    }
    fclose(f);
    if (total == 0 || last != '}' || !have_pack) return -1;
    if (found) return 1;
    return have_own ? 0 : -1;       // listed is listed; unlisted needs its pack known
}

static void audit_tracked(const char *key, void *ctx)
{
    assets_audit_t *out = ctx;
    out->tracked++;
    size_t klen = strlen(key);
    if (klen >= AUDIT_REL_MAX) return;            // cannot be represented; see audit_walk
    char full[sizeof(MOUNT) + AUDIT_REL_MAX + 2];
    memcpy(full, MOUNT, sizeof(MOUNT) - 1);
    full[sizeof(MOUNT) - 1] = '/';
    memcpy(full + sizeof(MOUNT), key, klen + 1);
    struct stat st;
    if (stat(full, &st) != 0) out->missing++;
}

void assets_audit(assets_audit_t *out, audit_cb_t cb, void *ctx)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->record_max = INSTALLED_MAX;

    ir_table_t *inst = installed_load();

    // The record's own size, read from the file rather than re-serialised: the
    // number that matters is what the NEXT load will meet, not what this build
    // would have written.
    struct stat rst;
    if (stat(INSTALLED_PATH, &rst) == 0) out->record_bytes = (size_t)rst.st_size;

    // Tracked entries, and which of them are no longer on disk. A missing file
    // is not an error - a sound can be deleted through the web UI - but it is
    // worth counting, because a record full of files that are gone is the other
    // way this document grows without the bank growing. Walked straight off
    // flash: the table keeps hashes of paths, not the paths.
    if (s_installed_ok) ir_each(INSTALLED_PATH, INSTALLED_MAX, audit_tracked, out);

    // The deployed roots, from media.h. Walked by name rather than by scanning
    // the mount point, so a stray file at the root of the filesystem is not
    // mistaken for pack content.
    audit_walk("sys", 1, inst, out, cb, ctx);
    audit_walk("pak", 1, inst, out, cb, ctx);
    audit_walk("my",  1, inst, out, cb, ctx);
    audit_walk("www", 1, inst, out, cb, ctx);

    ir_free(inst);
}

// ---------------------------------------------------------------------------
// Retiring ORPHANS - the shape the bench actually had.
//
// The sweep above walks the install RECORD, which turned out to answer a case
// magic2 does not have. On the bench the two files this whole feature was
// written for - preamble.mp3 and distant.mp3, 94,912 bytes between them - were
// not in the record at all: unlisted AND untracked, with the bytes left behind.
// A record rebuild does that (a corrupt or over-size record is written afresh,
// and later syncs re-add only what they list), and so does any path that drops
// an entry without removing the file. retire_unlisted() cannot see them, by
// construction, because it only ever considers what the record names.
//
// The audit already finds them, safely and for a stated reason: pak/ is
// populated by manifests and by nothing else, so an unrecorded file there has
// been abandoned. What was missing was anything to DO about it that did not go
// through a destructive `remove`.
//
// DELIBERATELY NOT AUTOMATIC, and that is the whole difference from the sweep.
// The sweep has evidence - it knows what this run listed - and an orphan sweep
// has none: there is no record to check against, so "abandoned" rests entirely
// on the walk. That is a thin basis for touching files on a device in somebody
// else's house, so a person asks for this, once, and it is still only a rename.
// ---------------------------------------------------------------------------
#define ORPHAN_BATCH 16          // paths held between walks: ~2.6 KB, bounded

typedef struct {
    char   path[ORPHAN_BATCH][AUDIT_REL_MAX];
    size_t bytes[ORPHAN_BATCH];
    int    n;
} orphan_batch_t;

static void orphan_collect(const char *path, size_t bytes, void *ctx)
{
    orphan_batch_t *b = ctx;
    if (b->n >= ORPHAN_BATCH) return;
    snprintf(b->path[b->n], AUDIT_REL_MAX, "%s", path);
    b->bytes[b->n] = bytes;
    b->n++;
}

size_t assets_purge_retired(void) { return tomb_reclaim(SIZE_MAX); }

// How many orphans one ordinary clean-up may retire: the same cap
// assets_retire_orphans() applies without `all`. -1 when the record cannot be
// read or is empty, where no number of orphans can be trusted. For the Storage
// page, so its button can say up front that a clean-up would stop short.
int assets_orphan_cap(void)
{
    ir_table_t *t = installed_load();
    bool  ok       = s_installed_ok;
    size_t recorded = t ? ir_count(t) : 0;
    ir_free(t);
    if (!ok || recorded == 0) return -1;
    size_t cap = recorded / TOMB_MAX_SHARE;
    if (cap < TOMB_MIN_ALLOW) cap = TOMB_MIN_ALLOW;
    return (int)cap;
}

int assets_retire_orphans(bool all, size_t *bytes_out)
{
    if (bytes_out) *bytes_out = 0;

    // THE RECORD HAS TO BE READABLE, because the orphan list is derived from
    // it and from nothing else. ir_has() is NULL-safe and answers "not listed"
    // for every path, so a record that failed to load does not produce a short
    // orphan list - it produces one containing the ENTIRE bank. On magic2 that
    // is 270 files, and one command would rename all of them aside and leave
    // the device on sys/ prompts until the next sync put them back.
    //
    // Not hypothetical, and that is what decides it: the record fails to load
    // for lack of memory (s_installed_oom, and the 8 KB margin this project
    // has already fought over), and an over-size or corrupt one is rewritten
    // afresh - which is precisely how the bench's two orphans came to exist.
    // The state that makes this list wrong is the state the feature was built
    // in response to. Caught by the coordinator, 19 Sep, before it shipped.
    ir_table_t *t = installed_load();
    bool  ok    = s_installed_ok;
    size_t recorded = t ? ir_count(t) : 0;
    ir_free(t);

    if (!ok) {
        ESP_LOGE(TAG, "refusing to retire orphans: installed.json could not be "
                      "read, so nothing on this device knows which files are "
                      "accounted for. Fix or rebuild the record first.");
        return ASSETS_RETIRE_NO_RECORD;
    }

    // An EMPTY record is the same problem wearing different clothes: a first
    // boot, or a device that has just been reflashed with a baked-in bank it
    // has not adopted yet. Every pack file is unrecorded and none of them is
    // abandoned. The sweep refuses on the same grounds when it has seen
    // nothing (s_seen_n == 0); this is that guard, from the other side.
    if (recorded == 0) {
        ESP_LOGE(TAG, "refusing to retire orphans: the record lists no files at "
                      "all, so every pack file looks unaccounted for. A sync "
                      "will adopt them; nothing here should touch them.");
        return ASSETS_RETIRE_NO_RECORD;
    }

    // And the same cap the automatic sweep carries. The asymmetry was the
    // coordinator's point and it was a fair one: the sweep KNOWS what the run
    // listed and still refuses a wholesale move, while this path has no
    // evidence beyond a directory walk and refused nothing at all.
    //
    // `all` is the way past it, and it is deliberately a second command rather
    // than a flag on the first: the two-file case somebody actually has stays
    // one command, and the 270-file case makes a person look at the number
    // before it happens.
    assets_audit_t a;
    assets_audit(&a, NULL, NULL);
    size_t cap = recorded / TOMB_MAX_SHARE;
    if (cap < TOMB_MIN_ALLOW) cap = TOMB_MIN_ALLOW;
    if (!all && a.orphans > 0 && (size_t)a.orphans > cap) {
        ESP_LOGE(TAG, "refusing to retire %d orphan(s): over this run's limit "
                      "of %u against a record of %u files. Nothing was moved. "
                      "Check `audit` first, then `audit retire all` if that is "
                      "really what you meant.",
                 a.orphans, (unsigned)cap, (unsigned)recorded);
        return ASSETS_RETIRE_TOO_MANY;
    }

    int    total = 0;
    size_t total_bytes = 0;

    // Collected first and renamed after, never during the walk: readdir() with
    // the directory being renamed underneath it is not a thing to rely on, and
    // a batch at a time keeps the buffer bounded however many there are.
    for (;;) {
        orphan_batch_t *b = calloc(1, sizeof(*b));
        if (!b) break;

        assets_audit(&a, orphan_collect, b);
        if (b->n == 0) { free(b); break; }

        int done = 0;
        for (int i = 0; i < b->n; i++) {
            if (tomb_put(b->path[i])) {
                done++;
                total_bytes += b->bytes[i];
                ESP_LOGI(TAG, "retired orphan to the bin: %s (%u B, recoverable)",
                         b->path[i], (unsigned)b->bytes[i]);
            }
        }
        total += done;
        free(b);
        if (done == 0) break;          // nothing moved: stop rather than spin
    }

    if (bytes_out) *bytes_out = total_bytes;
    return total;
}
