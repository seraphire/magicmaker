// ---------------------------------------------------------------------------
// feedid.h - whose calendar is this? The decision feedsync makes when the id
// inside a fetched feed document differs from the id the subscription holds.
//
// Pure, dependency-free (no ESP-IDF) so it can be unit-tested off-target.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef enum {
    FEEDID_SAME,     // ids agree (or the document names none): carry on
    FEEDID_ADOPT,    // first load: take the document's id as the subscription's
    FEEDID_REFUSE,   // this subscription has placed records: a different id is
                     // somebody else's calendar at this address
    FEEDID_TAKEN,    // first load, but another subscription already has that id
    FEEDID_BAD,      // the document's id is not a usable id
} feedid_t;

// doc_id       the id the document declares (NULL or "" = none)
// sub_id       the id this subscription was created with (typed by a person)
// placed       true once this subscription has applied a version or placed
//              any record - from then on its id is load-bearing
// taken        true if ANOTHER subscription on this device already has doc_id
// max          the size of the id buffer (FEED_ID_LEN)
feedid_t feedid_decide(const char *doc_id, const char *sub_id,
                       bool placed, bool taken, size_t max);
