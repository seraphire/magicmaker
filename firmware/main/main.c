// ---------------------------------------------------------------------------
// Walt Disney World inspired MagicBand Reader - ESP32-S3
//
// Normal mode:  tap a card/'band -> play its sound + animation (or a random
//               one if the card isn't enrolled).
// Program mode: long-press the button to enter; short-press to audition the
//               next sound; tap a card to assign the current sound to it.
//               Assignments persist in NVS (survive power-off).
// ---------------------------------------------------------------------------
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_log.h"
#include "bootlog.h"
#include "mbedtls/bignum.h"   // crypto_warmup() - see its comment above app_main
#include "mbedtls/platform.h" // mbedtls_platform_set_calloc_free - see tls_calloc()
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"      // CONFIG_MM_TEST_ABORT_BEFORE_VALID only

#include "config.h"
#include "app.h"
#include "audio.h"
#include "leds.h"
#include "trigger.h"
#include "tags.h"
#include "store.h"
#include "sounds.h"
#include "media.h"
#include "bands.h"
#include "ota.h"
#include "assets.h"      // pack sync runs even when firmware updates are dormant
#include "namekeep.h"    // a People edit brings its names forward - see names_moved()
#include "needhelp.h"
#include "pending.h"
#include "special.h"
#include "quiet.h"
#include "countdown.h"
#include "telemetry.h"
#include "taplog.h"
#include "person.h"
#include "feeds.h"
#include "feedsync.h"
#include "remote.h"
#if WIFI_ENABLE
#include "appcfg.h"
#include "wifi.h"
#include "netdiag.h"
#include "portal.h"
#include "webota.h"
#if NTP_ENABLE
#include "ntp.h"
#endif
#endif
#if CLI_ENABLE
#include "cli.h"
#endif

static const char *TAG = "magicband";

// Cross-task boot state. Networking now runs on its own task so the device is
// interactive immediately, so the main loop reads these to react.
static volatile bool s_setup_mode    = false;  // came up in SoftAP setup mode -> LED cue
static volatile bool s_connecting    = false;  // joining home Wi-Fi -> keep the sparkle going
static bool          s_connect_line_owed = false; // Walt's "getting connected", after the radio settles
static bool          s_all_set_owed      = false; // Walt's "all set", once start-up checks finish
static volatile bool s_online_pending = false; // network task -> loop: play the "online" moment
static volatile bool s_media_stale    = false; // network task -> loop: rescan pak/, see app.h
static bool          s_quiet_boot    = false;  // this boot is a silent (manifest-OTA) reboot
static bool          s_boot_audio    = true;   // owner's "wake up audibly?" preference
static volatile bool s_boot_moment_done = false; // loop -> network task: greeting is over,
                                                 // the radio may transmit (see
                                                 // wait_out_the_boot_moment)

// Repeating the setup address to a phone that has joined but not found the page.
static int     s_visit_said   = 0;   // times said since this phone joined
static int64_t s_visit_due_us = 0;   // earliest time to say it again
static bool    s_visit_ending = false; // said; start the gap when the clip ends

// The assignable sound pool + per-sound animation now live in sounds.c (shared
// with the web band-manager so the two never drift). These shims keep the rest
// of this file reading exactly as before.
#define NUM_SOUNDS (sound_count())
static inline anim_id_t anim_for_sound(const char *sound) { return sound_anim(sound); }

// --- interrupting a moment --------------------------------------------------
// A moment (countdown clip and/or a band's sound + animation) used to run to
// completion with the main loop blocked, so a tap during a 7 s clip did nothing
// until it ended. Now the animations and the audio streamer both poll for a new
// tap and bail out.
//
// Guard: NFC_RETRIGGER_MS is a plain 1.5 s cooldown, not "the card left the
// field", so a band resting on the reader re-reads every 1.5 s. We therefore
// ignore the band whose moment is currently playing - only a *different* band
// interrupts. Otherwise a card left sitting there would cut off its own show.
static uint8_t s_current_uid[UID_LEN_MAX];  // band whose moment is playing
static uint8_t s_current_len = 0;
// A tap waiting to be handled: either one that arrived mid-moment, or one the
// web page injected. Volatile because the HTTP task now writes here too - it
// publishes the UID first and the flag last, and the main loop reads the flag
// first, so a half-written UID is never acted on.
static volatile uint8_t s_pending_uid[UID_LEN_MAX];
static volatile uint8_t s_pending_len = 0;
static volatile bool    s_pending     = false;

// Only the main loop owns the reader. leds_play() is also called from the CLI
// (the `countdown` tester), and polling the RC522 from that task would drive SPI
// concurrently with the scan loop - which wedges the bus. So the abort check is
// a no-op anywhere but the main task; CLI-triggered animations simply run to
// completion.
static TaskHandle_t s_main_task = NULL;

static bool moment_interrupted(void)
{
    if (s_main_task && xTaskGetCurrentTaskHandle() != s_main_task) return false;
    if (s_pending) return true;             // already latched one this moment

    uint8_t uid[UID_LEN_MAX], len = 0;
    if (!trigger_poll(uid, &len)) return false;

    // No same-UID check any more, and its absence is the point. trigger_poll()
    // now returns true only when a card ARRIVES on an empty reader, so a band
    // resting through its own show never gets here - which is what that check
    // was standing in for. Keeping it would block the case we want: lift the
    // same band, tap it again, and cut the clip short.

    for (int i = 0; i < (len < UID_LEN_MAX ? len : UID_LEN_MAX); i++) s_pending_uid[i] = uid[i];
    s_pending_len = len;
    s_pending     = true;
    audio_stop();                           // cut the clip; animation returns next frame
    ESP_LOGI(TAG, "Moment interrupted by a new tap");
    return true;
}

// True while a moment (sound + show) is on screen. Heavy work elsewhere waits on
// it: a TLS handshake at priority 5 landing on this loop's priority 1 stutters
// the animation, and the web page's poll backs off while it's set. See app.h.
static volatile bool s_moment_busy = false;

bool app_moment_busy(void) { return s_moment_busy; }

// remote.c's two heap-pressure signals - see app.h for what each means and
// why. Defined unconditionally (like app_moment_busy above) so remote.c
// never needs an #if WIFI_ENABLE around the call site; when WIFI_ENABLE is
// off, network_task() doesn't exist at all, so "the startup branch will
// never run" is true from boot and there is no housekeeping to be busy with.
#if WIFI_ENABLE
static volatile bool s_startup_checks_done = false;
#else
static volatile bool s_startup_checks_done = true;
#endif
static volatile bool s_housekeeping_busy   = false;

bool app_startup_checks_done(void) { return s_startup_checks_done; }

// A tap now gets the "too early" answer rather than its clip. Not in setup
// mode (a different screen entirely), and never past EARLY_WINDOW_MAX_MS, so a
// reader with no network still answers taps once it has given up waiting.
static bool too_early(void)
{
    if (s_startup_checks_done || s_setup_mode) return false;
    return esp_timer_get_time() < (int64_t)EARLY_WINDOW_MAX_MS * 1000;
}
bool app_housekeeping_busy(void)   { return s_housekeeping_busy; }

// Just the flag. The rescan itself happens on the main loop - see app.h for
// why it must not happen on the caller's task.
void app_media_mark_stale(void) { s_media_stale = true; }

// Queue a tap from the web page. Deliberately the same slot a real mid-moment
// tap uses, so the show runs on the main loop and takes the identical path -
// including being interrupted, or interrupting, exactly as a card would.
bool app_play_band(const uint8_t *uid, uint8_t len)
{
    if (s_pending) return false;              // one already waiting; don't stack
    if (len > UID_LEN_MAX) len = UID_LEN_MAX;
    for (int i = 0; i < len; i++) s_pending_uid[i] = uid[i];
    s_pending_len = len;
    s_pending     = true;                     // publish last - see the declaration
    return true;
}

// Play a sequence of clips back-to-back (a composed countdown phrase) with one
// animation over the whole thing. The audio queue streams them with no gap, and
// audio_is_playing() stays true until the last one ends. `rgb` is the colour
// that came with `anim` - a set's own script.json `show` block, or 0 for the
// routine's default; see countdown_build()/countdown_show_rgb().
// Returns whether anything actually PLAYED. Almost always true; false when the
// clip could not start at all (no memory for a decoder, a missing file), which
// is the difference between a special being spent and staying owed.
static bool celebrate_seq(char paths[][CD_PATH_MAX], int n, anim_id_t anim, uint32_t rgb)
{
    s_moment_busy = true;
    uint32_t started = audio_starts();
    for (int i = 0; i < n; i++) audio_play(paths[i]);

    if (anim == ANIM_PULSE) {
        // Driven by the sound rather than a script: no opening choreography,
        // just brightness following the voice for as long as it talks. The
        // level is read here rather than inside leds.c so the LED code stays
        // independent of the audio engine. `rgb` replaces PULSE_COLOR's amber
        // the same way it replaces every other routine's body colour.
        leds_pulse_reset();
        for (int guard = 0; audio_is_playing() && guard < 1500; guard++) {
            if (moment_interrupted()) break;
            leds_pulse_step(audio_level(), rgb ? rgb : PULSE_COLOR);
            vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
        }
    } else {
        leds_play_rgb(anim, rgb);
        for (int guard = 0; audio_is_playing() && guard < 1500; guard++) {
            if (moment_interrupted()) break;
            leds_sustain_step_rgb(anim, rgb);
            vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
        }
    }
    // Eased down rather than cut. A hard clear followed by the idle glow
    // breathing up from nothing reads as two separate events; the fade lets one
    // moment end. It's also the join between a band's sound and the countdown
    // that follows it, so this is what keeps that from being a blink.
    leds_fade_out();
    s_moment_busy = false;
    return audio_starts() != started;
}

// ---------------------------------------------------------------------------
// A tap's sound, started for certain before its show begins.
//
// Ben, 15 Sep 2026: "If we cannot immediately play on a tap, we should use
// that animation" - the swirl. Normally the audio task picks a clip up within a
// frame and this returns at once. If the clip could NOT start because its
// decoder did not fit in memory (a pack sync holding the heap, say - an MP3
// needs ~42 KB), the swirl runs while the same clip is retried, and the tap's
// own show follows the moment it plays.
//
// Decided by what actually happened - audio.c's start and failure counts -
// never by guessing at heap figures. Only a MEMORY failure retries: a missing
// or unreadable clip changes neither count, so it goes on exactly as before.
// Returns false only when the clip still would not start after SWIRL_GIVE_UP_MS.
// ---------------------------------------------------------------------------
#define START_WAIT_MS     300      // the audio task picks a clip up within ~12 ms
#define RETRY_EVERY_MS    500
#define SWIRL_GIVE_UP_MS  10000

// 1 = started, -1 = failed for lack of memory, 0 = neither seen in time.
static int wait_for_start(uint32_t ok0, uint32_t fail0, int ms)
{
    for (int t = 0; t < ms; t += 10) {
        if (audio_starts() != ok0)         return 1;
        if (audio_start_failures() != fail0) return -1;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return 0;
}

static bool play_or_swirl(const char *sound)
{
    uint32_t ok0 = audio_starts(), fail0 = audio_start_failures();
    audio_play(sound);
    if (wait_for_start(ok0, fail0, START_WAIT_MS) != -1) return true;

    ESP_LOGW(TAG, "'%s' could not start (no memory) - swirling and retrying", sound);
    leds_acquire();
    int64_t t0   = esp_timer_get_time();
    int64_t next = t0 + (int64_t)RETRY_EVERY_MS * 1000;
    bool started = false;
    while (esp_timer_get_time() - t0 < (int64_t)SWIRL_GIVE_UP_MS * 1000) {
        if (moment_interrupted()) break;           // a new tap is waiting; let it go
        leds_swirl_step(0);
        vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
        if (esp_timer_get_time() >= next) {
            ok0   = audio_starts();
            fail0 = audio_start_failures();
            audio_play(sound);
            // A failure reports within a few frames, so the comet barely pauses.
            if (wait_for_start(ok0, fail0, START_WAIT_MS) != -1) { started = true; break; }
            next = esp_timer_get_time() + (int64_t)RETRY_EVERY_MS * 1000;
        }
    }
    leds_release();
    if (started)
        ESP_LOGI(TAG, "'%s' started after %lld ms of swirl", sound,
                 (long long)((esp_timer_get_time() - t0) / 1000));
    else
        ESP_LOGE(TAG, "'%s' still could not start after %d s - giving up", sound,
                 SWIRL_GIVE_UP_MS / 1000);
    return started;
}

// Play a sound and run a chosen animation alongside it.
//
// The expansion lives here rather than at the call sites so every route into a
// moment gets it - a band's own sound, a random pick, and the boot greetings -
// and none can be forgotten later.
//
// Takes an ID ("chime") or a path ("/spiffs/Program/hello.wav"), told apart by
// the slash. Enrollments store ids so a theme can move the file underneath them;
// the boot prompts and the compiled defaults in tags.h are still literal paths,
// and there's no reason to churn them. Resolving both here means neither caller
// has to know which kind it holds.
//
// Then the variant expansion: "chime" plays chime or any chime-N beside it,
// chosen fresh on each tap. A name with no variants comes back untouched.
static void celebrate(const char *sound, anim_id_t anim)
{
    char resolved[CD_PATH_MAX];
    if (sound && sound[0] && !strchr(sound, '/')) {
        // A TAP ALWAYS MAKES A SOUND, and the chain that keeps that true lives
        // in sounds.c so the page can walk it without tapping anything.
        //
        // What used to be here was a RANDOM installed cue, and it was wrong in
        // a specific way worth remembering: it made a broken assignment sound
        // exactly like a working one. The device played something pleasant,
        // nothing looked broken, and "this card names a sound that is not
        // installed" was invisible forever - which is #57, and the reason the
        // fallback now has to be the same clip every time and has to be able to
        // say what happened.
        cue_why_t why = sound_resolve_cue(sound, resolved, sizeof(resolved));

        if (why == CUE_RANDOM) {
            // The one place a random cue is the correct answer: somebody chose
            // "surprise me". Same code as before, reached only on purpose now.
            // Groups and the open occasion packs' pool alike (sounds.h).
            int n = sound_random_count();
            const char *any = (n > 0) ? sound_random_path((int)(esp_random() % (uint32_t)n)) : NULL;
            if (!any) { ESP_LOGE(TAG, "'%s' asked for a random cue and none are installed", sound); return; }
            snprintf(resolved, sizeof(resolved), "%s", any);
            anim = anim_for_sound(resolved);
        } else if (why == CUE_FLOOR || why == CUE_THEME_DEFAULT) {
            // The stand-in brings its OWN animation rather than keeping the
            // band's. That is not tidiness - it is the only part of this a
            // person in the room can perceive. A card whose cue never arrived
            // now stops matching the card beside it, which is the difference
            // between somebody eventually asking why and nobody ever finding
            // out. The chain is fixed, so it looks wrong the same way each tap.
            ESP_LOGW(TAG, "cue '%s' %s (playing %s)", sound, sound_cue_why_text(why), resolved);
            anim = anim_for_sound(resolved);
        } else if (why == CUE_NONE) {
            // Not even chime. sys/ is protected by place rather than by name
            // (assets.c), so this is not a pack that misbehaved - it is a
            // device part-way through the v1 -> v2 filesystem migration, whose
            // floor has not landed yet. That device has no serial port and one
            // way of telling anyone anything, so it says the thing that is
            // audibly not a cue instead of finding something plausible to play.
            // Half a migration must not sound like a working reader.
            ESP_LOGE(TAG, "cue '%s' %s", sound, sound_cue_why_text(why));
            char seq[1][CD_PATH_MAX];
            snprintf(seq[0], CD_PATH_MAX, "%s", PROMPT_TRYAGAIN);
            celebrate_seq(seq, 1, ANIM_PULSE, 0);   // a voice, not a show
            return;
        }
        sound = resolved;
    }

    // The colour paired with THIS binding, if the owner kept the binding's own
    // animation. `anim` may already differ from sound_anim(sound) - a band
    // overridden to a different show, or the CUE_FLOOR/CUE_THEME_DEFAULT
    // rewrite above - and in either case the colour belonged to the binding
    // that was left behind, not to whatever plays now. Per-card colour is out
    // of scope (entry_t is unchanged); this is the one place that decision is
    // enforced, because it is the one place both values are in hand at once.
    uint32_t rgb = (anim == sound_anim(sound)) ? sound_rgb(sound) : 0;

    char pick[CD_PATH_MAX];
    sound_pick(sound, pick, sizeof(pick));
    sound = pick;

    ESP_LOGI(TAG, "Playing %s", sound);
    s_moment_busy = true;
    if (!play_or_swirl(sound)) {    // could not start even after waiting - see there
        leds_fade_out();
        s_moment_busy = false;
        return;
    }
    leds_play_rgb(anim, rgb);   // the choreographed show; sound plays on the audio task
    // If the clip is longer than the show, hold/continue the look until it ends
    // (e.g. be-our-guest ~7s vs a ~4.5s animation). Capped so a stuck "playing"
    // flag can't hang here.
    for (int guard = 0; audio_is_playing() && guard < 1500; guard++) {   // ~30s cap
        if (moment_interrupted()) break;
        leds_sustain_step_rgb(anim, rgb);
        vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
    }
    // Eased down rather than cut. A hard clear followed by the idle glow
    // breathing up from nothing reads as two separate events; the fade lets one
    // moment end. It's also the join between a band's sound and the countdown
    // that follows it, so this is what keeps that from being a blink.
    leds_fade_out();
    s_moment_busy = false;
}

// Compiled-in default enrollment for a UID (from tags.h); NULL if none.
// The compiled-in defaults in tags.h are 4-byte dev cards, so an EXACT length
// match is required. Comparing only the first four bytes would let a 7-byte
// card that happens to share them inherit a profile meant for a different card
// entirely - and a card matching by accident is indistinguishable, from the
// outside, from one that was deliberately enrolled.
static const tag_profile_t *find_tag(const uint8_t *uid, uint8_t len)
{
    if (len != 4) return NULL;
    const tag_profile_t *end = TAG_PROFILES + NUM_TAG_PROFILES;
    for (const tag_profile_t *p = TAG_PROFILES; p < end; p++)
        if (memcmp(p->uid, uid, 4) == 0) return p;
    return NULL;
}

// Resolve a tapped UID to a sound + animation. NVS (program-mode enrollments)
// wins over the compiled defaults in tags.h. Returns false if unenrolled.
static bool resolve_tag(const uint8_t *uid, uint8_t len,
                        const char **sound, anim_id_t *anim,
                        char *nvsbuf, size_t nvsbuf_sz)
{
    if (len < 4) return false;
    uint8_t a, kind = CARD_INFER;
    if (store_lookup(uid, len, &kind, nvsbuf, nvsbuf_sz, &a)) {
        // Only a CLIP card names a sound. RANDOM says so outright; THEME and
        // EVENT name something the COUNTDOWN reads, not the cue - so they fall
        // through here, get a random cue, and then a countdown that is theirs.
        // A theme card that went silent because its id is not a clip id would
        // read as a broken card.
        if (kind != CARD_CLIP || nvsbuf[0] == '\0') return false;
        *sound = nvsbuf;
        *anim  = (anim_id_t)a;
        return true;
    }
    const tag_profile_t *p = find_tag(uid, len);
    if (p) { *sound = p->sound; *anim = p->anim; return true; }
    return false;
}

// ---------------------------------------------------------------------------
// Program-mode button: long-press = enter/exit, short-press = next sound.
// ---------------------------------------------------------------------------
#if PROG_ENABLE
#define PROG_PRESSED (PROG_BUTTON_ACTIVE_LOW ? 0 : 1)
typedef enum { BTN_NONE, BTN_SHORT, BTN_LONG, BTN_VLONG } btn_evt_t;

static void prog_button_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PROG_BUTTON_GPIO,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = PROG_BUTTON_ACTIVE_LOW ? GPIO_PULLUP_ENABLE    : GPIO_PULLUP_DISABLE,
        .pull_down_en = PROG_BUTTON_ACTIVE_LOW ? GPIO_PULLDOWN_DISABLE : GPIO_PULLDOWN_ENABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    ESP_LOGI(TAG, "Program button on GPIO %d", PROG_BUTTON_GPIO);
}

// Current hold stage, for the LED cue: 0 = not holding past a threshold,
// 1 = past program threshold (amber).
static int s_hold_stage = 0;

// Classify a button press by how long it was held, on release: >3 s = BTN_LONG
// (program mode), a quick tap = BTN_SHORT. Classifying on release keeps the two
// actions from overlapping. While held, s_hold_stage tracks the threshold so
// the loop can paint a cue. (Setup/recovery is a separate gesture - the button
// held *through power-on*; see update_mode_held_at_boot.)
static btn_evt_t prog_button_poll(void)
{
    static bool    held = false;
    static int64_t t_down = 0;

    bool    pressed = (gpio_get_level(PROG_BUTTON_GPIO) == PROG_PRESSED);
    int64_t now     = esp_timer_get_time();

    if (pressed && !held) {
        held = true; t_down = now; s_hold_stage = 0;
    } else if (pressed && held) {
        int64_t dur = now - t_down;
        s_hold_stage = (dur > (int64_t)PROG_LONGPRESS_MS * 1000) ? 1 : 0;
    } else if (!pressed && held) {
        held = false; s_hold_stage = 0;
        int64_t dur = now - t_down;
        if (dur > (int64_t)PROG_LONGPRESS_MS * 1000) return BTN_LONG;   // program
        if (dur > (int64_t)PROG_DEBOUNCE_MS  * 1000) return BTN_SHORT;  // idle/audition
    } else {
        s_hold_stage = 0;
    }
    return BTN_NONE;
}

#if WIFI_ENABLE
// Setup/recovery gesture: the program button held *through power-on* (like a DFU
// combo). Sampled once at boot, before anything else touches the button. Blocks
// only while the button is actually down, and waits for release so the main loop
// doesn't then read the same press as a tap. Returns true if it was held past
// the threshold. Physical-presence gated: a plain boot never triggers it.
static bool update_mode_held_at_boot(void)
{
    if (gpio_get_level(PROG_BUTTON_GPIO) != PROG_PRESSED) return false;

    int64_t t0 = esp_timer_get_time();
    bool reached = false;
    // Wait out the hold, but cap the total time so a physically stuck/shorted
    // button can't hang boot forever. Past the cap we just stop waiting and boot
    // (into the harmless, recoverable setup mode if the threshold was reached).
    while (gpio_get_level(PROG_BUTTON_GPIO) == PROG_PRESSED) {
        int64_t held = esp_timer_get_time() - t0;
        if (!reached && held > (int64_t)UPDATE_MODE_HOLD_MS * 1000) {
            reached = true;
            leds_hold_cue(2);          // solid blue: "you've held long enough"
            audio_play(PROMPT_RELEASE_SETUP);   // "release the button to enter setup"
        }
        if (held > 10LL * 1000 * 1000) break;   // safety cap (~10 s): stuck button
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (reached) leds_off();
    return reached;
}
#endif
#endif // PROG_ENABLE

#if WIFI_ENABLE
// Boot-time provisioning, three outcomes (see net_state_t):
//   NET_ONLINE   - joined the saved home network; LAN config server running.
//   NET_SETUP_AP - button held at boot, or no creds: SoftAP + full setup portal.
//   NET_OFFLINE  - provisioned but couldn't join right now: run offline, keep
//                  retrying in the background (auto-recovers). NOT the setup AP.
// Never blocks the scanner from starting.
// How the network came up at boot.
typedef enum { NET_ONLINE, NET_SETUP_AP, NET_OFFLINE } net_state_t;

// Bring up the LAN services once we hold an IP: the .local name, the config
// server, and a clock sync. Called on an immediate join, or later by the network
// task if the device joined only after a delayed (background) reconnect.
static void online_setup(const device_config_t *cfg)
{
    ESP_LOGI(TAG, "Online as '%s'.", cfg->device_name);
    wifi_start_mdns(cfg->device_name);         // <name>.local
    portal_start(false);                       // LAN config only (upload locked)
    remote_start();                            // no-op unless CONFIG_MM_REMOTE_SUPPORT=y
                                                // AND policy allows a socket - see remote.c
#if NTP_ENABLE
    if (ntp_sync(NTP_SYNC_TIMEOUT_MS)) {       // set the clock (best-effort)
        ntp_remember_now();                    // fresh and authoritative: bank it
        needhelp_clear(HELP_NO_CLOCK);         // ours only - a pack floor is still a pack floor
    } else {
        // No network time. Fall back to the last date we were sure of rather
        // than running with none: a countdown without a date is not degraded,
        // it is absent - the device plays cue sounds and looks perfectly
        // healthy while the thing it exists for has quietly stopped (#63).
        ntp_seed_from_memory();
    }
#endif
}

static net_state_t provision(bool setup_mode)
{
    device_config_t cfg;
    appcfg_load(&cfg);
    wifi_init();

    if (!setup_mode && appcfg_has_wifi(&cfg)) {
        if (wifi_connect_sta(cfg.wifi_ssid, cfg.wifi_password, WIFI_STA_TIMEOUT_MS)) {
            // Joined under the router's own capitals: keep that spelling, so
            // the page shows the real name and the next boot needs no fixing.
            const char *air = wifi_diag()->on_air;
            if (air[0] && strcmp(air, cfg.wifi_ssid) != 0) {
                snprintf(cfg.wifi_ssid, sizeof(cfg.wifi_ssid), "%s", air);
                appcfg_save(&cfg);
                ESP_LOGI(TAG, "saved the network name as the router spells it: '%s'", air);
            }
            online_setup(&cfg);
            return NET_ONLINE;
        }
        // Provisioned but couldn't join right now (router down at power-on, out of
        // range, ...). Don't trap in the setup AP over a possibly-transient miss:
        // stay usable OFFLINE, keep retrying in the background (auto-recovers when
        // Wi-Fi returns), and tell them how to redo setup on purpose.
        // Write the diagnosis down BEFORE anything else. From here the device
        // stays offline and unreachable, and the only way anyone gets a look at
        // it is a reboot into setup mode - which is precisely what destroys the
        // RAM holding it.
        netdiag_save();
        ESP_LOGW(TAG, "Home Wi-Fi join failed - staying offline and retrying");
        audio_play(PROMPT_WIFI_TROUBLE);
        wifi_keep_retrying();
        return NET_OFFLINE;
    }

    ESP_LOGI(TAG, "%s - opening setup access point",
             setup_mode ? "Setup requested (button held at boot)"
                        : "No Wi-Fi configured");

    // AP SSID follows the device name (rename it with the `set-name` CLI cmd);
    // the -<id> keeps two same-named units distinct. Changing the name yields a
    // brand-new SSID, which is also the reliable way to dodge a phone's cached
    // "this network has no captive portal" verdict.
    // Look around before the AP goes up, while the radio can still be a
    // station. Once the SoftAP is running, a scan would drag the channel away
    // from the phone that is connected to it - and that phone is the only way
    // anybody is reading this device at all.
    //
    // Worth the ~2 s it adds to setup: the question that brings someone here is
    // "why won't it join my network", and half the time the answer is that the
    // network is not on 2.4 GHz air, which this and only this can say.
    //
    // BUT NOT ON A FIRST BOOT. That question presupposes a network somebody
    // asked for, and a device with no credentials saved has not asked for one -
    // so on a virgin board this is ~1.8 s of ACTIVE transmit across eleven
    // channels in aid of a question nobody posed. On Ben's bench, 24 Nov 2026,
    // that was the transmit that collapsed the rail four seconds into every
    // boot, forever: see wait_out_the_boot_moment() for the trace.
    //
    // The SoftAP does not need it either - wifi.c pins the AP to channel 1, so
    // nothing here is surveying for a quiet channel. Testing wifi_ssid[0]
    // rather than appcfg_has_wifi(): the scan wants a NAME to look for, and an
    // open network (SSID, no password) has one.
    if (cfg.wifi_ssid[0]) {
        wifi_scan_report(cfg.wifi_ssid);
    } else {
        ESP_LOGI(TAG, "first-time setup: skipping the survey scan - no network "
                      "has been asked for yet, and the AP is fixed to channel 1");
    }

    char ap_ssid[33];   // Wi-Fi SSIDs cap at 32 bytes; bound the name portion
    snprintf(ap_ssid, sizeof(ap_ssid), "%.20s-%s-Setup", cfg.device_name, wifi_device_id());
    wifi_start_ap(ap_ssid);
    portal_start(true);                            // full setup portal + firmware upload
    return NET_SETUP_AP;
}

// Provisioning runs on its own task so app_main can start the interactive loop
// immediately (no more blocking ~15 s on a weak join). Needs a generous stack:
// the NTP HTTP-Date fallback does TLS. On a home-network join it flags the loop
// to play the "online" moment; otherwise provision() opens the setup AP.
static bool s_net_setup_arg = false;

// Auto-update on boot is DORMANT until a real manifest URL is configured: the
// compiled default points at example.com, so skip that (and an empty URL). This
// makes "set a real manifest URL in setup" the on-switch - the gift never
// self-updates until you're ready to publish for it.
static bool manifest_configured(const char *url)
{
    return url && url[0] && !strstr(url, "example.com");
}

// Fetch the manifest and apply any newer firmware + media. Silent, and safe
// unattended because a bad image auto-reverts (rollback, ota_mark_valid). Reboots
// (quietly) if firmware was installed. No-op unless a real manifest host is set.
// `verify` asks for the audio pack to be checked against what is really on
// flash rather than trusting the recorded pack version. True at boot, false on
// the routine cycle.
//
// The version alone can only answer "is this the same manifest?", never "do the
// files still match it" - so a sound deleted or corrupted on the device is
// invisible to it, forever. On a reader in someone else's house nobody is going
// to type `sync-media`, so the only chance to notice is a check the device
// makes itself. Boot is the right place: reboots are rare, it costs about nine
// seconds of hashing, and it lets the thing quietly repair itself.
// Returns true if the check actually ran (whether or not it found/installed
// anything), false if it was skipped because remote support hadn't released
// its memory in time (ota_update_from_manifest()/assets_sync_pack() returned
// ESP_ERR_REMOTE_BUSY - see remote.h). The caller (network_task) uses this to
// retry soon instead of waiting a full housekeeping period.
// --- a People edit should not wait six hours for its names ------------------
// The pack sync keeps only the name clips somebody here is called (namekeep.h),
// so adding Joe on the People page means his clips are still on the server. The
// periodic check would fetch them - up to HOUSEKEEP_PERIOD_MS later. Instead the
// housekeeping sleep looks once a minute at who the device knows, and when the
// set has moved since the last check it runs the check now.
//
// Polled, not hooked: people, addresses, occasions and cards are written from
// the page, the console, feeds and imports, and one comparison here covers
// every writer without any of them having to remember to call anything.
// Compared against the set the LAST CHECK saw, whatever that check's outcome -
// a pack host that is down must not turn this into a fetch every minute; the
// ordinary cycle retries it.
//
// Under the heavy lock, because namekeep's set is shared with a sync running on
// another task (the console's sync-media, the page's Fetch). Busy: skip a turn.
static char s_names_fp[17];

static bool names_read(char out[17])
{
    if (!assets_heavy_lock(0)) return false;
    namekeep_refresh();
    namekeep_fingerprint(out);
    assets_heavy_unlock();
    return true;
}

static void names_note(void)
{
    char fp[17];
    if (names_read(fp)) memcpy(s_names_fp, fp, sizeof(fp));
}

static bool names_moved(void)
{
    char fp[17];
    if (!names_read(fp)) return false;
    return strcmp(fp, s_names_fp) != 0;
}

// What one check_for_updates() found, for the Advanced page's "Check now"
// buttons (app_check_request below). The scheduled callers pass NULL.
typedef struct {
    bool      fw_on;          // a real manifest is set, so firmware was checked
    esp_err_t r;              // the manifest check's, or the pack sync's, result
    bool      pack_tried;     // pack-only path: a pack address was set
    int       pack_n;         // pack-only path: files updated
    bool      pack_deferred;  // pack-only path: needs newer firmware
} cfu_out_t;

static bool check_for_updates(const char *why, bool verify, cfu_out_t *out);

// --- "Check now" from the Advanced page ------------------------------------
// The scheduled check runs every HOUSEKEEP_PERIOD_MS (6 h). Two buttons on the
// Advanced page bring it forward instead of making a person wait it out. They
// do NOT run anything of their own: the HTTP handler only records what was
// asked and pokes this task, and the network task then runs the very same
// check_for_updates() / feedsync code the schedule does, on the same task,
// under the same s_housekeeping_busy + remote hand-off. So the OTA path - the
// manifest, the sha256 and signature checks, the rollback refusal, the
// pending-image confirmation - is exactly the one a scheduled check takes.
//
//   packs:    the audio pack (checked file by file, as any person-asked sync
//             is - see assets_sync_pack) and then every subscribed feed.
//   firmware: the full scheduled check - manifest, firmware if newer, and the
//             pack on its way past. Reboots silently if it installs.
//   feeds:    every subscribed feed and nothing else. The page asks for this
//             right after a subscription, so the new calendar's dates arrive
//             now instead of at the next scheduled check - without re-checking
//             the whole audio pack file by file on the way.
static TaskHandle_t s_net_task;
static volatile uint8_t s_chk_pending;   // APP_CHECK_* bits, read+cleared by the network task
static struct {
    volatile bool busy;
    const char * volatile stage;
    int64_t started;
    uint8_t what, last_what;
    bool    last_ok;
    char    msg[200];
} s_chk;

static void check_note(bool ok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_chk.msg, sizeof(s_chk.msg), fmt, ap);
    va_end(ap);
    s_chk.last_ok = ok;
    s_chk.last_what = s_chk.what;
}

int app_check_request(uint8_t what)
{
    what &= (APP_CHECK_PACKS | APP_CHECK_FIRMWARE | APP_CHECK_FEEDS);
    if (!what) return APP_CHECK_ERR_ARG;
    if (!s_net_task || !wifi_is_connected()) return APP_CHECK_ERR_OFFLINE;
    // The boot check covers both; asking during it would only run them twice.
    if (!s_startup_checks_done) return APP_CHECK_ERR_STARTING;
    if (s_chk.busy || s_chk_pending || s_housekeeping_busy) return APP_CHECK_ERR_BUSY;
    s_chk.busy    = true;            // set here, so the page's next poll sees it at once
    s_chk.what    = what;
    s_chk.stage   = "waiting for the reader to be free";
    s_chk.started = esp_timer_get_time();
    s_chk_pending = what;
    xTaskNotifyGive(s_net_task);
    return APP_CHECK_OK;
}

void app_check_status(app_check_status_t *o)
{
    memset(o, 0, sizeof(*o));
    o->busy = s_chk.busy;
    o->what = s_chk.busy ? s_chk.what : 0;
    const char *st = s_chk.stage;
    o->stage = (s_chk.busy && st) ? st : "";
    o->secs = s_chk.busy ? (int)((esp_timer_get_time() - s_chk.started) / 1000000) : 0;
    o->last_what = s_chk.last_what;
    o->last_ok = s_chk.last_ok;
    snprintf(o->msg, sizeof(o->msg), "%s", s_chk.msg);
}

static void check_feeds_now(bool ok, const char *line);

static void check_packs_now(void)
{
    device_config_t cfg;
    appcfg_load(&cfg);
    const char *pack_url = appcfg_assets_url(&cfg);
    char line[96] = "";
    bool ok = true;
    if (pack_url[0]) {
        s_chk.stage = "checking the audio pack";
        int n = 0;
        bool deferred = false;
        ESP_LOGI(TAG, "asked pack check (%s): %s", appcfg_channel_name(&cfg), pack_url);
        // true: a person asked, so check every file, not just the version.
        esp_err_t r = assets_sync_pack(pack_url, FW_VERSION, &n, &deferred, true);
        if (r == ESP_ERR_REMOTE_BUSY) {
            check_note(false, "The reader is busy with another sync. Try again in a minute.");
            return;
        }
        ok = (r == ESP_OK);
        if (deferred)      snprintf(line, sizeof(line), "The pack needs firmware %s, so it was held back.", assets_pack_requires());
        else if (!ok)      snprintf(line, sizeof(line), "Fetched %d pack file(s), but some failed.", n);
        else if (n > 0)    snprintf(line, sizeof(line), "Fetched %d new pack file(s).", n);
        else               snprintf(line, sizeof(line), "The audio pack is up to date.");
    } else {
        snprintf(line, sizeof(line), "No pack address is set.");
    }
    names_note();
    check_feeds_now(ok, line);
}

// The feeds half of check_packs_now(), and all of an asked feeds-only check.
// `line` is what came before it in the message ("" for feeds alone).
static void check_feeds_now(bool ok, const char *line)
{
    s_chk.stage = "checking the feeds";
    int nf = feeds_count();
    int applied = nf > 0 ? feedsync_refresh_all(false) : 0;
    // A check-in, if one is due - and one is due straight after somebody
    // switched check-ins on from the page (feedsync_report_soon()), which is
    // how they get to see it work today rather than tomorrow.
    feedsync_report_if_due();
    check_note(ok, "%s%s%s", line, line[0] ? " " : "",
               nf == 0       ? "No feeds to check." :
               applied == 0  ? "Feeds: nothing new." : "Feeds: updated.");
    if (applied > 0)
        snprintf(s_chk.msg + strlen(s_chk.msg), sizeof(s_chk.msg) - strlen(s_chk.msg),
                 " (%d)", applied);
}

static void check_firmware_now(void)
{
    s_chk.stage = "asking the update server";
    cfu_out_t o;
    // false: the routine pass - firmware is what was asked about, and the pack
    // still follows if its version moved. Reboots from inside on an install.
    bool ran = check_for_updates("asked", false, &o);
    names_note();
    if (!ran) {
        check_note(false, "The reader is busy with another sync. Try again in a minute.");
    } else if (!o.fw_on) {
        check_note(false, "Firmware updates are not switched on for this reader (no update address is set).");
    } else if (o.r == ESP_OK) {
        check_note(true, "Firmware is up to date (running %s; the server offers %s).",
                   FW_VERSION, ota_last_offered()[0] ? ota_last_offered() : "?");
    } else {
        check_note(false, "The update check did not finish cleanly (%s). It will try again on its own; "
                          "the log on the console says why.", esp_err_to_name(o.r));
    }
}

static void run_asked_checks(void)
{
    uint8_t what = s_chk_pending;
    s_chk_pending = 0;
    // Same rule as the startup check: don't land a TLS handshake on a moment.
    for (int i = 0; i < 120 && app_moment_busy(); i++) vTaskDelay(pdMS_TO_TICKS(100));
    s_housekeeping_busy = true;
    remote_heavy_work_begin();               // same hand-off as the scheduled pass
    if      (what & APP_CHECK_FIRMWARE) check_firmware_now();
    else if (what & APP_CHECK_PACKS)    check_packs_now();
    else                                check_feeds_now(true, "");
    s_housekeeping_busy = false;
    s_chk.stage = NULL;
    s_chk.busy = false;
}

// Sleep `ms`, a minute at a time, waking early when the names moved (HK_NAMES)
// or when the page asked for a check (HK_ASKED - app_check_request).
enum { HK_TIMER, HK_NAMES, HK_ASKED };
static int housekeep_sleep(int ms, bool watch)
{
    const int slice = 60 * 1000;
    while (ms > 0) {
        int d = ms < slice ? ms : slice;
        // A notify cuts the slice short; anything else is a full slice.
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(d));
        if (watch && s_chk_pending) return HK_ASKED;
        ms -= d;
        if (watch && ms > 0 && names_moved()) {
            ESP_LOGI(TAG, "the people here changed - checking the pack for their names now");
            return HK_NAMES;
        }
    }
    return HK_TIMER;
}

static bool check_for_updates(const char *why, bool verify, cfu_out_t *out)
{
    cfu_out_t dummy;
    if (!out) out = &dummy;
    memset(out, 0, sizeof(*out));

    device_config_t cfg;
    appcfg_load(&cfg);                     // re-read each time: picks up a newly-set URL

    // Re-derive the config-shaped notices on the way past. Here because this
    // is the only thing that runs periodically on a device in someone else's
    // house: the trip-length question has to be able to get LOUDER as the
    // date approaches, and nothing else would ever look again.
    needhelp_review_config(&cfg);

    if (manifest_configured(appcfg_ota_url(&cfg))) {
        bool installed = false;
        ESP_LOGI(TAG, "%s update check (%s): %s", why,
                 appcfg_channel_name(&cfg), appcfg_ota_url(&cfg));
        // Syncs the audio pack too, on its way past.
        out->fw_on = true;
        esp_err_t r = ota_update_from_manifest(appcfg_ota_url(&cfg), FW_VERSION, &installed, verify);
        out->r = r;
        if (installed) {
            ESP_LOGW(TAG, "firmware updated (%s) - rebooting (silent)", why);
            if (out != &dummy)         // a person is watching the page: say why it is about to drop
                check_note(true, "Installed firmware %s. The reader is restarting into it now.",
                           ota_last_offered());
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();                 // quiet_boot was set by the update path
        }
        return r != ESP_ERR_REMOTE_BUSY;
    }

    // Firmware updates are dormant (manifest still the example.com placeholder),
    // but the audio pack has its OWN on-switch and must not inherit this one.
    //
    // These are two separate documents at two separate URLs, with two separate
    // reasons to be turned on. Leaving the pack behind the firmware gate meant a
    // device could have assets_url set and a reachable host and still never
    // sync a thing - the exact configuration a gift ships in, since dormant
    // firmware updates are the point of that default.
    //
    // Through appcfg_assets_url, never cfg.assets_url: the pack follows the same
    // channel the firmware does, so a beta unit gets the beta pack (#40).
    const char *pack_url = appcfg_assets_url(&cfg);
    if (pack_url[0]) {
        int  n = 0;
        bool deferred = false;
        ESP_LOGI(TAG, "%s pack check (%s): %s", why, appcfg_channel_name(&cfg), pack_url);
        // assets_sync_pack raises and clears the "needs a person" state itself,
        // so every caller of it agrees - see the note at the top of assets.c.
        esp_err_t r = assets_sync_pack(pack_url, FW_VERSION, &n, &deferred, verify);
        out->pack_tried = true;
        out->r = r;
        out->pack_n = n;
        out->pack_deferred = deferred;
        if (r == ESP_ERR_REMOTE_BUSY) return false;
        if (r != ESP_OK)
            ESP_LOGW(TAG, "pack sync incomplete - will retry next cycle");
        else if (deferred)
            ESP_LOGW(TAG, "pack held back: needs firmware %s", assets_pack_requires());
        else if (n > 0)
            ESP_LOGI(TAG, "pack: %d file(s) updated", n);
    }
    return true;
}

// --- don't transmit while the greeting is lit --------------------------------
// Ben's bench, 24 November 2026. A newly built unit on a 500 mA USB-A hub port
// brownout-looped forever, and the log says exactly which of the three loads
// was the straw - it ran two and a half seconds with the strip and the amp both
// drawing, and died on the radio's first real transmit:
//
//     1792 ms   81 NeoPixels live, gold fill, cap already latched at 96/255
//     2012 ms   walt-welcome.mp3 - amp drawing
//     4182 ms   survey scan: active TX across eleven channels
//     4312 ms   SoftAP up, beacons transmitting
//    ~4400 ms   "Brownout detector was triggered" -> RTC_SW_SYS_RST -> again
//
// It never escaped because it died 100 ms after the setup portal came up, so
// nobody could ever reach 192.168.4.1 to configure it out of the loop.
//
// This does NOT make a starved rail adequate - nothing in firmware can, and the
// brownout cap in leds.c already says so. What it buys is sequencing: the three
// big loads stop landing in the same four seconds. A unit that would have
// looped unreachable instead comes up, holds its console, and can be talked to.
// That is the difference between a bench problem and a brick.
static void wait_out_the_boot_moment(void)
{
    const int64_t start    = esp_timer_get_time();
    const int64_t deadline = start + (int64_t)BOOT_RADIO_HOLD_MAX_MS * 1000;

    // TWO conditions, and the order matters. s_boot_moment_done first, because
    // this task is created BEFORE app_main reaches the greeting - without it we
    // would sail straight past a moment that has not begun yet and change
    // nothing. Then audio_is_playing(), because the last prompt of the sequence
    // is fired asynchronously and outlives the block that started it.
    while (!(s_boot_moment_done && !audio_is_playing())) {
        if (esp_timer_get_time() >= deadline) {
            ESP_LOGW(TAG, "boot moment still running after %d ms - bringing the "
                          "radio up anyway rather than stay unreachable",
                     BOOT_RADIO_HOLD_MAX_MS);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    int ms = (int)((esp_timer_get_time() - start) / 1000);
    if (ms >= 100)                       // a quiet boot waits ~0 ms; don't log that
        ESP_LOGI(TAG, "held the radio %d ms for the boot moment", ms);
}

static void network_task(void *arg)
{
    (void)arg;
    wait_out_the_boot_moment();
    net_state_t st = provision(s_net_setup_arg);
    s_setup_mode = (st == NET_SETUP_AP);
    s_connecting = false;                  // done attempting -> stop the sparkle

    if (st == NET_SETUP_AP) {
        // This branch never reaches the startup-checks code below (the task
        // exits here), so say so now rather than leaving remote.c waiting on
        // a signal that was never coming - see app_startup_checks_done() in
        // app.h. Moot in practice (remote_start() only ever runs from
        // online_setup(), which AP mode never calls), but cheap insurance.
        s_startup_checks_done = true;
        s_net_task = NULL;           // app_check_request() must not notify a deleted task
        vTaskDelete(NULL); return;   // AP: no housekeeping
    }

    // Online now (services up), or offline-and-retrying (services deferred until a
    // background reconnect lands).
    bool services_up = (st == NET_ONLINE);
    if (services_up && !s_quiet_boot && s_boot_audio && !quiet_now())
        s_online_pending = true;
    bool startup_checked = false;
    int  wake = HK_TIMER;             // what ended the last housekeep_sleep()
    bool verify_owed = false;         // full pack walk not yet run this boot

    // Monitor + housekeeping for the long haul (months to the trip). While
    // offline we poll often for a (re)connect; once up we relax to the 6h period,
    // re-syncing the drifting clock (no RTC) and re-checking for updates each cycle.
    for (;;) {
        // Default for this pass; either branch below may shorten it to 60s if
        // its check_for_updates() was skipped (remote hadn't released memory
        // in time) rather than actually run - a skip must retry soon, not
        // wait out a full 6h housekeeping period.
        int delay_ms = (services_up && startup_checked)
                       ? (verify_owed ? VERIFY_DELAY_MS : HOUSEKEEP_PERIOD_MS) : 30000;
        if (wifi_is_connected()) {
            if (!services_up) {            // joined only after a delayed reconnect
                device_config_t cfg;
                appcfg_load(&cfg);
                online_setup(&cfg);
                services_up = true;
                if (!s_quiet_boot && s_boot_audio && !quiet_now())
                    s_online_pending = true;                    // "online" moment
            }
            if (!startup_checked) {
                // Wait for the boot moment to actually finish, rather than
                // guessing at it. The old fixed 4 s was tuned to the audio -
                // operational.wav is ~2.1 s - but the "online" moment is
                // animation-bound: ANIM_CELEBRATE runs ~4.5 s. So the sleep
                // expired mid-show and the TLS handshake landed on top of it,
                // stuttering the green ring. Capped so a wedged moment can't
                // hold the update check off forever.
                // Pending counts as busy. This task is what SETS
                // s_online_pending, and the main loop only turns that into a
                // moment on its next pass - so checking "busy" alone finds
                // nothing running yet and sails straight through, which is
                // exactly what it did: the check fired 480 ms into the show.
                for (int i = 0; i < 120 && (s_online_pending || app_moment_busy()); i++)
                    vTaskDelay(pdMS_TO_TICKS(100));
                vTaskDelay(pdMS_TO_TICKS(500));    // let the last frame land

                // Set for the whole check_for_updates+feedsync_tick pair - see
                // app_housekeeping_busy() in app.h. check_for_updates() may
                // esp_restart() partway through (firmware install); that's
                // fine, the flag doesn't need clearing on a path that reboots.
                s_housekeeping_busy = true;
                remote_heavy_work_begin();   // end any live remote session/socket
                                              // before this heap-heavy pair runs -
                                              // see remote.h; return value not
                                              // checked here, check_for_updates()
                                              // guards its own heavy calls (ota.c,
                                              // assets.c) individually.
                // Trust the pack version, as the periodic check does. Walking
                // every file at power-on took ~35 s of downloads and filesystem
                // work right when people first tap - that is what stuttered.
                // The full walk still happens, a few minutes later (below).
                bool ran = check_for_updates("startup", false, NULL);
                names_note();

                // The calendars, after the bank. Order matters both ways round:
                // a feed can name a theme whose audio arrives in the pack, and
                // the telemetry destination arrives from a feed record rather
                // than compiled in - so the refresh has to precede the report,
                // and feedsync_tick does them in that order. Internally rate
                // limited, so calling it from both branches costs nothing.
                feedsync_tick("startup");
                s_housekeeping_busy = false;
                if (ran) {
                    startup_checked = true;
                    verify_owed = true;              // the full file walk, later
                    delay_ms = VERIFY_DELAY_MS;
                    s_startup_checks_done = true;   // remote.c's gate - see app.h;
                                                     // becomes true only once the
                                                     // check actually ran (or we're
                                                     // in AP mode - see above)
                } else {
                    ESP_LOGI(TAG, "startup update check skipped (remote busy) - retrying in 60s");
                    delay_ms = 60000;
                }
            } else if (wake == HK_ASKED) {
                ESP_LOGI(TAG, "housekeeping: checking now, as asked from the page");
                run_asked_checks();
            } else {
                ESP_LOGI(TAG, "housekeeping: re-sync clock + check updates");
                // Same flag, same reason, for the periodic cycle - including
                // the ntp_sync() right below, which is part of this same
                // heap-pressure window (TLS handshake for the HTTP-Date
                // fallback, on a device that may also be mid-pack-sync).
                s_housekeeping_busy = true;
                remote_heavy_work_begin();   // same hand-off as the startup branch above
#if NTP_ENABLE
                ntp_sync(NTP_SYNC_TIMEOUT_MS);     // correct clock drift
#endif
                // Remember roughly when we are, so a power cut with no network
                // doesn't leave the device with no date at all (#63). Here
                // rather than on the tap path: this is a flash write.
                ntp_remember_now();
                // Routine: trust the pack version. Except once per boot, a few
                // minutes after start-up, when every file is checked against
                // the pack - what start-up used to do, moved out of the way.
                bool verify = verify_owed && wake == HK_TIMER;
                if (verify) ESP_LOGI(TAG, "housekeeping: full pack check (once per boot)");
                bool ran = check_for_updates(verify ? "verify" : wake == HK_NAMES ? "names" : "periodic",
                                             verify, NULL);
                if (ran && verify) verify_owed = false;
                names_note();
                feedsync_tick("periodic");
                s_housekeeping_busy = false;
                if (!ran) {
                    ESP_LOGI(TAG, "periodic update check skipped (remote busy) - retrying in 60s");
                    delay_ms = 60000;
                }
            }
        }
        // Asked for, but the pass above could not run it (Wi-Fi dropped in
        // between): say so, or the page waits on a check that never comes.
        if (s_chk_pending) {
            s_chk_pending = 0;
            check_note(false, "The reader lost its Wi-Fi before it could check. Try again once it is back.");
            s_chk.stage = NULL;
            s_chk.busy = false;
        }
        wake = housekeep_sleep(delay_ms, services_up && startup_checked);
    }
}
#endif // WIFI_ENABLE

// The first RSA/ECC bignum multiply of a boot - i.e. the first TLS handshake -
// takes the MPI hardware lock, and newlib creates that lock lazily on first
// acquire: a FreeRTOS mutex queue (~100 B) that then lives for the rest of the
// boot by design. Nobody leaks it. The problem is WHERE it is born: during a
// handshake, when the heap is at its most fragmented, so it can land in the
// middle of the largest free region and cut it in two.
//
// Measured on magic2, 17 Sep 2026: after a wss session was torn down, that one
// block held the largest free block at 31,732 B for the rest of the boot. The
// gate that decides whether a TLS connection may be opened wants 40,960, so
// remote support never reconnected until the device was rebooted - and an MP3
// clip needs ~42-44 KB in one block, so taps fell back to the swirl too.
//
// So claim it here, at the top of app_main, while the heap is still clean: the
// mutex is born low, every later handshake finds it already there, and no
// permanent RAM is added (the same ~100 B is paid today, just later and in a
// worse place). One multiply of two 512-bit numbers is enough to reach the
// hardware path; operands this size never take mbedtls's software failover.
static void crypto_warmup(void)
{
    mbedtls_mpi a, b, r;
    mbedtls_mpi_init(&a); mbedtls_mpi_init(&b); mbedtls_mpi_init(&r);
    // Arbitrary 512-bit values; only their size matters.
    const char *hex =
        "C0FFEE0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789"
        "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF";
    if (mbedtls_mpi_read_string(&a, 16, hex) == 0 &&
        mbedtls_mpi_read_string(&b, 16, hex) == 0) {
        mbedtls_mpi_mul_mpi(&r, &a, &b);

        // And one modular exponentiation, because the multiply alone does not
        // claim everything the handshake claims lazily. The first exp_mod of a
        // boot ALSO installs the MPI hardware INTERRUPT handle
        // (esp_mpi_isr_initialise -> esp_intr_alloc, 16 B plus header), which
        // the 17 Sep heap trace caught splitting the heap exactly as the lock
        // did - same file, same shape, one per boot. Claim it here or it is
        // claimed mid-handshake.
        //
        // The modulus must be ODD for the hardware path (Montgomery), which is
        // why this constant ends in F rather than reusing the one above.
        mbedtls_mpi m;
        mbedtls_mpi_init(&m);
        if (mbedtls_mpi_read_string(&m, 16,
                "D41D8CD98F00B204E9800998ECF8427E"
                "D41D8CD98F00B204E9800998ECF8427F") == 0) {
            mbedtls_mpi_exp_mod(&r, &a, &b, &m, NULL);
        }
        mbedtls_mpi_free(&m);
    }
    mbedtls_mpi_free(&a); mbedtls_mpi_free(&b); mbedtls_mpi_free(&r);
}

#if CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC
// mbedTLS memory: PSRAM first, internal RAM if PSRAM is absent or full.
//
// TLS is the largest transient user of internal RAM (30-48 KB per HTTPS fetch,
// ~34 KB held per wss session) and its blocks are what fragmented it. IDF's own
// "external" option would move it, but has no fallback: on a module without
// PSRAM (CONFIG_SPIRAM_IGNORE_NOTFOUND lets that boot) every handshake would
// fail - including OTA, the one thing that must never break. So choose here.
static void *tls_calloc(size_t n, size_t size)
{
    return heap_caps_calloc_prefer(n, size, 2,
                                   MALLOC_CAP_SPIRAM   | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
#endif

// Every data change a rollback could not undo, in one place. ota_confirm_start()
// calls it once the running image is confirmed: at once on an ordinary boot,
// or from its confirm task after a fresh install has proved itself. Never call
// it from boot code above the confirmation (upgrade-staging.md 3.4).
//
// On a fresh install this runs on the confirm task while taps are being
// served. Both passes go through NVS one record at a time, so a tap in the
// middle reads a record either before or after its change, never half of one.
static void migrate_after_confirm(void)
{
    store_migrate_legacy();   // v1 hex-keyed bands -> numbered records
    person_migrate();         // generated birthdays off the old 21-day lead
}

#if WIFI_ENABLE
// Audio waits while the radio starts and for a moment after (2.0.3).
static bool radio_wants_quiet(void)
{
    if (wifi_radio_settling()) return true;
    int ms = wifi_radio_settled_ms();
    return ms > 0 && ms < AUDIO_AFTER_RADIO_MS;
}
#endif

void app_main(void)
{
    bootlog_install();   // first: everything after this is readable at GET /api/log
    ESP_LOGI(TAG, "=== MagicMaker ===");

#if CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC
    // Before anything can touch mbedTLS; heap_caps_free frees either pool.
    mbedtls_platform_set_calloc_free(tls_calloc, heap_caps_free);
#endif
    store_init();
    tlm_init();          // before the first tap can be counted
    crypto_warmup();     // see above: claim the one-per-boot MPI lock while the heap is clean

    // Per-device settings that the drivers need before they start: the physical
    // LED layout (every build is wired a bit differently, and one OTA image
    // serves several units), the idle colour, and whether to wake up audibly.
    {
        device_config_t c;
        appcfg_load(&c);
        leds_set_layout(c.ring_leds, c.mickey_leds, c.gap_leds, c.ring_first);
        leds_set_ring_bottom(c.ring_bottom);   // which pixel the water sits at
        leds_set_idle_color(c.idle_color);
        // Which voice outranks which. Safe here, before the partition is
        // mounted and while media.c knows of no packs at all: it stores the
        // TEXT, and media_init() below turns it into indices once there is a
        // pack table to resolve against. Same reasoning as the audio-set call
        // on the next line, which is also re-run after the scan.
        media_set_voice_order(c.voice_order);
        countdown_set_voice_season(c.voice_season);
        countdown_set_audio_set(c.audio_set);   // which occasion's framing to speak
        s_boot_audio = c.boot_audio_enabled;
        // Derived at boot as well as on every save, so a device nobody has
        // touched since the upgrade still knows what it does not know. The
        // clock is not up yet, so this can only raise the notice quietly -
        // the housekeeping pass re-reviews it once there is a date to
        // measure the trip against.
        needhelp_review_config(&c);
    }

    audio_init();
    // AFTER audio_init(), which is what mounts LittleFS. It was above, next to
    // store_init(), and the failure was invisible in the worst way: every tap
    // wrote to the log correctly - by then the filesystem was up - and every
    // boot then read an unmounted filesystem, found nothing, and started empty.
    // So the log worked perfectly until you rebooted, and reported zero after,
    // which reads as "writing is broken" and is the opposite of the truth.
    taplog_init();

    // The subscribed calendars. NVS only - nothing is fetched here - so it is
    // safe before the network is up, and the occasion table can be read with
    // its feed numbers meaning something from the first tap onward.
    feeds_init();
    feedsync_init();  // RAM-only anchors for the refresh timers. No I/O, so it
                      // belongs beside feeds_init() rather than waiting for the
                      // network: the rate limiter has to know when boot was,
                      // not when the network happened to come up.

    // People. Writes nothing: the one-time birthday pass (21-day lead -> all
    // year) waits for migrate_after_confirm(), like every other data change a
    // rollback could not undo. Until then a generated birthday may still count
    // down with its old 21-day window, for at most the confirm deadline.
    person_init();
    special_init();      // what has already been heard

    media_init();    // the pack map, so pak/<n> means something. Before anything
                     // resolves a clip, and after audio_init() mounts the
                     // partition it lives on.
    // Re-resolve now the map is readable. The call in the config block above ran
    // before the mount and could only store the id, so this feeds the SAME id
    // back rather than a default - passing NULL here would quietly reset a
    // device configured for any theme but the trip.
    countdown_set_audio_set(countdown_audio_set());
    sounds_init();   // needs the data partition, which audio_init() mounts
    leds_init();
    trigger_init();
    s_main_task = xTaskGetCurrentTaskHandle();  // only this task may poll the reader
    leds_set_abort_check(moment_interrupted);   // a new tap cuts a moment short
#if WIFI_ENABLE
    audio_set_hold_check(radio_wants_quiet);    // no amp peak on the radio's start (2.0.3)
#endif
#if PROG_ENABLE
    prog_button_init();
#endif

    // Setup/recovery gesture: button held through power-on. Sampled first, while
    // the button is guaranteed idle-state, before the CLI or main loop read it.
    bool setup_mode = false;
#if PROG_ENABLE && WIFI_ENABLE
    setup_mode = update_mode_held_at_boot();
#endif
#if WIFI_ENABLE
    // One-shot: the `set-name` CLI command sets this to bring us up in setup mode
    // (with the freshly-renamed AP) without needing the physical button.
    if (store_get_flag("force_setup", 0)) { store_set_flag("force_setup", 0); setup_mode = true; }
#endif

#if CLI_ENABLE
    cli_start_when_connected();   // serial CLI - starts only once a USB host attaches
#endif

    // Core hardware is up -> if this is a freshly-OTA'd image, confirm it so the
    // bootloader keeps it. A bad image that crashes before here auto-reverts.
    // The return says whether we just updated, so boot audio can say "all updated!"
#if CONFIG_MM_TEST_ABORT_BEFORE_VALID
    // Rollback rehearsal hook (Kconfig, default n). Fires only on an image that
    // arrived over the air and is still unconfirmed, so a serial flash of this
    // build cannot boot-loop; the bootloader reverts to the previous app.
    {
        esp_ota_img_states_t st;
        if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK &&
            st == ESP_OTA_IMG_PENDING_VERIFY) {
            ESP_LOGE(TAG, "TEST HOOK: aborting before ota_mark_valid() - expect rollback");
            vTaskDelay(pdMS_TO_TICKS(200));   // let the line reach the UART
            abort();
        }
    }
#endif
    // Read, not acted on: "this boot is a fresh install" drives the "all
    // updated!" prompt. The confirmation itself is no longer here - see below.
    bool just_updated = ota_image_pending();

    // CONFIRM ONLY WHAT HAS PROVED IT CAN BE FIXED.
    //
    // This used to be ota_mark_valid(), right here, before the network task
    // existed - so everything after this line, including the code that fetches
    // the next fix, ran on an image the bootloader had already agreed to keep.
    // ota_confirm_start() keeps the image pending until it has fetched a
    // manifest (or has no update host to prove), and rolls it back if it can
    // reach the network but never its update host. See ota.c.
    //
    // THE FIRST WRITE THAT COULD NOT BE ROLLED BACK RUNS IN on_confirmed(),
    // NEVER ABOVE OR BESIDE THIS CALL. store_init() indexes; the migration
    // converts. The bootloader rolls the APP back and nothing rolls the DATA
    // back: v1 keys a card on its hex UID and nowhere else, so converting
    // before the confirmation would hand a rolled-back 1.5.0 a namespace with
    // no cards in it. Until then store_lookup() reads the hex keys read-only.
    // upgrade-staging.md 3.4 is the rule.
    {
#if WIFI_ENABLE
        device_config_t ccfg;
        appcfg_load(&ccfg);
        const char *murl = appcfg_ota_url(&ccfg);
        ota_confirm_cfg_t cc = {
            .expect_update_host = appcfg_has_wifi(&ccfg) && !setup_mode && manifest_configured(murl),
            .manifest_url       = murl,
            .on_confirmed       = migrate_after_confirm,
        };
#else
        ota_confirm_cfg_t cc = { .expect_update_host = false, .on_confirmed = migrate_after_confirm };
#endif
        ota_confirm_start(&cc);
    }

#if DEMO_MODE
    // Preview/tune loop: cycle every animation forever, no cards/buttons.
    // Named through leds.c's own anim_name() rather than a second table kept
    // here in sync with it by hand - one list of spellings, not two.
    ESP_LOGI(TAG, "DEMO MODE - cycling animations (set DEMO_MODE 0 for normal use)");
    for (;;) {
        for (int a = 0; a < ANIM_COUNT; a++) {
            ESP_LOGI(TAG, ">>> Animation %d: %s", a, anim_name((anim_id_t)a));
            leds_play((anim_id_t)a);
            leds_off();
            vTaskDelay(pdMS_TO_TICKS(700));
        }
    }
#endif

    // Quiet-boot: a manifest-driven OTA (ota_update_from_manifest) sets this
    // one-shot flag before rebooting, so a self-initiated update lands silently.
    // "Unexpectedly online" - power-loss, unplug/replug, plain reboot, and manual
    // firmware pushes (web upload, ota-url) - never set it, so those still greet.
    s_quiet_boot = store_get_flag("quiet_boot", 0);
    if (s_quiet_boot) store_set_flag("quiet_boot", 0);  // one-shot: clear on use

#if WIFI_ENABLE
    // Kick off Wi-Fi/NTP/servers on their own task so the device is interactive
    // right away. The "online" moment (operational sound + animation) fires from
    // the main loop when this reports a successful home-network join.
    device_config_t bootcfg;
    appcfg_load(&bootcfg);
    bool provisioned = appcfg_has_wifi(&bootcfg);
    s_net_setup_arg = setup_mode;
    s_connecting = provisioned && !setup_mode;   // will attempt a join -> sparkle until it lands
    xTaskCreate(network_task, "net", 10240, NULL, 5, &s_net_task);
#endif

#if NTP_ENABLE
    // SEED THE CLOCK FROM MEMORY BEFORE ANYTHING SPEAKS.
    //
    // Measured on the bench (coordinator, 19 Sep): with quiet hours covering
    // the current minute, a reset still played the boot greeting at 2.8 s,
    // because NTP does not land until around 8 s. So the honest statement was
    // not "a cold boot can still speak" - it was that a cold boot ALWAYS
    // speaks, quiet hours or not, since the greeting happens before any clock
    // exists. In the gift's house that is a 3 a.m. power cut waking the room.
    //
    // The device already banks a coarse "roughly now" every housekeeping cycle
    // for exactly this problem (#63); it was simply being read too late, in
    // online_setup(), after a failed NTP sync. Reading it here costs an NVS
    // get and no network, NTP still overrides it the moment it lands, and the
    // first sleepy frame is now correct too rather than briefly awake.
    //
    // A device that has NEVER known the time still has nothing to read and
    // still speaks. That is the right answer: it has no opinion about the hour
    // and should not invent one.
    ntp_seed_time_only();
#endif

#if PLAY_BOOT_SOUND
    // s_quiet_boot suppresses one specific reboot (a self-initiated OTA);
    // boot_audio_enabled is the owner's standing "wake up quietly" preference;
    // quiet_now() is the hour. A device that reboots at 3 a.m. must not
    // announce itself.
    //
    // WORTH KNOWING what this can and cannot catch. The clock here is whatever
    // survived the reboot - the seeded estimate, or nothing at all on a device
    // that has just lost power - and quiet_now() is false without one, so a
    // cold 3 a.m. power-cut reboot can still speak. The case that actually
    // recurs is the self-initiated OTA reboot, and s_quiet_boot already has
    // that one covered by construction. This closes the rest of them.
    if (!s_quiet_boot && s_boot_audio && !quiet_now()) {
#if WIFI_ENABLE
        if (just_updated) {
            audio_play(PROMPT_UPDATE_DONE);             // "all updated!" after a user install
        } else if (setup_mode) {
            // Button held at boot. Same instruction as a first boot, deliberately:
            // this branch used to say only "entering setup", which left the one
            // thing the user has to do next - join the setup network - unsaid.
            // browse-magicmaker.wav only speaks AFTER they've joined it.
            audio_play(PROMPT_WIFI_SETUP);
        } else if (!provisioned) {
            celebrate(BOOT_SOUND_FIRSTRUN,              // first boot: Walt's dedication...
                      anim_for_sound(BOOT_SOUND_FIRSTRUN));
            audio_play(PROMPT_WIFI_SETUP);              // ...then the setup prompt
        } else {
            audio_play(BOOT_SOUND_WELCOME);             // "welcome to MagicMaker!"; the loop then
                                                        // sparkles until Wi-Fi connects
            // Walt's "getting connected" comes AFTER the radio is up, not here:
            // played inside the boot moment it would hold the radio for its
            // whole length (wait_out_the_boot_moment), ~5 s more to Wi-Fi.
            s_connect_line_owed = true;
        }
#else
        celebrate(BOOT_SOUND, anim_for_sound(BOOT_SOUND));
#endif
    }
#endif

    // Releases the radio (wait_out_the_boot_moment). OUTSIDE every #if and
    // after every branch of the block above on purpose: a quiet boot, a unit
    // with boot audio switched off, quiet hours, and a build with
    // PLAY_BOOT_SOUND at 0 all arrive here having played nothing, and none of
    // them should hold the network up for a moment that never happened.
    s_boot_moment_done = true;

    ESP_LOGI(TAG, "Ready - tap a card or 'band.");

    uint8_t uid[UID_LEN_MAX];
    uint8_t uid_len = 0;
    char    nvsbuf[48];

    // Idle glow on/off, remembered across power-offs (default = IDLE_BREATHE).
    bool idle_on = store_get_flag("idle", IDLE_BREATHE);
    leds_set_idle_enabled(idle_on);
#if PROG_ENABLE
    bool prog_mode = false;
    int  audition  = -1;      // -1 = nothing auditioned yet
#endif

    for (;;) {
        // A sync installed or removed a pack. Rescan here, where nothing else
        // is resolving a clip: media_init() zeroes the pack count before it
        // rebuilds, and media.c holds no lock, so doing this on the sync task
        // would let a tap land mid-scan and resolve as "floor only".
        //
        // Re-resolve the audio set afterwards for the same reason boot does:
        // the stored id has to be fed back through the NEW map, or a device
        // configured for any theme keeps pointing at what the old scan found.
        if (s_media_stale && !app_moment_busy()) {
            s_media_stale = false;
            media_init();
            countdown_set_audio_set(countdown_audio_set());
            // An installed or removed pack may be one an open occasion names,
            // and the set comparison above does not rescan cues when the theme
            // directory itself did not move.
            sounds_occasions_mark_dirty();
            // A new pack can carry new specials, and a removed one can take
            // away the recordings the ring was sparkling for.
            countdown_sparkle_dirty();
            ESP_LOGI(TAG, "pack map rescanned after sync");
        }
        // Calendar-linked cue packs open and close with the date. Same loop,
        // same guard, same reason as the pack map above.
        if (!app_moment_busy()) sounds_occasions_poll();
#if WIFI_ENABLE
        // Walt's start-up lines (2.0.5). Each fires once, between moments,
        // never over another clip. The radio's own quiet start is already
        // honoured by the audio task (2.0.3 power fix); waiting for it to have
        // SETTLED here just keeps the line from queueing behind that hold.
        if (s_connect_line_owed && wifi_radio_settled_ms() > 0 &&
            !app_moment_busy() && !audio_is_playing()) {
            s_connect_line_owed = false;
            char cl[CD_PATH_MAX];
            if (!wifi_is_connected() || !s_startup_checks_done) {
                if (audio_pick_variant(BOOT_SOUND_CONNECTING, 0xFF, cl, sizeof(cl)) >= 0) {
                    ESP_LOGI(TAG, "start-up line: %s", cl);
                    audio_play(cl);
                }
            }
        }
        if (s_all_set_owed && s_startup_checks_done &&
            !app_moment_busy() && !audio_is_playing()) {
            s_all_set_owed = false;
            char al[CD_PATH_MAX];
            if (!quiet_now() &&
                audio_pick_variant(BOOT_SOUND_ALL_SET, 0xFF, al, sizeof(al)) >= 0) {
                ESP_LOGI(TAG, "start-up line: %s", al);
                audio_play(al);
            }
        }
        if (s_online_pending) {              // network task joined home Wi-Fi
            // Spoken, not celebrated. Boot already has a look - the sparkle runs
            // through the Wi-Fi join - and following it with a full green
            // celebration made switching on feel like an achievement rather than
            // a device waking up. The line alone lands better.
            //
            // Claim before releasing, so the two flags are never both clear: the
            // network task waits on "pending or busy" before its update check,
            // and clearing pending first leaves a gap where it sees neither.
            s_moment_busy    = true;
            s_online_pending = false;
            // Resolved through the cue table rather than played as a literal
            // path: it is an id now, because the clip lives in a pack whose
            // number this device allocated. Silent if no pack supplies it,
            // which is right - "all systems operational" from a reader with no
            // cues installed would be a lie about itself.
            //
            // 2.0.5: when the pack carries Walt's "all set" pool, that line is
            // owed instead and plays once the start-up checks finish - "ready"
            // said when the reader actually is. Without the pool, as before.
            {
                char op[CD_PATH_MAX], pick[CD_PATH_MAX];
                if (audio_variants(BOOT_SOUND_ALL_SET, (uint8_t *)pick, 1) > 0) {
                    s_all_set_owed = true;
                } else if (sound_path_for_id(BOOT_SOUND_OPERATIONAL, op, sizeof(op)) && op[0]) {
                    sound_pick(op, pick, sizeof(pick));
                    audio_play(pick);
                }
            }
            // The one-time telemetry disclosure, here rather than at first boot.
            //
            // This is the first moment the device could actually report, and
            // saying it before there is a network would be disclosing a thing
            // that is not yet happening - to a room that is still plugging it
            // in. It also lands after "all systems operational", so it reads as
            // the device finishing its introduction rather than interrupting it.
            //
            // Marked as spoken only AFTER it finishes playing: a power cut
            // mid-sentence should leave it still owed, not silently discharged.
            //
            // audio_resolve() first, because audio_play() is void and silent
            // about a missing file. Playing into the void and marking it told
            // would be the worst version of this: a device that believes it has
            // disclosed something nobody heard.
            if (tlm_needs_disclosure()) {
                char tclip[CD_PATH_MAX];
                if (audio_resolve(PROMPT_TELEMETRY, tclip, sizeof(tclip))) {
                    while (audio_is_playing()) {
                        leds_sparkle_step();
                        vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
                    }
                    audio_play(tclip);
                    while (audio_is_playing()) {
                        leds_sparkle_step();
                        vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
                    }
                    tlm_mark_disclosed();
                }
            }
            // What's new, once per feature release - see PROMPT_WHATS_NEW. After
            // the disclosure, for the same reason the disclosure follows
            // "operational": the device finishes introducing itself first.
            {
                uint8_t heard = store_get_flag(WHATSNEW_KEY, WHATSNEW_NEVER);
                if (heard == WHATSNEW_NEVER || heard < FW_FEATURE_LEVEL) {
                    char wclip[CD_PATH_MAX];
                    if (audio_resolve(PROMPT_WHATS_NEW, wclip, sizeof(wclip))) {
                        while (audio_is_playing()) {
                            leds_sparkle_step();
                            vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
                        }
                        audio_play(wclip);
                        while (audio_is_playing()) {
                            leds_sparkle_step();
                            vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
                        }
                        store_set_flag(WHATSNEW_KEY, FW_FEATURE_LEVEL);
                        ESP_LOGI(TAG, "what's new spoken (feature level %d)", FW_FEATURE_LEVEL);
                    } else {
                        ESP_LOGW(TAG, "what's new owed (feature level %d) but the clip is not on flash - "
                                      "still owed", FW_FEATURE_LEVEL);
                    }
                }
            }
            // Keep the boot look alive while it speaks. Waiting on a bare delay
            // froze the strip for the length of the clip - the sparkle didn't
            // end, it stalled, which looks like the device hanging rather than
            // talking. Dropping the celebration meant dropping the animation
            // with it; only the celebration was unwanted.
            while (audio_is_playing()) {
                leds_sparkle_step();
                vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
            }
            leds_fade_out();          // settle into the idle glow rather than snap
            s_moment_busy    = false;
        }
        if (s_setup_mode && wifi_ap_client_joined()) {  // phone joined the setup AP
            portal_clear_page_seen();                  // this one hasn't found it yet
            s_visit_said   = 0;                        // a fresh three for this phone; the
                                                       // gap still runs, so no back-to-back take
        }
        // Say the address again while nobody has actually opened the page. Not on
        // a plain timer: portal_page_seen() goes true the moment a browser lays
        // the page out, so this shuts up on its own the instant they arrive -
        // whether the captive sheet popped by itself or they typed the IP.
        // Reciting an address at someone already reading it is worse than silence.
        if (s_setup_mode && s_visit_ending && !audio_is_playing()) {
            s_visit_ending = false;                    // clip done: now the quiet gap
            s_visit_due_us = esp_timer_get_time() + (int64_t)VISIT_PROMPT_GAP_MS * 1000;
        }
        if (s_setup_mode && s_visit_said < VISIT_PROMPT_MAX && !portal_page_seen()) {
            int64_t now = esp_timer_get_time();
            if (!s_visit_ending && now >= s_visit_due_us && !audio_is_playing()) {
                audio_play(PROMPT_VISIT_SITE);         // "visit 192.168.4.1 to continue"
                s_visit_said++;
                s_visit_ending = true;
            }
        }
#endif
#if PROG_ENABLE
        btn_evt_t be = prog_button_poll();

        if (be == BTN_LONG) {                     // toggle program mode
            s_pending = false;                    // drop any latched tap; it isn't
                                                  // meant for the mode we're entering
            prog_mode = !prog_mode;
            if (prog_mode) {
                audition = -1;
                ESP_LOGI(TAG, "Program mode ON - press to audition, tap a card to assign");
                audio_play(PROMPT_START);
            } else {
                ESP_LOGI(TAG, "Program mode OFF");
                audio_play(PROMPT_ALLDONE);
                leds_off();
            }
            vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
            continue;
        }

        if (prog_mode) {
            // Audition cycles all sounds plus one extra "make random" slot at
            // the end (index == NUM_SOUNDS), which un-programs a card.
            if (be == BTN_SHORT) {
                audition = (audition + 1) % (NUM_SOUNDS + 1);
                if (audition == NUM_SOUNDS) {
                    ESP_LOGI(TAG, "Audition: RANDOM (un-program a card)");
                    audio_play(PROMPT_RANDOM);
                } else {
                    ESP_LOGI(TAG, "Audition %d/%d: %s", audition + 1, NUM_SOUNDS, sound_path(audition));
                    audio_play(sound_path(audition));
                }
            }

            if (trigger_poll(uid, &uid_len)) {    // tap a card to assign / un-program
                if (uid_len >= 4 && audition == NUM_SOUNDS) {
                    store_erase(uid, uid_len);    // this one card -> back to random
                    ESP_LOGI(TAG, "Card un-programmed -> random");
                    audio_play(PROMPT_RANDOM);
                    audio_play(PROMPT_SCANNOW);   // "scan it to try"
                    prog_mode = false;
                    leds_off();
                } else if (uid_len >= 4 && uid_is_random(uid, uid_len)) {
                    // A phone or a smartwatch. Enrolling it would write a record
                    // keyed to an id the thing has already thrown away, so the
                    // save would "succeed" and then never match again. Refuse,
                    // and say which of the two it is - a silent no-op here is
                    // what sends somebody looking for a broken reader.
                    char hx[UID_HEX_MAX];
                    uid_hex(uid, uid_len, hx, sizeof(hx));
                    ESP_LOGW(TAG, "%s is a random id - a phone or watch, which "
                                  "invents a new one every tap. Cannot be "
                                  "enrolled; use a band or a card.", hx);
                    audio_play(PROMPT_TRYAGAIN);
                    // Stay in program mode: the sound is still picked, so the
                    // next tap of an actual card lands where it was meant to.
                } else if (uid_len >= 4 && audition >= 0) {
                    esp_err_t r = store_save(uid, uid_len, CARD_CLIP, sound_id(audition),
                                             (uint8_t)anim_for_sound(sound_path(audition)));
                    if (r == ESP_OK) {
                        audio_play(PROMPT_SAVED);
                        audio_play(PROMPT_SCANNOW);   // "scan it to try"
                    } else {
                        ESP_LOGE(TAG, "Save failed: %s", esp_err_to_name(r));
                        audio_play(PROMPT_TRYAGAIN);  // e.g. storage full
                    }
                    prog_mode = false;            // auto-exit so the try-tap works
                    leds_off();
                } else {
                    audio_play(PROMPT_TRYAGAIN);  // no sound picked yet / bad read
                }
            }

            if (s_hold_stage) leds_hold_cue(s_hold_stage);   // holding for Wi-Fi setup
            else              leds_prog_step();
            vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
            continue;
        }

        // Normal mode: a short press toggles the idle glow (and remembers it).
        if (be == BTN_SHORT) {
            idle_on = !idle_on;
            leds_set_idle_enabled(idle_on);
            store_set_flag("idle", idle_on ? 1 : 0);
            ESP_LOGI(TAG, "Idle glow %s", idle_on ? "on" : "off");
        }
#endif // PROG_ENABLE

        // --- normal mode ---
        // A tap latched while the previous moment was playing jumps the queue;
        // otherwise poll the reader as usual.
        bool tapped;
        if (s_pending) {
            for (int i = 0; i < 4; i++) uid[i] = s_pending_uid[i];
            uid_len   = s_pending_len;
            s_pending = false;
            tapped    = true;
        } else {
            tapped = trigger_poll(uid, &uid_len);
        }

        if (tapped) {
            // Remember who's playing so a card left on the reader can't interrupt
            // its own moment (see moment_interrupted).
            memcpy(s_current_uid, uid, uid_len < UID_LEN_MAX ? uid_len : UID_LEN_MAX);
            s_current_len = uid_len;

            bands_note_scan(uid, uid_len);       // remember it for the web page
            // Counted here, at the tap, and NOT where the countdown decides
            // whether to speak: "was it used" and "did it say something" are
            // different questions, and the taper means the second is often no.
            // Aggregate only - the theme is a Catalogue id, and nothing about
            // WHO tapped goes anywhere near this. See telemetry.h.
            tlm_note_tap(countdown_audio_set());

            // --- quiet hours: the tap works, it just doesn't speak ----------
            //
            // Answered before anything decides what to SAY, and that ordering
            // is the whole rule. countdown_due() below is not a question - it
            // writes the greeted-today mark, spends "again today", moves the
            // pressures and rolls the dice - so asking it here and throwing
            // the clips away would quietly eat the day's line on a tap nobody
            // heard. Not reaching it is what leaves the greeting, an owed
            // one-time line and a special day's sparkle all still owed for the
            // first tap after the window (docs/quiet-hours.md 3).
            //
            // The band's own cue and the needhelp line are skipped for the
            // same reason they are silent: they are sounds. The tap is still
            // real - it is logged, counted, and answered by the ring.
            if (quiet_now()) {
                char who[PERSON_ID_LEN] = "";
                if (uid_len >= 4) store_get_person(uid, uid_len, who, sizeof(who));
                taplog_note(uid, uid_len, who, countdown_audio_set(), false);
                ESP_LOGI(TAG, "quiet hours: tap answered without a voice");

                leds_sleepy_splash();          // the water jumps, and settles
                s_current_len = 0;
                if (!s_pending) trigger_flush();
                leds_sleepy_step(pending_any());
                vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
                continue;
            }

            // First tap of the day for this band -> the composed countdown
            // phrase; repeated taps of one band -> a cheeky line. (No-op if the
            // countdown's off, the clock isn't set, or this band was already
            // greeted today.)
            // Still starting up (the pack and calendar checks have not
            // finished): say "got it, not yet" - red blinks and a tone made in
            // memory - instead of a clip that could stutter. Capped, so a
            // reader that never reaches its network still answers taps
            // normally after a minute.
            if (too_early()) {
                ESP_LOGI(TAG, "tap %lld ms after power-on, start-up not finished - 'too early'",
                         (long long)(esp_timer_get_time() / 1000));
                // One tone at a time: rapid taps while the radio holds sound
                // back queued a tone each and played them back to back
                // (bench, 14 Dec). Every tap still gets its blinks.
                if (!audio_is_playing()) audio_play(AUDIO_TONE_EARLY);
                leds_too_early();
                s_current_len = 0;
                if (!s_pending) trigger_flush();
                vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
                continue;
            }

            static char cdpaths[CD_MAX_CLIPS][CD_PATH_MAX];
            uint8_t  cdanim = ANIM_CELEBRATE;
            uint32_t cdrgb  = 0;
            int cdn = countdown_due(uid, uid_len, cdpaths, CD_MAX_CLIPS, &cdanim, &cdrgb);

            // The private half of the record, written AFTER countdown_due so it
            // knows whether anything was actually said - which is the column
            // that makes the log worth reading. Telemetry was counted above and
            // deliberately does not know this: one is "was it used", the other
            // is "what happened".
            //
            // This one names the card and the person. It never leaves the
            // device, is not in the export, and lives under my/ where the asset
            // sync structurally cannot reach it.
            {
                char who[PERSON_ID_LEN] = "";
                if (uid_len >= 4) store_get_person(uid, uid_len, who, sizeof(who));
                taplog_note(uid, uid_len, who, countdown_audio_set(), cdn > 0);

                // Say it at the tap, not only when somebody goes looking. This
                // reads as an ordinary unenrolled card in every other view, and
                // the difference - that it will be a DIFFERENT unenrolled card
                // next time - is invisible unless the device says so.
                if (uid_is_random(uid, uid_len)) {
                    ESP_LOGI(TAG, "random id: a phone or watch, new id every "
                                  "tap. It can never be enrolled or be anyone's.");
                }
            }

            // A tap plays ONE thing. If a countdown or a cheeky line won its
            // roll, it *displaces* the band's cue rather than following it.
            //
            // This used to append: cue first, countdown second, on the reasoning
            // that the scan is the thing you chose and the countdown is an
            // addition to it. That held while countdowns were rare. Once the
            // pressure model made them regular, the pair stopped reading as one
            // moment - two unrelated statements stapled together, with no way to
            // tell which one the tap had caused.
            //
            // Cheeky already worked this way and for the same reason: a joke
            // about tapping the same card repeatedly shouldn't be preceded by
            // the thing it's joking about. The countdown simply joins it.
            //
            // The invariant is unchanged - a tap always makes a sound. Nothing
            // is skipped here, only replaced by something that also speaks.
            bool displaced = (cdn > 0);
            if (!displaced && !s_pending) {
                const char *sound;
                anim_id_t   anim;
                if (resolve_tag(uid, uid_len, &sound, &anim, nvsbuf, sizeof(nvsbuf))) {
                    celebrate(sound, anim);             // this band's own moment
                } else {
                    if (uid_len >= 4) {
                        ESP_LOGI(TAG, "Unknown tag %02X%02X%02X%02X - long-press to program it",
                                 uid[0], uid[1], uid[2], uid[3]);
                    }
                    // Random pick, but never the same sound twice in a row (enrolled
                    // cards above always play their own sound; only randoms de-dupe).
                    // Draws from the occasion pool too, like the random action.
                    static int last_rnd = -1;
                    int rn = sound_random_count();
                    if (rn > 0) {
                        int ridx = esp_random() % rn;
                        if (rn > 1)
                            while (ridx == last_rnd) ridx = esp_random() % rn;
                        last_rnd = ridx;
                        celebrate(sound_random_path(ridx), anim_for_sound(sound_random_path(ridx)));
                    }
                }
            }

            // ...or, if it won, the countdown / cheeky line INSTEAD. Skipped if
            // a new tap arrived while this was starting - that tap is what
            // someone is waiting on now, and it will still be due next time.
            if (cdn > 0 && !s_pending && !moment_interrupted()) {
                // HEARD MEANS PLAYED. If this tap carried a special, the marker
                // is written here and nowhere earlier: a phrase that was chosen
                // but never made a sound leaves it owed for the next tap, the
                // same rule quiet hours follows (docs/sparkle-rules-plain.md).
                if (celebrate_seq(cdpaths, cdn, (anim_id_t)cdanim, cdrgb))
                    countdown_special_heard();
            }

            // ...and last, if the device can't finish an update on its own, it
            // asks. Last so it never displaces what someone tapped for: the
            // scan still does its own thing first, and this is appended.
            //
            // Every scan, deliberately - it is the only channel the device has
            // to reach somebody, and a condition that needs a person doesn't
            // resolve by being mentioned once. It stops the moment the next
            // sync succeeds, so the way to make it quiet is to fix it.
            if (needhelp_active() && !s_pending && !moment_interrupted()) {
                char clip[CD_PATH_MAX];
                if (needhelp_clip(clip, sizeof(clip))) {
                    static char seq[1][CD_PATH_MAX];
                    snprintf(seq[0], CD_PATH_MAX, "%s", clip);
                    celebrate_seq(seq, 1, ANIM_PULSE, 0);   // a voice, not a show
                }
            }

            s_current_len = 0;                          // moment over
            // The re-trigger cooldown is measured from the last read, so a
            // multi-second show outlives it: without this, a card still on the
            // reader re-fires immediately and taps appear to queue up.
            if (!s_pending) trigger_flush();
        } else {
#if WIFI_ENABLE
            // The radio is starting: dark for that second, so the strip's
            // draw never lands on its transmit burst, then a fade back in
            // rather than a snap (2.0.3: a unit on a fast-charge brick reset
            // as its setup hotspot came up).
            static bool was_settling = false;
            bool settling = wifi_radio_settling();
            if (was_settling && !settling) leds_soft_start(LED_SOFT_START_MS);
            was_settling = settling;
#endif
#if PROG_ENABLE
            if (s_hold_stage) leds_hold_cue(s_hold_stage);   // holding for program mode
            else
#endif
#if WIFI_ENABLE
            if (settling) leds_off();
            else
#endif
            if (s_setup_mode)      leds_setup_step();         // sitting in setup/AP mode (cyan)
            else if (s_connecting) leds_sparkle_step();       // joining Wi-Fi -> blue twinkle
            // Quiet hours REPLACE the idle glow rather than laying over it:
            // two things breathing at once reads as a fault, and the point is
            // that the device looks asleep. A splash still in the air keeps
            // this branch until the water settles, so a tap is never cut off
            // by the window's own arithmetic ticking over.
            else if (quiet_now() || leds_sleepy_busy())
                                   leds_sleepy_step(pending_any());
            else if (pending_any()) leds_idle_pending_step();  // idle, with news
            else                   leds_idle_step();          // idle (calm blue breathe)
            // Idle is exactly when a pending counter should be written out:
            // nothing is playing, so an NVS write cannot stutter anything, and
            // the alternative is holding the last few taps in RAM until either
            // more arrive or the plug does.
            tlm_tick();
            taplog_tick();
            // Is a special owed? Asked here, in the task that taps run in,
            // because the sweep borrows the script table the tap path reads.
            countdown_sparkle_tick();
            vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
        }
    }
}
