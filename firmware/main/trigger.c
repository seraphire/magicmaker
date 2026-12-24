#include "trigger.h"
#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "trigger";

// ---------------------------------------------------------------------------
// Debounced button, compiled into EVERY build rather than only the button one.
//
// It is the stopgap trigger on a board with no reader, and - more usefully now
// - the fallback when a reader is fitted but doesn't answer. A MagicMaker whose
// RC522 has come loose should still do something when you press its button,
// instead of being a device that lights up and never reacts.
//
// That also gives the bench board a way to fire a tap without soldering a
// reader to it, WITHOUT a separate build: a bench-only compile flag would be
// undone by the first OTA, silently, since OTA delivers the standard image.
// Detecting the hardware costs less and cannot drift.
// ---------------------------------------------------------------------------
#include "driver/gpio.h"

#define DEBOUNCE_US   (25 * 1000)   // a reading must hold this long to be trusted
#define PRESSED_LEVEL (BUTTON_ACTIVE_LOW ? 0 : 1)

static int     s_raw_level;        // most recent raw reading
static int     s_stable_level;     // debounced reading
static int64_t s_last_edge_us;     // when the raw reading last changed

static void btn_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = BUTTON_ACTIVE_LOW ? GPIO_PULLUP_ENABLE   : GPIO_PULLUP_DISABLE,
        .pull_down_en = BUTTON_ACTIVE_LOW ? GPIO_PULLDOWN_DISABLE : GPIO_PULLDOWN_ENABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));

    s_raw_level    = gpio_get_level(BUTTON_GPIO);
    s_stable_level = s_raw_level;
    s_last_edge_us = esp_timer_get_time();
}

static bool btn_poll(uint8_t *uid, uint8_t *uid_len)
{
    (void)uid;
    if (uid_len) *uid_len = 0;          // the button has no UID

    int     level = gpio_get_level(BUTTON_GPIO);
    int64_t now   = esp_timer_get_time();

    if (level != s_raw_level) {           // track raw edges to time the debounce
        s_raw_level    = level;
        s_last_edge_us = now;
    }

    if ((now - s_last_edge_us) > DEBOUNCE_US && level != s_stable_level) {
        s_stable_level = level;
        if (s_stable_level == PRESSED_LEVEL) return true;   // fresh press
    }
    return false;
}

static void btn_flush(void)
{
    // Adopt the current level as the debounced state, so a button still held
    // when the show ends doesn't read as a fresh press.
    s_raw_level    = gpio_get_level(BUTTON_GPIO);
    s_stable_level = s_raw_level;
    s_last_edge_us = esp_timer_get_time();
}

#if TRIGGER_USE_RC522
// ===========================================================================
// RC522 RFID over SPI. Any 13.56 MHz card/band tap = one trigger.
// ===========================================================================
#include "rc522.h"

// --- presence, not reads (issues #51 and #52) -------------------------------
// The reader answers "did this poll get a UID?", and for a long time the
// firmware treated a miss as "the card is gone". Measured on this hardware,
// with both a test card and a MagicBand, that is wrong in a very specific way:
//
//   a card resting in the field reads on exactly every OTHER poll.
//
// A successful anticollision leaves the card in READY, so it ignores the next
// REQA - and that ignored REQA is what returns it to IDLE, so the poll after
// succeeds. Strict alternation: over 12 s, 160 reads / 159 misses, with not one
// double-miss. A card genuinely lifted goes quiet for 5+ seconds and stays
// quiet. (WUPA behaves identically; a card in READY ignores that too.)
//
// So presence is recoverable from reads, just not from a single one. Two
// consecutive misses never happened with a card present; four is the threshold,
// ~150 ms at the frame cadence, with a wide margin on both sides.
//
// This replaces the old time-based cooldown outright. That cooldown was a proxy
// for presence and it got both bugs wrong: a card left on the reader re-fired
// when a show ended (#52), and lifting and re-tapping couldn't interrupt one
// (#51). A tap is now the ABSENT -> PRESENT edge, which is what a tap has meant
// all along.
#define ABSENT_POLLS 4

// False when the reader didn't answer at boot: the button stands in, so the
// device still reacts to something. Decided once at init rather than per poll -
// a reader that answers intermittently is a broken reader, not a button.
static bool s_reader_ok = false;


static bool    s_present = false;
static int     s_quiet_run = 0;
static uint8_t s_present_uid[UID_LEN_MAX] = {0};
static uint8_t s_present_len = 0;

// --- watch mode (issue #51) ------------------------------------------------
// A run is a stretch of consecutive samples that all landed on the same stage.
// Runs, not raw samples: 600 lines of "ok" tell you nothing, but "ok x23 for
// 460 ms, then quiet x2 for 40 ms" is the shape of the problem.
#define WATCH_RUNS_MAX 96

typedef struct {
    uint8_t  stage;
    uint16_t samples;
    int32_t  at_ms;      // from the start of the watch
    int32_t  dur_ms;
} watch_run_t;

static bool        s_watching = false;
static int64_t     s_watch_t0_us = 0, s_watch_end_us = 0;
// Heap, only for a watch: allocated when one starts, freed once it is reported.
// A static array held 1.1 KB on every boot for a CLI diagnostic (RAM audit,
// 15 Sep 2026). Nothing on the tap path touches it outside a watch.
static watch_run_t *s_runs = NULL;
static int         s_nruns = 0;
static bool        s_runs_full = false;
static uint32_t    s_stage_n[4] = {0};
static uint32_t    s_samples = 0;
static char        s_note[48] = {0};

// Longest run per stage, tracked independently of the runs array. The array is
// a fixed-size *display* of the timeline; these are the measurement. Deriving
// the maximum from the array was wrong the first time out - once the array
// filled, later samples that happened to match the last recorded run were
// still folded into it, inventing one enormous run out of alternating ones.
static int32_t s_max_dur[4] = {0};
static int     s_cur_stage  = -1;
static int32_t s_cur_from   = 0;
static int32_t s_last_ms    = 0;

static const char *stage_name(int s)
{
    switch (s) {
        case RC522_QUIET: return "quiet";
        case RC522_WOKE:  return "woke ";
        case RC522_BCC:   return "bcc  ";
        default:          return "ok   ";
    }
}

static void watch_sample(rc522_stage_t st, int64_t now_us)
{
    int32_t at_ms = (int32_t)((now_us - s_watch_t0_us) / 1000);
    s_samples++;
    s_stage_n[st & 3]++;
    s_last_ms = at_ms;

    // Run length, independent of the timeline array.
    if ((int)st != s_cur_stage) {
        s_cur_stage = (int)st;
        s_cur_from  = at_ms;
    } else if (at_ms - s_cur_from > s_max_dur[st & 3]) {
        s_max_dur[st & 3] = at_ms - s_cur_from;
    }

    if (s_runs_full || !s_runs) return;     // timeline is display only; totals go on
    if (s_nruns > 0 && s_runs[s_nruns - 1].stage == (uint8_t)st) {
        s_runs[s_nruns - 1].samples++;
        s_runs[s_nruns - 1].dur_ms = at_ms - s_runs[s_nruns - 1].at_ms;
        return;
    }
    if (s_nruns >= WATCH_RUNS_MAX) { s_runs_full = true; return; }
    s_runs[s_nruns].stage   = (uint8_t)st;
    s_runs[s_nruns].samples = 1;
    s_runs[s_nruns].at_ms   = at_ms;
    s_runs[s_nruns].dur_ms  = 0;
    s_nruns++;
}

const char *trigger_source(void) { return s_reader_ok ? "RC522" : "button (no reader)"; }

void trigger_watch_start(int seconds, const char *note)
{
    // Without a reader there is nothing to sample, and rc522_probe() would
    // drive a SPI device that never got added. Refuse rather than crash.
    if (!s_reader_ok) {
        printf("no reader on this board - nothing to watch\n");
        return;
    }
    if (s_watching) {
        printf("a watch is already running\n");
        return;
    }
    if (!s_runs) s_runs = malloc(sizeof(watch_run_t) * WATCH_RUNS_MAX);
    if (!s_runs) {
        printf("no memory for a watch (%u bytes)\n", (unsigned)(sizeof(watch_run_t) * WATCH_RUNS_MAX));
        return;
    }
    if (seconds < 1)  seconds = 1;
    if (seconds > 120) seconds = 120;
    s_nruns = 0; s_runs_full = false; s_samples = 0;
    for (int i = 0; i < 4; i++) { s_stage_n[i] = 0; s_max_dur[i] = 0; }
    s_cur_stage = -1; s_cur_from = 0; s_last_ms = 0;
    snprintf(s_note, sizeof(s_note), "%s", note ? note : "");
    s_watch_t0_us  = esp_timer_get_time();
    s_watch_end_us = s_watch_t0_us + (int64_t)seconds * 1000000;
    s_watching     = true;
}

bool trigger_watch_active(void) { return s_watching; }

void trigger_watch_report(void)
{
    if (s_samples == 0) { printf("no samples - was a watch ever started?\n"); return; }

    // From the last sample, not the last recorded run - the runs array stops
    // growing once it fills, and reading the span off it under-reports a
    // truncated watch by most of its length.
    int32_t span = s_last_ms;
    printf("\n--- reader watch %s%s%s ---\n",
           s_note[0] ? "\"" : "", s_note, s_note[0] ? "\"" : "");
    printf("%ld ms, %lu samples (~%ld ms apart), wake = %s\n",
           (long)span, (unsigned long)s_samples,
           (long)(s_samples > 1 ? span / (int32_t)(s_samples - 1) : 0),
           rc522_get_wupa() ? "WUPA 0x52" : "REQA 0x26");

    for (int i = 3; i >= 0; i--) {
        if (!s_stage_n[i]) continue;
        printf("  %s %6lu  %3lu%%%s\n", stage_name(i), (unsigned long)s_stage_n[i],
               (unsigned long)(s_stage_n[i] * 100 / s_samples),
               i == RC522_QUIET ? "   (wake unanswered - card gone, OR awake already)"
             : i == RC522_WOKE  ? "   (a card IS there; anticollision failed)"
             : i == RC522_BCC   ? "   (checksum failed - noise or two cards)" : "");
    }

    // The number that decides #51: the longest quiet stretch that happened
    // *with a card still on the reader*. Any "card left" threshold has to sit
    // above it, and below however long a real lift stays quiet.
    printf("longest quiet run %ld ms | longest unbroken read %ld ms\n",
           (long)s_max_dur[RC522_QUIET], (long)s_max_dur[RC522_OK]);

    printf("timeline:\n");
    for (int i = 0; s_runs && i < s_nruns; i++)
        printf("  %6ld ms  %s x%-4u  %ld ms\n", (long)s_runs[i].at_ms,
               stage_name(s_runs[i].stage), s_runs[i].samples, (long)s_runs[i].dur_ms);
    if (!s_runs)
        printf("  (timeline already printed and released)\n");
    if (s_runs_full)
        printf("  ... timeline truncated at %d runs; the totals above are complete\n",
               WATCH_RUNS_MAX);

    // Reported: the timeline is done with. The totals above stay for a re-print.
    if (!s_watching) {
        free(s_runs);
        s_runs = NULL;
    }
}

void trigger_init(void)
{
    if (rc522_init() != ESP_OK) {
        ESP_LOGE(TAG, "RC522 init failed - check SPI wiring / power");
        btn_init();
        ESP_LOGW(TAG, "no reader: the button on GPIO %d is the tap for this boot",
                 BUTTON_GPIO);
        return;
    }
    // rc522_init() returns OK even when the chip is silent, so check the
    // version byte too: 0x00/0xFF is "nothing there", which is exactly the
    // bare-board case this fallback exists for.
    uint8_t v = rc522_version();
    if (v == 0x00 || v == 0xFF) {
        btn_init();
        ESP_LOGW(TAG, "RC522 not answering (version 0x%02X) - the button on "
                      "GPIO %d is the tap for this boot", v, BUTTON_GPIO);
        return;
    }

    s_reader_ok = true;
    ESP_LOGI(TAG, "RC522 RFID trigger ready - tap a card or 'band");
    s_present = false; s_quiet_run = 0; s_present_len = 0;
}

bool trigger_poll(uint8_t *uid, uint8_t *uid_len)
{
    if (uid_len) *uid_len = 0;

    if (!s_reader_ok) return btn_poll(uid, uid_len);   // no reader fitted/answering

    uint8_t raw[10], raw_len = 0;

    // While watching, sample and report nothing: no moment starts, so the
    // cadence stays even and the measurement isn't of the show.
    if (s_watching) {
        int64_t t = esp_timer_get_time();
        watch_sample(rc522_probe(raw, &raw_len), t);
        if (t >= s_watch_end_us) s_watching = false;
        return false;
    }

    rc522_keep_alive();        // a reader that lost its set-up reads nothing, for ever

    if (!rc522_read_uid(raw, &raw_len)) {
        // A miss. Only a RUN of them means the field is empty - one on its own
        // is the alternation above, and reacting to it is what made a resting
        // card interrupt itself.
        if (s_present && ++s_quiet_run >= ABSENT_POLLS) {
            s_present     = false;
            s_present_len = 0;
            ESP_LOGD(TAG, "card left the field");
        }
        return false;
    }

    s_quiet_run = 0;

    // The whole UID the reader gave us, not the first four bytes of it. This
    // clamp was invisible while rc522_probe() only ever returned four - now
    // that it runs the second cascade level, cutting here would have thrown
    // away the part of a 7-byte UID that actually distinguishes one NTAG from
    // another, one line after the driver went to the trouble of reading it.
    uint8_t n = raw_len < UID_LEN_MAX ? raw_len : UID_LEN_MAX;

    // Already present, same card: not a new tap. This is the resting case, and
    // it is the one that has to stay silent.
    if (s_present && s_present_len == n && memcmp(s_present_uid, raw, n) == 0)
        return false;

    // Either the field was empty, or a different card is on it now - swapping
    // one for another fast enough to skip the gap is still two taps.
    s_present     = true;
    s_present_len = n;
    memcpy(s_present_uid, raw, n);

    for (int i = 0; i < n; i++) uid[i] = raw[i];
    if (uid_len) *uid_len = n;

    char hex[3 * 10 + 1] = {0};
    for (int i = 0; i < raw_len && i < 10; i++) snprintf(hex + i * 3, 4, "%02X ", raw[i]);
    ESP_LOGI(TAG, "Card detected, UID: %s", hex);
    return true;
}

void trigger_flush(void)
{
    if (!s_reader_ok) { btn_flush(); return; }

    // Deliberately does nothing to presence. A card still on the reader when a
    // show ends is still present, so it can't re-fire - which is #52, and it is
    // fixed by the state machine rather than by the cooldown this used to
    // restart. Kept as a hook because main.c calls it at the end of a moment
    // and the PN532/button builds still need one.
}

#elif TRIGGER_USE_NFC
// ===========================================================================
// NFC implementation - PN532 over I2C. A band tap is one trigger.
// ===========================================================================
#include "pn532.h"

static int64_t s_last_trigger_us = 0;   // re-trigger cooldown

static void log_uid(const uint8_t *uid, uint8_t len)
{
    char hex[3 * 7 + 1] = {0};
    for (int i = 0; i < len && i < 7; i++) {
        snprintf(hex + i * 3, 4, "%02X ", uid[i]);
    }
    ESP_LOGI(TAG, "Band detected, UID: %s", hex);
}

static void nfc_report_ready(void)
{
    uint32_t ver = 0;
    if (pn532_get_firmware_version(&ver)) {
        ESP_LOGI(TAG, "PN532 firmware 0x%08" PRIx32 " - NFC trigger ready", ver);
    } else {
        ESP_LOGW(TAG, "PN532 did not report firmware; will still try to read bands");
    }
}

#if PN532_USE_IRQ
// ---- Interrupt-driven: the PN532 pulls IRQ LOW when a band is found -------
#include "driver/gpio.h"

static volatile bool s_irq_fired = false;
static bool s_armed = false;

static void IRAM_ATTR pn532_irq_isr(void *arg)
{
    s_irq_fired = true;
}

// (Re)arm detection, clearing any IRQ edge left over from the ACK phase so we
// only react to the *next* one, which means "a band was found".
static void nfc_arm(void)
{
    s_armed = pn532_start_passive_detection();
    s_irq_fired = false;
}

void trigger_init(void)
{
    if (pn532_init() != ESP_OK) {
        ESP_LOGE(TAG, "PN532 init failed - is the module in I2C mode and powered?");
        return;
    }
    nfc_report_ready();

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PN532_IRQ_GPIO,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,          // IRQ is open-drain, active low
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_NEGEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));

    esp_err_t e = gpio_install_isr_service(0);
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(e);
    ESP_ERROR_CHECK(gpio_isr_handler_add(PN532_IRQ_GPIO, pn532_irq_isr, NULL));

    nfc_arm();
    ESP_LOGI(TAG, "NFC IRQ trigger ready on GPIO %d", PN532_IRQ_GPIO);
}

bool trigger_poll(uint8_t *uid, uint8_t *uid_len)
{
    if (uid_len) *uid_len = 0;
    int64_t now = esp_timer_get_time();

    if (!s_armed) {           // a previous arm failed (bus hiccup) - keep trying
        nfc_arm();
        return false;
    }
    if (!s_irq_fired) {
        return false;         // nothing waiting - the idle animation stays smooth
    }
    s_irq_fired = false;

    uint8_t raw[7], raw_len = 0;
    bool found = pn532_read_detected_target(raw, &raw_len);
    nfc_arm();                // re-arm for the next band

    if (!found) return false;
    if ((now - s_last_trigger_us) < (int64_t)NFC_RETRIGGER_MS * 1000) {
        return false;         // same band still lingering on the reader
    }
    s_last_trigger_us = now;
    uint8_t n = raw_len < 4 ? raw_len : 4;
    for (int i = 0; i < n; i++) uid[i] = raw[i];
    if (uid_len) *uid_len = n;
    log_uid(raw, raw_len);
    return true;
}

void trigger_flush(void)
{
    s_irq_fired = false;                    // drop a detection raised during the show
    nfc_arm();
    s_last_trigger_us = esp_timer_get_time();
}

#else   // PN532_USE_IRQ == 0
// ---- Polled fallback: short blocking read each poll ----------------------
void trigger_init(void)
{
    if (pn532_init() != ESP_OK) {
        ESP_LOGE(TAG, "PN532 init failed - is the module in I2C mode and powered?");
        return;
    }
    nfc_report_ready();
    s_last_trigger_us = 0;
}

bool trigger_poll(uint8_t *uid, uint8_t *uid_len)
{
    if (uid_len) *uid_len = 0;
    uint8_t raw[7], raw_len = 0;
    if (!pn532_read_passive_target(raw, &raw_len, 50)) {
        return false;
    }
    int64_t now = esp_timer_get_time();
    if ((now - s_last_trigger_us) < (int64_t)NFC_RETRIGGER_MS * 1000) {
        return false;
    }
    s_last_trigger_us = now;
    uint8_t n = raw_len < 4 ? raw_len : 4;
    for (int i = 0; i < n; i++) uid[i] = raw[i];
    if (uid_len) *uid_len = n;
    log_uid(raw, raw_len);
    return true;
}

void trigger_flush(void)
{
    s_last_trigger_us = esp_timer_get_time();
}
#endif  // PN532_USE_IRQ

#else
// ===========================================================================
// Button only - no reader compiled in at all. The helpers above are the
// implementation; this is just the public face of them.
// ===========================================================================
void trigger_init(void)
{
    btn_init();
    ESP_LOGI(TAG, "Button trigger ready on GPIO %d (active %s)",
             BUTTON_GPIO, BUTTON_ACTIVE_LOW ? "LOW" : "HIGH");
}

bool trigger_poll(uint8_t *uid, uint8_t *uid_len) { return btn_poll(uid, uid_len); }
void trigger_flush(void)                          { btn_flush(); }

#endif // TRIGGER_USE_NFC

#if !TRIGGER_USE_RC522
const char *trigger_source(void) { return "button"; }

// Watch mode measures the RC522's answers specifically. There is nothing
// equivalent to measure on a button, and the PN532 reports presence itself.
void trigger_watch_start(int seconds, const char *note)
{
    (void)seconds; (void)note;
    printf("reader watch is RC522-only on this build\n");
}
bool trigger_watch_active(void) { return false; }
void trigger_watch_report(void) { printf("reader watch is RC522-only on this build\n"); }
#endif
