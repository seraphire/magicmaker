// ---------------------------------------------------------------------------
// occasions.h - several countdowns, each with its own window.
//
// The device used to know one date. That was the right shape for a gift built
// around one trip, and the wrong shape for a reader that stays on a shelf: once
// 20 January 2027 passes, the whole point of the object expires.
//
// An occasion is a date, a lead time, and the name of the audio set that gives
// it its voice. Christmas with `lead_days: 24` wakes up on 1 December EVERY
// year with nobody touching it, speaks for its 24 days, and goes quiet again.
//
// WHICH OCCASION IS ACTIVE IS DERIVED, NEVER STORED. It's whichever one is
// nearest and inside its window, recomputed from the clock every time it's
// asked. There is no "current occasion" field, so there is nothing to fall out
// of sync with the calendar - the failure where the device insists it's still
// Christmas in March cannot be represented.
//
// Slot 0 is special and deliberately so: it IS the trip date in appcfg, not a
// copy of it. The existing web page, CLI and "No trip planned" checkbox go on
// editing exactly what they always edited, and nothing had to be migrated for
// a device already in the field. Slots 1..7 are stored records.
// ---------------------------------------------------------------------------
#pragma once
#include "config.h"   // THEME_ID_LEN
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

// Sixteen, not eight. Christmas, Halloween, the trip and two birthdays is five
// before anyone gets creative, and the ceiling is cheap: a slot is one NVS blob,
// and the per-band record grows four bytes per slot (~7 KB across a hundred
// bands, in a 64 KB partition). Raising it later would be safe but pointless
// churn - stored-data changes are free right now and won't be after the gift
// leaves, so buy the headroom while it costs nothing.
//
// Sixteen is not the real answer to "how many occasions exist", though: the
// device should eventually hold only what's near-term and take the rest from a
// pushed schedule (#38, and OCC_F_MANAGED below is already the hook for it).
// A list that has to fit entirely on the device is the thing to grow out of,
// not a number to keep raising.
// Two calendars, one slot space.
//
//   0 .. OCC_USER_MAX-1     the owner's own occasions   (NVS namespace "occ")
//   OCC_USER_MAX .. OCC_SLOT_MAX-1   a subscription calendar (namespace "occs")
//
// The split exists so that a pushed schedule is *structurally* unable to touch
// what somebody typed in. Not "the sync code is careful" - the sync code writes
// a different namespace, so a bug in it cannot reach the user's table at all.
//
// The range was reserved before anything subscribed, because the thing that
// depends on it is not the occasions - it is `cd_rec_t.day_n`, which is indexed
// by SLOT and lives in records the owner accumulates. Growing it later is the
// same append against a year of real data; doing it today cost nothing.
//
// **THE FETCHER HAS LANDED** (19 Aug, `feedsync.c`), so this range is now in
// use rather than reserved - the bench carries two live subscriptions. The
// warning below was addressed to whoever built it and is kept as a statement of
// the rule, not as a thing still to do.
//
// > A subscription calendar arrives as a
// > LIST, and list order is not stable. Assigning entries to subscription slots
// > by arrival order means a re-ordered calendar.json silently reassigns every
// > band's "already spoken today" marks - an occasion speaking twice in a day,
// > or not at all, with nothing in the log to say why. The assignment rule MUST
// > be a stable function of the occasion **id**, never of position.
//
// SETTLED, and NOT by hashing. This paragraph used to specify "hash into the
// range, linear probing on collision"; occ_sub_slot() does a full sweep for
// (feed_num, id) and remembers the first hole instead, and the reasoning is
// written out there. What satisfies the rule is the SEARCH, not the placement.
// Do not reintroduce a hash - it also made the slot map a function of the
// range SIZE, so raising OCC_SUB_MAX would have moved every stored record.
#define OCC_USER_MAX   16
// Raised from 16 on 17 Aug 2026. Sixteen was chosen when a "feed" meant one
// private household calendar; a single public holidays feed carries more than
// that on its own, and a device following two feeds hit the wall before either
// was fully adopted.
//
// What bounds this is NOT space for the occasion records. It is cd_rec_t in
// countdown.c - the per-band "already spoken today" ledger - which carries one
// int32 PER SLOT PER BAND. 64 slots is 260 bytes a band, in a 64 KB NVS
// partition shared with enrolments, people, feeds and Wi-Fi credentials. That
// is comfortable for a household and would not be for a hundred cards, which
// is the real reason this is 48 and not 480.
#define OCC_SUB_MAX    48
#define OCC_SLOT_MAX   (OCC_USER_MAX + OCC_SUB_MAX)

// What occ_get()/occ_set() address today: the user table only. Kept as its own
// name so the many loops over "every occasion" don't silently start iterating
// an empty subscription range every tap.
#define OCC_MAX        OCC_USER_MAX
#define OCC_ID_LEN     THEME_ID_LEN   // it IS the audio-set directory name
#define OCC_LABEL_LEN  32

// How many people one occasion may belong to, and the room the comma-separated
// list therefore needs: N slugs, N-1 commas, one terminator.
//
// FOUR, and the number comes from the grammar rather than from the storage.
// Two conjoin ("Joe and Sam's"). Three or more cannot be spliced and use a
// group name or the neutral line - so anything past two is bookkeeping about
// WHOSE the occasion is, not about what gets said, and four covers a household.
#define OCC_OWNERS_MAX 4
#define OCC_OWNERS_LEN (OCC_OWNERS_MAX * PERSON_ID_LEN)

// Feeds are numbered, not named, in stored data. The number is device-local,
// allocated when a feed is subscribed and never reused - the same rule packs
// and cards already follow, and like theirs it must never leave the device.
//
// It replaced a 16-byte feed slug, and the reason is not the fifteen bytes:
// the slug was half the key a subscribed occasion's SLOT is derived from, so
// RENAMING A FEED MOVED EVERY OCCASION IT PUBLISHED. Nothing would warn you,
// and what moves with them is every band's "already spoken today" mark. A
// number does not change when the thing it names is renamed, which is the
// whole point of having one.
//
// 0 is reserved for the owner's own table, so a record with no feed reads back
// as "mine" rather than as "feed zero's".
#define FEED_NONE      0

// A reserved feed number for occasions the DEVICE generates rather than
// fetches - today, one birthday per person who has a birthdate.
//
// They are stored records in the subscription table rather than synthesised on
// read, and that is the opposite of what slot 0 does for the trip, so it is
// worth saying why. A synthesised occasion has no slot of its own: it would
// have to be numbered by position in the person list, and NVS iteration order
// is not promised - so adding somebody could shift everyone else's slot, and
// `cd_rec_t.day_n` is indexed BY SLOT. That is the arrival-order bug wearing a
// different hat. Storing them means they get a slot the same way everything
// else does: looked up by (feed, id), stable across edits.
//
// The generator owns the DATE and the OWNER. Everything else - label, theme,
// lead time, whether it is on at all - is a normal choice the household can
// make and keep, because a regeneration only rewrites those two fields.
#define FEED_PEOPLE    255

// One emoji, as UTF-8. Sixteen bytes because an emoji is not one character:
// a plain one is 4 bytes, a variation selector adds 3, and a ZWJ sequence
// (family, profession, flag) can run past 20. This holds anything reasonable
// and truncates the rest at a codepoint boundary rather than mid-sequence -
// half a ZWJ sequence renders as two unrelated glyphs, which looks like a bug.
//
// Deliberately an emoji rather than an image: it costs a handful of bytes, and
// it's drawn by the VIEWER'S device, so it's always the native glyph on their
// phone with nothing to upload, resize, cache or serve. Artwork is a separate
// feature with a separate cost (#45), not a better version of this one.
#define OCC_ICON_LEN   16

// The trip. Backed by appcfg's trip_y/m/d, not by a stored occasion record.
#define OCC_TRIP       0

// Bit flags. Absent bits are the safe reading in every case, so a record from a
// future build that gains a flag still behaves sanely here.
#define OCC_F_ENABLED  0x01
#define OCC_F_ANNUAL   0x02    // ignore `year`; recurs on the same month/day
// Pushed by the remote schedule rather than added by the owner. A sync may
// replace a managed record; it must never touch one without this bit, or the
// first schedule push quietly deletes something somebody added by hand.
#define OCC_F_MANAGED  0x04
// Turned off by the owner, as distinct from never enabled. A pushed schedule
// may set, replace or delete a MANAGED record - but it must NEVER clear this
// bit. "I turned Halloween off" has to survive the next sync, or the owner
// turns it off again every month and eventually stops trusting the switch.
//
// Nothing pushes in v2. The invariant is written here, at the flag, because
// the code that would violate it does not exist yet and will be written by
// somebody who has not read this file.
#define OCC_F_USER_OFF 0x08
// "Only on their own cards." Without it an owned occasion is sayable by any
// card - the owner hears it in the second person, everyone else in the third,
// which is the usual and better default. With it, a card belonging to nobody,
// or to somebody who is not an owner, skips the record entirely.
//
// It lives on the OCCASION and not on the card on purpose. "Only Mom and Dad's
// cards count down the anniversary" is one fact; per-card muting is that same
// fact written once per card, and it rots - enroll a band next year and the
// anniversary is back on it, with nothing on the card to say why it should not
// be. One bit here cannot drift, and costs no storage: the flags byte has it
// spare.
//
// ENFORCED 20 Aug, in countdown.c's contest loop and nowhere else. It SKIPS the
// occasion, it does not silence the tap: a guest's card drops the anniversary
// out of the running and still counts down the trip. It also earns no pressure
// while excluded, or every guest tap would load the spring for the owner.
//
// It was written, stored, exported and put on the web page before anything read
// it, which meant a household could tick "Only count down on their own cards"
// and watch nothing happen. Recorded because the gap lasted long enough to be
// worth not repeating: a flag with three writers and no reader looks finished
// from every direction except the one that matters.
#define OCC_F_OWNERS_ONLY 0x10
// "Keep this occasion's own voice." A seasonal rule (appcfg.voice_season)
// promotes one pack ahead of the voice order for the days it covers, and it
// reaches every occasion at once - that sweep is the whole point of writing the
// rule instead of editing each occasion. This bit is the carve-out: a child's
// birthday inside a spooky October should not be announced by the Caretaker.
//
// CLEAR MEANS "follows the season", which is both the wanted default and the
// only reading that keeps faith with the note at the top of this list: absent
// bits are the safe reading, so every record already written reads back
// behaving exactly as it did.
//
// It does NOT name a pack. It only decides whether the seasonal rule may
// promote one; with the rule suppressed the walk starts from the household's
// voice order, which is what picks Walter. Saying "this occasion is ALWAYS
// Walter, whatever the order" needs a pack on the record and is #61's
// namespaced id - see docs/pack-identity-and-voice-order.md 4.3.
//
// READ IN countdown_due(), in the same change that added it. The flag above
// spent a release written, stored and on the web page with nothing reading it;
// once is enough.
#define OCC_F_VOICE_PINNED 0x20

typedef struct {
    char     id[OCC_ID_LEN];        // audio set directory, e.g. "xmas"
    char     label[OCC_LABEL_LEN];  // for the web page, e.g. "Christmas"
    uint16_t year;                  // ignored when OCC_F_ANNUAL
    uint8_t  month;                 // 1-12
    uint8_t  day;                   // 1-31
    uint16_t lead_days;             // how long before the date it speaks.
                                    // 0 = unbounded, which is the trip's
                                    // behaviour and why the trip needs no window
    uint8_t  flags;
    uint8_t  _pad;                  // keep the struct's size explicit
    char     icon[OCC_ICON_LEN];    // APPENDED, so records written before this
                                    // field existed read back with an empty
                                    // icon rather than being discarded

    // --- appended in v2. Zero means today's behaviour in every case, which is
    // what makes reading a shorter record into a zeroed struct correct rather
    // than merely safe. APPEND ONLY: occ_get() reads the overlap.
    uint16_t trail_days;            // how long AFTER the date it keeps speaking.
                                    // 0 = roll straight to the next occurrence,
                                    // which is what every annual record did
                                    // before this field existed
    char     theme[THEME_ID_LEN];   // audio set to speak in. EMPTY = use `id`,
                                    // which is exactly what the code did when
                                    // the occasion id WAS the theme id. Lets
                                    // the same Halloween wear a different voice
                                    // next year: swap the character, keep the
                                    // date

    // --- appended in v3. Same rule: zero is today's behaviour.
    char     owner[PERSON_ID_LEN];  // whose occasion this is - a person id, or
                                    // EMPTY for one that belongs to nobody. The
                                    // trip belongs to the household; Christmas
                                    // belongs to nobody; a birthday has an
                                    // owner.
                                    //
                                    // Owner does NOT decide who hears it. It
                                    // decides grammatical person: the owner
                                    // tapping hears "your birthday", anyone
                                    // else hears "Joe's birthday". Everyone
                                    // hears it either way, which is the point.

    // --- appended in v4. Zero is today's behaviour: a one-day occasion.
    //
    // How many days the occasion LASTS after its start date. A Disney trip is
    // 19-29 January, which is `span_days: 10`, and for those ten mornings the
    // honest thing to say is not a number at all - it is "you're there".
    //
    // A SPAN and not an end date, and that is the whole of the decision:
    //   - an annual occasion has no end YEAR, so an end date would need year
    //     arithmetic at every read and would be wrong the first time a record
    //     rolled over;
    //   - `end = start + span` is one addition in one place, and reads the same
    //     for a one-off and an annual;
    //   - zero means one day, which is what every record written before this
    //     field existed already meant.
    //
    // It also moves two things it would be easy to forget: the annual rollover
    // has to wait for the span AND the trail, or an occasion rolls forward to
    // next year while it is still happening - and so does occ_in_window().
    uint16_t span_days;

    // --- appended in v5, for subscription records. Empty on anything the owner
    // typed in, which is what every existing record reads back as.
    //
    // WHICH FEED PUBLISHED THIS. Not decoration: it is half the key the slot is
    // derived from, and without it two feeds that both publish "xmas" are
    // indistinguishable - one silently overwrites the other, and the household
    // loses a countdown with nothing anywhere to say why.
    uint8_t  feed_num;

    // The publishing feed's priority, copied onto the record rather than looked
    // up. Denormalised on purpose: the shadow rule below runs on the TAP path,
    // and a tap must not have to load a feed table to decide whether to speak.
    // The sync owns this field and rewrites it whenever it rewrites the record.
    // Higher wins.
    uint8_t  feed_prio;

    // --- appended in v6. An anniversary belongs to TWO people.
    //
    // THE ORDERED OWNER LIST, comma-separated: "joe,sam". Empty means
    // "read `owner` instead", which is exactly what every record written before
    // this field existed reads back as - so zero is today's behaviour, again.
    //
    // A LIST OF SLUGS AND NOT A BITMASK over the people table, and this is the
    // same trap as subscription slots wearing a different hat: a bitmask needs
    // stable person INDICES, so reordering people would silently change who
    // every occasion belongs to. A slug describes itself and survives anything.
    //
    // ORDERED, because English has an opinion and the record does not. "Mom and
    // Dad" and "Dad and Mom" are the same two slugs; which one a household says
    // is not derivable from anything, and getting it wrong is the kind of small
    // wrongness people notice every single time.
    //
    // `owner` above is kept in step as the FIRST entry, always. Not redundancy
    // for its own sake: it is what an older build reads, and it keeps every
    // existing single-owner code path working unchanged while this one is
    // adopted. A writer that sets `owners` and forgets `owner` produces a record
    // that this firmware reads correctly and the previous one reads as nobody's.
    char     owners[OCC_OWNERS_LEN];

    // What to call them INSTEAD of conjoining, when a list will not do.
    //
    // Two owners splice cleanly - `joe` + `and` + `sam-poss`. Three or more
    // need commas and an intonation a splice cannot fake, so they either name
    // the group or fall back to the neutral line. A group name is an ORDINARY
    // NAME: same directory, same ladder, same two forms (`the-gang`,
    // `the-gang-poss`), which is what makes the capability rule apply to it
    // unchanged - a group name with no possessive recorded simply is not used.
    char     group[PERSON_ID_LEN];
} occasion_t;

// THE v1 PREFIX. Everything up to and including `icon` is byte-for-byte the
// record 1.5.0 wrote, and a device upgraded from 1.5.0 has blobs of exactly
// this size sitting in NVS. occ_read_slot() copies only the overlap, so those
// records read back as themselves - but ONLY while the prefix keeps its shape.
//
// Inserting a field anywhere above `icon`, or widening one, would land every
// stored byte in the wrong member and be accepted silently: the label would
// read as part of the id, the month as part of the year, and the record would
// still look like a record. Appending is safe; the assert is here to make the
// difference between the two a build error rather than a discovery.
#define OCC_V1_SIZE 72
_Static_assert(offsetof(occasion_t, trail_days) == OCC_V1_SIZE,
               "the v1 record prefix moved - a 1.5.0 occasion will now read as garbage");

// The record is read through a fixed buffer (OCC_READ_MAX in occasions.c). If
// an append ever crosses it, every occasion reads back SHORT - which, because
// reads are length-tolerant by design, looks like a table full of half-empty
// records rather than like an error. Fail the build instead.
_Static_assert(sizeof(occasion_t) <= 256, "occasion_t outgrew OCC_READ_MAX");

// Where a subscribed occasion lives: whichever slot already holds it, or the
// first free one if it is new.
//
// The rule the header above has demanded since before there was anything to
// break it: NEVER by arrival order. A calendar arrives as a LIST, list order is
// not stable, and `cd_rec_t.day_n` is indexed BY SLOT - so re-ordered JSON
// would reassign every band's "already spoken today" marks. The symptom is an
// occasion speaking twice in a day, or not at all, with nothing in the log.
//
// WHAT SATISFIES THAT RULE IS THE LOOKUP, not any cleverness about placement.
// Every write searches for (feed_num, id) before it allocates, so a record that
// already exists keeps the slot it already has, whatever order the feed sends
// its entries in. A record that does NOT exist yet has no history to lose, so
// where it lands cannot hurt anything.
//
// The FEED is half the key because two feeds may each publish an occasion
// called "xmas". This is the same shape as `pak/<n>/pack.json`: the slot is
// just where the record lives, the record says what it is, and nothing central
// has to be kept in step. Drop the feed from the key and the search matches the
// other feed's "xmas" - and the write lands on top of it.
//
// Returns the slot in [OCC_USER_MAX, OCC_SLOT_MAX), or -1 when the subscription
// range is full. `create` allocates a slot for a record not yet stored; without
// it this only finds one that already exists.
int occ_sub_slot(uint8_t feed_num, const char *id, bool create);

// Write a subscription record, into the slot its (feed_num, id) chooses.
// `o->feed_num` must be set; the slot is never passed in, because a caller
// free to choose one is a caller free to choose a different one next sync -
// which is exactly the arrival-order bug this exists to prevent.
bool occ_sub_set(const occasion_t *o);

// Drop one subscription record. Identified by (feed_num, id) rather than by
// slot, for the same reason.
bool occ_sub_clear(uint8_t feed_num, const char *id);

// The cue packs a subscription occasion names - its "cues" (cuepack.h), stored
// as "halloween-sounds,disney-halloween". A SIDE RECORD keyed by slot, not a
// field of occasion_t: the record is read through a fixed OCC_READ_MAX buffer
// and four slugs would not fit beside what it already carries.
//
// Owned by the sync, which rewrites it on every refresh (an empty list erases
// it), and erased with the record by occ_sub_clear(). Subscription slots only:
// nothing lets a household type cue packs into its own table.
//
// KEYED BY SLOT, WHICH IS WHY THE SLOT MUST NOT MOVE. Nothing but the sync
// writes this record, so anything that relocated an occasion without carrying
// it would leave a calendar that is right on the page and plays nothing - and
// it would say so nowhere, because the occasion itself reads back perfectly.
// What makes that unrepresentable is occ_sub_set(): it addresses by
// (feed_num, id) rather than by a slot a caller chose, so a read-modify-write
// of an existing record lands back in the slot it came from and the packs
// keyed there are still its packs. That is the property every other editor of
// a subscription record - the console, POST /api/occasion, the settings import
// - is relying on without saying so, and it is held by
// test/host/tests/test_occslot.c rather than by anybody remembering it.
bool occ_cues_get(int slot, char *csv, size_t sz);
bool occ_cues_set(int slot, const char *csv);

// A subscription slot WITHOUT the shadow rule. For diagnostics only: a
// shadowed record still occupies its slot, and a listing that hid it would
// make the next collision impossible to explain. Never use this to decide
// whether an occasion speaks - occ_effective_get() is that question.
bool occ_raw_sub(int slot, occasion_t *out);

// Where an occasion is in its own life. DERIVED from the clock on every call,
// never stored, for the same reason occ_active() is - a stored phase is a fact
// with an expiry date, and the failure is a device insisting you are still on
// holiday in March.
typedef enum {
    OCC_DORMANT = 0,   // too far out to speak
    OCC_LEADUP,        // counting down - the state that existed before spans
    OCC_DURING,        // it is happening NOW; days remaining is not the story
    OCC_TAIL,          // over, but still worth mentioning
    OCC_DONE,          // past the trail (or rolled to next year, if annual)
} occ_phase_t;

// Which of those `i` is in right now. OCC_DONE for an empty slot, a stopped
// clock, or anything else that cannot be answered - callers treat "done" and
// "unknown" the same way, which is to say nothing.
occ_phase_t occ_phase(int i);

// Day number WITHIN the occasion when it is happening: 1 on the first day, 2 on
// the second. 0 when it is not OCC_DURING. Lets a set say "day three of the
// trip" without every caller redoing the arithmetic.
int occ_day_of(int i);

// The audio set an occasion speaks in - `theme` if it has one, else its `id`.
// One place, because "empty means id" is the kind of default that otherwise
// gets implemented three times and disagreed about twice.
const char *occ_theme(const occasion_t *o);

// Read any slot in the full space (0..OCC_SLOT_MAX-1), resolving the two
// calendars: the user's record wins, the subscription's is the fallback, and a
// subscription entry whose `id` matches one the owner already has is SHADOWED -
// hidden entirely, rather than producing two countdowns to the same Christmas.
//
// The shadow check is written and currently unreachable, because nothing
// subscribes in v2. It is here rather than in a comment because the rule is
// easy to state now and easy to get wrong later, when there is data to test
// against and a bug means somebody's device says everything twice.
bool occ_effective_get(int slot, occasion_t *out);

// Read slot `i` (0..OCC_MAX-1). False if the slot is empty or out of range.
// Slot 0 is synthesised from appcfg on every call.
bool occ_get(int i, occasion_t *out);

// Read the RAW record at any slot in the full space, user or subscribed.
//
// The difference from occ_effective_get() is the shadow rule: this returns what
// is stored, that returns what would speak. Anything ENUMERATING the table -
// an export, a count, a listing - wants this one, because a shadowed record is
// still a record and dropping it from a backup loses it for good.
//
// It exists because `occ_get()` stops at OCC_MAX and every caller that wanted
// the whole table had to remember to special-case the subscribed half. Three of
// them did not, and generated birthdays were invisible to the export, to the
// per-person count, and to the import's clear.
bool occ_raw_any(int slot, occasion_t *out);

// Write slot `i`. Slot 0 is refused - edit the trip through appcfg, so there is
// exactly one writer for it.
bool occ_set(int i, const occasion_t *o);

// Empty slot `i` (0 is refused, as above).
bool occ_clear(int i);

// Days from local-today to this occasion's NEXT occurrence. INT_MIN if the
// clock isn't set or the slot is empty. Negative only for a one-off date that
// has passed - an annual occasion rolls to next year rather than going
// negative, because "minus 300 days to Christmas" is not a thing anyone says.
int  occ_days_remaining(int i);

// Is this occasion close enough to speak? An unbounded one (lead_days 0) always
// is, provided it hasn't passed.
bool occ_in_window(int i);

// The occasion that should speak right now: enabled, in its window, and nearest.
// -1 if nothing qualifies. Derived every call - see the header comment.
//
// PERSON-AGNOSTIC, deliberately: it does NOT apply OCC_F_OWNERS_ONLY, because it
// has no card in its hand and its callers - the CLI, the page's `active` field,
// `countdown_days_remaining()` - are asking "what is this device counting down",
// which has one answer for the household. Only a TAP has a person, so that is
// where the filter lives (countdown.c's contest loop). Do not "fix" this by
// adding the filter here; the display would then change depending on who last
// touched the device, which is the opposite of what those callers want.
int  occ_active(void);

// How many slots hold something (including the trip when it's enabled).
int  occ_count(void);

// THE WHOLE CALENDAR IN ONE PASS, for a caller that wants every slot at once -
// the Occasions page (GET /api/occasions) and occ_active().
//
// Asking the per-slot functions above about all 64 slots is correct and slow:
// each of them re-reads the record, and every read of a subscription re-reads
// all 64 slots to apply the shadow rule. The page used to cost thousands of NVS
// opens and over a second on the bench. This opens each namespace once, reads
// each record at most twice, and gives the same answers - test_occlist.c holds
// it to that, slot by slot, against the per-slot functions.
//
// `fn` is called for every slot holding a record, in slot order, INCLUDING a
// shadowed one (raw, the way the listing wants it: a record the editor cannot
// see is one it cannot un-shadow). For a shadowed record the derived fields
// read the way the per-slot functions answer it: days INT_MIN, OCC_DONE, out
// of the window. `fn` may be NULL. Returns what occ_active() returns.
// What occ_cues_get() reads into; the stored value is CUEPACK_STORE_MAX (138).
#define OCC_CUES_READ_MAX 160

typedef struct {
    occasion_t  o;                       // the record, raw
    bool        shadowed;                // never true below OCC_USER_MAX
    int         days;                    // occ_days_remaining(); INT_MIN = unknown
    occ_phase_t phase;                   // occ_phase()
    bool        in_window;               // occ_in_window()
    int         day_of;                  // occ_day_of()
    char        cues[OCC_CUES_READ_MAX]; // occ_cues_get(); "" when none
} occ_view_t;
typedef void (*occ_each_fn)(int slot, const occ_view_t *v, void *ctx);
int  occ_each(occ_each_fn fn, void *ctx);

// What a tap needs about every slot, in one pass: for each slot, `live` is
// whether occ_effective_get() would succeed (stored, and not shadowed), and if
// so its record, occ_days_remaining() and occ_in_window(). Asking those per
// slot re-reads the calendar each time (the shadow rule scans all 64 slots),
// which made a tap take ~3 s. `out` must hold OCC_SLOT_MAX entries. Returns
// how many are live.
typedef struct {
    bool       live;
    bool       in_window;
    int        days;          // INT_MIN: no clock, or no answer
    occasion_t o;
} occ_snap_t;
int  occ_snapshot(occ_snap_t *out);

// Days since 1970-01-01 for a civil date (Hinnant's algorithm). No mktime, so
// no DST pitfalls - just a serial day number, and subtracting two of them counts
// calendar days. Exported because the window check and the spoken phrase need
// the same arithmetic, and two copies of a calendar routine is one too many.
long occ_days_from_civil(int y, unsigned m, unsigned d);

// Copy a UTF-8 string into a fixed buffer without splitting a character. Use
// this for any icon field: a plain strncpy or snprintf truncates on BYTES, and
// an emoji cut mid-sequence renders as a replacement box - or, if the cut lands
// on a zero-width joiner, as two unrelated glyphs, which looks like a bug in
// whatever drew it rather than in whatever stored it.
void occ_icon_copy(char *dst, size_t dst_sz, const char *src);

// Accept an icon as literal UTF-8 OR as codepoints - "U+1F383", and joined
// sequences as "U+1F468+200D+1F373". Use this for anything typed at the serial
// console: the console echoes bytes above 0x7F but strips them before parsing,
// so a pasted emoji looks accepted and arrives as nothing at all. The web UI
// sends real UTF-8, so both forms are accepted rather than one replacing the
// other. Falls back to occ_icon_copy when the input isn't in "U+" form.
void occ_icon_parse(char *dst, size_t dst_sz, const char *src);

// --- Owners -----------------------------------------------------------------
//
// The list is stored as text ("joe,sam") and read through these, so no
// caller has to know that. Every one of them treats an EMPTY `owners` as "the
// single `owner` field", which is what makes a v5 record and a v6 record
// indistinguishable to everything above this line.

// How many people this occasion belongs to: 0, or 1..OCC_OWNERS_MAX.
int  occ_owner_count(const occasion_t *o);

// The nth owner's slug into `dst`. Returns false (and empties dst) when n is
// past the end. n is 0-based and ORDER IS MEANINGFUL - it is the order the
// household chose to hear them said in.
bool occ_owner_at(const occasion_t *o, int n, char *dst, size_t dst_sz);

// Is this person one of the owners? The question the tap path actually asks,
// because it decides grammatical person: an owner tapping hears "your
// anniversary" and anyone else hears "Joe and Sam's".
bool occ_is_owner(const occasion_t *o, const char *person_id);

// Replace the owner list from a comma-separated string. Trims blanks, drops
// empties and duplicates, caps at OCC_OWNERS_MAX, and keeps `owner` in step
// with the first entry - the one thing every writer would otherwise forget.
// Passing NULL or "" clears both fields.
void occ_owners_set(occasion_t *o, const char *csv);

// The owner-list parsing, as a table of cases, printed and counted into
// *pass / *total. Called by the `selftest` CLI command. Needs no storage and no
// network: it works on a stack-local record.
void occ_owners_selftest(int *pass, int *total);

// Reads a REAL v1-sized blob back through the v2 struct and checks that every
// field appended since 1.5.0 comes back meaning "what this record meant before
// the field existed". Written against NVS rather than a mock, because the thing
// under test is the length-tolerant read itself.
//
// Uses one free owner slot and puts it back. A slot that is occupied is left
// alone and the check is skipped rather than a household record being
// overwritten to satisfy a test.
void occ_migration_selftest(int *pass, int *total);
