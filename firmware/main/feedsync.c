// feedsync.c - see feedsync.h, which carries the six rules this file exists to
// make structurally true rather than merely honoured.
#include "feedsync.h"

#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "cJSON.h"

#include "config.h"       // FW_VERSION, THEME_ID_LEN
#include "occasions.h"
#include "ntp.h"          // ntp_localtime - retire_after needs today's date
#include "person.h"
#include "telemetry.h"
#include "cuepack.h"      // an occasion's "cues"
#include "sounds.h"       // sounds_occasions_mark_dirty
#include "feedid.h"       // whose calendar is this - the first-load id rule

static const char *TAG = "feedsync";

// The largest document this build will read.
//
// The number is a heap budget, not a guess. It is alive DURING the TLS session
// - which is the moment the measured 20 KB low-water mark was taken at - so it
// stacks with the handshake in a way the cJSON tree does not: the tree is only
// built after esp_http_client_cleanup() has given the TLS buffers back. 6 KB
// holds forty-odd occasions in compact JSON, comfortably past the 48 slots the
// device has room for anyway.
//
// A document larger than this is REFUSED, never truncated. Truncated JSON does
// not parse, so the symptom would be "your feed is malformed" reported to a
// publisher whose feed is fine - a wrong answer is worse than a blunt one.
#define FEED_DOC_MAX  6144

// Enough for tlm_payload() with eight themes. Heap rather than a static buffer
// because it is built once a day, and holding most of a kilobyte permanently to
// avoid a malloc that rare is the wrong trade on this part.
#define TLM_BODY_MAX  768

// How often feedsync_tick() will actually do anything.
//
// The network task calls it on the 6 h housekeeping cycle, so this only matters
// if somebody later wires it somewhere hotter. It is here because the far end
// is a stranger's web host and the device is unattended: a refresh loop nobody
// notices is a refresh loop that runs for months.
#define REFRESH_GAP_US  (55LL * 60 * 1000000LL)
// Boot and then daily, per data-model-v2 5.2. RAM only - a device that reboots
// often reports often, and that is signal rather than noise, since `boots` is
// one of the fields the report carries.
#define REPORT_GAP_US   (24LL * 60 * 60 * 1000000LL)

static int64_t s_next_refresh_us = 0;
static int64_t s_next_report_us  = 0;

static uint32_t s_last_at   = 0;
static int      s_last_code = 0;
static uint8_t  s_last_feed = 0;

void feedsync_report_last(uint32_t *at, int *code, uint8_t *feed_num)
{
    if (at)       *at = s_last_at;
    if (code)     *code = s_last_code;
    if (feed_num) *feed_num = s_last_feed;
}

void feedsync_report_soon(void)
{
    s_next_report_us = 0;
}

void feedsync_init(void)
{
    s_next_refresh_us = 0;      // the first tick after boot does both
    s_next_report_us  = 0;
}

const char *feedsync_result_name(fsync_t r)
{
    switch (r) {
        case FSYNC_APPLIED:     return "applied";
        case FSYNC_UNCHANGED:   return "unchanged";
        case FSYNC_UNREACHABLE: return "unreachable";
        case FSYNC_REFUSED:     return "refused";
        case FSYNC_OFF:         return "off";
        default:                return "no such feed";
    }
}

// --- small, boring, and load-bearing ---------------------------------------

static fsync_t done(fsync_report_t *rep, fsync_t r, const char *why)
{
    rep->result = r;
    if (why && why != rep->note) snprintf(rep->note, sizeof(rep->note), "%s", why);
    return r;
}

// A slug this device is willing to key on. Same shape and the same refusal as
// person.c's: rejected rather than sanitised, because an occasion id is also a
// directory name, and silently turning "School Play" into "schoolplay" stores
// the publisher's occasion under a name they never wrote and cannot see.
static bool slug_ok(const char *s, size_t max)
{
    if (!s || !s[0]) return false;
    if (strlen(s) >= max) return false;
    for (const char *p = s; *p; p++) {
        bool ok = (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-';
        if (!ok) return false;
    }
    return true;
}

static bool url_ok(const char *u)
{
    if (!u || !u[0]) return false;
    if (strlen(u) >= FEED_URL_LEN) return false;
    return strncmp(u, "https://", 8) == 0 || strncmp(u, "http://", 7) == 0;
}

// Unix seconds, or 0 when the clock has never been set. The floor is
// 2020-01-01: a device that has not found the time yet reports 1970, and a
// checked_at of "three seconds after the epoch" is not a slightly wrong answer,
// it is an answer that ages into nonsense the first time something subtracts it.
static uint32_t now_epoch(void)
{
    time_t t = time(NULL);
    return (t > 1577836800) ? (uint32_t)t : 0;
}

static bool all_digits(const char *s, int n)
{
    for (int i = 0; i < n; i++) if (s[i] < '0' || s[i] > '9') return false;
    return true;
}

static int two(const char *s)   { return (s[0] - '0') * 10 + (s[1] - '0'); }
static int four(const char *s)  { return two(s) * 100 + two(s + 2); }

// THE SHAPE OF THE DATE SAYS WHETHER IT RECURS. One field, so there is nothing
// to contradict: "2027-01-19" happens once, "03-02" happens every year. An
// `annual: true` flag beside a full date would be a document able to disagree
// with itself, and the device would have to pick a winner silently.
//
// Strict about length and digits rather than handing it to sscanf, which
// accepts "3-2-x" and several other things no publisher meant.
#define DATE_BAD    0
#define DATE_ANNUAL 1
#define DATE_FIXED  2
static int parse_date(const char *s, int *y, int *m, int *d)
{
    if (!s) return DATE_BAD;
    size_t n = strlen(s);
    if (n == 5 && s[2] == '-' && all_digits(s, 2) && all_digits(s + 3, 2)) {
        *y = 0; *m = two(s); *d = two(s + 3);
    } else if (n == 10 && s[4] == '-' && s[7] == '-' &&
               all_digits(s, 4) && all_digits(s + 5, 2) && all_digits(s + 8, 2)) {
        *y = four(s); *m = two(s + 5); *d = two(s + 8);
    } else {
        return DATE_BAD;
    }
    // No stricter than the store: occasions.c's valid() accepts 1-12 and 1-31,
    // and a second, tighter opinion here would refuse records the CLI is happy
    // to create - two validators disagreeing about the same data.
    if (*m < 1 || *m > 12 || *d < 1 || *d > 31) return DATE_BAD;
    return (n == 5) ? DATE_ANNUAL : DATE_FIXED;
}

// `date_end` says when it ends; the record stores how long it runs. The
// conversion lives here so both spellings land on the same field and nothing
// downstream has to know which one the publisher used.
//
// Inclusive, which is what a person means and the opposite of what a naive
// subtraction gives: the 30th is a day of the trip.
//
// An annual pair wraps - "12-28" to "01-02" is a POSITIVE span of five, not a
// negative one. Computed in a non-leap reference year, so an annual occasion
// written on 02-29 lands a day out; that is a day, in a span, on a date that
// exists every fourth year, against the alternative of a leap-year special case
// nobody would ever exercise.
static bool span_from_end(int kind, int y1, int m1, int d1,
                          const char *end_s, uint16_t *span_out)
{
    int y2, m2, d2;
    int k2 = parse_date(end_s, &y2, &m2, &d2);
    if (k2 == DATE_BAD || k2 != kind) return false;

    long a, b;
    if (kind == DATE_FIXED) {
        a = occ_days_from_civil(y1, (unsigned)m1, (unsigned)d1);
        b = occ_days_from_civil(y2, (unsigned)m2, (unsigned)d2);
    } else {
        a = occ_days_from_civil(2001, (unsigned)m1, (unsigned)d1);
        b = occ_days_from_civil(2001, (unsigned)m2, (unsigned)d2);
        if (b < a) b += 365;
    }
    long span = b - a;
    if (span < 0 || span > 3650) return false;
    *span_out = (uint16_t)span;
    return true;
}

static uint16_t json_u16(const cJSON *o, const char *key, uint16_t dflt)
{
    const cJSON *j = cJSON_GetObjectItem(o, key);
    if (!cJSON_IsNumber(j)) return dflt;
    double v = j->valuedouble;
    if (v < 0) return 0;
    if (v > 65535) return 65535;
    return (uint16_t)v;
}

static const char *json_str(const cJSON *o, const char *key)
{
    const cJSON *j = cJSON_GetObjectItem(o, key);
    return cJSON_IsString(j) ? j->valuestring : NULL;
}

// --- the fetch --------------------------------------------------------------

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    bool   overflow;
    char   etag[FEED_ETAG_LEN];
} doc_ctx_t;

static esp_err_t on_ev(esp_http_client_event_t *e)
{
    doc_ctx_t *c = (doc_ctx_t *)e->user_data;
    if (!c) return ESP_OK;

    if (e->event_id == HTTP_EVENT_ON_HEADER) {
        // Case-insensitively, because a header name is. Truncating an ETag
        // longer than the field degrades safely in the only direction that
        // matters: a truncated tag never matches, so the server answers 200
        // and the device does the full comparison it would have done anyway.
        if (e->header_key && e->header_value && strcasecmp(e->header_key, "ETag") == 0)
            snprintf(c->etag, sizeof(c->etag), "%s", e->header_value);
        return ESP_OK;
    }

    if (e->event_id == HTTP_EVENT_ON_DATA && e->data_len > 0) {
        size_t space = (c->cap - 1) - c->len;
        if ((size_t)e->data_len > space) {
            // Stop the transfer rather than keep reading a document we have
            // already decided not to act on. The caller checks `overflow`
            // BEFORE it checks the transport error, so this reports "too
            // large" and not "unreachable" - two very different things to tell
            // somebody, and only one of them is fixable at their end.
            c->overflow = true;
            return ESP_FAIL;
        }
        memcpy(c->buf + c->len, e->data, (size_t)e->data_len);
        c->len += (size_t)e->data_len;
        c->buf[c->len] = '\0';
    }
    return ESP_OK;
}

// Conditional GET. Returns the HTTP status, or -1 if no answer arrived.
static int fetch_doc(const char *url, const char *etag, doc_ctx_t *c)
{
    c->len = 0;
    c->overflow = false;
    c->etag[0]  = '\0';
    if (c->buf && c->cap) c->buf[0] = '\0';

    esp_http_client_config_t cfg = {
        .url               = url,
        .event_handler     = on_ev,
        .user_data         = c,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = 15000,
        // Same reason assets.c gives: a redirect to a signed CDN link overflows
        // the default 512-byte TX buffer, and a feed is exactly the kind of
        // small document somebody parks behind one.
        .buffer_size       = 2048,
        .buffer_size_tx    = 2048,
    };
    esp_http_client_handle_t cl = esp_http_client_init(&cfg);
    if (!cl) return -1;

    if (etag && etag[0]) esp_http_client_set_header(cl, "If-None-Match", etag);
    esp_http_client_set_header(cl, "Accept", "application/json");
    // Names the firmware and nothing else. The device id is deliberately absent:
    // it is random rather than a MAC precisely so that it identifies a counter
    // series, and putting it in every fetch would turn it into a thing a
    // publisher's access log tracks whether or not telemetry is switched on.
    esp_http_client_set_header(cl, "User-Agent", "MagicMaker/" FW_VERSION);

    esp_err_t r = esp_http_client_perform(cl);
    int code = esp_http_client_get_status_code(cl);
    esp_http_client_cleanup(cl);       // TLS buffers back BEFORE anything parses

    if (c->overflow) return (code > 0) ? code : 200;
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "GET %s failed: %s", url, esp_err_to_name(r));
        return -1;
    }
    return code;
}

// --- occasions --------------------------------------------------------------

// Is this id still in the document? Used only to decide whether a slot we hold
// should be freed, so a malformed entry counts as PRESENT: the publisher still
// lists it, we merely could not read this revision of it, and deleting the
// record over a typo would take the household's countdown with it.
static bool doc_lists(const cJSON *arr, const char *id)
{
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        const char *jid = json_str(it, "id");
        if (jid && strcmp(jid, id) == 0) return true;
    }
    return false;
}

// THE ONLY WRITE PATH FOR AN OCCASION IN THIS FILE, and the reason it is a
// function rather than three call sites.
//
// It stamps the feed number itself, from the subscription record, so nothing
// derived from the document can decide which feed a record belongs to. That
// closes both ways a push could reach data it has no business in: FEED_NONE (0)
// is the household's own table and FEED_PEOPLE (255) is the birthdays this
// device derives from its own people, and neither can be produced from a number
// the caller does not already hold.
//
// The slot is never passed in either - occ_sub_set() looks it up by
// (feed_num, id). A caller free to choose a slot is a caller free to choose a
// different one next sync, which is the arrival-order bug wearing a hat.
static bool place(uint8_t feed_num, occasion_t *o)
{
    if (feed_num == FEED_NONE || feed_num == FEED_PEOPLE) return false;
    o->feed_num = feed_num;
    return occ_sub_set(o);
}

// Build or update one occasion record from a document entry.
//
// The split between "new" and "existing" is the whole of the merge policy, and
// it is the one person.c already established for a generated birthday: the
// publisher owns the DATE FIELDS forever, and owns everything else exactly
// once - at the moment the record first appears.
//
// That asymmetry is deliberate and it is not laziness. `label`, `icon`, `theme`
// and the enabled bit are all things the household may change, and the document
// format calls them "overridden ... wins forever after" - the word is
// OVERRIDDEN, and there is no per-field override marker in occasion_t to tell
// an untouched default from a deliberate choice. So the two available policies
// are "always overwrite", which silently undoes somebody's Star Wars birthday
// every six hours, and "set once", which loses a publisher's typo fix. The
// typo is visible and fixable by a person; the reverted decision is invisible
// and corrosive, and this project has already chosen that direction once, at
// OCC_F_USER_OFF.
// Set only for the duration of feedsync_reset()'s refresh. See build_occasion.
static bool s_reset = false;

static bool build_occasion(const cJSON *e, const feed_t *f, occasion_t *o,
                           bool *is_new, fsync_report_t *rep)
{
    const char *id = json_str(e, "id");
    if (!slug_ok(id, OCC_ID_LEN)) {
        ESP_LOGW(TAG, "feed %u: occasion id missing or unusable - dropped", f->num);
        rep->occ_bad++;
        return false;
    }

    int y = 0, m = 0, d = 0;
    int kind = parse_date(json_str(e, "date"), &y, &m, &d);
    if (kind == DATE_BAD) {
        ESP_LOGW(TAG, "feed %u: '%s' has no usable date - dropped", f->num, id);
        rep->occ_bad++;
        return false;
    }

    // How long it lasts. `date_end` and `span_days` are two spellings of one
    // fact, and when they disagree date_end wins and the log says so - the
    // lesser of two evils, since the stated end is the fact the publisher
    // actually held and span_days is that fact after arithmetic done by hand.
    uint16_t span = json_u16(e, "span_days", 0);
    const char *end_s = json_str(e, "date_end");
    if (end_s) {
        uint16_t from_end = 0;
        if (!span_from_end(kind, y, m, d, end_s, &from_end)) {
            ESP_LOGW(TAG, "feed %u: '%s' date_end '%s' is not a date of the same "
                          "shape as its start - keeping span_days %u",
                     f->num, id, end_s, (unsigned)span);
        } else {
            if (span && span != from_end)
                ESP_LOGW(TAG, "feed %u: '%s' says date_end %s (span %u) and "
                              "span_days %u - date_end wins",
                         f->num, id, end_s, (unsigned)from_end, (unsigned)span);
            span = from_end;
        }
    }

    // Does the household already hold this one? Looked up by (feed, id), which
    // is what makes the slot stable across a reordered document - and the feed
    // half is what stops the search matching another publisher's "xmas".
    int slot = occ_sub_slot(f->num, id, false);
    bool have = (slot >= 0) && occ_raw_sub(slot, o);
    *is_new = !have;

    if (have && !(o->flags & OCC_F_MANAGED)) {
        // Somebody typed this into the subscription range by hand (the CLI can).
        // A sync may only replace a record carrying OCC_F_MANAGED; without that
        // bit the first push quietly deletes something a person made, and there
        // is nowhere it could be got back from.
        ESP_LOGW(TAG, "feed %u: '%s' exists without MANAGED - left alone", f->num, id);
        rep->occ_handmade++;
        return false;
    }

    // RESET (feedsync_reset) takes the new-record path for a record the
    // household already holds: label, icon, theme, the enabled bit, USER_OFF,
    // owners-only and voice pin all go back to what the document says. That is
    // the one deliberate exception to "a refresh never overwrites a choice" -
    // asked for by a person, behind a confirm, for exactly the case where the
    // choices were made by accident. The slot is unchanged: place() looks it up
    // by (feed, id) as always, so no band's day marks move.
    if (!have || s_reset) {
        memset(o, 0, sizeof(*o));
        snprintf(o->id, sizeof(o->id), "%s", id);

        const char *label = json_str(e, "label");
        snprintf(o->label, sizeof(o->label), "%s", label ? label : id);
        occ_icon_copy(o->icon, sizeof(o->icon), json_str(e, "icon"));

        // A theme is RECOMMENDED, never imposed, and a public feed may
        // recommend one - that, plus the occasions themselves, is the entire
        // list of what a stranger's document may do here. An unusable slug is
        // dropped rather than stored: it could only send the countdown looking
        // for a directory nothing is ever going to create.
        const char *theme = json_str(e, "theme");
        if (theme && !slug_ok(theme, THEME_ID_LEN)) {
            ESP_LOGW(TAG, "feed %u: '%s' recommends theme '%s', which is not a "
                          "usable slug - ignoring the recommendation",
                     f->num, id, theme);
            theme = NULL;
        }
        if (!theme && f->default_theme[0]) theme = f->default_theme;
        if (theme) snprintf(o->theme, sizeof(o->theme), "%s", theme);

        // `auto_subscribe` decides only whether it ARRIVES switched on. It is
        // read here, on the new-record path, and nowhere else - so a document
        // cannot re-enable an occasion the household turned off by flipping it
        // back to true. OCC_F_USER_OFF is not the only thing being protected:
        // the plain enabled bit is a choice too.
        const cJSON *au = cJSON_GetObjectItem(e, "auto_subscribe");
        bool on = cJSON_IsBool(au) ? cJSON_IsTrue(au) : true;
        o->flags = OCC_F_MANAGED | (on ? OCC_F_ENABLED : 0);

        // Who hears it is not the publisher's business after the first time.
        // Same rule, same reason: the format lists `audience` as a household
        // choice, and OWNERS_ONLY is the audience bit this record carries.
        if (cJSON_IsTrue(cJSON_GetObjectItem(e, "owners_only")))
            o->flags |= OCC_F_OWNERS_ONLY;
    }

    // ---- the fields a refresh owns, on a new record and an old one alike.
    //
    // Everything below this line is a fact about WHEN. Everything above it is a
    // choice about how it looks or whether it speaks, and the household's
    // answer to those outlives any number of refreshes.
    //
    // Note what is absent: o->flags is not rebuilt here. It is carried through
    // from storage untouched except for the single bit that follows, so
    // OCC_F_USER_OFF, OCC_F_ENABLED and OCC_F_OWNERS_ONLY survive because no
    // expression in this file assigns them.
    o->year  = (kind == DATE_FIXED) ? (uint16_t)y : 0;
    o->month = (uint8_t)m;
    o->day   = (uint8_t)d;
    if (kind == DATE_ANNUAL) o->flags |= OCC_F_ANNUAL;
    else                     o->flags &= (uint8_t)~OCC_F_ANNUAL;

    o->lead_days  = json_u16(e, "lead_days",  o->lead_days);
    o->trail_days = json_u16(e, "trail_days", o->trail_days);
    o->span_days  = span;

    // Denormalised on purpose: the shadow rule runs on the TAP path and a tap
    // must not load the feed table to decide whether to make a sound. The sync
    // owns this field and rewrites it whenever it rewrites the record.
    o->feed_prio = f->priority;

    // `celebrants` is gated on the FEED, not on the field. A public feed
    // carrying them is malformed - the names are dropped and the occasion is
    // kept, because losing a countdown over a field the publisher should not
    // have sent punishes the household for the publisher's mistake.
    //
    // The gate is feed_may_manage(), which already fails closed on a kind byte
    // this build does not understand.
    //
    // THE RULE DID NOT WIDEN WHEN THE RECORD DID. A record that now holds four
    // celebrant names instead of one is four times as much Household-plane data
    // for a stranger's document to write, not a reason to let it - so the
    // public branch below still drops the whole list, still keeps the occasion,
    // and still says so in the log. The only thing that changed is what the
    // MANAGE branch does with the names it is allowed to carry.
    const cJSON *cel = cJSON_GetObjectItem(e, "celebrants");
    if (cJSON_IsArray(cel) && cJSON_GetArraySize(cel) > 0) {
        if (!feed_may_manage(f)) {
            ESP_LOGW(TAG, "feed %u is public and named celebrants on '%s' - "
                          "names dropped, occasion kept", f->num, id);
        } else {
            // D6 is settled and the record now holds OCC_OWNERS_MAX of them, so
            // the second name is no longer dropped and logged about. What has
            // NOT changed is the gate above it, or the reason for it.
            //
            // ORDER IS PRESERVED EXACTLY AS PUBLISHED, and this is the part
            // that would be easy to lose in a rewrite. The document's order is
            // a fact the publisher held: "mom,dad" and "dad,mom" are the same
            // two slugs, English has an opinion about which gets the possessive,
            // and nothing on this device could reconstruct the intended one.
            // Sorting the list to make the comparison cheaper, or building it
            // back to front, would silently reverse somebody's anniversary.
            //
            // Assembled into a csv and handed to occ_owners_set() rather than
            // written field by field: it is the only writer that keeps `owner`
            // equal to the first entry, and a sync that set `owners` by hand
            // would push records into the household that this build reads
            // correctly and the previous one reads as nobody's - across every
            // device following the feed, at once, from a distance.
            char   csv[OCC_OWNERS_LEN] = "";
            size_t used   = 0;
            int    listed = cJSON_GetArraySize(cel);
            int    taken = 0, bad = 0;

            for (int i = 0; i < listed && taken < OCC_OWNERS_MAX; i++) {
                const cJSON *c = cJSON_GetArrayItem(cel, i);
                // A celebrant is a person ID, so it faces the same slug check
                // every other id from a document does. An unusable one is
                // skipped and the REST OF THE ORDER CLOSES UP behind it, which
                // is right: a malformed third name must not cost the household
                // the fourth.
                if (!cJSON_IsString(c) || !slug_ok(c->valuestring, PERSON_ID_LEN)) {
                    bad++;
                    continue;
                }
                size_t vlen = strlen(c->valuestring);
                // Bounded here as well as in occ_owners_set(): that one caps the
                // COUNT and cannot know a name was cut in half by a buffer. Half
                // a slug is not a shorter name, it is a different person who
                // does not exist, and the countdown would spend a year asking
                // for a recording of them.
                if (used + vlen + (used ? 1u : 0u) + 1u > sizeof(csv)) break;
                if (used) csv[used++] = ',';
                memcpy(csv + used, c->valuestring, vlen);
                used += vlen;
                csv[used] = '\0';
                taken++;
            }

            if (bad)
                ESP_LOGW(TAG, "feed %u: '%s' names %d celebrant(s) that are not "
                              "usable person ids - skipped, the rest kept in order",
                         f->num, id, bad);
            if (listed - bad > taken)
                ESP_LOGW(TAG, "feed %u: '%s' names %d celebrants; a record holds "
                              "%d - the first %d in the document's order are kept",
                         f->num, id, listed, OCC_OWNERS_MAX, taken);

            // GUARDED ON `taken`, and this is not defensive padding. A
            // celebrants array with nothing usable left in it would otherwise
            // reach occ_owners_set() as an empty string, which CLEARS - so one
            // publisher typo would strip the owners off an anniversary on every
            // device following the feed. A feed cannot clear this field
            // deliberately either (an empty array never enters this branch at
            // all), so honouring an accidental clear would be the only way to
            // lose owners to a document, and it would be by mistake.
            if (taken)
                occ_owners_set(o, csv);
            else
                ESP_LOGW(TAG, "feed %u: '%s' named celebrants but none were "
                              "usable - keeping the owners the record already has",
                         f->num, id);

            // Nothing sets `group` from a document, and that is not an
            // oversight: docs/feed-format.md has no such field, and a group name
            // is what a HOUSEHOLD chooses to be called - "the 'rents" is not a
            // thing a publisher gets to decide on their behalf. It is set on the
            // page and at the console, and a refresh leaves it alone because no
            // expression in this file assigns it.
        }
    }
    return true;
}

// Apply the whole occasions[] section.
//
// PLACEMENT RUNS BEFORE RETIREMENT, and that ordering is the subtle part.
//
// `cd_rec_t.day_n` is an int32 DAY NUMBER indexed by slot - "the day I last
// spoke this slot to this band". Free a slot and refill it in the same pass and
// the incoming occasion inherits the departed one's mark: it reads as already
// spoken and stays silent for the rest of that day, per band, with nothing in
// the log. v2-plan 10.1 is explicit that a slot may only be recycled across a
// day boundary, and that clearing the mark on every band record instead is a
// hundred NVS writes to buy what waiting gives away.
//
// So a slot freed here is never refilled here. The cost is that a feed swapping
// N occasions for N others on a FULL table cannot place the new ones this pass
// - which is counted, logged, and fixed by the next refresh, because a run that
// failed to place something does not record the version and therefore does not
// short-circuit. A visible delay, bought against a silent muting.
static void apply_occasions(const cJSON *arr, const feed_t *f, fsync_report_t *rep)
{
    const cJSON *e;
    cJSON_ArrayForEach(e, arr) {
        if (!cJSON_IsObject(e)) { rep->occ_bad++; continue; }

        occasion_t o;
        bool is_new = false;
        if (!build_occasion(e, f, &o, &is_new, rep)) continue;

        // Catalogue hygiene: the publisher has stopped offering this one. A
        // device that already adopted it KEEPS it and lets it run out through
        // its trail, so the date gates only whether a NEW record is created.
        const char *retire = json_str(e, "retire_after");
        if (is_new && retire) {
            int ry = 0, rm = 0, rd = 0;
            struct tm now;
            if (parse_date(retire, &ry, &rm, &rd) == DATE_FIXED && ntp_localtime_real(&now)) {
                long until = occ_days_from_civil(ry, (unsigned)rm, (unsigned)rd);
                long today = occ_days_from_civil(now.tm_year + 1900,
                                                 (unsigned)(now.tm_mon + 1),
                                                 (unsigned)now.tm_mday);
                if (today > until) {
                    ESP_LOGI(TAG, "feed %u: '%s' was retired on %s - not adopting",
                             f->num, o.id, retire);
                    continue;
                }
            }
        }

        if (!place(f->num, &o)) {
            // occ_sub_set() refuses when the subscription range is full. Not a
            // silent drop: the count is reported, the version is not recorded,
            // and the next refresh - after this pass's retirements have freed
            // room - places it.
            ESP_LOGW(TAG, "feed %u: no room for '%s' (%d subscription slots)",
                     f->num, o.id, OCC_SUB_MAX);
            rep->occ_nofit++;
            continue;
        }
        if (is_new) rep->occ_new++; else rep->occ_kept++;

        // "cues": which calendar-linked cue packs speak in this occasion's
        // window (cuepack.h). The PUBLISHER'S, like the dates - rewritten on
        // every refresh, so absent means none and a feed that stops naming a
        // pack stops it. Public and manage feeds alike: naming a pack installs
        // nothing, it only says when a pack the household already has may play.
        char cues[CUEPACK_CSV_MAX];
        int  bad = 0, over = 0;
        int  kept = cuepack_from_json(cJSON_GetObjectItem(e, "cues"), cues, sizeof(cues), &bad, &over);
        // The link's own window, stored beside the slugs. Absent is THE DAY.
        int cue_lead = 0, cue_trail = 0;
        cuepack_window_from_json(e, &cue_lead, &cue_trail);
        if (bad)
            ESP_LOGW(TAG, "feed %u: '%s' names %d cue pack(s) that are not usable "
                          "slugs - skipped, the rest kept in order", f->num, o.id, bad);
        if (over)
            ESP_LOGW(TAG, "feed %u: '%s' names more than %d cue packs - the first "
                          "%d are kept", f->num, o.id, CUEPACK_MAX, CUEPACK_MAX);
        char store[CUEPACK_STORE_MAX];
        cuepack_store(cue_lead, cue_trail, cues, store, sizeof(store));

        int slot = occ_sub_slot(f->num, o.id, false);
        if (slot >= 0 && occ_cues_set(slot, store) && kept)
            ESP_LOGI(TAG, "feed %u: '%s' speaks cue packs %s %s", f->num, o.id, cues,
                     (cue_lead || cue_trail)
                        ? "over its stated cue window"
                        : "on the day itself");
    }

    // Windows and pack lists may both have moved. The rescan itself belongs to
    // the main loop, which is the only place a tap cannot land mid-scan.
    sounds_occasions_mark_dirty();

    // Retirement. Keyed on this feed's number, so the sweep can only see - and
    // occ_sub_clear() can only address - records this feed published. Another
    // feed's "xmas" and the birthdays under FEED_PEOPLE are not merely skipped;
    // they do not match.
    for (int slot = OCC_USER_MAX; slot < OCC_SLOT_MAX; slot++) {
        occasion_t o;
        if (!occ_raw_sub(slot, &o)) continue;
        if (o.feed_num != f->num) continue;
        if (!(o.flags & OCC_F_MANAGED)) continue;    // hand-made: not ours to delete
        if (doc_lists(arr, o.id)) continue;

        if (occ_sub_clear(f->num, o.id)) {
            rep->occ_gone++;
            ESP_LOGI(TAG, "feed %u no longer publishes '%s' - slot %d freed",
                     f->num, o.id, slot);
        }
    }
}

// --- people -----------------------------------------------------------------

// A manage feed is the household's own record, maintained remotely. That is
// what makes it the one thing allowed to say who a birthday belongs to, and it
// is why this whole function sits behind a single feed_may_manage() call at its
// only call site rather than a check per field.
//
// people[] on a PUBLIC feed is malformed and dropped ENTIRELY - the same gate
// as celebrants and for a stronger reason: a roster is the most personal thing
// the device holds.
//
// NOTHING HERE DELETES A PERSON, and that asymmetry with occasions is
// deliberate. A person record is Household plane and, by the completion plan's
// own D3, the only copy in existence - not in the export, not on the feed host,
// not anywhere. Deleting one also cascades into their generated birthday and
// every recorded nickname. A publisher trimming their roster must not be able
// to take somebody's name off a device permanently, from a typo, at a distance.
static void apply_people(const cJSON *arr, const feed_t *f, fsync_report_t *rep)
{
    const cJSON *e;
    cJSON_ArrayForEach(e, arr) {
        if (!cJSON_IsObject(e)) { rep->ppl_bad++; continue; }

        const char *id = json_str(e, "id");
        if (!slug_ok(id, PERSON_ID_LEN)) {
            ESP_LOGW(TAG, "feed %u: person id missing or unusable - dropped", f->num);
            rep->ppl_bad++;
            continue;
        }

        person_t p;
        bool have = person_get(id, &p);
        if (!have) {
            memset(&p, 0, sizeof(p));
            snprintf(p.id, sizeof(p.id), "%s", id);

            const char *label = json_str(e, "label");
            snprintf(p.label, sizeof(p.label), "%s", label ? label : id);

            const char *reg = json_str(e, "register");
            if (reg) p.reg = person_reg_from(reg);

            // Stored comma-separated in one buffer - person.h explains why an
            // array of them would be a fixed worst-case array in every record.
            const cJSON *alist = cJSON_GetObjectItem(e, "aliases");
            if (cJSON_IsArray(alist)) {
                const cJSON *a;
                cJSON_ArrayForEach(a, alist) {
                    if (!cJSON_IsString(a)) continue;
                    size_t used = strlen(p.aliases);
                    if (used + 1 >= sizeof(p.aliases)) break;
                    snprintf(p.aliases + used, sizeof(p.aliases) - used, "%s%s",
                             used ? "," : "", a->valuestring);
                }
            } else {
                const char *al = json_str(e, "aliases");
                if (al) snprintf(p.aliases, sizeof(p.aliases), "%s", al);
            }
        }

        // `born` generates the birthday, under FEED_PEOPLE rather than under
        // this feed, because the device DERIVES it - person_set() does that on
        // its way out, and it is the reason this writes a person rather than an
        // occasion. Which also means a feed cannot place a record under 255 by
        // publishing one: it can only supply a date that makes the device
        // generate its own.
        //
        // The date is the field a refresh owns, exactly as person.c's
        // birthday_sync owns the date and the owner and nothing else. Label,
        // register and aliases are set when the person first appears and are
        // the household's afterwards - same policy as the occasions above, and
        // for the same missing per-field override marker.
        const char *born = json_str(e, "born");
        if (born) {
            int by = 0, bm = 0, bd = 0;
            if (parse_date(born, &by, &bm, &bd) == DATE_BAD) {
                ESP_LOGW(TAG, "feed %u: person '%s' has an unusable born '%s' - "
                              "keeping what the device holds", f->num, id, born);
            } else {
                p.birth_month = (uint8_t)bm;
                p.birth_day   = (uint8_t)bd;
            }
        }

        if (person_set(&p) != ESP_OK) {
            // person_set() refuses past PERSON_MAX rather than silently
            // dropping one, so a runaway roster cannot fill the partition that
            // also holds the Wi-Fi credentials.
            ESP_LOGW(TAG, "feed %u: could not store person '%s' (table full?)",
                     f->num, id);
            rep->ppl_bad++;
            continue;
        }
        if (have) rep->ppl_kept++; else rep->ppl_new++;
    }
}

// --- one refresh ------------------------------------------------------------

// Has this subscription written any occasion yet? Its version is claimed only
// on a clean run, so a first run that could not place everything leaves the
// version empty with records already on flash - those count.
static bool feed_has_records(uint8_t num)
{
    for (int slot = OCC_USER_MAX; slot < OCC_SLOT_MAX; slot++) {
        occasion_t o;
        if (occ_raw_sub(slot, &o) && o.feed_num == num) return true;
    }
    return false;
}

fsync_t feedsync_refresh(uint8_t num, bool force, fsync_report_t *rep)
{
    fsync_report_t local;
    if (!rep) rep = &local;
    memset(rep, 0, sizeof(*rep));
    rep->http = -1;
    rep->num  = num;

    feed_t f;
    if (!feeds_get(num, &f))  return done(rep, FSYNC_NOSUCH, "nothing subscribed there");
    // `force` is a diagnostic: it skips the short-circuit and never the
    // household's switch. Off means "stop refreshing", and a flag on a web page
    // that overrode that too would make the switch a suggestion.
    if (!f.enabled)           return done(rep, FSYNC_OFF, "switched off");
    if (!url_ok(f.url))       return done(rep, FSYNC_REFUSED, "url is not http(s)");

    char *buf = malloc(FEED_DOC_MAX);
    if (!buf) return done(rep, FSYNC_UNREACHABLE, "out of memory");

    doc_ctx_t ctx = { .buf = buf, .cap = FEED_DOC_MAX, .len = 0, .overflow = false };
    int code = fetch_doc(f.url, force ? NULL : f.etag, &ctx);
    rep->http = code;

    if (ctx.overflow) {
        free(buf);
        ESP_LOGW(TAG, "feed %u document exceeds %d bytes - refused", num, FEED_DOC_MAX);
        return done(rep, FSYNC_REFUSED, "document too large");
    }
    if (code < 0) { free(buf); return done(rep, FSYNC_UNREACHABLE, "no answer"); }

    // The server answered, so this device HAS looked, whatever it thought of
    // the answer. A transport failure does not update it: "when did we last
    // hear from the publisher" is the question the field is for, and a router
    // that was down does not answer it.
    f.checked_at = now_epoch();

    if (code == 304) {
        free(buf);
        feeds_set(&f);
        return done(rep, FSYNC_UNCHANGED, "304 not modified");
    }
    if (code != 200) {
        free(buf);
        feeds_set(&f);
        snprintf(rep->note, sizeof(rep->note), "HTTP %d", code);
        return done(rep, FSYNC_UNREACHABLE, rep->note);
    }

    cJSON *root = cJSON_Parse(buf);
    free(buf);                          // parsed: the raw text is dead weight
    buf = NULL;
    if (!root) { feeds_set(&f); return done(rep, FSYNC_REFUSED, "not valid JSON"); }

    // REFUSE AN UNKNOWN SCHEMA rather than guessing at fields. A later schema
    // may spell `date` the same way and mean something else by it, and a device
    // that acts on the parts it recognises is a device acting on half a meaning
    // in a house nobody can reach.
    const cJSON *sc = cJSON_GetObjectItem(root, "schema");
    if (!cJSON_IsNumber(sc) || (int)sc->valuedouble != FEED_SCHEMA) {
        ESP_LOGW(TAG, "feed %u speaks schema %d; this build knows %d - refused",
                 num, cJSON_IsNumber(sc) ? (int)sc->valuedouble : -1, FEED_SCHEMA);
        cJSON_Delete(root);
        feeds_set(&f);
        return done(rep, FSYNC_REFUSED, "unknown schema");
    }

    const cJSON *fo = cJSON_GetObjectItem(root, "feed");
    if (!cJSON_IsObject(fo)) fo = NULL;

    // THE SUBSCRIPTION IS KEYED ON THE PUBLISHER'S ID. A document arriving at
    // this URL under a different id is not this feed with a new name - it is
    // somebody else's calendar at an address this device was pointed at, and
    // adopting it would relabel every occasion feed `num` ever placed while
    // keeping their slots and, with them, every band's day marks. Refuse, and
    // say which is which, because the two ids are the whole of the diagnosis.
    //
    // UNTIL IT HAS PLACED SOMETHING, THOUGH, the id is only what a person typed
    // into the Subscribe form, and refusing then is what made subscribing depend
    // on guessing the publisher's id exactly (Ben, 7 Dec 2026). So a first load
    // adopts the document's id; feedid.c holds the rule and its host test.
    const char *doc_id = fo ? json_str(fo, "id") : NULL;
    feed_t other;
    bool placed = f.version[0] != '\0' || feed_has_records(num);
    bool taken  = doc_id && feeds_by_id(doc_id, &other) && other.num != num;
    switch (feedid_decide(doc_id, f.id, placed, taken, sizeof(f.id))) {
    case FEEDID_SAME:
        break;
    case FEEDID_ADOPT:
        ESP_LOGI(TAG, "feed %u: first load - subscribed as '%s', the calendar calls "
                      "itself '%s'; adopting its id", num, f.id, doc_id);
        snprintf(f.id, sizeof(f.id), "%s", doc_id);
        break;
    case FEEDID_TAKEN:
        ESP_LOGW(TAG, "feed %u: %s publishes '%s', which feed %u already follows",
                 num, f.url, doc_id, other.num);
        cJSON_Delete(root);
        feeds_set(&f);
        return done(rep, FSYNC_REFUSED, "already following this calendar");
    case FEEDID_BAD:
        ESP_LOGW(TAG, "feed %u: document id is not a usable id - refusing", num);
        cJSON_Delete(root);
        feeds_set(&f);
        return done(rep, FSYNC_REFUSED, "document has an unusable feed id");
    case FEEDID_REFUSE:
    default:
        ESP_LOGE(TAG, "feed %u is subscribed as '%s' but %s now publishes '%s' - "
                      "refusing", num, f.id, f.url, doc_id);
        cJSON_Delete(root);
        feeds_set(&f);
        return done(rep, FSYNC_REFUSED, "document is a different feed id");
    }

    // The version short-circuit, and the reason it is not merely an etag
    // backstop: an etag is the server's opinion about its own bytes, and a feed
    // served from a static host or regenerated nightly gets a fresh one for an
    // identical document. The content hash is the publisher's own statement
    // that nothing changed.
    char ver[FEED_VER_LEN] = "";
    const char *jver = json_str(root, "version");
    if (jver) snprintf(ver, sizeof(ver), "%s", jver);
    if (!force && ver[0] && strcmp(ver, f.version) == 0) {
        ESP_LOGI(TAG, "feed %u already applied version %s", num, ver);
        snprintf(rep->version, sizeof(rep->version), "%s", ver);
        if (ctx.etag[0]) snprintf(f.etag, sizeof(f.etag), "%s", ctx.etag);
        cJSON_Delete(root);
        feeds_set(&f);
        return done(rep, FSYNC_UNCHANGED, "version already applied");
    }
    snprintf(rep->version, sizeof(rep->version), "%s", ver);

    if (fo) {
        // A DOCUMENT MAY SAY WHAT IT WOULD LIKE TO BE. The device logs that and
        // carries on at the kind it was granted, so somebody who under-
        // subscribed can find out, and nobody can elevate by asking. Note what
        // is missing: f.kind is never assigned, here or anywhere in this file.
        const char *wants = json_str(fo, "wants");
        if (wants && strcmp(wants, "manage") == 0 && !feed_may_manage(&f)) {
            rep->wants_more = true;
            ESP_LOGW(TAG, "feed %u ('%s') asks to be a manage feed; it is public. "
                          "Re-subscribe with 'feeds manage' if that is what you "
                          "meant - a document cannot grant itself the household.",
                     num, f.id);
        }

        const char *label = json_str(fo, "label");
        const char *pub   = json_str(fo, "publisher");
        const char *dth   = json_str(fo, "default_theme");
        if (label) snprintf(f.label, sizeof(f.label), "%s", label);
        if (pub)   snprintf(f.publisher, sizeof(f.publisher), "%s", pub);
        if (dth && slug_ok(dth, THEME_ID_LEN))
            snprintf(f.default_theme, sizeof(f.default_theme), "%s", dth);
        // Clamped rather than truncated. `priority: 300` cast straight to a
        // uint8_t is 44, which reads as a LOW priority - so a publisher who
        // meant "this one wins" would silently lose every collision, and the
        // number in their document would look right while doing the opposite.
        uint16_t prio = json_u16(fo, "priority", f.priority);
        f.priority = (uint8_t)((prio > 255) ? 255 : prio);

        // `self` relocates THE FEED BEING FETCHED, and only it - the same way
        // the OTA manifest relocates itself, and for the same reason a beta
        // manifest cannot move the stable one.
        //
        // Structurally: `f` came from feeds_get(num) with `num` supplied by the
        // caller, and there is no feeds_by_id() call anywhere in this file. A
        // document naming another publisher's id has nothing here to reach that
        // publisher's record with.
        const char *self = json_str(fo, "self");
        if (self && strcmp(self, f.url) != 0) {
            if (url_ok(self)) {
                ESP_LOGI(TAG, "feed %u relocates itself: %s -> %s", num, f.url, self);
                snprintf(f.url, sizeof(f.url), "%s", self);
                rep->moved = true;
            } else {
                ESP_LOGW(TAG, "feed %u offers an unusable 'self' (%s) - staying put",
                         num, self);
            }
        }

        // Where reports go. Recorded from either kind of feed, so a page can
        // show what the publisher asked for; whether anything is ever SENT is
        // decided in exactly one place, feedsync_telemetry_target().
        const cJSON *tl = cJSON_GetObjectItem(fo, "telemetry");
        if (cJSON_IsObject(tl)) {
            const char *turl = json_str(tl, "url");
            if (turl && url_ok(turl))
                snprintf(f.telemetry_url, sizeof(f.telemetry_url), "%s", turl);
            else if (turl)
                ESP_LOGW(TAG, "feed %u gave an unusable telemetry url - ignored", num);

            const char *tdf = json_str(tl, "default");
            if (tdf) f.telemetry_pref = (strcmp(tdf, "on") == 0)  ? FEED_TLM_ON
                                      : (strcmp(tdf, "off") == 0) ? FEED_TLM_OFF
                                                                  : FEED_TLM_UNSET;
        } else if (cJSON_IsNull(cJSON_GetObjectItem(fo, "telemetry"))) {
            // Explicitly null, which is a publisher saying "stop": distinct
            // from absent, which per this project's recurring rule means leave
            // alone. Without the distinction there would be no way to withdraw
            // an endpoint short of unsubscribing the feed.
            f.telemetry_url[0] = '\0';
            f.telemetry_pref   = FEED_TLM_UNSET;
        }
    }

    // packs[] is post-v2 BY DECISION, not by omission: v2-plan 1.3 keeps one
    // pack source on purpose, and the thing that would make a second one safe -
    // publisher identity keyed on a publishing key rather than on a name or a
    // URL - is ROADMAP #61. Logged rather than silently skipped, so a publisher
    // who wrote one finds out it did nothing.
    if (cJSON_IsArray(cJSON_GetObjectItem(root, "packs"))) {
        rep->packs_ignored = true;
        ESP_LOGW(TAG, "feed %u recommends packs; this build installs from one "
                      "pack source only (v2-plan 1.3) - ignored", num);
    }

    const cJSON *occ = cJSON_GetObjectItem(root, "occasions");
    if (cJSON_IsArray(occ)) apply_occasions(occ, &f, rep);

    // people[] - the one section that is not merely gated but dropped whole.
    const cJSON *ppl = cJSON_GetObjectItem(root, "people");
    if (cJSON_IsArray(ppl) && cJSON_GetArraySize(ppl) > 0) {
        if (feed_may_manage(&f)) {
            apply_people(ppl, &f, rep);
        } else {
            rep->people_refused = true;
            ESP_LOGW(TAG, "feed %u is public and published %d people - dropped "
                          "entirely. Only a manage feed may write the household.",
                     num, cJSON_GetArraySize(ppl));
        }
    }

    cJSON_Delete(root);

    if (ctx.etag[0]) snprintf(f.etag, sizeof(f.etag), "%s", ctx.etag);

    // CLAIM THE VERSION ONLY ON A CLEAN RUN, exactly as assets.c claims a pack
    // version only once every file has landed. A run that could not place
    // something must not short-circuit next time: the occasions that did not
    // fit would then arrive only if the publisher edited the document again,
    // which they have no way of knowing they need to do.
    if (ver[0] && rep->occ_nofit == 0)
        snprintf(f.version, sizeof(f.version), "%s", ver);

    // ONE write of the subscription record, at the end, of the record whose
    // number the CALLER passed in - see the `self` note above.
    if (!feeds_set(&f))
        ESP_LOGW(TAG, "feed %u applied but its record did not save", num);

    ESP_LOGI(TAG, "feed %u ('%s', %s): %d new, %d kept, %d retired, %d no-fit, "
                  "%d malformed; people %d new, %d updated",
             num, f.id, feed_kind_name(&f), rep->occ_new, rep->occ_kept,
             rep->occ_gone, rep->occ_nofit, rep->occ_bad, rep->ppl_new, rep->ppl_kept);

    return done(rep, FSYNC_APPLIED, NULL);
}

int feedsync_refresh_all(bool force)
{
    int applied = 0;
    int n = feeds_count();
    for (int i = 0; i < n; i++) {
        feed_t f;
        if (!feeds_at(i, &f)) continue;
        if (!f.enabled) continue;
        if (feedsync_refresh(f.num, force, NULL) == FSYNC_APPLIED) applied++;
    }
    return applied;
}

// --- telemetry (D8) ---------------------------------------------------------

bool feedsync_telemetry_target(char *url, size_t sz, uint8_t *feed_num)
{
    if (url && sz) url[0] = '\0';
    if (feed_num) *feed_num = 0;

    // Off means the numbers stop existing, not merely stop being sent -
    // tlm_set_enabled(false) already clears them. This is the other half:
    // while the switch is off there is no destination, so no path in this
    // module can find one to hand to post_json().
    if (!tlm_enabled()) return false;

    int n = feeds_count();
    for (int i = 0; i < n; i++) {
        feed_t f;
        if (!feeds_at(i, &f)) continue;
        if (!f.enabled) continue;              // the feed's switch IS telemetry's
        if (!f.telemetry_url[0]) continue;     // this feed asks for nothing

        // ONLY A FEED THE HOUSEHOLD SAID YES TO RECEIVES REPORTS. Until 2.0.5
        // that meant a manage feed and nothing else; now it is its own answer,
        // held in the record and set only from the page or the console, so a
        // dates-only calendar can receive check-ins without being handed the
        // household. A feed nobody has answered for keeps the old rule - see
        // feed_sends_checkins(). A document still cannot say yes for itself:
        // its telemetry url is a request, this is the permission.
        if (!feed_sends_checkins(&f)) {
            ESP_LOGD(TAG, "feed %u: check-ins not allowed; its telemetry url is not used", f.num);
            continue;
        }

        // FIRST SUBSCRIBED WINS, the same tiebreak the shadow rule uses. It
        // also disposes of 5.5's scoping rule - "a publisher receives counts
        // for what that publisher published, never another publisher's" -
        // trivially rather than by filtering, because there is never a second
        // recipient. Per-publisher scoping of the payload itself is not built,
        // and a second manage feed gets nothing rather than getting somebody
        // else's theme counts.
        if (url && sz) snprintf(url, sz, "%s", f.telemetry_url);
        if (feed_num) *feed_num = f.num;
        return true;
    }
    return false;
}

// POST, with no event handler: the response body is not read, because nothing
// the receiver could say would change what the device does next. The STATUS is
// the whole protocol.
static int post_json(const char *url, const char *body)
{
    esp_http_client_config_t cfg = {
        .url               = url,
        .method            = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = 10000,
        .buffer_size       = 1024,
        .buffer_size_tx    = 1024,
    };
    esp_http_client_handle_t cl = esp_http_client_init(&cfg);
    if (!cl) return -1;

    esp_http_client_set_header(cl, "Content-Type", "application/json");
    esp_http_client_set_header(cl, "User-Agent", "MagicMaker/" FW_VERSION);
    esp_http_client_set_post_field(cl, body, (int)strlen(body));

    esp_err_t r = esp_http_client_perform(cl);
    int code = (r == ESP_OK) ? esp_http_client_get_status_code(cl) : -1;
    if (r != ESP_OK) ESP_LOGW(TAG, "POST failed: %s", esp_err_to_name(r));
    esp_http_client_cleanup(cl);
    return code;
}

int feedsync_report_telemetry(void)
{
    char    url[FEED_URL_LEN];
    uint8_t num = 0;
    if (!feedsync_telemetry_target(url, sizeof(url), &num)) return 0;

    char *body = malloc(TLM_BODY_MAX);
    if (!body) return -1;
    int n = tlm_payload(body, TLM_BODY_MAX);
    if (n <= 0) { free(body); return -1; }

    int code = post_json(url, body);
    free(body);

    s_last_at   = (uint32_t)time(NULL);
    s_last_code = code;
    s_last_feed = num;

    // THE ONLY CALL TO tlm_note_reported() IN THIS FILE, behind the only
    // comparison that could reach it.
    //
    // The receiver answers 429 with no write once a device passes its daily
    // cap - deliberately not a 200 - because tlm_note_reported() clears
    // taps_since and every per-theme play count. A 200 for a report that was
    // never stored would delete numbers that then exist nowhere. Throttled has
    // to mean delayed, never dropped, and the same argument covers a 500, a
    // redirect and a connection that died mid-POST: anything that is not a
    // stored 200 leaves the counters exactly where they were, to go out on the
    // next attempt.
    if (code == 200) {
        tlm_note_reported();
        ESP_LOGI(TAG, "reported to feed %u", num);
    } else if (code == 429) {
        ESP_LOGI(TAG, "feed %u is over its daily cap - counters held for next time",
                 num);
    } else {
        ESP_LOGW(TAG, "report to feed %u got HTTP %d - counters held", num, code);
    }
    return code;
}

// --- the one call the main loop makes ---------------------------------------

void feedsync_tick(const char *why)
{
    int64_t now = esp_timer_get_time();

    if (now >= s_next_refresh_us) {
        int n = feeds_count();
        if (n > 0) {
            // Armed only when there was something to fetch. A device with no
            // subscription that gets one a minute later should not then sit out
            // the rate limit for something it never did.
            s_next_refresh_us = now + REFRESH_GAP_US;
            ESP_LOGI(TAG, "%s feed check: %d subscribed", why ? why : "periodic", n);
            feedsync_refresh_all(false);
        }
    }

    // AFTER the refresh, always. The endpoint is a property of a subscription,
    // so a device on its first boot has nowhere to post until it has read a
    // document - and a report attempted first would find no target, arm the
    // 24 h timer anyway, and stay silent for a day for no reason at all.
    feedsync_report_if_due();
}

void feedsync_report_if_due(void)
{
    int64_t now = esp_timer_get_time();
    if (now >= s_next_report_us) {
        int code = feedsync_report_telemetry();
        if (code == 0) {
            // Nothing to do: switched off, or no feed the household allowed
            // has published an endpoint. Not a failure and not an attempt, so
            // the timer stays where it is - the check costs a few NVS reads
            // and no network, and arming a day's wait for something that never
            // happened would mean allowing a feed today and reporting tomorrow.
        } else {
            s_next_report_us = now + REPORT_GAP_US;
            if (code != 200)
                ESP_LOGD(TAG, "telemetry deferred to the next cycle (HTTP %d)", code);
        }
    }
}

fsync_t feedsync_reset(uint8_t num, fsync_report_t *rep)
{
    // The feed's own switch is a household choice too, and "I turned it off by
    // accident" is the case this exists for - so a reset switches it back on.
    feed_t f;
    if (feeds_get(num, &f) && !f.enabled) {
        f.enabled = true;
        feeds_set(&f);
        ESP_LOGW(TAG, "feed %u: switched back on by a reset", num);
    }
    // Fetch-then-apply, never clear-then-fetch: if the publisher cannot be
    // reached, nothing on the device has been touched yet and the household
    // keeps everything it had, accidents included.
    s_reset = true;
    fsync_t r = feedsync_refresh(num, true, rep);
    s_reset = false;
    ESP_LOGW(TAG, "feed %u reset to the document's defaults: %s", num, feedsync_result_name(r));
    return r;
}
