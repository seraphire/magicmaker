// pulsenv.h - the audio-driven "pulse" light's envelope, kept free of the LED
// driver so the host tests can feed it levels and check what the eye would see.
#pragma once
#include <stdint.h>

// Brightness never goes below this while the pulse runs (Ben, 9 Dec 2026:
// "maybe it only goes down to 10% of the color").
#define PULSE_FLOOR 0.10f

typedef struct {
    float env;    // fast envelope of the level, 0..1
    float bed;    // the quiet underneath the voice (a music bed, room noise)
    float ceil;   // recent loudest, falling slowly
} pulse_env_t;

void  pulse_env_reset(pulse_env_t *s);

// One frame (FRAME_DELAY_MS). `level` is audio_level(), 0..255. Returns how lit
// the strip should be above the floor, 0..1; brightness is
// PULSE_FLOOR + (1 - PULSE_FLOOR) * the return.
float pulse_env_step(pulse_env_t *s, uint8_t level);
