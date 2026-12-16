#include "audio.h"
#include "embedded.h"
#include "heapstat.h"
#include "config.h"

#include <stdio.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <dirent.h>
#include <strings.h>
#include "esp_random.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/i2s_std.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_heap_caps.h"         // what a clip costs to play, logged once
#include "esp_memory_utils.h"      // esp_ptr_external_ram - PSRAM or internal?
#include "mp3dec.h"
#include "esp_timer.h"
#include "bootlog.h"                // Helix, via chmorgan/esp-libhelix-mp3

static const char *TAG = "audio";

// I2S output channel (transmit).
static i2s_chan_handle_t s_tx = NULL;

// The rate the I2S clock is currently configured for. We retune it per file so
// clips recorded at different rates (e.g. 16 kHz voice, 22050 Hz stingers) all
// play at the correct pitch instead of assuming one fixed rate.
static uint32_t s_cur_rate = AUDIO_SAMPLE_RATE;
static volatile bool s_stop_req = false;   // cut the current clip short

// Requests from other tasks: fixed-size path strings on a queue.
//
// The SAME constant countdown.c builds its paths with, not a second number that
// happens to match. It was 64 while CD_PATH_MAX was 96, and countdown.h already
// spells out what that costs: the smaller of two disagreeing buffers wins
// silently, and truncation here does not error - it produces a path that
// resolves to nothing, the tap falls back to a cue, and it sounds fine. A bug
// you can only find by noticing an absence, on a shelf, in someone else's
// house.
//
// Nothing had been long enough to reach it. The layout in docs/media-layout.md
// puts pak/<n>/ in front of every clip path, so it would have.
//
// Cost of widening: the request queue goes 8x64 to 8x96 (+256 bytes of heap)
// and the deepest stack frame here grows 160 bytes against a 6144-byte task
// stack. Both are noise; two numbers that must agree and cannot check each
// other are not.
#include "countdown.h"          // CD_PATH_MAX, and the static assert behind it
#define PATH_MAX_LEN CD_PATH_MAX
static QueueHandle_t s_req_q = NULL;

// Set true on request, cleared by the audio task when the file finishes.
static volatile bool s_playing = false;

// Clips that got as far as playing, and clips that could not start because
// their buffers or decoder would not fit in memory. Counters rather than a
// flag, so a caller compares before and after its own audio_play() without a
// race over who cleared what. Only MEMORY failures count here: a missing or
// unreadable clip will not start however long anybody waits, so it is not a
// reason to retry (main.c's play_or_swirl()).
static volatile uint32_t s_starts = 0;
static volatile uint32_t s_start_fails = 0;

// Streaming buffers. 512 mono frames per read; expanded to stereo for I2S.
#define CHUNK_FRAMES 512
#define I2S_DMA_DESCS   8      // 8 x 360 frames = 2880 frames, ~130 ms at 22.05 kHz
#define I2S_DMA_FRAMES  360
// A clip this size or smaller is read into PSRAM whole before it plays, so the
// decoder never waits on the filesystem mid-clip (a pack sync shares its lock).
#define PRELOAD_MAX     (1024 * 1024)

// ---------------------------------------------------------------------------
// Volume: runtime 0..256 (256 = unity). Driven by the optional pot on an ADC
// pin; if the pot is disabled it just stays at AUDIO_VOLUME.
// ---------------------------------------------------------------------------
static volatile int s_volume = AUDIO_VOLUME;
static volatile int s_pot_raw = -1;       // last reading, for the `volume` command

#if USE_VOLUME_POT
#include "esp_adc/adc_oneshot.h"
static adc_oneshot_unit_handle_t s_adc = NULL;
static adc_channel_t             s_vol_ch;

// The ends of the knob's travel, in raw ADC counts (0..4095). A pot turned all
// the way down does not read 0 - wiper resistance and ADC offset leave a few
// dozen counts - and the old straight mapping turned those into a quiet but
// audible volume (Ben, 13 Sep 2026: "as low as it can go, and I'm still hearing
// audio"). Below POT_DEAD_LOW is silence; above POT_DEAD_HIGH is full.
// Calibrate against `volume` on the CLI, which prints the raw reading.
#define POT_DEAD_LOW   120
#define POT_DEAD_HIGH  3900

// Half straight, half squared. Loudness is heard roughly logarithmically, so a
// straight line spends the bottom of the knob going from silent to already
// loud; but squared alone was too steep for this pot - on magic2 a third of the
// way up (raw 1332) gave 22 of 256 and sounded barely there (15 Sep 2026). The
// blend keeps fine control near silence and puts that position near 50.
static int pot_to_volume(int raw)
{
    if (raw <= POT_DEAD_LOW)  return 0;
    if (raw >= POT_DEAD_HIGH) return 256;
    long x = (long)(raw - POT_DEAD_LOW) * 256 / (POT_DEAD_HIGH - POT_DEAD_LOW);   // 0..256
    return (int)((x * x / 256 + x) / 2);
}

static bool pot_read(int *vol)
{
    int raw = 0;
    if (!s_adc || adc_oneshot_read(s_adc, s_vol_ch, &raw) != ESP_OK) return false;
    s_pot_raw = raw;
    *vol = pot_to_volume(raw);
    return true;
}

static void volume_pot_init(void)
{
    adc_unit_t unit;
    if (adc_oneshot_io_to_channel(VOLUME_POT_GPIO, &unit, &s_vol_ch) != ESP_OK) {
        ESP_LOGW(TAG, "GPIO %d is not ADC-capable; volume knob disabled", VOLUME_POT_GPIO);
        return;
    }
    adc_oneshot_unit_init_cfg_t ucfg = { .unit_id = unit };
    if (adc_oneshot_new_unit(&ucfg, &s_adc) != ESP_OK) { s_adc = NULL; return; }
    adc_oneshot_chan_cfg_t ccfg = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };
    adc_oneshot_config_channel(s_adc, s_vol_ch, &ccfg);

    // Start where the knob IS. s_volume used to begin at AUDIO_VOLUME (full) and
    // only crept toward the knob a quarter-step per chunk once a clip played, so
    // with the knob down the boot greeting said "Wel-" at full volume and then
    // vanished (Ben, 15 Sep 2026).
    int v;
    if (pot_read(&v)) s_volume = v;
    ESP_LOGI(TAG, "Volume knob active on GPIO %d (raw %d -> volume %d)",
             VOLUME_POT_GPIO, s_pot_raw, s_volume);
}

// Once per chunk while playing: light smoothing kills ADC jitter.
static void volume_pot_update(void)
{
    int v;
    if (pot_read(&v)) s_volume = (s_volume * 3 + v) / 4;
}

// At the start of every clip: no smoothing, so a knob turned while the device
// sat idle is obeyed from the first sample rather than a quarter-second late.
static void volume_pot_snap(void)
{
    int v;
    if (pot_read(&v)) s_volume = v;
}
#else
static void volume_pot_init(void)   {}
static void volume_pot_update(void) {}
static void volume_pot_snap(void)   {}
#endif

// ---------------------------------------------------------------------------
// Data filesystem (WAVs + the web page). LittleFS now, but still mounted at
// "/spiffs" so the existing asset paths don't change. LittleFS drops SPIFFS's
// 32-char object-name cap and survives a power cut mid-write.
// ---------------------------------------------------------------------------
static void mount_spiffs(void)
{
    esp_vfs_littlefs_conf_t conf = {
        .base_path              = "/spiffs",
        .partition_label        = "storage",
        .format_if_mount_failed = false,
    };
    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LittleFS mount failed (%s). Did you `idf.py flash` the data image?",
                 esp_err_to_name(err));
        return;
    }
    size_t total = 0, used = 0;
    esp_littlefs_info("storage", &total, &used);
    ESP_LOGI(TAG, "LittleFS mounted: %u/%u bytes used", (unsigned)used, (unsigned)total);
}

// ---------------------------------------------------------------------------
// I2S - stereo 16-bit at AUDIO_SAMPLE_RATE. The amp is mono; we feed the same
// sample to both slots so it doesn't matter which one it listens to.
// ---------------------------------------------------------------------------
// One count per DMA buffer (I2S_DMA_FRAMES frames, ~16 ms) the hardware had
// to send without fresh audio: a dropout. Only meaningful while a clip plays -
// the idle loop keeps the ring full of silence - so clips read it at their
// first and last write.
static volatile uint32_t s_underruns;
static bool IRAM_ATTR i2s_underrun_cb(i2s_chan_handle_t h, i2s_event_data_t *e, void *ctx)
{
    s_underruns++;
    return false;
}

static void setup_i2s(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    // The default ring is 6 x 240 frames, about 65 ms at 22.05 kHz: any hiccup
    // longer than that - a flash erase, a busy filesystem - was audible. This
    // is about 130 ms (11.5 KB of internal DMA RAM), at the cost of a tap's
    // sound starting up to ~65 ms later behind the idle silence.
    chan_cfg.dma_desc_num  = I2S_DMA_DESCS;
    chan_cfg.dma_frame_num = I2S_DMA_FRAMES;
    // If the decoder still runs dry, play silence. Without this the hardware
    // loops the last ring of audio - the repeating "stutter" people heard.
    chan_cfg.auto_clear = true;
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &s_tx, NULL));
    i2s_event_callbacks_t cbs = { .on_send_q_ovf = i2s_underrun_cb };
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(s_tx, &cbs, NULL));

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
                        I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_BCLK_GPIO,
            .ws   = I2S_WS_GPIO,
            .dout = I2S_DOUT_GPIO,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_tx, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(s_tx));
    ESP_LOGI(TAG, "I2S up: %d Hz on BCLK=%d WS=%d DOUT=%d",
             AUDIO_SAMPLE_RATE, I2S_BCLK_GPIO, I2S_WS_GPIO, I2S_DOUT_GPIO);
}

// Retune the I2S clock to `rate` (no-op if already there). Requires briefly
// disabling the channel, so only call it from the audio task between clips.
static void i2s_set_rate(uint32_t rate)
{
    if (rate == s_cur_rate) return;
    i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    i2s_channel_disable(s_tx);
    esp_err_t r = i2s_channel_reconfig_std_clock(s_tx, &clk);
    i2s_channel_enable(s_tx);
    if (r == ESP_OK) { s_cur_rate = rate; ESP_LOGI(TAG, "I2S retuned to %u Hz", (unsigned)rate); }
    else               ESP_LOGW(TAG, "I2S retune to %u Hz failed: %s", (unsigned)rate, esp_err_to_name(r));
}

// Peak-hold of recent output, for LED effects that follow the sound. Every
// sample raises it; audio_level() lets it fall. Sampling the raw amplitude
// instead would strobe - this holds each syllable's peak so the decay between
// them is what shows.
static volatile uint8_t s_level = 0;

// Write one mono int16 to both stereo slots, applying software volume.
static inline void mono_to_stereo(int16_t sample, int16_t out[2])
{
    // Level BEFORE volume. The pulse follows what the clip is doing, not how
    // loud the room wants it.
    //
    // Measured the other way round: with the knob turned down the level peaked
    // at 57 of 255 where the effect is tuned for ~165, so the cheeky pulse
    // swung over roughly 18 distinct brightness values instead of 120. That
    // reads as a choppy animation, and it is one - at that range consecutive
    // frames round to the same value and the light genuinely stops moving.
    // Turning the volume down should not dim the light show.
    int32_t a = sample < 0 ? -(int32_t)sample : sample;   // int32: -32768 negates out of range
    uint8_t l = (uint8_t)(a >> 7);                        // 0..255
    if (l > s_level) s_level = l;

    int vol = s_volume;
    if (vol != 256) {
        int32_t s = ((int32_t)sample * vol) >> 8;
        if (s >  32767) s =  32767;
        if (s < -32768) s = -32768;
        sample = (int16_t)s;
    }

    out[0] = sample;
    out[1] = sample;
}

uint8_t audio_level(void)
{
    uint8_t v = s_level;
    // Decay on read rather than on a timer: the caller is an animation loop at a
    // steady frame rate, so this is the release, and it costs no extra task.
    s_level = (uint8_t)((v * 3) / 4);
    return v;
}

// ---------------------------------------------------------------------------
// Per-clip timing. Every write of clip audio goes through clip_write(), which
// notes the longest stretch the task spent away from I2S (reading, decoding,
// or simply not scheduled) and the dropout count across the clip. One line per
// clip lands in the log and in bootlog's clip list - the numbers that say
// whether a stutter happened, instead of an ear on the bench.
// ---------------------------------------------------------------------------
static struct {
    bool     started;
    uint32_t ur0;           // s_underruns at the first write
    int64_t  last_end;      // when the previous write returned
    int64_t  max_work;      // longest gap between writes, us
} s_cs;

static void clip_begin(void) { memset(&s_cs, 0, sizeof(s_cs)); }

static void clip_write(const void *buf, size_t bytes)
{
    size_t w;
    int64_t now = esp_timer_get_time();
    if (s_cs.started) {
        int64_t work = now - s_cs.last_end;
        if (work > s_cs.max_work) s_cs.max_work = work;
    }
    i2s_channel_write(s_tx, buf, bytes, &w, portMAX_DELAY);
    if (!s_cs.started) { s_cs.started = true; s_cs.ur0 = s_underruns; }
    s_cs.last_end = esp_timer_get_time();
}

static void clip_end(const char *path, int load_ms, long bytes, bool in_mem)
{
    uint32_t drops = s_cs.started ? s_underruns - s_cs.ur0 : 0;
    char line[BOOTLOG_CLIP_LEN];
    snprintf(line, sizeof(line), "(%lld) %s: load %d ms (%ld B, %s), %lu dropout(s), longest stall %lld ms",
             (long long)(esp_timer_get_time() / 1000), path, load_ms, bytes,
             in_mem ? "memory" : "streamed", (unsigned long)drops,
             (long long)(s_cs.max_work / 1000));
    if (drops) ESP_LOGW(TAG, "clip %s", line);
    else       ESP_LOGI(TAG, "clip %s", line);
    bootlog_clip(line);
}

// ---------------------------------------------------------------------------
// Minimal WAV parsing. We walk the RIFF chunks rather than assuming the data
// starts at byte 44, so files with extra LIST/fact chunks still play.
// Expects PCM 16-bit; handles mono or stereo; assumes AUDIO_SAMPLE_RATE.
// ---------------------------------------------------------------------------
static uint32_t rd_u32(FILE *f) { uint8_t b[4]; fread(b,1,4,f); return b[0]|(b[1]<<8)|(b[2]<<16)|((uint32_t)b[3]<<24); }
static uint16_t rd_u16(FILE *f) { uint8_t b[2]; fread(b,1,2,f); return b[0]|(b[1]<<8); }

static void stream_stereo(FILE *f, uint32_t data_bytes)
{
    int16_t *in  = malloc(CHUNK_FRAMES * 2 * sizeof(int16_t)); // stereo in
    int16_t *out = malloc(CHUNK_FRAMES * 2 * sizeof(int16_t));
    if (!in || !out) { ESP_LOGE(TAG, "OOM"); s_start_fails++; free(in); free(out); return; }
    s_starts++;

    uint32_t remaining = data_bytes;
    while (remaining >= 4) {                          // 4 bytes = one stereo frame
        if (s_stop_req) break;                        // interrupted -> stop promptly
        volume_pot_update();
        uint32_t want = CHUNK_FRAMES * 4;
        if (want > remaining) want = remaining;
        size_t got = fread(in, 1, want, f);
        if (got == 0) break;
        int frames = got / 4;
        for (int i = 0; i < frames; i++) {
            int16_t mixed = (int16_t)(((int32_t)in[i*2] + in[i*2+1]) / 2); // downmix L+R
            mono_to_stereo(mixed, &out[i*2]);
        }
        clip_write(out, frames * 4);
        remaining -= got;
    }
    free(in);
    free(out);
}

static void stream_mono(FILE *f, uint32_t data_bytes)
{
    int16_t *in  = malloc(CHUNK_FRAMES * sizeof(int16_t));        // mono in
    int16_t *out = malloc(CHUNK_FRAMES * 2 * sizeof(int16_t));    // stereo out
    if (!in || !out) { ESP_LOGE(TAG, "OOM"); s_start_fails++; free(in); free(out); return; }
    s_starts++;

    uint32_t remaining = data_bytes;
    while (remaining >= 2) {                          // 2 bytes = one mono sample
        if (s_stop_req) break;                        // interrupted -> stop promptly
        volume_pot_update();
        uint32_t want = CHUNK_FRAMES * 2;
        if (want > remaining) want = remaining;
        size_t got = fread(in, 1, want, f);
        if (got == 0) break;
        int samples = got / 2;
        for (int i = 0; i < samples; i++) {
            mono_to_stereo(in[i], &out[i*2]);
        }
        clip_write(out, samples * 4);
        remaining -= got;
    }
    free(in);
    free(out);
}

// Takes ownership of `f` (closes it), like play_mp3_f().
static void play_wav_f(FILE *f, const char *path)
{

    char riff[4], wave[4];
    fread(riff, 1, 4, f);            // "RIFF"
    rd_u32(f);                       // overall size (ignored)
    fread(wave, 1, 4, f);            // "WAVE"
    if (memcmp(riff, "RIFF", 4) || memcmp(wave, "WAVE", 4)) {
        ESP_LOGE(TAG, "%s is not a WAV", path);
        fclose(f);
        return;
    }

    uint16_t channels = 1, bits = 16;
    uint32_t rate = AUDIO_SAMPLE_RATE;
    uint32_t data_bytes = 0;
    bool have_data = false;

    // Walk chunks until we find "data".
    char id[4];
    while (fread(id, 1, 4, f) == 4) {
        uint32_t csz = rd_u32(f);
        if (memcmp(id, "fmt ", 4) == 0) {
            rd_u16(f);                    // audio format (1 = PCM)
            channels = rd_u16(f);
            rate     = rd_u32(f);
            rd_u32(f);                    // byte rate
            rd_u16(f);                    // block align
            bits     = rd_u16(f);
            if (csz > 16) fseek(f, csz - 16, SEEK_CUR);   // skip any extension
        } else if (memcmp(id, "data", 4) == 0) {
            data_bytes = csz;
            have_data  = true;
            break;                        // audio samples start right here
        } else {
            fseek(f, csz + (csz & 1), SEEK_CUR);          // skip, chunks are word-aligned
        }
    }

    if (!have_data || bits != 16) {
        ESP_LOGE(TAG, "%s: unsupported (bits=%u, data=%s)", path, bits, have_data ? "yes" : "no");
        fclose(f);
        return;
    }
    i2s_set_rate(rate);        // honor the file's own sample rate (correct pitch)

    ESP_LOGI(TAG, "Playing %s (%s, %u Hz, %u bytes)", path, channels == 1 ? "mono" : "stereo",
             (unsigned)rate, (unsigned)data_bytes);
    if (channels == 1) stream_mono(f, data_bytes);
    else               stream_stereo(f, data_bytes);

    fclose(f);
}

// ---------------------------------------------------------------------------
// MP3 (Helix). Decoded frame by frame straight into I2S, so RAM use is fixed
// no matter how long the clip is - a three-minute song costs the same as a
// one-second one. Speech at 16 kHz mono lands around 8x smaller than the
// equivalent WAV, which is what keeps the data partition from filling up.
// ---------------------------------------------------------------------------
#define MP3_INBUF   (2 * MAINBUF_SIZE)                    // one frame + refill slack
#define MP3_MAXSAMP (MAX_NGRAN * MAX_NSAMP * MAX_NCHAN)   // biggest frame Helix emits

// The clip buffers go to PSRAM when there is PSRAM, and to internal RAM when
// there is not, so the same image plays on either board. heap_caps_free()
// frees both, and free() would too - these are one heap with two pools.
static void *mp3_buf_alloc(size_t n)
{
    return heap_caps_malloc_prefer(n, 2,
                                   MALLOC_CAP_SPIRAM   | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

// An ID3v2 tag sits in front of the audio and can contain bytes that look like
// a frame header, so skip it properly rather than letting the sync search walk
// into it. Leaves the file positioned at the first real frame.
static void skip_id3v2(FILE *f)
{
    uint8_t h[10];
    if (fread(h, 1, sizeof(h), f) != sizeof(h)) { fseek(f, 0, SEEK_SET); return; }
    if (memcmp(h, "ID3", 3) != 0) { fseek(f, 0, SEEK_SET); return; }
    // Size is 4 sync-safe bytes (7 bits each), excluding this 10-byte header.
    uint32_t sz = ((uint32_t)(h[6] & 0x7F) << 21) | ((uint32_t)(h[7] & 0x7F) << 14) |
                  ((uint32_t)(h[8] & 0x7F) <<  7) |  (uint32_t)(h[9] & 0x7F);
    if (h[5] & 0x10) sz += 10;                  // footer present
    fseek(f, 10 + (long)sz, SEEK_SET);
    ESP_LOGD(TAG, "skipped %u-byte ID3v2 tag", (unsigned)sz);
}

// ---------------------------------------------------------------------------
// Gapless playback.
//
// An MP3 doesn't hold a whole number of frames' worth of audio, so the encoder
// pads it: a lead-in before the first real sample, and silence after the last.
// A decoder that ignores this plays the padding, which is why a naive MP3 of a
// 0.61 s clip comes out 0.68 s long. Standalone sounds don't care. The
// countdown does - it butts clips together to build one sentence, and 74-102 ms
// of silence at every join is an audible stutter.
//
// The amounts are recorded in the LAME/Xing tag in the first frame, so this
// reads them and skips exactly that much. `delay` is the encoder's lead-in;
// 529 is the decoder's own pipeline delay, which every MP3 decoder incurs and
// Helix is no exception.
// ---------------------------------------------------------------------------
typedef struct {
    bool  found;      // a Xing/Info tag was present
    int   skip;       // samples to drop from the very start
    long  emit;       // total samples of real audio, or 0 if unknown
} mp3_gapless_t;

#define MP3_DECODER_DELAY 529

static void parse_gapless(FILE *f, mp3_gapless_t *g)
{
    memset(g, 0, sizeof(*g));
    long start = ftell(f);

    uint8_t h[4];
    if (fread(h, 1, 4, f) != 4 || h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) goto out;

    int ver   = (h[1] >> 3) & 0x03;      // 0=MPEG2.5, 2=MPEG2, 3=MPEG1
    int prot  =  h[1] & 0x01;            // 0 = a 16-bit CRC follows the header
    int mono  = ((h[3] >> 6) & 0x03) == 3;
    int mpeg1 = (ver == 3);
    int spf   = mpeg1 ? 1152 : 576;      // samples per frame, Layer III
    int side  = mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17);

    // Tag sits after the header, the optional CRC, and the side info.
    if (fseek(f, start + 4 + (prot ? 0 : 2) + side, SEEK_SET) != 0) goto out;

    uint8_t tag[4];
    if (fread(tag, 1, 4, f) != 4) goto out;
    if (memcmp(tag, "Xing", 4) != 0 && memcmp(tag, "Info", 4) != 0) goto out;

    uint8_t fl[4];
    if (fread(fl, 1, 4, f) != 4) goto out;
    uint32_t flags = ((uint32_t)fl[0] << 24) | (fl[1] << 16) | (fl[2] << 8) | fl[3];

    long frames = 0;
    if (flags & 0x01) {                              // frame count
        uint8_t b[4];
        if (fread(b, 1, 4, f) != 4) goto out;
        frames = ((long)b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3];
    }
    if (flags & 0x02) fseek(f, 4,   SEEK_CUR);       // byte count
    if (flags & 0x04) fseek(f, 100, SEEK_CUR);       // seek table
    if (flags & 0x08) fseek(f, 4,   SEEK_CUR);       // quality

    // The LAME extension starts here with a 9-byte encoder string; the packed
    // 12-bit delay and 12-bit padding sit 21 bytes in.
    uint8_t lame[24];
    if (fread(lame, 1, sizeof(lame), f) != sizeof(lame)) goto out;
    int delay   = ((int)lame[21] << 4) | (lame[22] >> 4);
    int padding = ((int)(lame[22] & 0x0F) << 8) | lame[23];

    g->found = true;
    g->skip  = delay + MP3_DECODER_DELAY;
    if (frames > 0) {
        long total = frames * (long)spf;             // the tag counts audio frames
        long real  = total - delay - padding;
        g->emit = real > 0 ? real : 0;
    }
    ESP_LOGD(TAG, "gapless: delay=%d padding=%d frames=%ld -> skip %d, emit %ld",
             delay, padding, frames, g->skip, g->emit);
out:
    fseek(f, start, SEEK_SET);                       // always hand the file back unmoved
}

// Takes ownership of `f` (closes it). `path` is only a label for the log - an
// embedded fallback clip is played from memory through fmemopen().
static void play_mp3_f(FILE *f, const char *path)
{
    skip_id3v2(f);

    mp3_gapless_t gap;
    parse_gapless(f, &gap);

    size_t heap_before = heap_int_free();
    HMP3Decoder dec  = MP3InitDecoder();
    size_t heap_mid  = heap_int_free();
    // PSRAM first, internal RAM if there is no PSRAM (or it is full). These
    // three are the per-clip cost that used to collide with a TLS handshake:
    // 17,704 B, of which `out` alone wants 9,216 contiguous. They are copied
    // into the I2S DMA buffers rather than being DMA'd from, so PSRAM is safe
    // here - anything the hardware reads directly must stay internal.
    uint8_t *in      = mp3_buf_alloc(MP3_INBUF);
    int16_t *pcm     = mp3_buf_alloc(MP3_MAXSAMP * sizeof(int16_t));
    // Worst case one frame is all-mono samples, each doubled into stereo.
    int16_t *out     = mp3_buf_alloc(MP3_MAXSAMP * 2 * sizeof(int16_t));
    if (!dec || !in || !pcm || !out) {
        ESP_LOGE(TAG, "MP3 init OOM for %s", path);
        s_start_fails++;
        goto done;
    }
    s_starts++;
    {
        // Once per boot: what a clip costs to play. This is the number that
        // decides whether a tap during a pack sync must wait for it (RAM
        // audit, 15 Sep 2026) - measured, not estimated.
        //
        // The three buffers are FIXED SIZE and identical for every clip, so
        // this cost cannot vary with the file: not its length, not its rate,
        // not mono versus stereo. A boot that logged 60,168 B against 42,396 B
        // on another (17 Sep) was measuring a free-heap DELTA that another task
        // moved in between, not a dearer clip. So the sizes below are stated
        // rather than subtracted, and only the decoder - whose allocation is
        // inside Helix - is still a delta, taken across that call alone.
        static bool s_mp3_cost_logged = false;
        if (!s_mp3_cost_logged) {
            s_mp3_cost_logged = true;
            const unsigned fixed = (unsigned)(MP3_INBUF
                                 + MP3_MAXSAMP * sizeof(int16_t)
                                 + MP3_MAXSAMP * 2 * sizeof(int16_t));
            // Where the buffers landed decides what this costs INTERNAL RAM,
            // which is the budget that runs out: in PSRAM they cost none of it.
            const bool ext = esp_ptr_external_ram(in);
            ESP_LOGI(TAG, "MP3 decoder ~%u B internal + fixed buffers %u B %s "
                          "= %u B per clip "
                          "(heap %u free, %u largest block while playing)",
                     (unsigned)(heap_before > heap_mid ? heap_before - heap_mid : 0),
                     fixed, ext ? "in PSRAM" : "internal",
                     (unsigned)((heap_before > heap_mid ? heap_before - heap_mid : 0)
                                + (ext ? 0 : fixed)),
                     (unsigned)heap_int_free(),
                     (unsigned)heap_int_largest());
        }
    }

    uint8_t *rp    = in;
    int bytesLeft  = 0;
    bool eof       = false, rate_set = false;
    int  frames    = 0, stalls = 0;
    int  toSkip    = gap.found ? gap.skip : 0;   // counts down over the first frames
    long emitted   = 0;

    while (!s_stop_req) {
        // Top up whenever we're inside one frame of running dry. The memmove
        // keeps the unconsumed tail at the front so a frame is never split.
        if (bytesLeft < MAINBUF_SIZE && !eof) {
            if (bytesLeft > 0 && rp != in) memmove(in, rp, bytesLeft);
            rp = in;
            size_t got = fread(in + bytesLeft, 1, MP3_INBUF - bytesLeft, f);
            if (got == 0) eof = true;
            bytesLeft += (int)got;
        }
        if (bytesLeft <= 0) break;

        int off = MP3FindSyncWord(rp, bytesLeft);
        if (off < 0) {                     // nothing frame-like in hand
            if (eof) break;
            bytesLeft = 0;                 // discard and refill
            continue;
        }
        rp += off; bytesLeft -= off;

        int err = MP3Decode(dec, &rp, &bytesLeft, pcm, 0);
        if (err) {
            // A truncated frame at the buffer edge just needs more bytes; the
            // stall counter stops that becoming a spin if the refill can't help.
            if (err == ERR_MP3_INDATA_UNDERFLOW && !eof && ++stalls < 8) continue;
            if (err != ERR_MP3_INDATA_UNDERFLOW)
                ESP_LOGW(TAG, "%s: MP3 error %d after %d frame(s)", path, err, frames);
            break;
        }
        stalls = 0;

        MP3FrameInfo fi;
        MP3GetLastFrameInfo(dec, &fi);
        if (!rate_set) {
            i2s_set_rate((uint32_t)fi.samprate);
            ESP_LOGI(TAG, "Playing %s (MP3, %s, %d Hz, %d kbps)", path,
                     fi.nChans == 1 ? "mono" : "stereo", fi.samprate, fi.bitrate / 1000);
            rate_set = true;
        }

        volume_pot_update();
        int nframes = (fi.nChans == 2) ? fi.outputSamps / 2 : fi.outputSamps;
        int first   = 0;

        // The Xing/Info tag lives in a real frame, so Helix decodes it and hands
        // back a frame of silence. Drop it whole rather than letting it count
        // against the lead-in we're about to skip.
        if (gap.found && frames == 0) { frames++; continue; }

        if (toSkip > 0) {                    // encoder lead-in + decoder delay
            if (toSkip >= nframes) { toSkip -= nframes; frames++; continue; }
            first   = toSkip;
            toSkip  = 0;
        }
        if (gap.emit > 0) {                  // and stop before the trailing padding
            long room = gap.emit - emitted;
            if (room <= 0) break;
            if (nframes - first > room) nframes = first + (int)room;
        }

        for (int i = first; i < nframes; i++) {
            int16_t m = (fi.nChans == 2)
                        ? (int16_t)(((int32_t)pcm[i*2] + pcm[i*2+1]) / 2)   // downmix
                        : pcm[i];
            mono_to_stereo(m, &out[(i - first) * 2]);
        }
        int n = nframes - first;
        if (n > 0) {
            clip_write(out, n * 4);
            emitted += n;
        }
        frames++;
    }

    if (frames == 0) {
        ESP_LOGE(TAG, "%s: no MP3 frames decoded", path);
    } else if (gap.found) {
        // Sample-exact is the whole point: this should match the source WAV's
        // count, which is how gapless gets verified without trusting an ear.
        ESP_LOGI(TAG, "%s: %ld samples emitted (target %ld), %d frames",
                 path, emitted, gap.emit, frames);
    } else {
        ESP_LOGI(TAG, "%s: %ld samples, %d frames (no gapless tag - padding kept)",
                 path, emitted, frames);
    }

done:
    if (dec) MP3FreeDecoder(dec);
    heap_caps_free(in); heap_caps_free(pcm); heap_caps_free(out);
    fclose(f);
}

// audio_resolve() and variant selection live in audiovar.c.

// ---------------------------------------------------------------------------
// Pick a decoder by looking at the file, not its name. Contributed audio is
// often an MP3 called .wav (or the reverse), and a name-based guess turns that
// into silence with no explanation.
// ---------------------------------------------------------------------------
// Open a clip for playing. Small enough, and there is PSRAM: read the whole
// file now and hand back a memory stream over the copy (*mem to free after),
// so nothing mid-clip waits on the filesystem. Otherwise a plain file.
static FILE *open_clip(const char *path, void **mem, long *bytes, bool *in_mem)
{
    *mem = NULL; *bytes = 0; *in_mem = false;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    struct stat st;
    if (fstat(fileno(f), &st) == 0) *bytes = (long)st.st_size;
    if (*bytes <= 0 || *bytes > PRELOAD_MAX) return f;
    void *buf = heap_caps_malloc((size_t)*bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return f;                                  // no PSRAM: stream it
    size_t got = fread(buf, 1, (size_t)*bytes, f);
    if (got != (size_t)*bytes) { heap_caps_free(buf); fseek(f, 0, SEEK_SET); return f; }
    FILE *m = fmemopen(buf, (size_t)*bytes, "rb");
    if (!m) { heap_caps_free(buf); fseek(f, 0, SEEK_SET); return f; }
    fclose(f);
    *mem = buf; *in_mem = true;
    return m;
}

// --- when the clip is not on flash ---------------------------------------------
//
// A tap always makes a sound. The storage partition is not written by an OTA,
// so a device can run firmware whose clips never arrived - a half-finished
// pack, a pack published before the firmware, a rolled-back retirement. The
// chain, in order:
//
//   1. the 1.5.0 name for the same clip: sys/prompt/X -> Program/X, and
//      sys/cue/X -> the partition root, where v1 kept them. An upgraded gift
//      still carries its whole v1 tree.
//   2. a must-have compiled into the firmware (embedded.c) - the few prompts a
//      device needs to get itself back online and updated, plus the chime.
//   3. for anything else under sys/, the embedded chime: the floor of the floor.
//   4. silence, and a log line saying which of the above were tried.
static bool legacy_name(const char *want, char *out, size_t out_sz)
{
    static const struct { const char *v2, *v1; } MAP[] = {
        { "/spiffs/sys/prompt/", "/spiffs/Program/" },
        { "/spiffs/sys/cue/",    "/spiffs/" },
    };
    for (size_t i = 0; i < sizeof(MAP) / sizeof(MAP[0]); i++) {
        size_t n = strlen(MAP[i].v2);
        if (strncmp(want, MAP[i].v2, n) != 0) continue;
        char cand[PATH_MAX_LEN];
        if (snprintf(cand, sizeof(cand), "%s%s", MAP[i].v1, want + n) >= (int)sizeof(cand)) return false;
        return audio_resolve(cand, out, out_sz);
    }
    return false;
}

static bool play_embedded(const char *want, bool chime_ok)
{
    const uint8_t *data; size_t len;
    const char *name = embedded_find(want, &data, &len);
    if (!name && chime_ok && strncmp(want, "/spiffs/sys/", 12) == 0)
        name = embedded_find("chime", &data, &len);
    if (!name) return false;
    FILE *f = fmemopen((void *)data, len, "rb");
    if (!f) return false;
    ESP_LOGW(TAG, "%s is not on flash - playing the built-in '%s'", want, name);
    clip_begin();
    play_mp3_f(f, name);
    clip_end(name, 0, (long)len, true);
    return true;
}

// --- a tone made here, not read from anywhere ------------------------------
// For the "too early" answer to a tap during start-up: two short falling notes
// computed on the fly, so nothing touches the filesystem while a sync is busy
// with it. Plain sine with 8 ms ramps at each end so the notes don't click.
static void play_tone_note(float hz, int ms, int16_t amp)
{
    const int rate = AUDIO_SAMPLE_RATE;
    const int n = rate * ms / 1000, ramp = rate * 8 / 1000;
    int16_t out[2 * 256];
    float ph = 0.0f, step = 2.0f * 3.14159265f * hz / rate;
    for (int i = 0; i < n; ) {
        int k = 0;
        for (; k < 256 && i < n; k++, i++) {
            float env = 1.0f;
            if (i < ramp)          env = (float)i / ramp;
            else if (n - i < ramp) env = (float)(n - i) / ramp;
            mono_to_stereo((int16_t)(amp * env * sinf(ph)), &out[k * 2]);
            ph += step;
            if (ph > 2.0f * 3.14159265f) ph -= 2.0f * 3.14159265f;
        }
        clip_write(out, k * 4);
    }
}

static void play_tone(const char *want)
{
    i2s_set_rate(AUDIO_SAMPLE_RATE);
    clip_begin();
    s_starts++;
    play_tone_note(784.0f, 110, 9000);     // G5
    play_tone_note(523.3f, 170, 9000);     // C5
    clip_end(want, 0, 0, true);
}

static void play_file(const char *want)
{
    volume_pot_snap();
    if (strncmp(want, "tone:", 5) == 0) { play_tone(want); return; }
    char path[PATH_MAX_LEN];
    if (!audio_resolve(want, path, sizeof(path))) {
        // A clip the folder memory picked is not there: forget that folder, so
        // the next tap reads it fresh (audiovar.c - the play-time net).
        audio_forget_dir(want);
        if (legacy_name(want, path, sizeof(path))) {
            ESP_LOGW(TAG, "%s missing - using the 1.5.0 copy %s", want, path);
        } else {
            if (play_embedded(want, true)) return;
            ESP_LOGE(TAG, "No such clip: %s (tried the other extension, the 1.5.0 "
                          "name and the built-in set)", want);
            return;
        }
    }

    int64_t t0 = esp_timer_get_time();
    void *mem; long bytes; bool in_mem;
    FILE *f = open_clip(path, &mem, &bytes, &in_mem);
    if (!f) { ESP_LOGE(TAG, "Cannot open %s", path); audio_forget_dir(path); return; }
    int load_ms = (int)((esp_timer_get_time() - t0) / 1000);
    uint8_t h[3] = { 0 };
    size_t got = fread(h, 1, sizeof(h), f);
    fseek(f, 0, SEEK_SET);
    if (got < 3) { ESP_LOGE(TAG, "%s is too short to identify", path); fclose(f); heap_caps_free(mem); return; }

    clip_begin();
    bool played = true;
    if (memcmp(h, "RIFF", 3) == 0)                        play_wav_f(f, path);
    else if (memcmp(h, "ID3", 3) == 0 ||                  // tagged MP3
             (h[0] == 0xFF && (h[1] & 0xE0) == 0xE0))     // bare frame sync
                                                          play_mp3_f(f, path);
    else {
        ESP_LOGE(TAG, "%s: unrecognised audio (%02X %02X %02X)", path, h[0], h[1], h[2]);
        fclose(f);
        played = false;
    }
    heap_caps_free(mem);                                   // after the stream is closed
    if (played) clip_end(path, load_ms, bytes, in_mem);
}

// ---------------------------------------------------------------------------
// The one task that owns I2S: play a queued file, otherwise stream silence.
// ---------------------------------------------------------------------------
// Something that wants playback held off for a moment (the radio starting -
// see audio_set_hold_check in audio.h). NULL = never hold.
static bool (*s_hold_check)(void) = NULL;
void audio_set_hold_check(bool (*fn)(void)) { s_hold_check = fn; }

static void audio_task(void *arg)
{
    const int SIL_FRAMES = 256;
    int16_t *silence = calloc(SIL_FRAMES * 2, sizeof(int16_t)); // stereo zeros
    char path[PATH_MAX_LEN];
    size_t w;

    for (;;) {
        if (xQueueReceive(s_req_q, path, 0) == pdTRUE) {
            s_playing = true;
            s_stop_req = false;     // clear here: a stop only kills the clip it
                                    // was aimed at, never the next one
            // Don't start the amp while the radio is starting: the two peaks
            // together browned out a unit on a soft supply (2.0.3). Bounded,
            // so a hold that never clears costs ~4 s, not the clip.
            for (int i = 0; s_hold_check && s_hold_check() && i < 80; i++)
                vTaskDelay(pdMS_TO_TICKS(50));
            play_file(path);

            // Only drop the flag once nothing is queued behind this clip.
            //
            // audio_is_playing() is "flag OR queue depth", and clearing the flag
            // unconditionally leaves a gap at every clip boundary: xQueueReceive
            // has already removed the next clip, so the queue reads empty, while
            // the flag is still false from the clip that just ended. A caller
            // sampling in that window - and the sustain loops poll every 20 ms -
            // sees "not playing" and abandons the show mid-phrase.
            //
            // Keeping the flag set whenever work remains closes it: across a
            // composed phrase the flag simply never goes false until the last
            // clip has actually finished.
            if (uxQueueMessagesWaiting(s_req_q) == 0) s_playing = false;
        } else {
            // Keep the amp fed so it stays quiet between sounds.
            i2s_channel_write(s_tx, silence, SIL_FRAMES * 2 * sizeof(int16_t),
                              &w, portMAX_DELAY);
        }
    }
    free(silence);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
void audio_init(void)
{
    mount_spiffs();
    setup_i2s();
    volume_pot_init();
    // Deep enough for a composed countdown phrase (lead-in + number + unit +
    // trailer) plus headroom, so the parts stream back-to-back with no gap.
    s_req_q = xQueueCreate(8, PATH_MAX_LEN);
    // Pinned to core 1, away from app_main and Wi-Fi on core 0. MP3 decoding is
    // real computation, and this task outranks the LED loop (6 against 1), so
    // on a shared core it would win every scheduling contest and the animation
    // would starve. The S3 has a second core; the decoder may as well use it.
    // Stack is above the old 4096: Helix keeps its tables on the heap but still
    // wants more stack than reading WAV bytes ever did.
    xTaskCreatePinnedToCore(audio_task, "audio", 6144, NULL, 6, NULL, 1);
    ESP_LOGI(TAG, "Audio engine started");
}

void audio_volume_get(int *raw, int *volume)
{
    if (raw)    *raw = s_pot_raw;
    if (volume) *volume = s_volume;
}

bool audio_wait_quiet(int max_ms)
{
    int64_t until = esp_timer_get_time() + (int64_t)max_ms * 1000;
    while (audio_is_playing()) {
        if (esp_timer_get_time() >= until) return false;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return true;
}

void audio_play(const char *path)
{
    if (!s_req_q) return;
    char buf[PATH_MAX_LEN];
    strncpy(buf, path, PATH_MAX_LEN - 1);
    buf[PATH_MAX_LEN - 1] = '\0';
    s_playing = true;                        // visible immediately to the caller
    if (xQueueSend(s_req_q, buf, 0) != pdTRUE) {
        s_playing = false;                   // queue full; drop the request
        ESP_LOGW(TAG, "Audio queue full, dropped %s", path);
    }
}

uint32_t audio_starts(void)         { return s_starts; }
uint32_t audio_start_failures(void) { return s_start_fails; }

bool audio_is_playing(void)
{
    // A composed phrase is several queued clips: s_playing drops between them,
    // so also report "playing" while parts are still waiting in the queue.
    // Otherwise a caller waiting on the phrase would bail after the first word.
    return s_playing || (s_req_q && uxQueueMessagesWaiting(s_req_q) > 0);
}

void audio_stop(void)
{
    s_stop_req = true;                       // streaming loops bail at the next chunk
    if (s_req_q) {                           // and drop anything queued behind it
        char drop[PATH_MAX_LEN];
        while (xQueueReceive(s_req_q, drop, 0) == pdTRUE) { }
    }
}
