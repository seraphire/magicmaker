// ---------------------------------------------------------------------------
// store.h - persistent tag enrollments in NVS (survive power-off).
//
// Runtime enrollments made in program mode live here. They take priority over
// the compiled-in defaults in tags.h, so you can reassign a card on the device
// without reflashing.
// ---------------------------------------------------------------------------
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "config.h"   // UID_LEN_MAX, UID_HEX_MAX

// Init NVS. Call once at boot.
// Index the stored cards. READ-ONLY: it writes nothing, so a panic between here
// and ota_mark_valid() costs a reboot and never a record.
void store_init(void);

// Convert any records still keyed on UID hex. MUST run AFTER ota_mark_valid().
//
// The bootloader rolls the APP back and nothing rolls the DATA back, so a
// migration that runs before the image is confirmed can hand a rolled-back v1
// app a namespace whose cards it can no longer find - the hex key was the only
// place v1 ever wrote a UID down. Idempotent: it re-scans, so a second call
// finds nothing and does nothing. See upgrade-staging.md 3.4.
void store_migrate_legacy(void);

// How many hex-keyed records store_init() found and left alone. Non-zero only
// between store_init() and store_migrate_legacy(), so `status` can say a device
// is mid-migration instead of leaving a low card count to be misread.
int  store_legacy_pending(void);

// A UID as its hex string, which is the card's identity everywhere - the NVS
// key, what the CLI prints, what the web API accepts, what bands.json holds.
//
// Every entry point here takes the UID as a (bytes, len) PAIR rather than a
// fixed array, because the length is part of the identity and not a fact about
// the buffer: a 4-byte card and a 7-byte card can share leading bytes, and
// collapsing them would let one answer as the other. Anything shorter than 4
// (the button) keys as "btn".
void uid_hex(const uint8_t *uid, uint8_t len, char *out, size_t sz);

// Is this UID a RANDOM one - an id the card invents afresh on every activation,
// rather than an identity it keeps?
//
// ISO 14443-3 reserves a leading 0x08 on a single-size (4-byte) UID for exactly
// that. Phones and smartwatches doing host-card emulation always present one,
// deliberately, so their wearer cannot be tracked from tap to tap. (The 7-byte
// case has no equivalent marker: 0x88 there is the cascade tag, which is a
// different thing entirely and is stripped long before this.)
//
// It matters because every identity in this device keys on the UID. Such a card
// can never be enrolled - it arrives as a brand-new stranger each time - so a
// save against it is a record that can never match again, and a tap of it can
// never be anyone's. Naming it is the whole point: a device that silently
// treats each tap as an unknown card sends somebody hunting for a wiring fault
// that is not there. That is a real afternoon, spent on a smartwatch.
bool uid_is_random(const uint8_t *uid, uint8_t len);

// What a card DOES, as a discriminated pair rather than one overloaded string.
//
// It used to be a single `sound_id` where "" meant random and anything else
// meant a clip. That works until an id has to be able to name something other
// than a clip - and a theme id and a clip id live in different namespaces that
// are free to collide. `startours` as a clip and `startours` as a theme are two
// different intentions, and a bare string cannot tell them apart.
//
// CARD_INFER is what a record written before this field reads back as, and it
// means exactly what those records meant: empty is random, anything else is a
// clip. Nothing has to be migrated, and nothing silently changes behaviour.
typedef enum {
    CARD_INFER  = 0,   // pre-typed record: "" = random, otherwise a clip id
    CARD_RANDOM = 1,   // surprise me, from whatever the active theme offers
    CARD_CLIP   = 2,   // this exact clip id
    CARD_THEME  = 3,   // count down in THIS theme's voice, whatever is nearest
    CARD_EVENT  = 4,   // count down THIS occasion, whatever else is nearer
} card_kind_t;

// How long an action id may be. It has to hold the widest of the three things
// it can name - a clip id, a theme id, an occasion id - so it is sized to the
// existing sound_id field rather than to the smallest that fits today.
#define CARD_ID_LEN 32

// Resolve `kind` when it may be CARD_INFER, so the "empty means random" rule
// lives in one place instead of at every call site that reads a card.
card_kind_t card_kind_of(uint8_t kind, const char *id);

// Look up a UID. On hit, copies the sound ID into `sound_id` and the animation
// into *anim, and returns true. Returns false if the UID isn't enrolled.
//
// An ID, not a path: "chime", or "chime-2" to pin one variant, or "" for the
// RANDOM action. Resolved to a file at TAP time against the active theme, so a
// band follows the season rather than being nailed to whatever file existed the
// day it was enrolled.
bool store_lookup(const uint8_t *uid, uint8_t len,
                  uint8_t *kind, char *id, size_t id_sz, uint8_t *anim);

// Save (or overwrite) an enrollment for this UID. Persists immediately.
esp_err_t store_save(const uint8_t *uid, uint8_t len,
                     uint8_t kind, const char *id, uint8_t anim);

// Remove one UID's enrollment (back to random). ESP_OK, or ESP_ERR_NVS_NOT_FOUND
// if it wasn't enrolled - either way the card ends up random.
esp_err_t store_erase(const uint8_t *uid, uint8_t len);

// Enumerate every enrolled UID, calling `cb` for each with the UID as an 8-hex
// string, its stored sound ("" = the random action), and its animation id. For
// the web band-manager to list registered bands.
void store_list(void (*cb)(const char *uid_hex, uint8_t kind, const char *id,
                           uint8_t anim, void *ctx),
                void *ctx);

// Who this card is for, as a person id ("joe"), or "" for a card that names
// nobody. A utility card that just plays a sound is a perfectly good card and
// should not be made to name somebody.
//
// Stored under its own NVS key rather than as a field on the enrollment
// record, and that is not a style choice. entry_t is discriminated from the
// pre-1.3 record BY SIZE (`sz >= 49`), with a static assert holding the line -
// there are 15 bytes of headroom and a person id needs 16. Adding it inline
// would either trip the assert or land at 48 bytes, one byte from silently
// reading every new record as a legacy PATH and converting it to garbage on
// somebody else's device.
//
// A separate key also means a card can be given a person without rewriting its
// sound, and keeps "who is this for" readable without decoding a blob.
bool store_get_person(const uint8_t *uid, uint8_t len, char *out, size_t sz);
esp_err_t store_set_person(const uint8_t *uid, uint8_t len, const char *person);

// Small persisted settings (e.g. idle-light on/off). Survive power-off.
uint8_t store_get_flag(const char *key, uint8_t def);
void    store_set_flag(const char *key, uint8_t val);

// Full factory reset: erase the entire NVS partition (Wi-Fi config, enrolled
// cards, and all flags). Reboot right after - open NVS handles are stale.
void store_factory_reset(void);

// Writes a genuine 1.5.0 enrollment - a 33-byte blob under an 8-hex UID key -
// and drives the real boot-time migration over it, then removes it again.
//
// This is the one v1 record the gift actually holds ten of. The fields appended
// since (the UID, its length, and the action's kind) have to come back meaning
// what that record already meant, and the UID has to be recovered from the KEY
// because it was never written anywhere else. Reading the code cannot show that;
// running it can.
//
// Uses a UID no card has, and skips rather than touching one that is enrolled.
void store_migration_selftest(int *pass, int *total);
