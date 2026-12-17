// ---------------------------------------------------------------------------
// feedsync.h - fetching what a feed publishes, and reporting back to it.
//
// feeds.c is the storage layer: numbering, never-reuse, cascade-delete,
// fail-closed permissions. This is the layer above it - the one that actually
// touches the network - and it exists because of a single fact about the
// hardware this runs on: THE READER HAS NO SERIAL PORT AND WILL NEVER BE ON
// THE AUTHOR'S NETWORK AGAIN. A feed is not one management channel among
// several. It is the only one there is.
//
// That is also why almost every rule below is expressed as a thing the code
// CANNOT do rather than a thing it is careful not to do. There is no recovery
// path on that device. A refresh that corrupts the household's own data is
// permanent, and "the sync code is careful" is a promise made by whoever wrote
// it to whoever reads it next, which is nobody.
//
// So, stated once, here, and enforced by shape rather than by vigilance:
//
//   1. NOTHING IN THIS MODULE OPENS A FILE. No fopen, no mkdir, no unlink, no
//      call into assets.c. `mine/` - the recordings of somebody's own child
//      saying a name, the one category that exists nowhere else - is therefore
//      not protected by a path check that could be spelled wrong. There is no
//      path, and no code that would consume one.
//
//   2. THE ONLY OCCASION WRITES ARE occ_sub_set / occ_sub_clear, which address
//      NVS namespace "occs". The household's own calendar is namespace "occ",
//      reachable only through occ_set(), which this file never calls. A bug
//      here cannot reach what somebody typed in, because it is not holding the
//      handle.
//
//   3. OCC_F_USER_OFF IS NEVER ASSIGNED IN THIS FILE. Not preserved carefully -
//      never written. An update starts from the flags byte already in storage
//      and touches exactly one bit (OCC_F_ANNUAL, which is a fact about the
//      date and not a choice). "I turned Halloween off" survives because there
//      is no expression here that could turn it back on.
//
//   4. THE HOUSEHOLD DECLARES THE KIND. `feed_t.kind` does not appear on the
//      left of an assignment anywhere in this module. A document may say
//      `"wants": "manage"`; that is logged and reported, and the refresh goes
//      on at the granted kind. A document is evidence, never authorisation.
//
//   5. A PUBLIC FEED MAY OFFER OCCASIONS AND RECOMMEND A THEME. That is the
//      entire list. `people[]`, `celebrants[]` and `packs[]` are gated on
//      feed_may_manage() - one function, so the answer cannot be spelled
//      differently in two places - and it already fails closed on a kind byte
//      this build does not understand.
//
//   6. A FEED MOVES ITS OWN POINTER AND ONLY ITS OWN. The record written back
//      is the one whose number the CALLER passed in. `feeds_by_id()` is never
//      called here, so a document naming another feed's id has nothing to
//      reach it with.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "feeds.h"

// The schema this build understands. A document declaring anything else is
// REFUSED rather than read for the fields that happen to look familiar -
// guessing at a later schema is how a device ends up acting on half a meaning.
#define FEED_SCHEMA 1

// How a refresh ended. Deliberately separates "could not reach it" from "read
// it and would not act on it": the first is normal on a shelf behind a router
// and must not raise anything, the second is a publisher's mistake and wants
// saying out loud.
typedef enum {
    FSYNC_APPLIED = 0,   // fetched, understood, applied
    FSYNC_UNCHANGED,     // the server said 304, or the version was one we hold
    FSYNC_UNREACHABLE,   // no answer. Not the feed's fault; the next cycle tries
    FSYNC_REFUSED,       // an answer arrived and we would not act on it
    FSYNC_OFF,           // the household's switch is off for this feed
    FSYNC_NOSUCH,        // nothing is subscribed under that number
} fsync_t;

// What one refresh did, in enough detail to explain a countdown that appeared
// or vanished. Every one of these is a question somebody standing in front of
// the device has actually asked.
typedef struct {
    fsync_t  result;
    uint8_t  num;
    int      http;                 // status code, or -1 if none arrived
    char     version[FEED_VER_LEN];
    char     note[80];             // why, when the answer is not obvious

    int occ_new;        // ids that had no slot and now have one
    int occ_kept;       // ids that already held a slot and kept it
    int occ_gone;       // ids no longer in the document; their slots freed
    int occ_nofit;      // wanted a slot and the subscription range was full
    int occ_bad;        // malformed entries dropped; the rest still applied
    int occ_handmade;   // records without OCC_F_MANAGED, left alone

    int ppl_new, ppl_kept, ppl_bad;

    bool wants_more;      // the document asked for a kind it was not granted
    bool moved;           // `self` relocated this feed
    bool people_refused;  // a PUBLIC feed carried people[]
    bool packs_ignored;   // packs[] is post-v2 by decision, not by omission
} fsync_report_t;

// RAM-only scheduling anchors. Call once at boot, after feeds_init().
void feedsync_init(void);

// Refresh one feed by its device-local number.
//
// `force` skips the version/etag short-circuit ONLY. It does not override the
// household's switch, and it never widens what the feed may do - a diagnostic
// flag that also handed out permissions would be a diagnostic flag nobody
// could safely offer on a web page.
//
// `rep` may be NULL.
fsync_t feedsync_refresh(uint8_t num, bool force, fsync_report_t *rep);

// Refresh one feed AND put every occasion it published back to the document's
// defaults - undoing the household's switched-off / theme / name / emoji
// choices on that feed's occasions, and switching the feed itself back on.
// Fetches before it changes anything: if the publisher is unreachable nothing
// is touched. Behind a confirm on the page; a plain refresh never does this.
fsync_t feedsync_reset(uint8_t num, fsync_report_t *rep);

// Refresh every enabled feed. Returns how many were actually applied.
int feedsync_refresh_all(bool force);

// The one call the main loop needs. Refreshes feeds that are due and then
// reports telemetry if that is due, in that order - the endpoint arrives from
// a feed record, so a first-ever boot has to fetch before it has anywhere to
// post to. Rate-limited internally, so calling it too often is harmless.
//
// `why` is for the log, exactly as check_for_updates() uses it.
void feedsync_tick(const char *why);

const char *feedsync_result_name(fsync_t r);

// --- telemetry (docs/data-model-v2.md 5.5) ---------------------------------
// Where a report would go, and from which feed. False when there is nowhere:
// no subscription, none of them managing, telemetry switched off, or the feed
// that would receive it switched off. THE ONLY PLACE THAT DECIDES - a second
// copy of this test is a second chance to get it wrong, and the thing it is
// guarding is an outbound connection from somebody's living room.
bool feedsync_telemetry_target(char *url, size_t sz, uint8_t *feed_num);

// Send one report now. Returns the HTTP status, 0 if there was nothing to do
// (off, or nowhere to send), or -1 if the POST never completed.
//
// The counters are cleared ONLY on 200. The receiver answers 429 with no write
// past its daily cap, and a 429 that cleared taps_since would delete numbers
// that were never stored: throttled has to mean delayed, never dropped.
int feedsync_report_telemetry(void);

// Send a report now if one is due (the same test feedsync_tick() makes), and
// make the next one due at once - for an asked feeds check right after the
// household switched check-ins on, so they can see it work without waiting a
// day. Both are no-ops when there is nowhere to send.
void feedsync_report_if_due(void);
void feedsync_report_soon(void);

// The last attempt this boot: when (unix seconds, 0 = none yet), the HTTP
// status (-1 = no answer) and the feed it went to. RAM only - a page showing
// "last check-in" needs no flash write per report.
void feedsync_report_last(uint32_t *at, int *code, uint8_t *feed_num);
