#include "store.h"
#include "config.h"   // PERSON_ID_LEN
#include <stdio.h>
#include <string.h>
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"

static const char *TAG = "store";
#define NS "tags"      // NVS namespace

// One enrolled tag: WHICH SOUND, by id, and which animation to run.
//
// The id ("chime", or "chime-2" to pin one variant) rather than a path, because
// a path nails the band to a file. Themes need to move files - a Halloween pack
// wants to own `chime` and make it a creaking door - and with a stored path
// every band would silently un-assign the moment one did.
//
// Resolution is the same search path the countdown uses: the active theme
// first, the core bank underneath. So a card assigned `chime` follows the
// season, and one assigned `startours` always plays Star Tours because nothing
// else answers to that name. Themed cards and floating cards fall out of the
// naming, with no flag to store.
//
// ---------------------------------------------------------------------------
// APPEND ONLY from here on. Never reorder a field, never resize one.
// ---------------------------------------------------------------------------
// The one exception was spending this change: with no device yet out of reach,
// dropping the old 48-byte path cost nothing. Once one ships, a change that
// makes a record unreadable doesn't throw an error - it un-enrols every band in
// the house, quietly, and the owner finds their cards playing the wrong sounds
// one morning. Growing the struct stays safe because entry_load() tolerates a
// length mismatch both ways; reordering never will, since the bytes would land
// in the wrong fields and be accepted.
typedef struct {
    char    sound_id[32];   // "" = the RANDOM action
    uint8_t anim;

    // --- appended when the key became a number rather than the UID hex.
    // The record now has to carry the UID, because the key no longer does. A
    // record read from before this field existed comes back with uid_len 0,
    // which store_init() spots and repairs from the old key while migrating it.
    uint8_t uid[UID_LEN_MAX];
    uint8_t uid_len;

    // --- appended when the action became typed. Zero is CARD_INFER, which
    // is precisely what every record written before this field meant: empty
    // id = random, anything else = a clip. So an old record needs no
    // migration and cannot change behaviour by being read here.
    uint8_t kind;
} entry_t;

// "/spiffs/chime-2.wav" -> "chime-2". Directory and extension only; the "-N" is
// KEPT, because that is how a band pins one variant.
//
// Local rather than sounds.c's base_id(), which strips the suffix - right for
// matching a variant back to its group's animation, wrong for storage, where
// dropping it would silently widen a pinned card to the whole pool.
static void path_to_id(const char *path, char *out, size_t sz)
{
    if (!path || !path[0]) { out[0] = '\0'; return; }
    const char *s = strrchr(path, '/');
    s = s ? s + 1 : path;
    size_t n = strlen(s);
    const char *dot = strrchr(s, '.');
    if (dot && dot > s) n = (size_t)(dot - s);
    if (n >= sz) n = sz - 1;
    memcpy(out, s, n);
    out[n] = '\0';
}

// Read a record without insisting it is exactly the size this firmware expects.
//
// The plain nvs_get_blob(&e, sizeof(e)) it replaces returns INVALID_LENGTH on
// any mismatch, and the caller then reports "not enrolled". Both directions
// happen for real:
//   - shorter, because an older firmware wrote a smaller struct;
//   - longer, because a NEWER one wrote a bigger struct and then OTA rollback
//     put this build back in charge.
// The second is the nasty one: it means a failed update can cost the owner
// their enrolments even though nothing was wrong with the data.
//
// Reading with a generous buffer succeeds either way (NVS only complains when
// the buffer is too small) and reports what was actually there. Copy the
// overlap, leave anything this build doesn't have on disk at its zero default.
#define ENTRY_READ_MAX 128           // headroom for records future builds write

// The pre-1.3 record: { char sound[48]; uint8_t anim; } = 49 bytes, holding a
// literal path. Distinguishable from the current 33-byte record by SIZE alone,
// which is what makes the conversion certain rather than a guess.
#define LEGACY_PATH_LEN  48
#define LEGACY_SIZE      (LEGACY_PATH_LEN + 1)

// entry_load() discriminates the pre-1.3 record BY SIZE - `sz >= LEGACY_SIZE`.
// So the moment entry_t grows to 49 bytes, every NEW record is read as a legacy
// PATH and converted to garbage: silently, on someone else's device, with the
// band pointing at a sound that never existed. There is 15 bytes of headroom
// today and nothing announced when it ran out. Now something does.
_Static_assert(sizeof(entry_t) < LEGACY_SIZE,
               "entry_t has grown into the legacy-record size check - see entry_load()");

static bool entry_load(nvs_handle_t h, const char *key, entry_t *out)
{
    memset(out, 0, sizeof(*out));

    uint8_t buf[ENTRY_READ_MAX];
    size_t  sz = sizeof(buf);
    if (nvs_get_blob(h, key, buf, &sz) != ESP_OK || sz == 0) return false;

    if (sz >= LEGACY_SIZE) {
        // Old shape: a literal path where the id now lives. Convert on read, so
        // nobody has to re-tap twelve cards. Transitional - delete once the last
        // device that could be holding one has been reflashed.
        char path[LEGACY_PATH_LEN + 1];
        memcpy(path, buf, LEGACY_PATH_LEN);
        path[LEGACY_PATH_LEN] = '\0';
        path_to_id(path, out->sound_id, sizeof(out->sound_id));
        out->anim = buf[LEGACY_PATH_LEN];
        ESP_LOGI(TAG, "migrated %s: '%s' -> id '%s'", key, path, out->sound_id);
        return true;
    }

    memcpy(out, buf, (sz < sizeof(*out)) ? sz : sizeof(*out));
    out->sound_id[sizeof(out->sound_id) - 1] = '\0';   // a stored string is input, not a promise
    return true;
}

// A UID as its hex string - the card's identity everywhere OUTSIDE this file:
// the CLI prints it, the web API takes it, bands.json holds it. One encoding,
// so the thing you read in a log is the thing you can paste into a command.
//
// It is no longer the storage key. See the card-number section below.
//
// A short or absent UID spells "btn", matching countdown.c: the button is a
// real tap source and needs a record like any other, but it has no UID and must
// not collide with a card that happens to read short.
void uid_hex(const uint8_t *uid, uint8_t len, char *out, size_t sz)
{
    static const char *hx = "0123456789ABCDEF";
    if (!uid || len < 4 || sz < 4) { snprintf(out, sz, "btn"); return; }
    if (len > UID_LEN_MAX) len = UID_LEN_MAX;
    if ((size_t)(len * 2 + 1) > sz) len = (uint8_t)((sz - 1) / 2);

    for (int i = 0; i < len; i++) {
        out[i * 2]     = hx[uid[i] >> 4];
        out[i * 2 + 1] = hx[uid[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

// See store.h. Single-size UIDs only: a 7-byte id has no such marker, and the
// 0x88 that appears there is the cascade tag, which rc522.c has already
// stripped by the time anything gets a UID from it.
bool uid_is_random(const uint8_t *uid, uint8_t len)
{
    return uid && len == 4 && uid[0] == 0x08;
}

// The one place the "empty means random" rule lives. Every reader of a card
// goes through here, so an untyped record and a typed one are indistinguishable
// downstream - which is what lets the migration be no migration at all.
card_kind_t card_kind_of(uint8_t kind, const char *id)
{
    if (kind != CARD_INFER) return (card_kind_t)kind;
    return (id && id[0]) ? CARD_CLIP : CARD_RANDOM;
}

// ---------------------------------------------------------------------------
// Card numbers
//
// A card's NVS key is a device-local NUMBER, not its UID hex.
//
// Keying on the hex was the obvious thing, and it ran out of room rather than
// out of correctness: NVS keys hold fifteen characters, a 7-byte UID spells
// fourteen of them, and "p" in front made exactly fifteen with nothing left. The
// per-card facts still to come - a typed action, address rotation, a tap log -
// each want their own prefixed key, and there was no prefix budget to give them.
// The ceiling was reached by the SECOND per-card fact, which is a bad sign for a
// scheme meant to hold several more.
//
// So a card gets a number, allocated monotonically and never reused, exactly
// like a pack (media.h). "c7" and "pc7" leave eight characters spare, and the
// UID width stops being a storage question at all.
//
// THE NUMBER IS DEVICE-LOCAL AND MUST NEVER LEAVE. Not in an export, not in the
// API, not on a screen - same rule as a pack number, for the same reason: it
// means nothing on another device, and two readers will disagree about it. The
// UID hex remains the card's identity everywhere outside this file, and
// store_list() still hands out hex.
//
// The cost is that a tap arrives with a UID and needs a number, which is a
// search. It happens once at boot, into a RAM index; a tap is then a memcmp
// across a few dozen entries and one keyed read.
// ---------------------------------------------------------------------------
#define CARD_MAX      64        // index capacity; a household is a dozen or two
#define CARD_KEY_MAX  10        // "pc65535" + terminator, with room to spare
#define CARD_BUTTON   0         // reserved: the button, which has no UID

_Static_assert(CARD_KEY_MAX <= 16, "card key must fit NVS's 15-character limit");

typedef struct {
    uint8_t  uid[UID_LEN_MAX];
    uint8_t  len;
    uint16_t n;
} cardref_t;

static cardref_t s_index[CARD_MAX];
static int       s_ncards   = 0;
// Hex-keyed records store_init() found and deliberately did not touch. Cleared
// by store_migrate_legacy(); surfaced by store_legacy_pending() so `status` can
// say a device is mid-migration rather than leaving it to be inferred.
static int       s_legacy_pending = 0;
static uint16_t  s_next_num = 1;        // 0 is the button

// "c7" for the enrollment, "pc7" for who it is for.
static void card_key(uint16_t n, const char *prefix, char *out, size_t sz)
{
    snprintf(out, sz, "%sc%u", prefix ? prefix : "", (unsigned)n);
}

static int idx_find(const uint8_t *uid, uint8_t len)
{
    for (int i = 0; i < s_ncards; i++)
        if (s_index[i].len == len && memcmp(s_index[i].uid, uid, len) == 0) return i;
    return -1;
}

static void idx_add(const uint8_t *uid, uint8_t len, uint16_t n)
{
    if (s_ncards >= CARD_MAX) return;
    memcpy(s_index[s_ncards].uid, uid, len);
    s_index[s_ncards].len = len;
    s_index[s_ncards].n   = n;
    s_ncards++;
    if (n != CARD_BUTTON && n >= s_next_num) s_next_num = (uint16_t)(n + 1);
}

// UID -> card number. `create` allocates one on first sight; without it an
// unknown card resolves to nothing, which is what a read should do rather than
// littering NVS with numbers for every card that ever passed the reader.
static bool card_num(const uint8_t *uid, uint8_t len, bool create, uint16_t *out)
{
    if (!uid || len < 4) { *out = CARD_BUTTON; return true; }   // the button
    if (len > UID_LEN_MAX) len = UID_LEN_MAX;

    int i = idx_find(uid, len);
    if (i >= 0) { *out = s_index[i].n; return true; }
    if (!create || s_ncards >= CARD_MAX) return false;

    *out = s_next_num;
    idx_add(uid, len, s_next_num);
    return true;
}

// Read one record and put it in the index. Shared by the boot scan and the
// migration, so "what counts as a usable record" is decided once.
static bool index_record(nvs_handle_t h, const char *key, uint16_t n, entry_t *out)
{
    if (!entry_load(h, key, out)) return false;
    if (out->uid_len == 0 || out->uid_len > UID_LEN_MAX) return false;
    idx_add(out->uid, out->uid_len, n);
    return true;
}

// A key this build wrote: "c" followed by digits. Anything else in the
// namespace is either a person key or something an older build left.
static bool key_is_card(const char *k, uint16_t *n)
{
    if (k[0] != 'c' || !k[1]) return false;
    unsigned v = 0;
    for (const char *p = k + 1; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + (unsigned)(*p - '0');
        if (v > 65535) return false;
    }
    *n = (uint16_t)v;
    return true;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// A key an older build wrote for a card: "btn" (the button, no UID), or a UID
// spelled as 8 or 14 hex characters. Writes the UID the key spells. Anything
// else in the namespace is NOT a v1 record, whatever it is, and must be neither
// counted as one nor touched: counting it is how a key nobody could convert was
// reported as "migrated" on every boot, forever.
static bool legacy_key_uid(const char *k, uint8_t *uid, uint8_t *len)
{
    if (strcmp(k, "btn") == 0) { *len = 0; return true; }
    size_t n = strlen(k);
    if (n != 8 && n != UID_LEN_MAX * 2) return false;
    for (size_t i = 0; i < n / 2; i++) {
        int hi = hex_nibble(k[i * 2]), lo = hex_nibble(k[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        uid[i] = (uint8_t)(hi << 4 | lo);
    }
    *len = (uint8_t)(n / 2);
    return true;
}

// Convert one hex-keyed record from before numbering. The UID comes from the
// KEY, because that is the only place it was ever written down. True only when
// the record was rewritten under its number and the old key dropped.
static bool migrate_one(const char *oldkey)
{
    uint8_t uid[UID_LEN_MAX], len = 0;
    if (!legacy_key_uid(oldkey, uid, &len)) return false;

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;

    entry_t e;
    if (!entry_load(h, oldkey, &e)) {
        nvs_close(h);
        ESP_LOGW(TAG, "legacy record %s did not load - left in place", oldkey);
        return false;
    }

    uint16_t num;
    if (card_num(uid, len, false, &num)) {
        // Re-enrolled while the image was still unconfirmed: the numbered record
        // is the newer truth. Drop the v1 copy rather than overwrite it.
        nvs_erase_key(h, oldkey);
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "legacy record %s superseded by a newer enrolment - dropped", oldkey);
        return true;
    }
    if (!card_num(uid, len, true, &num)) {
        nvs_close(h);
        ESP_LOGW(TAG, "legacy record %s: no card number free - left in place", oldkey);
        return false;
    }

    memset(e.uid, 0, sizeof(e.uid));
    if (len) memcpy(e.uid, uid, len);
    e.uid_len = len;

    char key[CARD_KEY_MAX];
    card_key(num, "", key, sizeof(key));
    if (nvs_set_blob(h, key, &e, sizeof(e)) != ESP_OK) {
        nvs_close(h);
        ESP_LOGW(TAG, "legacy record %s: write to %s failed - left in place", oldkey, key);
        return false;
    }

    // Carry the person across before dropping the old keys, or a card silently
    // stops naming anybody the first time it is tapped after an update.
    char oldp[1 + UID_HEX_MAX];
    snprintf(oldp, sizeof(oldp), "p%s", oldkey);
    char who[PERSON_ID_LEN];
    size_t need = sizeof(who);
    if (nvs_get_str(h, oldp, who, &need) == ESP_OK && who[0]) {
        char pkey[CARD_KEY_MAX];
        card_key(num, "p", pkey, sizeof(pkey));
        nvs_set_str(h, pkey, who);
    }
    nvs_erase_key(h, oldp);
    nvs_erase_key(h, oldkey);
    nvs_commit(h);
    nvs_close(h);

    ESP_LOGI(TAG, "migrated card %s -> %s", oldkey, key);
    return true;
}

void store_init(void)
{
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erase; reinitialising");
        nvs_flash_erase();
        nvs_flash_init();
    }

    s_ncards   = 0;
    s_next_num = 1;

    // Pass one: index the numbered records, and note anything still hex-keyed.
    // The old keys are collected rather than migrated in place, because writing
    // to a namespace while iterating it is not something to find out about on
    // somebody else's device.
    char   legacy[CARD_MAX][NVS_KEY_NAME_MAX_SIZE];
    int    nlegacy = 0;

    nvs_iterator_t it = NULL;
    esp_err_t r = nvs_entry_find("nvs", NS, NVS_TYPE_BLOB, &it);
    nvs_handle_t h;
    bool open = (nvs_open(NS, NVS_READONLY, &h) == ESP_OK);
    while (r == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);

        uint16_t num;
        uint8_t  luid[UID_LEN_MAX], llen;
        if (key_is_card(info.key, &num)) {
            entry_t rec;
            if (open) index_record(h, info.key, num, &rec);
        } else if (legacy_key_uid(info.key, luid, &llen)) {
            if (nlegacy < CARD_MAX)
                snprintf(legacy[nlegacy++], NVS_KEY_NAME_MAX_SIZE, "%s", info.key);
        } else {
            // Named once per boot and otherwise ignored: not ours to convert,
            // and not ours to delete either.
            ESP_LOGW(TAG, "key '%s' is neither a card nor a v1 record - left alone", info.key);
        }
        r = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    if (open) nvs_close(h);

    // NOTHING IS WRITTEN HERE, and that is the whole point of the split.
    //
    // This used to migrate the hex-keyed records right here, 82 lines before
    // ota_mark_valid() confirms the image. The bootloader rolls the APP back;
    // nothing rolls the DATA back. So a v2 image that panicked anywhere in that
    // window left a v1 app looking at a namespace whose only record of a card -
    // eight hex characters, written nowhere else - had already been erased.
    // Every enrolled band, gone, recoverable only over a cable the household
    // does not have.
    //
    // The migration itself was correct, well tested and proven. It ran 82 lines
    // too early. store_migrate_legacy() now runs it after the confirmation.
    s_legacy_pending = nlegacy;

    // The count reads LOW while records are still hex-keyed, and the line says
    // so rather than claiming a migration that has not happened yet. A summary
    // that overstated what was done is how this went unnoticed for so long.
    ESP_LOGI(TAG, "%d card(s) indexed, next number %u%s",
             s_ncards, (unsigned)s_next_num,
             nlegacy ? ", legacy records held until the image is confirmed" : "");
}

// Convert the hex-keyed records, AFTER ota_mark_valid(). See the note above.
//
// IDEMPOTENT BY CONSTRUCTION: it re-scans rather than trusting anything
// store_init() cached, so a second call finds no hex keys and does nothing. That
// is the property the rule in upgrade-staging.md 3.4 asks for, and re-scanning
// is what makes it true rather than a comment claiming it.
//
// Safe to call when there is nothing to do, and safe to call on a device that
// never had a v1 record - both are the no-legacy path, which touches NVS once
// to look and then returns.
void store_migrate_legacy(void)
{
    char legacy[CARD_MAX][NVS_KEY_NAME_MAX_SIZE];
    int  nlegacy = 0;

    // Collected before migrating, for the same reason store_init() collects:
    // writing to a namespace while iterating it is not something to find out
    // about on somebody else's device.
    nvs_iterator_t it = NULL;
    esp_err_t r = nvs_entry_find("nvs", NS, NVS_TYPE_BLOB, &it);
    while (r == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        uint16_t num;
        uint8_t  luid[UID_LEN_MAX], llen;
        if (!key_is_card(info.key, &num) && legacy_key_uid(info.key, luid, &llen)
            && nlegacy < CARD_MAX)
            snprintf(legacy[nlegacy++], NVS_KEY_NAME_MAX_SIZE, "%s", info.key);
        r = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);

    s_legacy_pending = 0;
    if (!nlegacy) return;

    int migrated = 0;
    for (int i = 0; i < nlegacy; i++)
        if (migrate_one(legacy[i])) migrated++;

    // What is still pending is what did not convert, so `status` and the
    // selftest see a stuck record instead of a claim that it moved.
    s_legacy_pending = nlegacy - migrated;

    // migrate_one() adds each card to the live index as it goes (card_num with
    // create), so they resolve from here on without a reboot. The window in
    // which a legacy card does not resolve ends at this line.
    ESP_LOGI(TAG, "migrated %d of %d record(s) from UID keys; %d card(s) indexed, next number %u",
             migrated, nlegacy, s_ncards, (unsigned)s_next_num);
}

int store_legacy_pending(void) { return s_legacy_pending; }

bool store_lookup(const uint8_t *uid, uint8_t len,
                  uint8_t *kind, char *id, size_t id_sz, uint8_t *anim)
{
    uint16_t num;
    char key[UID_HEX_MAX > CARD_KEY_MAX ? UID_HEX_MAX : CARD_KEY_MAX];
    if (card_num(uid, len, false, &num)) {
        card_key(num, "", key, sizeof(key));
    } else if (s_legacy_pending > 0) {
        // Still hex-keyed, because the image that would convert it has not been
        // confirmed yet (ota_confirm_start, upgrade-staging.md 3.4). Read the
        // v1 record where v1 left it - READ ONLY - so a band tapped in the
        // first minutes after an update still plays its own sound.
        uid_hex(uid, len, key, sizeof(key));
    } else {
        return false;                                     // never seen this card
    }

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;

    entry_t e;
    bool ok = entry_load(h, key, &e);
    nvs_close(h);
    if (!ok) return false;

    strncpy(id, e.sound_id, id_sz - 1);
    id[id_sz - 1] = '\0';
    if (anim) *anim = e.anim;
    if (kind) *kind = (uint8_t)card_kind_of(e.kind, id);
    return true;
}

esp_err_t store_save(const uint8_t *uid, uint8_t len,
                     uint8_t kind, const char *id, uint8_t anim)
{
    nvs_handle_t h;
    esp_err_t r = nvs_open(NS, NVS_READWRITE, &h);
    if (r != ESP_OK) return r;

    uint16_t num;
    if (!card_num(uid, len, true, &num)) { nvs_close(h); return ESP_ERR_NO_MEM; }

    char key[CARD_KEY_MAX];
    card_key(num, "", key, sizeof(key));

    entry_t e;
    memset(&e, 0, sizeof(e));
    strncpy(e.sound_id, id ? id : "", sizeof(e.sound_id) - 1);
    e.anim = anim;
    // Resolved before storing, so an explicit kind is what lands on flash and
    // CARD_INFER only ever appears on records this build did not write.
    e.kind = (uint8_t)card_kind_of(kind, e.sound_id);
    if (uid && len >= 4) {
        uint8_t n = len > UID_LEN_MAX ? UID_LEN_MAX : len;
        memcpy(e.uid, uid, n);
        e.uid_len = n;
    }

    r = nvs_set_blob(h, key, &e, sizeof(e));
    if (r == ESP_OK) r = nvs_commit(h);
    nvs_close(h);
    if (r == ESP_OK) {
        char hx[UID_HEX_MAX]; uid_hex(uid, len, hx, sizeof(hx));
        ESP_LOGI(TAG, "Saved %s (%s) -> kind %u id '%s' (anim %u)",
                 hx, key, e.kind, e.sound_id, anim);
    }
    return r;
}

// --- who a card is for ------------------------------------------------------
// Its own key, "p" + the UID hex, so it can be set without rewriting the
// enrollment and read without decoding a blob. See store.h for why it is not a
// field on entry_t - the short version is that entry_t has 15 bytes of headroom
// and a person id needs 16, against a size check that fails by corrupting data
// rather than by erroring.
//
// "pc7": the person prefix on the card's number. This used to be "p" + the
// UID hex, which was fifteen characters for a 7-byte card - the NVS limit
// exactly, with no room for a third per-card fact. That ceiling is what the
// numbering above is for.

bool store_get_person(const uint8_t *uid, uint8_t len, char *out, size_t sz)
{
    if (!out || sz == 0) return false;
    out[0] = '\0';

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;

    uint16_t num;
    if (!card_num(uid, len, false, &num)) { nvs_close(h); return false; }

    char key[CARD_KEY_MAX];
    card_key(num, "p", key, sizeof(key));

    size_t need = sz;
    esp_err_t r = nvs_get_str(h, key, out, &need);
    nvs_close(h);
    if (r != ESP_OK) { out[0] = '\0'; return false; }
    return out[0] != '\0';
}

esp_err_t store_set_person(const uint8_t *uid, uint8_t len, const char *person)
{
    nvs_handle_t h;
    esp_err_t r = nvs_open(NS, NVS_READWRITE, &h);
    if (r != ESP_OK) return r;

    uint16_t num;
    if (!card_num(uid, len, true, &num)) { nvs_close(h); return ESP_ERR_NO_MEM; }

    char key[CARD_KEY_MAX];
    card_key(num, "p", key, sizeof(key));

    // Empty means "this card names nobody", which is a real state and not an
    // error - so it erases the key rather than storing "". A missing key and a
    // stored empty string would then both have to be handled everywhere.
    if (!person || !person[0]) {
        r = nvs_erase_key(h, key);
        if (r == ESP_ERR_NVS_NOT_FOUND) r = ESP_OK;   // already nobody's
    } else {
        char v[PERSON_ID_LEN];
        snprintf(v, sizeof(v), "%s", person);
        r = nvs_set_str(h, key, v);
    }
    if (r == ESP_OK) r = nvs_commit(h);
    nvs_close(h);
    if (r == ESP_OK) {
        char hx[UID_HEX_MAX]; uid_hex(uid, len, hx, sizeof(hx));
        ESP_LOGI(TAG, "Card %s is for '%s'", hx, person ? person : "");
    }
    return r;
}

esp_err_t store_erase(const uint8_t *uid, uint8_t len)
{
    nvs_handle_t h;
    esp_err_t r = nvs_open(NS, NVS_READWRITE, &h);
    if (r != ESP_OK) return r;

    uint16_t num;
    if (!card_num(uid, len, false, &num)) { nvs_close(h); return ESP_ERR_NVS_NOT_FOUND; }

    char key[CARD_KEY_MAX], pkey[CARD_KEY_MAX];
    card_key(num, "",  key,  sizeof(key));
    card_key(num, "p", pkey, sizeof(pkey));

    r = nvs_erase_key(h, key);            // NOT_FOUND is fine - already random
    nvs_erase_key(h, pkey);               // and it names nobody now either
    if (r == ESP_OK) nvs_commit(h);
    nvs_close(h);
    if (r == ESP_OK) {
        char hx[UID_HEX_MAX]; uid_hex(uid, len, hx, sizeof(hx));
        ESP_LOGI(TAG, "Erased %s (back to random)", hx);
    }
    return r;
}

void store_list(void (*cb)(const char *uid_hex, uint8_t kind, const char *id,
                           uint8_t anim, void *ctx),
                void *ctx)
{
    nvs_iterator_t it = NULL;
    esp_err_t r = nvs_entry_find("nvs", NS, NVS_TYPE_BLOB, &it);
    while (r == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);              // info.key = "c<number>"

        // The key is the device-local number, so the UID comes out of the
        // RECORD. Callers get hex and never see a number - see the header
        // comment on why that line matters.
        uint16_t num;
        nvs_handle_t h;
        if (key_is_card(info.key, &num) && nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
            entry_t e;
            if (entry_load(h, info.key, &e) && e.uid_len) {
                char hx[UID_HEX_MAX];
                uid_hex(e.uid, e.uid_len, hx, sizeof(hx));
                cb(hx, (uint8_t)card_kind_of(e.kind, e.sound_id),
                   e.sound_id, e.anim, ctx);
            }
            nvs_close(h);
        }
        r = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);                    // safe on NULL
}

// --- simple persisted settings (separate "cfg" namespace) ------------------
uint8_t store_get_flag(const char *key, uint8_t def)
{
    nvs_handle_t h;
    if (nvs_open("cfg", NVS_READONLY, &h) != ESP_OK) return def;
    uint8_t v = def;
    nvs_get_u8(h, key, &v);        // leaves v = def if the key isn't set
    nvs_close(h);
    return v;
}

void store_set_flag(const char *key, uint8_t val)
{
    nvs_handle_t h;
    if (nvs_open("cfg", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, key, val);
    nvs_commit(h);
    nvs_close(h);
}

void store_factory_reset(void)
{
    ESP_LOGW(TAG, "Factory reset: erasing entire NVS partition");
    nvs_flash_erase();          // wipes tags + appcfg + cfg; reboot follows
}

// --- what a 1.5.0 enrollment reads back as ---------------------------------
void store_migration_selftest(int *pass, int *total)
{
    // 1.5.0 read four-byte UIDs and keyed on eight UPPERCASE hex characters.
    // This one belongs to no card that exists.
    const uint8_t uid[4] = { 0xFE, 0xFE, 0xFE, 0xFE };
    const char   *oldkey = "FEFEFEFE";

    uint16_t existing;
    if (card_num(uid, 4, false, &existing)) {
        printf("    %-30s -> SKIP (uid enrolled)\n", "v1 card migrates");
        return;
    }

    // The record exactly as 1.5.0 wrote it: 33 bytes, no UID inside it and no
    // kind byte. Both of those are what this test is about.
    struct __attribute__((packed)) { char sound_id[32]; uint8_t anim; } v1;
    memset(&v1, 0, sizeof(v1));
    snprintf(v1.sound_id, sizeof(v1.sound_id), "%s", "chime-2");
    v1.anim = 3;
    _Static_assert(sizeof(v1) == 33, "the 1.5.0 enrollment was 33 bytes");

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        printf("    %-30s -> SKIP (no nvs)\n", "v1 card migrates");
        return;
    }
    esp_err_t wr = nvs_set_blob(h, oldkey, &v1, sizeof(v1));
    if (wr == ESP_OK) wr = nvs_commit(h);
    nvs_close(h);
    if (wr != ESP_OK) {
        printf("    %-30s -> SKIP (write failed)\n", "v1 card migrates");
        return;
    }

    // The real thing, not a re-implementation of it: store_init() is what runs
    // at boot, and it is idempotent by construction (it rebuilds the index from
    // scratch every time), which is what makes calling it here safe.
    store_init();

    // THE ROLLBACK-SAFETY CHECK, and the reason this test was rewritten.
    //
    // store_init() must have written NOTHING. Everything between it and
    // ota_mark_valid() is a window in which the bootloader can still take the
    // app away, and the hex key is the only place v1 ever wrote a UID down - so
    // a migration here costs every enrolled band on a device that then rolls
    // back. The record must still be sitting there, untouched, and the count
    // must say why.
    bool still_there = false;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        size_t sz = 0;
        still_there = (nvs_get_blob(h, oldkey, NULL, &sz) == ESP_OK);
        nvs_close(h);
    }
    int pending = store_legacy_pending();

    // Only now, which at boot is after ota_mark_valid().
    store_migrate_legacy();

    // And again, because the rule asks for idempotent and a comment saying so
    // is not the same as a second call proving it.
    store_migrate_legacy();

    uint8_t kind = 0, anim = 0;
    char    id[CARD_ID_LEN] = "";
    bool    got = store_lookup(uid, 4, &kind, id, sizeof(id), &anim);

    // The old key must be GONE, not merely superseded. Two records for one card
    // is how a device ends up answering with whichever one it finds first.
    bool oldgone = true;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        size_t sz = 0;
        oldgone = (nvs_get_blob(h, oldkey, NULL, &sz) != ESP_OK);
        nvs_close(h);
    }

    struct { bool ok; const char *what; } c[] = {
        // D4. If either of these fails, an interrupted update erases the bank.
        { still_there,                  "store_init writes nothing" },
        { pending == 1,                 "and says one record is held back" },
        { got,                          "a 33-byte record still loads" },
        { got && strcmp(id, "chime-2") == 0, "the clip id survives" },
        { got && anim == 3,             "the animation survives" },
        // The UID was only ever written in the KEY. If this fails the card is
        // unreachable - enrolled, invisible, and silently random on every tap.
        { got,                          "the uid is recovered from the key" },
        // Zero here is CARD_INFER, and a non-empty id under CARD_INFER means a
        // clip - which is exactly what 1.5.0 meant by the same bytes.
        { got && kind == CARD_CLIP,     "kind 0 infers: a clip" },
        { card_kind_of(0, "") == CARD_RANDOM, "kind 0 with no id: random" },
        { oldgone,                      "the old hex key is removed" },
        // The second call above found nothing to do and did nothing, or the
        // record would have been re-migrated under a second number.
        { store_legacy_pending() == 0,  "migrating twice is migrating once" },
    };
    for (unsigned i = 0; i < sizeof(c)/sizeof(c[0]); i++, (*total)++) {
        printf("    %-30s -> %s\n", c[i].what, c[i].ok ? "ok" : "FAIL");
        if (c[i].ok) (*pass)++;
    }

    // Put the device back. The number this card was given is not handed out
    // again - numbers are never reused - but nothing indexes it after the next
    // boot either, because store_init() derives the index from what is stored.
    store_erase(uid, 4);
}
