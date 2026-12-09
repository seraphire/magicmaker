#include "needhelp.h"
#include "embedded.h"
#include <stdio.h>
#include "pending.h"   // the sparkle: a device with news looks different
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <limits.h>
#include "esp_log.h"
#include "audio.h"
#include "appcfg.h"
#include "occasions.h"

static const char *TAG = "needhelp";

#define HELP_POOL "/spiffs/sys/prompt/help"
#define HELP_POOL_V1 "/spiffs/Program/help"   // the 1.5.0 tree an upgraded unit still carries

// The live set, and which of those reasons have earned the voice. Two masks
// rather than one, because "is this true" and "is this worth interrupting a tap
// for" are different questions with different answers over time - the trip
// length is quiet in August and spoken in January.
static help_why_t s_mask  = HELP_NONE;
static help_why_t s_speak = HELP_NONE;
static char       s_needs_fw[24] = "";

// How close the trip has to be before the unanswered-length question starts
// being spoken as well as shown. A month: near enough that somebody is tapping
// the thing most days and the answer is about to start mattering, far enough
// that there is still time to act on it.
#define HELP_TRIP_NEAR_DAYS 30

// Which clip spoke last, as a variant NUMBER (not a position in the list, which
// would stop meaning the same clip the moment a pack adds or retires one).
// 0xFF = none yet, matching the countdown pools; 0 is a real variant.
#define NO_LAST 0xFF
static uint8_t s_last = NO_LAST;

// A version string arrives from a manifest on the network and ends up inside a
// JSON string on the poll endpoint. Keep only what a version can legitimately
// be made of, so a stray quote in somebody's manifest can't close the string
// early and turn a status field into a parser's problem. Whitelist, not
// blacklist: the set of valid characters here is tiny and known.
//
// Every OTHER sentence in this file is a compiled-in literal with no quote and
// no backslash in it, which is what lets the poll endpoint interpolate the text
// straight into JSON. Keep it that way when adding a reason.
static void copy_version(char *dst, size_t sz, const char *src)
{
    size_t o = 0;
    for (const char *p = src; *p && o < sz - 1; p++) {
        char c = *p;
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
            (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_')
            dst[o++] = c;
    }
    dst[o] = '\0';
}

// Append one sentence, space-separated, never past the end. A function rather
// than a macro so the truncation arithmetic is written once: three reasons can
// be live together and the buffer is the only thing standing between that and
// a half-written sentence on somebody's phone.
static void say(char *dst, size_t sz, size_t *o, const char *fmt, ...)
{
    if (*o + 1 >= sz) return;
    if (*o) { dst[(*o)++] = ' '; dst[*o] = '\0'; }

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(dst + *o, sz - *o, fmt, ap);
    va_end(ap);
    if (n < 0) return;

    *o += (size_t)n;
    if (*o >= sz) *o = sz - 1;      // vsnprintf truncated: stop here
}

void needhelp_set(help_why_t why, const char *needs_fw, bool speak)
{
    if (why == HELP_NONE) return;

    char fw[sizeof(s_needs_fw)];
    copy_version(fw, sizeof(fw), (needs_fw && needs_fw[0]) ? needs_fw : "");

    help_why_t was_mask = s_mask, was_speak = s_speak;
    s_mask |= why;
    if (speak) s_speak |= why; else s_speak &= (help_why_t)~why;
    if (why == HELP_PACK_FW) snprintf(s_needs_fw, sizeof(s_needs_fw), "%s", fw);

    // Only on a change: the pack sync runs every few hours and would otherwise
    // repeat this line forever, which trains you to ignore it.
    if (s_mask != was_mask || s_speak != was_speak)
        ESP_LOGW(TAG, "needs a person: %s", needhelp_text());

    // Ask to be noticed before anyone taps. Until this, a device that could not
    // finish an update said so only to whoever scanned it next - which might be
    // days, and the spoken line is the one channel it has.
    pending_set(PENDING_NEEDHELP);
}

void needhelp_clear(help_why_t why)
{
    help_why_t was = s_mask;
    s_mask  &= (help_why_t)~why;
    s_speak &= (help_why_t)~why;
    if (why & HELP_PACK_FW) s_needs_fw[0] = '\0';

    // Only when the LAST one goes. It used to log "resolved" on every clear,
    // which was true when there was only ever one reason and is a lie now.
    if (was && !s_mask) ESP_LOGI(TAG, "resolved - no longer asking for help");
    if (!s_mask) pending_clear(PENDING_NEEDHELP);
}

bool        needhelp_active(void)   { return s_mask != HELP_NONE; }
help_why_t  needhelp_why(void)      { return s_mask; }
const char *needhelp_needs_fw(void) { return s_needs_fw; }

bool needhelp_speaks(help_why_t why) { return (s_speak & why) != 0; }

const char *needhelp_text(void)
{
    // Rebuilt per call rather than kept in step with the mask: one source for
    // the sentence, and no way for a set() path to forget to update it.
    static char text[360];
    size_t o = 0;
    text[0] = '\0';

    // Ordered by what stops the device fixing itself, because on a narrow phone
    // the first sentence is the one that actually gets read.
    if (s_mask & HELP_PACK_FW)
        // Written for somebody holding a phone, not for a log reader: it says
        // what to do first, because the reason this exists at all is that the
        // update might not survive the settings.
        say(text, sizeof(text), &o,
            "New sounds are waiting, but they need firmware %s. "
            "Export your settings below first, then update.",
            s_needs_fw[0] ? s_needs_fw : "newer than this");

    if (s_mask & HELP_NO_CLOCK)
        // No version to quote and nothing to export first - just the one action
        // that fixes it. Opening the page hands the device the phone's clock,
        // which is exactly what the browser-time endpoint is for.
        say(text, sizeof(text), &o,
            "I have lost track of the date. Open this page on a phone or "
            "computer and I will pick the time up from it.");

    if (s_mask & HELP_TRIP_LEN)
        // Says what it is doing MEANWHILE, because a device that admits to a
        // guess is one you can correct - and a one-day trip looks so ordinary
        // that nobody would otherwise think to check it.
        say(text, sizeof(text), &o,
            "Nobody has told me how many days the trip lasts, so I am counting "
            "it as a single day. Set How many days on the trip's card under Occasions.");

    return text;
}

void needhelp_review_config(const device_config_t *cfg)
{
    if (!cfg) return;

    // A length we have is not a question. Clearing unconditionally here is what
    // makes the notice heal itself on the same call that answers it.
    if (appcfg_trip_len_known(cfg)) { needhelp_clear(HELP_TRIP_LEN); return; }

    // "No trip planned yet" is a complete answer, not a missing one. Asking how
    // long a trip lasts when there is no trip is noise, and noise is what makes
    // a real notice ignorable.
    if (!cfg->countdown_enabled)    { needhelp_clear(HELP_TRIP_LEN); return; }

    // A date already past cannot be usefully answered any more.
    // INT_MIN means the clock is not set, which is its own notice
    // (HELP_NO_CLOCK) and not grounds for deciding this one either way.
    int d = occ_days_remaining(0);
    if (d != INT_MIN && d < 0)      { needhelp_clear(HELP_TRIP_LEN); return; }

    // Raised always; SPOKEN only once the trip is close. The wrong length costs
    // nothing until the trip actually starts, and a device that asked out loud
    // at every tap from August to January would have taught this household to
    // ignore the one channel it has for saying something important.
    bool speak = (d != INT_MIN) && d <= HELP_TRIP_NEAR_DAYS;
    needhelp_set(HELP_TRIP_LEN, NULL, speak);
}

bool needhelp_clip(char *out, size_t sz)
{
    // The page shows everything; the voice carries only what was raised loudly.
    // Without this split, the one condition every upgraded device starts in
    // would speak at every tap for months, and the clip that means "I am stuck"
    // would stop meaning anything at all.
    if (s_speak == HELP_NONE) return false;

    // audio_pick_variant enumerates by reading the directory, so a retired clip
    // in the middle of the pool doesn't hide everything after it, and it does
    // the no-repeat step for us.
    int chosen = audio_pick_variant(HELP_POOL, s_last, out, sz);
    if (chosen < 0) chosen = audio_pick_variant(HELP_POOL_V1, s_last, out, sz);
    if (chosen < 0) {
        // No help clips on flash at all - neither tree. This is exactly when the
        // device most needs to say something, so use the one built into the
        // firmware: it tells them how to reach setup mode, which works offline.
        snprintf(out, sz, "%s", EMBEDDED_NEED_HELP);
        return true;
    }
    s_last = (uint8_t)chosen;
    return true;
}
