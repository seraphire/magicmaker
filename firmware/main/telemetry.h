// ---------------------------------------------------------------------------
// telemetry.h - the little the device says about itself.
//
// The question this exists to answer is a real one and worth naming plainly:
// is the thing still being used, and are the themes somebody spent a weekend
// recording actually being heard? Without it, the only feedback is asking, and
// people are kind about gifts.
//
// TELEMETRY IS THE ONLY THING THAT FLOWS OUTWARD, so §1 of
// docs/data-model-v2.md decides its shape rather than convenience:
//
//   it may carry  Catalogue ids and Device counts
//   it may never  carry anything from the Household plane
//
// So: theme ids and play counts, yes. Person ids, card labels, card UIDs,
// occasion labels somebody typed, timestamps fine enough to reconstruct a
// routine - never. That is not a compromise; the question above is answered
// entirely by the first list.
//
// The per-tap audit is a separate thing that stays ON the device (#29). This is
// only the aggregate.
//
// One field is not a count: `help`, the needhelp reason mask. It is here because
// the reader this project is actually for has no serial port and a settings page
// nobody opens for fun - so a device that says "I cannot finish this on my own"
// says it to an empty room. The MASK travels, never needhelp_text(): the
// sentence is written for a phone and gets reworded by releases, and the bits
// are fixed by needhelp.h. Device plane either way - it reports what the device
// cannot finish, never what it was asked to do or by whom.
//
// SENDING IS NOT HERE, AND THAT IS NOT AN OMISSION. This file collects and
// renders; feedsync.c posts. The endpoint belongs to a feed's PUBLISHER (§5.5)
// and arrives in a feed record, so the send path is a property of a
// subscription and lives with the thing that fetches one. No URL is compiled
// into the firmware, and turning the feed off turns its telemetry off with no
// second switch to disagree with the first.
//
// The consequence that matters here: this module must never learn where the
// report goes. If it did, there would be two answers to "may this device report
// to that host" - one of them a #define nobody can turn off from a web page.
// ---------------------------------------------------------------------------
#pragma once
#include "config.h"      // THEME_ID_LEN
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

// How many distinct themes are counted. A device holds a handful; past this the
// tail is folded into "other" rather than dropped, so the totals still add up.
#define TLM_THEME_MAX 8

void tlm_init(void);

// One tap happened, in this theme. Called from the tap path, so it does no I/O:
// counters live in RAM and are flushed on a schedule (see tlm_flush).
void tlm_note_tap(const char *theme_id);

// Persist now. Called on a flush interval and before a reboot - not per tap,
// because a tap is frequent and its counter is worth far less than the flash
// endurance that writing it every time would spend.
void tlm_flush(void);

// Call from the idle loop. Flushes when something is pending and it has been
// quiet for a while, which closes the window where a power cut costs the last
// few taps. Without it a device tapped twice and then left alone keeps those
// two taps in RAM until either two more arrive or it is unplugged.
void tlm_tick(void);

// The payload, as JSON, exactly as it would be sent. Rendering it locally is
// how the owner can see what would leave before anything does - which is worth
// more than a promise in a privacy policy.
int tlm_payload(char *out, size_t sz);

// Counters that reset on a successful report (taps since, per-theme plays).
// The lifetime ones and the active-day bitmap do not.
//
// CALL THIS ONLY ON A STORED 200. The receiver answers 429 with no write once a
// device passes its daily cap - deliberately not a 200, because this call
// deletes the very numbers that report was carrying. Throttled has to mean
// delayed, never dropped, and the same holds for a 500, a redirect, or a
// connection that died mid-POST: if the far end did not certainly store it, the
// counters stay where they are and go out on the next attempt.
//
// There is exactly one call site (feedsync.c), guarded by exactly one status
// comparison. Keep it that way - a second caller is a second chance to clear
// counters that were never received, and a counter cannot be backfilled.
void tlm_note_reported(void);

// Off means nothing is collected either, not merely nothing sent. A device
// whose owner said no should not be quietly keeping the numbers in case they
// change their mind.
bool tlm_enabled(void);
void tlm_set_enabled(bool on);

// Has the household been told, out loud, that this thing reports home?
//
// §6.4 settles the policy: on by default is only defensible BECAUSE it is
// disclosed, so the disclosure is not a nicety - it is the half of the bargain
// the default depends on. It is spoken once, the first time the device is
// actually online and could report, which is the honest moment: not at a first
// boot with no network, where the capability does not exist yet.
//
// Deliberately false again after a factory reset. A reader changing hands meets
// a new household, and they have not been told anything.
//
// False when telemetry is off - there is nothing to disclose, and announcing a
// thing you are not doing is its own kind of confusing.
bool tlm_needs_disclosure(void);
void tlm_mark_disclosed(void);

// Back to factory: a NEW device id, zero boots, zero taps, empty window.
//
// Needed because a unit is bench-tested before it is given away, and without
// this the recipient's first week arrives already carrying somebody else's
// hundred taps and forty reboots - which is the one dataset this exists to
// measure. Run it as the last thing before the box closes.
void tlm_factory_reset(void);
