#include "cli.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <limits.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_console.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "driver/usb_serial_jtag.h"
#include "appcfg.h"
#include "store.h"
#include "config.h"
#include "audio.h"
#include "ntp.h"
#include "ota.h"
#include "assets.h"
#include "app.h"          // app_moment_busy - don't start TLS mid-show
#include <dirent.h>
#include "countdown.h"
#include "occasions.h"
#include "needhelp.h"
#include "leds.h"
#include "trigger.h"
#if TRIGGER_USE_RC522
#include "rc522.h"
#endif
#include "verscmp.h"
#if WIFI_ENABLE
#include "wifi.h"
#include "webota.h"
#endif

static const char *TAG = "cli";

static int cmd_forget_wifi(int argc, char **argv)
{
    (void)argc; (void)argv;
    printf("Clearing Wi-Fi credentials (cards kept). Rebooting into setup...\n");
    appcfg_clear_wifi();
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return 0;
}

static int cmd_factory_reset(int argc, char **argv)
{
    (void)argc; (void)argv;
    printf("FACTORY RESET: erasing Wi-Fi, enrolled cards, and settings. Rebooting...\n");
    store_factory_reset();
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return 0;
}

static int cmd_time(int argc, char **argv)
{
    (void)argc; (void)argv;
    struct tm tm;
    if (ntp_localtime(&tm)) {
        char buf[64];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &tm);
        printf("%s\n", buf);
    } else {
        printf("Time not synced yet.\n");
    }
    return 0;
}

static int cmd_fetch(int argc, char **argv)
{
    const char *url = (argc > 1) ? argv[1] : OTA_TEST_URL;
#if WIFI_ENABLE
    if (!wifi_is_connected()) { printf("Not connected to Wi-Fi.\n"); return 1; }
#endif
    if (!ntp_is_synced())
        printf("(warning: clock not synced - TLS cert check may fail)\n");

    static char buf[1024];
    printf("GET %s ...\n", url);
    int n = ota_http_get(url, buf, sizeof(buf));
    if (n < 0) { printf("Fetch failed (see log).\n"); return 1; }
    printf("--- %d bytes ---\n%s\n--- end ---\n", n, buf);
    return 0;
}

static int cmd_update_check(int argc, char **argv)
{
    device_config_t cfg;
    appcfg_load(&cfg);
    const char *url = (argc > 1) ? argv[1] : cfg.manifest_url;
#if WIFI_ENABLE
    if (!wifi_is_connected()) { printf("Not connected to Wi-Fi.\n"); return 1; }
#endif
    ota_manifest_t m;
    printf("Checking %s ...\n", url);
    if (ota_fetch_manifest(url, &m) != 0) {
        printf("Manifest fetch/parse failed (see log).\n");
        return 1;
    }
    int c = version_cmp(m.version, FW_VERSION);
    printf("running   : %s\n", FW_VERSION);
    printf("available : %s\n", m.version);
    printf("firmware  : %s\n", m.firmware_url);
    printf("update    : %s\n", (c > 0) ? "YES - newer available" : "no (up to date)");
    if (m.manifest_url[0] && strcmp(m.manifest_url, url) != 0)
        printf("relocates : %s (adopted on next update-now)\n", m.manifest_url);
    return 0;
}

static int cmd_ota_url(int argc, char **argv)
{
    if (argc < 2) { printf("usage: ota-url <firmware-url>\n"); return 1; }
#if WIFI_ENABLE
    if (!wifi_is_connected()) { printf("Not connected to Wi-Fi.\n"); return 1; }
#endif
    printf("Downloading + installing %s ...\n", argv[1]);
    audio_play(PROMPT_UPDATE_START);                 // user-initiated -> announce
    // No manifest here, so no hash to check - `ota-url` is the deliberate
    // "install exactly this" escape hatch.
    if (ota_install_from_url(argv[1], NULL, NULL) != ESP_OK) {
        audio_play(PROMPT_UPDATE_FAILED);
        printf("failed (see log).\n");
        return 1;
    }
    printf("Installed - rebooting into new firmware...\n");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return 0;
}

static int cmd_update_now(int argc, char **argv)
{
    device_config_t cfg;
    appcfg_load(&cfg);
    const char *url = (argc > 1) ? argv[1] : cfg.manifest_url;
#if WIFI_ENABLE
    if (!wifi_is_connected()) { printf("Not connected to Wi-Fi.\n"); return 1; }
#endif
    bool installed = false;
    printf("Checking %s ...\n", url);
    // A person asked, so verify the bank rather than trusting the pack version.
    if (ota_update_from_manifest(url, FW_VERSION, &installed, true) != ESP_OK) {
        printf("update failed (see log).\n");
        return 1;
    }
    if (installed) {
        printf("Updated - rebooting into new firmware...\n");
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    } else {
        printf("Already up to date (running %s).\n", FW_VERSION);
    }
    return 0;
}

// Show or switch the active occasion. Lists what's on the device by reading
// /spiffs/cd/sets/, so it answers "what could I switch to" without guessing.
static int cmd_audio_set(int argc, char **argv)
{
    device_config_t cfg;
    appcfg_load(&cfg);

    if (argc < 2) {
        printf("Audio set: %s\n", cfg.audio_set[0] ? cfg.audio_set : "trip");
        printf("Installed:\n");
        DIR *d = opendir("/spiffs/cd/sets");
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                if (e->d_name[0] == '.') continue;
                char probe[80];
                snprintf(probe, sizeof(probe), "/spiffs/cd/sets/%.32s", e->d_name);
                DIR *sub = opendir(probe);
                if (!sub) continue;                       // a stray file, not a set
                int files = 0;
                while (readdir(sub) != NULL) files++;
                closedir(sub);
                printf("  %-12s %d file(s)%s\n", e->d_name, files,
                       strcmp(e->d_name, cfg.audio_set) == 0 ? "   <- active" : "");
            }
            closedir(d);
        } else {
            printf("  (none - /spiffs/cd/sets missing)\n");
        }
        printf("Switch with: audio-set <name>\n");
        return 0;
    }

    if (strlen(argv[1]) >= sizeof(cfg.audio_set)) { printf("Name too long.\n"); return 1; }

    // Refuse a set that isn't there. Accepting it would leave the countdown
    // silent with nothing to say why - the numbers would still resolve, so it
    // would half-work, which is the most confusing outcome available.
    char probe[80];
    snprintf(probe, sizeof(probe), "/spiffs/cd/sets/%.32s", argv[1]);
    DIR *chk = opendir(probe);
    if (!chk) { printf("No such set on this device: %s\n", argv[1]); return 1; }
    closedir(chk);

    snprintf(cfg.audio_set, sizeof(cfg.audio_set), "%s", argv[1]);
    if (appcfg_save(&cfg) != ESP_OK) { printf("Save failed.\n"); return 1; }
    countdown_set_audio_set(cfg.audio_set);
    printf("Audio set is now %s\n", cfg.audio_set);
    return 0;
}

// Join argv[from..argc-1] back into one space-separated string.
//
// The console splits on spaces, so a label typed as "Joe's birthday" arrives as
// two arguments and everything after the first word is lost. Any argument that
// is free text has to be the LAST one and has to be rejoined - which is why the
// emoji sits before the label in `occasion set` rather than after it, even
// though it reads a little oddly.
static void join_args(char *out, size_t sz, int argc, char **argv, int from)
{
    out[0] = '\0';
    size_t n = 0;
    for (int i = from; i < argc && n < sz - 1; i++) {
        if (i > from && n < sz - 1) out[n++] = ' ';
        n += (size_t)snprintf(out + n, sz - n, "%s", argv[i]);
        if (n >= sz - 1) { n = sz - 1; break; }
    }
    out[n] = '\0';
}

// List, add or remove the extra countdowns.
//
// Slot 0 is the trip and is not editable here on purpose - it lives in appcfg,
// where the web page and `audio-set` already edit it. One writer, one source of
// truth, and no way for the two to disagree about the date.
static int cmd_occasion(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "list") == 0) {
        printf("slot  id           label                  when         lead  state\n");
        for (int i = 0; i < OCC_MAX; i++) {
            occasion_t o;
            if (!occ_get(i, &o)) continue;
            char when[16];
            if (o.flags & OCC_F_ANNUAL) snprintf(when, sizeof(when), "%02u-%02u yearly", o.month, o.day);
            else                        snprintf(when, sizeof(when), "%04u-%02u-%02u", o.year, o.month, o.day);
            int days = occ_days_remaining(i);
            // The icon is printed unpadded and last on its own column run: an
            // emoji is several bytes but usually two columns wide, so printf's
            // width counts bytes and would misalign every row after it.
            printf("  %d   %-12s %-22s %-12s %4u  %s  %s%s%s\n", i, o.id, o.label, when, o.lead_days,
                   o.icon[0] ? o.icon : " ",
                   (o.flags & OCC_F_ENABLED) ? "on" : "off",
                   (o.flags & OCC_F_MANAGED) ? ", managed" : "",
                   occ_in_window(i) ? ", in window" : "");
            if (days != INT_MIN) printf("       %d day(s) away\n", days);
        }
        int a = occ_active();
        printf("Active: %s\n", a < 0 ? "(nothing in window)" : "");
        if (a >= 0) { occasion_t o; if (occ_get(a, &o)) printf("  slot %d, %s (%s)\n", a, o.label, o.id); }
        printf("Usage: occasion set <slot 1-%d> <id> <MM-DD|YYYY-MM-DD> <lead> [emoji|-] [label...]\n",
               OCC_MAX - 1);
        printf("       occasion clear <slot>\n");
        printf("An MM-DD date recurs every year; lead 0 means it speaks all year.\n");
        printf("Slot 0's name and emoji are device settings, not a record: see 'trip'.\n");
        printf("This console strips emoji, so give them as codepoints: U+1F383 (or\n");
        printf("U+1F468+200D+1F373 for a joined sequence). The web UI takes them literally.\n");
        return 0;
    }

    if (strcmp(argv[1], "clear") == 0 && argc >= 3) {
        int slot = atoi(argv[2]);
        if (!occ_clear(slot)) { printf("Cannot clear slot %d.\n", slot); return 1; }
        printf("Slot %d cleared.\n", slot);
        return 0;
    }

    if (strcmp(argv[1], "set") == 0 && argc >= 6) {
        occasion_t o;
        memset(&o, 0, sizeof(o));
        int slot = atoi(argv[2]);
        snprintf(o.id, sizeof(o.id), "%s", argv[3]);

        unsigned y = 0, m = 0, d = 0;
        if (sscanf(argv[4], "%u-%u-%u", &y, &m, &d) == 3) {
            o.year = (uint16_t)y; o.month = (uint8_t)m; o.day = (uint8_t)d;
        } else if (sscanf(argv[4], "%u-%u", &m, &d) == 2) {
            o.month = (uint8_t)m; o.day = (uint8_t)d;
            o.flags |= OCC_F_ANNUAL;
        } else {
            printf("Date must be MM-DD (yearly) or YYYY-MM-DD (once).\n");
            return 1;
        }

        o.lead_days = (uint16_t)atoi(argv[5]);
        o.flags |= OCC_F_ENABLED;

        // Emoji before label: the label is free text and so has to be last.
        // "-" means no emoji, because an argument that can be empty needs a
        // word for empty.
        if (argc >= 7 && strcmp(argv[6], "-") != 0)
            occ_icon_parse(o.icon, sizeof(o.icon), argv[6]);
        if (argc >= 8) join_args(o.label, sizeof(o.label), argc, argv, 7);
        else           snprintf(o.label, sizeof(o.label), "%s", o.id);

        // Refuse a set that isn't on the device, for the same reason audio-set
        // does: the shared numbers would still resolve, so it would half-work.
        char probe[80];
        snprintf(probe, sizeof(probe), "/spiffs/cd/sets/%.32s", o.id);
        DIR *chk = opendir(probe);
        if (!chk) { printf("No such audio set on this device: %s\n", o.id); return 1; }
        closedir(chk);

        if (!occ_set(slot, &o)) { printf("Save failed (slot must be 1-%d).\n", OCC_MAX - 1); return 1; }
        printf("Slot %d is now %s %s (%s), %u day lead.\n", slot, o.icon, o.label, o.id, o.lead_days);
        return 0;
    }

    printf("Usage: occasion [list] | set <slot> <id> <date> <lead> [label] | clear <slot>\n");
    return 1;
}

// What slot 0 is called and what it looks like. Its own command rather than a
// slot argument because the trip isn't a stored occasion - it's synthesised
// from appcfg, so this has to be written where appcfg lives.
static int cmd_trip(int argc, char **argv)
{
    device_config_t cfg;
    appcfg_load(&cfg);

    if (argc < 3) {
        printf("Trip: %s %s\n", cfg.trip_icon, cfg.trip_label);
        printf("Set with: trip label <text>   |   trip icon <emoji>\n");
        printf("('none' clears the icon.)\n");
        return 0;
    }

    if (strcmp(argv[1], "label") == 0) {
        join_args(cfg.trip_label, sizeof(cfg.trip_label), argc, argv, 2);
    } else if (strcmp(argv[1], "icon") == 0) {
        if (strcmp(argv[2], "none") == 0) cfg.trip_icon[0] = '\0';
        else occ_icon_parse(cfg.trip_icon, sizeof(cfg.trip_icon), argv[2]);
    } else {
        printf("Usage: trip label <text> | trip icon <emoji>\n");
        return 1;
    }

    if (appcfg_save(&cfg) != ESP_OK) { printf("Save failed.\n"); return 1; }
    printf("Trip is now %s %s\n", cfg.trip_icon, cfg.trip_label);
    return 0;
}

// Force the "I need a hand" state on or off.
//
// Exists because the real trigger - a published pack whose firmware floor is
// above what's running - is not something you want to arrange on purpose just
// to hear the clip. Reaching that state for real means publishing a broken
// pack to a live URL, which is exactly the mistake this feature exists to
// announce; testing it that way would be using production as the test rig.
static int cmd_needhelp(int argc, char **argv)
{
    if (argc < 2) {
        printf("Needs help: %s\n", needhelp_active() ? "yes" : "no");
        if (needhelp_active()) printf("  %s\n", needhelp_text());
        printf("Usage: needhelp on [version] | off\n");
        return 0;
    }
    if (strcmp(argv[1], "off") == 0) { needhelp_clear(); printf("Cleared.\n"); return 0; }
    if (strcmp(argv[1], "on") == 0) {
        needhelp_set(HELP_PACK_FW, (argc >= 3) ? argv[2] : "9.9.9");
        printf("Set: %s\n", needhelp_text());
        printf("The next scan will speak it. The next successful pack sync clears it.\n");
        return 0;
    }
    printf("Usage: needhelp on [version] | off\n");
    return 1;
}

// Show or set the audio pack URL.
//
// The web form for this is setup-mode only, because over the LAN a pack URL is
// a redirect: point it elsewhere and the next sync rewrites Program/ and cd/ in
// the device's own voice. The serial console is a different proposition - it
// needs a USB cable in the socket, which is the same "you are holding it"
// evidence the button provides, and strictly stronger than being on the Wi-Fi.
// So this is the same gate, not a hole in it.
//
// `assets-url none` clears it. Clearing has to be expressible: "stop syncing
// audio from anywhere" is a thing someone will want to say, and an argument
// that can't be empty needs a word for it.
static int cmd_assets_url(int argc, char **argv)
{
    device_config_t cfg;
    appcfg_load(&cfg);

    if (argc < 2) {
        printf("Audio pack URL: %s\n", cfg.assets_url[0] ? cfg.assets_url : "(none)");
        char ver[33];
        assets_pack_version(ver, sizeof(ver));
        if (ver[0]) printf("Applied pack  : %s\n", ver);
        printf("Set with: assets-url <url>   (or 'assets-url none' to clear)\n");
        return 0;
    }

    const char *url = argv[1];

    if (strcmp(url, "none") == 0 || strcmp(url, "off") == 0) {
        cfg.assets_url[0] = '\0';
        if (appcfg_save(&cfg) != ESP_OK) { printf("Save failed.\n"); return 1; }
        printf("Audio pack URL cleared - no asset sync will run.\n");
        return 0;
    }

    if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) {
        printf("Refusing '%s' - must start with https:// or http://\n", url);
        return 1;
    }
    if (strlen(url) >= sizeof(cfg.assets_url)) {
        printf("Too long (%u chars, max %u).\n",
               (unsigned)strlen(url), (unsigned)sizeof(cfg.assets_url) - 1);
        return 1;
    }

    strncpy(cfg.assets_url, url, sizeof(cfg.assets_url) - 1);
    cfg.assets_url[sizeof(cfg.assets_url) - 1] = '\0';
    if (appcfg_save(&cfg) != ESP_OK) { printf("Save failed.\n"); return 1; }

    printf("Audio pack URL set to %s\n", cfg.assets_url);
    printf("Run 'sync-media' to fetch it now.\n");
    return 0;
}

// Sync just the media/web assets to the manifest (no firmware, no reboot). Handy
// for testing asset OTA on its own; new sounds are usable on the next tap.
static int cmd_sync_media(int argc, char **argv)
{
    device_config_t cfg;
    appcfg_load(&cfg);
#if WIFI_ENABLE
    if (!wifi_is_connected()) { printf("Not connected to Wi-Fi.\n"); return 1; }
#endif
    // With no argument, prefer the device's own audio pack - once one is
    // configured that's where media actually comes from. Falls back to the
    // firmware manifest, which is where assets lived before packs existed.
    const char *url = (argc > 1) ? argv[1]
                    : (cfg.assets_url[0] ? cfg.assets_url : cfg.manifest_url);

    // Always through the pack path: it applies the same asset section either
    // way, and simply finds no "requires_fw"/"version" in a plain manifest.
    // Don't trample a moment. A TLS handshake runs far above the animation and
    // audio loop, so starting one mid-show cuts the sound off in the middle of
    // a word. The scheduled update path already waits for this; typing
    // `sync-media` a few seconds after boot lands squarely on the greeting.
    if (app_moment_busy()) {
        printf("Waiting for the current sound to finish...\n");
        while (app_moment_busy()) vTaskDelay(pdMS_TO_TICKS(100));
    }

    // force=true: a person asked. The version short-circuit only knows whether
    // the manifest changed, not whether the files still match it - so a sound
    // deleted on the device would otherwise get a cached "already applied".
    int updated = 0;
    bool deferred = false;
    printf("Fetching %s ...\n", url);
    esp_err_t r = assets_sync_pack(url, FW_VERSION, &updated, &deferred, true);

    if (deferred) {
        printf("media sync: DEFERRED - this pack needs newer firmware (running %s).\n", FW_VERSION);
        return 0;
    }
    char ver[33];
    assets_pack_version(ver, sizeof(ver));
    printf("media sync: %d file(s) downloaded, %s", updated,
           (r == ESP_OK) ? "all verified" : "some failed (see log)");
    if (ver[0]) printf(" (pack version %s)", ver);
    printf("\n");
    return (r == ESP_OK) ? 0 : 1;
}

// The show itself. Caller holds the strip.
//
// It's held across the animation AND the sustain that follows: leds_play()
// locks itself, but releasing between the two lets the main loop's idle step
// slip in between sustain frames, and the strip then alternates between the
// sustain look and idle blue - a flicker starting exactly when the animation
// ends. Doesn't arise on a real tap, where the main loop is the one running the
// show and nothing else is painting.
static void cli_show_locked(anim_id_t anim)
{
    if (anim == ANIM_PULSE) {                    // audio-reactive, no choreography
        leds_pulse_reset();
        // Summarise what the level actually did. A pulse that never moves looks
        // like a solid colour, and that's indistinguishable from "working" until
        // you're standing in front of it - so print the spread and let the
        // numbers say whether it's tracking the voice.
        int lo = 255, hi = 0, frames = 0; long sum = 0;
        for (int guard = 0; audio_is_playing() && guard < 1500; guard++) {
            uint8_t lvl = audio_level();
            if (lvl < lo) lo = lvl;
            if (lvl > hi) hi = lvl;
            sum += lvl; frames++;
            leds_pulse_step(lvl, PULSE_COLOR);
            vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
        }
        if (frames)
            printf("pulse: %d frames, level %d..%d (mean %ld)\n",
                   frames, lo, hi, sum / frames);
    } else {
        leds_play(anim);
        for (int guard = 0; audio_is_playing() && guard < 1500; guard++) {   // ~30 s cap
            leds_sustain_step(anim);
            vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
        }
    }
    leds_fade_out();          // same ending a real tap gets
}

// Queue a clip list and show it, the way a real tap does (main.c
// celebrate_seq). Keeping the CLI honest matters: a test path that behaves
// differently from the real one is how the LED refresh race stayed hidden.
//
// The strip is claimed BEFORE the audio is queued. The other order - play, then
// wait for the strip - means that if something else is holding it (the boot
// celebration, say) the sound plays out over the wrong animation and this one
// never runs at all. Observed exactly that: a cheeky line spoken over the green
// "operational" show, with no pulse.
static void cli_show_seq(char paths[][CD_PATH_MAX], int n, anim_id_t anim)
{
    leds_acquire();
    for (int i = 0; i < n; i++) audio_play(paths[i]);
    cli_show_locked(anim);
    leds_release();
}

// `countdown`         -> report days remaining + which tier fires.
// `countdown <days>`  -> force-play that tier's clip + animation (test any tier
//                        now, without waiting months or faking the clock).
static int cmd_countdown(int argc, char **argv)
{
    // Ahead of everything else, because the numeric branch below uses atoi()
    // and atoi("why") is 0 - so this read as `countdown 0` and cheerfully
    // played the "today" tier instead of explaining itself.
    if (argc >= 2 && strcmp(argv[1], "why") == 0) { countdown_why(); return 0; }

    // `countdown due [uid-hex]` - exercise the real once-per-day-per-band gate
    // (uid defaults to the button pseudo-band). Fires at most once per day per
    // uid; run it twice to see the second call skip.
    if (argc >= 2 && strcmp(argv[1], "due") == 0) {
        uint8_t uid[4] = { 0, 0, 0, 0 };
        uint8_t ulen = 0;
        if (argc >= 3 && sscanf(argv[2], "%2hhx%2hhx%2hhx%2hhx",
                                &uid[0], &uid[1], &uid[2], &uid[3]) == 4) ulen = 4;
        static char paths[CD_MAX_CLIPS][CD_PATH_MAX];
        uint8_t anim = 0;
        int n = countdown_due(uid, ulen, paths, CD_MAX_CLIPS, &anim);
        if (n > 0) {
            printf("due: FIRED -> %d clip(s)\n", n);
            for (int i = 0; i < n; i++) printf("   %s\n", paths[i]);
            cli_show_seq(paths, n, (anim_id_t)anim);
        } else {
            printf("due: not due - countdown off, no clock, already greeted today,\n"
                   "     this band set to Off, or the taper is skipping today.\n"
                   "     %d day(s) out; taper only speaks occasionally this far from\n"
                   "     the trip. 'Again today' on the web page forces the next tap.\n",
                   countdown_days_remaining());
        }
        return 0;
    }
    if (argc > 1) {
        int days = atoi(argv[1]);
        static char paths[CD_MAX_CLIPS][CD_PATH_MAX];
        uint8_t anim = 0;
        int n = countdown_build(days, paths, CD_MAX_CLIPS, &anim);
        if (n <= 0) {
            printf("%d day(s) -> tier '%s' -> no clips (is /spiffs/cd/ populated?)\n",
                   days, countdown_tier_name(days));
            return 1;
        }
        printf("%d day(s) -> tier '%s' -> %d clip(s):\n", days, countdown_tier_name(days), n);
        for (int i = 0; i < n; i++) printf("   %s\n", paths[i]);
        cli_show_seq(paths, n, (anim_id_t)anim);
        return 0;
    }
    int d = countdown_days_remaining();
    if (d == INT_MIN) {
        printf("countdown: clock not set yet (needs NTP) - can't compute.\n");
        return 0;
    }
    // Name the occasion rather than saying "trip" regardless. With several
    // countdowns loaded, a bare number is ambiguous exactly when it matters -
    // the whole question being "which one is it counting right now?"
    int a = occ_active();
    occasion_t o;
    if (a >= 0 && occ_get(a, &o)) printf("counting to     : %s (%s)\n", o.label, o.id);
    printf("days remaining  : %d\n", d);
    printf("tier            : %s\n", countdown_tier_name(d));
    printf("(use 'countdown <days>' to hear any tier now)\n");
    return 0;
}

#if WIFI_ENABLE
// Rename the device - drives the setup AP SSID ("<name>-<id>-Setup") and
// "<name>.local" - then reboot straight into setup mode. Useful over USB when a
// phone won't surface the captive page: a brand-new SSID also dodges the OS
// caching the old network as "no portal".
static int cmd_set_name(int argc, char **argv)
{
    if (argc < 2) { printf("usage: set-name <name>\n"); return 1; }
    device_config_t cfg;
    appcfg_load(&cfg);
    cfg.device_name[0] = '\0';
    for (int i = 1; i < argc; i++) {                 // join tokens so spaces work
        if (i > 1) strncat(cfg.device_name, " ", sizeof(cfg.device_name) - 1 - strlen(cfg.device_name));
        strncat(cfg.device_name, argv[i], sizeof(cfg.device_name) - 1 - strlen(cfg.device_name));
    }
    appcfg_save(&cfg);
    store_set_flag("force_setup", 1);                // come back up in setup mode
    printf("Name set to '%s'. Rebooting into setup - AP will be '%s-%s-Setup'.\n",
           cfg.device_name, cfg.device_name, wifi_device_id());
    vTaskDelay(pdMS_TO_TICKS(400));
    esp_restart();
    return 0;
}

// Open the firmware-upload endpoints on the *current* network for this session.
// Safe from here because reaching this console already implies physical/serial
// access (which could hard-flash the chip anyway) - so it adds no exposure, and
// it lets a developer push from a desk without the button-at-boot dance.
static int cmd_update_mode(int argc, char **argv)
{
    bool on = !(argc > 1 && strcmp(argv[1], "off") == 0);
    if (on && !wifi_is_connected()) {
        printf("Not on Wi-Fi - join a network first (or use the setup access point).\n");
        return 1;
    }
    webota_set_upload_enabled(on);
    if (on) {
        printf("Firmware upload ENABLED for this session.\n");
        // wifi_hostname(), not "magicmaker-<id>": that form is only the fallback
        // for an UNNAMED device. Once someone names it the hostname follows the
        // name, and printing the id form sends them to an address that doesn't
        // resolve - confidently, which is the worst way to be wrong.
        printf("  Web page : http://%s.local/update\n", wifi_hostname());
        printf("  Or POST the .bin to  /ota  on that host.\n");
        printf("  Reboot the device to lock it again.\n");
    } else {
        printf("Firmware upload disabled.\n");
    }
    return 0;
}
#endif

// On-device unit test for the pure version-compare logic.
// ---------------------------------------------------------------------------
// reader - measure what the RC522 actually reports, instead of reasoning about
// what it ought to. Issue #51 was guessed at twice and reverted twice; both
// guesses were about "has the card left the field?", which is a question the
// firmware currently answers by inference. This measures it.
//
// The sampling runs on the main task (SPI has one owner); this command only
// arms it, waits, and prints. Nothing plays while a watch is running.
// ---------------------------------------------------------------------------
static void reader_wait(void)
{
    while (trigger_watch_active()) vTaskDelay(pdMS_TO_TICKS(100));
    vTaskDelay(pdMS_TO_TICKS(50));          // let the last sample land
    trigger_watch_report();
}

#define RULE "------------------------------------------------------------"

// The instruction has to survive a scrolling console. Blank lines above and
// below, a rule, and the action on its own line - then a slow tick, so the cue
// is readable rather than something you catch the tail of.
static void reader_cue(const char *what, int lead_s)
{
    printf("\n\n\n%s\n\n   >>>  %s  <<<\n\n   starting in:", RULE, what);
    fflush(stdout);
    for (int i = lead_s; i > 0; i--) {
        printf(" %d", i);
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    printf("\n\n   *** GO - measuring now ***\n%s\n\n", RULE);
    fflush(stdout);
}

static void reader_phase(const char *prompt, int lead_s, int secs, const char *note)
{
    reader_cue(prompt, lead_s);
    trigger_watch_start(secs, note);
    reader_wait();
}

static int cmd_reader(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "watch") == 0) {
        int secs = (argc >= 3) ? atoi(argv[2]) : 10;
        printf("watching for %d s - nothing will play. Move the card as you like.\n", secs);
        trigger_watch_start(secs, (argc >= 4) ? argv[3] : "manual");
        reader_wait();
        return 0;
    }
#if TRIGGER_USE_RC522
    if (argc >= 3 && strcmp(argv[1], "wake") == 0) {
        bool w = (strcmp(argv[2], "wupa") == 0);
        rc522_set_wupa(w);
        printf("wake command is now %s\n", w ? "WUPA 0x52" : "REQA 0x26");
        return 0;
    }
#endif
    if (argc >= 2 && strcmp(argv[1], "test") != 0) {
        printf("usage: reader test | reader watch [secs] | reader wake reqa|wupa\n");
        return 1;
    }

    // The scripted run. Five phases, each announced with a slow countdown so
    // the card moves when the measurement expects it to.
    //
    // Background logging goes to WARN for the duration. Wi-Fi and the asset
    // sync chatter on their own schedule, and an INFO line landing between the
    // cue and the GO is how you miss the cue.
    esp_log_level_set("*", ESP_LOG_WARN);

    printf("\n\nReader test: five phases, about two minutes.\n"
           "Each phase tells you what to do and counts down 10 s before it\n"
           "starts measuring. Moving the card early or late is the one thing\n"
           "that spoils the data, so wait for GO.\n");

#if TRIGGER_USE_RC522
    rc522_set_wupa(false);
#endif
    reader_phase("Take EVERYTHING off the reader",                 10,  4, "1 empty, REQA");
    reader_phase("PLACE a card on the reader and LEAVE it there",  10, 12, "2 resting, REQA");
    reader_phase("LIFT the card off and hold it well away",        10,  6, "3 lifted, REQA");

#if TRIGGER_USE_RC522
    printf("\n\n%s\n  Same again, but waking cards with WUPA instead of REQA.\n%s\n",
           RULE, RULE);
    rc522_set_wupa(true);
    reader_phase("PLACE the card back on the reader and LEAVE it", 10, 12, "4 resting, WUPA");
    reader_phase("LIFT the card off again",                        10,  6, "5 lifted, WUPA");
    rc522_set_wupa(false);                  // back to shipped behaviour
    printf("\nwake command restored to REQA 0x26 (shipped default).\n");
#endif
    esp_log_level_set("*", ESP_LOG_INFO);

    printf("\nWhat matters: 'ok %%' in phases 2 and 4 (a resting card), and\n"
           "'longest quiet run' in 2 vs 3. If quiet runs while resting overlap\n"
           "the quiet after a lift, presence can't be inferred from reads alone.\n");
    return 0;
}

static int cmd_selftest(int argc, char **argv)
{
    (void)argc; (void)argv;
    struct { const char *a, *b; int want; } cases[] = {
        { "1.10.0", "1.9.0",  +1 },   // numeric, not string order
        { "1.9.0",  "1.10.0", -1 },
        { "1.0.0",  "1.0.0",   0 },
        { "1.0.1",  "1.0.0",  +1 },
        { "2.0.0",  "1.9.9",  +1 },
        { "1.0",    "1.0.0",   0 },   // missing parts = 0
        { "v1.2.3", "1.2.3",   0 },   // 'v' prefix ignored
        { "1.0.0",  "1.0.1",  -1 },
    };
    int n = sizeof(cases) / sizeof(cases[0]), pass = 0, total = 0;
    for (int i = 0; i < n; i++, total++) {
        int got = version_cmp(cases[i].a, cases[i].b);
        int norm = (got > 0) - (got < 0);         // clamp to -1/0/+1
        bool ok = (norm == cases[i].want);
        printf("  %-8s vs %-8s -> %+d  %s\n", cases[i].a, cases[i].b, norm,
               ok ? "ok" : "FAIL");
        if (ok) pass++;
    }

    // manifest parse: happy path + garbage rejection
    ota_manifest_t m;
    bool m_ok = (ota_parse_manifest(
                    "{\"version\":\"1.2.3\",\"firmware_url\":\"https://x/fw.bin\"}", &m) == 0)
                && strcmp(m.version, "1.2.3") == 0
                && strcmp(m.firmware_url, "https://x/fw.bin") == 0;
    printf("  manifest parse       -> %s\n", m_ok ? "ok" : "FAIL");
    total++; if (m_ok) pass++;

    bool bad_ok = (ota_parse_manifest("<html>not json</html>", &m) != 0);
    printf("  bad-json rejected    -> %s\n", bad_ok ? "ok" : "FAIL");
    total++; if (bad_ok) pass++;

    printf("selftest: %d/%d passed%s\n", pass, total,
           (pass == total) ? " ✓" : " -- FAILURES");
    return (pass == total) ? 0 : 1;
}

static int cmd_status(int argc, char **argv)
{
    (void)argc; (void)argv;
    printf("firmware  : %s\n", FW_VERSION);
    const esp_app_desc_t  *d   = esp_app_get_description();
    const esp_partition_t *run = esp_ota_get_running_partition();
    printf("build     : %s  (%s)\n", d->version, d->date);   // git-describe + date
    printf("partition : %s\n", run ? run->label : "?");       // ota_0 / ota_1
#if WIFI_ENABLE
    device_config_t cfg;
    appcfg_load(&cfg);
    printf("name      : %s\n", cfg.device_name);         // friendly / .local / AP
    printf("device id : %s\n", wifi_device_id());
    printf("network   : %s\n", cfg.wifi_ssid[0] ? cfg.wifi_ssid : "(none configured)");
    printf("wifi      : %s\n", wifi_is_connected() ? "connected" : "not connected");
#endif
    struct tm tm;
    if (ntp_localtime(&tm)) {
        char buf[64];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &tm);
        printf("time      : %s\n", buf);
    } else {
        printf("time      : not synced\n");
    }
    // Heap: the MP3 decoder and any future clip caching live here, and the
    // low-water mark is the number that actually matters - a comfortable
    // "free now" can still hide a near-miss during a burst.
    printf("heap      : %u free, %u low-water, %u largest block\n",
           (unsigned)esp_get_free_heap_size(),
           (unsigned)esp_get_minimum_free_heap_size(),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    return 0;
}

// Fire a cheeky line with its audio-reactive pulse, without having to tap the
// same band five times to earn one.
static int cmd_cheeky(int argc, char **argv)
{
    (void)argc; (void)argv;
    char paths[CD_MAX_CLIPS][CD_PATH_MAX];
    int n = countdown_cheeky(paths, CD_MAX_CLIPS);
    if (n <= 0) { printf("no cheeky clips in /spiffs/cd/\n"); return 1; }
    printf("cheeky: %s\n", paths[0]);
    cli_show_seq(paths, n, ANIM_PULSE);
    return 0;
}

// Play one file through the normal audio path, so a clip can be checked without
// enrolling a band or reaching for the reader. Decoder is chosen by sniffing the
// file, so this exercises exactly what a tap would.
static int cmd_play(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: play <path>   e.g. play /spiffs/chime.wav\n");
        return 1;
    }
    printf("playing %s\n", argv[1]);
    audio_play(argv[1]);
    // Wait it out so the prompt doesn't come back mid-clip and invite a second
    // command while I2S is still busy.
    vTaskDelay(pdMS_TO_TICKS(120));
    while (audio_is_playing()) vTaskDelay(pdMS_TO_TICKS(50));
    printf("done\n");
    return 0;
}

void cli_start(void)
{
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t rc = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    rc.prompt = "magicmaker>";
    // Long enough for a real URL: `update-now <manifest url>` is comfortably
    // past 64, and silently truncating a URL is a miserable thing to debug.
    rc.max_cmdline_length = 256;
    rc.task_stack_size = 10240;  // commands do TLS + OTA (fetch/update/ota-url);
                                 // TLS is a heavy stack user - default ~4K blows up.

    // Match the REPL to whatever console this build uses (native USB vs UART).
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_console_dev_usb_serial_jtag_config_t hw =
        ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&hw, &rc, &repl));
#else
    esp_console_dev_uart_config_t hw = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_uart(&hw, &rc, &repl));
#endif

    esp_console_register_help_command();

    const esp_console_cmd_t forget = {
        .command = "forget-wifi",
        .help    = "Clear Wi-Fi credentials (keep enrolled cards), reboot to setup",
        .func    = &cmd_forget_wifi,
    };
    const esp_console_cmd_t factory = {
        .command = "factory-reset",
        .help    = "Erase EVERYTHING (Wi-Fi + cards + settings), reboot fresh",
        .func    = &cmd_factory_reset,
    };
    const esp_console_cmd_t time_cmd = {
        .command = "time",
        .help    = "Show the current (NTP-synced) local time",
        .func    = &cmd_time,
    };
    const esp_console_cmd_t status_cmd = {
        .command = "status",
        .help    = "Show device id, Wi-Fi state, time, and free heap",
        .func    = &cmd_status,
    };
    const esp_console_cmd_t cheeky_cmd = {
        .command = "cheeky",
        .help    = "Play a random cheeky line with its audio-reactive pulse",
        .func    = &cmd_cheeky,
    };
    const esp_console_cmd_t play_cmd = {
        .command = "play",
        .help    = "Play an audio file: play /spiffs/chime.wav",
        .hint    = "<path>",
        .func    = &cmd_play,
    };
    const esp_console_cmd_t fetch_cmd = {
        .command = "fetch",
        .help    = "HTTPS GET a URL (default OTA_TEST_URL) and print it",
        .func    = &cmd_fetch,
    };
    const esp_console_cmd_t update_cmd = {
        .command = "update-check",
        .help    = "Fetch the manifest and report if a newer version exists",
        .func    = &cmd_update_check,
    };
    const esp_console_cmd_t otaurl_cmd = {
        .command = "ota-url",
        .help    = "Download + install firmware from a URL, then reboot",
        .func    = &cmd_ota_url,
    };
    const esp_console_cmd_t updatenow_cmd = {
        .command = "update-now",
        .help    = "Fetch manifest; if newer, download + install + reboot",
        .func    = &cmd_update_now,
    };
    const esp_console_cmd_t syncmedia_cmd = {
        .command = "sync-media",
        .help    = "Sync media/web assets to the manifest (no firmware, no reboot)",
        .func    = &cmd_sync_media,
    };
    const esp_console_cmd_t audioset_cmd = {
        .command = "audio-set",
        .help    = "Show installed occasions, or switch the active one",
        .hint    = "[<name>]",
        .func    = &cmd_audio_set,
    };
    const esp_console_cmd_t occasion_cmd = {
        .command = "occasion",
        .help    = "List the countdowns, or add/remove one (slot 0 is the trip)",
        .hint    = "[list | set <slot> <id> <date> <lead> [label] | clear <slot>]",
        .func    = &cmd_occasion,
    };
    const esp_console_cmd_t trip_cmd = {
        .command = "trip",
        .help    = "Show or set what slot 0 is called and its emoji",
        .hint    = "[label <text> | icon <emoji>]",
        .func    = &cmd_trip,
    };
    const esp_console_cmd_t needhelp_cmd = {
        .command = "needhelp",
        .help    = "Force the 'I need a hand' state, to hear it without breaking a pack",
        .hint    = "[on [version] | off]",
        .func    = &cmd_needhelp,
    };
    const esp_console_cmd_t assetsurl_cmd = {
        .command = "assets-url",
        .help    = "Show or set the audio pack URL ('assets-url none' clears it)",
        .hint    = "[<url>|none]",
        .func    = &cmd_assets_url,
    };
    const esp_console_cmd_t countdown_cmd = {
        .command = "countdown",
        .help    = "Days to the trip; 'countdown <days>' force-plays that tier",
        .func    = &cmd_countdown,
    };
    const esp_console_cmd_t reader_cmd = {
        .command = "reader",
        .help    = "Measure the card reader (scripted test, or a raw watch)",
        .hint    = "[test | watch [secs] | wake reqa|wupa]",
        .func    = &cmd_reader,
    };
    const esp_console_cmd_t selftest_cmd = {
        .command = "selftest",
        .help    = "Run on-device unit tests (version_cmp)",
        .func    = &cmd_selftest,
    };
#if WIFI_ENABLE
    const esp_console_cmd_t updatemode_cmd = {
        .command = "update-mode",
        .help    = "Enable firmware web-upload on the current network (reboot to lock)",
        .func    = &cmd_update_mode,
    };
    const esp_console_cmd_t setname_cmd = {
        .command = "set-name",
        .help    = "Rename the device (AP SSID + .local) and reboot into setup mode",
        .func    = &cmd_set_name,
    };
#endif
    ESP_ERROR_CHECK(esp_console_cmd_register(&forget));
    ESP_ERROR_CHECK(esp_console_cmd_register(&factory));
    ESP_ERROR_CHECK(esp_console_cmd_register(&time_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&status_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&play_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&cheeky_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&fetch_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&update_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&otaurl_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&updatenow_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&syncmedia_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&assetsurl_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&audioset_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&occasion_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&trip_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&needhelp_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&countdown_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&reader_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&selftest_cmd));
#if WIFI_ENABLE
    ESP_ERROR_CHECK(esp_console_cmd_register(&updatemode_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&setname_cmd));
#endif

    ESP_ERROR_CHECK(esp_console_start_repl(repl));
    ESP_LOGI(TAG, "Serial CLI ready - type 'help'");
}

// Wait for a USB host to attach, then start the REPL once. On a charger no host
// ever connects, so the REPL never runs (and never starves the animation loop).
static void cli_wait_task(void *arg)
{
    (void)arg;
    while (!usb_serial_jtag_is_connected()) vTaskDelay(pdMS_TO_TICKS(500));
    ESP_LOGI(TAG, "USB host detected - starting serial CLI");
    cli_start();
    vTaskDelete(NULL);
}

void cli_start_when_connected(void)
{
    xTaskCreate(cli_wait_task, "cli_wait", 3072, NULL, 2, NULL);
}
