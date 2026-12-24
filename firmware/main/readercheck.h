// ---------------------------------------------------------------------------
// readercheck.h - is the RC522 still set up, and when to try again if not.
//
// The reader's registers live in the reader. A glitch on its supply or RST pin
// puts them back to their power-on values while the ESP32 carries on: the
// antenna goes off, so no tap is ever seen, and the 15 ms receive timer stops
// firing, so every poll runs to its limit and the main loop crawls. The bench
// unit did exactly that on 11 and 21 Dec 2026 (slow glow, dead taps) and stayed
// that way until it was restarted, because nothing looked.
//
// Pure decisions only, so the host tests cover them. rc522.c does the SPI.
// ---------------------------------------------------------------------------
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define READER_CHECK_MS       2000      // how often a healthy reader is looked at
#define READER_RETRY_FIRST_MS 5000      // after a set-up that did not take
#define READER_RETRY_MAX_MS   300000

typedef struct { uint8_t reg, want, mask; } reader_reg_t;

// Which registers read back what was written (bit i = regs[i])? Taken once
// after the boot set-up: a clone that reads one register back differently must
// not look broken for ever, so only the ones that held then are trusted later.
static inline uint32_t reader_regs_held(const reader_reg_t *regs, const uint8_t *got, int n)
{
    uint32_t held = 0;
    for (int i = 0; i < n; i++)
        if ((got[i] & regs[i].mask) == (regs[i].want & regs[i].mask)) held |= 1u << i;
    return held;
}

static inline bool reader_regs_ok(uint32_t held_now, uint32_t trusted)
{
    return (held_now & trusted) == trusted;
}

// How long until the next look, after `fails` set-ups in a row that did not
// take. Each set-up blocks the loop for ~0.1 s, so a dead reader must not get
// one every two seconds.
static inline uint32_t reader_next_check_ms(int fails)
{
    if (fails <= 0) return READER_CHECK_MS;
    uint32_t ms = READER_RETRY_FIRST_MS;
    while (--fails > 0 && ms < READER_RETRY_MAX_MS) ms *= 2;
    return ms < READER_RETRY_MAX_MS ? ms : READER_RETRY_MAX_MS;
}
