// ---------------------------------------------------------------------------
// needhelp.h - "I can't finish this on my own."
//
// Some updates the device genuinely cannot apply by itself: an audio pack that
// declares a firmware floor above what's running, and later, a release that
// needs a person to export their settings first. Today those fail into the log,
// which is precisely where nobody is looking - the reader carries on sounding
// completely healthy while quietly never updating again.
//
// So it says so out loud, after a scan, in its own voice.
//
// DELIBERATELY RAM-ONLY. The state is re-derived from the next sync rather than
// remembered, which means it heals itself: fix the cause and the complaint
// stops without anything having to go back and clear a flag. A persisted
// version could outlive its reason and leave a working device asking for help
// forever - the same argument as deriving the active occasion from the calendar
// instead of storing it.
//
// The spoken clips name only "Magic Maker dot local", never a version, a
// diagnosis or a URL. All of that changes and a recording can't; it belongs on
// the page, where a release can rewrite it instead of re-recording it.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "appcfg.h"

// A SET of reasons, not one reason - each a bit, exactly as pending.h argues
// for the sparkle and for the same failure. The reasons are unrelated and
// arrive from unrelated places, so each has to be able to clear its own without
// guessing whether the others still hold.
//
// This was a plain enum with one live value, and it was already wrong: a
// successful pack sync calls clear(), so it silently cancelled the "I have lost
// track of the date" notice raised by the clock - and the clock's own recovery
// cancelled a firmware-floor notice the same way. Whichever wrote last was the
// truth, which is precisely how a device ends up asking for help it no longer
// needs and staying quiet about the one it does.
//
// The values are bits now but are unchanged as numbers (1, 2), so nothing that
// logged or stored one has to be migrated.
typedef enum {
    HELP_NONE     = 0,
    HELP_PACK_FW  = 1 << 0,   // an audio pack needs newer firmware than we run
    HELP_NO_CLOCK = 1 << 1,   // running on an estimated date, or none at all
    HELP_TRIP_LEN = 1 << 2,   // nobody has said how long the trip lasts. v1 had
                              // no such field, so every upgraded device starts
                              // here - see appcfg.h
    HELP_ALL      = 0x7,
} help_why_t;

// Raise one reason, or clear one (HELP_ALL clears the lot). Calling set() with
// the same reason twice is free - it only logs on a change, so a sync running
// every few hours doesn't fill the log with the same line.
//
// `speak` says whether this reason is worth the VOICE as well as the page.
// Not every condition is: a firmware floor blocks the device from healing
// itself and deserves to be heard, whereas a question with months left on it
// heard at every single tap is a nag that teaches the household to ignore the
// spoken channel entirely. A reason raised quietly still shows on the page and
// still sparkles the idle glow.
void        needhelp_set(help_why_t why, const char *needs_fw, bool speak);
void        needhelp_clear(help_why_t why);

bool        needhelp_active(void);
help_why_t  needhelp_why(void);          // the whole set
bool        needhelp_speaks(help_why_t why);   // is this one loud, or page-only?
const char *needhelp_needs_fw(void);     // "" when not known

// One short human sentence per live reason, joined. Never spoken - the page can
// carry detail that a clip cannot. Rebuilt on each call from the current set.
const char *needhelp_text(void);

// Re-derive the reasons that come from the stored config - today, only the
// trip's length. Called from appcfg_save() so every writer passes through it,
// and from the housekeeping pass so the urgency (below) can change with the
// calendar rather than only when somebody saves something.
//
// The trip-length question is raised QUIETLY until the trip is close, then
// spoken. The wrong answer costs nothing until the trip actually starts, and
// the household is tapping most in the last few weeks - so that is when the
// device should start asking out loud, and it stops the moment they answer.
void        needhelp_review_config(const device_config_t *cfg);

// A clip to speak, avoiding whichever was used last so three lines read as a
// character rather than a stuck recording. False if the pool isn't installed,
// which is the normal state on a device that has never synced the prompts.
bool        needhelp_clip(char *out, size_t sz);
