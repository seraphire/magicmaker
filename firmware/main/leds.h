// ---------------------------------------------------------------------------
// leds.h - NeoPixel effects for the two-segment strip (ring + Mickey).
//
// The step functions are meant to be called repeatedly (~50 fps) from the main
// loop, so LED animation and audio run at the same time without blocking each
// other - the same structure as the Adafruit `while audio.playing: animate()`.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Set the physical strip layout BEFORE leds_init(). Every build differs (strand
// cut to fit, a dead pixel removed) and one OTA image serves several units, so
// this is a per-device setting rather than a compile-time count. Values are
// clamped to RING_LED_MAX / MICKEY_LED_MAX / GAP_LED_MAX, which is what the
// buffers are sized to. Defaults come from config.h.
//
// `gap` is how many pixels to SKIP between the two segments - spare strand left
// over when the cut ran long for the ring. They are forced dark and nothing
// else has to know about them. Zero is the V1 layout, where the segments abut.
// The order on the chain is: first segment, gap, second segment.
void leds_set_layout(int ring, int mickey, int gap, bool ring_first);

// Idle-glow colour as 0x00RRGGBB. Scaled by the same dim ceiling the default
// blue used, so a bright choice can't glare in a dark room.
void leds_set_idle_color(uint32_t rgb);

void leds_init(void);

// Claim the strip for a whole sequence rather than a single frame. Any leds_*
// call from another task blocks until it's released.
//
// leds_play() already locks for its own duration, but a caller that follows it
// with a sustain loop needs the two to be one unit: otherwise another task's
// idle step interleaves between sustain frames and the strip alternates between
// two looks, which reads as a flicker. Recursive, so nesting is fine, and every
// acquire must be matched by a release.
void leds_acquire(void);
void leds_release(void);

// All pixels off, immediately.
void leds_off(void);

// Ease down from whatever is currently showing, then off. Use at the end of a
// moment: leds_off() cuts to black and the idle glow starts breathing up from
// nothing, which reads as two abrupt events rather than one ending.
//
// Duration comes from the idle breathe - a quarter of its full cycle, so the
// fade out is twice the speed of the glow coming back. Aborts early if the
// registered abort check fires, so a new tap isn't left waiting on it.
void leds_fade_out(void);

// One frame of the "waiting for a tap" look. Call while idle.
void leds_idle_step(void);

// One frame of "idle, and something is waiting" - the idle glow with an
// occasional spark laid over it. An OVERLAY, not a replacement: the bare
// sparkle is what Wi-Fi joining looks like, and a device with news should not
// look like a device in trouble. See pending.h.
void leds_idle_pending_step(void);

// Turn the idle glow on/off at runtime (default follows IDLE_BREATHE).
void leds_set_idle_enabled(bool on);

// --- quiet hours: the sleepy state (docs/quiet-hours.md, quiet.h) -----------
// Inside the household's quiet window the device does not speak, and the ring
// says so: a two-tone wave sitting low, rocking gently about the bottom of the
// ring - water in a bowl. It REPLACES the idle breathe rather than laying over
// it (Ben: "it's a night time mode, I would expect it to replace the standard
// pulsing"); two things breathing at once reads as a fault.
//
// `pending` is pending_any(): when something is waiting, the sparkle lives in
// the dry arc ABOVE the waterline rather than being muted, so "something is
// waiting" stays true at night in the same visual language it uses by day.
//
// The red support indicator is applied in show() and is untouched by any of
// this, exactly as it is untouched by the idle glow.
void leds_sleepy_step(bool pending);

// A tap inside the window: the wave climbs both sides to the TOP of the ring
// and falls back, over about a second (Ben: "splash to the top of the ring and
// then fall back down, but not make any sounds"). Non-blocking - this only
// starts it; leds_sleepy_step() draws it. Calling it again restarts the climb.
void leds_sleepy_splash(void);

// True while a splash is still running, so a caller can keep stepping until
// the water has settled rather than cutting it off mid-air.
bool leds_sleepy_busy(void);

// Where the bottom of the ring is: an offset from index 0, which is bottom
// centre on every unit built so far. Only the sleepy wave reads it. Out-of-
// range values are wrapped, never rejected - a support session getting this
// wrong should look rotated, not break the animation.
void leds_set_ring_bottom(int offset);

// One lit pixel at the configured bottom, everything else dark. The question
// down a phone line becomes "is the lit one at the bottom?" rather than "does
// the wave look right?".
void leds_bottom_marker(void);

// One frame of the "you're in program mode" look (slow amber breathe).
void leds_prog_step(void);

// One frame of the "setup / recovery mode is active" look (slow cyan breathe),
// shown while the device is running its SoftAP setup portal.
void leds_setup_step(void);

// Power-on greeting: one frame of a blue twinkle across the ring - random pixels
// flash white, shift to blue, and fade out, never lighting more than ~a third at
// once. Non-blocking (call repeatedly, ~50 fps); it keeps twinkling for as long
// as you keep calling it, so it can run for the whole "connecting to Wi-Fi" wait.
void leds_sparkle_step(void);

// One frame of the swirl (ANIM_SWIRL): the comet steps one pixel round the ring.
// Non-blocking, call repeatedly (~50 fps) for as long as the wait lasts. `rgb`
// 0 is white. Hold the strip with leds_acquire() around the loop.
void leds_swirl_step(uint32_t rgb);

// Button hold-cue: solid color while a long press is building, so you can see
// which mode you're about to enter. 0 = off, 1 = program (amber), 2 = Wi-Fi
// setup (blue). Non-blocking single frame.
void leds_hold_cue(int stage);

// One frame of the "band accepted!" celebration. Call while audio plays.
void leds_reward_step(void);

// One frame of an audio-reactive pulse: the ring brightens with the sound and
// fades between syllables, like a slow VU meter. Pass audio_level() each frame.
//
// Deliberately not a direct amplitude-to-brightness mapping - that strobes.
// This attacks fast and releases slowly, so it follows the rhythm of a voice,
// and it never falls to black, so the pulse reads as breathing rather than
// blinking. Cheap enough for a repeat-tap aside that doesn't warrant a full
// choreographed show.
void leds_pulse_step(uint8_t level, uint32_t rgb);

// Reset the pulse envelope so the next moment starts from rest instead of
// inheriting the last one's decay.
void leds_pulse_reset(void);

// The full choreographed celebration (white chase -> beat -> green fade +
// face sparkle -> solid green). Blocks ~4.5 s; play the sound just before it.
void leds_celebrate(void);

// Named animations, one per "kind of moment". Map tags to these in tags.h.
// ANIM_CELEBRATE is the default for unknown tags.
typedef enum {
    ANIM_CELEBRATE = 0,   // green classic (white chase -> green fade + sparkle)
    ANIM_WELCOME,         // warm gold fill + twinkle, gentle breathe
    ANIM_FIREWORKS,       // multicolor bursts across the whole strip, white finale
    ANIM_RAINBOW,         // rainbow spinning round the ring, face cycling hue
    ANIM_ENCHANTED,       // purple fill + bright white leading pixel (gold's twin)
    ANIM_BEOURGUEST,      // white chase -> blue ring fade, gold-sparkle Mickey face
    // Not choreographed: the caller drives leds_pulse_step() per frame from the
    // audio level. For asides like the repeat-tap cheeky lines, where a full
    // show would oversell a one-liner. New ids go before ANIM_COUNT and after
    // the existing ones - the values are stored in NVS against enrolled bands.
    ANIM_PULSE,
    // A white comet circling the ring - Be Our Guest's opening, standing on its
    // own. Assignable like any other, and what a tap shows when its sound
    // cannot start straight away (Ben, 15 Sep 2026). `rgb` recolours the comet.
    ANIM_SWIRL,
    ANIM_COUNT
} anim_id_t;

// Play a full animation by id (blocks for its ~few-second duration).
// Start the sound just before calling this.
void leds_play(anim_id_t id);

// Same, with an optional colour (0x00RRGGBB; 0 = the routine's own default).
// The colour replaces the routine's BODY colour and nothing else: CELEBRATE's
// green, WELCOME's gold body (the bright head pixel and the twinkle highlight
// are unchanged), ENCHANTED's purple body (white head/twinkle unchanged),
// BEOURGUEST's ring blue (the gold face is unchanged), PULSE's amber. RAINBOW
// and FIREWORKS ignore it outright - one IS every colour, the other is
// deliberately multicoloured, and a parameter that does nothing there is the
// correct behaviour, not a gap. leds_play(id) is this with rgb 0, so every
// existing caller is unchanged. See docs/animation-cues.md 5.
void leds_play_rgb(anim_id_t id, uint32_t rgb);

// Register a check the blocking animations poll at every frame boundary; when it
// returns true they abandon the show immediately. Lets a new band tap cut a long
// celebration short instead of waiting it out. NULL disables (the default).
void leds_set_abort_check(bool (*fn)(void));

// One frame of an animation's "sustain" look, for holding the moment until the
// sound finishes (some clips are longer than the animation). Solid-landing
// animations hold their final colour; the lively ones (rainbow/fireworks/gold/
// purple) keep moving. Call repeatedly (~50 fps) while audio is still playing.
void leds_sustain_step(anim_id_t id);

// Same, with the optional body colour leds_play_rgb() takes - and it has to
// match whatever leds_play_rgb() painted, or the sustain frame would visibly
// jump to a different colour once the sound outlasts the choreographed show.
// leds_sustain_step(id) is this with rgb 0.
void leds_sustain_step_rgb(anim_id_t id, uint32_t rgb);

// --- naming, for content that arrives as a document rather than as code -----
// docs/animation-cues.md's lowercase vocabulary: celebrate, welcome,
// fireworks, rainbow, enchanted, beourguest, pulse, swirl. Case-insensitive, and
// "be-our-guest" (with the hyphen) is accepted as an alias, matching both the
// legacy cue id (sounds.c's KNOWN[]) and the upper-case DEMO_MODE spellings
// main.c prints ("BE-OUR-GUEST" compares equal to "beourguest" the same way
// "CELEBRATE" compares equal to "celebrate").
//
// Returns -1 for anything else, so a caller can IGNORE an unrecognised name
// rather than fail: an older firmware meeting a pack's anim.json or a set's
// script.json built for a newer vocabulary has to degrade, not refuse the
// document whole.
int anim_from_name(const char *name);

// The canonical lowercase spelling of `id`, or NULL if it is out of range.
// The inverse of anim_from_name() - used to print which animation a decision
// landed on ("countdown why", the anim CLI command).
const char *anim_name(anim_id_t id);

// Parse "#RRGGBB" (case-insensitive hex, exactly that shape) into a
// 0x00RRGGBB value. False - `out` left untouched - for anything else: a
// leading '#' this build doesn't confirm, a wrong length, a non-hex digit.
// Shared by anim.json and script.json's "show" block so the two documents
// cannot come to disagree about what a colour string means.
bool leds_parse_color(const char *s, uint32_t *out);

// The name/colour parsing above, run by `selftest` - table-driven, no strip
// or NVS involved.
void leds_anim_selftest(int *pass, int *total);

// --- remote support indicator (docs/remote-support.md §7) ------------------
// Reserved overlay: while `on`, one ring pixel is forced solid red at every
// point this file actually transmits to the strip - not as a call site added
// to each animation, but at the handful of spots in leds.c where a frame
// reaches led_strip_refresh()/led_strip_clear(). That is what makes it win
// over idle breathing, leds_play()'s choreography, a leds_acquire()'d
// sequence and leds_off() alike: there is no path to the hardware that
// bypasses it. Only remote.c may call this - it is the device's one true
// statement of "an authenticated operator is attached right now", and no cue,
// pack or CLI command may dim, retime or repaint it.
void leds_set_remote_indicator(bool on);

// --- the brownout cap (leds.c) ----------------------------------------------
// A unit that has come up from a brownout latches a per-channel ceiling on
// everything it draws, and holds it until somebody clears it by hand. Set at
// boot inside leds_init(); 0 means not latched.
//
// This is a seatbelt for real units on marginal supplies, NOT a fix for a
// starved rail - see the long note in leds.c for why peak current, not frame
// energy, is what is being bounded, and for the three ways the latch silently
// does not fasten.
uint8_t leds_brownout_cap(void);

// Set or clear the cap by hand. 0 clears it. Deliberately a command and never
// a heuristic: a device that un-capped itself after a few good boots would do
// so on exactly the supply that is about to fail again. Writes NVS only when
// the value actually changes.
void leds_brownout_set_cap(uint8_t cap);

// Fade every animation in from black over `ms` (2.0.3). Used as the radio
// finishes starting, so the strip's draw comes back gradually rather than in
// the same instant the transmitter reaches full power.
void leds_soft_start(int ms);

// Three soft red blinks: a tap during start-up, acknowledged but not played.
void leds_too_early(void);

// The start-up twinkle in any colour (0x00RRGGBB): white flashes fading out
// through `rgb`. leds_sparkle_step() is this in the Wi-Fi blue.
void leds_sparkle_step_rgb(uint32_t rgb);
