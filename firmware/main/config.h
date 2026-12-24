// ---------------------------------------------------------------------------
// config.h - all the knobs for the MagicBand Reader in one place.
//
// This is a stopgap build: a button stands in for the PN532 NFC reader that
// hasn't arrived yet. When it does, only trigger.c changes - see trigger.h.
// ---------------------------------------------------------------------------
#pragma once

// ===========================================================================
// Hardware revision
//
// There are two physical generations and one firmware image has to run on
// both:
//   V1 - everything built through the shipped gift. 6-wire RC522 harness, no
//        IRQ line, no microphones.
//   V2 - the Home Assistant voice build. 8-wire RC522 harness (RST + IRQ) plus
//        a stereo INMP441 pair. Strictly additive: no V1 pin moves.
//
// HOW A DEVICE KNOWS WHICH IT IS. V1 carries no marker - no eFuse, no NVS key,
// nothing external to probe - and it cannot be made to, because it is already
// in someone else's house and only reachable by unattended OTA. So the rule is
// inverted, and this is the whole design:
//
//     ABSENT MEANS V1.
//
// A device is V1 unless it can prove otherwise. New firmware landing on the
// shipped gift finds no key, concludes V1, and leaves every V2 pin alone -
// correct with no cooperation from the old build. V2 units are USB-flashed on
// the bench, so they get HW_REV_NVS_KEY written explicitly, by hand, on a
// device someone is physically holding.
//
// NEVER seed this key from the build. A V2 image that self-declares V2 would
// silently mislabel the gift the moment it OTA'd there, and then configure
// pins that are not wired. The build says nothing; only the bench does.
//
// NEVER auto-promote V1 -> V2 from a probe either. Probing the mic or the IRQ
// line is fine as a DIAGNOSTIC cross-check - log when the marker and the
// hardware disagree - but a misread must never be able to reconfigure a
// device's pins in a household. Detection informs; it does not decide.
// ===========================================================================
#define HW_REV_V1           1
#define HW_REV_V2           2
#define HW_REV_DEFAULT      HW_REV_V1     // absent marker == V1. Never change.
#define HW_REV_NVS_KEY      "hw_rev"      // u8, in the existing config namespace

// ===========================================================================
// Board / pin map  (ESP32-S3, shared with the vintage-radio wiring)
// ===========================================================================

// WS2812 / NeoPixel data line (ring + Mickey are chained on this one pin).
#define NEOPIXEL_GPIO       GPIO_NUM_4

// I2S -> MAX98357A amplifier.  (LRC=1, BCLK=2, DIN=42 as wired on the board)
#define I2S_BCLK_GPIO       GPIO_NUM_2
#define I2S_WS_GPIO         GPIO_NUM_1
#define I2S_DOUT_GPIO       GPIO_NUM_42

// Push-button trigger (stand-in for NFC). Wire a momentary button between this
// pin and GND; the internal pull-up handles the rest, so no resistor needed.
#define BUTTON_GPIO         GPIO_NUM_6
#define BUTTON_ACTIVE_LOW   1        // pressed == pin reads LOW (button to GND)

// ===========================================================================
// Trigger source. Priority: RC522 > PN532 > button.
//   TRIGGER_USE_RC522 1 = RC522 RFID over SPI (what's wired for the gift)
//   TRIGGER_USE_NFC   1 = PN532 NFC over I2C (unused here)
//   both 0              = push-button on BUTTON_GPIO
// ===========================================================================
// How long a theme/audio-set id may be, INCLUDING the terminator. One
// definition because it is simultaneously an occasion id, a directory name
// under cd/sets/, an appcfg field and a countdown state variable - four places
// that must agree, and snprintf truncates silently when they don't.
#define THEME_ID_LEN 16

// How long a PERSON id may be, including the terminator. Same reasoning: it is
// a band's `person`, an occasion's `owner`, and a filename under names/ - three
// places that must agree. A slug somebody types once ("joe", "sam",
// "the-family"), never a display name: labels are free text and lossy to slug,
// which is why the person is its own field and not the card label slugged.
#define PERSON_ID_LEN 16

// How many bytes of card UID we read, store and key on.
//
// ISO 14443-A defines three widths: 4 (MIFARE Classic), 7 (NTAG, Ultralight,
// DESFire - stickers and bands) and 10. We support the first two and refuse the
// third.
//
// The ceiling used to be NVS key length - a UID was the key, and 7 bytes of hex
// plus a prefix was exactly the fifteen characters NVS allows. store.c now keys
// on a device-local card NUMBER instead, so that reason is gone.
//
// ONE PLACE STILL KEYS ON THE HEX: countdown.c's "cd" namespace, whose keys are
// the bare UID hex (14 characters at 7 bytes, 20 at ten). Raising this to 10
// therefore means numbering those records too, plus a third cascade level in
// rc522_probe(). Both are small; neither is worth doing for a card class that
// nothing in ISO 14443-A commerce actually ships. Left at 7 deliberately, with
// the one remaining blocker named so nobody has to go looking for it.
//
// A UID is always carried as a (bytes, len) PAIR. Two cards of different widths
// can share leading bytes, so the length is part of the identity, not a detail
// about the buffer.
#define UID_LEN_MAX   7
#define UID_HEX_MAX   (UID_LEN_MAX * 2 + 1)   // "04A1B2C3D4E5F6" + terminator

#define TRIGGER_USE_RC522   1
#define TRIGGER_USE_NFC     0

// RC522 wiring (SPI). RST tied to a GPIO so it can be hard-reset in software.
#define RC522_SPI_HOST      SPI2_HOST
#define RC522_SCK_GPIO      GPIO_NUM_11
#define RC522_MOSI_GPIO     GPIO_NUM_10
#define RC522_MISO_GPIO     GPIO_NUM_9
#define RC522_CS_GPIO       GPIO_NUM_12
#define RC522_RST_GPIO      GPIO_NUM_8
#define RC522_SPI_HZ        1000000   // 1 MHz - conservative and reliable
// 3V3 + GND go to the rails (NOT GPIO 3/46).

// RC522 IRQ. V1 hardware leaves this pad unconnected; V2 wires it so the reader
// can raise an interrupt instead of being polled, freeing the CPU for the audio
// pipeline on the Home Assistant build.
//
// DEFAULT 0 AND IT MUST STAY 0 until rc522.c actually blocks on the pin. The
// driver today polls the chip's internal CommIrqReg/DivIrqReg *over SPI* - it
// never reads this GPIO - so wiring the line changes nothing by itself. Turning
// this on before the poll loop is rewritten would configure a pin and gain
// exactly nothing.
//
// Open-drain, active-low, and most RC522 breakouts do not populate the pull-up:
// whatever enables this must set the internal pull-up.
//   1 = wait on the IRQ pin   0 = polled reads over SPI (V1-compatible)
#define RC522_USE_IRQ       0
#define RC522_IRQ_GPIO      GPIO_NUM_7

// PN532 wiring (only used when TRIGGER_USE_NFC == 1).
// Set the module's DIP switches / jumpers to I2C mode. Only SDA + SCL + power
// are required for polled reads; IRQ/RST are optional.
#define PN532_SDA_GPIO      GPIO_NUM_10
#define PN532_SCL_GPIO      GPIO_NUM_9
#define PN532_I2C_HZ        100000   // 100 kHz is safe; PN532 also does 400 kHz

// Interrupt-driven detection keeps the idle animation perfectly smooth: the
// PN532 pulls its IRQ line LOW when a band is found, so we never busy-poll I2C
// while waiting. Wire the module's IRQ pad to this GPIO.
//   1 = use IRQ (recommended)   0 = fall back to blocking polled reads
#define PN532_USE_IRQ       1
#define PN532_IRQ_GPIO      GPIO_NUM_11

// Ignore the same band for this long after a read, so one tap = one reaction
// (instead of re-firing every poll while the band sits on the reader).
#define NFC_RETRIGGER_MS    1500

// ===========================================================================
// Microphones (V2 only) - a PAIR of INMP441 I2S MEMS mics, for the Home
// Assistant voice-satellite build.
//
// DEFAULT 0. V1 hardware has no mics at all, and V1 is what is in someone
// else's house, so capture is opt-in and absence is the safe state.
//
// The two mics share SCK, WS and a single SD line: each drives SD only during
// its own half of the WS frame and tri-states the other half, so opposite L/R
// straps (mic A -> GND = LEFT, mic B -> 3V3 = RIGHT) give a stereo pair on
// three GPIOs. The straps are local at each module, not wires in the harness.
//
// This is RX on I2S_NUM_1, deliberately NOT the I2S_NUM_0 TX path the
// MAX98357A uses - nothing about the speaker changes. If the speaker ends up
// inside the enclosure, AEC enters the picture and the two may have to share
// clocks; decide the enclosure before committing to that.
//
// GOTCHA: the INMP441 is 24-bit data left-justified in a 32-BIT slot, and the
// pair is STEREO. A mono or 16-bit slot config yields one mic and no error.
//
// TRAP: do not move these to GPIO 35/36/37. They are broken out and
// silkscreened on the DevKitC-1 and look free, but on an N16R8 module they are
// consumed by the octal PSRAM die inside the package.
//   1 = capture enabled   0 = no mics (V1-compatible)
#define MIC_USE_I2S         0
#define MIC_I2S_PORT        I2S_NUM_1
#define MIC_SCK_GPIO        GPIO_NUM_15   // BCLK  - yellow
#define MIC_WS_GPIO         GPIO_NUM_16   // LRCL  - white
#define MIC_SD_GPIO         GPIO_NUM_17   // data  - green
#define MIC_COUNT           2             // stereo pair, L and R on one bus

// ===========================================================================
// LED layout
//
// Your strip is two logical segments chained on one data line. Set each count
// to the real number of pixels once you know them. The chase animation runs on
// the RING; the MICKEY segment glows/pulses along with it.
//
// Order assumption: the RING pixels come first in the chain, then MICKEY.
// If yours is wired the other way round, set RING_FIRST to 0.
// ===========================================================================
// These are the DEFAULTS for a fresh device. The live values are per-device
// settings (NVS, editable on the config page) because every physical build
// differs - a strand gets cut to fit, a dead pixel gets removed - and one OTA
// image now serves several units. Compile-time counts would give unit two
// unit one's layout.
#define RING_LED_COUNT      45       // ring is first in the chain (pixels 0-44)
                                     // was 46; first pixel died and was cut off the strand
#define MICKEY_LED_COUNT    36       // face loop is pixels 45-80, closes at bottom
#define RING_FIRST          1        // confirmed: ring first, then the mouse face

// DEAD PIXELS BETWEEN THE TWO SEGMENTS.
//
// A strand cut a little too long for the ring leaves spare pixels sitting at
// the junction. They are on the data line and they will light, but they are
// not part of either shape - so the ring's last pixel and the face's first are
// not adjacent on the chain any more, and every animation that walks the ring
// lands one segment short of where it looks.
//
// The gap is always BETWEEN the ring and the face, whichever of the two comes
// first (see RING_FIRST): ring, gap, face - or face, gap, ring. Its pixels are
// forced dark at the point of transmission, so nothing has to remember to skip
// them and nothing new can light them by accident.
//
// Zero on every V1 unit, where the two segments abut, which is why zero is the
// default and an absent setting reads as zero.
#define GAP_LED_COUNT       0

// Allocation ceilings. Buffers and the strip driver are sized to these, so the
// runtime counts can be anything up to them without a rebuild. Raise if you
// build something bigger.
#define RING_LED_MAX        120
#define MICKEY_LED_MAX      120
// Deliberately modest. Every pixel of headroom here costs static RAM twice
// over - the shadow framebuffer in leds.c and the strip driver's own buffer -
// and boot is already within a few KB of its margin. A junction gap is a
// handful of pixels; 24 is generous for the thing it is for.
#define GAP_LED_MAX         24
#define TOTAL_LED_MAX       (RING_LED_MAX + GAP_LED_MAX + MICKEY_LED_MAX)

// Global brightness ceiling, 0-255. 120 keeps it lively while trimming the
// peak LED current (~20% vs 150) for more headroom on modest USB supplies -
// full-white animation spikes were browning out weak USB-A ports. Raise back
// toward 150 once running on a solid 2A+ supply (or the PCB's 5V injection).
// Frame pacing for the animation loops (~50 fps). Shared: main.c drives the
// idle/sustain loops with it, and the CLI holds a test animation the same way
// so what you see over serial matches what a real tap does.
#define FRAME_DELAY_MS      20

// Colour of the audio-reactive pulse used for the cheeky repeat-tap lines.
// Warm amber: playful rather than ceremonial, and clearly not one of the
// celebration colours, so a repeat tap reads as an aside at a glance.
#define PULSE_COLOR         0xFFB030

#define LED_BRIGHTNESS      120

// Demo mode: 1 = ignore cards/buttons and just cycle every animation in a loop
// (for previewing/tuning them). Set back to 0 for the normal reader.
#define DEMO_MODE           0

// ===========================================================================
// Audio
// ===========================================================================
// All the Adafruit sounds are 22050 Hz / 16-bit / mono, so we run I2S there.
#define AUDIO_SAMPLE_RATE   22050

// Software volume, 0-256 (256 = unity / no attenuation). The MAX98357A also has
// a fixed hardware gain; drop this if things clip or are simply too loud.
// When USE_VOLUME_POT is on, this is just the startup value; the knob takes over.
#define AUDIO_VOLUME        256

// Optional volume knob: a ~10k pot with its outer legs on 3V3 and GND and its
// wiper on VOLUME_POT_GPIO (must be ADC-capable). Software scales playback
// 0..full and follows the knob live. Set USE_VOLUME_POT 0 to disable.
#define USE_VOLUME_POT      1
#define VOLUME_POT_GPIO     GPIO_NUM_5

// Play a sound once at boot so you know the audio path works. Set to 0 to
// stay silent until the first trigger (matches the Adafruit behaviour).
#define PLAY_BOOT_SOUND     1
#define BOOT_SOUND          "/spiffs/hello.wav"
// First boot / not-yet-provisioned greeting: Walt's dedication instead of the
// everyday "hello". (walt-welcome.wav for now - see the audio recording list;
// we may cut a dedicated "To all who come to this happy place" take.)
// An ID, not a path, and the difference is load-bearing now. These two are
// CUES, and cues live in a pack - at pak/<n>/cue/ - whose number is allocated
// on the device and differs between readers. A literal path here can only ever
// be right by luck. celebrate() tells an id from a path by the slash and
// resolves ids through the cue table, which is layered over the active theme,
// so this also follows a re-dressed cue for free.
//
// Found by flashing: the old "/spiffs/walt-welcome.wav" and
// "/spiffs/operational.wav" were left behind when cues moved off the image
// root, and the device said so on its first boot -
//   E audio: No such clip: /spiffs/operational.wav
// which is exactly the failure it should be: loud, at boot, with the path in
// it. The prompts moved in the same commit and were caught because they live
// in one block; these two sit further up the file under a different heading.
#define BOOT_SOUND_FIRSTRUN "walt-welcome"
// Provisioned power-on greeting (plays immediately with the blue sparkle);
// "all systems operational" then plays once Wi-Fi actually connects.
#define BOOT_SOUND_WELCOME     "/spiffs/sys/prompt/welcome-magic.wav"
#define BOOT_SOUND_OPERATIONAL "operational"   // an id - see BOOT_SOUND_FIRSTRUN
// 2.0.5: Walt's start-up lines, each a variant pool (connecting, connecting-1..).
// CONNECTING: once per normal boot, after the radio has started and settled.
// ALL_SET: once the start-up checks finish, online only; replaces "operational".
// Both are pack-supplied (sys/prompt): a reader whose pack lacks them keeps the
// 2.0.4 behaviour - no connecting line, and "operational" when it joins.
#define BOOT_SOUND_CONNECTING  "/spiffs/sys/prompt/connecting"
#define BOOT_SOUND_ALL_SET     "/spiffs/sys/prompt/all-set"

// ===========================================================================
// Program mode: enroll cards on the device (saved to NVS, survives power-off).
//   Long-press the button  -> enter/exit program mode
//   Short-press the button -> audition the next sound
//   Tap a card             -> assign the current sound to that card
// Wire a momentary button between PROG_BUTTON_GPIO and GND.
// ===========================================================================
#define PROG_ENABLE            1
#define PROG_BUTTON_GPIO       GPIO_NUM_6
#define PROG_BUTTON_ACTIVE_LOW 1
#define PROG_LONGPRESS_MS      3000     // hold ~3 s to enter/exit program mode
                                        // (setup/recovery = hold through power-on,
                                        //  see UPDATE_MODE_HOLD_MS)
#define PROG_DEBOUNCE_MS       30

// Voice prompts (in spiffs/sys/prompt/). A missing file just plays nothing.
// Under sys/ because these are the floor: the clips the device needs in
// order to say what is wrong with it. is_protected() covers the whole
// directory, so no manifest can retire one.
#define PROMPT_START     "/spiffs/sys/prompt/start-mode.wav"   // entering program mode
#define PROMPT_SAVED     "/spiffs/sys/prompt/saved.wav"        // card assigned
#define PROMPT_SCANNOW   "/spiffs/sys/prompt/scan-now.wav"     // "scan it to try"
#define PROMPT_ALLDONE   "/spiffs/sys/prompt/all-done.wav"     // exiting program mode
#define PROMPT_TRYAGAIN  "/spiffs/sys/prompt/try-again.wav"    // read failed
#define PROMPT_RANDOM    "/spiffs/sys/prompt/random.wav"       // "this card is now a surprise"
// Plays for BOTH ways into setup: a first boot with no credentials, and the
// button-held-at-boot recovery. One instruction, one recording, so the two paths
// sound like the same device. (entering-setup.wav is retired - it said
// "programming", and only restated this more vaguely.)
#define PROMPT_WIFI_SETUP "/spiffs/sys/prompt/wifi-setup.wav"  // "starting setup, connect your phone..."
#define PROMPT_WIFI_FAILED "/spiffs/sys/prompt/wifi-failed.wav" // "couldn't connect - starting setup" (legacy)
// Provisioned but can't connect right now: we stay usable offline and keep
// retrying (see provision()). Tell them how to redo setup on purpose.
#define PROMPT_WIFI_TROUBLE "/spiffs/sys/prompt/wifi-trouble.wav" // "trouble connecting - hold the button while powering on to change setup"
#define PROMPT_RELEASE_SETUP "/spiffs/sys/prompt/release-setup.wav"  // "release the button..."
#define PROMPT_VISIT_SITE "/spiffs/sys/prompt/browse-magicmaker.wav" // "visit 192.168.4.1..."

// The address prompt repeats while nobody has actually opened the page (see
// portal_page_seen). Three times, then silence - if that hasn't landed it,
// more talking won't. The gap is QUIET time, counted from the END of the clip
// (2.0.3: it was counted from the start, and the clip is ~12.6 s, so Ben heard
// the takes almost back to back). A phone joining no longer cuts it short.
#define VISIT_PROMPT_MAX     3
#define VISIT_PROMPT_GAP_MS  15000

// OTA voice. update-start/failed play only for *user-initiated* installs (web
// upload, ota-url); update-done plays on the next boot after one. Manifest-
// driven updates (update-now / scheduled) stay silent - see quiet_boot.
#define PROMPT_UPDATE_START  "/spiffs/sys/prompt/update-start.wav"   // "updating my magic..."
#define PROMPT_UPDATE_DONE   "/spiffs/sys/prompt/update-done.wav"    // "all updated!"
#define PROMPT_UPDATE_FAILED "/spiffs/sys/prompt/update-failed.wav"  // "update didn't take"

// Said ONCE, the first time the device is genuinely online, straight after the
// "operational" clip: it reports home, and the settings page says what goes and
// carries the switch. See docs/audio-recordings.md for the wording and §6.4 of
// docs/data-model-v2.md for why the default depends on this line existing.
//
// A missing file plays nothing, like every other prompt - but here that failure
// mode is not neutral, because the thing the line discloses happens either way.
// Until it is recorded, telemetry is undisclosed. Blocker, not polish.
#define PROMPT_TELEMETRY     "/spiffs/sys/prompt/reports-home.wav"

// "What's new" - said ONCE per FEATURE release, at the same moment as the line
// above (the first genuinely-online boot), after it. Ben, 13 Sep 2026:
//   - FW_FEATURE_LEVEL is bumped BY HAND, only for a release with something new
//     to see on the page. A bug-fix release leaves it alone and stays quiet.
//   - It plays after the gift's SILENT (manifest) updates too - on the next
//     ordinary boot, since a quiet boot skips the online moment altogether.
//   - A device set up from scratch hears nothing: nothing is new to somebody who
//     just set it up. The setup page records the current level silently.
// Marked heard only after it plays; a missing clip leaves it owed.
#define PROMPT_WHATS_NEW     "/spiffs/sys/prompt/update-new.wav"
#define FW_FEATURE_LEVEL     1
#define WHATSNEW_KEY         "wnew_lvl"     // u8 in the store's NVS namespace
#define WHATSNEW_NEVER       0xFF           // never recorded: owed, unless set up fresh

// ===========================================================================
// Wi-Fi / provisioning  (Stage 1 of the Wi-Fi/NTP/OTA roadmap)
// Set WIFI_ENABLE 0 to build the offline device exactly as before.
// ===========================================================================
#define WIFI_ENABLE          1
#define WIFI_AP_PREFIX       "MagicMaker"        // SoftAP SSID = PREFIX-<id>-Setup
#define WIFI_AP_MAX_CONN     4
#define WIFI_STA_TIMEOUT_MS  15000               // wait this long to join home Wi-Fi

// Hold the radio until the boot moment (greeting audio + its animation) has
// finished, so the first transmit does not land on top of a fully lit strip and
// a drawing amp. wait_out_the_boot_moment() in main.c carries the bench
// measurement that produced this.
//
// BOUNDED, and generously: if the moment overruns - a clip longer than
// expected, a wedged audio task - the radio comes up anyway. A device that
// waited forever for its own greeting would be unreachable, which is the exact
// failure this exists to prevent.
#define BOOT_RADIO_HOLD_MAX_MS 20000

// DIAGNOSTIC: hold the modem awake for the whole join (esp_wifi_set_ps with
// WIFI_PS_NONE) instead of letting it doze between beacons. On while we chase
// the "joins my UniFi, refuses a phone hotspot" failures: a station that sleeps
// through a retransmitted handshake frame fails in a way that looks like a
// wrong password, and this rules that out rather than arguing about it.
//
// A switch and not a decision. It costs idle current, which this mains-powered
// reader can afford and a future battery build could not - so it stays visible
// here rather than being buried as a line in wifi.c that nobody revisits.
// Settled 28 Aug 2026: OFF. The failure it was armed for turned out to be a
// 5 GHz-only access point - power save was never involved, and an always-awake
// modem is a cost with nothing bought. The switch stays because the next
// mystery may well want it, and re-deriving it under pressure is the expensive
// part.
// Settled again 7 Dec 2026: ON. The next mystery came. About two in three
// loads of the Occasions list stalled ~1.3 s: the reply is ~4.7 KB, one
// segment more than lwIP sends before it needs an ACK, and a dozing modem
// missed the ACK until the 1.5 s retransmit timer fired. Measured on the
// bench: 27 of 40 fetches slow with the modem left alone, 0 of 40 with it
// kept awake (median 1.25 s -> 0.08 s). Pages that are big enough to need a
// second round of ACKs are most of what a phone loads from this reader.
#define WIFI_DIAG_NO_POWERSAVE 1

// Radio start-up current (2.0.3). wifi.c drops transmit power to the start
// level as soon as the radio is running and steps it up to full, one step per WIFI_TX_RAMP_STEP_MS. Units: 0.25 dBm, as
// esp_wifi_set_max_tx_power() takes them (80 = 20 dBm, the chip's maximum).
// Why: a soft supply (a Qi/fast-charge brick, bench 10 Dec 2026) browned out
// on the TX burst as the setup hotspot came up.
#define WIFI_TX_START_QDBM    44      // 11 dBm
#define WIFI_TX_FULL_QDBM     80      // 20 dBm
#define WIFI_TX_RAMP_STEP_MS  250
// The setup hotspot stops at 15 dBm: the phone setting it up is in the same
// room, and full power cost the bench a brownout the moment the "visit
// 192.168.4.1" prompt started (2.0.2 too, on a PC USB port, 3 of 3 tries).
#define WIFI_TX_AP_QDBM       60
// Sounds wait this long after the radio settles, not only while it does.
#define AUDIO_AFTER_RADIO_MS  2000
// After the radio settles, the lights fade back in over this long instead of
// snapping on. Bench 10 Dec 2026: snapping the setup cyan on at the moment the
// hotspot reached 20 dBm browned the unit out even on a PC USB port.
#define LED_SOFT_START_MS     1500

// Setup / recovery is entered by holding the program button *through power-on*
// (like a DFU combo): opens the SoftAP portal with firmware upload + manifest
// editing, keeping all saved settings. A plain boot stays locked. Reboot exits.
#define UPDATE_MODE_HOLD_MS  1500                // hold this long at boot -> setup mode

// Tiny serial command line over the console (help / forget-wifi / factory-reset
// / update-mode). The REPL only starts once a USB host is actually connected
// (see cli_start_when_connected) - an idle REPL over USB-Serial-JTAG with no
// host draining it spins and starves the animation loop, so on a plain charger
// it never runs. Set 0 to leave the CLI out entirely.
#define CLI_ENABLE           1

// Compiled-in config defaults (first boot / after an NVS wipe).
#define CFG_DEFAULT_DEVICE_NAME  "MagicMaker"
#define CFG_DEFAULT_TRIP_YEAR    2027
#define CFG_DEFAULT_TRIP_MONTH   1
#define CFG_DEFAULT_TRIP_DAY     20

// ===========================================================================
// Time / NTP  (Stage 2). Sync the clock over SNTP after joining Wi-Fi; there's
// no RTC, so time resets each power cycle and is re-synced on boot.
// ===========================================================================
#define NTP_ENABLE           1
#define NTP_SERVER_1         "pool.ntp.org"
#define NTP_SERVER_2         "time.google.com"
#define NTP_SERVER_3         "time.cloudflare.com"
#define NTP_SYNC_TIMEOUT_MS  6000
// If NTP (UDP 123) is blocked, fall back to the Date header of this HTTPS URL.
#define NTP_HTTP_FALLBACK_URL "https://example.com/"
// POSIX TZ: US Eastern with daylight saving (2nd Sun Mar -> 1st Sun Nov).
// (Made configurable later; compiled default for now.)
#define NTP_TZ               "EST5EDT,M3.2.0,M11.1.0"

// Background housekeeping period. There's no RTC, so the clock drifts between
// syncs; every cycle re-syncs NTP (keeps the countdown accurate over months) and
// re-checks the manifest (updates land without waiting for a reboot). Wi-Fi self-
// heals separately (see wifi.c). 6 h is plenty for drift and polite for polling.
#define HOUSEKEEP_PERIOD_MS  (6 * 60 * 60 * 1000)
// The full pack check (every file, not just the version) that start-up used
// to run: this long after start-up instead, out of the way of the first taps.
#define VERIFY_DELAY_MS      (10 * 60 * 1000)
// Longest a tap after power-on can get the "too early" answer (red blinks and
// a tone) while the start-up checks run. Normally they finish well before.
#define EARLY_WINDOW_MAX_MS  (60 * 1000)

// ===========================================================================
// OTA / update  (Stages 3-6). The manifest + firmware host are set later; for
// now OTA_TEST_URL is the target for the Stage-3 HTTPS smoke test (CLI: fetch).
// ===========================================================================
#define OTA_TEST_URL         "https://example.com/"

// Running firmware version (bump per release; compared against the manifest).
// 1.6.0 is where the pak/<n>/ media layout starts, and the bump is not
// cosmetic. v1.5.0 was PUBLISHED on 9 August; the layout landed on the 15th -
// so two builds were calling themselves 1.5.0 while only one of them could read
// a pak-shaped pack. requires_fw could not tell them apart, and the released
// 1.5.0 would have accepted a pack it cannot use, installed all 167 files, and
// then gone quiet in the ways that are hardest to see. Same number, different
// firmware, is how that happens.
#define FW_VERSION           "2.0.6"
// The shape of storage tree this image's own data partition image carries - the
// layout number from docs/upgrade-staging.md §3.1 (1 = v1's flat cd/ +
// Program/, 2 = sys/ + pak/<n>/ + my/). Informational only (the CLI prints it
// beside `layouts`). assets_receipt() does NOT report it as a bit: a unit that
// took this image over the air never had this partition image written, so the
// bits come from witness files on flash instead (assets.h). The build that
// moves the tree again bumps it.
#define STORAGE_LAYOUT       2
// Where the update manifest lives (override per-fetch with: update-check <url>).
#define OTA_MANIFEST_URL     "https://example.com/manifest.json"

// ===========================================================================
// Idle look while waiting for a trigger
// 0 = LEDs fully off (matches Adafruit).  1 = gentle "armed" breathing.
// ===========================================================================
#define IDLE_BREATHE        1

// ===========================================================================
// Quiet hours - the window in which the device does not SPEAK (quiet.h).
// Local times, minutes since midnight. Ben: "for Joe and Sam, I would
// default to 11pm to 6am". These are only the compiled-in defaults; the
// household's own values live in appcfg.
// ===========================================================================
#define QUIET_FROM_MIN      (23 * 60)
#define QUIET_TO_MIN        (6 * 60)
#define QUIET_DEFAULT_ON    1

// The sleepy wave's brightness ceiling, against the day idle's 40/255. About
// half: a night light, not a display. One constant, so a dark room that
// disagrees is a one-line change.
#define QUIET_LED_CEIL      20

// How long a tap's splash takes to climb the ring and fall back, in frames of
// FRAME_DELAY_MS. It rises faster than it falls - water thrown up and settling,
// rather than a symmetrical pulse.
#define QUIET_SPLASH_RISE   18
#define QUIET_SPLASH_FALL   32
