// feedid.c - see feedid.h.
#include "feedid.h"
#include <string.h>

// The same slug rule feedsync.c applies to every id it keys on: lower-case
// letters, digits and dashes, and short enough to fit the record with its NUL.
static bool slug_ok(const char *s, size_t max)
{
    if (!s || !s[0] || strlen(s) >= max) return false;
    for (const char *p = s; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-'))
            return false;
    return true;
}

feedid_t feedid_decide(const char *doc_id, const char *sub_id,
                       bool placed, bool taken, size_t max)
{
    // Nothing to compare: the document names no id, or the record has none.
    if (!doc_id || !doc_id[0] || !sub_id || !sub_id[0]) return FEEDID_SAME;
    if (strcmp(doc_id, sub_id) == 0) return FEEDID_SAME;

    // ONCE IT HAS PLACED ANYTHING, THE ID IS LOAD-BEARING. Every occasion this
    // subscription wrote is keyed (feed_num, id) and its slot carries band day
    // marks; a document at the same address under another id is somebody
    // else's calendar, and adopting it would relabel all of them.
    if (placed) return FEEDID_REFUSE;

    // Before that, the name was only what a person typed into a box, and the
    // document is the one authority on what the calendar is called.
    if (!slug_ok(doc_id, max)) return FEEDID_BAD;
    if (taken) return FEEDID_TAKEN;          // already following it as another feed
    return FEEDID_ADOPT;
}
