// idleglow.h - where the idle breathe is, from the clock and not from a count
// of frames. Counting frames made the glow a speedometer for the main loop: any
// slow pass stretched the breath. Pure, so the host tests cover it.
#pragma once
#include <stdint.h>

#define IDLE_BREATH_US  6000000LL   // one full breath: what a healthy unit showed
#define IDLE_GAP_US      500000LL   // longer than this = a moment played in between
#define IDLE_FRAME_US     40000LL   // what such a gap counts as, so it resumes in place

// Advance `phase` (0..1, one breath) by the time since the last idle frame.
static inline float idle_glow_advance(float phase, int64_t dt_us)
{
    if (dt_us < 0 || dt_us > IDLE_GAP_US) dt_us = IDLE_FRAME_US;
    phase += (float)dt_us / (float)IDLE_BREATH_US;
    while (phase >= 1.0f) phase -= 1.0f;
    return phase;
}
