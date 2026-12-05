#include "telemetry.h"
#include "heapstat.h"
#include "occasions.h"     // occ_days_from_civil
#include "needhelp.h"      // the reason mask - see the note in tlm_payload
#include "assets.h"        // the receipt and the layouts - the confirmation channel
#include "media.h"
#include "esp_littlefs.h"
#include "ntp.h"
#include "store.h"
#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include "nvs.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "tlm";

#define NS  "tlm"
#define KEY "state"

// Taps between flushes. A household taps a few dozen times a day, so this is
// single-digit writes a day - against writing on every tap, which would spend
// flash endurance on a counter whose value is a rounding error.
#define FLUSH_EVERY 4

typedef struct {
    // Random at first boot, and NOT derived from the MAC. A MAC identifies the
    // household's hardware and shows up in their router; a random id identifies
    // nothing but this counter series, which is all the number is for.
    uint32_t device_id;

    uint32_t boots;
    uint32_t taps_total;      // lifetime
    uint32_t taps_since;      // since the last successful report

    // THE RETENTION CURVE, in four bytes. Bit 0 is `day_mark`, bit 1 the day
    // before, and so on for 30 days. "Used it 14 of the last 30" and the exact
    // SHAPE of the drop-off both fall out of it; a running total shows neither,
    // and a total is what most devices report instead.
    uint32_t days_active;
    int32_t  day_mark;        // day number bit 0 refers to
    int32_t  last_tap_day;    // day number of the most recent tap ever

    struct {
        char     id[THEME_ID_LEN];
        uint32_t plays;
    } theme[TLM_THEME_MAX];
    uint8_t  n_theme;
    uint8_t  enabled;         // 0 is off; see the default in tlm_init
    uint8_t  _pad[2];

    // APPENDED, and it must stay that way. The blob is read length-tolerantly -
    // memcpy of min(stored, sizeof) over a zeroed struct - so a device that has
    // been running since before this field existed reads it as 0, which is
    // exactly right: it has never been told.
    uint8_t  disclosed;       // the line in §6.4 has been spoken, once
    uint8_t  _pad2[3];
} tlm_t;

static tlm_t s;
static bool  s_loaded  = false;
static int   s_pending = 0;      // taps since the last flush

#define TLM_READ_MAX (sizeof(tlm_t) + 64)

// Days since the epoch, or INT32_MIN when the clock has never been set. Every
// day-shaped field is guarded on it - a device that has not found the time yet
// must not mark day zero as active, because that is a lie that then ages.
static int32_t today_num(void)
{
    struct tm now;
    if (!ntp_localtime_real(&now)) return INT32_MIN;
    return (int32_t)occ_days_from_civil(now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
}

static void roll_days(int32_t today)
{
    if (today == INT32_MIN) return;
    if (s.day_mark == 0) { s.day_mark = today; return; }
    if (today == s.day_mark) return;

    int32_t gap = today - s.day_mark;
    if (gap < 0) {
        // The clock went backwards - a resync after a long dark spell, or a
        // timezone change. Re-anchor rather than shifting by a negative, which
        // would be undefined and would scramble the window.
        s.day_mark = today;
        return;
    }
    s.days_active = (gap >= 32) ? 0 : (s.days_active << gap);
    s.day_mark    = today;
}

void tlm_init(void)
{
    memset(&s, 0, sizeof(s));

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t buf[TLM_READ_MAX];
        size_t  sz = sizeof(buf);
        if (nvs_get_blob(h, KEY, buf, &sz) == ESP_OK && sz > 0) {
            memcpy(&s, buf, (sz < sizeof(s)) ? sz : sizeof(s));
            s_loaded = true;
        }
        nvs_close(h);
    }

    if (!s_loaded) {
        // First boot. On by default, which is only defensible because it is
        // disclosed at setup and switchable - see §6.4. Default-off with a
        // prompt is just default-off, and then none of this exists.
        s.enabled = 1;
        s_loaded  = true;
    }
    if (s.n_theme > TLM_THEME_MAX) s.n_theme = TLM_THEME_MAX;

    if (s.device_id == 0) {
        s.device_id = esp_random();
        if (s.device_id == 0) s.device_id = 1;      // 0 means "unset" above
    }

    s.boots++;
    roll_days(today_num());
    tlm_flush();

    ESP_LOGI(TAG, "telemetry %s, device %08lx, boot %lu, %lu tap(s) lifetime",
             s.enabled ? "on" : "off", (unsigned long)s.device_id,
             (unsigned long)s.boots, (unsigned long)s.taps_total);
}

void tlm_flush(void)
{
    if (!s_loaded) return;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, KEY, &s, sizeof(s)) == ESP_OK) nvs_commit(h);
    nvs_close(h);
    s_pending = 0;
}

// Quiet time before pending counts are written out. Long enough that a busy
// minute is still one write; short enough that "I tapped it and then it lost
// power" costs nothing.
#define FLUSH_QUIET_US (60 * 1000000LL)
static int64_t s_last_touch_us = 0;

void tlm_tick(void)
{
    if (!s_loaded || s_pending == 0) return;
    if (esp_timer_get_time() - s_last_touch_us < FLUSH_QUIET_US) return;
    tlm_flush();
}

void tlm_note_tap(const char *theme_id)
{
    if (!s_loaded || !s.enabled) return;
    s_last_touch_us = esp_timer_get_time();

    s.taps_total++;
    s.taps_since++;

    int32_t today = today_num();
    if (today != INT32_MIN) {
        roll_days(today);
        s.days_active |= 1u;          // bit 0 is always day_mark, i.e. today
        s.last_tap_day = today;
    }

    if (theme_id && theme_id[0]) {
        int i = 0;
        for (; i < s.n_theme; i++)
            if (strcmp(s.theme[i].id, theme_id) == 0) break;

        if (i == s.n_theme && s.n_theme < TLM_THEME_MAX) {
            snprintf(s.theme[i].id, THEME_ID_LEN, "%s", theme_id);
            s.theme[i].plays = 0;
            s.n_theme++;
        }
        // Past TLM_THEME_MAX the tap lands on the LAST slot rather than being
        // dropped, so the totals still add up to taps_since. A count that
        // quietly stops matching its own total is worse than a coarse one.
        if (i >= TLM_THEME_MAX) i = TLM_THEME_MAX - 1;
        if (i < s.n_theme) s.theme[i].plays++;
    }

    if (++s_pending >= FLUSH_EVERY) tlm_flush();
}

// Only ever called after a stored 200 - see the header, and feedsync.c's single
// guarded call site. The s_loaded guard is not defensive padding: this zeroes
// counters and then commits, and doing that against a struct that was never
// read back would write zeroes over a device's real history on the way past.
void tlm_note_reported(void)
{
    if (!s_loaded) return;
    s.taps_since = 0;
    for (int i = 0; i < s.n_theme; i++) s.theme[i].plays = 0;
    tlm_flush();
}

bool tlm_needs_disclosure(void)
{
    return s_loaded && s.enabled && !s.disclosed;
}

void tlm_mark_disclosed(void)
{
    if (!s_loaded || s.disclosed) return;
    s.disclosed = 1;
    tlm_flush();                       // immediately: "have they been told" must
                                       // survive the power cut that follows
    ESP_LOGI(TAG, "disclosure spoken");
}

void tlm_factory_reset(void)
{
    uint8_t was = s.enabled;
    memset(&s, 0, sizeof(s));          // clears `disclosed` too, on purpose - a
                                       // reader changing hands meets a household
                                       // that has not been told anything
    s.enabled   = was;                 // the owner's choice is not test data
    s.device_id = esp_random();
    if (s.device_id == 0) s.device_id = 1;
    s_loaded  = true;
    s_pending = 0;
    tlm_flush();
    ESP_LOGI(TAG, "telemetry reset - new device %08lx", (unsigned long)s.device_id);
}

bool tlm_enabled(void) { return s_loaded && s.enabled; }

void tlm_set_enabled(bool on)
{
    if (!s_loaded) return;
    if (!on) {
        // Off means the numbers stop existing, not merely stop being sent.
        // Keeping them "in case they change their mind" is collecting after
        // being told not to.
        s.taps_since = 0;
        s.days_active = 0;
        s.n_theme = 0;
        memset(s.theme, 0, sizeof(s.theme));
    }
    s.enabled = on ? 1 : 0;
    tlm_flush();
}

int tlm_payload(char *out, size_t sz)
{
    if (!out || sz == 0) return 0;

    int32_t today = today_num();
    int     since = (today != INT32_MIN && s.last_tap_day != 0)
                  ? (int)(today - s.last_tap_day) : -1;

    // Count the set bits: "used it 14 of the last 30 days", which is the single
    // number the whole thing exists for.
    int active = 0;
    for (uint32_t b = s.days_active & 0x3FFFFFFFu; b; b >>= 1) active += (int)(b & 1u);

    size_t used = 0, total = 0;
    esp_littlefs_info("storage", &total, &used);

    // NVS capacity alongside the filesystem's, because the two fill for
    // completely different reasons and only one of them is visible today: the
    // filesystem fills with audio somebody chose to install, NVS fills with
    // records that arrive on their own - bands enrolled, people added, and a
    // subscribed calendar that can push 20 occasions from one holidays feed.
    //
    // In ENTRIES, not bytes. NVS allocates 32-byte entries and a byte figure
    // would be a conversion nobody asked for and could not check.
    //
    // This is capacity, never contents: how much room is left, not what is in
    // it. That is what makes it Device plane and lets it travel at all - the
    // §1 rule is about the Household plane, and "3400 of 4032 entries free"
    // says nothing about who lives here.
    nvs_stats_t ns;
    if (nvs_get_stats(NULL, &ns) != ESP_OK) memset(&ns, 0, sizeof(ns));

    // THE HEAP LOW-WATER MARK, which is the one number here that cannot be
    // recovered any other way.
    //
    // Free heap is nearly useless in a report: it is whatever the device
    // happened to be doing a millisecond before it was sampled, and the report
    // itself perturbs it. The MINIMUM since boot is the opposite - it is a
    // record of the worst moment the device has survived, and it survives the
    // moment passing. Everything else on this line is a level; this is a
    // watermark.
    //
    // It is here because of a real one: on 19 Aug a bench unit was seen at
    // 2,360 bytes free, and four controlled reboots afterwards could not
    // reproduce anything below 7,932. The condition existed, was survived, and
    // left no trace anybody could ask about later - and the device this matters
    // for is the one nobody can attach a cable to. A number that is only
    // readable over a cable is not a number this project has.
    //
    // Device plane by 5.1: it is a fact about the hardware's own condition and
    // says nothing about who lives here.

    // THE NEEDHELP REASON MASK, for the same reason as the watermark above: the
    // device this matters for is the one nobody can attach a cable to.
    //
    // needhelp already says everything it has to say - on the device's own web
    // page, in its own voice, and on the CLI. All three of those are readable by
    // somebody standing in the room. The gift lives in another household, has no
    // serial port, and its page is opened when something has already gone wrong;
    // a notice raised there is a notice nobody reads. The whole point of the
    // feature is that a reader which cannot finish an update stops failing
    // silently, and it goes on failing silently to ME unless the report carries
    // it.
    //
    // THE MASK, NOT needhelp_text(). The text is written for somebody holding a
    // phone - it names a firmware version, tells them which tab to open, and it
    // gets rewritten whenever the wording improves. A sentence that changes with
    // every release cannot be grouped, counted or compared across devices, and
    // it is the one field here with free-ish prose in it. The bits are the
    // opposite: fixed by needhelp.h (1, 2, 4, and deliberately unchanged as
    // numbers when the enum became a bitmask), so a stored 5 means the same
    // thing next year. The receiver owns the wording, where a release can fix it
    // without a firmware build.
    //
    // Device plane by 5.1 as well, and worth being explicit about because this
    // one is closer to the line than a byte count is: it says what the device
    // cannot finish on its own. HELP_TRIP_LEN reports that nobody has answered
    // a question - never what the answer was, and never who did not answer it.
    //
    // Sent EVERY time, including 0. The state is RAM-only and heals itself when
    // the cause goes away, so "no longer asking" is the message that matters
    // most; absent means leave alone at the far end, and a notice that could be
    // raised but never lowered would be worse than none.

    // THE CONFIRMATION CHANNEL - docs/upgrade-staging.md §3.1 and §5, and the
    // one thing on this line that exists for a single device: the gift, whose
    // pack was pre-loaded under v1 and which will meet a v2 image with nobody
    // able to attach a cable and ask whether the pre-load finished.
    //
    //   layouts   a BITMASK of the tree shapes on flash (bit 0 = layout 1).
    //             A set, because the state that matters during a staged
    //             migration is BOTH, and a scalar cannot say it.
    //   pack      the version the last CLEAN sync recorded - the receipt,
    //             written only after every file in the document, includes
    //             and all, verified. NEVER the version last seen: a half-
    //             finished pack leaves the previous receipt exactly where it
    //             was, and "" means no clean run has ever been recorded.
    //
    // OMITTED, both of them, when installed.json could not be read this time.
    // The far end treats absent as leave-alone, so an unreadable record costs
    // one report's worth of freshness; an empty `pack` sent in its place would
    // be a value, and a wrong one, that then overwrote a true one.
    //
    // Device plane by 5.1: both say what is on the flash and nothing about who
    // lives there. The version is copied through a charset filter (letters,
    // digits, . _ -) rather than a JSON escaper, because a version is a digest
    // or a tag and anything else in it is a manifest bug, not a value.
    char confirm[64] = "";
    {
        assets_receipt_t rc;
        assets_receipt(&rc);
        if (rc.readable) {
            char v[sizeof(rc.version)];
            size_t j = 0;
            for (const char *p = rc.version; *p && j + 1 < sizeof(v); p++)
                if (isalnum((unsigned char)*p) || *p == '.' || *p == '_' || *p == '-') v[j++] = *p;
            v[j] = '\0';
            snprintf(confirm, sizeof(confirm), "\"layouts\":%u,\"pack\":\"%s\",", rc.layouts, v);
        }
    }

    int n = snprintf(out, sz,
        "{\"id\":\"%08lx\",\"fw\":\"%s\",\"boots\":%lu,\"up\":%lld,"
        "\"taps\":%lu,\"taps_since\":%lu,"
        "\"days30\":\"%08lx\",\"active30\":%d,\"last_tap_days\":%d,"
        "\"clock\":%s,\"store_used\":%u,\"store_total\":%u,"
        "\"nvs_used\":%u,\"nvs_total\":%u,\"heap_min\":%u,\"help\":%u,"
        "%s\"packs\":%d,\"themes\":[",
        (unsigned long)s.device_id, FW_VERSION, (unsigned long)s.boots,
        (long long)(esp_timer_get_time() / 1000000),
        (unsigned long)s.taps_total, (unsigned long)s.taps_since,
        (unsigned long)(s.days_active & 0x3FFFFFFFu), active, since,
        (today != INT32_MIN) ? "true" : "false",
        (unsigned)used, (unsigned)total,
        (unsigned)ns.used_entries, (unsigned)ns.total_entries,
        (unsigned)heap_int_lowwater(),
        (unsigned)needhelp_why(),
        confirm,
        media_pack_count());

    for (int i = 0; i < s.n_theme && n > 0 && (size_t)n < sz; i++)
        n += snprintf(out + n, sz - (size_t)n, "%s{\"id\":\"%s\",\"n\":%lu}",
                      i ? "," : "", s.theme[i].id, (unsigned long)s.theme[i].plays);

    if (n > 0 && (size_t)n < sz) n += snprintf(out + n, sz - (size_t)n, "]}");
    return (n > 0 && (size_t)n < sz) ? n : 0;
}
