// ---------------------------------------------------------------------------
// countdown.h - Disney trip countdown, spoken by composing recorded clips.
//
// The clip bank lives under the deployed roots media.h describes - `sys/` for
// the shared numbers, `pak/<n>/set/<m>/` for a theme's framing, `my/` for what
// was recorded here. (It was `/spiffs/cd/`, and that path stopped existing when
// the layout moved to numbered packs.) Rather than one recording per possible
// count, a phrase is assembled from parts:
//
//     [lead-in]   <number>   <unit>   [trailer]
//     "It's only"  "twenty three"  "days"  "until our Disney trip!"
//
// Every spoken number is 1-31 and recorded whole ("twenty three" is one file),
// so nothing is ever concatenated mid-number - the unit switches to weeks and
// then months as the trip gets further out to keep it that way.
//
// Pools are DATA-DRIVEN: the code probes lead-1.wav, lead-2.wav, ... until one
// is missing. Drop in another clip (or ship one over the air) and it joins the
// rotation with no firmware change.
//
//   1..31.wav                  numbers, each a whole natural phrase
//   day/days/week/weeks/       unit words
//     month/months.wav
//   today.wav tomorrow.wav     replace number+unit entirely
//   lead-N.wav                 optional openers ("it's only", "guess what")
//   tail-N.wav                 optional closers ("to go!", "until the castle")
//   tail-since-N.wav           closers for counting UP after the trip
//   after-N.wav                post-trip lines; after-howto.wav = set-a-new-date
//   mile-week/month/final.wav  landmark closers that replace the trailer
//   cheeky-N.wav               played when one band is tapped repeatedly
//
// Needs the clock set (no RTC); with no clock everything here is a no-op.
// ---------------------------------------------------------------------------
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "config.h"      // PERSON_ID_LEN, and the ids a path is built from
#include "media.h"       // MEDIA_WORST_DIR - the one description of the layout
#include "occasions.h"   // OCC_LABEL_LEN - the preview carries an occasion's own
                         // label rather than a second spelling of it. No cycle:
                         // occasions.h includes only config.h and the C headers.

// Every clip path in the system, everywhere. One number, because the shorter
// of two disagreeing buffers wins silently and truncation here does not error -
// it produces a path that resolves to nothing, and the tap falls back to a cue
// and sounds fine. A bug you can only find by noticing an absence.
//
// The worst realistic path under the DEPLOYED layout, with a 24-char cue id:
//
//     /spiffs/pak/<nnnn>/set/<mmmm>/cue/<.........24.........>.wav   = 57
//
// which is why this is no longer 64. Real headroom is CD_PATH_MAX - 7:
// cd_logical() clamps to -4 for the ".wav" appended later, and
// audio_pick_variant() then appends "-<n>" on top of that.
//
// > **These asserts were checking a directory that does not exist.** They were
// > written against `/spiffs/sets/<theme>/cues/`, from before the layout moved
// > to numbered packs (media.h). Two things followed. The set id no longer
// > appears in the path at all - it is a NUMBER now, which is the whole point of
// > numbering - so budgeting THEME_ID_LEN for it measured the wrong thing; and
// > the two numbers that ARE in the path were budgeted at zero characters. The
// > arithmetic came out conservative by luck rather than by design, so nothing
// > was ever truncated, but an assert that passes for the wrong reason is not a
// > guard. It now derives from MEDIA_WORST_DIR, so the layout is described once.
#define CD_PATH_MAX  96

// The worst case, spelled out so it fails at compile time rather than by going
// quiet on someone's shelf. Longest directory + longest cue id + the ".wav",
// with the -7 for the variant suffix cd_logical() leaves room for.
#define CD_WORST_PATH (MEDIA_WORST_DIR + sizeof("/cue/") - 1 + 24 + \
                       sizeof(".wav") - 1)
_Static_assert(CD_WORST_PATH <= CD_PATH_MAX - 7,
               "CD_PATH_MAX no longer fits the deepest clip path - see the note above");

// PERSON_ID_LEN lives in config.h. A name's worst path is
//
//     /spiffs/pak/<nnnn>/set/<mmmm>/name/<..15..>-poss.wav
//
// which is comfortably clear of the cue path that actually sets the budget.
// personalization.md works through why names are spelled rather than numbered
// - the short version is that nothing is competing for those bytes, and my/ is
// a folder a human files recordings into by hand.
#define CD_WORST_NAME (MEDIA_WORST_DIR + sizeof("/name/") - 1 + \
                       (PERSON_ID_LEN - 1) + sizeof("-poss") - 1 + \
                       sizeof(".wav") - 1)
_Static_assert(CD_WORST_NAME <= CD_PATH_MAX - 7,
               "a name path no longer fits - see PERSON_ID_LEN");

// The household's own recording for one voice is filed by SLUG, which is far
// longer than a pack number, and its id can be an address clip (24, including
// the terminator) rather than a person id - so it gets its own worst case:
//
//     /spiffs/my/pak/<.......31 slug.......>/name/<.....23 clip.....>.wav
#define CD_WORST_MY_NAME (sizeof("/spiffs/my/pak/") - 1 + (MEDIA_SLUG_MAX - 1) + \
                          sizeof("/name/") - 1 + (24 - 1) + sizeof(".wav") - 1)
_Static_assert(CD_WORST_MY_NAME <= CD_PATH_MAX - 7,
               "a per-voice household name path no longer fits CD_PATH_MAX");

// A pack's shared bank (#84) hangs off the PACK rather than a set, so its
// directory is shorter than MEDIA_WORST_DIR rather than longer - there is no
// set number in it. Asserted anyway, because "it happens to be shorter" is the
// kind of thing that stays true until a layout moves and nobody re-checks.
//
//     /spiffs/pak/<nnnn>/common/<.........24.........>.wav
#define CD_WORST_COMMON (sizeof("/spiffs/pak/") - 1 + MEDIA_NUM_DIGITS + \
                         sizeof("/common/") - 1 + 24 + sizeof(".wav") - 1)
_Static_assert(CD_WORST_COMMON <= CD_PATH_MAX - 7,
               "a pack-common clip path no longer fits CD_PATH_MAX");

// Who is holding the band, and whose occasion this is. Both are person ids or
// empty; empty is today's behaviour in every case, which is what lets a device
// with no people configured behave exactly as it did before this existed.
//
// Set before countdown_build(), the same way countdown_set_audio_set() is -
// the alternative was threading two more arguments through every call site for
// something that is really a property of the tap in progress.
// `owners_csv` is the occasion's ordered owner list ("joe,sam"), or a
// single slug, or empty. `group` is what to call them instead of conjoining
// the list - see occasions.h. Both may be NULL.
void countdown_set_people(const char *tapper, const char *owners_csv,
                          const char *group);

// Which occasion's framing clips to speak, BY ID - "trip", "birthday". Resolved
// to `pak/<n>/set/<m>/` through media.c at use time, never stored as a path:
// the number is device-local and a stored path would rot the moment a pack was
// reinstalled with a different number.
// The numbers are shared - "four days" is four days whichever occasion it is -
// so a set is only the ~54 clips that give it its character.
//
// The active set MASKS the shared bank per family, not per file: if the set
// ships any tail-*, its tails are the whole pool. See countdown.c.
void countdown_set_audio_set(const char *id);

// The dated voice rules, cached out of appcfg so the tap path does not read
// NVS to answer "is it October". Text, parsed here; see appcfg.h for the
// format and docs/pack-identity-and-voice-order.md 5 for why it is evaluated
// lazily rather than swept at midnight.
void countdown_set_voice_season(const char *rules);

// The clip search path, tier by tier, run by `selftest`. Asserts WHICH
// directories are tried and in what order, without needing the clips to exist.
void countdown_tier_selftest(int *pass, int *total);

// The dated rules parsed against a calendar, as a table, run by `selftest`.
// Covers the wrap-around window and the overlap tie-break, neither of which
// can be reached by waiting for the clock.
void countdown_season_selftest(int *pass, int *total);

// Which pack the rules promote - on a given MMDD, or today. Empty means no rule
// applies (including "there is no clock", for the `now` form). Exposed so the
// CLI can answer "what happens on 15 October" in August, which is the seasonal
// equivalent of what `time-set` does for the countdown itself.
void countdown_season_at(const char *rules, int mmdd, char *out, size_t sz);
void countdown_season_now(char *out, size_t sz);

// --- what each occasion will sound like -------------------------------------
// The answer to "why did it say it like that", BEFORE anybody taps.
//
// An occasion naming a theme no installed pack carries does not fail - it
// counts in the floor's voice and logs one line nobody reads
// (countdown.c, "no installed pack carries theme"). With one voice that was
// survivable. With a voice order, a seasonal rule and a pin flag deciding
// between them, "it sounded wrong and I don't know why" stops being answerable
// by ear.
//
// DERIVED, NEVER STORED. media_set_dir() is a RAM walk (see
// pack-identity-and-voice-order.md 1.3), so this costs nothing worth caching -
// and a cached answer would be wrong from the moment a pack is installed until
// something refreshed it, which is the whole argument in 5.1 against sweeping
// on a schedule.
typedef struct {
    int  slot;
    char label[OCC_LABEL_LEN];
    char theme[THEME_ID_LEN];
    char pack[MEDIA_SLUG_MAX];   // who answers. EMPTY = nothing carries it
    char dir[MEDIA_DIR_MAX];     // where it resolved, or empty
    bool pinned;                 // OCC_F_VOICE_PINNED - seasons do not apply
    bool seasonal;               // a dated rule promoted `pack` for today
} cd_preview_t;

// Fills up to `max` entries, one per occasion that exists, and returns how
// many. Occasions only - the theme CARD override is per tap and cannot be
// predicted from here.
int countdown_voice_preview(cd_preview_t *out, int max);

// Which set is active. Cue resolution needs it too: a theme overrides core cues
// by id (#57), so sounds.c scans this set's cues/ on top of the core ones.
const char *countdown_audio_set(void);
// Longest phrase, worst case:
//   preamble + lead + "two weeks" + "and" + "three days" + milestone   = 6
//   preamble + lead + "2" + "weeks" + "and" + "3" + "days" + tail      = 8
// The second is a SPLIT bank, where the number and the unit are separate
// recordings. Six was exactly enough before compound counting (P2.9) and left a
// milestone closer nowhere to go - and a phrase that runs out of slots does not
// error, it just stops mid-sentence.
// Sixteen since day rules. An authored sentence can carry a preamble, a
// vocative, an opener, a count, a closer and a sting and still leave room, and
// a phrase that runs out of slots does not error - it stops mid-sentence.
//
// The cost is 96 bytes a slot across four buffers (three static, one on a CLI
// stack frame): ~2.3 KB in .bss. The real ceiling is not memory - sixteen clips
// at a second and a half each is a twenty-four second sentence, and patience
// runs out long before the buffer does.
#define CD_MAX_CLIPS 16

// Assemble the phrase for a given day count (negative = trip is in the past).
// Fills `paths` and the animation to run. Returns the number of clips, or 0 if
// the bank is missing the pieces. No gating - used by the CLI tester.
// `span` is how many days the occasion LASTS after its start date - 0 for a
// one-day occasion, which is every record written before spans existed. It is
// an argument and not module state because the CLI tester needs to drive it:
// "what does day four of a ten-day trip sound like" is a question worth being
// able to ask without editing a date.
// `rgb_out` is the colour that goes with `*anim_out` - 0 for the routine's own
// default - from a set's own `show` block in script.json, or 0 when the
// built-in ladder chose (see countdown_show_source()). Optional like
// `anim_out`; set at exactly the same return points and nowhere else.
int countdown_build(int days, int span, char paths[][CD_PATH_MAX], int max,
                    uint8_t *anim_out, uint32_t *rgb_out);

// Pick one cheeky repeat-tap line, ignoring the streak that normally earns it.
// For testing the line and its pulse without tapping a band five times.
// Returns the clip count (1) or 0 if the pool is empty.
int countdown_cheeky(char paths[][CD_PATH_MAX], int max);

// The full per-tap decision. Returns the number of clips to play (0 = nothing):
//   - repeated taps of the same band -> a random cheeky line
//   - otherwise, once per day per band (or per the band's mode) -> the countdown
// Records the greeting, so calling it twice in a day yields 0 the second time.
// `uid_len` 0 (the button) counts as a single pseudo-band.
int countdown_due(const uint8_t *uid, uint8_t uid_len,
                  char paths[][CD_PATH_MAX], int max, uint8_t *anim_out, uint32_t *rgb_out);

// --- what a tap WOULD do today, without doing it ----------------------------
// countdown_due() is the tap: it writes the greeted-today mark, spends "again
// today", moves the pressures, switches the voice and rolls the dice. None of
// that is acceptable from a web request asking a question, so this is the same
// contest with every write taken out and the roll replaced by the chance.
//
// Deterministic apart from WHICH variant clips the sentence picks. `winner` is
// the occasion that speaks IF the tap hits - a real tap still rolls against
// `chance` unless `forced`, and may play only the cue. `reason` is NULL when
// something would speak and says why not otherwise.
//
// Reads the date through ntp_localtime(), so it follows a dev date.
#define CD_DUE_ROWS 16
typedef struct {
    int  slot;
    char id[OCC_ID_LEN];
    char label[OCC_LABEL_LEN];
    int  days;
    int  span;
    char theme[THEME_ID_LEN];
    char pack[MEDIA_SLUG_MAX];   // who answers the theme; empty = the floor
    char dir[MEDIA_DIR_MAX];
    int  chance;                 // 0-100; 100 when forced
    bool forced;
    bool not_theirs;             // owners-only, and this card is not an owner's
} cd_due_row_t;

typedef struct {
    const char  *reason;         // NULL = something would speak
    int          n;
    cd_due_row_t row[CD_DUE_ROWS];
    int          winner;         // index into row[], -1 = none
    int          clips;
    char         paths[CD_MAX_CLIPS][CD_PATH_MAX];
    const char  *tier;           // countdown_tier_name() for the winner
} cd_due_preview_t;

// `uid_len` 0 asks for the button pseudo-band, exactly as countdown_due does.
// A few KB: allocate it, do not put it on a task stack.
void countdown_due_preview(const uint8_t *uid, uint8_t uid_len, cd_due_preview_t *out);

// Which source chose the animation the last countdown_build()/countdown_due()
// call landed on - "show" if the active set's script.json declared a `show`
// rule narrow enough to match, "ladder" if it fell through to the built-in
// distance thresholds (docs/animation-cues.md 3b/4). The LED show is still
// chosen by the distance either way; this says which FORM of that choice
// spoke. For `countdown why` and the CLI preview.
const char *countdown_show_source(void);
uint8_t     countdown_show_anim(void);   // the anim_id_t of the last decision
uint32_t    countdown_show_rgb(void);    // its colour, 0 = default

// The show-block parse and its precedence over the built-in ladder, run by
// `selftest` against an in-memory script.json - a real one lives under an
// installed pack's set, which selftest has neither.
void countdown_show_selftest(int *pass, int *total);

// Days from local-today to the trip date. INT_MIN if the clock isn't set;
// negative means the trip has passed.
int countdown_days_remaining(void);

// Human-readable tier for a day count ("today", "days", "weeks", "after", ...).
// The tier a (days, span) pair lands in, by name. The SPAN is not optional:
// day four of a twelve-day trip is `during`, and the same day four with no span
// is `after`. A name derived from the days alone cannot tell those apart and
// reported the second for both.
const char *countdown_tier_name(int days, int span);

// Per-band countdown mode: 0 = daily (once per day, default), 1 = always (every
// tap), 2 = off. Keyed by 8-hex UID.
int  countdown_get_mode(const char *uid_hex);
void countdown_set_mode(const char *uid_hex, int mode);

// Print the day rules the active set declares, from its `script.json`.
//
// The companion to `countdown why`: that one answers "why did it not play",
// this one answers "why did it not say what I wrote". A rule that was never
// parsed and a rule whose clips are missing look identical from the outside -
// the device simply speaks the ordinary line - so something has to say which.
void countdown_script_dump(void);

// The same dump, against a set the caller has already resolved - which is how
// `countdown script` shows what a tap TODAY would actually read, rather than
// what the bare configuration resolves to with no voice order and no season
// rule applied. NULL or empty means the active set, i.e. countdown_script_dump().
// The live rules are reloaded before it returns.
void countdown_script_dump_dir(const char *dir);

// Which pack the season rules promote TODAY, "" if none. Follows the dev date,
// exactly as a tap does, so a rehearsal of October answers as October.
void countdown_season_pack(char *out, size_t sz);

// Print how the last tap was decided, and the pressure standing now.
//
// Choosing probabilistically makes "it didn't play" unfalsifiable without this:
// a quiet device and a broken one look identical from the outside, which is
// exactly the position a failed demo leaves you in.
void countdown_why(void);

// Clear a band's "already greeted today" mark so the next tap re-fires it.
void countdown_reset_today(const char *uid_hex);

// Same, for every band. Call when the trip date changes so the new count is
// heard on the next tap instead of being hidden by the daily gate until tomorrow.
void countdown_reset_all(void);

// --- specials: the line worth waiting for -----------------------------------
// docs/sparkle-rules-plain.md. A set marks some of its rules special; the ring
// sparkles while one is owed and unheard; the first tap that plays it stops the
// sparkle. What is special is the pack's to say, what has been heard is the
// device's (special.h), and this module is where the two meet.

// Sweep if the day has turned over or something has changed. Call it from the
// same task the tap runs in - it borrows the script table, which is not
// something two tasks may do at once. Cheap when there is nothing to do.
void countdown_sparkle_tick(void);

// "Something changed - ask again." A pack sync, an occasion edited, a date
// moved. Safe from any task: it sets a flag the tick reads.
void countdown_sparkle_dirty(void);

// What the last sweep found for an occasion slot: 0 nothing special today,
// 1 owed, 2 already heard. For /api/occasions and `status`.
int countdown_special_state(int slot);

// Did the tap just built carry a special? For the log and the CLI.
bool countdown_special_armed(void);

// Spend it. Call AFTER the clips have actually played - a tap whose audio never
// started leaves the special owed, the same rule quiet hours follows.
void countdown_special_heard(void);

// Which rule a day belongs to and whether it is special, asserted against
// in-memory script.json documents - run by `selftest`.
void countdown_sparkle_selftest(int *pass, int *total);
