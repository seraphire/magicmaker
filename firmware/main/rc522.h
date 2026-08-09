// ---------------------------------------------------------------------------
// rc522.h - minimal MFRC522 RFID reader driver over SPI.
//
// Just enough to detect a 13.56 MHz (ISO14443A) card/MagicBand and read its
// UID - which is all we need to use a tap as a trigger. No card programming
// required; the UID is baked in at the factory.
// ---------------------------------------------------------------------------
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

// Bring up SPI + the reader (hard reset, configure, antenna on).
esp_err_t rc522_init(void);

// Poll for a card. Returns true and fills uid (>=4 bytes) + *uid_len when a
// card is present in the field; false otherwise.
bool rc522_read_uid(uint8_t *uid, uint8_t *uid_len);

// How far a poll got. rc522_read_uid() collapses all of this to a bool, which
// is exactly the information we've been missing: "no card" and "a card that
// didn't answer this particular question" look identical from outside, and
// telling them apart is the whole of issue #51.
typedef enum {
    RC522_QUIET = 0,   // the wake command got no answer at all
    RC522_WOKE  = 1,   // a card answered the wake, but anticollision failed
    RC522_BCC   = 2,   // a UID came back and its checksum didn't match (noise)
    RC522_OK    = 3,   // full, checksummed UID
} rc522_stage_t;

rc522_stage_t rc522_probe(uint8_t *uid, uint8_t *uid_len);

// Which command opens a poll.
//   false = REQA (0x26) - wakes cards in IDLE only. What we've always shipped.
//   true  = WUPA (0x52) - also wakes cards that have gone quiet.
// A card that completed anticollision is no longer IDLE, so REQA may stop
// answering for a card that never left the field. Switchable so that can be
// measured rather than argued about.
void rc522_set_wupa(bool on);
bool rc522_get_wupa(void);

// Self-test version byte: 0x91/0x92 = genuine, 0x88/0xB2 = common clones,
// 0x00 or 0xFF = the reader isn't answering (wiring/power problem).
uint8_t rc522_version(void);
