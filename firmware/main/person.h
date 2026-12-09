// ---------------------------------------------------------------------------
// person.h - the household's people, as records the device actually holds.
//
// Until now nothing on the device recorded that a person EXISTS. A card stored
// the string "joe", an occasion stored the string "joe", and a file was named
// joe-2.mp3 - three unrelated stores agreeing by spelling, with no owner of the
// fact. The only way to enumerate people was to walk pak/*/name/ and infer, and
// nothing could notice when the three disagreed.
//
// That gap is why the person could only be set over a serial console, why "wire
// name search to the pack's aliases" had nothing to search, and why a birthday
// had to be typed in as an occasion that happens to mention somebody.
//
// A person is HOUSEHOLD data: it never leaves the device except in the owner's
// own backup, and it is never published. See docs/data-model-v2.md §1.
// ---------------------------------------------------------------------------
#pragma once
#include "config.h"      // PERSON_ID_LEN
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define PERSON_MAX         16   // a household, not a mailing list
#define PERSON_LABEL_LEN   32   // "Sam", free text, may not slug cleanly
#define PERSON_ALIAS_LEN   64   // "Joe,Joseph" - comma separated, see below

// Which bank of generic terms may stand in for a name: bud, champ, friend.
//
// This is deliberately NOT a gender field, and the difference is not cosmetic.
// Gender would be consulted in exactly one place - choosing which generics
// apply - so storing the register records the fact we actually use, and means
// there is no gender kept on a child in order to pick the word "champ". It also
// represents "she's fine with buddy" without contradicting itself.
//
// NONE means named or nothing, and it is 0 so an unset record is the quiet,
// safe default rather than the chatty one.
typedef enum {
    REG_NONE = 0,      // never a generic - use the name or say nothing
    REG_NEUTRAL,       // friend, pal, you
    REG_MASC,          // bud, champ, big guy
    REG_FEM,           // sweetheart, superstar
} person_reg_t;

// ---------------------------------------------------------------------------
// APPEND ONLY. Never reorder a field, never resize one. person_load() tolerates
// a length mismatch in both directions, so growing this stays safe; reordering
// never will, because the bytes land in the wrong fields and are accepted.
// ---------------------------------------------------------------------------
typedef struct {
    // Redundant with the NVS key, and kept anyway - the same rule media.c
    // follows for pack.json. A record that names itself can be listed, copied
    // or exported without its key travelling alongside it, and if the two ever
    // disagree there is something to compare.
    char    id[PERSON_ID_LEN];
    char    label[PERSON_LABEL_LEN];

    uint8_t birth_month;      // 0 = not known, which is a real answer
    uint8_t birth_day;

    // person_reg_t. NOT a separate allow_generics flag: REG_NONE already means
    // "no generics", and a second field could only ever agree with it or
    // contradict it. One fact, one place.
    uint8_t reg;
    uint8_t _pad;

    // Candidate spellings the voice might use - "Joe,Joseph". Comma separated
    // in one buffer rather than an array, because the count is small, variable,
    // and the alternative is a fixed array sized for the worst case in every
    // record. These are TEXTS, not recordings: whether a voice can actually say
    // one is a question for the name bank, and answering it here would be a
    // second copy of a fact that changes when a pack is installed.
    char    aliases[PERSON_ALIAS_LEN];
} person_t;

void person_init(void);     // safe before the image is confirmed: writes nothing

// The one-time data passes (birthdays off the old 21-day lead). Writes NVS, so
// call it only once the running image is confirmed - main.c's on_confirmed
// hook - never at boot beside person_init(). Idempotent: each pass runs once
// ever, behind its own flag.
void person_migrate(void);

// Look one up by id. False if nobody by that id is recorded.
bool person_get(const char *id, person_t *out);

// Create or replace. `p->id` must be set; it is the key.
esp_err_t person_set(const person_t *p);

// Forget somebody. Does NOT touch the cards or occasions that name them - see
// person_refs() for why that is deliberate.
esp_err_t person_del(const char *id);

// Everyone, in no particular order.
void person_list(void (*cb)(const person_t *p, void *ctx), void *ctx);
int  person_count(void);

// How many cards and occasions still name this id. Deleting somebody who is
// still referenced is allowed - a household mid-tidy-up is not an error state -
// but the caller should say so, because the references do not disappear and the
// device will go on passing that id to the countdown, which will go on looking
// for a recording of it.
void person_refs(const char *id, int *cards, int *occasions);

// The generic register as a word, for the CLI and the API.
const char *person_reg_name(uint8_t reg);
uint8_t     person_reg_from(const char *name);
