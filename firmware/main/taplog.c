#include "taplog.h"
#include "occasions.h"     // occ_days_from_civil
#include "ntp.h"
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "taplog";

// Under my/, which is the one part of the filesystem the asset sync is
// forbidden to touch (assets.c is_protected). A published pack must never be
// able to overwrite the household's own log, and putting it anywhere else would
// make that a rule to remember rather than a property of the layout.
#define LOG_PATH "/spiffs/my/taplog.bin"

// Bumped if the record ever changes shape. A file that does not match is
// DISCARDED rather than read as far as it goes - half-parsed timestamps would
// produce an audit that is subtly wrong, which is worse than an empty one.
#define LOG_MAGIC 0x54503201u   /* "TP2" + version */

typedef struct {
    uint32_t magic;
    uint16_t count;      // how many of the ring are in use
    uint16_t head;       // where the NEXT record goes
} log_hdr_t;

#define LOG_BYTES (sizeof(log_hdr_t) + (size_t)TAPLOG_MAX * sizeof(taplog_rec_t))

// ONLY THE NEWEST TAPLOG_RAM RECORDS LIVE IN RAM. The file holds the whole
// TAPLOG_MAX ring and is written per tap, so it is always the complete log;
// the full ring used to be mirrored in RAM as well - 6.6 KB held on every boot
// for a CLI command that reads it now and then (RAM audit, 15 Sep 2026). A read
// past the tail seeks the file instead.
#define TAPLOG_RAM 16

static taplog_rec_t s_tail[TAPLOG_RAM];
static int          s_tail_head = 0;       // where the next record goes in s_tail
static log_hdr_t    s_hdr = { LOG_MAGIC, 0, 0 };
static int          s_pending = -1;        // ring slot whose write failed, or -1
static int64_t      s_last_touch_us = 0;

#define FLUSH_QUIET_US (60 * 1000000LL)

// Ring slot of the i-th newest record: head points at the NEXT slot.
static int ring_slot(int i)
{
    return ((int)s_hdr.head - 1 - i + 2 * TAPLOG_MAX) % TAPLOG_MAX;
}

// The i-th newest record held in RAM, for i < TAPLOG_RAM.
static taplog_rec_t *tail_rec(int i)
{
    return &s_tail[(s_tail_head - 1 - i + 2 * TAPLOG_RAM) % TAPLOG_RAM];
}

static int tail_count(void)
{
    return (s_hdr.count < TAPLOG_RAM) ? s_hdr.count : TAPLOG_RAM;
}

static bool read_slot(FILE *f, int slot, taplog_rec_t *out)
{
    return fseek(f, (long)(sizeof(log_hdr_t) + (size_t)slot * sizeof(taplog_rec_t)), SEEK_SET) == 0 &&
           fread(out, sizeof(*out), 1, f) == 1;
}

static void forget_all(void)
{
    memset(s_tail, 0, sizeof(s_tail));
    s_tail_head = 0;
    s_hdr.magic = LOG_MAGIC;
    s_hdr.count = 0;
    s_hdr.head  = 0;
    s_pending   = -1;
}

void taplog_init(void)
{
    forget_all();

    // Make sure my/ exists before anything tries to write into it.
    //
    // It is in the source tree as an EMPTY directory, and the LittleFS image
    // builder does not carry empty directories - so on a freshly flashed device
    // /spiffs/my is simply absent, every fopen for write fails, and the log
    // silently records nothing. It looked exactly like a logic bug and was a
    // missing folder. Cheap to make certain of, once, at boot.
    mkdir("/spiffs/my", 0777);

    FILE *f = fopen(LOG_PATH, "rb");
    if (!f) return;                       // no log yet is the normal first boot

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);

    log_hdr_t h;
    bool good = false;
    if (sz == (long)LOG_BYTES && fread(&h, sizeof(h), 1, f) == 1 && h.magic == LOG_MAGIC &&
        h.count <= TAPLOG_MAX && h.head < TAPLOG_MAX) {
        s_hdr = h;
        good = true;
        // The newest records, oldest of them first, so the tail runs in ring order.
        for (int i = tail_count() - 1; i >= 0; i--) {
            taplog_rec_t r;
            if (!read_slot(f, ring_slot(i), &r)) { forget_all(); good = false; break; }   // truncated
            s_tail[s_tail_head] = r;
            s_tail_head = (s_tail_head + 1) % TAPLOG_RAM;
        }
    }
    fclose(f);

    // A file that is not a log is DELETED, not just ignored. Left in place, the
    // next tap opens it for update and writes one record into it, so it never
    // becomes a whole log again - and every boot after rejects it and every tap
    // is lost. The host test caught exactly that (15 Sep 2026).
    if (!good) {
        ESP_LOGW(TAG, "%s is not a tap log (%ld bytes) - starting a new one", LOG_PATH, sz);
        unlink(LOG_PATH);
    }
    ESP_LOGI(TAG, "%u tap(s) in the log", s_hdr.count);
}

// A whole file: the header and TAPLOG_MAX records. Needed when there is no file
// at all. Only the RAM tail can be put back into it, so the count shrinks to
// that - a record the file lost is not one this device can still vouch for.
static bool create_file(void)
{
    if (s_hdr.count > TAPLOG_RAM) s_hdr.count = TAPLOG_RAM;
    FILE *f = fopen(LOG_PATH, "wb");
    if (!f) return false;
    taplog_rec_t zero;
    memset(&zero, 0, sizeof(zero));
    bool ok = fwrite(&s_hdr, sizeof(s_hdr), 1, f) == 1;
    for (int slot = 0; ok && slot < TAPLOG_MAX; slot++) ok = fwrite(&zero, sizeof(zero), 1, f) == 1;
    ok = (fclose(f) == 0) && ok;
    if (!ok) return false;

    f = fopen(LOG_PATH, "r+b");
    if (!f) return false;
    for (int i = 0; ok && i < tail_count(); i++) {
        ok = fseek(f, (long)(sizeof(log_hdr_t) + (size_t)ring_slot(i) * sizeof(taplog_rec_t)), SEEK_SET) == 0 &&
             fwrite(tail_rec(i), sizeof(taplog_rec_t), 1, f) == 1;
    }
    ok = (fclose(f) == 0) && ok;
    return ok;
}

// Persist ONE record, in place, plus the header.
//
// The first version kept the ring in RAM and flushed after a quiet minute, the
// same way telemetry's counters do. That is right for a counter and wrong for a
// log: the first reboot lost every tap since the last flush, which on a bench
// unit meant all of them. Losing three counts is a rounding error; losing the
// last hour of an audit is a hole in the thing the audit is for.
//
// So it writes per tap - one record at a seek plus the 8-byte header, not the
// whole ring. Two small writes into the same LittleFS block, against a
// household's few dozen taps a day.
static bool write_slot(int slot, const taplog_rec_t *r)
{
    FILE *f = fopen(LOG_PATH, "r+b");
    if (!f) {
        if (!create_file()) { ESP_LOGW(TAG, "cannot write %s", LOG_PATH); return false; }
        f = fopen(LOG_PATH, "r+b");
        if (!f) { ESP_LOGW(TAG, "cannot open %s", LOG_PATH); return false; }
    }
    bool ok = fseek(f, (long)(sizeof(log_hdr_t) + (size_t)slot * sizeof(taplog_rec_t)), SEEK_SET) == 0 &&
              fwrite(r, sizeof(*r), 1, f) == 1 &&
              fseek(f, 0, SEEK_SET) == 0 &&
              fwrite(&s_hdr, sizeof(s_hdr), 1, f) == 1;
    ok = (fclose(f) == 0) && ok;
    return ok;
}

// Retry a write that failed, if its record is still one RAM holds.
void taplog_flush(void)
{
    if (s_pending < 0) return;
    int i = ((int)s_hdr.head - 1 - s_pending + 2 * TAPLOG_MAX) % TAPLOG_MAX;
    if (i >= tail_count()) { s_pending = -1; return; }     // too old to hold; the file keeps what it has
    if (write_slot(s_pending, tail_rec(i))) s_pending = -1;
}

// Kept so the idle loop has something to call, and because a failed write
// earlier should get another go when the device is quiet rather than waiting
// for the next tap.
void taplog_tick(void)
{
    if (s_pending < 0) return;
    if (esp_timer_get_time() - s_last_touch_us < FLUSH_QUIET_US) return;
    taplog_flush();
}

void taplog_note(const uint8_t *uid, uint8_t len,
                 const char *person, const char *theme, bool spoke)
{
    taplog_rec_t *r = &s_tail[s_tail_head];
    memset(r, 0, sizeof(*r));

    struct tm now;
    if (ntp_localtime_real(&now)) {
        r->day    = (int32_t)occ_days_from_civil(now.tm_year + 1900,
                                                 now.tm_mon + 1, now.tm_mday);
        r->minute = (uint16_t)(now.tm_hour * 60 + now.tm_min);
    }
    // Minute resolution, not seconds. An audit answers "was it used this
    // morning", and the finer the timestamp the closer this gets to a record of
    // somebody's movements around their own house.

    if (uid && len) {
        if (len > UID_LEN_MAX) len = UID_LEN_MAX;
        memcpy(r->uid, uid, len);
        r->uid_len = len;
    }
    if (person) snprintf(r->person, sizeof(r->person), "%s", person);
    if (theme)  snprintf(r->theme,  sizeof(r->theme),  "%s", theme);
    r->spoke = spoke ? 1 : 0;

    s_tail_head = (s_tail_head + 1) % TAPLOG_RAM;
    int slot = s_hdr.head;
    s_hdr.head = (uint16_t)((s_hdr.head + 1) % TAPLOG_MAX);
    if (s_hdr.count < TAPLOG_MAX) s_hdr.count++;

    s_last_touch_us = esp_timer_get_time();
    s_pending = write_slot(slot, r) ? -1 : slot;
}

int taplog_count(void) { return s_hdr.count; }

bool taplog_get(int i, taplog_rec_t *out)
{
    if (!out || i < 0 || i >= s_hdr.count) return false;
    if (i < tail_count()) { *out = *tail_rec(i); return true; }

    // Older than RAM holds: the file has it, at the same ring position.
    FILE *f = fopen(LOG_PATH, "rb");
    if (!f) return false;
    bool ok = read_slot(f, ring_slot(i), out);
    fclose(f);
    return ok;
}

void taplog_clear(void)
{
    forget_all();
    unlink(LOG_PATH);        // immediately, and leave no file behind at all
    ESP_LOGI(TAG, "log erased");
}
