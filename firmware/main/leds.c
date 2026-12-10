#include "leds.h"
#include "pulsenv.h"
#include "config.h"
#include <math.h>
#include <string.h>
#include <strings.h>   // strcasecmp - anim_from_name() is case-insensitive
#include <stdio.h>     // sscanf - leds_parse_color()
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "led_strip.h"
#include "esp_random.h"
#include "esp_log.h"
#include "esp_system.h"   // esp_reset_reason() - the brownout latch below
#include "esp_timer.h"    // leds_soft_start
#include "store.h"        // store_get_flag/store_set_flag - where the latch lives

static const char *TAG = "leds";
static led_strip_handle_t s_strip = NULL;

// Physical layout, per device. Every build differs (strand cut to fit, a dead
// pixel snipped out), and one OTA image serves several units - so these are
// runtime settings seeded from the config.h defaults, not compile-time counts.
// Buffers are sized to the *_MAX ceilings so these can change without a rebuild.
static int  s_ring       = RING_LED_COUNT;
static int  s_mickey     = MICKEY_LED_COUNT;
static int  s_gap        = GAP_LED_COUNT;
static int  s_total      = RING_LED_COUNT + GAP_LED_COUNT + MICKEY_LED_COUNT;
static bool s_ring_first = RING_FIRST;

// The dead pixels between the two segments, as a half-open range of PHYSICAL
// chain indices: [s_gap_from, s_gap_to). Both zero means no gap, which is what
// the statics above give a device that never calls leds_set_layout() - so a V1
// unit behaves exactly as it did before this existed.
static int s_gap_from, s_gap_to;

// Idle-glow colour (0x00RRGGBB), configurable; default the classic blue.
static uint8_t s_idle_r = 0, s_idle_g = 0, s_idle_b = 255;

// Which ring index is bottom centre. Zero on every unit built so far; see
// leds_set_ring_bottom() and appcfg.h.
static int s_ring_bottom;

void leds_set_ring_bottom(int offset)
{
    if (s_ring > 0) {
        offset %= s_ring;
        if (offset < 0) offset += s_ring;     // wrap, never reject
    } else {
        offset = 0;
    }
    s_ring_bottom = offset;
    ESP_LOGI(TAG, "ring bottom: index %d", s_ring_bottom);
}

void leds_set_layout(int ring, int mickey, int gap, bool ring_first)
{
    if (ring   < 1) ring   = 1;
    if (mickey < 0) mickey = 0;
    if (gap    < 0) gap    = 0;
    if (ring   > RING_LED_MAX)   ring   = RING_LED_MAX;
    if (mickey > MICKEY_LED_MAX) mickey = MICKEY_LED_MAX;
    if (gap    > GAP_LED_MAX)    gap    = GAP_LED_MAX;
    s_ring = ring; s_mickey = mickey; s_gap = gap;
    s_total = ring + gap + mickey;
    s_ring_first = ring_first;

    // The gap sits between the two segments whichever order they are chained
    // in, so its start follows whichever segment comes first.
    s_gap_from = s_ring_first ? s_ring : s_mickey;
    s_gap_to   = s_gap_from + s_gap;

    if (s_gap)
        ESP_LOGI(TAG, "layout: %d ring + %d dark + %d face = %d px (%s first; "
                      "dark pixels %d..%d)",
                 s_ring, s_gap, s_mickey, s_total,
                 s_ring_first ? "ring" : "face", s_gap_from, s_gap_to - 1);
    else
        ESP_LOGI(TAG, "layout: %d ring + %d face = %d px (%s first)",
                 s_ring, s_mickey, s_total, s_ring_first ? "ring" : "face");
}

void leds_set_idle_color(uint32_t rgb)
{
    s_idle_r = (rgb >> 16) & 0xFF;
    s_idle_g = (rgb >> 8)  & 0xFF;
    s_idle_b =  rgb        & 0xFF;
}

// How fast the idle glow breathes, in radians per frame. A full off-on-off
// cycle is 2*pi/IDLE_RATE frames, ~126 at 20 ms each, so about 2.5 s. The
// end-of-moment fade is derived from this so the two stay in proportion.
#define IDLE_RATE 0.05f

// Frame counters advanced once per *_step() call (~50 fps from the main loop).
static uint32_t s_reward_frame = 0;
static uint32_t s_idle_frame   = 0;

// Optional "cut this short" check, polled by the blocking animations at every
// frame boundary (see anim_wait). The app sets it so a new band tap can abandon
// a long celebration instead of making you wait it out.
static bool (*s_abort_check)(void) = NULL;

void leds_set_abort_check(bool (*fn)(void)) { s_abort_check = fn; }

// Frame pacing for the blocking animations. Sleeps `ms`, then reports whether
// the animation should give up its remaining frames. Every vTaskDelay in the
// animations goes through here, so abort latency is one frame.
static bool anim_wait(int ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
    return s_abort_check && s_abort_check();
}

// ---------------------------------------------------------------------------
// Map a logical position within a segment to a physical index on the chain.
// The ring occupies one contiguous block, Mickey the other; RING_FIRST in
// config.h says which block comes first.
// ---------------------------------------------------------------------------
static inline int ring_px(int i)
{
    return s_ring_first ? i : s_mickey + s_gap + i;
}

static inline int mickey_px(int i)
{
    return s_ring_first ? s_ring + s_gap + i : i;
}

// Scale a 0-255 channel by the global brightness ceiling.
static inline uint8_t dim(uint32_t c) { return (uint8_t)(c * LED_BRIGHTNESS / 255); }

// --- the brownout latch -----------------------------------------------------
// Ben, 20 September 2026. A unit that has browned out caps what it will draw,
// and keeps the cap until somebody clears it.
//
// This is a SEATBELT FOR REAL UNITS, not a fix for a starved supply. magic2's
// episodes are a 500 mA USB 2.0 hub port feeding 81 LEDs, the radio, the amp
// AND the ESP; no ceiling makes that rail adequate. What the cap buys is a
// device on a marginal-but-plausible supply failing gracefully instead of
// rebooting mid-moment, which is the difference between a dimmer animation and
// a gift that restarts while somebody is holding it.
//
// WHY A PER-CHANNEL CEILING AND NOT A FRAME BUDGET. What causes the collapse
// is peak current, and peak is every pixel lit at once - `anim play fireworks`
// pushing white across the whole chain. That animation's finale IS the failure
// mode, and clamping each channel bounds precisely it; a frame-total budget
// would have let the same peak through on a shorter strip. A per-channel ceiling bounds that
// directly and proportionally: at 81 pixels, full white is ~4.9 A, and a cap of
// 128 halves it. A frame-total budget would preserve contrast better, but it
// cannot be applied here without re-pushing the whole frame at refresh time,
// and it would leave the single worst case - everything on - reachable by a
// frame that is under budget only because the strip is short.
//
// It composes with the two ceilings already here rather than fighting them:
//   - dim() is the DAY ceiling (LED_BRIGHTNESS 120). A cap at 128 barely bites.
//   - quiet hours already scale by QUIET_LED_CEIL/255 (~20), far under any cap,
//     so a sleeping device is unaffected - correctly, it was never the risk.
//   - the sleepy splash conserves its lit-pixel count by construction, so a
//     ceiling dims it without distorting the shape it exists to hold.
// The cap therefore bites on exactly the bright daytime animations that caused
// the episodes, and on nothing else.
//
// THE VALUE IS THE CAP, NOT A BOOLEAN. One byte carries both "this unit has
// browned out" and "this is the ceiling it holds", so a support session reads
// the fact and its severity in one line, and there is one key to keep in step
// instead of two. 0 means not latched.
//
// NO COUNTER, DELIBERATELY. Counting episodes costs one flash write per
// brownout, on precisely the units that brown out repeatedly - and Ben's
// standing order puts flash wear above nicety. The boot log says it loudly
// instead; a console session learns it without the device paying for it.
#define LED_BOD_KEY         "bodcap"
// MEASURED, not chosen. 128 was picked from arithmetic - half of full white -
// and it was on the WRONG SIDE OF THE CLIFF: with the cap latched at 128,
// `anim play fireworks` browned magic2 out again, three times for three. A
// device that dims itself and still fails is the worst available outcome,
// because anyone watching concludes the seatbelt does not work.
//
// Two fireworks runs per value on magic2's rail, 20 Sep 2026:
//
//     128 -> 2 brownouts (3 for 3 including the earlier run)
//     112 -> 0
//      96 -> 0
//      64 -> 0
//
// So the cliff sits between 112 and 128. 96 is not "the value that passed" -
// 112 passed too. It is the value with about a quarter of margin below the
// measured edge, because a default has to sit clearly INSIDE the envelope
// rather than at its edge: one rail, one hub, one ambient temperature is not
// enough evidence to ship the last value that worked.
//
// The caveat that belongs with the number: this is ONE rail, and a bad one -
// a 500 mA USB 2.0 hub port feeding the whole board. A cap tuned to it is
// tuned to the worst case. For a latch that only ever engages on units which
// have ALREADY proved their supply inadequate that is arguably the right case
// to tune to, but it is not a measurement of what a healthy unit needs,
// because a healthy unit never latches.
//
// The bigger finding is that the cap works at all. At 64 the same animation
// that browned this unit out all day plays clean, which retired the going
// theory that a firmware ceiling could not help a starved rail.
#define LED_BOD_CAP_DEFAULT 96

static volatile uint8_t s_bod_cap = 0;   // 0 = not latched, no ceiling
static volatile int     s_soft_ms = 0;   // soft-start window, 0 = off (leds_soft_start)
static int64_t          s_soft_t0 = 0;
void leds_soft_start(int ms)
{
    s_soft_t0 = esp_timer_get_time();
    s_soft_ms = ms;
}

// Shadow of what's on the strip. led_strip has no read-back, and fading out
// means starting from whatever the last animation happened to leave showing -
// so every write goes through here and is remembered. One buffer means a single
// fade works for every animation, instead of each needing its own outro.
static uint8_t s_fb[TOTAL_LED_MAX][3];

static inline void px(int idx, uint8_t r, uint8_t g, uint8_t b)
{
    if (idx < 0 || idx >= TOTAL_LED_MAX) return;
    // THE JUNCTION GAP, forced dark. Same argument as the ceiling below: this
    // is the one place every animation reaches the strip, so a gap declared
    // once here is honoured by animations not written yet and by the
    // whole-chain sweeps that walk 0..s_total without knowing the shape. The
    // shadow is zeroed too, so a later fade reads black rather than reviving
    // a colour that was never meant to be visible.
    if (idx >= s_gap_from && idx < s_gap_to) { r = 0; g = 0; b = 0; }
    // The brownout ceiling goes here because this is the ONE place every
    // animation reaches the strip - including ones not written yet, which is
    // the point. The shadow is capped too, so a later fade reads a capped
    // frame and cannot push an uncapped one back out.
    // Soft start (leds_soft_start): every colour scaled up from black over a
    // short window, so the strip never snaps to full draw in one frame.
    if (s_soft_ms) {
        int64_t el = (esp_timer_get_time() - s_soft_t0) / 1000;
        if (el >= s_soft_ms) s_soft_ms = 0;
        else {
            uint32_t k = (uint32_t)(el * 255 / s_soft_ms);
            r = (uint8_t)(r * k / 255); g = (uint8_t)(g * k / 255); b = (uint8_t)(b * k / 255);
        }
    }
    uint8_t cap = s_bod_cap;
    if (cap) {
        if (r > cap) r = cap;
        if (g > cap) g = cap;
        if (b > cap) b = cap;
    }
    s_fb[idx][0] = r; s_fb[idx][1] = g; s_fb[idx][2] = b;
    led_strip_set_pixel(s_strip, idx, r, g, b);
}

// --- remote support indicator (leds.h) --------------------------------------
// Set by remote.c only. Applied at the point of transmission rather than as a
// call site in each animation - see the three spots below (clear_all(),
// leds_off(), show()) which between them are every place this file actually
// writes to the hardware. Ring pixel 0: the ring is always populated
// (leds_set_layout() clamps it to at least 1, while the face segment can be
// zero on a board built without one), and it is the pixel every existing
// animation already treats as "the start of the chase" - so a stray red LED
// there reads as deliberate rather than as a dead pixel.
static volatile bool s_remote_indicator = false;

void leds_set_remote_indicator(bool on) { s_remote_indicator = on; }

static inline void apply_remote_overlay(void)
{
    if (s_remote_indicator) led_strip_set_pixel(s_strip, ring_px(0), 255, 0, 0);
}

// Blank both. Clearing the strip alone leaves the shadow holding the last lit
// frame, and a later fade then reads that and pushes it back out - the strip
// jumps up to full brightness before starting to fade. Any real blackout has to
// go through here.
static void clear_all(void)
{
    led_strip_clear(s_strip);
    memset(s_fb, 0, sizeof(s_fb));
    // led_strip_clear() already transmitted a blank frame; if the indicator is
    // on, that frame was wrong the instant it left the wire, so correct it
    // with one more transmit rather than leave a black flash before the next
    // step function repaints pixel 0.
    if (s_remote_indicator) { apply_remote_overlay(); led_strip_refresh(s_strip); }
}

// ---------------------------------------------------------------------------
// The strip has exactly one writer at a time.
//
// The main loop steps the idle glow every frame, and the CLI plays whole
// animations from the console task (cli.c). Two tasks sharing one RMT channel
// race: led_strip_refresh() enables the channel, transmits, then disables it,
// so if the other task enables first this one fails with "channel not in init
// state" and that frame is silently dropped. Frames going missing at random is
// exactly what a flicker looks like - and they also fight over the pixels,
// idle blue painting over a celebration mid-show.
//
// Recursive, because the blocking animations hold the lock for their whole run
// and still emit frames from inside it. That's deliberate: while a show is
// playing, an idle step from the main loop should wait its turn rather than
// interleave with it.
// ---------------------------------------------------------------------------
static SemaphoreHandle_t s_lock = NULL;

static inline void leds_lock(void)   { if (s_lock) xSemaphoreTakeRecursive(s_lock, portMAX_DELAY); }
static inline void leds_unlock(void) { if (s_lock) xSemaphoreGiveRecursive(s_lock); }

static void show(void)
{
    leds_lock();
    apply_remote_overlay();
    led_strip_refresh(s_strip);
    leds_unlock();
}

void leds_acquire(void) { leds_lock(); }
void leds_release(void) { leds_unlock(); }

// Read the latch, and set it if THIS boot followed a brownout.
//
// esp_reset_reason() is trustworthy here, and the raw ROM code is not: measured
// on magic2, a BOD episode reports `rst:0x3 (RTC_SW_SYS_RST)` - a software
// reset - because the detector fires while the chip is still alive and the
// brownout ISR calls esp_reset_reason_set_hint(ESP_RST_BROWNOUT) before
// restarting. The S3's reset_reason mapping returns the hint for CORE_SW, so
// both the soft path and the hardware one converge on ESP_RST_BROWNOUT.
//
// Three ways this silently does not fasten, all accepted:
//
//  - The hint lives in RTC_CNTL_STORE6_REG. It survives a SW reset but NOT a
//    true power-on, so a collapse violent enough to drop the rail before the
//    ISR runs comes back as ESP_RST_POWERON - indistinguishable from somebody
//    plugging the unit in. The latch therefore catches the brownouts the chip
//    LIVED THROUGH, which is the common case, and misses the violent ones.
//    That is the right way round: a unit that hard power-cycles has a problem
//    no ceiling addresses.
//  - ESP_RST_PANIC must never set this. A stack overflow is a different fault
//    and it would be wrong to leave a device permanently dimmed for one.
//  - The remote-support indicator (apply_remote_overlay) writes its red pixel
//    straight to the strip, so it is not capped. One pixel, and it is a
//    deliberate signal rather than animation.
static void brownout_latch_read(void)
{
    s_bod_cap = store_get_flag(LED_BOD_KEY, 0);
    if (s_bod_cap) {
        // Already latched. No write: a unit on a bad supply browns out nightly,
        // and re-storing the same byte every boot is the flash wear Ben's rule
        // exists to prevent. Loud, because this is why the device looks dimmer
        // than its sibling and nothing else will say so.
        ESP_LOGW(TAG, "brownout cap ACTIVE at %u/255 - this unit has browned out "
                      "before and is holding a ceiling. Fix the supply, then "
                      "`anim bodcap clear`.", s_bod_cap);
        return;
    }
    esp_reset_reason_t why = esp_reset_reason();
    if (why != ESP_RST_BROWNOUT) return;

    s_bod_cap = LED_BOD_CAP_DEFAULT;
    store_set_flag(LED_BOD_KEY, s_bod_cap);      // write-once, on the transition
    ESP_LOGW(TAG, "came up from a BROWNOUT: capping LEDs at %u/255 and latching it. "
                  "This is a supply problem, not a light problem.", s_bod_cap);
}

uint8_t leds_brownout_cap(void) { return s_bod_cap; }

void leds_brownout_set_cap(uint8_t cap)
{
    // A command, never a heuristic. A device that cleared its own latch after a
    // few good boots would un-cap on exactly the supply about to fail again.
    if (cap == s_bod_cap) return;                // no write for a no-op
    s_bod_cap = cap;
    store_set_flag(LED_BOD_KEY, cap);
    if (cap) ESP_LOGW(TAG, "brownout cap set to %u/255 by hand", cap);
    else     ESP_LOGW(TAG, "brownout cap CLEARED - the unit will draw full brightness again");
}

void leds_init(void)
{
    brownout_latch_read();
    s_lock = xSemaphoreCreateRecursiveMutex();
    if (!s_lock) ESP_LOGE(TAG, "no mutex for the strip; frames may be dropped");

    led_strip_config_t strip_config = {
        .strip_gpio_num = NEOPIXEL_GPIO,
        .max_leds       = TOTAL_LED_MAX,
    };
    led_strip_rmt_config_t rmt_config = {
        .resolution_hz = 10 * 1000 * 1000,   // 10 MHz, same as the radio project
        // NOT with_dma. It looks like the obvious fix for frames corrupted by CPU
        // contention, but led_strip_rmt_refresh() enables the channel, transmits,
        // waits, then disables it for every frame - and with DMA that cycle
        // doesn't complete, so the channel is left enabled and every later frame
        // fails with "channel not in init state". The LEDs stop updating at all.
        .flags.with_dma = false,
        // Instead, give the refill ISR more room. A WS2812 bit is one symbol, so
        // the 64-symbol default is under three pixels - the ISR has to top the
        // buffer up every ~80 us or the strip sees a gap, latches early, and the
        // rest of the frame lands on the wrong pixels. That reads as a flicker,
        // and MP3 decoding plus its flash reads is exactly the load that causes
        // it. 192 symbols is all four of the S3's TX blocks, tripling the time
        // the ISR has to get there.
        .mem_block_symbols = 192,
    };
    // Fall back rather than abort: mem_block_symbols has to be a multiple of the
    // per-channel block size and the blocks have to be free, and a boot loop over
    // a performance tweak would be a poor trade.
    esp_err_t rc = led_strip_new_rmt_device(&strip_config, &rmt_config, &s_strip);
    if (rc != ESP_OK) {
        ESP_LOGW(TAG, "RMT with %d symbols failed (%s); falling back to the default",
                 rmt_config.mem_block_symbols, esp_err_to_name(rc));
        rmt_config.mem_block_symbols = 0;
        ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &s_strip));
    } else {
        ESP_LOGI(TAG, "RMT buffer: %d symbols", rmt_config.mem_block_symbols);
    }
    led_strip_clear(s_strip);
    ESP_LOGI(TAG, "NeoPixels ready: %d total (ring %d + %d dark + Mickey %d) "
                  "on GPIO %d", s_total, s_ring, s_gap, s_mickey, NEOPIXEL_GPIO);
}

void leds_off(void)
{
    led_strip_clear(s_strip);
    memset(s_fb, 0, sizeof(s_fb));      // keep the shadow honest
    if (s_remote_indicator) { apply_remote_overlay(); led_strip_refresh(s_strip); }
    s_reward_frame = 0;
}

// Ease the strip down from whatever it's showing, instead of cutting to black.
//
// Duration is derived from the idle breathe rather than picked: a full off-on
// cycle is 2*pi/IDLE_RATE frames, and this is a quarter of that - so the fade
// out is exactly twice the speed of the glow fading back in, and the two stay
// related if the idle speed is ever retuned.
#define FADE_OUT_FRAMES ((int)((2.0f * 3.14159265f / IDLE_RATE) / 4.0f))

// An LED's light output follows its drive value, but the eye doesn't: perceived
// brightness runs roughly as the 1/2.2 power of it. So a fade that steps the
// value down evenly is NOT seen as an even fade - the same numeric step is a
// small change up near full and a huge one near black.
//
// Measured on this strip at LED_BRIGHTNESS 120, a linear ramp put ~3% of the
// perceived range in a mid-fade frame and ~15% in the final one: the fade
// glides, then clunks off. Read as dropped frames, and it is a dropped frame in
// the sense that matters - the light moved much further in that frame than the
// ones around it.
//
// Squaring the ramp puts the value curve back where perception is even. It's
// gamma 2.0 against a true 2.2, close enough to be invisible, and it costs one
// multiply per frame rather than a powf.
#define FADE_GAMMA(t) ((t) * (t))

void leds_fade_out(void)
{
    leds_lock();
    // Read the shadow, write scaled values straight to the strip - going back
    // through px() would overwrite the very buffer being faded from.
    for (int f = FADE_OUT_FRAMES; f > 0; f--) {
        float t = (float)(f - 1) / (float)FADE_OUT_FRAMES;   // even in PERCEPTION
        float k = FADE_GAMMA(t);                             // -> uneven in value
        // Round rather than truncate. Truncating biases every channel down by
        // up to a full step, which at the dim end is a large part of what's
        // left and shows up as the fade arriving at black early.
        for (int i = 0; i < s_total; i++)
            led_strip_set_pixel(s_strip, i, (uint8_t)lroundf(s_fb[i][0] * k),
                                            (uint8_t)lroundf(s_fb[i][1] * k),
                                            (uint8_t)lroundf(s_fb[i][2] * k));
        show();
        // Polled like any animation frame: a new tap shouldn't have to wait out
        // a fade belonging to the moment it just interrupted.
        if (anim_wait(FRAME_DELAY_MS)) break;
    }
    leds_off();
    leds_unlock();
}

// ---------------------------------------------------------------------------
// Reward: a green comet chases around the ring with a fading tail, while the
// Mickey segment pulses green in sympathy. Green mirrors the Adafruit chase.
// ---------------------------------------------------------------------------
void leds_reward_step(void)
{
    const int   TAIL = 6;          // comet tail length in pixels
    const float FADE = 0.55f;      // brightness ratio between adjacent tail pixels

    // Comet head moves ~1 pixel every 2 frames for a smooth sweep.
    int head = (s_reward_frame / 2) % (s_ring > 0 ? s_ring : 1);

    // Ring: clear, then paint head + tail.
    for (int i = 0; i < s_ring; i++)
        px(ring_px(i), 0, 0, 0);

    for (int t = 0; t < TAIL; t++) {
        int idx = head - t;
        while (idx < 0) idx += s_ring;
        float level = powf(FADE, t);                 // 1.0 at head, fading back
        uint8_t g = dim((uint32_t)(255 * level));
        px(ring_px(idx), 0, g, 0);
    }

    // Mickey: pulse green with a sine so the "ears" glow along with the sweep.
    float pulse = 0.5f + 0.5f * sinf(s_reward_frame * 0.20f);   // 0..1
    uint8_t mg = dim((uint32_t)(255 * (0.25f + 0.75f * pulse)));
    for (int i = 0; i < s_mickey; i++)
        px(mickey_px(i), 0, mg, 0);

    show();
    s_reward_frame++;
}

// ---------------------------------------------------------------------------
// Audio-reactive pulse: the strip follows the sound instead of a fixed
// choreography. Used for the repeat-tap cheeky lines, which are an aside rather
// than a moment and would be oversold by a full show.
//
// The envelope lives in pulsenv.c (host-tested). It releases fast so the gaps
// between syllables read as gaps, follows the voice relative to any music bed
// under it, and never drops below PULSE_FLOOR (10%) while it runs. The old
// slow release made it look like a solid colour (Ben, 9 Dec 2026).
// ---------------------------------------------------------------------------
static pulse_env_t s_pulse;

void leds_pulse_reset(void) { pulse_env_reset(&s_pulse); }

void leds_pulse_step(uint8_t level, uint32_t rgb)
{
    float shaped = pulse_env_step(&s_pulse, level);
    float b = PULSE_FLOOR + (1.0f - PULSE_FLOOR) * shaped;

    uint8_t r = dim((uint32_t)(((rgb >> 16) & 0xFF) * b));
    uint8_t g = dim((uint32_t)(((rgb >> 8)  & 0xFF) * b));
    uint8_t bl= dim((uint32_t)(( rgb        & 0xFF) * b));

    for (int i = 0; i < s_ring; i++)   px(ring_px(i),   r, g, bl);
    // Face runs a touch behind the ring so the two aren't one flat block.
    float fb = PULSE_FLOOR + (1.0f - PULSE_FLOOR) * (shaped * 0.7f);
    for (int i = 0; i < s_mickey; i++)
        px(mickey_px(i),
                            dim((uint32_t)(((rgb >> 16) & 0xFF) * fb)),
                            dim((uint32_t)(((rgb >> 8)  & 0xFF) * fb)),
                            dim((uint32_t)(( rgb        & 0xFF) * fb)));
    show();
}

// ---------------------------------------------------------------------------
// Celebration: the full choreographed show designed on the bench.
//   1) white comet whips around the ring, twice
//   2) blackout - one beat
//   3) ring green fades in while the mouse face sparkles white->blue->pink->green
//   4) everything lands on solid green and holds
// Runs ~4.5 s; the sound plays on its own task at the same time.
// ---------------------------------------------------------------------------
static void celebrate_show(uint32_t rgb)
{
    const int   CHASE_TAIL  = 7;
    const float CHASE_FADE  = 0.55f;
    const int   CHASE_MS    = 18;
    const int   BEAT_MS     = 400;
    const int   GROW_FRAMES = 64;
    const int   GROW_MS     = 30;
    const int   HOLD_MS     = 1200;
    // The classic green BODY colour, replaced by `rgb` when non-zero. The
    // white chase and the four-colour face sparkle are unchanged - only the
    // ring's fade-in and the final landing colour are "the body".
    uint8_t CR = 0, CG = 255, CB = 0;
    if (rgb) { CR = (uint8_t)(rgb >> 16); CG = (uint8_t)(rgb >> 8); CB = (uint8_t)rgb; }

    // 1) white comet, two laps around the ring
    for (int step = 0; step < 2 * s_ring; step++) {
        int head = step % s_ring;
        for (int i = 0; i < s_total; i++)
            px(i, 0, 0, 0);
        for (int t = 0; t < CHASE_TAIL; t++) {
            int idx = head - t;
            while (idx < 0) idx += s_ring;
            uint8_t v = dim((uint32_t)(255 * powf(CHASE_FADE, t)));
            px(ring_px(idx), v, v, v);
        }
        show();
        if (anim_wait(CHASE_MS)) return;
    }

    // 2) blackout beat
    clear_all();
    if (anim_wait(BEAT_MS)) return;

    // 3) ring green fade-in + face sparkle through four colors
    static const uint8_t sparkle[4][3] = {
        { 255, 255, 255 },   // white
        {  40,  90, 255 },   // blue
        { 255,  70, 140 },   // pink
        {   0, 255,  60 },   // green
    };
    for (int f = 0; f < GROW_FRAMES; f++) {
        uint32_t frac = 255 * f / (GROW_FRAMES - 1);
        for (int i = 0; i < s_ring; i++)
            px(ring_px(i), dim(CR * frac / 255), dim(CG * frac / 255), dim(CB * frac / 255));

        const uint8_t *c = sparkle[(f * 4) / GROW_FRAMES];
        for (int i = 0; i < s_mickey; i++) {
            if ((esp_random() & 3) == 0) {                     // ~1 in 4 pixels lit
                uint32_t lvl = 128 + (esp_random() % 128);
                px(mickey_px(i),
                                    dim(c[0] * lvl / 255),
                                    dim(c[1] * lvl / 255),
                                    dim(c[2] * lvl / 255));
            } else {
                px(mickey_px(i), 0, 0, 0);
            }
        }
        show();
        if (anim_wait(GROW_MS)) return;
    }

    // 4) land on solid green (or the given body colour) and hold
    for (int i = 0; i < s_total; i++)
        px(i, dim(CR), dim(CG), dim(CB));
    show();
    if (anim_wait(HOLD_MS)) return;

    s_reward_frame = 0;
}

// Public wrapper, unchanged: the classic green show. Nothing outside this file
// calls it directly any more (leds_play_rgb() calls celebrate_show()), but it
// stays the documented default-colour entry point leds.h promises.
void leds_celebrate(void) { celebrate_show(0); }

// ---------------------------------------------------------------------------
// Extra animations, selectable per tag via leds_play().
// ---------------------------------------------------------------------------

// Integer HSV->RGB (all 0..255). Handy for rainbow / random spark colors.
static void hsv2rgb(uint8_t h, uint8_t s, uint8_t v, uint8_t *r, uint8_t *g, uint8_t *b)
{
    uint8_t region = h / 43;
    uint8_t rem    = (h - region * 43) * 6;
    uint8_t p = (v * (255 - s)) >> 8;
    uint8_t q = (v * (255 - ((s * rem) >> 8))) >> 8;
    uint8_t t = (v * (255 - ((s * (255 - rem)) >> 8))) >> 8;
    switch (region) {
        case 0:  *r = v; *g = t; *b = p; break;
        case 1:  *r = q; *g = v; *b = p; break;
        case 2:  *r = p; *g = v; *b = t; break;
        case 3:  *r = p; *g = q; *b = v; break;
        case 4:  *r = t; *g = p; *b = v; break;
        default: *r = v; *g = p; *b = q; break;
    }
}

// ---------------------------------------------------------------------------
// Naming, for content that arrives as a document (anim.json, script.json's
// "show" block) rather than as compiled-in code. See leds.h.
// ---------------------------------------------------------------------------
static const struct { const char *name; anim_id_t id; } ANIM_NAMES[] = {
    { "celebrate",    ANIM_CELEBRATE  },
    { "welcome",      ANIM_WELCOME    },
    { "fireworks",    ANIM_FIREWORKS  },
    { "rainbow",      ANIM_RAINBOW    },
    { "enchanted",    ANIM_ENCHANTED  },
    { "beourguest",   ANIM_BEOURGUEST },
    { "be-our-guest", ANIM_BEOURGUEST },   // sounds.c's legacy cue id, and the
                                            // hyphenated spelling KNOWN[] uses
    { "pulse",        ANIM_PULSE      },
    { "swirl",        ANIM_SWIRL      },
};
#define ANIM_NAMES_N ((int)(sizeof(ANIM_NAMES) / sizeof(ANIM_NAMES[0])))

// strcasecmp() also matches every upper-case DEMO_MODE spelling in main.c
// ("CELEBRATE" .. "PULSE", "BE-OUR-GUEST") against the same table, so there is
// exactly one list of names rather than one per case convention.
int anim_from_name(const char *name)
{
    if (!name || !name[0]) return -1;
    for (int i = 0; i < ANIM_NAMES_N; i++)
        if (strcasecmp(name, ANIM_NAMES[i].name) == 0) return (int)ANIM_NAMES[i].id;
    return -1;
}

const char *anim_name(anim_id_t id)
{
    // First match rather than a switch, so this and anim_from_name() are
    // driven by the same table and cannot drift apart on a spelling. The
    // first hit for ANIM_BEOURGUEST is "beourguest" (no hyphen), which is the
    // canonical spelling docs/animation-cues.md declares.
    for (int i = 0; i < ANIM_NAMES_N; i++)
        if (ANIM_NAMES[i].id == id) return ANIM_NAMES[i].name;
    return NULL;
}

// "#RRGGBB", case-insensitive, exactly seven characters. Anything else is
// left alone and reported false - a caller ignores rather than fails.
bool leds_parse_color(const char *s, uint32_t *out)
{
    if (!s || s[0] != '#' || strlen(s) != 7) return false;
    uint32_t v = 0;
    for (int i = 1; i < 7; i++) {
        char c = s[i];
        uint32_t d;
        if      (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
        else return false;
        v = (v << 4) | d;
    }
    *out = v;
    return true;
}

void leds_anim_selftest(int *pass, int *total)
{
    #define CHK(label, cond) do { (*total)++; bool _ok = (cond); \
        printf("  anim   %-32s -> %s\n", (label), _ok ? "ok" : "FAIL"); \
        if (_ok) (*pass)++; } while (0)

    CHK("celebrate",       anim_from_name("celebrate")    == ANIM_CELEBRATE);
    CHK("WELCOME (upper)", anim_from_name("WELCOME")      == ANIM_WELCOME);
    CHK("FiReWoRkS (mix)", anim_from_name("FiReWoRkS")    == ANIM_FIREWORKS);
    CHK("rainbow",         anim_from_name("rainbow")      == ANIM_RAINBOW);
    CHK("enchanted",       anim_from_name("enchanted")    == ANIM_ENCHANTED);
    CHK("beourguest",      anim_from_name("beourguest")   == ANIM_BEOURGUEST);
    CHK("be-our-guest",    anim_from_name("be-our-guest") == ANIM_BEOURGUEST);
    CHK("BE-OUR-GUEST",    anim_from_name("BE-OUR-GUEST") == ANIM_BEOURGUEST);
    CHK("pulse",           anim_from_name("pulse")        == ANIM_PULSE);
    CHK("swirl",           anim_from_name("swirl")        == ANIM_SWIRL &&
                           anim_name(ANIM_SWIRL) && strcmp(anim_name(ANIM_SWIRL), "swirl") == 0);
    CHK("unknown -> -1",   anim_from_name("sparklewhoosh") == -1);
    CHK("empty -> -1",     anim_from_name("")             == -1);
    CHK("NULL -> -1",      anim_from_name(NULL)           == -1);
    CHK("name(BEOURGUEST) canonical",
        anim_name(ANIM_BEOURGUEST) && strcmp(anim_name(ANIM_BEOURGUEST), "beourguest") == 0);
    CHK("name(COUNT) -> NULL", anim_name(ANIM_COUNT) == NULL);

    uint32_t rgb = 0xDEADBEEF;
    CHK("#3A1B6B parses",  leds_parse_color("#3A1B6B", &rgb) && rgb == 0x3A1B6B);
    rgb = 0xDEADBEEF;
    CHK("#ffb000 lowercase", leds_parse_color("#ffb000", &rgb) && rgb == 0xFFB000);
    rgb = 0xDEADBEEF;
    CHK("missing #",       !leds_parse_color("3A1B6B", &rgb) && rgb == 0xDEADBEEF);
    CHK("short",           !leds_parse_color("#3A1B6", &rgb));
    CHK("long",            !leds_parse_color("#3A1B6B7", &rgb));
    CHK("bad hex digit",   !leds_parse_color("#3A1B6Z", &rgb));
    CHK("NULL",            !leds_parse_color(NULL, &rgb));

    #undef CHK
}

// Warm gold welcome: gold comet fills the ring, face fades up gold with warm
// twinkle, then the whole thing breathes gently. `rgb` replaces the gold BODY
// colour when non-zero; the bright comet head and the 1-in-8 twinkle highlight
// are unchanged (docs/animation-cues.md 5).
static void anim_welcome(uint32_t rgb)
{
    uint8_t GR = 255, GG = 140, GB = 20;   // warm gold (default body)
    if (rgb) { GR = (uint8_t)(rgb >> 16); GG = (uint8_t)(rgb >> 8); GB = (uint8_t)rgb; }

    for (int head = 0; head < s_ring; head++) {
        if (head > 0)
            px(ring_px(head - 1), dim(GR), dim(GG), dim(GB));
        px(ring_px(head), dim(255), dim(210), dim(120)); // bright head
        show();
        if (anim_wait(22)) return;
    }
    px(ring_px(s_ring - 1), dim(GR), dim(GG), dim(GB));

    for (int f = 0; f < 50; f++) {
        uint8_t lvl = 255 * f / 49;
        for (int i = 0; i < s_mickey; i++) {
            if ((esp_random() & 7) == 0)
                px(mickey_px(i), dim(255), dim(230), dim(180));
            else
                px(mickey_px(i),
                                    dim(GR * lvl / 255), dim(GG * lvl / 255), dim(GB * lvl / 255));
        }
        show();
        if (anim_wait(28)) return;
    }

    for (int f = 0; f < 60; f++) {
        float br = 0.7f + 0.3f * sinf(f * 0.15f);
        for (int i = 0; i < s_total; i++)
            px(i, dim((uint32_t)(GR * br)),
                                dim((uint32_t)(GG * br)), dim((uint32_t)(GB * br)));
        show();
        if (anim_wait(25)) return;
    }
}

// Multicolor bursts that trail and fade, building to a white finale flash.
static void anim_fireworks(void)
{
    uint8_t fb[TOTAL_LED_MAX][3];
    memset(fb, 0, sizeof(fb));

    for (int f = 0; f < 130; f++) {
        for (int i = 0; i < s_total; i++) {     // fade everything a little
            fb[i][0] = fb[i][0] * 7 / 10;
            fb[i][1] = fb[i][1] * 7 / 10;
            fb[i][2] = fb[i][2] * 7 / 10;
        }
        for (int s = 0; s < 3; s++) {                   // spawn a few new sparks
            int idx = esp_random() % s_total;
            uint8_t r, g, b;
            hsv2rgb(esp_random() & 0xFF, 255, 255, &r, &g, &b);
            fb[idx][0] = r; fb[idx][1] = g; fb[idx][2] = b;
        }
        for (int i = 0; i < s_total; i++)
            px(i, dim(fb[i][0]), dim(fb[i][1]), dim(fb[i][2]));
        show();
        if (anim_wait(25)) return;
    }

    for (int i = 0; i < s_total; i++)
        px(i, dim(255), dim(255), dim(255));
    show();
    if (anim_wait(120)) return;

    for (int f = 0; f < 20; f++) {
        uint8_t v = 255 * (19 - f) / 19;
        for (int i = 0; i < s_total; i++)
            px(i, dim(v), dim(v), dim(v));
        show();
        if (anim_wait(25)) return;
    }
}

// Rainbow spinning around the ring; the face cycles through hue in unison.
static void anim_rainbow(void)
{
    for (int f = 0; f < 150; f++) {
        for (int i = 0; i < s_ring; i++) {
            uint8_t r, g, b;
            hsv2rgb((uint8_t)(i * 256 / s_ring + f * 3), 255, 255, &r, &g, &b);
            px(ring_px(i), dim(r), dim(g), dim(b));
        }
        uint8_t r, g, b;
        hsv2rgb((uint8_t)(f * 4), 255, 255, &r, &g, &b);
        for (int i = 0; i < s_mickey; i++)
            px(mickey_px(i), dim(r), dim(g), dim(b));
        show();
        if (anim_wait(20)) return;
    }
}

// Like WELCOME but violet: a purple comet fills the ring behind a bright white
// leading pixel, the face fades up purple with white twinkle, then breathes.
// `rgb` replaces the purple BODY colour when non-zero; the white head/twinkle
// are unchanged.
static void anim_enchanted(uint32_t rgb)
{
    uint8_t PR = 180, PG = 0, PB = 255;   // rich saturated purple (default body)
    if (rgb) { PR = (uint8_t)(rgb >> 16); PG = (uint8_t)(rgb >> 8); PB = (uint8_t)rgb; }

    for (int head = 0; head < s_ring; head++) {
        if (head > 0)
            px(ring_px(head - 1), dim(PR), dim(PG), dim(PB));
        px(ring_px(head), dim(255), dim(255), dim(255)); // white head
        show();
        if (anim_wait(22)) return;
    }
    px(ring_px(s_ring - 1), dim(PR), dim(PG), dim(PB));

    for (int f = 0; f < 50; f++) {
        uint8_t lvl = 255 * f / 49;
        for (int i = 0; i < s_mickey; i++) {
            if ((esp_random() & 7) == 0)
                px(mickey_px(i), dim(255), dim(255), dim(255));
            else
                px(mickey_px(i),
                                    dim(PR * lvl / 255), dim(PG * lvl / 255), dim(PB * lvl / 255));
        }
        show();
        if (anim_wait(28)) return;
    }

    for (int f = 0; f < 60; f++) {
        float br = 0.7f + 0.3f * sinf(f * 0.15f);
        for (int i = 0; i < s_total; i++)
            px(i, dim((uint32_t)(PR * br)),
                                dim((uint32_t)(PG * br)), dim((uint32_t)(PB * br)));
        show();
        if (anim_wait(25)) return;
    }
}

// ---------------------------------------------------------------------------
// Swirl: one comet with a fading tail, head at `head`. Paints only - the
// caller shows and paces. White unless `rgb` says otherwise. The same comet
// opens Be Our Guest, and is the look a tap falls back on while its sound
// waits for memory (main.c play_or_swirl), so it lives here once.
// ---------------------------------------------------------------------------
#define SWIRL_TAIL  7
#define SWIRL_FADE  0.55f
#define SWIRL_MS    18

static void swirl_frame(uint32_t rgb, int head)
{
    uint8_t R = 255, G = 255, B = 255;
    if (rgb) { R = (uint8_t)(rgb >> 16); G = (uint8_t)(rgb >> 8); B = (uint8_t)rgb; }
    for (int i = 0; i < s_total; i++) px(i, 0, 0, 0);
    for (int t = 0; t < SWIRL_TAIL; t++) {
        int idx = head - t;
        while (idx < 0) idx += s_ring;
        float k = powf(SWIRL_FADE, t);
        px(ring_px(idx), dim((uint32_t)(R * k)), dim((uint32_t)(G * k)), dim((uint32_t)(B * k)));
    }
}

// The swirl as a show: three laps.
static void anim_swirl(uint32_t rgb)
{
    for (int step = 0; step < 3 * s_ring; step++) {
        swirl_frame(rgb, step % s_ring);
        show();
        if (anim_wait(SWIRL_MS)) return;
    }
}

void leds_swirl_step(uint32_t rgb)
{
    static int head = 0;
    if (s_ring <= 0) return;
    head = (head + 1) % s_ring;
    swirl_frame(rgb, head);
    show();
}

// Be Our Guest: white comet chases the ring, then the ring fades up blue while
// the Mickey face sparkles gold; lands on a blue ring + gold face. `rgb`
// replaces the ring's blue BODY colour when non-zero; the gold face is
// unchanged.
static void anim_beourguest(uint32_t rgb)
{
    const int   BEAT_MS     = 400;
    const int   GROW_FRAMES = 64;
    const int   GROW_MS     = 30;
    const int   HOLD_MS     = 1200;
    uint8_t BLU_R = 0, BLU_G = 60, BLU_B = 255;  // ring blue (default body) -
                                                  // BR/BG/BB are xtensa macros!
    if (rgb) { BLU_R = (uint8_t)(rgb >> 16); BLU_G = (uint8_t)(rgb >> 8); BLU_B = (uint8_t)rgb; }
    const uint8_t GR = 255, GG = 140, GB = 20;         // gold face

    // 1) white comet, two laps - the swirl (always white here; `rgb` is the
    // ring's blue body below, not the comet)
    for (int step = 0; step < 2 * s_ring; step++) {
        swirl_frame(0, step % s_ring);
        show();
        if (anim_wait(SWIRL_MS)) return;
    }

    // 2) blackout beat
    clear_all();
    if (anim_wait(BEAT_MS)) return;

    // 3) ring blue fade-in + gold face sparkle
    for (int f = 0; f < GROW_FRAMES; f++) {
        uint8_t bl = 255 * f / (GROW_FRAMES - 1);
        for (int i = 0; i < s_ring; i++)
            px(ring_px(i),
                                dim(BLU_R * bl / 255), dim(BLU_G * bl / 255), dim(BLU_B * bl / 255));
        for (int i = 0; i < s_mickey; i++) {
            if ((esp_random() & 3) == 0) {
                uint32_t lvl = 128 + (esp_random() % 128);
                px(mickey_px(i),
                                    dim(GR * lvl / 255), dim(GG * lvl / 255), dim(GB * lvl / 255));
            } else {
                px(mickey_px(i), 0, 0, 0);
            }
        }
        show();
        if (anim_wait(GROW_MS)) return;
    }

    // 4) land: blue ring, gold face
    for (int i = 0; i < s_ring; i++)
        px(ring_px(i), dim(BLU_R), dim(BLU_G), dim(BLU_B));
    for (int i = 0; i < s_mickey; i++)
        px(mickey_px(i), dim(GR), dim(GG), dim(GB));
    show();
    if (anim_wait(HOLD_MS)) return;
}

// Dispatch: pick the animation for this tag. `rgb` is the optional body
// colour (0 = the routine's own default) - see leds.h. RAINBOW and FIREWORKS
// take the switch's default arm alongside everything else that ignores it;
// they never read `rgb` at all.
void leds_play_rgb(anim_id_t id, uint32_t rgb)
{
    // Held for the whole show, not just per frame: an idle step from the main
    // loop should wait until the animation is done rather than interleave blue
    // breathing into a celebration. Recursive, so the frames inside still pass.
    // Not a scripted animation: the caller drives leds_pulse_step() per frame.
    // Returning here rather than falling into the default keeps a stray
    // leds_play(ANIM_PULSE) from playing a full celebration instead.
    if (id == ANIM_PULSE) { leds_pulse_reset(); return; }

    leds_lock();
    switch (id) {
        case ANIM_WELCOME:    anim_welcome(rgb);    break;
        case ANIM_FIREWORKS:  anim_fireworks();     break;   // ignores rgb
        case ANIM_RAINBOW:    anim_rainbow();        break;   // ignores rgb
        case ANIM_ENCHANTED:  anim_enchanted(rgb);  break;
        case ANIM_BEOURGUEST: anim_beourguest(rgb); break;
        case ANIM_SWIRL:      anim_swirl(rgb);      break;
        case ANIM_CELEBRATE:
        default:              celebrate_show(rgb);  break;
    }
    s_reward_frame = 0;
    leds_unlock();
}

void leds_play(anim_id_t id) { leds_play_rgb(id, 0); }

// Sustain: hold/continue an animation's look while its (longer) sound finishes.
// Solid-landing shows hold their final colour; lively ones keep moving. `rgb`
// is the same optional body colour leds_play_rgb() takes, and it must be the
// SAME value passed there - a sustain frame in a different colour from the
// show it is holding would read as the light jumping the moment the sound
// outlasts the choreography.
void leds_sustain_step_rgb(anim_id_t id, uint32_t rgb)
{
    static uint32_t f = 0;
    uint8_t r1 = 0, g1 = 0, b1 = 0;         // decoded once; used by whichever
    if (rgb) { r1 = (uint8_t)(rgb >> 16); g1 = (uint8_t)(rgb >> 8); b1 = (uint8_t)rgb; }

    switch (id) {
        case ANIM_SWIRL:                        // keep the comet circling
            swirl_frame(rgb, (s_ring > 0) ? (int)(f % (uint32_t)s_ring) : 0);
            break;
        case ANIM_BEOURGUEST: {                 // hold: blue ring + gold face -
                                                 // BLU_R/BLU_G/BLU_B, not BR/BG/BB:
                                                 // those are xtensa specreg macros
            uint8_t BLU_R = rgb ? r1 : 0, BLU_G = rgb ? g1 : 60, BLU_B = rgb ? b1 : 255;
            for (int i = 0; i < s_ring; i++)
                px(ring_px(i), dim(BLU_R), dim(BLU_G), dim(BLU_B));
            for (int i = 0; i < s_mickey; i++)
                px(mickey_px(i), dim(255), dim(140), dim(20));
            break;
        }
        case ANIM_WELCOME: {                    // gentle gold breathe
            uint32_t GR = rgb ? r1 : 255, GG = rgb ? g1 : 140, GB = rgb ? b1 : 20;
            float br = 0.7f + 0.3f * sinf(f * 0.15f);
            for (int i = 0; i < s_total; i++)
                px(i, dim((uint32_t)(GR * br)),
                                    dim((uint32_t)(GG * br)), dim((uint32_t)(GB * br)));
            break;
        }
        case ANIM_ENCHANTED: {                  // gentle purple breathe
            uint32_t PR = rgb ? r1 : 180, PG = rgb ? g1 : 0, PB = rgb ? b1 : 255;
            float br = 0.7f + 0.3f * sinf(f * 0.15f);
            for (int i = 0; i < s_total; i++)
                px(i, dim((uint32_t)(PR * br)),
                                    dim((uint32_t)(PG * br)), dim((uint32_t)(PB * br)));
            break;
        }
        case ANIM_RAINBOW: {                    // keep the ring spinning - ignores rgb
            for (int i = 0; i < s_ring; i++) {
                uint8_t r, g, b;
                hsv2rgb((uint8_t)(i * 256 / s_ring + f * 3), 255, 255, &r, &g, &b);
                px(ring_px(i), dim(r), dim(g), dim(b));
            }
            uint8_t r, g, b;
            hsv2rgb((uint8_t)(f * 4), 255, 255, &r, &g, &b);
            for (int i = 0; i < s_mickey; i++)
                px(mickey_px(i), dim(r), dim(g), dim(b));
            break;
        }
        case ANIM_FIREWORKS: {                  // keep a few sparks going - ignores rgb
            for (int i = 0; i < s_total; i++)
                px(i, 0, 0, 0);
            for (int s = 0; s < 4; s++) {
                int idx = esp_random() % s_total;
                uint8_t r, g, b;
                hsv2rgb(esp_random() & 0xFF, 255, 255, &r, &g, &b);
                px(idx, dim(r), dim(g), dim(b));
            }
            break;
        }
        case ANIM_CELEBRATE:
        default: {                              // hold solid green (or rgb)
            uint8_t CR = rgb ? r1 : 0, CG = rgb ? g1 : 255, CB = rgb ? b1 : 0;
            for (int i = 0; i < s_total; i++)
                px(i, dim(CR), dim(CG), dim(CB));
            break;
        }
    }
    show();
    f++;
}

void leds_sustain_step(anim_id_t id) { leds_sustain_step_rgb(id, 0); }

// Program-mode indicator: slow amber breathe so it's obvious you're enrolling.
void leds_prog_step(void)
{
    float br = 0.35f + 0.35f * sinf(s_idle_frame * 0.12f);
    uint8_t r = dim((uint32_t)(255 * br));
    uint8_t g = dim((uint32_t)(110 * br));
    for (int i = 0; i < s_total; i++)
        px(i, r, g, 0);
    show();
    s_idle_frame++;
}

// Setup/recovery indicator: a slow cyan breathe over the whole strip, distinct
// from the dim-blue idle and the amber program breathe, so it's obvious the
// device is sitting in its setup access-point mode.
void leds_setup_step(void)
{
    float breathe = 0.5f + 0.5f * sinf(s_idle_frame * 0.08f);
    uint8_t g = dim((uint32_t)(30 + 110 * breathe));
    uint8_t b = dim((uint32_t)(120 + 135 * breathe));
    for (int i = 0; i < s_total; i++)
        px(i, 0, g, b);
    show();
    s_idle_frame++;
}

// Power-on greeting: one frame of a blue twinkle. Each spark flashes white for a
// beat, turns blue, then fades; fresh sparks keep spawning at random ring
// positions, capped so it stays sparse (never more than ~a third lit). State is
// held in a static buffer so repeated calls animate continuously - the caller
// runs it for the whole "connecting" wait, then stops when Wi-Fi comes up.
void leds_sparkle_step(void)
{
    static uint8_t life[RING_LED_MAX];            // per-pixel spark countdown
    const uint8_t  LIFE     = 48;                    // frames a spark lives
    const uint8_t  WHITE_AT = 40;                    // life > this -> white flash
    const int      MAXLIVE  = s_ring / 3;    // sparse: < half the ring

    int live = 0;
    for (int i = 0; i < s_ring; i++) if (life[i]) live++;

    for (int s = 0; s < 2 && live < MAXLIVE; s++) {  // spawn up to 2 fresh sparks
        int idx = esp_random() % s_ring;
        if (!life[idx]) { life[idx] = LIFE; live++; }
    }

    for (int i = 0; i < s_ring; i++) {
        if (life[i] > WHITE_AT) {                    // fresh: bright white flash
            uint8_t w = dim(255);
            px(ring_px(i), w, w, w);
        } else if (life[i]) {                         // aging: blue, fading out
            float t = (float)life[i] / WHITE_AT;      // 1..0
            px(ring_px(i),
                                0, dim((uint32_t)(70 * t)), dim((uint32_t)(255 * t)));
        } else {
            px(ring_px(i), 0, 0, 0);
        }
        if (life[i]) life[i]--;
    }
    for (int i = 0; i < s_mickey; i++)        // face stays dark
        px(mickey_px(i), 0, 0, 0);

    show();
}

// Button hold-cue: paint a solid color so the user sees which mode the hold is
// about to enter. Stage 1 = amber (program), 2 = blue (Wi-Fi setup), 0 = off.
void leds_hold_cue(int stage)
{
    uint8_t r = 0, g = 0, b = 0;
    if (stage == 1)      { r = dim(255); g = dim(90);  b = 0; }        // amber
    else if (stage == 2) { r = 0;        g = 0;        b = dim(255); } // blue
    for (int i = 0; i < s_total; i++)
        px(i, r, g, b);
    show();
}

// ---------------------------------------------------------------------------
// Idle: either fully off (faithful to Adafruit) or a slow blue "armed" breathe
// on the ring so the reader looks alive while it waits. Toggle in config.h.
// ---------------------------------------------------------------------------
// Runtime toggle for the idle glow; defaults to the IDLE_BREATHE compile flag.
static bool s_idle_on = (IDLE_BREATHE != 0);

void leds_set_idle_enabled(bool on)
{
    s_idle_on = on;
    if (!on) clear_all();      // go dark immediately
}

void leds_idle_step(void)
{
    if (!s_idle_on) {                        // glow off -> stay dark
        clear_all();
        return;
    }
    float breathe = 0.5f + 0.5f * sinf(s_idle_frame * IDLE_RATE);   // slow 0..1
    // Scale the chosen colour by the breathe curve, keeping the same dim
    // ceiling the blue default had (40/255) so a bright colour can't glare.
    float k = breathe * (40.0f / 255.0f);
    uint8_t r = dim((uint32_t)(s_idle_r * k));
    uint8_t g = dim((uint32_t)(s_idle_g * k));
    uint8_t b = dim((uint32_t)(s_idle_b * k));
    for (int i = 0; i < s_ring; i++)
        px(ring_px(i), r, g, b);
    for (int i = 0; i < s_mickey; i++)
        px(mickey_px(i), 0, 0, 0);
    show();
    s_idle_frame++;
}

// Idle, with something waiting: the ordinary breathe with an occasional spark
// laid ON TOP of it.
//
// An overlay rather than a replacement, and the distinction is the whole point.
// leds_sparkle_step() alone is what the device shows while it is joining Wi-Fi,
// so using it here would make a device with news indistinguishable from one
// that has lost the network - a worried-looking device instead of an inviting
// one (decision 1.9).
//
// Rarer and gentler than the Wi-Fi twinkle, too: this can run for days, and
// anything eye-catching enough to notice once is maddening by the third
// evening. No white flash, fading back into the glow it came from.
//
// Livelier and whiter than it first shipped (Ben, 8 Dec 2026). One pale-blue
// spark at a time read as part of the breathe ("I was looking for it and was
// having trouble telling it was sparkling"); two quick ones read as "a single
// white pixel that changes periodically". What he asked for is halfway to the
// boot twinkle - several at once - with each one fading in and out slowly
// inside the glow. So: up to a sixth of the ring at once (the boot twinkle
// allows a third), each living about 1.8 s on a smooth sin^2 swell, near-white
// at the peak. Still not the Wi-Fi twinkle: no white flash, no blue tail, and
// the breathe stays underneath. Tune here.
#define PEND_LIVE_DIV 6                         // at most s_ring / this at once
#define PEND_R 210                              // peak colour added to the glow:
#define PEND_G 215                              // near-white with a cool edge
#define PEND_B 235                              // (was 120/140/180, pale blue)
void leds_idle_pending_step(void)
{
    static uint8_t life[RING_LED_MAX];
    const uint8_t  LIFE  = 90;                 // frames a spark lives (~1.8 s at 20 ms)
    const int      SPAWN = 16;                 // 1-in-N frames spawns one
    const int      LIVE_MAX = (s_ring / PEND_LIVE_DIV) > 1 ? s_ring / PEND_LIVE_DIV : 1;

    // The glow underneath, unchanged - so the base look is identical and only
    // the spark is new.
    float breathe = 0.5f + 0.5f * sinf(s_idle_frame * IDLE_RATE);
    float k = s_idle_on ? breathe * (40.0f / 255.0f) : 0.0f;
    uint8_t br = dim((uint32_t)(s_idle_r * k));
    uint8_t bg = dim((uint32_t)(s_idle_g * k));
    uint8_t bb = dim((uint32_t)(s_idle_b * k));

    int live = 0;
    for (int i = 0; i < s_ring; i++) if (life[i]) live++;
    if (live < LIVE_MAX && (int)(esp_random() % SPAWN) == 0) {
        int idx = esp_random() % s_ring;
        if (!life[idx]) life[idx] = LIFE;
    }

    for (int i = 0; i < s_ring; i++) {
        if (life[i]) {
            // A sin^2 swell, so it eases out of the glow and sinks back with
            // no visible start or end - the triangle it had before read as a
            // pixel switching on. Added to the base colour, clamped: a spark
            // is the glow getting brighter, not a different colour on top.
            float t = (float)life[i] / LIFE;                  // 1..0
            float sn = sinf(3.14159265f * t);
            float e = sn * sn;
            uint32_t r = br + (uint32_t)(dim(PEND_R) * e);
            uint32_t g = bg + (uint32_t)(dim(PEND_G) * e);
            uint32_t b = bb + (uint32_t)(dim(PEND_B) * e);
            px(ring_px(i), r > 255 ? 255 : r, g > 255 ? 255 : g, b > 255 ? 255 : b);
            life[i]--;
        } else {
            px(ring_px(i), br, bg, bb);
        }
    }
    for (int i = 0; i < s_mickey; i++)
        px(mickey_px(i), 0, 0, 0);
    show();
    s_idle_frame++;
}

// ---------------------------------------------------------------------------
// Quiet hours: the sleepy state. See leds.h and docs/quiet-hours.md.
//
// The geometry is the whole trick, and it is measured in ANGLE AROUND THE RING
// rather than in height. Walking from the bottom, a pixel's theta runs 0..2pi;
// fold that to `a`, the angular distance from the bottom, which is 0 at the
// bottom and pi at the top and identical on both sides - so the two halves of
// the bowl always agree without a second buffer or a copy of the ring.
//
// The water is a BAND of constant angular width, centred at `ac`:
//
//     d = POOL_W - |a - ac|          > 0 inside the water
//
// At rest ac is 0, so the band is everything within POOL_W of the bottom -
// exactly a pool. A tap walks ac from 0 to pi, which lifts that pool off the
// bottom, runs it up BOTH sides at once and lands it as a cap at the top
// before it falls back the way it came.
//
// WHY ANGLE AND NOT HEIGHT, because this was written the other way first and
// the numbers below will look wrong to anyone expecting the old ones. Measured
// in height, a band of fixed thickness covers a different number of pixels
// depending on where it sits - widest at the bottom and the top, barely half
// that at the sides - so water thrown up the ring visibly SHRANK on the way and
// swelled again at the top. Pixel count is proportional to angle, so a band of
// fixed angular width lights the same number of pixels wherever it is. The
// splash conserves water by construction rather than by tuning, which is Ben's
// rule for it: going up the sides must not gain any.
//
// The same reasoning rescaled the constants. Near the resting waterline one
// unit of height is about 0.38 of a unit of angle, so the old height-based
// SOFT 0.07 and CREST 0.16 became 0.182 and 0.417 - the same physical softness
// written in the new units, NOT a change of feel.
//
// Two edges rather than one, and that is a gain: `near` measures distance from
// whichever edge is closer, so the pale crest tone now shows at the top AND
// bottom of the travelling band. It reads as a body of water; one tone reads
// as a lit arc.
//
// sin(theta) still says which side a pixel is on, which is what lets the water
// tilt - rocking is the band's centre sitting higher on one side than the
// other, and it is zero at the bottom and the top, so neither end steps.
//
// Everything here is drawn from scratch each frame from two numbers - the rock
// phase and the splash phase - so there is no state to get out of step, and a
// missed frame costs nothing.
// ---------------------------------------------------------------------------
#define SLOSH_RATE   0.021f     // ~6 s a full rock, at 20 ms frames
#define SLOSH_POOL   0.88f      // resting water: radians of ring either side of
                                // the bottom. Also the size of the cap when a
                                // splash lands on top, since the band keeps its
                                // width wherever it is
#define SLOSH_REACH  3.14159265f  // where a splash carries the band's centre.
                                // pi is the top; less stops it short
#define SLOSH_TILT   0.22f      // how far the rock lifts one side, in radians
#define SLOSH_SOFT   0.182f     // fade either side of an edge, so it glides
#define SLOSH_CREST  0.417f     // depth over which the pale second tone shows

static int s_sleepy_frame;
static int s_splash_t = -1;     // -1 = settled; else 0..RISE+FALL-1

static inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

void leds_sleepy_splash(void)
{
    s_splash_t = 0;             // restart the climb; a second tap re-throws it
}

bool leds_sleepy_busy(void)
{
    return s_splash_t >= 0;
}

void leds_sleepy_step(bool pending)
{
    static uint8_t life[RING_LED_MAX];       // sparkle countdown, dry arc only
    const uint8_t  LIFE  = 60;
    const int      SPAWN = 40;               // 1-in-N frames spawns one

    // How far up the ring the water has been thrown this frame: 0 is the
    // resting pool, 1 is the band centred on the top. Faster up than down.
    float thrown = 0.0f;
    if (s_splash_t >= 0) {
        float e = (s_splash_t < QUIET_SPLASH_RISE)
                    ? (float)s_splash_t / (float)QUIET_SPLASH_RISE
                    : 1.0f - (float)(s_splash_t - QUIET_SPLASH_RISE) / (float)QUIET_SPLASH_FALL;
        thrown = clamp01(e);
        if (++s_splash_t >= QUIET_SPLASH_RISE + QUIET_SPLASH_FALL) s_splash_t = -1;
    }

    float rock = sinf(s_sleepy_frame * SLOSH_RATE);          // -1..1
    const float k = (float)QUIET_LED_CEIL / 255.0f;          // half the day idle

    int live = 0;
    for (int i = 0; i < s_ring; i++) if (life[i]) live++;

    for (int i = 0; i < s_ring; i++) {
        int   step  = i - s_ring_bottom;
        if (step < 0) step += s_ring;
        float theta = 6.28318531f * (float)step / (float)s_ring;

        // Angular distance from the bottom: 0 at the bottom, pi at the top,
        // and the same on both sides, so the bowl fills symmetrically.
        float a  = (theta <= 3.14159265f) ? theta : 6.28318531f - theta;
        // The band's centre. The tilt term is zero at the bottom and the top,
        // so a rock lifts one side without either end stepping.
        float ac = SLOSH_REACH * thrown + SLOSH_TILT * rock * sinf(theta);

        float d    = SLOSH_POOL - fabsf(a - ac);             // > 0 = under water
        float wet  = clamp01((d + SLOSH_SOFT) / (2.0f * SLOSH_SOFT));
        float near = (d > 0.0f) ? 1.0f - clamp01(d / SLOSH_CREST) : 1.0f;

        // Two tones: a deep blue body, a paler crest where the water meets the
        // air. One colour reads as a lit arc; two read as a surface. `near`
        // measures from whichever EDGE is closer, so a thrown band is pale at
        // its underside as well as its top.
        float r = (20.0f  * near) * wet * k;
        float g = (30.0f  + 110.0f * near) * wet * k;
        float b = (255.0f) * wet * k;

        // A sparkle only ever lives in the DRY arc - outside the band, which
        // while a splash is travelling includes the emptied bottom as well as
        // the arc above it. That is what keeps "something is waiting" readable
        // at night without the device getting louder about it.
        if (pending) {
            if (life[i]) {
                float t = (float)life[i] / LIFE;
                float e = (t > 0.5f) ? (1.0f - t) * 2.0f : t * 2.0f;
                // Scaled by the QUIET ceiling, not by dim(). dim() is the day
                // brightness (LED_BRIGHTNESS 120/255), which put a sparkle at
                // about 70 against water peaking at 20 - three and a half
                // times the brightest thing on the ring, in a dark bedroom,
                // for something whose job is to say "there is something
                // waiting" quietly. Seen in the preview before it ever reached
                // hardware; Ben chose the ceiling.
                r += 100.0f * k * e; g += 120.0f * k * e; b += 150.0f * k * e;
                life[i]--;
            } else if (!live && d < -SLOSH_SOFT && (int)(esp_random() % SPAWN) == 0) {
                life[i] = LIFE;
                live    = 1;
            }
        } else if (life[i]) {
            life[i] = 0;                    // nothing waiting any more
        }

        px(ring_px(i),
           (uint8_t)(r > 255.0f ? 255.0f : r),
           (uint8_t)(g > 255.0f ? 255.0f : g),
           (uint8_t)(b > 255.0f ? 255.0f : b));
    }
    for (int i = 0; i < s_mickey; i++)      // face stays dark: the house is asleep
        px(mickey_px(i), 0, 0, 0);

    show();
    s_sleepy_frame++;
}

// The setting aid: one lit pixel at the configured bottom, everything else
// dark. Deliberately not dimmed to the sleepy ceiling - this is read across a
// room by somebody on the phone.
void leds_bottom_marker(void)
{
    for (int i = 0; i < s_ring; i++)
        px(ring_px(i), 0, 0, 0);
    px(ring_px(s_ring_bottom), dim(255), dim(255), dim(255));
    for (int i = 0; i < s_mickey; i++)
        px(mickey_px(i), 0, 0, 0);
    show();
}

