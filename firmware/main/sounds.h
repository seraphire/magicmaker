// ---------------------------------------------------------------------------
// sounds.h - the assignable sound "actions" in one place, shared by the tap
// loop (main.c) and the web band-manager (portal.c) so they never drift.
//
// Each sound has a short id ("chime"), a file path, and the animation that
// plays with it. "random" is a first-class action too: a band assigned the
// random action is stored with an EMPTY sound value and plays a random pick on
// each tap (while still being a named band with its own countdown settings).
// ---------------------------------------------------------------------------
#pragma once
#include <stddef.h>
#include <stdbool.h>
#include "leds.h"          // anim_id_t

#define SOUND_RANDOM_ID "random"   // the "surprise me" action; stored as ""

// Scan the filesystem for assignable sounds. Call once, after the data
// partition is mounted and before anything asks for the list.
//
// The list used to be a compiled-in array, which meant the device could only
// ever report what it was BUILT with - drop a new pack on the filesystem and
// nothing, including the web page, knew it was there.
void sounds_init(void);

// The list is of GROUPS, not files: "chime" covers chime.wav plus any chime-1,
// chime-2 beside it, and one tap picks between them. That keeps a twelve-clip
// pack from flooding the dropdown with twelve entries.
int         sound_count(void);
const char *sound_path(int i);     // "/spiffs/chime.wav", or NULL if out of range
const char *sound_id(int i);       // "chime" (stable storage key), or NULL
const char *sound_label(int i);    // "Chime" (friendly display name), or NULL
int         sound_variants(int i); // how many clips are behind the group

// Animation that goes with a sound path (ANIM_CELEBRATE if it's not listed).
anim_id_t   sound_anim(const char *path);

// The colour paired with that animation, from the owning pack's anim.json
// (pak/<n>/anim.json - see sounds.c). 0x000000 means no colour was decorated,
// which a caller reads as "the routine's own default" exactly the way
// leds_play_rgb()'s rgb==0 does - it is not black, because nothing here plays
// black on purpose.
//
// Per-card colour is out of scope (entry_t is unchanged, deliberately - see
// sounds.c): a band whose owner kept the pack's animation keeps the pack's
// colour too, and a band overridden to a DIFFERENT animation gets 0, because
// the colour belonged to the binding the owner left.
uint32_t    sound_rgb(const char *path);

// The name/colour parsing above, run by `selftest`, against an in-memory
// anim.json string - a real one lives under an installed pack, which
// selftest has neither.
void sounds_anim_selftest(int *pass, int *total);

// id -> stored sound value: a known id yields its path; "random" yields "" (the
// random sentinel). Returns false for an unknown id (so a crafted POST can't
// inject an arbitrary path).
bool        sound_path_for_id(const char *id, char *out, size_t sz);

// The floor cue, named once. Not a preference and not a default anybody should
// feel free to change: assets.c refuses to remove anything under sys/ by PLACE
// rather than by name, and sys/cue/chime.mp3 is the file that protection exists
// to protect. Spelling "chime" again at a call site would be a second thing to
// keep true, and the two would eventually disagree on a device nobody can reach.
#define SOUND_FLOOR_ID "chime"

// Why a cue id ended up playing whatever it played.
//
// #57, and it is worth stating the reasoning rather than just the rule. The
// fallback here used to be a RANDOM installed cue, which is the worst answer
// available: the tap makes a pleasant noise, nothing looks broken, and the
// actual fault - "this card is assigned to a sound that is not installed" -
// stays invisible for the life of the device. A wrong-but-plausible output is
// worse than an obviously wrong one, because only one of the two ever gets
// fixed.
//
// So resolution is a fixed chain, and it reports which rung it stopped on. The
// reason is half the point: it is what lets a page say "assigned to `creak`,
// which is not installed" instead of leaving somebody to notice, a year later,
// that one card has never sounded like the others.
typedef enum {
    CUE_EXACT = 0,       // the id named a cue this device actually holds
    CUE_RANDOM,          // the id was SOUND_RANDOM_ID: surprise me, on purpose
    CUE_THEME_DEFAULT,   // the active theme declared a stand-in (see sounds.c)
    CUE_FLOOR,           // nothing named it; SOUND_FLOOR_ID stood in
    CUE_NONE,            // not even the floor is installed
} cue_why_t;

// Resolve a cue id to the clip that should play, and say why it is that clip.
// The chain is theme default -> SOUND_FLOOR_ID -> nothing, in that order, and
// it is the same chain every time: a card that cannot resolve must fail the
// SAME way on every tap, or the fault reads as flakiness rather than as a
// missing file.
//
// `out` receives a logical path (feed it to sound_pick) for every result except
// CUE_RANDOM, which writes "" because that choice belongs to the caller - a
// random pick is the right answer exactly once, when somebody asked for one,
// and never as a consolation prize.
//
// Deliberately stateless: nothing is latched about the last failure. The answer
// is re-derivable at any moment from the id and what is on flash, so a page
// asks per band and gets a fact rather than a memory. Same argument needhelp.h
// makes for not persisting its condition - install the missing theme and the
// complaint stops, with nothing left holding a stale flag.
cue_why_t   sound_resolve_cue(const char *id, char *out, size_t sz);

// One short human fragment for a log line or a page, phrased to follow the id:
// "creak is not installed - the floor cue is standing in".
const char *sound_cue_why_text(cue_why_t why);

// Stored sound value -> id for display: "" (or NULL) yields "random"; a known
// path yields its id. Returns false for an unknown path.
//
// Both lookups strip a trailing "-N" first, so a band pinned to a specific
// variant still answers as its group - and, more importantly, keeps its
// animation. Matching the exact path meant a pinned variant fell through to the
// default, which reads as a lighting bug rather than a naming one.
bool        sound_id_for_path(const char *path, char *out, size_t sz);

// Turn a stored sound value into the clip that should actually play. The stored
// value is a LOGICAL base name - "/spiffs/chime.wav" means chime or any of its
// numbered variants - and one is chosen at random per call.
//
// Called at tap time, never at enrollment: picking once when the band is set up
// would lock it to whichever clip happened to exist that day. Writes the input
// through unchanged if nothing resolves, so a missing file fails the way it
// always did.
void        sound_pick(const char *logical, char *out, size_t sz);

// --- calendar-linked cue packs (cuepack.h) ----------------------------------
// While an occasion naming a cue pack is in its window, sounds_init() layers
// that pack's cue/ folder: a name matching a cue already known REPLACES it
// (LAYER_OCCASION - above packs and the theme, below my/cue), and anything else
// joins the POOL, which the random action draws from and nothing can be
// assigned to.
//
// Windows open and close with the date, so the table has to be rebuilt when
// they do. Any task may mark it dirty (a feed sync, a dev date); only the main
// loop polls, for the reason main.c gives for the pack-map rescan.
void        sounds_occasions_mark_dirty(void);
void        sounds_occasions_poll(void);

// The packs speaking now, winner first: "disney-halloween,halloween-sounds",
// or "" when no window is open.
const char *sounds_occasion_packs(void);

// Pool clips (logical base paths, variants expand at play like any group).
int         sound_pool_count(void);
const char *sound_pool_path(int i);

// Was group i re-costumed by an open occasion pack?
bool        sound_is_occasion(int i);

// What the random action draws from: every assignable group, then the pool.
int         sound_random_count(void);
const char *sound_random_path(int i);
