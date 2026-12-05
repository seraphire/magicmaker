#include "ntp.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "esp_netif_sntp.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "config.h"
#include "appcfg.h"
#include <stdio.h>
#include "nvs.h"
#include "needhelp.h"
#include "esp_timer.h"

static const char *TAG = "ntp";
static bool s_synced = false;

// "We have a usable clock", which is NOT the same question as "the clock is
// authoritative" - and conflating them cost #63 its own fix.
//
// s_synced means a real time source was reached this boot: NTP, or a browser
// handing over its phone's clock. ntp_is_synced() answers with it, and TLS
// warnings and the browser's defer-to-NTP rule both depend on that meaning.
//
// But ntp_localtime_real() was answering with it too, so a clock SEEDED from
// the remembered date set the system time and was then reported as no clock at
// all. Every caller that asks the date - the countdown, quiet hours, the tap
// log - saw nothing, which is precisely the silent failure ntp_seed_from_memory
// exists to prevent: the device counts nothing down and looks perfectly healthy
// doing it. The estimate's provenance is carried by clock_src, where the page
// can see it and say so; it does not belong in this flag.
static bool s_have_clock = false;

// --- HTTP Date fallback -----------------------------------------------------
// Some networks block outbound NTP (UDP 123) but allow HTTPS. Every HTTP
// response carries a "Date:" header (GMT); we can set the clock from it to
// ~1 s accuracy - plenty for a day countdown - over the port 443 that already
// works. Used only when SNTP times out.
static char s_date_hdr[48];

static esp_err_t date_event(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_HEADER &&
        e->header_key && strcasecmp(e->header_key, "Date") == 0) {
        strncpy(s_date_hdr, e->header_value, sizeof(s_date_hdr) - 1);
        s_date_hdr[sizeof(s_date_hdr) - 1] = '\0';
    }
    return ESP_OK;
}

// Convert a UTC struct tm to time_t (newlib has no timegm; mktime assumes
// local time). Proleptic Gregorian, seconds since 1970-01-01 UTC.
static time_t tm_to_utc(const struct tm *tm)
{
    static const int mdays[] = { 0,31,59,90,120,151,181,212,243,273,304,334 };
    long y    = tm->tm_year + 1900;
    long days = (y - 1970) * 365 + (y - 1969) / 4 - (y - 1901) / 100 + (y - 1601) / 400;
    days += mdays[tm->tm_mon];
    if (tm->tm_mon > 1 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0))
        days += 1;                          // leap day, this year, past February
    days += tm->tm_mday - 1;
    return ((time_t)days * 24 + tm->tm_hour) * 3600L + tm->tm_min * 60 + tm->tm_sec;
}

static bool http_date_sync(const char *url)
{
    s_date_hdr[0] = '\0';
    esp_http_client_config_t cfg = {
        .url               = url,
        .method            = HTTP_METHOD_HEAD,
        .event_handler     = date_event,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = 8000,
    };
    esp_http_client_handle_t cl = esp_http_client_init(&cfg);
    if (!cl) return false;
    esp_err_t r = esp_http_client_perform(cl);
    esp_http_client_cleanup(cl);
    if (r != ESP_OK || !s_date_hdr[0]) {
        ESP_LOGW(TAG, "HTTP date fallback failed (%s)", esp_err_to_name(r));
        return false;
    }

    // RFC 1123: "Wed, 24 Jul 2026 21:00:07 GMT"
    struct tm tm = { 0 };
    if (!strptime(s_date_hdr, "%a, %d %b %Y %H:%M:%S", &tm)) {
        ESP_LOGW(TAG, "Couldn't parse Date '%s'", s_date_hdr);
        return false;
    }
    time_t t = tm_to_utc(&tm);              // header is GMT/UTC
    struct timeval tv = { .tv_sec = t, .tv_usec = 0 };
    settimeofday(&tv, NULL);
    return true;
}

void ntp_apply_tz(void)
{
    device_config_t cfg;
    appcfg_load(&cfg);
    const char *tz = cfg.tz[0] ? cfg.tz : NTP_TZ;   // config, else the shipped default
    setenv("TZ", tz, 1);
    tzset();
}

bool ntp_set_from_epoch(int64_t epoch_s, const char *tz)
{
    // A client asserting a fact, so bound it. Outside this window the clock is
    // more misleading than absent: a countdown states a wrong day with total
    // confidence, and nothing looks broken.
    if (epoch_s < 1767225600LL || epoch_s > 4102444800LL)   // 2026-01-01 .. 2100-01-01
        return false;

    device_config_t cfg;
    appcfg_load(&cfg);
    bool synced = (cfg.clock_src == CLOCK_SRC_NTP && s_synced);

    // The TIMEZONE is taken either way, and that is the whole point: NTP is
    // precisely the source that cannot supply one. A synced device that refused
    // the zone would be stuck on the compiled-in default forever, which is US
    // Eastern and wrong for everybody else.
    bool tz_changed = false;
    if (tz && tz[0] && strcmp(cfg.tz, tz) != 0) {
        snprintf(cfg.tz, sizeof(cfg.tz), "%s", tz);
        tz_changed = true;
    }

    // The TIME is not. A phone is good enough to count days by, but it must
    // never displace an authoritative clock - only fill a missing one.
    if (!synced) cfg.clock_src = CLOCK_SRC_BROWSER;

    if (tz_changed || !synced) appcfg_save(&cfg);
    if (tz_changed) {
        ntp_apply_tz();
        ESP_LOGI(TAG, "timezone set from browser: %s", cfg.tz);
    }

    if (synced) return false;          // zone adopted, clock left alone

    ntp_apply_tz();
    struct timeval tv = { .tv_sec = (time_t)epoch_s, .tv_usec = 0 };
    settimeofday(&tv, NULL);
    s_synced = true;
    s_have_clock = true;

    struct tm lt;
    if (ntp_localtime_real(&lt)) {
        char buf[40];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &lt);
        ESP_LOGI(TAG, "clock set from browser: %s (tz %s)", buf, cfg.tz);
    }
    return true;
}

bool ntp_sync(int timeout_ms)
{
    // Timezone first, so localtime() is right the moment we get UTC.
    ntp_apply_tz();

    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
        3, ESP_SNTP_SERVER_LIST(NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3));
    esp_netif_sntp_init(&cfg);

    ESP_LOGI(TAG, "Syncing time (timeout %d ms)...", timeout_ms);
    esp_err_t r = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(timeout_ms));
    esp_netif_sntp_deinit();

    if (r != ESP_OK) {
        // NTP blocked/unreachable - fall back to the Date header over HTTPS.
        ESP_LOGW(TAG, "NTP timed out; trying HTTPS Date fallback...");
        if (!http_date_sync(NTP_HTTP_FALLBACK_URL)) {
            ESP_LOGW(TAG, "No time source - running without a clock");
            return false;
        }
        ESP_LOGI(TAG, "Time set from HTTPS Date header");
    }

    s_synced = true;
    s_have_clock = true;

    // Record that this clock is authoritative, so a later browser POST defers
    // to it instead of overwriting it with something a phone believes.
    device_config_t ac;
    appcfg_load(&ac);
    if (ac.clock_src != CLOCK_SRC_NTP) { ac.clock_src = CLOCK_SRC_NTP; appcfg_save(&ac); }

    struct tm now_tm;
    if (ntp_localtime(&now_tm)) {
        char buf[64];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &now_tm);
        ESP_LOGI(TAG, "Time synced: %s", buf);
    }
    return true;
}

bool ntp_is_synced(void)
{
    return s_synced;
}

// --- surviving a lost clock (#63) -------------------------------------------
// One u32 in the config namespace: the last time the device knew what time it
// was, to the nearest housekeeping cycle.
//
// Coarse on purpose. Written every 6 hours, so the estimate is at worst 6 hours
// stale, and days-until-a-date does not care about hours. Writing it per tap
// would be accurate, pointless, and a flash write on the tap path.
#define CLOCK_NS   "cfg"
#define CLOCK_KEY  "lastseen"
#define EPOCH_MIN  1767225600LL   // 2026-01-01
#define EPOCH_MAX  4102444800LL   // 2100-01-01

void ntp_remember_now(void)
{
    time_t now = time(NULL);
    if ((long long)now < EPOCH_MIN || (long long)now > EPOCH_MAX) return;  // nothing worth saving

    nvs_handle_t h;
    if (nvs_open(CLOCK_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u32(h, CLOCK_KEY, (uint32_t)now);
    nvs_commit(h);
    nvs_close(h);
}

// The clock half on its own: set the time from what was banked, and claim
// nothing. No config write, no needhelp, no log at warning level.
//
// Split out because it is now read at BOOT, before anything can speak, and the
// full version writes appcfg (clock_src) on the way through. Once per boot,
// every boot, on a device whose owner cares about flash - and for a clock that
// NTP usually replaces four seconds later, so the write would almost always be
// undone. Declaring a degraded clock is still the business of the late call,
// where it means what it says: network time was tried and failed.
bool ntp_seed_time_only(void)
{
    nvs_handle_t h;
    if (nvs_open(CLOCK_NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint32_t saved = 0;
    esp_err_t rc = nvs_get_u32(h, CLOCK_KEY, &saved);
    nvs_close(h);
    if (rc != ESP_OK || (long long)saved < EPOCH_MIN) return false;

    // Deliberately NOT advanced by uptime or anything clever. The remembered
    // time is the last moment we were sure of; seeding it exactly means the
    // estimate can only be BEHIND, never ahead. A countdown that is a few hours
    // late says 'three days' for a bit too long; one that runs ahead announces
    // the day itself early, which is the version that ruins a morning.
    struct timeval tv = { .tv_sec = (time_t)saved, .tv_usec = 0 };
    settimeofday(&tv, NULL);
    ntp_apply_tz();
    s_have_clock = true;      // a date to count from; clock_src says how good
    return true;
}

bool ntp_seed_from_memory(void)
{
    if (!ntp_seed_time_only()) return false;

    device_config_t cfg;
    appcfg_load(&cfg);
    if (cfg.clock_src != CLOCK_SRC_ESTIMATE) {
        cfg.clock_src = CLOCK_SRC_ESTIMATE;
        appcfg_save(&cfg);
    }

    // Say so. An estimate drifts, and the fix is somebody opening the page -
    // which hands over their phone's clock and promotes this back to a real
    // source. Without this the device counts down from a guess and looks
    // completely healthy doing it.
    needhelp_set(HELP_NO_CLOCK, "", true);

    ESP_LOGW(TAG, "no time source; running from the last known date (est.)");
    return true;
}

bool ntp_localtime_real(struct tm *out)
{
    if (!s_have_clock) return false;
    time_t now = time(NULL);
    localtime_r(&now, out);
    return true;
}

// --- dev date ----------------------------------------------------------------
// Three values read from every task that asks the date, written from the web
// server or the console, so they move together under one lock.
static portMUX_TYPE s_dev_mux   = portMUX_INITIALIZER_UNLOCKED;
static bool         s_dev_on    = false;
static int32_t      s_dev_days  = 0;     // added to the real local date
static int64_t      s_dev_until = 0;     // esp_timer microseconds

// Days since 1970-01-01 for a civil date. A copy of the usual algorithm rather
// than occasions.c's, so the clock does not depend on the calendar above it.
static long civil_days(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long)doe - 719468;
}

// The offset, or 0 when none is active. Expiry is noticed here, lazily, so
// nothing has to be scheduled to end it.
static int32_t dev_offset(void)
{
    int32_t days = 0;
    bool expired = false;
    portENTER_CRITICAL(&s_dev_mux);
    if (s_dev_on) {
        if (esp_timer_get_time() >= s_dev_until) {
            s_dev_on = false; s_dev_days = 0; expired = true;
        } else {
            days = s_dev_days;
        }
    }
    portEXIT_CRITICAL(&s_dev_mux);
    if (expired) ESP_LOGW(TAG, "dev date expired - back to the real date");
    return days;
}

bool ntp_localtime(struct tm *out)
{
    if (!ntp_localtime_real(out)) return false;
    int32_t days = dev_offset();
    if (days == 0) return true;

    // Move the DATE and keep the wall-clock time. Adding days * 86400 to the
    // epoch instead lands an hour off across a DST change, and at 23:30 that
    // is the wrong day.
    struct tm t = *out;
    t.tm_mday += days;
    t.tm_isdst = -1;
    time_t moved = mktime(&t);
    if (moved == (time_t)-1) return true;       // unrepresentable: keep the real one
    localtime_r(&moved, out);
    return true;
}

bool ntp_dev_date_set(int y, int m, int d, int hours)
{
    if (y < 2026 || y > 2099 || m < 1 || m > 12 || d < 1) return false;
    // Refuse 31 February rather than let mktime roll it into March: quietly
    // rehearsing a different date is exactly the failure this exists to expose.
    static const int mdays[] = { 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    if (d > mdays[m - 1] || (m == 2 && d == 29 && !leap)) return false;

    struct tm real;
    if (!ntp_localtime_real(&real)) return false;
    long offset = civil_days(y, (unsigned)m, (unsigned)d)
                - civil_days(real.tm_year + 1900, (unsigned)(real.tm_mon + 1),
                             (unsigned)real.tm_mday);

    if (hours <= 0) hours = NTP_DEV_HOURS_DEFAULT;
    if (hours > NTP_DEV_HOURS_MAX) hours = NTP_DEV_HOURS_MAX;

    portENTER_CRITICAL(&s_dev_mux);
    s_dev_days  = (int32_t)offset;
    s_dev_on    = (offset != 0);          // the real today is simply "no dev date"
    s_dev_until = esp_timer_get_time() + (int64_t)hours * 3600LL * 1000000LL;
    portEXIT_CRITICAL(&s_dev_mux);

    ESP_LOGW(TAG, "DEV DATE %04d-%02d-%02d (%+ld day(s)) for %d h - RAM only, a reboot ends it",
             y, m, d, offset, hours);
    return true;
}

void ntp_dev_date_clear(void)
{
    bool was;
    portENTER_CRITICAL(&s_dev_mux);
    was = s_dev_on;
    s_dev_on = false; s_dev_days = 0; s_dev_until = 0;
    portEXIT_CRITICAL(&s_dev_mux);
    if (was) ESP_LOGW(TAG, "dev date cleared - back to the real date");
}

bool ntp_dev_date_get(char *ymd, size_t sz, int *expires_s)
{
    if (ymd && sz) ymd[0] = 0;
    if (expires_s) *expires_s = 0;
    if (dev_offset() == 0) return false;

    int64_t until;
    portENTER_CRITICAL(&s_dev_mux);
    until = s_dev_until;
    portEXIT_CRITICAL(&s_dev_mux);

    struct tm t;
    if (ymd && sz && ntp_localtime(&t)) strftime(ymd, sz, "%Y-%m-%d", &t);
    if (expires_s) {
        int64_t left = (until - esp_timer_get_time()) / 1000000LL;
        *expires_s = left > 0 ? (int)left : 0;
    }
    return true;
}
