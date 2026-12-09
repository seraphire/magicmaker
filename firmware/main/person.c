#include "person.h"
#include "store.h"
#include "occasions.h"
#include "address.h"
#include "namekeep.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "nvs.h"
#include "esp_log.h"

static const char *TAG = "person";

// Its own namespace, keyed by the person's slug directly.
//
// The slug is at most 15 characters (PERSON_ID_LEN includes the terminator),
// which is exactly what an NVS key holds - so there is no room for a prefix,
// and a second per-person fact could not be keyed here. That is the trap the
// card store walked into. The answer for people is a second NAMESPACE rather
// than a prefix, which keeps the slug as the key: a person's id is already the
// household's name for them, it is what a card stores, what an occasion's owner
// stores, and what a recording is called. Renumbering it would mean renaming
// files.
#define NS "ppl"

// Generous, so a record written by a later build with more fields reads back
// here as its overlap instead of being discarded. Same reasoning as
// entry_load() and rec_load().
#define PERSON_READ_MAX 192
_Static_assert(sizeof(person_t) <= PERSON_READ_MAX,
               "person_t outgrew PERSON_READ_MAX - reads would truncate silently");

static const char *REG_NAMES[] = { "none", "neutral", "masculine", "feminine" };

const char *person_reg_name(uint8_t reg)
{
    return (reg < sizeof(REG_NAMES) / sizeof(REG_NAMES[0])) ? REG_NAMES[reg] : "none";
}

uint8_t person_reg_from(const char *name)
{
    if (!name) return REG_NONE;
    for (uint8_t i = 0; i < sizeof(REG_NAMES) / sizeof(REG_NAMES[0]); i++)
        if (strcmp(name, REG_NAMES[i]) == 0) return i;
    return REG_NONE;                      // unknown reads as the quiet default
}

// A slug the device is willing to key on: non-empty, short enough, and made of
// characters that survive being a filename and an NVS key. Rejected rather than
// sanitised - silently turning "Joe Bloggs" into "joebloggs" would store
// somebody under a name they did not choose, and they would never see it.
static bool slug_ok(const char *s)
{
    if (!s || !s[0]) return false;
    size_t n = strlen(s);
    if (n >= PERSON_ID_LEN) return false;
    for (const char *p = s; *p; p++) {
        bool ok = (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-';
        if (!ok) return false;
    }
    return true;
}

// --- one-time: birthdays generated before 20 Sep 2026 keep their 21-day lead --
//
// birthday_sync() deliberately never rewrites lead_days on a regeneration, so
// every birthday this device has already generated still holds the old default
// and would go on missing its own month-to-go milestone forever. Without this
// pass the change does nothing for the people who already exist, which is most
// of the point of making it.
//
// Narrow on purpose, because 21 could be a household's real choice. Only a
// record that is MANAGED, generated from a person (FEED_PEOPLE), and still
// holding exactly 21 is moved. Anything edited to another number, or switched
// off, or re-themed, is left exactly as it is.
//
// Once ever, behind a flag: a household that sets 21 back afterwards keeps it,
// because this never runs a second time to argue with them.
#define BDAY_LEAD_MIGRATED "bday_allyear"

static void birthday_lead_migrate(void)
{
    if (store_get_flag(BDAY_LEAD_MIGRATED, 0)) return;

    int changed = 0, seen = 0;
    for (int slot = OCC_USER_MAX; slot < OCC_SLOT_MAX; slot++) {
        occasion_t o;
        if (!occ_raw_any(slot, &o))        continue;
        if (o.feed_num != FEED_PEOPLE)     continue;
        seen++;
        if (!(o.flags & OCC_F_MANAGED))    continue;
        if (o.lead_days != 21)             continue;   // edited: not ours to touch
        o.lead_days = 0;
        if (occ_sub_set(&o)) changed++;
    }

    // Marked done even when nothing matched: the question was asked, and asking
    // it again every boot is a flash read for an answer that cannot change.
    store_set_flag(BDAY_LEAD_MIGRATED, 1);
    if (seen)
        ESP_LOGI(TAG, "birthdays now count all year: %d of %d moved from a 21-day "
                      "lead to unbounded (edited leads left alone)", changed, seen);
}

void person_init(void)
{
    // NVS is the index, so there is nothing to build. The one-time pass is NOT
    // here any more: this runs before the new image is confirmed, and a write
    // made now survives a rollback the app does not (upgrade-staging.md 3.4).
    // It moved to person_migrate(), which main.c calls from on_confirmed.
}

void person_migrate(void)
{
    birthday_lead_migrate();
}

static bool person_load(nvs_handle_t h, const char *key, person_t *out)
{
    memset(out, 0, sizeof(*out));

    uint8_t buf[PERSON_READ_MAX];
    size_t  sz = sizeof(buf);
    if (nvs_get_blob(h, key, buf, &sz) != ESP_OK || sz == 0) return false;

    memcpy(out, buf, (sz < sizeof(*out)) ? sz : sizeof(*out));
    out->id[PERSON_ID_LEN - 1]       = '\0';   // stored strings are input,
    out->label[PERSON_LABEL_LEN - 1] = '\0';   // not promises
    out->aliases[PERSON_ALIAS_LEN - 1] = '\0';
    if (out->reg > REG_FEM) out->reg = REG_NONE;
    if (out->birth_month > 12) out->birth_month = 0;
    if (out->birth_day   > 31) out->birth_day   = 0;
    return true;
}

bool person_get(const char *id, person_t *out)
{
    if (!out || !slug_ok(id)) return false;

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
    bool ok = person_load(h, id, out);
    nvs_close(h);

    // The key is the truth if they ever disagree, the same rule media.c applies
    // to a pack's directory: the record is a convenience for a human reading it.
    if (ok) snprintf(out->id, sizeof(out->id), "%s", id);
    return ok;
}

// --- the birthday a person generates ---------------------------------------
// One place to change a birthday, which is the whole point: it used to be typed
// in as an occasion that happened to mention somebody, so the date and the
// person drifted apart with nothing able to notice. (That is exactly how
// people.json and household.json came to disagree about Joe's.)
//
// The occasion's id IS the person's id. It fits - both are PERSON_ID_LEN - and
// it makes the record findable without a second mapping to keep in step. The
// THEME is "birthday", so the id being a person's name does not send the
// countdown looking for a `joe` audio set.
static void birthday_sync(const person_t *p)
{
    if (!p->birth_month || !p->birth_day) {
        // No birthdate, or it was just cleared. Drop any record we generated -
        // leaving it would mean a countdown to a date nobody holds any more.
        occ_sub_clear(FEED_PEOPLE, p->id);
        return;
    }

    occasion_t o;
    int slot = occ_sub_slot(FEED_PEOPLE, p->id, false);

    if (slot < 0 || !occ_raw_sub(slot, &o)) {
        // First time: defaults the household is free to change afterwards.
        memset(&o, 0, sizeof(o));
        snprintf(o.id,    sizeof(o.id),    "%s", p->id);
        snprintf(o.theme, sizeof(o.theme), "birthday");
        // A cake, so it can be SEEN: a birthday with no emoji drew as a bare dot
        // on the month calendar and as an unmarked row on the timeline, and read
        // as missing. A default like the label - the household may change it.
        occ_icon_copy(o.icon, sizeof(o.icon), "\xF0\x9F\x8E\x82");
        // The name is bounded so "'s birthday" always survives. Truncating the
        // NAME leaves "Bartholomew…'s birthday", which still reads as a
        // birthday; letting snprintf cut the tail instead gives
        // "Bartholomew St John Smy" and loses what the occasion IS.
        snprintf(o.label, sizeof(o.label), "%.18s's birthday",
                 p->label[0] ? p->label : p->id);
        // 0 = unbounded: a birthday sits on the calendar all year, the way
        // the trip does (occasions.c occ_in_window). Ben, 18 Sep 2026: a
        // birthday should be counted down from far out and ANNOUNCED at the
        // milestones, not appear three weeks before and vanish after.
        //
        // 21 could never do that. cd_forced() fires on days 30, 7, 1 and 0, so
        // a 21-day window silently made the month-to-go milestone unreachable
        // for every birthday this device has ever generated.
        //
        // Distance is handled by the taper rather than by a cliff: cd_base()
        // gives 15% from 60 days and 5% beyond 90, so most of the year a
        // birthday is present and quiet. See the note in countdown.c about what several unbounded
        // occasions do to the odds of a tap speaking at all.
        o.lead_days = 0;
        o.flags     = OCC_F_ENABLED | OCC_F_ANNUAL | OCC_F_MANAGED;
        o.feed_num  = FEED_PEOPLE;
    }

    // A regeneration rewrites the DATE and the OWNER, and nothing else. Whoever
    // re-themed their birthday to Star Wars, renamed it, gave it a longer lead
    // or switched it off keeps all of that - which is the difference between a
    // derived record and one that gets stamped over every time somebody's
    // details are saved.
    o.year        = 0;                      // annual: the year is ignored
    o.month       = p->birth_month;
    o.day         = p->birth_day;
    o.feed_num    = FEED_PEOPLE;
    snprintf(o.owner, sizeof(o.owner), "%s", p->id);

    if (!occ_sub_set(&o))
        ESP_LOGW(TAG, "could not store %s's birthday (table full?)", p->id);
}

esp_err_t person_set(const person_t *p)
{
    if (!p || !slug_ok(p->id)) return ESP_ERR_INVALID_ARG;

    // A month with no day, or a day with no month, is half a date and would
    // generate a birthday on the first of something. Both or neither.
    person_t rec = *p;
    if (rec.birth_month == 0 || rec.birth_day == 0) {
        rec.birth_month = 0;
        rec.birth_day   = 0;
    }
    if (rec.reg > REG_FEM) rec.reg = REG_NONE;
    if (!rec.label[0]) snprintf(rec.label, sizeof(rec.label), "%s", rec.id);

    nvs_handle_t h;
    esp_err_t r = nvs_open(NS, NVS_READWRITE, &h);
    if (r != ESP_OK) return r;

    // Refuse to add a seventeenth rather than silently dropping one. The cap
    // exists so a runaway import cannot fill the partition that also holds the
    // Wi-Fi credentials.
    person_t existing;
    if (!person_load(h, rec.id, &existing) && person_count() >= PERSON_MAX) {
        nvs_close(h);
        ESP_LOGW(TAG, "person table full (%d)", PERSON_MAX);
        return ESP_ERR_NO_MEM;
    }

    r = nvs_set_blob(h, rec.id, &rec, sizeof(rec));
    if (r == ESP_OK) r = nvs_commit(h);
    nvs_close(h);
    if (r != ESP_OK) return r;

    ESP_LOGI(TAG, "person '%s' (%s) saved", rec.id, rec.label);
    birthday_sync(&rec);      // after the write, so the person exists first
    return ESP_OK;
}

esp_err_t person_del(const char *id)
{
    if (!slug_ok(id)) return ESP_ERR_INVALID_ARG;

    nvs_handle_t h;
    esp_err_t r = nvs_open(NS, NVS_READWRITE, &h);
    if (r != ESP_OK) return r;
    r = nvs_erase_key(h, id);
    if (r == ESP_OK) nvs_commit(h);
    nvs_close(h);
    if (r == ESP_ERR_NVS_NOT_FOUND) r = ESP_OK;

    // Their birthday and their names go with them. Both DO cascade, unlike the
    // cards and occasions person_refs() only reports - because neither is
    // something the household made about anything else. A generated birthday is
    // a countdown to somebody the device no longer knows, and an orphan address
    // set would be silently re-adopted by the next person to take that slug.
    if (r == ESP_OK) {
        occ_sub_clear(FEED_PEOPLE, id);
        addr_clear(id);
    }
    return r;
}

void person_list(void (*cb)(const person_t *p, void *ctx), void *ctx)
{
    nvs_iterator_t it = NULL;
    esp_err_t r = nvs_entry_find("nvs", NS, NVS_TYPE_BLOB, &it);
    while (r == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);

        nvs_handle_t h;
        if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
            person_t p;
            if (person_load(h, info.key, &p)) {
                snprintf(p.id, sizeof(p.id), "%s", info.key);
                if (cb) cb(&p, ctx);
            }
            nvs_close(h);
        }
        r = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
}

static void count_cb(const person_t *p, void *ctx) { (void)p; (*(int *)ctx)++; }

int person_count(void)
{
    int n = 0;
    person_list(count_cb, &n);
    return n;
}

// --- who still names them ---------------------------------------------------
// Deleting somebody who is still referenced is ALLOWED. A household mid-tidy-up
// is not an error state, and refusing would mean the only way to remove a
// person is to hunt down every card first - which is worse than being told.
//
// It does not cascade either, and that is the more important half: silently
// clearing the person from six cards because somebody was renamed would be a
// destructive edit nobody asked for and nothing records.
struct ref_ctx { const char *id; int cards; };

static void ref_card(const char *uid_hex, uint8_t kind, const char *aid,
                     uint8_t anim, void *ctx)
{
    (void)kind; (void)aid; (void)anim;
    struct ref_ctx *c = (struct ref_ctx *)ctx;

    uint8_t uid[UID_LEN_MAX];
    uint8_t len = 0;
    size_t  n = strlen(uid_hex);
    if (n != 8 && n != UID_LEN_MAX * 2) return;
    for (size_t i = 0; i < n / 2; i++) {
        char b[3] = { uid_hex[i * 2], uid_hex[i * 2 + 1], '\0' };
        uid[i] = (uint8_t)strtoul(b, NULL, 16);
    }
    len = (uint8_t)(n / 2);

    char who[PERSON_ID_LEN] = "";
    if (store_get_person(uid, len, who, sizeof(who)) && strcmp(who, c->id) == 0)
        c->cards++;
}

void person_refs(const char *id, int *cards, int *occasions)
{
    if (cards)     *cards = 0;
    if (occasions) *occasions = 0;
    if (!id || !id[0]) return;

    if (cards) {
        struct ref_ctx c = { .id = id, .cards = 0 };
        store_list(ref_card, &c);
        *cards = c.cards;
    }
    if (occasions) {
        // The full space, or this counts every occasion EXCEPT the one this
        // person's own birthday generated - so the People page said "0
        // occasion(s)" for four people who each had one, and the delete warning
        // would have promised nothing was left behind while a birthday was.
        for (int i = 0; i < OCC_SLOT_MAX; i++) {
            occasion_t o;
            if (occ_raw_any(i, &o) && strcmp(o.owner, id) == 0) (*occasions)++;
        }
    }
}

// --- which name clips this device keeps (namekeep.h) -------------------------
// Everything the countdown could be asked to say a name for. Rebuilt at the top
// of every pack run, so it is never older than the sync it filters.
static void nk_person(const person_t *p, void *ctx)
{
    (void)ctx;
    namekeep_add(p->id);
    namekeep_add_csv(p->aliases);

    address_t a[ADDR_MAX];
    int n = addr_list(p->id, a, ADDR_MAX);
    for (int i = 0; i < n; i++) namekeep_add(a[i].clip);
}

static void nk_card(const char *uid_hex, uint8_t kind, const char *aid,
                    uint8_t anim, void *ctx)
{
    (void)kind; (void)aid; (void)anim; (void)ctx;
    uint8_t uid[UID_LEN_MAX];
    size_t  n = strlen(uid_hex);
    if (n != 8 && n != UID_LEN_MAX * 2) return;
    for (size_t i = 0; i < n / 2; i++) {
        char b[3] = { uid_hex[i * 2], uid_hex[i * 2 + 1], '\0' };
        uid[i] = (uint8_t)strtoul(b, NULL, 16);
    }
    char who[PERSON_ID_LEN] = "";
    if (store_get_person(uid, (uint8_t)(n / 2), who, sizeof(who))) namekeep_add(who);
}

void namekeep_refresh(void)
{
    namekeep_begin();
    person_list(nk_person, NULL);
    store_list(nk_card, NULL);
    for (int i = 0; i < OCC_SLOT_MAX; i++) {
        occasion_t o;
        if (!occ_raw_any(i, &o)) continue;
        namekeep_add(o.owner);
        namekeep_add(o.group);
        char who[PERSON_ID_LEN];
        for (int k = 0; k < OCC_OWNERS_MAX; k++)
            if (occ_owner_at(&o, k, who, sizeof(who))) namekeep_add(who);
    }
    namekeep_end();
}
