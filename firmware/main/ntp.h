// ---------------------------------------------------------------------------
// ntp.h - SNTP time sync (Stage 2). No RTC on the board, so the clock resets
// every power cycle and is re-synced here once Wi-Fi is up.
//
// A failure never blocks startup: if the clock can't be set, the scanner still
// runs; time-dependent features (countdown, HTTPS OTA cert checks) just wait
// for a good sync on a later boot.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <time.h>

// Set the timezone, start SNTP, and block up to timeout_ms for a valid time.
// Returns true if the clock was set. Call once after joining Wi-Fi.
bool ntp_sync(int timeout_ms);

// Apply the configured POSIX TZ to the C library. Safe to call any time; call
// it after changing appcfg.tz so localtime() picks the change up at once.
void ntp_apply_tz(void);

// Set the clock from a client-supplied UTC epoch, optionally with a POSIX TZ.
// This is how a device with no internet learns the date at all - NTP carries no
// timezone and may not be reachable, but the phone in the room knows both.
//
// The TIMEZONE is always adopted - NTP is precisely the source that cannot
// supply one, so a synced device still needs telling. The TIME is adopted only
// when the clock is not already NTP-synced: browser time FILLS a missing clock
// and never displaces an authoritative one.
//
// Returns false when the clock was left alone (implausible epoch, or already
// synced). A false return does NOT mean the timezone was ignored.
bool ntp_set_from_epoch(int64_t epoch_s, const char *tz);

// True if the system clock has been set from NTP this boot.
bool ntp_is_synced(void);

// --- surviving a lost clock -------------------------------------------------
// The device has no RTC, so a power cut plus an unreachable network leaves it
// with no date at all - and a countdown with no date is not a degraded
// countdown, it is a device that plays cue sounds and looks perfectly healthy
// while the one feature it exists for has vanished (#63).
//
// So a coarse last-known time is persisted (every housekeeping cycle, never per
// tap - this is flash), and seeded at boot when nothing better is available.

// Persist "roughly now". Cheap enough to call on a schedule, far too expensive
// to call on a tap.
void ntp_remember_now(void);

// Seed the clock from the remembered value. Only when no real source has been
// found: NTP and the browser both outrank it. Sets clock_src = ESTIMATED and
// raises needhelp, because an estimate drifts and the fix is a person opening
// the page. Returns true if a value was there to use.
bool ntp_seed_from_memory(void);

// The clock half alone: set the time from what was banked, and claim nothing -
// no clock_src write, no needhelp, no warning. For the one caller that runs
// BEFORE anything can speak, at boot, where the full version's config write
// would land once per boot for a clock NTP usually replaces seconds later.
//
// Declaring a degraded clock stays with ntp_seed_from_memory(), where it means
// what it says: network time was tried, and failed.
bool ntp_seed_time_only(void);

// Fill *out with the current LOCAL time. False if the clock isn't set yet.
//
// This is the CALENDAR's today: while a dev date is active (below) the date is
// moved to it and the wall-clock time is kept. Everything that decides what a
// tap says reads this, which is what makes a dev date test the real path.
bool ntp_localtime(struct tm *out);

// The same, but never moved by a dev date. For things that record what
// actually happened - telemetry days, tap log stamps, failure reports - and for
// feed retirement, which must not retire a record early because somebody is
// rehearsing Christmas in September.
bool ntp_localtime_real(struct tm *out);

// --- dev date ----------------------------------------------------------------
// A pretend "today" for rehearsing calendar scenarios on a networked unit, where
// time-set is refused because NTP always wins.
//
// It is a DAY OFFSET applied inside ntp_localtime(), never settimeofday(): the
// real clock stays real, so TLS, OTA and feed checks are untouched and NTP has
// nothing to fight. RAM only - never written to NVS - so a reboot ends it, and
// it expires on its own. A dev date that could survive a power cut is how one
// ends up on a gift.
#define NTP_DEV_HOURS_DEFAULT 4
#define NTP_DEV_HOURS_MAX     24

// Pretend today is y-m-d for `hours` (0 = the default, capped at the max).
// False, and nothing changes, when the real clock is not set - the offset is
// measured from the real today - or the date does not exist.
bool ntp_dev_date_set(int y, int m, int d, int hours);

// End it now. Harmless when none is active.
void ntp_dev_date_clear(void);

// True while one is active. `ymd` (optional, >= 11 bytes) gets "YYYY-MM-DD",
// `expires_s` (optional) the seconds left. Expiry is noticed here and in
// ntp_localtime(), so an expired date is reported as none.
bool ntp_dev_date_get(char *ymd, size_t sz, int *expires_s);
