// ---------------------------------------------------------------------------
// quiet.h - quiet hours: the window in which the device does not SPEAK.
//
// It governs the voice and nothing else. Syncs, updates, check-ins, the audit
// log, telemetry, the web page and the API all run around the clock, unchanged.
// A household that sets quiet hours is saying "don't speak", not "stop
// working" - see docs/quiet-hours.md.
//
// A tap inside the window still works: it lands in taplog, it counts in
// telemetry, and the ring answers it with a splash (leds_sleepy_*). What it
// must not do is SPEND what it would have said - the day's greeting, an owed
// one-time line, a special day's sparkle all stay owed for the first tap after
// the window. That rule lives at the call sites, which simply do not run the
// deciding code while this returns true; there is nothing here to get wrong.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>

// Are we inside the household's quiet window right now?
//
// FALSE without a valid clock or without a timezone, always. Guessing at 3 a.m.
// is the failure that matters, and a device that has just been set up has
// neither - so an unconfigured device behaves exactly as it did before quiet
// hours existed.
bool quiet_now(void);

// Is the window switched on at all? For the page and `status`: "on, but the
// clock isn't set" and "off" are different states and should not look alike.
bool quiet_configured(void);

// Why quiet_now() said what it did, as a fixed string for logs and `status`:
// "off", "no clock", "no timezone", "quiet", or "awake".
const char *quiet_reason(void);

// Re-read the config. Call after any save that could touch quiet_* or tz.
void quiet_refresh(void);

// --- the pure part, so the arithmetic can be tested off the device ----------
// Minutes since local midnight, all three, 0..1439.
//
//   from < to   a plain window:      from <= now < to
//   from > to   wraps past midnight: now >= from || now < to
//   from == to  EMPTY - never quiet, never all day.
//
// Empty is the only safe reading of a zero-length window. The other one is a
// device that is mute for twenty-four hours because two fields matched, and
// nothing on the page would look wrong.
bool quiet_window_contains(int from_min, int to_min, int now_min);
