// ---------------------------------------------------------------------------
// special.h - what has been HEARD, so the ring knows when to stop sparkling.
//
// A pack can mark some of its lines special (the `sparkle` map in a set's
// script.json). While a special line is owed and nobody has heard it, the ring
// sparkles; the first tap that plays it stops the sparkle. That is the whole
// feature - docs/sparkle-rules-plain.md.
//
// This file holds ONE half of it: the note that something was heard. It is
// deliberately NOT a list of what is special. What is special is the pack's to
// say and changes when somebody publishes; what has been heard is the device's
// own and changes when somebody taps. Keeping them apart is what lets a
// republished pack re-arm its specials without anything here having to notice.
//
// ONE MARKER PER OCCASION, {rule, span}:
//
//   rule  which flagged rule was heard, as countdown.c packs a rule key
//   span  the run of days it belongs to, as the occasion's own date
//
// One is enough because the three script sections are mutually exclusive on any
// given day - `days` while counting down, `during` inside the event, `after`
// while trailing - and one rule wins within a section. So at most one special
// per occasion can be owed at a time, and two owed at once always means two
// different occasions.
//
// The span being the DATE is what re-arms a birthday next year (a different
// date, so the marker no longer matches) and what re-arms an occasion whose
// date was moved. The rule being the KEY is what re-arms it when a pack is
// republished with a different rule: nothing here tries to decide whether two
// rule keys "mean the same line".
//
// PERSISTED, unlike pending.h and needhelp.h, and for the opposite reason: this
// is not a re-derivable condition, it is a thing that happened. A reboot that
// forgot it would make the device sparkle for a moment the household already
// had, and hand the same "special" line out twice.
//
// UNDER A DEV DATE THE MARKER IS RAM ONLY (17 Sep contract). Testing a date
// must not be able to spend a real household's moment.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Load the markers from NVS. Safe to call before anything else; a device with
// no record yet simply has nothing heard.
void special_init(void);

// Has this exact special already been heard? False for any slot out of range,
// which is the safe answer: an unheard special sparkles and can be spent, where
// a wrongly "heard" one is silently lost.
bool special_is_heard(int slot, int32_t span, uint32_t rule);

// Write the marker. Called AFTER the clips actually play, never when they are
// chosen - a tap whose audio could not start leaves the special owed, the same
// rule quiet hours follows. Persists unless a dev date is in force.
void special_mark_heard(int slot, int32_t span, uint32_t rule);

// What the device remembers for a slot, for `status` and the API. Either output
// may be NULL. False when nothing is recorded for it.
bool special_marker(int slot, int32_t *span_out, uint32_t *rule_out);

// Forget everything. Factory reset only - there is no "re-arm" button, because
// a special that could be handed out again on demand is not a special.
void special_forget_all(void);

// The marker table's own arithmetic, asserted off the device.
void special_selftest(int *pass, int *total);
