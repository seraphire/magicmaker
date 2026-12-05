// ---------------------------------------------------------------------------
// address.h - what a voice calls a person.
//
// Walter can say "Joe", "Joseph", "Bud" or "Friend" and mean the same person.
// Which of those he reaches for is not a property of Joe and not a property of
// Walter - it is the JOIN of the two, which is why this is its own entity and
// not a field on either.
//
// Without it a person has exactly one name clip, and the reader says the same
// word every single time. That is fine for a week and stale by a month, and
// staleness is the specific failure this exists to prevent - not the absence of
// a name, which was #25's problem, but the sameness of it.
//
// HOUSEHOLD data: never published, never in telemetry, and the recordings it
// points at may be personal. See docs/data-model-v2.md §2 Address.
// ---------------------------------------------------------------------------
#pragma once
#include "config.h"       // PERSON_ID_LEN, THEME_ID_LEN
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define ADDR_MAX       8    // ways to address one person. Rotation, not volume,
                            // is what keeps it fresh - see addr_pick().
#define ADDR_TEXT_LEN  24   // "Joe", "Bud", "big guy"
#define ADDR_CLIP_LEN  24   // the name-bank id that actually plays

// Grammatical form. The countdown needs both and cannot substitute one for the
// other: "three days until Joe birthday" is not a sentence.
typedef enum {
    ADDR_VOCATIVE = 0,      // "Joe!"      - calling them
    ADDR_POSSESSIVE = 1,    // "Joe's"     - about them
} addr_form_t;

// Where the words came from. Not used to choose, used to explain - a household
// looking at a list of names wants to know which ones somebody recorded and
// which came out of the voice's generic bank.
typedef enum {
    ADDR_RECORDED = 0,      // somebody said it into a microphone
    ADDR_GENERIC,           // from the voice's bank of bud/champ/friend
    ADDR_SYNTH,             // generated
} addr_origin_t;

typedef struct {
    // WHICH VOICE says it. Empty means any, and in v2 it is always empty -
    // a theme has one voice (that was settled as a v3 question). The field
    // exists now because it is half the identity of an address, and adding it
    // later would mean a stored-data change against real household data.
    char    voice[THEME_ID_LEN];

    char    text[ADDR_TEXT_LEN];   // what it says, for a human reading the list
    char    clip[ADDR_CLIP_LEN];   // the name-bank id that plays. NOT the text:
                                   // "big guy" is a filename problem and
                                   // "bigguy" is not what anybody wants to read
    uint8_t form;                  // addr_form_t
    uint8_t origin;                // addr_origin_t
    uint8_t weight;                // relative likelihood, 1..255. 0 disables it
                                   // without deleting it, which is how you rest
                                   // a nickname somebody has gone off
    uint8_t _pad;
} address_t;

// Everything recorded for this person, in stored order. Returns the count.
int addr_list(const char *person, address_t *out, int max);

// Append one. Refuses a duplicate (same clip and form) rather than storing two
// that would then compete with each other for the same slot.
esp_err_t addr_add(const char *person, const address_t *a);

// Remove by index, as returned by addr_list.
esp_err_t addr_del(const char *person, int index);
esp_err_t addr_clear(const char *person);

// Choose one, by weight, PREFERRING what was not said last time.
//
// The preference is what makes a list of names worth having: pick uniformly at
// random from three and you get the same one twice in a row about a third of
// the time, which is exactly often enough to read as "it only knows one name".
//
// False when nothing is recorded for this person and form, which is the normal
// state for a household that has not set any up - and the caller must then fall
// back to the plain <person><suffix> clip, or #25's behaviour would regress.
bool addr_pick(const char *person, const char *voice, uint8_t form,
               char *clip, size_t sz);
