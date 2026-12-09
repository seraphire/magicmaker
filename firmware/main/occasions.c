#include "occasions.h"
#include <string.h>
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include "esp_log.h"
#include "nvs.h"
#include "ntp.h"
#include "appcfg.h"

static const char *TAG = "occasions";

#define NS     "occ"    // the OWNER's calendar: one blob per slot, key "o1".."o15"
#define NS_SUB "occs"   // the SUBSCRIPTION calendar, same key shape. A separate
                        // namespace, not a key prefix, so the sync is
                        // STRUCTURALLY unable to reach what somebody typed in -
                        // "the sync code is careful" is a promise; a different
                        // namespace is not.
                        //
                        // Written by feedsync.c (a feed's occasions), person.c
                        // (the birthdays this device derives from its own
                        // people), the settings import, and - for an EDIT of a
                        // record one of those placed - `occasion ...` at the
                        // console and POST /api/occasion. All five go through
                        // occ_sub_set(), which is the only writer, and none of
                        // them chooses a slot. This line used to say "nothing
                        // writes it in v2" and that has been false since feeds
                        // arrived; it is corrected rather than deleted because
                        // the stale version is what made a reader conclude the
                        // page could not be reaching these records at all.

// One blob per slot rather than a single array. Two reasons, both learned the
// hard way: a partial write can only damage the record it was writing, and a
// record that grows a field later is length-tolerant on its own (see
// occ_read_slot) instead of invalidating the whole set the way a fixed-size
// array blob would. nvs_get_blob returns INVALID_LENGTH on ANY size mismatch,
// and a caller that reads that as "nothing stored" silently forgets everything.
// Comfortably larger than sizeof(occasion_t) so appending a field doesn't
// silently start truncating reads - a buffer sized to today's struct is a trap
// that springs the next time the struct grows, and the symptom (a field that
// reads back empty) looks nothing like the cause.
#define OCC_READ_MAX 256

#define NS_CUES "occq"  // cue packs per subscription slot (occ_cues_get), same keys
// OCC_CUES_READ_MAX (160, in occasions.h): CUEPACK_CSV_MAX is 128; room to grow, as above

// Copy a UTF-8 string without splitting a character. An emoji is a multi-byte
// sequence, often several joined by zero-width joiners; a plain strncpy that
// lands mid-sequence leaves a partial codepoint that renders as a replacement
// box, or - worse, with a severed ZWJ - as two unrelated glyphs. Back up to the
// last byte that starts a character (continuation bytes are 10xxxxxx) and cut
// there, so an over-long icon loses its tail instead of becoming rubbish.
void occ_icon_copy(char *dst, size_t dst_sz, const char *src)
{
    if (!dst || dst_sz == 0) return;
    dst[0] = '\0';
    if (!src) return;

    size_t n = strlen(src);
    if (n >= dst_sz) {
        n = dst_sz - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

long occ_days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long)doe - 719468;
}

static void slot_key(int i, char key[8])
{
    snprintf(key, 8, "o%d", i);
}

// The trip, presented as an occasion. Synthesised, never stored - see the
// header. lead_days 0 makes it unbounded, which is precisely what the trip
// countdown has always done: it speaks from however far out, and the taper
// (not a window) decides how often.
static bool trip_as_occasion(occasion_t *out)
{
    device_config_t cfg;
    appcfg_load(&cfg);

    memset(out, 0, sizeof(*out));
    snprintf(out->id,    sizeof(out->id),    "%s",
             cfg.audio_set[0] ? cfg.audio_set : "trip");
    snprintf(out->label, sizeof(out->label), "%s",
             cfg.trip_label[0] ? cfg.trip_label : "The trip");
    occ_icon_copy(out->icon, sizeof(out->icon), cfg.trip_icon);
    out->year      = (uint16_t)cfg.trip_year;
    out->month     = (uint8_t) cfg.trip_month;
    out->day       = (uint8_t) cfg.trip_day;
    out->lead_days = 0;
    // Through the resolver, so an unknown length behaves as a single day here
    // and is a question everywhere else. A span of 0 IS one day, so this line
    // reads the same for "one day" and for "nobody has said" - which is the
    // point: the countdown keeps working while the notice does the asking.
    out->span_days = (uint16_t)(appcfg_trip_len(&cfg) - 1);
    // How long it keeps talking once it is over: the welcome-home week (#65).
    out->trail_days = (uint16_t)((cfg.trip_trail < 0) ? 0 : (cfg.trip_trail > 60 ? 60 : cfg.trip_trail));
    out->flags     = cfg.countdown_enabled ? OCC_F_ENABLED : 0;
    return true;
}

static bool valid(const occasion_t *o)
{
    return o->id[0] &&
           o->month >= 1 && o->month <= 12 &&
           o->day   >= 1 && o->day   <= 31;
}

// Encode one Unicode codepoint as UTF-8. Returns the byte count (0 if it
// doesn't fit or isn't a legal scalar value).
static int utf8_encode(uint32_t cp, char *out, size_t room)
{
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;  // surrogates
                                                                    // are not
                                                                    // characters
    if (cp < 0x80)     { if (room < 1) return 0; out[0] = (char)cp; return 1; }
    if (cp < 0x800)    { if (room < 2) return 0;
        out[0] = (char)(0xC0 | (cp >> 6));   out[1] = (char)(0x80 | (cp & 0x3F));
        return 2; }
    if (cp < 0x10000)  { if (room < 3) return 0;
        out[0] = (char)(0xE0 | (cp >> 12));  out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F)); return 3; }
    if (room < 4) return 0;
    out[0] = (char)(0xF0 | (cp >> 18));      out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

// Accept an icon as either literal UTF-8 or as codepoints: "U+1F383", and
// joined sequences as "U+1F468+200D+1F373".
//
// The codepoint form exists because the serial console cannot carry an emoji.
// It ECHOES bytes above 0x7F - so typing one looks like it worked - but strips
// them before the line is split, and the argument vanishes entirely: argc came
// back 7 where the identical command with an ASCII character gave 8. A form
// that survives a plain terminal is the difference between this being settable
// on a cable and not. The web UI will send real UTF-8, which is why both are
// accepted rather than replacing one with the other.
void occ_icon_parse(char *dst, size_t dst_sz, const char *src)
{
    if (!dst || dst_sz == 0) return;
    dst[0] = '\0';
    if (!src || !src[0]) return;

    if ((src[0] != 'U' && src[0] != 'u') || src[1] != '+') {
        occ_icon_copy(dst, dst_sz, src);
        return;
    }

    size_t out = 0;
    const char *p = src + 2;
    while (*p) {
        char *end = NULL;
        uint32_t cp = (uint32_t)strtoul(p, &end, 16);
        if (end == p) break;                       // not a hex digit; stop
        int n = utf8_encode(cp, dst + out, dst_sz - 1 - out);
        if (n == 0) break;                         // no room, or not a character
        out += (size_t)n;
        p = end;
        if (*p == '+') p++;                        // joined sequence
        else if (*p == 'U' || *p == 'u') { p++; if (*p == '+') p++; }
        else break;
    }
    dst[out] = '\0';
}

// Read one record through a handle the caller holds. Every reader of a slot
// comes through here, so the length tolerance and the terminators below are
// applied identically whether the slot is read alone or as part of a listing.
// `nkey` is the key index within the namespace (slot - OCC_USER_MAX for "occs").
// REC_BAD is a record that is stored and fails valid(): occ_get() logs it.
enum { REC_NONE = 0, REC_OK = 1, REC_BAD = -1 };
static int read_rec_ex(nvs_handle_t h, int nkey, occasion_t *out)
{
    uint8_t buf[OCC_READ_MAX];
    size_t  sz = sizeof(buf);
    char key[8];
    slot_key(nkey, key);
    if (nvs_get_blob(h, key, buf, &sz) != ESP_OK || sz == 0) return REC_NONE;

    memset(out, 0, sizeof(*out));
    memcpy(out, buf, (sz < sizeof(*out)) ? sz : sizeof(*out));

    // A stored record is input, not a promise. A corrupt month would otherwise
    // reach occ_days_from_civil and come back as a date centuries away, which
    // reads as "the countdown is broken" rather than "that record is bad".
    out->id[OCC_ID_LEN - 1]       = '\0';
    out->label[OCC_LABEL_LEN - 1] = '\0';
    out->icon[OCC_ICON_LEN - 1]   = '\0';
    out->theme[THEME_ID_LEN - 1]  = '\0';
    out->owner[PERSON_ID_LEN - 1]   = '\0';   // all three are walked with strlen
    out->owners[OCC_OWNERS_LEN - 1] = '\0';   // downstream, so an unterminated one
    out->group[PERSON_ID_LEN - 1]   = '\0';   // runs off the end of the record
    return valid(out) ? REC_OK : REC_BAD;
}

static bool read_rec(nvs_handle_t h, int nkey, occasion_t *out)
{
    return read_rec_ex(h, nkey, out) == REC_OK;
}

bool occ_get(int i, occasion_t *out)
{
    if (!out || i < 0 || i >= OCC_MAX) return false;
    if (i == OCC_TRIP) return trip_as_occasion(out);

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
    int rc = read_rec_ex(h, i, out);
    nvs_close(h);
    if (rc == REC_BAD) ESP_LOGW(TAG, "slot %d holds an invalid record", i);
    return rc == REC_OK;
}

bool occ_set(int i, const occasion_t *o)
{
    if (!o || i <= OCC_TRIP || i >= OCC_MAX) return false;   // slot 0 is appcfg's
    if (!valid(o)) return false;

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
    char key[8];
    slot_key(i, key);
    esp_err_t rc = nvs_set_blob(h, key, o, sizeof(*o));
    if (rc == ESP_OK) rc = nvs_commit(h);
    nvs_close(h);
    if (rc != ESP_OK) ESP_LOGW(TAG, "slot %d save failed: %s", i, esp_err_to_name(rc));
    return rc == ESP_OK;
}

bool occ_clear(int i)
{
    if (i <= OCC_TRIP || i >= OCC_MAX) return false;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
    char key[8];
    slot_key(i, key);
    esp_err_t rc = nvs_erase_key(h, key);
    if (rc == ESP_OK) nvs_commit(h);
    nvs_close(h);
    return rc == ESP_OK || rc == ESP_ERR_NVS_NOT_FOUND;
}

// Both of these take a slot in the FULL space and go through
// occ_effective_get(), not occ_get(). They read occ_get() until the contest
// widened, which meant every subscription slot answered INT_MIN / false - so a
// generated birthday was stored, listed, and then silently never in window.
//
// The arithmetic itself lives in the *_of() helpers below, which take the
// record and the date rather than a slot, so occ_each() can answer for a whole
// listing from one read of each record and one look at the clock.
static int days_of(const occasion_t *op, const struct tm *nowp)
{
    const occasion_t o = *op;
    const struct tm now = *nowp;
    int  y     = now.tm_year + 1900;
    long today = occ_days_from_civil(y, now.tm_mon + 1, now.tm_mday);

    if (!(o.flags & OCC_F_ANNUAL))
        return (int)(occ_days_from_civil(o.year, o.month, o.day) - today);

    // Annual: this year's instance, or next year's once it's gone by - but not
    // the instant it's gone by. `trail_days` is how long the occasion keeps
    // counting UP before rolling forward, so Boxing Day can still say something
    // about Christmas and the morning after a birthday is not immediately
    // "three hundred and sixty-four days to go".
    //
    // trail_days 0 rolls straight over, which is what every record written
    // before the field existed does - and the reason the value is a count of
    // days rather than a flag: "still worth mentioning" has a different length
    // for a birthday than for a two-week holiday.
    // The span comes BEFORE the trail here. An occasion that lasts a week
    // must not roll forward to next year on its second morning - which is
    // what happened when this only knew about `trail_days`, because by then
    // `d` is already negative and the trail alone is usually shorter than
    // the thing it is trailing.
    long over = (long)o.span_days + (long)o.trail_days;
    long d = occ_days_from_civil(y, o.month, o.day) - today;
    if (d < -over) d = occ_days_from_civil(y + 1, o.month, o.day) - today;
    return (int)d;
}

int occ_days_remaining(int i)
{
    occasion_t o;
    if (!occ_effective_get(i, &o)) return INT_MIN;
    struct tm now;
    if (!ntp_localtime(&now)) return INT_MIN;
    return days_of(&o, &now);
}

// `days` as days_of() gave it; INT_MIN is "no answer" and is never in window.
static bool window_of(const occasion_t *op, int days)
{
    const occasion_t o = *op;
    if (days == INT_MIN) return false;
    int over = (int)o.span_days + (int)o.trail_days;
    // Unbounded AHEAD: the trip, and anything else that wants to speak all year.
    // Not unbounded behind. A one-off date that is over - its span and its
    // welcome-home trail both run out - is done, the way occ_phase() already
    // says, and it must leave the window so the next occasion can win or, with
    // nothing else on the calendar, taps just play their own band sounds. Before
    // this the gift would have said "after the trip" lines forever from day 8.
    // Annual dates never get here: occ_days_remaining() rolls them forward first.
    if (o.lead_days == 0) return days >= -over;
    return days >= -over && days <= (int)o.lead_days;
}

bool occ_in_window(int i)
{
    occasion_t o;
    if (!occ_effective_get(i, &o)) return false;
    return window_of(&o, occ_days_remaining(i));
}

// Phase and day-of both answer from `days`, which counts to the START. So
// during is days in [-span, 0], and the tail begins one day past the end -
// not one day past the start, which is the bug this whole field exists to
// make unrepresentable.
static occ_phase_t phase_of(const occasion_t *op, int days)
{
    const occasion_t o = *op;
    if (days == INT_MIN) return OCC_DONE;      // no clock: say nothing

    int span  = (int)o.span_days;
    int trail = (int)o.trail_days;

    if (days > 0)
        return (o.lead_days == 0 || days <= (int)o.lead_days) ? OCC_LEADUP : OCC_DORMANT;
    if (days >= -span)  return OCC_DURING;     // includes day 0, the first day
    if (days >= -(span + trail)) return OCC_TAIL;
    return OCC_DONE;
}

occ_phase_t occ_phase(int i)
{
    occasion_t o;
    if (!occ_effective_get(i, &o)) return OCC_DONE;
    return phase_of(&o, occ_days_remaining(i));
}

int occ_day_of(int i)
{
    if (occ_phase(i) != OCC_DURING) return 0;
    int days = occ_days_remaining(i);
    if (days == INT_MIN) return 0;
    return 1 - days;                           // days 0 -> day 1, -2 -> day 3
}

static int each(occ_each_fn fn, void *ctx, bool with_cues);

// The original, slot-at-a-time. Kept as the fallback for when occ_each() cannot
// get its index (out of memory), so the device still answers - slowly.
static int occ_active_slow(void)
{
    int best = -1, best_days = INT_MAX;

    for (int i = 0; i < OCC_SLOT_MAX; i++) {
        occasion_t o;
        if (!occ_effective_get(i, &o)) continue;
        if (!(o.flags & OCC_F_ENABLED)) continue;
        if (o.flags & OCC_F_USER_OFF)   continue;   // the owner said no
        if (!occ_in_window(i)) continue;

        int days = occ_days_remaining(i);
        if (days == INT_MIN) continue;

        // Nearest wins, on ABSOLUTE distance - a date two days past beats one
        // ten days ahead. The penalty that used to push every past date behind
        // every future one is gone (§1.6): it made "yesterday was Christmas"
        // lose to a birthday three weeks out, which is not how anybody
        // experiences the days after a thing.
        //
        // Trailing occasions do not run away with it, because a trail only
        // exists where its owner asked for one, and per-occasion pressure
        // (P2.3) means losing here no longer silences an occasion anyway.
        int rank = (days < 0) ? -days : days;
        if (rank < best_days) { best_days = rank; best = i; }
    }
    return best;
}

int occ_active(void) { return each(NULL, NULL, false); }

// Read one subscription record by its slot. Separate from occ_effective_get()
// because the slot search below has to read candidates WITHOUT applying the
// shadow rule - a shadowed record still occupies its slot, and skipping it
// during a probe would hand the same slot to two different occasions.
static bool sub_get_raw(int slot, occasion_t *out);

bool occ_raw_sub(int slot, occasion_t *out) { return sub_get_raw(slot, out); }

bool occ_raw_any(int slot, occasion_t *out)
{
    if (slot < 0 || slot >= OCC_SLOT_MAX) return false;
    return (slot < OCC_MAX) ? occ_get(slot, out) : sub_get_raw(slot, out);
}

static bool sub_get_raw(int slot, occasion_t *out)
{
    if (slot < OCC_USER_MAX || slot >= OCC_SLOT_MAX) return false;

    nvs_handle_t h;
    if (nvs_open(NS_SUB, NVS_READONLY, &h) != ESP_OK) return false;
    bool ok = read_rec(h, slot - OCC_USER_MAX, out);
    nvs_close(h);
    return ok;
}

int occ_sub_slot(uint8_t feed_num, const char *id, bool create)
{
    if (!id || !id[0]) return -1;

    // There is no hash here, and there was, and it was not earning its keep.
    //
    // The rule this has to satisfy is "a record's slot must not depend on where
    // it appeared in the list". What satisfies it is the SEARCH: every write
    // looks the record up by (feed_num, id) first, so an existing occasion
    // keeps the slot it already has however the feed reorders itself. That is
    // the whole guarantee, and it holds with any allocation policy for records
    // that do not exist yet - because a record that does not exist yet has no
    // history to lose.
    //
    // A hash additionally made the slot map a pure function of the subscription
    // SET, which sounded useful for restoring from a backup. It is not: the
    // export carries a band's sound, name and countdown mode, and NOT its
    // `day_n` marks - so a restore starts everyone's "spoken today" history at
    // zero regardless of where the occasions land. It was fifteen lines
    // defending a property nothing depends on.
    //
    // The scan sweeps the whole range and only REMEMBERS the first hole rather
    // than stopping at it, which is what makes deletion safe: stop early and a
    // record that already lives further along gets a second slot, both counting
    // down, with `day_n` marked on only one of them.
    int first_free = -1;
    for (int slot = OCC_USER_MAX; slot < OCC_SLOT_MAX; slot++) {
        occasion_t o;
        if (!sub_get_raw(slot, &o)) {
            if (first_free < 0) first_free = slot;
            continue;
        }
        if (o.feed_num == feed_num && strcmp(o.id, id) == 0) return slot;
    }

    return create ? first_free : -1;
}

bool occ_sub_set(const occasion_t *o)
{
    if (!o || !valid(o) || o->feed_num == FEED_NONE) return false;

    int slot = occ_sub_slot(o->feed_num, o->id, true);
    if (slot < 0) { ESP_LOGW(TAG, "subscription range full"); return false; }

    nvs_handle_t h;
    if (nvs_open(NS_SUB, NVS_READWRITE, &h) != ESP_OK) return false;
    char key[8];
    slot_key(slot - OCC_USER_MAX, key);
    esp_err_t rc = nvs_set_blob(h, key, o, sizeof(*o));
    if (rc == ESP_OK) rc = nvs_commit(h);
    nvs_close(h);
    if (rc != ESP_OK) ESP_LOGW(TAG, "sub slot %d save failed: %s", slot, esp_err_to_name(rc));
    return rc == ESP_OK;
}

bool occ_cues_get(int slot, char *csv, size_t sz)
{
    if (!csv || sz == 0) return false;
    csv[0] = '\0';
    if (slot < OCC_USER_MAX || slot >= OCC_SLOT_MAX) return false;

    nvs_handle_t h;
    if (nvs_open(NS_CUES, NVS_READONLY, &h) != ESP_OK) return false;
    char key[8];
    slot_key(slot - OCC_USER_MAX, key);
    size_t len = sz;
    esp_err_t rc = nvs_get_str(h, key, csv, &len);
    nvs_close(h);
    if (rc != ESP_OK) { csv[0] = '\0'; return false; }
    return csv[0] != '\0';
}

bool occ_cues_set(int slot, const char *csv)
{
    if (slot < OCC_USER_MAX || slot >= OCC_SLOT_MAX) return false;
    if (!csv) csv = "";

    // Every refresh passes through here for every occasion, every six hours.
    // Writing only on a change keeps that from being a flash write per slot.
    char have[OCC_CUES_READ_MAX];
    occ_cues_get(slot, have, sizeof(have));
    if (strcmp(have, csv) == 0) return true;

    nvs_handle_t h;
    if (nvs_open(NS_CUES, NVS_READWRITE, &h) != ESP_OK) return false;
    char key[8];
    slot_key(slot - OCC_USER_MAX, key);
    esp_err_t rc = csv[0] ? nvs_set_str(h, key, csv) : nvs_erase_key(h, key);
    if (rc == ESP_ERR_NVS_NOT_FOUND) rc = ESP_OK;
    if (rc == ESP_OK) rc = nvs_commit(h);
    nvs_close(h);
    if (rc != ESP_OK) ESP_LOGW(TAG, "slot %d cue packs save failed: %s", slot, esp_err_to_name(rc));
    return rc == ESP_OK;
}

bool occ_sub_clear(uint8_t feed_num, const char *id)
{
    int slot = occ_sub_slot(feed_num, id, false);
    if (slot < 0) return false;

    // First, so a slot handed to the next occasion cannot inherit these packs
    // even if the record erase below fails half-way.
    occ_cues_set(slot, "");

    nvs_handle_t h;
    if (nvs_open(NS_SUB, NVS_READWRITE, &h) != ESP_OK) return false;
    char key[8];
    slot_key(slot - OCC_USER_MAX, key);
    esp_err_t rc = nvs_erase_key(h, key);
    if (rc == ESP_OK) nvs_commit(h);
    nvs_close(h);

    // No tombstone, and none needed. Erasing punches a hole in a probe run,
    // which in a classic open-addressed table orphans everything that collided
    // past it - a record that exists and cannot be found, which looks exactly
    // like data loss. occ_sub_slot() sweeps all OCC_SUB_MAX slots and only
    // *remembers* the first hole rather than stopping at it, so a lookup still
    // reaches every record and a delete cannot strand one. That is what the
    // "keep looking" in the probe loop is buying; sixteen reads is nothing.
    return rc == ESP_OK || rc == ESP_ERR_NVS_NOT_FOUND;
}

// Read a slot from whichever calendar owns it, applying the shadow rule.
//
// This used to carry "unreachable beyond the user range in v2 - nothing writes
// NS_SUB", written when the resolution order was being got right ahead of the
// feature that would need it. The feature arrived: feeds, generated birthdays
// and the page's edit of either all reach these slots now, and every tap that
// asks whether a subscribed occasion speaks comes through here. The note is
// kept in its corrected form because a stale "unreachable" on a function that
// is very much reached is worse than no note at all - it invites the next
// reader to conclude that a bug they are looking at cannot be happening.
bool occ_effective_get(int slot, occasion_t *out)
{
    if (!out || slot < 0 || slot >= OCC_SLOT_MAX) return false;
    if (slot < OCC_USER_MAX) return occ_get(slot, out);

    if (!sub_get_raw(slot, out)) return false;

    // SHADOWED: the owner already has an occasion with this id, so theirs is
    // the one that exists. Without this a household that typed in Christmas and
    // then subscribed to a calendar containing Christmas gets two countdowns to
    // the same date, competing for the same taps and each draining the other's
    // pressure - which reads as the device being erratic, not as a duplicate.
    for (int u = 0; u < OCC_USER_MAX; u++) {
        occasion_t mine;
        if (occ_get(u, &mine) && strcmp(mine.id, out->id) == 0) return false;
    }

    // SHADOWED BY ANOTHER FEED: two subscriptions can both publish "xmas", and
    // they do not collide in storage - different feeds hash to different slots,
    // which is the point of keying on both - so both records exist and both
    // would speak. One has to lose.
    //
    // Priority decides, and the tie breaks on the FEED NUMBER - which, because
    // numbers are handed out in subscription order and never reused, means
    // "the feed you subscribed to first wins". That is a rule that can be
    // explained to the person it affects, which alphabetical order was not.
    //
    // Not slot order, which looks like a free tiebreak and is not: it comes out
    // of a hash, so the winner would change for reasons nobody could
    // reconstruct from the outside.
    for (int s = OCC_USER_MAX; s < OCC_SLOT_MAX; s++) {
        if (s == slot) continue;
        occasion_t other;
        if (!sub_get_raw(s, &other)) continue;
        if (strcmp(other.id, out->id) != 0) continue;

        if (other.feed_prio > out->feed_prio) return false;
        if (other.feed_prio == out->feed_prio &&
            other.feed_num < out->feed_num) return false;
    }
    return true;
}

const char *occ_theme(const occasion_t *o)
{
    if (!o) return "";
    return (o->theme[0]) ? o->theme : o->id;
}

// Everything that can speak, which now includes generated birthdays and any
// subscription. Effective, not raw: a shadowed record is not a countdown the
// household has, so counting it would report one more than they can hear.
int occ_count(void)
{
    int n = 0;
    for (int i = 0; i < OCC_SLOT_MAX; i++) {
        occasion_t o;
        if (occ_effective_get(i, &o)) n++;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Owners.
//
// Stored as one comma-separated string so that the list is self-describing and
// survives people being renamed, reordered or removed - see the header. Every
// accessor here treats an EMPTY `owners` as "the single legacy `owner` field",
// which is what lets a record written before v6 and one written after it read
// identically to every caller.
// ---------------------------------------------------------------------------

// One entry of a comma-separated list, trimmed. Returns false past the end.
// Deliberately does not tokenise in place: these run against a stored record on
// the tap path and must not modify it.
static bool csv_at(const char *csv, int n, char *dst, size_t dst_sz)
{
    if (dst && dst_sz) dst[0] = '\0';
    if (!csv || !csv[0]) return false;

    const char *p = csv;
    for (int i = 0; ; i++) {
        while (*p == ' ') p++;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && end[-1] == ' ') end--;

        if (i == n) {
            size_t len = (size_t)(end - start);
            if (len == 0) return false;
            if (dst && dst_sz) {
                if (len > dst_sz - 1) len = dst_sz - 1;
                memcpy(dst, start, len);
                dst[len] = '\0';
            }
            return true;
        }
        if (!*p) return false;
        p++;                                  // step over the comma
    }
}

int occ_owner_count(const occasion_t *o)
{
    if (!o) return 0;
    if (!o->owners[0]) return o->owner[0] ? 1 : 0;

    int n = 0;
    char tmp[PERSON_ID_LEN];
    while (n < OCC_OWNERS_MAX && csv_at(o->owners, n, tmp, sizeof(tmp))) n++;
    return n;
}

bool occ_owner_at(const occasion_t *o, int n, char *dst, size_t dst_sz)
{
    if (dst && dst_sz) dst[0] = '\0';
    if (!o || n < 0 || n >= OCC_OWNERS_MAX) return false;

    if (!o->owners[0]) {
        if (n != 0 || !o->owner[0]) return false;
        snprintf(dst, dst_sz, "%s", o->owner);
        return true;
    }
    return csv_at(o->owners, n, dst, dst_sz);
}

bool occ_is_owner(const occasion_t *o, const char *person_id)
{
    if (!o || !person_id || !person_id[0]) return false;
    char slug[PERSON_ID_LEN];
    for (int i = 0; occ_owner_at(o, i, slug, sizeof(slug)); i++)
        if (strcmp(slug, person_id) == 0) return true;
    return false;
}

void occ_owners_set(occasion_t *o, const char *csv)
{
    if (!o) return;
    memset(o->owners, 0, sizeof(o->owners));
    memset(o->owner,  0, sizeof(o->owner));
    if (!csv || !csv[0]) return;

    char slug[PERSON_ID_LEN];
    int kept = 0;
    size_t used = 0;

    // Walked directly rather than through csv_at, because csv_at cannot tell an
    // EMPTY entry from the END of the list - and "joe,,sam" is a thing a
    // hand-edited feed or a half-filled form produces. Stopping at the gap
    // would drop Sam silently, which is the worst of the three options.
    // Empties are skipped; only running off the end stops the loop.
    for (const char *p = csv; ; ) {
        while (*p == ' ') p++;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && end[-1] == ' ') end--;

        size_t len = (size_t)(end - start);
        if (len) {
            if (len > sizeof(slug) - 1) len = sizeof(slug) - 1;
            memcpy(slug, start, len);
            slug[len] = '\0';
        }
        bool more = (*p == ',');
        if (more) p++;

        if (!len) { if (more) continue; else break; }
        if (kept >= OCC_OWNERS_MAX) break;

        // Drop a repeat rather than storing it. "joe,joe" would otherwise be
        // spoken as "Joe and Joe's", which is the kind of wrong that reads as
        // the device being broken rather than the list being wrong.
        bool dup = false;
        for (int j = 0; j < kept && !dup; j++) {
            char prev[PERSON_ID_LEN];
            if (csv_at(o->owners, j, prev, sizeof(prev)))
                dup = (strcmp(prev, slug) == 0);
        }
        if (dup) continue;

        size_t need = strlen(slug) + (kept ? 1 : 0);
        if (used + need >= sizeof(o->owners)) break;
        if (kept) o->owners[used++] = ',';
        memcpy(o->owners + used, slug, strlen(slug));
        used += strlen(slug);
        o->owners[used] = '\0';
        kept++;
    }

    // `owner` tracks the first entry, always. An older build reads only this
    // field, so letting the two disagree would make the same record say
    // different things depending on which firmware asked.
    if (kept) csv_at(o->owners, 0, o->owner, sizeof(o->owner));
}

// The owner list, as a table, run by `selftest`.
//
// Here for the same reason the write guard's cases are: this is string parsing
// whose failures are quiet. A dropped owner does not crash - the device simply
// says one name where it should have said two, or says nobody's name at all,
// and nothing anywhere reports it. The record is also PERMANENT, so a bug that
// writes a malformed list writes it into somebody's house.
void occ_owners_selftest(int *pass, int *total)
{
    occasion_t o;
    char a[PERSON_ID_LEN], b[PERSON_ID_LEN];

    #define CHK(label, cond) do { (*total)++; bool _ok = (cond); \
        printf("  owners %-26s -> %s\n", (label), _ok ? "ok" : "FAIL"); \
        if (_ok) (*pass)++; } while (0)

    memset(&o, 0, sizeof(o));
    occ_owners_set(&o, "joe,sam");
    occ_owner_at(&o, 0, a, sizeof(a)); occ_owner_at(&o, 1, b, sizeof(b));
    CHK("two, in order", occ_owner_count(&o) == 2 &&
        !strcmp(a, "joe") && !strcmp(b, "sam"));
    // The legacy field must track the first entry or an older build reads the
    // record as belonging to nobody.
    CHK("legacy owner kept in step", !strcmp(o.owner, "joe"));

    memset(&o, 0, sizeof(o));
    occ_owners_set(&o, "  joe ,  sam  ");
    occ_owner_at(&o, 1, b, sizeof(b));
    CHK("whitespace trimmed", occ_owner_count(&o) == 2 && !strcmp(b, "sam"));

    memset(&o, 0, sizeof(o));
    occ_owners_set(&o, "joe,,sam");
    occ_owner_at(&o, 1, b, sizeof(b));
    CHK("empty entry skipped", occ_owner_count(&o) == 2 && !strcmp(b, "sam"));

    memset(&o, 0, sizeof(o));
    occ_owners_set(&o, "joe,joe");
    CHK("duplicate dropped", occ_owner_count(&o) == 1);

    memset(&o, 0, sizeof(o));
    occ_owners_set(&o, "a,b,c,d,e,f");
    CHK("capped at OCC_OWNERS_MAX", occ_owner_count(&o) == OCC_OWNERS_MAX);

    memset(&o, 0, sizeof(o));
    occ_owners_set(&o, "");
    CHK("empty clears both", occ_owner_count(&o) == 0 && !o.owner[0] && !o.owners[0]);

    // A v5 record: `owners` never written, `owner` set. Every accessor must
    // read it as a one-person list without knowing which era wrote it.
    memset(&o, 0, sizeof(o));
    snprintf(o.owner, sizeof(o.owner), "robin");
    occ_owner_at(&o, 0, a, sizeof(a));
    CHK("pre-v6 record reads as one", occ_owner_count(&o) == 1 && !strcmp(a, "robin") &&
        !occ_owner_at(&o, 1, b, sizeof(b)));

    memset(&o, 0, sizeof(o));
    occ_owners_set(&o, "joe,sam");
    CHK("is_owner finds the second", occ_is_owner(&o, "sam") &&
        occ_is_owner(&o, "joe") && !occ_is_owner(&o, "robin") &&
        !occ_is_owner(&o, ""));

    #undef CHK
}

// --- what a 1.5.0 record reads back as -------------------------------------
//
// The gift is on 1.5.0 and its stored occasions - if it ever gets any - are
// OCC_V1_SIZE bytes long. Everything appended since has to read back meaning
// what that record meant before the field existed, or the upgrade changes
// behaviour on a device nobody can attach a cable to.
//
// This writes a genuine short blob and reads it through the ordinary path. It
// is not a test of the struct layout (the static assert in the header does
// that) - it is a test of what the ZEROES MEAN once the read is done.
void occ_migration_selftest(int *pass, int *total)
{
    // The highest owner slot, because the lowest are the ones a household
    // fills first. Skipped entirely if anything is stored there.
    const int slot = OCC_USER_MAX - 1;
    occasion_t existing;
    if (occ_raw_any(slot, &existing)) {
        printf("    %-30s -> SKIP (slot %d in use)\n", "v1 record reads as v1", slot);
        return;
    }

    // A 1.5.0 record, built by writing a full struct and storing only its v1
    // prefix. Annual, so the rollover path is exercised too.
    occasion_t v1;
    memset(&v1, 0, sizeof(v1));
    snprintf(v1.id,    sizeof(v1.id),    "%s", "xmas");
    snprintf(v1.label, sizeof(v1.label), "%s", "Christmas");
    v1.year = 0; v1.month = 12; v1.day = 25;
    v1.lead_days = 30;
    v1.flags = OCC_F_ENABLED | OCC_F_ANNUAL;
    occ_icon_copy(v1.icon, sizeof(v1.icon), "\xF0\x9F\x8E\x84");

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        printf("    %-30s -> SKIP (no nvs)\n", "v1 record reads as v1");
        return;
    }
    char key[8];
    slot_key(slot, key);
    esp_err_t wr = nvs_set_blob(h, key, &v1, OCC_V1_SIZE);
    if (wr == ESP_OK) wr = nvs_commit(h);
    nvs_close(h);
    if (wr != ESP_OK) {
        printf("    %-30s -> SKIP (write failed)\n", "v1 record reads as v1");
        return;
    }

    occasion_t g;
    bool got = occ_raw_any(slot, &g);

    struct { bool ok; const char *what; } c[] = {
        { got, "a 72-byte record still loads" },
        { got && strcmp(g.id, "xmas") == 0 && strcmp(g.label, "Christmas") == 0 &&
          g.month == 12 && g.day == 25 && g.lead_days == 30 && g.icon[0],
          "the v1 fields survive intact" },
        // Each of these is a field that did not exist in 1.5.0. The assertion
        // is not "it is zero" - it is "zero is what this record already meant".
        { got && g.trail_days == 0,  "trail 0: rolls straight over" },
        { got && g.theme[0] == '\0', "theme empty: speaks as its id" },
        { got && g.owner[0] == '\0' && g.owners[0] == '\0' &&
                 occ_owner_count(&g) == 0, "owners empty: belongs to nobody" },
        { got && g.span_days == 0,   "span 0: a one-day occasion" },
        { got && g.feed_num == FEED_NONE, "feed 0: the owner's own table" },
        { got && g.feed_prio == 0,   "prio 0: nothing to lose a tie to" },
        { got && g.group[0] == '\0', "group empty: no group name" },
        { got && !(g.flags & OCC_F_USER_OFF) && !(g.flags & OCC_F_OWNERS_ONLY),
          "new flag bits absent: as before" },
    };
    for (unsigned i = 0; i < sizeof(c)/sizeof(c[0]); i++, (*total)++) {
        printf("    %-30s -> %s\n", c[i].what, c[i].ok ? "ok" : "FAIL");
        if (c[i].ok) (*pass)++;
    }

    occ_clear(slot);
}

// ---------------------------------------------------------------------------
// The whole calendar in one pass - see occasions.h.
//
// Two passes over the slots with every namespace held open. The first reads
// what the shadow rule needs (id, feed number, priority) into a small index; the
// second reads each record again, decides shadowing from the index rather than
// from 64 more reads, and works out the dates from one look at the clock. The
// rules are occ_effective_get()'s, restated over the index - test_occlist.c
// compares the two slot by slot on every date it can think of.
//
// The index is about 1.2 KB and comes from the heap, not the stack: this runs in
// the web server's task and on the tap path. If it cannot be had, the answer
// comes from the per-slot functions instead - correct, and as slow as before.
// ---------------------------------------------------------------------------
typedef struct {
    bool    raw;                 // a valid record is stored here
    uint8_t feed_num, feed_prio;
    char    id[OCC_ID_LEN];
} occ_ix_t;

static bool ix_read(int slot, nvs_handle_t hu, bool hu_ok,
                    nvs_handle_t hs, bool hs_ok, occasion_t *o)
{
    if (slot == OCC_TRIP) return trip_as_occasion(o);
    if (slot < OCC_USER_MAX) return hu_ok && read_rec(hu, slot, o);
    return hs_ok && read_rec(hs, slot - OCC_USER_MAX, o);
}

// occ_effective_get()'s two shadow rules, over the index.
static bool ix_shadowed(const occ_ix_t *ix, int slot)
{
    if (slot < OCC_USER_MAX) return false;
    const occ_ix_t *me = &ix[slot];
    for (int u = 0; u < OCC_USER_MAX; u++)
        if (ix[u].raw && strcmp(ix[u].id, me->id) == 0) return true;
    for (int s = OCC_USER_MAX; s < OCC_SLOT_MAX; s++) {
        if (s == slot || !ix[s].raw) continue;
        if (strcmp(ix[s].id, me->id) != 0) continue;
        if (ix[s].feed_prio > me->feed_prio) return true;
        if (ix[s].feed_prio == me->feed_prio && ix[s].feed_num < me->feed_num) return true;
    }
    return false;
}

static int each_slow(occ_each_fn fn, void *ctx, bool with_cues)
{
    if (!fn) return occ_active_slow();
    for (int slot = 0; slot < OCC_SLOT_MAX; slot++) {
        occ_view_t v;
        memset(&v, 0, sizeof(v));
        if (!occ_raw_any(slot, &v.o)) continue;
        occasion_t eff;
        v.shadowed  = (slot >= OCC_USER_MAX) && !occ_effective_get(slot, &eff);
        v.days      = occ_days_remaining(slot);
        v.phase     = occ_phase(slot);
        v.in_window = occ_in_window(slot);
        v.day_of    = occ_day_of(slot);
        if (with_cues && slot >= OCC_USER_MAX) occ_cues_get(slot, v.cues, sizeof(v.cues));
        fn(slot, &v, ctx);
    }
    return occ_active_slow();
}

static int each(occ_each_fn fn, void *ctx, bool with_cues)
{
    occ_ix_t *ix = calloc(OCC_SLOT_MAX, sizeof(*ix));
    if (!ix) {
        ESP_LOGW(TAG, "no memory for the occasion index; reading slot by slot");
        return each_slow(fn, ctx, with_cues);
    }

    nvs_handle_t hu = 0, hs = 0, hq = 0;
    bool hu_ok = nvs_open(NS,     NVS_READONLY, &hu) == ESP_OK;
    bool hs_ok = nvs_open(NS_SUB, NVS_READONLY, &hs) == ESP_OK;
    bool hq_ok = false;

    occ_view_t *v = calloc(1, sizeof(*v));   // ~360 bytes; not on a busy stack
    if (!v) {
        if (hu_ok) nvs_close(hu);
        if (hs_ok) nvs_close(hs);
        free(ix);
        return each_slow(fn, ctx, with_cues);
    }

    // Pass 1: what the shadow rule needs.
    for (int slot = 0; slot < OCC_SLOT_MAX; slot++) {
        if (!ix_read(slot, hu, hu_ok, hs, hs_ok, &v->o)) continue;
        ix[slot].raw       = true;
        ix[slot].feed_num  = v->o.feed_num;
        ix[slot].feed_prio = v->o.feed_prio;
        memcpy(ix[slot].id, v->o.id, OCC_ID_LEN);
    }

    if (fn && with_cues) hq_ok = nvs_open(NS_CUES, NVS_READONLY, &hq) == ESP_OK;

    struct tm now;
    bool clock = ntp_localtime(&now);
    int best = -1, best_days = INT_MAX;

    // Pass 2: each record, with what is derived from it.
    for (int slot = 0; slot < OCC_SLOT_MAX; slot++) {
        if (!ix[slot].raw) continue;
        memset(v, 0, sizeof(*v));
        if (!ix_read(slot, hu, hu_ok, hs, hs_ok, &v->o)) continue;

        v->shadowed = ix_shadowed(ix, slot);
        if (v->shadowed || !clock) {
            // What the per-slot functions answer for a slot that does not
            // speak, or a device that does not know the date.
            v->days = INT_MIN; v->phase = OCC_DONE; v->in_window = false; v->day_of = 0;
        } else {
            v->days      = days_of(&v->o, &now);
            v->phase     = phase_of(&v->o, v->days);
            v->in_window = window_of(&v->o, v->days);
            v->day_of    = (v->phase == OCC_DURING) ? 1 - v->days : 0;
        }

        // occ_active()'s contest, unchanged: enabled, not switched off, in its
        // window, nearest on absolute distance; the lower slot wins a tie.
        if (!v->shadowed && (v->o.flags & OCC_F_ENABLED) && !(v->o.flags & OCC_F_USER_OFF) &&
            v->in_window && v->days != INT_MIN) {
            int rank = (v->days < 0) ? -v->days : v->days;
            if (rank < best_days) { best_days = rank; best = slot; }
        }

        if (!fn) continue;
        if (hq_ok && slot >= OCC_USER_MAX) {
            char key[8];
            slot_key(slot - OCC_USER_MAX, key);
            size_t len = sizeof(v->cues);
            if (nvs_get_str(hq, key, v->cues, &len) != ESP_OK) v->cues[0] = '\0';
        }
        fn(slot, v, ctx);
    }

    if (hu_ok) nvs_close(hu);
    if (hs_ok) nvs_close(hs);
    if (hq_ok) nvs_close(hq);
    free(v);
    free(ix);
    return best;
}

int occ_each(occ_each_fn fn, void *ctx) { return each(fn, ctx, true); }

// The tap's view: each() without the cue records, kept per slot.
static void snap_one(int slot, const occ_view_t *v, void *ctx)
{
    occ_snap_t *out = ctx;
    if (slot < 0 || slot >= OCC_SLOT_MAX || v->shadowed) return;
    out[slot].live      = true;
    out[slot].o         = v->o;
    out[slot].days      = v->days;
    out[slot].in_window = v->in_window;
}

int occ_snapshot(occ_snap_t *out)
{
    if (!out) return 0;
    memset(out, 0, OCC_SLOT_MAX * sizeof(*out));
    for (int i = 0; i < OCC_SLOT_MAX; i++) out[i].days = INT_MIN;
    each(snap_one, out, false);
    int live = 0;
    for (int i = 0; i < OCC_SLOT_MAX; i++) live += out[i].live;
    return live;
}
