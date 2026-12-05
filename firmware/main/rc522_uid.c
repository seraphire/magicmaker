// ---------------------------------------------------------------------------
// rc522_uid.c - the part of card reading that is pure decision, split out so it
// can be TESTED without a reader.
//
// magic2's RC522 answers version 0x00 - it is not wired - so the whole NFC path
// has never run on silicon, including the cascade-level-2 code written to fix
// 7-byte tags. That is the largest untested surface in the device, and card
// reading is its entire input.
//
// This file does not fix that. What it does is separate the two things that
// were tangled together:
//
//   SPI, timing, register writes  - needs the chip, cannot be faked usefully
//   what the ANSWER BYTES MEAN    - pure, and where the bug most likely is
//
// The second is what was hand-written from the ISO 14443-3 tables, and it is
// what these functions are. rc522.c calls them, so the tested code is the
// SHIPPED code rather than a copy that can drift from it - which is the only
// version of this worth doing.
//
// Deliberately free of ESP-IDF: <stdint.h> and <string.h> only. Nothing here
// should ever need a driver header, and if it starts to, the split has been
// broken.
// ---------------------------------------------------------------------------
#include "rc522.h"
#include <string.h>

bool rc522_bcc_ok(const uint8_t answer[5])
{
    // ISO 14443-3: the anticollision answer is four UID bytes followed by their
    // XOR. It is a transmission check, not a security one - it catches a byte
    // mangled by a card leaving the field mid-read, which is the common case
    // when somebody swipes rather than rests.
    uint8_t chk = 0;
    for (int i = 0; i < 4; i++) chk ^= answer[i];
    return chk == answer[4];
}

bool rc522_uid_needs_l2(const uint8_t l1[4])
{
    // 0x88 in the first byte is the CASCADE TAG: "this is not your UID, it is a
    // placeholder, ask again at the next level". A 7-byte card answers level 1
    // with CT || uid[0..2], so only three of its bytes are here.
    //
    // Reading that answer as a UID is what the driver used to do, and it stored
    // the constant 0x88 followed by three real bytes for EVERY NTAG - so all of
    // them looked similar, none of them matched what was enrolled, and the
    // fourth byte was never read at all.
    return l1[0] == RC522_CASCADE_TAG;
}

rc522_stage_t rc522_uid_assemble(const uint8_t l1[4],
                                 const uint8_t l2[4], uint8_t sak2,
                                 uint8_t *uid, uint8_t *uid_len)
{
    if (!l1 || !uid || !uid_len) return RC522_WOKE;

    if (!rc522_uid_needs_l2(l1)) {
        // Single size. The four bytes are the whole UID - MIFARE Classic and
        // the older bands.
        memcpy(uid, l1, 4);
        *uid_len = 4;
        return RC522_OK;
    }

    if (!l2) return RC522_WOKE;              // caller never fetched level 2

    // A THIRD level would be a 10-byte UID, which this device refuses: the
    // countdown's "cd" NVS namespace keys on the UID hex, and ten bytes is
    // twenty characters against NVS's fifteen. It can be read and cannot be
    // stored, so it is refused loudly here rather than silently shortened into
    // somebody else's card.
    //
    // TWO signals mean "there is more", and both are checked because a card
    // that gives one without the other is malformed and must not be treated as
    // a 7-byte tag: another cascade tag in the level-2 answer, or the cascade
    // bit still set in the SAK.
    if (l2[0] == RC522_CASCADE_TAG || (sak2 & RC522_SAK_CASCADE)) return RC522_WOKE;

    // uid = the three real bytes from behind level 1's cascade tag, then all
    // four from level 2. The +1 is the whole reason this function exists.
    memcpy(uid,     l1 + 1, 3);
    memcpy(uid + 3, l2,     4);
    *uid_len = 7;
    return RC522_OK;
}
