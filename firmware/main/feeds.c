// feeds.c - see feeds.h. One NVS blob per feed, plus a monotonic counter.
#include "feeds.h"

#include <string.h>
#include <stdio.h>
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"

static const char *TAG = "feeds";

#define NS      "feed"       // one blob per feed, key "f1".."f254"
#define KEY_NXT "next"       // the counter, so a removed number is never reused

// Comfortably larger than sizeof(feed_t), for the reason occasions.c gives at
// OCC_READ_MAX: nvs_get_blob returns INVALID_LENGTH on ANY size mismatch, so a
// buffer sized to today's struct is a trap that springs the next time the
// struct grows - and the symptom (a field reading back empty) looks nothing
// like the cause.
//
// Raised from 512 when the fetcher appended `version` and `telemetry_url`,
// which took sizeof(feed_t) from ~281 to ~450. 512 was still larger, and that
// is the trap this comment describes: "larger than today's struct" is not the
// bar, "comfortably larger than the struct after the next two appends" is.
#define FEED_READ_MAX 768

// And now the comment above cannot go stale quietly. The failure it describes -
// a read buffer that grew smaller than the struct - is silent at runtime and
// looks like a field reading back empty, so it is worth a build error instead.
_Static_assert(sizeof(feed_t) * 3 / 2 < FEED_READ_MAX,
               "FEED_READ_MAX must stay comfortably larger than feed_t, not "
               "merely larger - raise it before appending another field");

// The numbers in use, ascending. Cached because feeds_count()/feeds_at() are
// called while rendering a page and an NVS iteration per row is silly; the
// records themselves are NOT cached, since they are read when a human is
// looking at a screen.
static uint8_t s_nums[FEED_MAX];
static int     s_count;
static uint8_t s_next = 1;

static void num_key(uint8_t num, char key[8])
{
    snprintf(key, 8, "f%u", (unsigned)num);
}

// Reserved numbers can never be allocated: 0 is the owner's own table and 255
// is the birthdays this device derives. Handing either out would make every
// record carrying it ambiguous.
static bool num_usable(uint8_t num)
{
    return num != FEED_NONE && num != FEED_PEOPLE;
}

static bool read_num(nvs_handle_t h, uint8_t num, feed_t *out)
{
    char key[8];
    num_key(num, key);

    uint8_t buf[FEED_READ_MAX];
    size_t  sz = sizeof(buf);
    if (nvs_get_blob(h, key, buf, &sz) != ESP_OK) return false;
    if (sz == 0) return false;
    // Larger than we understand means it was written by a later build. Read the
    // prefix we know rather than discarding the record: forgetting a
    // subscription is worse than ignoring a field we have no code for.
    if (sz > sizeof(feed_t)) sz = sizeof(feed_t);

    memset(out, 0, sizeof(*out));
    memcpy(out, buf, sz);

    // Stored strings are input, not promises - the same rule occ_read_slot
    // applies. It matters more here than it did before the fetcher: `url` and
    // `telemetry_url` are handed to esp_http_client, and a record truncated by
    // a partial write would otherwise be read as a string running off the end
    // of the struct. Cheap, and the alternative fails somewhere unrelated.
    out->id[FEED_ID_LEN - 1]                 = '\0';
    out->label[FEED_LABEL_LEN - 1]           = '\0';
    out->url[FEED_URL_LEN - 1]               = '\0';
    out->publisher[FEED_PUB_LEN - 1]         = '\0';
    out->default_theme[THEME_ID_LEN - 1]     = '\0';
    out->etag[FEED_ETAG_LEN - 1]             = '\0';
    out->version[FEED_VER_LEN - 1]           = '\0';
    out->telemetry_url[FEED_URL_LEN - 1]     = '\0';
    return out->num != 0;
}

void feeds_init(void)
{
    s_count = 0;
    s_next  = 1;

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "no feeds subscribed");
        return;
    }

    for (unsigned n = 1; n < 255 && s_count < FEED_MAX; n++) {
        feed_t f;
        if (!read_num(h, (uint8_t)n, &f)) continue;
        s_nums[s_count++] = (uint8_t)n;
        if (n >= s_next) s_next = (uint8_t)(n + 1);
    }

    // Take whichever of (highest seen + 1) and the stored counter is greater,
    // exactly as media_init does for packs. A lost counter cannot then collide
    // with a live record, and a counter that ran ahead of the records - because
    // a feed was removed - is honoured, which is what "never reused" means.
    uint8_t stored = 0;
    size_t  sz = sizeof(stored);
    if (nvs_get_blob(h, KEY_NXT, &stored, &sz) == ESP_OK && stored > s_next)
        s_next = stored;
    if (!num_usable(s_next)) s_next = 254;   // exhausted; subscribe refuses

    nvs_close(h);
    ESP_LOGI(TAG, "%d feed(s) subscribed, next number %u", s_count, (unsigned)s_next);
}

int feeds_count(void) { return s_count; }

uint8_t feeds_next_num(void) { return s_next; }

bool feeds_at(int i, feed_t *out)
{
    if (i < 0 || i >= s_count || !out) return false;
    return feeds_get(s_nums[i], out);
}

bool feeds_get(uint8_t num, feed_t *out)
{
    if (!out || !num_usable(num)) return false;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
    bool ok = read_num(h, num, out);
    nvs_close(h);
    return ok;
}

bool feeds_by_id(const char *id, feed_t *out)
{
    if (!id || !id[0] || !out) return false;
    for (int i = 0; i < s_count; i++) {
        feed_t f;
        if (feeds_get(s_nums[i], &f) && strcmp(f.id, id) == 0) {
            *out = f;
            return true;
        }
    }
    return false;
}

static bool write_rec(const feed_t *f)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;

    char key[8];
    num_key(f->num, key);
    esp_err_t rc = nvs_set_blob(h, key, f, sizeof(*f));
    if (rc == ESP_OK) rc = nvs_commit(h);
    nvs_close(h);
    return rc == ESP_OK;
}

static void remember_num(uint8_t num)
{
    for (int i = 0; i < s_count; i++) if (s_nums[i] == num) return;
    if (s_count >= FEED_MAX) return;

    int i = s_count++;
    while (i > 0 && s_nums[i - 1] > num) { s_nums[i] = s_nums[i - 1]; i--; }
    s_nums[i] = num;
}

static void forget_num(uint8_t num)
{
    for (int i = 0; i < s_count; i++) {
        if (s_nums[i] != num) continue;
        memmove(&s_nums[i], &s_nums[i + 1],
                (size_t)(s_count - i - 1) * sizeof(s_nums[0]));
        s_count--;
        return;
    }
}

// Persist the counter separately from the records, so removing the highest-
// numbered feed cannot walk the counter backwards on the next boot.
static void save_next(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, KEY_NXT, &s_next, sizeof(s_next));
    nvs_commit(h);
    nvs_close(h);
}

uint8_t feeds_subscribe(const feed_t *f)
{
    if (!f || !f->id[0]) return 0;

    // An id already subscribed KEEPS ITS NUMBER. This is the whole reason
    // lookups key on the id: re-subscribing the same feed - which re-running
    // the same setup step does - must not orphan every occasion it published.
    feed_t existing;
    if (feeds_by_id(f->id, &existing)) {
        feed_t rec = *f;
        rec.num = existing.num;
        // checked_at/etag are THIS DEVICE's answers, not the caller's. A
        // re-subscribe that zeroed them would force a full refetch of a feed
        // nothing has changed about.
        //
        // `version` and the telemetry endpoint belong to the same group and
        // were missed when they were added, which cost a full re-apply of an
        // unchanged calendar every time somebody re-ran `feeds add`. They are
        // not fields a caller HAS - they only exist because a fetch happened -
        // so a caller supplying zero is a caller saying nothing, not a caller
        // saying "clear it". Absent means leave alone: the third time this
        // project has had to write that sentence.
        if (rec.checked_at == 0) {
            rec.checked_at = existing.checked_at;
            memcpy(rec.etag,    existing.etag,    sizeof(rec.etag));
            memcpy(rec.version, existing.version, sizeof(rec.version));
            memcpy(rec.telemetry_url, existing.telemetry_url,
                   sizeof(rec.telemetry_url));
            rec.telemetry_pref = existing.telemetry_pref;
        }
        // The check-ins answer is the household's, and a caller that did not
        // give one (the console's `feeds add`) is not taking it back.
        if (rec.checkins == FEED_CHK_UNSET) rec.checkins = existing.checkins;
        return write_rec(&rec) ? rec.num : 0;
    }

    if (s_count >= FEED_MAX) {
        ESP_LOGW(TAG, "cannot subscribe '%s': %d feeds is the limit", f->id, FEED_MAX);
        return 0;
    }
    if (!num_usable(s_next)) {
        ESP_LOGW(TAG, "cannot subscribe '%s': feed numbers exhausted", f->id);
        return 0;
    }

    feed_t rec = *f;
    rec.num = s_next;
    if (!write_rec(&rec)) return 0;

    s_next++;
    if (!num_usable(s_next)) s_next = 254;
    save_next();
    remember_num(rec.num);

    ESP_LOGI(TAG, "subscribed '%s' as feed %u (%s)", rec.id, (unsigned)rec.num,
             feed_kind_name(&rec));
    return rec.num;
}

bool feed_may_manage(const feed_t *f)
{
    // Deliberately not "anything that is not public". An unknown kind read back
    // from a record a later build wrote must fall to the SMALLER permission,
    // not the larger one - the safe reading of a byte nobody here understands
    // is "I do not know that this may manage the device".
    return f && f->kind == FEED_KIND_MANAGE;
}

bool feed_sends_checkins(const feed_t *f)
{
    if (!f) return false;
    if (f->checkins == FEED_CHK_ON)  return true;
    if (f->checkins == FEED_CHK_OFF) return false;
    // Never answered (or a value a later build wrote): the 2.0.4 rule. An
    // unknown byte falls to what this build already did, never to "yes" for a
    // feed that was not already reporting.
    return feed_may_manage(f);
}

const char *feed_kind_name(const feed_t *f)
{
    return feed_may_manage(f) ? "manage" : "public";
}

bool feeds_set(const feed_t *f)
{
    if (!f || !num_usable(f->num)) return false;
    feed_t cur;
    if (!feeds_get(f->num, &cur)) return false;   // must already be subscribed
    return write_rec(f);
}

int feeds_unsubscribe(uint8_t num)
{
    if (!num_usable(num)) return -1;
    feed_t f;
    if (!feeds_get(num, &f)) return -1;

    // Drop this feed's occasions FIRST. If the power goes between the two, a
    // subscription whose occasions are gone is recoverable by re-subscribing;
    // occasions whose feed is gone are not - nothing left would ever refresh
    // them, and they would shadow that occasion id forever.
    int dropped = 0;
    for (int slot = OCC_USER_MAX; slot < OCC_SLOT_MAX; slot++) {
        occasion_t o;
        if (!occ_raw_sub(slot, &o)) continue;
        if (o.feed_num != num) continue;
        if (occ_sub_clear(num, o.id)) dropped++;
    }

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        char key[8];
        num_key(num, key);
        nvs_erase_key(h, key);
        nvs_commit(h);
        nvs_close(h);
    }
    forget_num(num);

    ESP_LOGI(TAG, "unsubscribed feed %u ('%s'), dropped %d occasion(s)",
             (unsigned)num, f.id, dropped);
    return dropped;
}
