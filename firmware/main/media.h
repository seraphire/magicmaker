// ---------------------------------------------------------------------------
// media.h - where clips live, and the map that makes the numbers mean anything.
//
// The deployed layout is numbered:
//
//   sys/                  the floor. Never numbered, never removed, shipped in
//     num/ prompt/ cue/   the firmware image. sys/cue/chime is where every
//     next-pack           unresolvable cue lands.
//   my/                   recorded HERE, by the person holding the reader.
//     name/ cue/          Never published. Searched first.
//     pak/<slug>/name/    one voice's own copy of a name - by SLUG (myname.h)
//     set/<n>/cue/
//   pak/<n>/              downloaded, and removable
//     name/ cue/
//     set/<m>/            the theme's framing clips, at the root of its dir
//       name/ cue/        optional overrides
//
// WHY NUMBERS. CD_PATH_MAX is 96 and a tap composes a path inside it. Spelled
// out, the worst case is 89 of 96; numbered it is 58 (CD_WORST_PATH computes
// it, so the figure here cannot drift away from the one the build checks), and
// the thirty-odd characters bought back are what let a theme id grow past
// sixteen characters later.
//
// THE NUMBERS ARE DEVICE-LOCAL AND MUST NEVER LEAVE. Two readers will number
// the same pack differently depending on the order they installed things, so a
// manifest addresses packs by id, and anything stored - band.bind,
// occasion.theme, the vocative list - keeps the slug and translates through
// here at load. If a number appears in a manifest, in NVS, in an export or on
// a screen, it is a bug. It is the same trap personalization.md describes for
// owners: a number in a path is a bitmask over a table, wearing a directory
// name.
//
// They are allocated monotonically and never reused. Free 3 when a pack is
// removed and hand it to the next one installed, and every reference that
// survived the removal now points at a different character - silently, in
// someone else's house.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>

// The longest directory a clip can sit in, as a character count:
//
//     /spiffs/pak/<nnnn>/set/<mmmm>
//
// Exported because countdown.h budgets CD_PATH_MAX against it and there must be
// exactly one description of this layout. There were three - `/spiffs/sets/`,
// `/spiffs/cd/sets/` and the real one - and the two wrong ones were what the
// compile-time path asserts were checking, so those asserts were guarding a
// directory that had stopped existing.
//
// FOUR DIGITS EACH, and that is the part a spelled-out path could not have.
// Pack and set numbers are allocated monotonically and NEVER REUSED, so they
// only ever climb: a device that installs and removes a pack a few times a year
// for a decade is into three digits, and the number is in the path. Budgeting
// zero digits for them - which is what a `/spiffs/sets/<theme>/` model does -
// is budgeting for a device that has never had a pack replaced.
#define MEDIA_NUM_DIGITS 4
#define MEDIA_WORST_DIR  (sizeof("/spiffs/pak/") - 1 + MEDIA_NUM_DIGITS + \
                          sizeof("/set/")       - 1 + MEDIA_NUM_DIGITS)

// EACH PACK SAYS WHAT IT IS. pak/<n>/pack.json carries the pack's id, its
// label, and its themes with their numbers. Nothing central lists them, so
// installing a pack is ONE directory write and the table can never disagree
// with the filesystem - it is derived from it. A central id->number map would
// be a second source of truth about the same fact, and a power cut between
// "write the files" and "rewrite the map" would leave either a pack that
// exists and is invisible, or an entry pointing at nothing.
//
// The deployed pack.json is the SAME DOCUMENT as the source and published one,
// trimmed by one rule: ANYTHING A SCREEN SHOWS STAYS, anything only an author
// or a publisher needs goes. So it carries label, kind, voice, summary and each
// theme's label/icon/blurb - the device serves its own web UI and may not be
// able to reach the source, and a Themes page showing "birthday" where the pack
// says "Birthday, counting down to somebody's day" is a worse page for the sake
// of 210 bytes.
//
// Dropped: notes (2 KB of authoring rationale), visibility (a publishing
// property, meaningless once installed), and the name catalogue - which is the
// load-bearing one. That is data for CHOOSING, queried on the source while
// somebody types into the config page, and it has no business on a partition
// shared with audio.
//
// THIS MODULE CACHES ONLY IDS AND NUMBERS, on purpose. Those are read on every
// tap, so they belong in a static table. The display strings are read once when
// somebody opens a web page, by a handler that is already allocating a response
// - caching them would cost several KB of static RAM to save a file read that
// happens when a human is looking at a screen. Serve pak/<n>/pack.json straight
// out of the filesystem instead.
//
// sys/next-pack is the one exception, and only because it is the one fact a
// scan cannot recover: numbers are never reused, so after pak/3 is removed the
// disk's highest is 2 and a scan alone would hand 3 out again. media_init()
// takes whichever of (highest on disk + 1) and the stored counter is greater,
// so a lost counter cannot collide and a counter ahead of the disk is honoured.
//
// Call once at boot, after the filesystem is mounted and before anything
// resolves a clip. Safe to call again; it rescans.
//
// A device with no pak/ has no packs - a reader that can still speak its
// prompts, chime and count, because all of that is sys/. That is a coherent
// device rather than a broken one, and it is why the floor depends on none of
// this.
void media_init(void);

// The next pack number to hand out. Monotonic, never reused. For the reconciler
// when it installs something new.
int  media_next_num(void);

// How many packs are installed, and the nth one's number. Iteration order is
// the map's order, which is install order, which is ascending number.
int  media_pack_count(void);
int  media_pack_num(int i);

// "/spiffs/pak/1/set/2" for a theme slug, or false if no installed pack
// carries it. `sz` should be at least MEDIA_DIR_MAX.
#define MEDIA_DIR_MAX 32
bool media_set_dir(const char *theme, char *out, size_t sz);

// "/spiffs/pak/1" for a pack number.
bool media_pack_dir(int num, char *out, size_t sz);

// The SLUG of an installed pack, by number - "walt-imagineering" for 1.
//
// Exists because of the rule at the top of this file: a number that reaches a
// screen is a bug. Anything reporting which pack answered has to say who, and
// only this module can turn the local handle back into the name.
#define MEDIA_SLUG_MAX 32
bool media_pack_slug(int num, char *out, size_t sz);

// The number of the installed pack with this slug, or -1.
int  media_pack_num_by_slug(const char *slug);

// A CALENDAR-LINKED cue pack: pack.json says "occasion_only": true. Its cue/
// folder is never layered as an ordinary pack's is; it speaks only while an
// occasion naming it is in its window (cuepack.h, sounds.c). False for anything
// not installed.
bool media_pack_occasion_only(int num);

// The pack number owning a "/spiffs/pak/<n>/..." path, or -1. For turning a
// resolved directory back into "who said that" without re-doing the lookup.
int  media_dir_pack_num(const char *dir);

// --- voice order -----------------------------------------------------------
// WHICH PACK ANSWERS, when more than one could. Until there were two voices the
// question never came up and the answer was install order, which is a tiebreak
// standing in for a decision nobody had made.
//
// A comma-separated list of pack SLUGS, most preferred first:
// "halloween-caretaker,walt-imagineering". Slugs and not numbers, for the
// reason at the top of this file - a stored number means a different character
// on the next reader. Any installed pack the list does not name follows, in
// install order, so an EMPTY list is exactly what this device did before the
// order existed.
//
// Sized for the packs a household actually cares to order rather than for
// PACK_MAX at full slug length: naming two settles every collision between
// them, and the rest append.
#define MEDIA_VOICE_ORDER_LEN 128
void media_set_voice_order(const char *csv);

// The nth pack number in VOICE order, or -1 past the end.
//
// SEPARATE FROM media_pack_num(), which stays install order on purpose:
// sounds.c layers the cue table across packs in that order (`sounds.c:192`) and
// cli.c lists them in it. Whether cues should follow the voice order is a real
// question and not this one, so redefining the existing call would have changed
// cue precedence as a side effect nobody asked for.
int  media_pack_num_pref(int i);

// Resolve a theme, asking `pack` (a slug) FIRST if it carries it, then falling
// back to the voice order. NULL or empty `pack` means no preference, which is
// exactly media_set_dir().
//
// The preference is a parameter rather than a stored reordering because it is
// per-tap: a seasonal rule or a tapped theme card promotes one pack for one
// sentence, and mutating the household's order to say so would leave it wrong
// the moment the tap ended.
bool media_set_dir_pref(const char *pack, const char *theme, char *out, size_t sz);

// The order's parsing and fallback walk, as a table, run by `selftest`.
// Stands the real pack table aside and uses a known one, so it needs no packs
// installed and no mounted partition.
void media_order_selftest(int *pass, int *total);
