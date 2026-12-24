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

// Call from the polling task. Every couple of seconds, checks that the chip
// still holds its set-up and sets it up again if not. Cheap when it is fine.
void rc522_keep_alive(void);

// Bench test: make the chip forget its set-up, as a supply glitch does.
void rc522_drop(void);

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

// ---------------------------------------------------------------------------
// The pure half (rc522_uid.c), split out so it can be exercised without a chip.
//
// These take answer BYTES and return decisions - no SPI, no timing, no
// registers. rc522_probe() is built out of them, so `selftest` on a device with
// no reader still covers the logic that was hand-written from the ISO 14443-3
// tables, which is where a bug is most likely to be hiding.
// ---------------------------------------------------------------------------

// 0x88, the cascade tag: "this is a placeholder, ask again at the next level".
#define RC522_CASCADE_TAG  0x88
// Bit 2 of the SAK: "I have more UID than I have given you".
#define RC522_SAK_CASCADE  0x04

// Four UID bytes followed by their XOR. A transmission check, not a security
// one: it catches the byte a card mangles by leaving the field mid-read.
bool rc522_bcc_ok(const uint8_t answer[5]);

// Does this level-1 answer say a second cascade level is needed? (7- and
// 10-byte cards say yes; 4-byte cards say no.)
bool rc522_uid_needs_l2(const uint8_t l1[4]);

// Build the UID from one or two cascade levels. `l2`/`sak2` are ignored when
// level 1 was a complete 4-byte UID, and may be NULL in that case.
//
//   RC522_OK    uid + uid_len are filled (4 or 7 bytes)
//   RC522_WOKE  a 10-byte card, or a malformed answer - refused, never truncated
rc522_stage_t rc522_uid_assemble(const uint8_t l1[4],
                                 const uint8_t l2[4], uint8_t sak2,
                                 uint8_t *uid, uint8_t *uid_len);
