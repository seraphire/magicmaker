// ---------------------------------------------------------------------------
// cuepack.h - which calendar-linked cue packs are speaking, and in what order.
//
// A calendar occasion may name cue packs: "cues": ["halloween-sounds",
// "disney-halloween"]. While that occasion's window is open, each named pack's
// cue/ folder joins the tap sounds (sounds.c does the layering):
//
//   - a file whose name matches a cue the device already has REPLACES it, for
//     every card bound to that cue, until the window closes;
//   - anything else joins the random pool only. It is never assignable, so no
//     card can end up bound to a sound that goes quiet on 2 November.
//
// A pack whose pack.json says "occasion_only": true is never layered outside
// such a window - with no occasion naming it, it is silent all year.
//
// This file is only the two pieces with no filesystem or NVS in them, so the
// host tests can run them as shipped: reading the feed field, and ordering the
// packs when more than one window is open. Ben, 14 Sep 2026:
//
//   PACKS HAVE NO PRIORITY; FEEDS DO. The winning pack is the one named by the
//   winning occasion - highest feed priority, then the nearer date, then the
//   lower feed number (the feed subscribed to first, the same tiebreak the
//   shadow rule uses). Within one occasion's list, earlier slugs win.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"

#define CUEPACK_MAX      4                        // packs one occasion may name
#define CUEPACK_SLUG_MAX 32                       // a pack slug, with its NUL
#define CUEPACK_CSV_MAX  (CUEPACK_MAX * CUEPACK_SLUG_MAX)

// --- the cue link's own window ----------------------------------------------
// Ben, 20 September 2026. An occasion's cue packs used to be live for the
// WHOLE countdown window, because sounds.c gated them on occ_in_window() - the
// same test the contest uses. Halloween with a 30-day lead therefore dressed
// every tap from 1 October, and a birthday (lead_days 0, which means
// UNBOUNDED) would have dressed every tap of the year.
//
// So the link carries its own window, and defaults to THE DAY:
//
//     "cues": ["party-horns"], "cue_lead_days": 0, "cue_trail_days": 0
//
// Party horns on the birthday and not before it. Halloween keeps its month by
// asking for it (cue_lead_days 30) rather than by everybody getting it.
//
// The alternative was to gate cues on occ_phase() for everyone, which fixes
// the same bug but as a BEHAVIOUR CHANGE - Halloween would lose its run-up
// whether its author wanted that or not, and the only way back would be a
// season, so every dated backdrop would be written twice with the dates kept
// in step by hand. As a setting, one occasion carries both.
//
// Stored in the SAME NVS string as the slugs, "30,0|a,b", because occ_cues_set
// writes one value per slot and skips the write when nothing changed - a check
// that matters when every refresh passes through it for every occasion every
// six hours. Two more keys would triple the entries and lose it. A slug cannot
// contain '|' (slug_ok allows a-z, 0-9 and '-'), so the split is unambiguous.
#define CUEPACK_WINDOW_ALL  (-1)   // no window stored: a record written before
                                   // this existed, which meant the whole
                                   // occasion window and still does
#define CUEPACK_WIN_DAYS_MAX 366   // a year; anything more is a typo
#define CUEPACK_WIN_MAX      10    // "366,366|" and its NUL
#define CUEPACK_STORE_MAX    (CUEPACK_CSV_MAX + CUEPACK_WIN_MAX)

// "cue_lead_days" / "cue_trail_days" from a feed's occasion object. ABSENT IS
// ZERO - the day itself - which is the whole point of the default. Out of
// range or not a number is also zero: the device skips what it cannot read
// rather than refusing to speak, and the publisher validates on write.
void cuepack_window_from_json(const cJSON *obj, int *lead, int *trail);

// lead/trail + a slug csv -> the stored value. Returns the length written, or
// 0 if it did not fit (in which case `out` is empty).
size_t cuepack_store(int lead, int trail, const char *csv, char *out, size_t sz);

// The other half: reads the window out of a stored value and returns a pointer
// to the SLUG LIST INSIDE IT. Never NULL. A value with no window reads as
// CUEPACK_WINDOW_ALL, so a device that reboots before its next refresh goes on
// behaving exactly as it did.
const char *cuepack_split(const char *stored, int *lead, int *trail);

// Is the cue window open? `days` is occ_days_remaining() and `span` is the
// occasion's span_days, so this mirrors occ_in_window() with the cue numbers
// in place of the countdown's. CUEPACK_WINDOW_ALL is always open - the caller
// has already established the occasion itself is in window.
bool cuepack_window_open(int lead, int trail, int days, int span);

// A feed document's "cues" value -> "halloween-sounds,disney-halloween".
//
// Absent, null or not an array stores nothing, and that is a CLEAR: the field
// is the publisher's, rewritten on every refresh like the dates, so a feed that
// stops naming packs stops them. An entry that is not a usable slug (a-z, 0-9
// and dashes, 1-31 characters) is skipped and counted in *bad, and the rest
// close up behind it. A repeat is dropped. Past CUEPACK_MAX, the first four in
// the document's order are kept and the rest counted in *over.
//
// Returns how many were kept.
int cuepack_from_json(const cJSON *arr, char *csv, size_t sz, int *bad, int *over);

// One open occasion that names cue packs.
typedef struct {
    const char *csv;        // its "cues", as cuepack_from_json stored them
    uint8_t     feed_prio;  // higher wins
    int         days_abs;   // distance from its date in days; nearer wins
    uint8_t     feed_num;   // lower wins a tie
} cuepack_src_t;

// Every pack the open occasions name, winner first, each slug once. A slug two
// occasions both name takes the place of the better one. Returns the count
// written to `out` (at most `max`). `n` above 64 is read as 64.
int cuepack_order(const cuepack_src_t *src, int n, char out[][CUEPACK_SLUG_MAX], int max);
