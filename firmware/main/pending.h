// ---------------------------------------------------------------------------
// pending.h - "there is something here worth a tap."
//
// A bitset of reasons the device would like to be noticed, and one question it
// answers: is anything waiting? The idle animation reads that answer and adds
// a sparkle, so a device with news looks different from one without, BEFORE
// anybody touches it.
//
// Why a set rather than a flag: the sources are unrelated and arrive
// independently - an update that needs a person today, a milestone the
// countdown wants to announce later - and each has to be able to clear its own
// reason without guessing whether the others are still true. A single flag
// makes the last writer the truth, which is how a device ends up sparkling for
// a problem that was fixed an hour ago.
//
// DELIBERATELY RAM-ONLY, for the same reason needhelp is (see needhelp.h): the
// state is re-derived, so fixing the cause stops the sparkle without anything
// having to go back and clear a flag. A persisted version can outlive its
// reason, and a device asking for attention it no longer needs teaches its
// owner to ignore it.
//
// This is NOT a countdown indicator. The sparkle says "something is waiting",
// not "the trip is close" - the countdown speaks for itself when tapped, and a
// device that glittered harder as a date approached would be pure decoration
// dressed up as information (decision 1.9).
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>

typedef enum {
    PENDING_NEEDHELP = 0,   // an update the device cannot finish alone
    PENDING_MILESTONE,      // a countdown moment worth announcing (Phase 4)
    PENDING_SOURCE_MAX
} pending_src_t;

void pending_set(pending_src_t src);
void pending_clear(pending_src_t src);
bool pending_any(void);
bool pending_is_set(pending_src_t src);

// Which sources are up, as a bitmask - for `status` and the web page, so
// "why is it sparkling" has an answer that isn't a guess.
unsigned pending_mask(void);
