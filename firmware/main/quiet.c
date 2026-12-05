// ---------------------------------------------------------------------------
// quiet.c - see quiet.h.
// ---------------------------------------------------------------------------
#include <string.h>
#include <time.h>
#include "quiet.h"
#include "appcfg.h"
#include "ntp.h"
#include "esp_log.h"

static const char *TAG = "quiet";

// A cached copy of the three fields, so the idle loop is not reading NVS at
// 50 Hz. Refreshed on demand and by quiet_refresh() after a save.
static bool s_loaded;
static bool s_on;
static int  s_from_min;
static int  s_to_min;
static bool s_have_tz;

// And a one-second cache of the answer itself: the main loop asks every frame,
// and the answer cannot change more often than the minute hand.
static time_t     s_at;
static bool       s_was;
static const char *s_why = "off";

static void load(void)
{
    device_config_t cfg;
    appcfg_load(&cfg);
    s_on       = cfg.quiet_on;
    s_from_min = cfg.quiet_from_min;
    s_to_min   = cfg.quiet_to_min;
    s_have_tz  = cfg.tz[0] != '\0';
    s_loaded   = true;
}

void quiet_refresh(void)
{
    load();
    s_at = 0;                       // drop the answer cache too
    ESP_LOGI(TAG, "quiet hours %s %02d:%02d-%02d:%02d%s",
             s_on ? "on" : "off",
             s_from_min / 60, s_from_min % 60, s_to_min / 60, s_to_min % 60,
             s_have_tz ? "" : " (no timezone - treated as off)");
}

bool quiet_window_contains(int from_min, int to_min, int now_min)
{
    if (from_min == to_min) return false;         // empty, never all day
    if (from_min <  to_min) return now_min >= from_min && now_min < to_min;
    return now_min >= from_min || now_min < to_min;   // wraps past midnight
}

bool quiet_configured(void)
{
    if (!s_loaded) load();
    return s_on;
}

const char *quiet_reason(void)
{
    quiet_now();                    // refresh the cached answer and its reason
    return s_why;
}

bool quiet_now(void)
{
    if (!s_loaded) load();
    if (!s_on)     { s_why = "off";         return false; }
    if (!s_have_tz) { s_why = "no timezone"; return false; }

    time_t now = time(NULL);
    if (now == s_at) return s_was;            // same second, same answer

    // The REAL local time, never a dev date's. A dev date moves the day and
    // keeps the wall clock, so it cannot change this answer anyway - and
    // reading the real one keeps "is the house asleep" a fact about the house.
    struct tm tm;
    if (!ntp_localtime_real(&tm)) {
        // Deliberately NOT cached. The clock arriving is the one event that
        // changes this answer without anything else changing, and a device
        // that went on saying "no clock" for the rest of the second it landed
        // in is a second of the wrong answer for no reason.
        s_why = "no clock";
        return false;
    }

    s_was = quiet_window_contains(s_from_min, s_to_min,
                                  tm.tm_hour * 60 + tm.tm_min);
    s_why = s_was ? "quiet" : "awake";
    s_at  = now;
    return s_was;
}
