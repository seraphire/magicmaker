// pulsenv.c - see pulsenv.h.
//
// Why it used to look like a solid colour (Ben, 9 Dec 2026). The old envelope
// released at 0.07 a frame (about 280 ms to fall most of the way) and lifted
// the level by 1.8 before clamping, so ordinary speech sat at the top and an
// 80 ms gap between syllables only got down to ~60%. Under a music bed the
// gaps are never quiet at all, so it never moved.
//
// Now: a quick release (0.35 a frame, ~50 ms), and the brightness follows the
// voice RELATIVE TO WHAT IS UNDER IT. `bed` tracks the quiet moments (it drops
// straight to any quieter frame and creeps back up slowly), `ceil` the recent
// loudest. A syllable lights the strip by how far it stands above the bed, so
// a voice over music pulses as clearly as a dry one once the bed is learned,
// and a steady bed on its own settles to the floor in two or three seconds.
//
// The bed must rise SLOWLY. At full scale in ~1 s it caught up with the voice
// itself, swallowed the quieter syllables, and left the light on the floor more
// than half the time: flashes, not a pulse.
#include "pulsenv.h"
#include <math.h>

#define ATTACK   0.60f   // toward a louder frame: quick, so it feels live
#define RELEASE  0.35f   // back down: fast enough that a gap reads as a gap
#define BED_RISE 0.005f  // how fast the bed may creep up (full scale in ~4 s)
#define CEIL_FALL 0.01f  // how fast the recent loudest is forgotten
#define MIN_SPAN 0.15f   // a voice barely above the bed is not a full flash

void pulse_env_reset(pulse_env_t *s) { s->env = s->bed = s->ceil = 0.0f; }

float pulse_env_step(pulse_env_t *s, uint8_t level)
{
    float v = level / 255.0f;
    s->env += (v - s->env) * (v > s->env ? ATTACK : RELEASE);

    float bed = s->bed + BED_RISE;
    s->bed = (s->env < bed) ? s->env : bed;
    float ceil = s->ceil - CEIL_FALL;
    s->ceil = (s->env > ceil) ? s->env : ceil;

    float span = s->ceil - s->bed;
    if (span < MIN_SPAN) span = MIN_SPAN;
    float x = (s->env - s->bed) / span;
    if (x < 0.0f) x = 0.0f;
    if (x > 1.0f) x = 1.0f;

    // x^1.5: the eye isn't linear and the LED is. Pulls the quiet end down so
    // gaps look like gaps, without the full square's crushing of mid levels.
    return x * sqrtf(x);
}
