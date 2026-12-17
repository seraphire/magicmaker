// ---------------------------------------------------------------------------
// feeds.h - the calendars this device subscribes to.
//
// A device subscribes to MANY feeds. Not a singleton - a list. The working case
// is one private feed that maintains the device remotely, but the model is
// plural from the start because retrofitting plurality onto a singleton means
// re-slotting every occasion, and a re-slot silently reassigns every band's
// "already spoken today" mark (see occasions.h on cd_rec_t.day_n).
//
// FEEDS ARE NUMBERED, NOT NAMED, in stored data. The number is device-local,
// allocated on subscribe, MONOTONIC AND NEVER REUSED - the same rule packs and
// cards follow. It replaced a 16-byte slug in the occasion record, and the
// reason was never the bytes: the slug was half the key a subscribed
// occasion's SLOT derives from, so renaming a feed moved every occasion it
// published, silently. A number does not change when the thing it names is
// renamed, which is the entire point of having one.
//
// Never reused, because a freed number handed to the next subscription makes
// every surviving occasion record from the old feed point at the new one -
// including its dates and its owners, in somebody else's house.
//
// Two numbers are spoken for and cannot be allocated: FEED_NONE (0), the
// owner's own table, and FEED_PEOPLE (255), the birthdays this device derives
// from its Person records. Both live in occasions.h, where the occasion record
// that carries them is defined.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "config.h"      // THEME_ID_LEN
#include "occasions.h"   // FEED_NONE, FEED_PEOPLE, OCC_SUB_MAX

#define FEED_ID_LEN     24    // the publisher's id for itself, e.g. "keene-family"
#define FEED_LABEL_LEN  32
#define FEED_URL_LEN   129    // same width as the OTA and pack URLs
#define FEED_PUB_LEN    32
#define FEED_ETAG_LEN   40
// A content hash with room for its algorithm prefix - "sha256:9f2c8a41b7e0d3f5"
// is 23. Same width as the pack's version buffer in assets.c, because it is the
// same kind of thing being compared for the same reason.
#define FEED_VER_LEN    33

// What the DOCUMENT asked telemetry's default to be. Advisory, and stored only
// so a page can show what the publisher wanted; the switch is tlm_enabled(),
// and a document able to set that would be a document setting a household
// preference. UNSET is 0, so a record written before this field existed reads
// back as "it never said", which is the truth.
#define FEED_TLM_UNSET  0
#define FEED_TLM_OFF    1
#define FEED_TLM_ON     2

// THE HOUSEHOLD'S ANSWER to "may this calendar's publisher receive check-ins?"
// - a separate question from "may it add people here" (2.0.5). UNSET is 0, so
// every record written before the field existed reads as "never asked", and
// "never asked" keeps the 2.0.4 rule: a manage feed reports, a public one does
// not. Nothing about an existing reader changes until somebody answers.
#define FEED_CHK_UNSET  0
#define FEED_CHK_OFF    1
#define FEED_CHK_ON     2

// How many feeds may be subscribed at once. Bounded because every subscribed
// occasion from every feed has to fit in OCC_SUB_MAX slots between them - a
// device holding more feeds than it has room for occasions is a device that
// fails at refresh time, which is the worst moment to discover it. Deliberately
// no number quoted here: OCC_SUB_MAX has already been raised once, and a
// comment restating a constant is a comment that goes stale silently.
#define FEED_MAX        8

// WHAT KIND OF FEED THIS IS, which is to say what it is ALLOWED to do.
//
// Two kinds, not one kind with a permission flag, because they are two
// different relationships and not two settings of one thing. A public feed is
// a stranger publishing a calendar. A management feed is this household
// administering its own device from somewhere else.
//
//   PUBLIC   may offer occasions, and may recommend a theme for one.
//            That is the entire list. Anything else it carries is ignored.
//   MANAGE   may additionally push people, name celebrants, and (later) the
//            packs and themes the device carries.
//
// THE HOUSEHOLD DECLARES THE KIND, AT SUBSCRIBE TIME. The document does not,
// and this is the whole point of the split rather than a detail of it. A
// `visibility: private` field inside the document would be a feed asserting its
// own trust level - so any public feed could claim it and earn the right to
// write names into the Household plane. A document is evidence, never
// authorisation.
//
// A document MAY say what it would like to be. The device logs that and carries
// on at the granted kind, so somebody who under-subscribed can find out, and
// nobody can elevate by asking.
#define FEED_KIND_PUBLIC  0
#define FEED_KIND_MANAGE  1

typedef struct {
    uint8_t  num;                      // device-local, 1..254. 0 = empty record
    uint8_t  kind;                     // FEED_KIND_*, set by the household
    uint8_t  enabled;                  // the owner's switch, survives refresh
    uint8_t  priority;                 // higher wins when two feeds publish the
                                       // same occasion id. Copied onto each
                                       // occasion record as feed_prio, because
                                       // the shadow rule runs on the TAP path
                                       // and a tap must not load this table.

    char     id[FEED_ID_LEN];          // the publisher's own id for this feed
    char     label[FEED_LABEL_LEN];    // what a screen shows
    char     url[FEED_URL_LEN];
    char     publisher[FEED_PUB_LEN];  // who is being trusted, displayed as such
    char     default_theme[THEME_ID_LEN];

    // When THIS DEVICE last looked, and what the server said it had. Device
    // plane, not catalogue: two readers on the same feed have their own answers
    // and neither is a fact about the feed.
    uint32_t checked_at;               // unix seconds, 0 = never
    char     etag[FEED_ETAG_LEN];

    // --- appended when the fetcher landed. APPEND ONLY, and for the reason
    // read_num() spells out: a stored record shorter than this struct is
    // memcpy'd over a zeroed one, so an older record reads these as empty -
    // which is exactly what "this device has never applied a document" means.
    // Reordering would land the bytes in the wrong fields and be accepted.

    // The content hash of the document last APPLIED - never the one last seen.
    // Recorded only after a refresh that placed everything it was asked to
    // place, for the reason assets.c gives at pack_state_set(): claiming a
    // version part-way through applying it means the next refresh short-
    // circuits on the half that never landed, and the missing occasions come
    // back only if the publisher edits the file again.
    char     version[FEED_VER_LEN];

    // WHERE THIS FEED'S PUBLISHER TAKES REPORTS, and what the document asked
    // the default to be. In the subscription and not in a #define, because
    // telemetry is addressed to a publisher rather than to the sky
    // (data-model-v2 5.5) - so turning the feed off turns its telemetry off,
    // with no second switch to forget and no way for the two to disagree.
    //
    // Empty means this feed asks for nothing, which is a complete answer and
    // not a missing setting.
    char     telemetry_url[FEED_URL_LEN];
    uint8_t  telemetry_pref;           // FEED_TLM_*, advisory - see above

    // --- appended in 2.0.5. Set ONLY by the household (page or console),
    // never by a document: a feed that could answer this for itself would be
    // a stranger's calendar acquiring a reporting device by asking.
    uint8_t  checkins;                 // FEED_CHK_*
} feed_t;

// Load the table. Call once at boot, after store_init(). Safe to call again.
void feeds_init(void);

// How many feeds are subscribed, and the nth one. Iteration is by ascending
// number, which is subscribe order.
int  feeds_count(void);
bool feeds_at(int i, feed_t *out);

// One feed by its device-local number, or by the publisher's id.
bool feeds_get(uint8_t num, feed_t *out);
bool feeds_by_id(const char *id, feed_t *out);

// Subscribe. Returns the allocated number, or 0 if the table is full or the id
// is unusable. Subscribing an id that is ALREADY subscribed updates that record
// and keeps its number - which is the whole reason lookups key on the id.
uint8_t feeds_subscribe(const feed_t *f);

// Rewrite an existing record, addressed by its number. Fails if that number is
// not subscribed; use feeds_subscribe to add.
bool feeds_set(const feed_t *f);

// Unsubscribe, AND drop every occasion this feed published.
//
// Not optional and not a separate call: an orphaned subscription record keeps
// its slot, keeps shadowing whatever else wants that occasion id, and there is
// no longer any feed whose refresh could remove it. Leaving them behind is how
// a device ends up counting down to something no one can find the source of.
//
// Returns the number of occasion records dropped, or -1 if `num` was not
// subscribed.
int  feeds_unsubscribe(uint8_t num);

// The next number that would be handed out. Monotonic; never reused.
uint8_t feeds_next_num(void);

// May this feed administer the device - push people, name celebrants, and in
// time carry packs and themes? ONE function, so the answer cannot be spelled
// differently in the parser, the web page and the sync. Every capability check
// goes through here rather than comparing `kind` at the call site, because a
// comparison written five times is a comparison written wrong once.
bool feed_may_manage(const feed_t *f);

// What to call it on a screen.
const char *feed_kind_name(const feed_t *f);

// May this feed's publisher receive check-in reports? The household's own
// answer when it gave one; otherwise the 2.0.4 rule (manage feeds only). Like
// feed_may_manage(), the one place the question is answered.
bool feed_sends_checkins(const feed_t *f);

