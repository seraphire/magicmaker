#include "appcfg.h"
#include <string.h>
#include <stdio.h>
#include "nvs.h"
#include "esp_log.h"
#include "config.h"
#include "needhelp.h"

static const char *TAG = "appcfg";
#define NS "appcfg"

// Read a string key into dst (always NUL-terminated). Leaves the caller's
// default in place if the key is missing.
static void get_str(nvs_handle_t h, const char *key, char *dst, size_t sz)
{
    size_t len = sz;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK) return;  // keep default
    dst[sz - 1] = '\0';
}

static int32_t get_i32(nvs_handle_t h, const char *key, int32_t def)
{
    int32_t v = def;
    nvs_get_i32(h, key, &v);
    return v;
}

static uint8_t get_u8(nvs_handle_t h, const char *key, uint8_t def)
{
    uint8_t v = def;
    nvs_get_u8(h, key, &v);
    return v;
}

void appcfg_load(device_config_t *cfg)
{
    // Compiled-in defaults first, so anything unreadable is still valid.
    memset(cfg, 0, sizeof(*cfg));
    strncpy(cfg->device_name, CFG_DEFAULT_DEVICE_NAME, sizeof(cfg->device_name) - 1);
    cfg->trip_year        = CFG_DEFAULT_TRIP_YEAR;
    cfg->trip_month       = CFG_DEFAULT_TRIP_MONTH;
    cfg->trip_day         = CFG_DEFAULT_TRIP_DAY;
    // 0 = UNKNOWN, deliberately, and this is the line the whole of E1 turns on.
    // It was 1, which meant a device upgraded from v1 - where the key does not
    // exist - read back a perfectly plausible one-day trip. See appcfg.h.
    cfg->trip_days        = 0;
    cfg->trip_trail       = 7;
    cfg->countdown_enabled = true;
    cfg->idle_led_enabled  = true;
    cfg->boot_audio_enabled = true;
    cfg->idle_color        = 0x000000FF;      // classic blue breathe
    cfg->ring_leds         = RING_LED_COUNT;  // config.h defaults; per-device in NVS
    cfg->mickey_leds       = MICKEY_LED_COUNT;
    cfg->gap_leds          = GAP_LED_COUNT;   // 0: the two segments abut
    cfg->ring_first        = RING_FIRST;
    cfg->ring_bottom       = 0;               // index 0 is bottom centre
    cfg->quiet_from_min    = QUIET_FROM_MIN;  // 23:00, Ben: "for Joe and
    cfg->quiet_to_min      = QUIET_TO_MIN;    //  Sam, 11pm to 6am"
    cfg->quiet_on          = (QUIET_DEFAULT_ON != 0);
    strncpy(cfg->manifest_url, OTA_MANIFEST_URL, sizeof(cfg->manifest_url) - 1);
    strncpy(cfg->tz, NTP_TZ, sizeof(cfg->tz) - 1);   // the shipped default; a browser overrides it
    cfg->clock_src = CLOCK_SRC_NONE;
    strncpy(cfg->audio_set, "trip", sizeof(cfg->audio_set) - 1);
    strncpy(cfg->trip_label, "The trip", sizeof(cfg->trip_label) - 1);
    strncpy(cfg->trip_icon, "\xF0\x9F\x8F\xB0", sizeof(cfg->trip_icon) - 1);  // castle
    cfg->config_version    = APPCFG_VERSION;

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "No saved config; using defaults");
        return;
    }

    get_str(h, "ssid", cfg->wifi_ssid,     sizeof(cfg->wifi_ssid));
    get_str(h, "pass", cfg->wifi_password, sizeof(cfg->wifi_password));
    get_str(h, "name", cfg->device_name,   sizeof(cfg->device_name));
    cfg->trip_year        = get_i32(h, "trip_y", cfg->trip_year);
    cfg->trip_month       = get_i32(h, "trip_m", cfg->trip_month);
    cfg->trip_day         = get_i32(h, "trip_d", cfg->trip_day);
    cfg->trip_days        = get_i32(h, "trip_n", cfg->trip_days);
    cfg->trip_trail       = get_i32(h, "ttrail", cfg->trip_trail);
    cfg->countdown_enabled = get_u8(h, "cd_en", cfg->countdown_enabled);
    cfg->idle_led_enabled  = get_u8(h, "idle_en", cfg->idle_led_enabled);
    cfg->boot_audio_enabled = get_u8(h, "boot_au", cfg->boot_audio_enabled);
    cfg->idle_color        = (uint32_t)get_i32(h, "idle_col", (int32_t)cfg->idle_color);
    cfg->ring_leds         = get_i32(h, "led_ring", cfg->ring_leds);
    cfg->mickey_leds       = get_i32(h, "led_face", cfg->mickey_leds);
    cfg->gap_leds          = get_i32(h, "led_gap", cfg->gap_leds);
    cfg->ring_first        = get_u8(h, "led_rf", cfg->ring_first);
    cfg->ring_bottom       = get_i32(h, "led_bot", cfg->ring_bottom);
    cfg->quiet_from_min    = get_i32(h, "qfrom", cfg->quiet_from_min);
    cfg->quiet_to_min      = get_i32(h, "qto",   cfg->quiet_to_min);
    cfg->quiet_on          = get_u8(h,  "qon",   cfg->quiet_on);
    get_str(h, "manif", cfg->manifest_url, sizeof(cfg->manifest_url));
    get_str(h, "betau", cfg->ota_beta_url, sizeof(cfg->ota_beta_url));
    cfg->ota_channel = (uint8_t)get_i32(h, "otachan", cfg->ota_channel);
    get_str(h, "tz",    cfg->tz,          sizeof(cfg->tz));
    cfg->clock_src = get_u8(h, "clksrc", cfg->clock_src);
    get_str(h, "assetu", cfg->assets_url, sizeof(cfg->assets_url));
    get_str(h, "assetb", cfg->assets_beta_url, sizeof(cfg->assets_beta_url));
    get_str(h, "aset",   cfg->audio_set,  sizeof(cfg->audio_set));
    get_str(h, "tlabel", cfg->trip_label, sizeof(cfg->trip_label));
    get_str(h, "ticon",  cfg->trip_icon,  sizeof(cfg->trip_icon));
    get_str(h, "vorder", cfg->voice_order, sizeof(cfg->voice_order));
    get_str(h, "vseason", cfg->voice_season, sizeof(cfg->voice_season));
    cfg->config_version    = (uint32_t)get_i32(h, "ver", cfg->config_version);
    nvs_close(h);

    // Debug, not info: occ_get() synthesises the trip occasion from this config
    // on every call, so listing the occasions - or deciding which one speaks on
    // a tap - loads it eight times and buried the actual event in a wall of
    // identical lines. The read itself is cheap (NVS keeps its own page cache);
    // it was only ever the logging that made it look expensive.
    ESP_LOGD(TAG, "Loaded config: ssid='%s' name='%s' trip=%04d-%02d-%02d",
             cfg->wifi_ssid, cfg->device_name,
             cfg->trip_year, cfg->trip_month, cfg->trip_day);
}

esp_err_t appcfg_save(const device_config_t *cfg)
{
    nvs_handle_t h;
    esp_err_t r = nvs_open(NS, NVS_READWRITE, &h);
    if (r != ESP_OK) return r;

    nvs_set_str(h, "ssid", cfg->wifi_ssid);
    nvs_set_str(h, "pass", cfg->wifi_password);
    nvs_set_str(h, "name", cfg->device_name);
    nvs_set_i32(h, "trip_y", cfg->trip_year);
    nvs_set_i32(h, "trip_m", cfg->trip_month);
    nvs_set_i32(h, "trip_d", cfg->trip_day);
    nvs_set_i32(h, "trip_n", cfg->trip_days);
    nvs_set_i32(h, "ttrail", cfg->trip_trail);
    nvs_set_u8(h, "cd_en",  cfg->countdown_enabled ? 1 : 0);
    nvs_set_u8(h, "idle_en", cfg->idle_led_enabled ? 1 : 0);
    nvs_set_u8(h, "boot_au", cfg->boot_audio_enabled ? 1 : 0);
    nvs_set_i32(h, "idle_col", (int32_t)cfg->idle_color);
    nvs_set_i32(h, "led_ring", cfg->ring_leds);
    nvs_set_i32(h, "led_face", cfg->mickey_leds);
    nvs_set_i32(h, "led_gap", cfg->gap_leds);
    nvs_set_u8(h, "led_rf", cfg->ring_first ? 1 : 0);
    nvs_set_i32(h, "led_bot", cfg->ring_bottom);
    nvs_set_i32(h, "qfrom", cfg->quiet_from_min);
    nvs_set_i32(h, "qto",   cfg->quiet_to_min);
    nvs_set_u8(h,  "qon",   cfg->quiet_on ? 1 : 0);
    nvs_set_str(h, "manif", cfg->manifest_url);
    nvs_set_str(h, "betau", cfg->ota_beta_url);
    nvs_set_i32(h, "otachan", cfg->ota_channel);
    nvs_set_str(h, "tz",    cfg->tz);
    nvs_set_u8(h,  "clksrc", cfg->clock_src);
    nvs_set_str(h, "assetu", cfg->assets_url);
    nvs_set_str(h, "assetb", cfg->assets_beta_url);
    nvs_set_str(h, "aset",   cfg->audio_set);
    nvs_set_str(h, "tlabel", cfg->trip_label);
    nvs_set_str(h, "ticon",  cfg->trip_icon);
    nvs_set_str(h, "vorder", cfg->voice_order);
    nvs_set_str(h, "vseason", cfg->voice_season);
    nvs_set_i32(h, "ver", (int32_t)APPCFG_VERSION);

    r = nvs_commit(h);
    nvs_close(h);
    if (r == ESP_OK) ESP_LOGI(TAG, "Saved config (ssid='%s')", cfg->wifi_ssid);

    // Re-derive "is anything about this config unanswerable" here rather than at
    // each of the five callers that write config - the page, the import, three
    // CLI commands - because a check the caller has to remember is a check that
    // gets forgotten by the sixth one. needhelp is RAM-only and re-derived
    // exactly so this can be cheap and unconditional: answering the question
    // clears the notice on the same call that answers it.
    //
    // After nvs_close(), because the review reads the occasion table and the
    // trip occasion is synthesised from this namespace.
    if (r == ESP_OK) needhelp_review_config(cfg);
    return r;
}

const char *appcfg_ota_url(const device_config_t *cfg)
{
    if (!cfg) return "";
    // Beta falls back to stable when no beta URL is set, so a device switched to
    // beta before a beta exists checks the stable manifest rather than nothing -
    // silence would look identical to "no update available".
    if (cfg->ota_channel == OTA_CHAN_BETA && cfg->ota_beta_url[0])
        return cfg->ota_beta_url;
    return cfg->manifest_url;
}

const char *appcfg_assets_url(const device_config_t *cfg)
{
    if (!cfg) return "";
    // Same fallback as the manifest, and for the same reason: a unit switched to
    // beta before a beta pack exists should keep syncing the pack it has. Losing
    // its audio would be a far louder failure than checking the stable one.
    if (cfg->ota_channel == OTA_CHAN_BETA && cfg->assets_beta_url[0])
        return cfg->assets_beta_url;
    return cfg->assets_url;
}

const char *appcfg_channel_name(const device_config_t *cfg)
{
    return (cfg && cfg->ota_channel == OTA_CHAN_BETA) ? "beta" : "stable";
}

void appcfg_set_ota_url(device_config_t *cfg, const char *url)
{
    if (!cfg || !url) return;
    char *dst = (cfg->ota_channel == OTA_CHAN_BETA && cfg->ota_beta_url[0])
              ? cfg->ota_beta_url : cfg->manifest_url;
    size_t sz = sizeof(cfg->manifest_url);       // both fields are the same size
    snprintf(dst, sz, "%s", url);
}

bool appcfg_has_wifi(const device_config_t *cfg)
{
    return cfg->wifi_ssid[0] != '\0';
}

void appcfg_clear_wifi(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, "ssid");     // NOT_FOUND is fine
    nvs_erase_key(h, "pass");
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGW(TAG, "Wi-Fi credentials cleared (recovery)");
}

bool appcfg_trip_len_known(const device_config_t *cfg)
{
    return cfg && cfg->trip_days >= 1;
}

int appcfg_trip_len(const device_config_t *cfg)
{
    return appcfg_trip_len_known(cfg) ? cfg->trip_days : 1;
}

// The migration this file exists to survive, exercised rather than argued.
//
// It is written against real NVS and not a mock, because the thing being
// proved is precisely what the NVS layer does with a key that was never
// written - and a mock would be me asserting my own belief about that. The
// key is put back before the function returns; if this crashes half way, the
// device is left saying "I do not know how long the trip is", which is the
// safe end of the failure and exactly what the feature is for.
void appcfg_selftest(int *pass, int *total)
{
    device_config_t c;

    // The resolver, first: pure, and the part every caller now goes through.
    struct { int stored; bool known; int len; const char *what; } r[] = {
        {  0, false,  1, "0 is unknown -> 1 day" },
        {  1, true,   1, "1 is one day" },
        { 12, true,  12, "12 is twelve days" },
        { -3, false,  1, "negative is unknown" },
    };
    for (unsigned i = 0; i < sizeof(r)/sizeof(r[0]); i++, (*total)++) {
        memset(&c, 0, sizeof(c));
        c.trip_days = r[i].stored;
        bool ok = (appcfg_trip_len_known(&c) == r[i].known) &&
                  (appcfg_trip_len(&c)       == r[i].len);
        printf("    %-26s -> %s\n", r[i].what, ok ? "ok" : "FAIL");
        if (ok) (*pass)++;
    }

    // And the migration itself: no key at all must read back as unknown.
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        printf("    %-26s -> SKIP (no nvs)\n", "absent key is unknown");
        return;
    }
    int32_t saved = 0;
    bool had = (nvs_get_i32(h, "trip_n", &saved) == ESP_OK);
    nvs_erase_key(h, "trip_n");            // ESP_ERR_NVS_NOT_FOUND is fine
    nvs_commit(h);
    nvs_close(h);

    appcfg_load(&c);
    bool ok = (c.trip_days == 0) && !appcfg_trip_len_known(&c) &&
              (appcfg_trip_len(&c) == 1);
    printf("    %-26s -> %s\n", "absent key is unknown", ok ? "ok" : "FAIL");
    (*total)++; if (ok) (*pass)++;

    if (had && nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "trip_n", saved);
        nvs_commit(h);
        nvs_close(h);
    }
    // Whatever the outcome, leave the notice agreeing with what is now stored.
    appcfg_load(&c);
    needhelp_review_config(&c);
}
