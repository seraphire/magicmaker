// ---------------------------------------------------------------------------
// namekeep.h - which name clips THIS device has any use for.
//
// A voice ships one name bank for every household it serves: Walter's pack 1
// carries Joe, Sam, Ben, Robin and whoever is recorded next. Until now every
// device downloaded the whole bank, so a bench reader held the gift's names and
// the gift would one day hold hundreds it will never say. Ben, 3 Dec 2026: "The
// only names that should be sent to the device should be the names that are
// actually referenced."
//
// Referenced means anything the countdown can be asked to say a name for:
//   - a person's id, and each of their "also called" spellings (slugged)
//   - the clip id of every address recorded against them
//   - every occasion owner and occasion group name, user or subscribed
//   - every card's person, which is what a v1 device's people looked like
//   - `somebody`, always: it is the anonymous fallback, and pack_has_names()
//     in countdown.c relies on a voice's name/ directory never being empty
//
// A name clip is any audio file under pak/<n>/name/ or pak/<n>/set/<s>/name/.
// Its id is the file name less the extension, a trailing variant "-N" and a
// trailing "-poss": ben-poss-2.mp3 is `ben`. Nothing else is filtered.
//
// The set is held as 64-bit hashes (2 KB, static) for the same reason assets.c
// keeps its "seen" set that way: a collision keeps one unused clip, it never
// drops a wanted one.
//
// FAIL OPEN. Until namekeep_end() has closed a complete set - never called, or
// too many ids to hold - namekeep_wanted() answers true for everything, which
// is exactly the behaviour before this file existed.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NAMEKEEP_MAX 256          // hashes; 16 people x ~13 ids each, plus occasions

// Build the set: begin, add each id, end. Ids are normalised as they arrive -
// lower-cased, spaces to '-', anything else dropped, "-poss" removed - so a
// spelling typed as "Big Guy" matches big-guy-poss-2.mp3.
void namekeep_begin(void);
void namekeep_add(const char *id);
void namekeep_add_csv(const char *csv);     // "Joe,Joseph" - each part, slugged
void namekeep_end(void);

// Turn the filter off again (fail open). For tests, and for a refresh that
// could not complete.
void namekeep_off(void);

bool namekeep_ready(void);

// True unless `rel` (storage-relative, e.g. "pak/1/name/joe-2.mp3") is a name
// clip whose id is not in the set.
bool namekeep_wanted(const char *rel);

// Is `rel` a name clip at all? Writes its id to `id` when it is.
bool namekeep_clip_id(const char *rel, char *id, size_t sz);

// The set as one 16-hex-digit string, independent of the order ids were added,
// "" when not ready. Stored beside the pack version so that a change of people
// makes the next check run the pack again instead of short-circuiting on it.
void namekeep_fingerprint(char out[17]);

// Rebuild the set from the household's records (person.c on the device; a
// no-op stub on the host, where tests drive begin/add/end themselves).
void namekeep_refresh(void);
