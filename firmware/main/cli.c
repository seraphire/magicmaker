#include "cli.h"
#include "heapstat.h"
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
#if CONFIG_SPIRAM
#include "esp_psram.h"     // esp_psram_get_size - the status psram line
#endif
#include "nvs.h"           // nvs_get_stats - the other store that can fill
#include "esp_littlefs.h"  // esp_littlefs_info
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
#include <fcntl.h>         // fcntl - counting open sockets
#include <sys/stat.h>
#include <unistd.h>        // unlink - files rm
#include "lwip/sockets.h" // LWIP_SOCKET_OFFSET
#include "fspath.h"
#include "binflag.h"
#include "remote.h"
#include "remote_log.h"
#include "countdown.h"
#include "media.h"
#include "occasions.h"
#include "person.h"
#include "address.h"
#include "telemetry.h"
#include "portal.h"      // portal_selftest - the write guard's case table
#include "feeds.h"
#include "feedsync.h"
#include "taplog.h"
#include "needhelp.h"
#include "leds.h"
#include "quiet.h"
#include "special.h"
#include "sounds.h"
#include "trigger.h"
#if TRIGGER_USE_RC522
#include "rc522.h"
#endif
#include "verscmp.h"
#if WIFI_ENABLE
#include "wifi.h"
#include "netdiag.h"
#include "webota.h"
#endif

static const char *TAG = "cli";

// Hex back to bytes, at either width a card can be: 8 characters for 4 bytes,
// 14 for 7. Returns 0 for anything else rather than parsing as far as it can -
// a half-read UID is a different card, not a nearly-right one.
static uint8_t parse_uid(const char *s, uint8_t *uid)
{
    size_t n = s ? strlen(s) : 0;
    if (n != 8 && n != UID_LEN_MAX * 2) return 0;
    for (size_t i = 0; i < n / 2; i++) {
        char  b[3] = { s[i * 2], s[i * 2 + 1], '\0' };
        char *end  = NULL;
        unsigned long v = strtoul(b, &end, 16);
        if (end != b + 2) return 0;
        uid[i] = (uint8_t)v;
    }
    return (uint8_t)(n / 2);
}

static int cmd_forget_wifi(int argc, char **argv)
{
    (void)argc; (void)argv;
    printf("Clearing Wi-Fi credentials (cards kept). Rebooting into setup...\n");
    appcfg_clear_wifi();
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return 0;
}

#if WIFI_ENABLE
// --- Wi-Fi diagnosis -------------------------------------------------------
// Three commands, because the question "why won't it join?" has three separate
// answers and they were previously indistinguishable from the console: is the
// network on the air (wifi-scan), what did the last attempt actually fail with
// (wifi-diag), and does a DIFFERENT network behave differently (wifi-try).
//
// wifi-try is the one that earns its keep: comparing a network that works
// against one that doesn't used to mean re-provisioning through the setup AP
// each way, which is several minutes and a phone, per data point.
static void print_wifi_diag(void)
{
    const wifi_diag_t *d = wifi_diag();

    printf("target    : %s\n", d->ssid[0] ? d->ssid : "(none attempted)");
    if (!d->scanned) {
        printf("scan      : not run yet\n");
    } else if (d->ssid_seen) {
        printf("scan      : SEEN - ch %d, %d dBm, %s\n",
               d->channel, d->rssi, wifi_auth_name(d->authmode));
    } else {
        printf("scan      : NOT SEEN (%d other network(s) were on air)\n", d->aps_seen);
    }
    printf("attempts  : %d\n", d->attempts);
    printf("last error: %d (%s)\n", d->reason, wifi_reason_name(d->reason));
    printf("got IP    : %s\n", d->got_ip ? "yes" : "no");

    printf("verdict   : %s\n", wifi_diag_verdict());
}

static int cmd_wifi_scan(int argc, char **argv)
{
    device_config_t cfg;
    appcfg_load(&cfg);
    const char *want = (argc >= 2) ? argv[1] : cfg.wifi_ssid;
    printf("Scanning 2.4 GHz (about two seconds)...\n");
    wifi_scan_report(want);          // the table itself goes to the log
    printf("\n");
    print_wifi_diag();
    return 0;
}

static int cmd_wifi_diag(int argc, char **argv)
{
    (void)argc; (void)argv;
    print_wifi_diag();
    return 0;
}

// Deliberately calls netdiag_report(), the SAME function the web endpoint
// calls, rather than re-rendering here. The thing being verified is what the
// page will show in setup mode on a device nobody can attach a cable to, and a
// second rendering path would be a second thing to be wrong.
static int cmd_wifi_report(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "save") == 0) {
        netdiag_save();
        printf("Saved. It will survive a reboot and show on the setup page.\n");
        return 0;
    }
    char *buf = malloc(6144);
    if (!buf) { printf("out of memory\n"); return 1; }
    netdiag_report(buf, 6144);
    printf("%s", buf);
    free(buf);
    return 0;
}

// ---------------------------------------------------------------------------
// wifi-set <ssid> [password] - provision Wi-Fi from the serial console.
//
// WHY IT EXISTS. Until this, credentials could be set exactly one way: join the
// device's open SoftAP and fill in the setup page. That is the right path for a
// household and the wrong one at a bench - a bare new board then needs a second
// machine with a Wi-Fi radio to spare just to be told its network, and anyone
// holding the serial console already has strictly MORE access than the open AP
// hands out. Nothing was being protected by the omission.
//
// IT DOES NOT TEST FIRST, on purpose. `wifi-try` already joins without saving,
// so proving a network is a separate act that already exists; folding it in
// here would mean a network that happens to be down refuses to be configured,
// which is the opposite of useful at a bench. The output says outright that
// nothing was verified.
//
// IT REFUSES RATHER THAN TRUNCATES. A 33-character SSID silently cut to 32 is a
// join that fails for a reason nothing on the device can show you.
//
// REMOTE SUPPORT MUST NEVER REACH THIS - see the NEVER table in
// remote_router.c. Pointing a device at a network that does not exist strands
// it behind a door that only physical access opens.
// ---------------------------------------------------------------------------
static int cmd_wifi_set(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: wifi-set <ssid> [password]\n");
        printf("       Saves the credentials and reboots to join.\n\n");
        printf("       Nothing is TESTED - run `wifi-try <ssid> [password]`\n");
        printf("       first if you want proof before committing.\n");
        printf("       With NO password the network is saved as OPEN, which\n");
        printf("       also clears any stored password.\n");
        printf("       `forget-wifi` puts the device back into setup mode.\n");
        return 1;
    }

    device_config_t cfg;
    appcfg_load(&cfg);

    const char *ssid = argv[1];
    const char *pass = (argc >= 3) ? argv[2] : "";

    if (strlen(ssid) >= sizeof(cfg.wifi_ssid)) {
        printf("SSID is %u characters; the limit is %u. Nothing saved.\n",
               (unsigned)strlen(ssid), (unsigned)sizeof(cfg.wifi_ssid) - 1);
        return 1;
    }
    if (strlen(pass) >= sizeof(cfg.wifi_password)) {
        printf("Password is %u characters; the limit is %u. Nothing saved.\n",
               (unsigned)strlen(pass), (unsigned)sizeof(cfg.wifi_password) - 1);
        return 1;
    }
    // A WPA2 passphrase is 8..63 characters. Shorter than 8 is not a weak
    // password, it is one that cannot be offered to a WPA2 network at all - so
    // say so here, rather than let it present as a radio or antenna problem.
    // Warned and not refused: the likely cause is a passphrase that got split
    // on a space into two argv entries, and seeing the length is what tells
    // you that.
    if (pass[0] && strlen(pass) < 8)
        printf("WARNING: %u-character password. WPA2 needs 8 or more - if your\n"
               "         passphrase has a space in it, quote it.\n",
               (unsigned)strlen(pass));

    strncpy(cfg.wifi_ssid,     ssid, sizeof(cfg.wifi_ssid) - 1);
    cfg.wifi_ssid[sizeof(cfg.wifi_ssid) - 1] = '\0';
    strncpy(cfg.wifi_password, pass, sizeof(cfg.wifi_password) - 1);
    cfg.wifi_password[sizeof(cfg.wifi_password) - 1] = '\0';

    // Being set up is not being updated - the same rule the setup page follows
    // (portal.c, the AP-mode ssid branch). A device provisioned for the first
    // time is not owed the "what's new" line, but one merely being moved to a
    // new network keeps whatever it was already owed, so this records a level
    // only when NOTHING is recorded yet.
    if (store_get_flag(WHATSNEW_KEY, WHATSNEW_NEVER) == WHATSNEW_NEVER)
        store_set_flag(WHATSNEW_KEY, FW_FEATURE_LEVEL);

    esp_err_t rc = appcfg_save(&cfg);
    if (rc != ESP_OK) {
        // Do NOT reboot on a failed save. The device would come back on the old
        // network having reported a change, which is the one outcome that
        // teaches you to distrust the command.
        printf("FAILED to save (%s). Nothing changed; not rebooting.\n",
               esp_err_to_name(rc));
        return 1;
    }

    // The SSID is echoed; the password never is. Someone at this console could
    // read it from the config anyway, but a credential printed into a log that
    // then gets pasted into a chat has left the building.
    printf("Saved: SSID '%s', password %s. NOT tested.\n", cfg.wifi_ssid,
           cfg.wifi_password[0] ? "set" : "(none - open network)");
    printf("Rebooting to join. If it cannot, the device comes back as the\n");
    printf("setup AP and `wifi-diag` will say why.\n");
    vTaskDelay(pdMS_TO_TICKS(300));     // let the console flush first
    esp_restart();
    return 0;
}

static int cmd_wifi_try(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: wifi-try <ssid> [password]\n");
        printf("       Attempts a join and reports why it failed. Saves NOTHING -\n");
        printf("       reboot to go back to the configured network.\n");
        printf("       With no password given, the saved one is reused (handy when\n");
        printf("       two networks share a key).\n");
        return 1;
    }
    device_config_t cfg;
    appcfg_load(&cfg);
    const char *pass = (argc >= 3) ? argv[2] : cfg.wifi_password;

    printf("Trying '%s' with the %s password. Nothing is saved.\n",
           argv[1], (argc >= 3) ? "given" : "stored");
    bool ok = wifi_connect_sta(argv[1], pass, WIFI_STA_TIMEOUT_MS);
    printf("\n%s\n\n", ok ? "JOINED." : "FAILED.");
    print_wifi_diag();
    // Whatever happened, this unit is no longer where its config says it is:
    // no mDNS under the new lease, and the portal is bound to the old one.
    printf("\nReboot to return to '%s'.\n",
           cfg.wifi_ssid[0] ? cfg.wifi_ssid : "(none configured)");
    return 0;          // the join may fail; the COMMAND succeeded either way
}
#endif  // WIFI_ENABLE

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

    // Quiet hours here rather than in `status`: it is a fact about the clock,
    // and the first question anyone asks about a device that would not speak
    // is what time it thinks it is.
    {
        device_config_t cfg;
        appcfg_load(&cfg);
        printf("Quiet hours: %02d:%02d-%02d:%02d, %s (%s)\n",
               cfg.quiet_from_min / 60, cfg.quiet_from_min % 60,
               cfg.quiet_to_min   / 60, cfg.quiet_to_min   % 60,
               cfg.quiet_on ? "on" : "off", quiet_reason());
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
    const char *url = (argc > 1) ? argv[1] : appcfg_ota_url(&cfg);
#if WIFI_ENABLE
    if (!wifi_is_connected()) { printf("Not connected to Wi-Fi.\n"); return 1; }
#endif
    // Not on the remote allowlist (remote_router.c), so there's no risk of
    // this deadlocking on remote's own worker task the way sync-media/
    // update-check-over-the-socket would - but it's still a heap-heavy
    // fetch, so it takes the same lock + hand-off as the wrappers above
    // rather than racing them.
    // Neutral wording either way (assets.c/ota.c's own ESP_LOGW lines still
    // say which - "another sync/update is in progress" vs. "remote support
    // has not released memory" - a lock timeout isn't remote's fault, so the
    // operator-facing text doesn't blame it specifically).
    if (!assets_heavy_lock(1000)) {
        printf("update check: skipped - the device is busy with another sync or with remote support; try again in a moment.\n");
        return 1;
    }
    if (!remote_heavy_work_begin()) {
        assets_heavy_unlock();
        printf("update check: skipped - the device is busy with another sync or with remote support; try again in a moment.\n");
        return 1;
    }

    ota_manifest_t m;
    printf("Checking %s ...\n", url);
    int frc = ota_fetch_manifest(url, &m);
    assets_heavy_unlock();
    if (frc != 0) {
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

// Which published point this unit follows, and where each one is.
//
// The reason to name the channel rather than just edit a URL: a device on
// "beta" says so, every time anyone looks. A device holding a URL that happens
// to contain the word beta says nothing, and the difference matters most on the
// one unit that must never receive a half-finished build.
static int cmd_channel(int argc, char **argv)
{
    device_config_t cfg;
    appcfg_load(&cfg);

    const uint8_t was = cfg.ota_channel;

    if (argc >= 2) {
        if (strcmp(argv[1], "stable") == 0)    cfg.ota_channel = OTA_CHAN_STABLE;
        else if (strcmp(argv[1], "beta") == 0) cfg.ota_channel = OTA_CHAN_BETA;
        else if (strcmp(argv[1], "stable-url") == 0 && argc >= 3)
            snprintf(cfg.manifest_url, sizeof(cfg.manifest_url), "%s", argv[2]);
        else if (strcmp(argv[1], "beta-url") == 0 && argc >= 3)
            snprintf(cfg.ota_beta_url, sizeof(cfg.ota_beta_url), "%s", argv[2]);
        else {
            printf("Usage: channel [stable|beta]\n");
            printf("       channel stable-url <url>   |   channel beta-url <url>\n");
            return 1;
        }
        if (appcfg_save(&cfg) != ESP_OK) { printf("Save failed.\n"); return 1; }

        // Changing channel arms a ONE-SHOT "a different version is fine".
        //
        // Without it, moving a unit back to stable does nothing visible and
        // reports success: a beta is numbered 1.6.0.1 so it sorts ABOVE the
        // 1.6.0 it is based on, stable therefore looks like a downgrade, and
        // the device declines it and stays on beta forever. Confirmed on
        // hardware before this existed.
        //
        // One-shot, and only on an explicit channel change, because that is
        // where the authorisation comes from - somebody typed it. It is not a
        // general "downgrades allowed", which would make a rolled-back manifest
        // able to walk every device in the field backwards.
        if (cfg.ota_channel != was) {
            store_set_flag("chan_switch", 1);
            printf("Channel changed - the next check may install a DIFFERENT\n"
                   "version, not only a newer one. Run 'update-now'.\n");
        }
    }

    printf("Channel : %s\n", appcfg_channel_name(&cfg));
    printf("  stable: %s\n", cfg.manifest_url[0] ? cfg.manifest_url : "(unset)");
    printf("  beta  : %s\n", cfg.ota_beta_url[0] ? cfg.ota_beta_url : "(unset - falls back to stable)");
    printf("Checking: %s\n", appcfg_ota_url(&cfg));
    // The pack follows the same switch (#40), so show what this channel means for
    // audio too - otherwise "which pack am I on" needs a second command, and the
    // whole point is that it is one answer.
    {
        const char *pack = appcfg_assets_url(&cfg);
        printf("Pack    : %s\n", pack[0] ? pack : "(none - no asset sync)");
        if (cfg.ota_channel == OTA_CHAN_BETA && !cfg.assets_beta_url[0] && cfg.assets_url[0])
            printf("          (no beta pack set - using the stable one)\n");
    }
    if (cfg.ota_channel == OTA_CHAN_BETA)
        printf("This unit takes beta builds. Do not ship it in this state.\n");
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
    const char *url = (argc > 1) ? argv[1] : appcfg_ota_url(&cfg);
#if WIFI_ENABLE
    if (!wifi_is_connected()) { printf("Not connected to Wi-Fi.\n"); return 1; }
#endif
    bool installed = false;
    printf("Checking %s ...\n", url);
    // A person asked, so verify the bank rather than trusting the pack version.
    esp_err_t ur = ota_update_from_manifest(url, FW_VERSION, &installed, true);
    if (ur == ESP_ERR_REMOTE_BUSY) {
        printf("update check: skipped - the device is busy with another sync or with remote support; try again in a moment.\n");
        return 1;
    }
    if (ur != ESP_OK) {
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
        // Asks the pack map rather than scanning a fixed directory. It scanned
        // /spiffs/cd/sets, which stopped existing when the layout moved - so it
        // reported "(none)" on a device with two themes installed and playing.
        // A diagnostic that says nothing is there while the thing works is
        // worse than no diagnostic: it sends you looking in the wrong place.
        printf("Installed:\n");
        int shown = 0;
        for (int i = 0; i < media_pack_count(); i++) {
            char pdir[MEDIA_DIR_MAX];
            if (!media_pack_dir(media_pack_num(i), pdir, sizeof(pdir))) continue;
            char sdir[MEDIA_DIR_MAX + 8];
            snprintf(sdir, sizeof(sdir), "%s/set", pdir);
            DIR *d = opendir(sdir);
            if (!d) continue;
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                if (e->d_name[0] == '.') continue;
                char probe[MEDIA_DIR_MAX + 32];
                snprintf(probe, sizeof(probe), "%s/%.16s", sdir, e->d_name);
                DIR *sub = opendir(probe);
                if (!sub) continue;                       // a stray file, not a set
                int files = 0;
                while (readdir(sub) != NULL) files++;
                closedir(sub);
                shown++;
                printf("  pak/%d/set/%-4s %3d file(s)\n", media_pack_num(i), e->d_name, files);
            }
            closedir(d);
        }
        // The slug is what a person types, and only the map can turn a number
        // back into one - which is the rule: numbers never leave the device.
        char active[MEDIA_DIR_MAX];
        if (media_set_dir(cfg.audio_set[0] ? cfg.audio_set : "trip", active, sizeof(active)))
            printf("  active '%s' -> %s\n", cfg.audio_set, active);
        else
            printf("  active '%s' -> NO PACK CARRIES IT (floor only)\n", cfg.audio_set);
        if (!shown) printf("  (no packs installed)\n");
        printf("Switch with: audio-set <name>\n");
        return 0;
    }

    if (strlen(argv[1]) >= sizeof(cfg.audio_set)) { printf("Name too long.\n"); return 1; }

    // Refuse a set that isn't there. Accepting it would leave the countdown
    // silent with nothing to say why - the numbers would still resolve, so it
    // would half-work, which is the most confusing outcome available.
    // Asked of the pack map, for the same reason the listing above is: this
    // probed /spiffs/cd/sets/<name>, which no longer exists, so it refused
    // EVERY theme - including the two sitting on the device and playing.
    char probe[MEDIA_DIR_MAX];
    if (!media_set_dir(argv[1], probe, sizeof(probe))) {
        printf("No installed pack carries '%s'. Try `audio-set` for the list.\n", argv[1]);
        return 1;
    }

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

// Write an occasion back through whichever of the two tables owns its slot.
//
// THIS EXISTS BECAUSE THE ALTERNATIVE WAS LIVE IN THIS FILE. `occasion span`
// and `occasion owner` both read with occ_get() and wrote with occ_set(), and
// both of those stop at OCC_MAX - so on any subscription slot, which is to say
// on every birthday this device generates for itself, they printed "No occasion
// in slot N" and changed nothing. Not a refusal anybody could act on either:
// `occasion list` shows the slot, right there, one line above the prompt.
//
// `occasion theme` had it right and had it inline. One function rather than a
// fourth copy of the same two lines, because the next subcommand somebody adds
// will copy whichever neighbour they happened to read first - and until now two
// of the three worth copying were wrong.
//
// It also marks the cue-pack scan dirty, for the reason it exists: the next
// subcommand somebody adds will copy a neighbour, and "remember to tell
// sounds.c" is precisely the line that gets left out of the copy. `occasion
// date`, `span`, `owner`, `theme` and the enable switch can each open or close
// a cue window (sounds.c:occasion_order), and without this the device goes on
// playing the old set for up to a minute after the prompt says it changed -
// on a bench that is driven by this console, which is how it is driven.
static bool occ_save_any(int slot, const occasion_t *o)
{
    bool ok = (slot < OCC_USER_MAX) ? occ_set(slot, o) : occ_sub_set(o);
    if (ok) sounds_occasions_mark_dirty();
    return ok;
}

// What an occasion will actually SAY about whose it is, printed after any
// command that changes the answer.
//
// The list is not the sentence, and that gap is the whole of this feature's
// surprise: four owners is a perfectly good record that names nobody out loud.
// Printing the count alone would let somebody set three names, see three names
// echoed back, and never learn that the line went neutral - so the count is
// never printed without what it produces.
static void print_said_as(const occasion_t *o, int slot)
{
    char a[PERSON_ID_LEN], b[PERSON_ID_LEN];
    int  n = occ_owner_count(o);

    // A group name REPLACES the list rather than decorating it: somebody who
    // said "the gang" wants that said, however many people are behind it.
    if (o->group[0]) {
        printf("  Said as \"%s's\", needing names/%s-poss.\n", o->group, o->group);
        printf("  A group name is an ordinary name. If no recording of it exists yet,\n"
               "  the line simply leaves it out - nothing breaks and nothing is lost.\n");
        return;
    }
    if (n == 0) { printf("  Names nobody.\n"); return; }
    if (n == 1) {
        occ_owner_at(o, 0, a, sizeof(a));
        printf("  Said as \"%s's\", needing names/%s and names/%s-poss.\n", a, a, a);
        return;
    }
    if (n == 2) {
        occ_owner_at(o, 0, a, sizeof(a));
        occ_owner_at(o, 1, b, sizeof(b));
        // Only the LAST name inflects. "Mom and Dad's", never "Mom's Dad's" -
        // so the plain form of the first, the 'and' that already joins "two
        // weeks and three days", and the possessive of the last.
        printf("  Said as \"%s and %s's\", needing names/%s, an 'and' clip and names/%s-poss.\n",
               a, b, a, b);
        return;
    }
    printf("  THREE OR MORE CANNOT BE SPLICED - commas and an intonation no join\n"
           "  can fake - so this uses the neutral line and names nobody.\n"
           "  Give them one name instead: occasion group %d <name>\n", slot);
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
        // The FULL slot space. It listed only the owner's table, which was
        // complete right up until birthdays started generating themselves into
        // the subscription range - and then the one place somebody looks to ask
        // "what is coming up" stopped showing their own family's birthdays,
        // while the countdown happily spoke them.
        for (int i = 0; i < OCC_SLOT_MAX; i++) {
            occasion_t o;
            if (!occ_effective_get(i, &o)) continue;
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
            // Phase rather than raw days, because "-3 day(s) away" is not a
            // sentence and, mid-trip, is not even the right question.
            static const char *ph[] = { "dormant", "counting down", "HAPPENING NOW",
                                        "just finished", "done" };
            occ_phase_t p = occ_phase(i);
            if (p == OCC_DURING)
                printf("       %s - day %d of %u\n", ph[p], occ_day_of(i), o.span_days + 1);
            else if (days != INT_MIN)
                printf("       %s, %d day(s) away%s\n", ph[p], days,
                       o.span_days ? " (then lasts several)" : "");
        }
        int a = occ_active();
        printf("Active: %s\n", a < 0 ? "(nothing in window)" : "");
        if (a >= 0) { occasion_t o; if (occ_effective_get(a, &o)) printf("  slot %d, %s (%s)\n", a, o.label, o.id); }
        printf("       occasion span <slot> <days>   (how long it lasts; 1 = one day)\n");
        printf("Usage: occasion set <slot 1-%d> <id> <MM-DD|YYYY-MM-DD> <lead> [emoji|-] [label...]\n",
               OCC_MAX - 1);
        printf("       occasion clear <slot>\n");
        // Spelled with an example rather than a placeholder: the ORDER inside
        // the list is the setting, and "<csv>" does not say that while
        // "mom,dad" does. Up to %d, and past two it takes a group name.
        printf("       occasion owners <slot> [mom,dad|-]  (in the order they're said;\n"
               "                                            up to %d, empty clears)\n", OCC_OWNERS_MAX);
        printf("       occasion group <slot> [the-gang|-]  (what to call them instead)\n");
        printf("An MM-DD date recurs every year; lead 0 means it speaks all year.\n");
        printf("Slot 0's name and emoji are device settings, not a record: see 'trip'.\n");
        printf("This console strips emoji, so give them as codepoints: U+1F383 (or\n");
        printf("U+1F468+200D+1F373 for a joined sequence). The web UI takes them literally.\n");
        return 0;
    }

    if (strcmp(argv[1], "clear") == 0 && argc >= 3) {
        int slot = atoi(argv[2]);
        if (!occ_clear(slot)) { printf("Cannot clear slot %d.\n", slot); return 1; }
        // A user occasion carries no cue packs of its own, but it can SHADOW a
        // subscribed one with the same id - so clearing it hands that feed's
        // occasion back its voice, and its cue packs with it.
        sounds_occasions_mark_dirty();
        printf("Slot %d cleared.\n", slot);
        return 0;
    }

    // Whose occasion this is. Changes grammatical person, never who hears it:
    // an owner tapping gets "your anniversary", everybody else gets "Joe and
    // Sam's", and both of them get told.
    //
    // ONE HANDLER FOR BOTH SPELLINGS. `owner` is `owners` with a list of one -
    // it takes a person or "-", it is what every script and every bit of muscle
    // memory already types, and it now goes through the same writer, so the
    // singular field and the list cannot drift apart no matter which command
    // somebody reaches for. Two handlers would be two chances to forget
    // occ_owners_set(), and forgetting it writes a record this build reads
    // correctly and the previous one reads as nobody's.
    //
    // ORDER IS A SETTING, so the list is stored and printed exactly as given:
    // "mom,dad" and "dad,mom" are different answers and neither is derivable
    // from anything. To reorder, retype - there is no move command, because a
    // list of at most four is faster to say again than to shuffle.
    //
    // It reads with occ_effective_get() and writes with occ_save_any(), which
    // is the bug fix those two are documented with: the previous occ_get() and
    // occ_set() stopped at OCC_MAX and silently did nothing on every generated
    // birthday - the very records most likely to want an owner.
    if ((strcmp(argv[1], "owners") == 0 || strcmp(argv[1], "owner") == 0) && argc >= 3) {
        int slot = atoi(argv[2]);
        occasion_t o;
        if (!occ_effective_get(slot, &o)) { printf("Nothing in slot %d.\n", slot); return 1; }

        if (argc >= 4) {
            // Slot 0 is appcfg, not a record, and occ_set() refuses it - so say
            // why rather than letting it fail as "could not save", which reads
            // as a storage fault on a device that is working perfectly.
            if (slot == OCC_TRIP) {
                printf("Slot 0 is the trip. It belongs to the household and is a device\n"
                       "setting rather than a record - there is nobody to set here.\n");
                return 1;
            }
            // "-" and "" both mean nobody. "-" because every other field in
            // this console spells empty that way, and "" because a shell that
            // can quote is a shell that will.
            const char *csv = (strcmp(argv[3], "-") == 0) ? "" : argv[3];
            occ_owners_set(&o, csv);
            if (!occ_save_any(slot, &o)) { printf("Could not save slot %d.\n", slot); return 1; }
        }

        int n = occ_owner_count(&o);
        printf("Slot %d (%s) belongs to: ", slot, o.label);
        if (n == 0) {
            printf("(nobody)\n");
        } else {
            char slug[PERSON_ID_LEN];
            for (int i = 0; occ_owner_at(&o, i, slug, sizeof(slug)); i++)
                printf("%s%s", i ? ", " : "", slug);
            printf("   (%d, in that order)\n", n);
        }
        if (o.group[0]) printf("Group name: %s\n", o.group);
        print_said_as(&o, slot);
        return 0;
    }

    // What to call them INSTEAD of conjoining the list.
    //
    // Its own command rather than a fifth name in `owners`, because it is not a
    // person: it does not take a turn in an order, it replaces the whole list.
    // "the gang's anniversary" is what somebody would have said out loud, and
    // it is the only thing that can be said at all past two names.
    //
    // IT ACCEPTS A NAME THE CATALOGUE HAS NEVER HEARD OF, deliberately. A group
    // name is an ordinary name - same directory, same ladder, same two forms -
    // so the capability rule already applies to it unchanged: with no `-poss`
    // recorded it is simply not used and the line finishes without it. Nothing
    // is stored wrong and nothing breaks. Refusing would mean arguing with a
    // household about a decision they have already made, for a reason about
    // this device rather than about them, and typing the name IS how somebody
    // discovers they want it. What is owed instead is a plain statement of what
    // will happen, which is what print_said_as() gives back on every set.
    if (strcmp(argv[1], "group") == 0 && argc >= 3) {
        int slot = atoi(argv[2]);
        occasion_t o;
        if (!occ_effective_get(slot, &o)) { printf("Nothing in slot %d.\n", slot); return 1; }

        if (argc >= 4) {
            if (slot == OCC_TRIP) {
                printf("Slot 0 is the trip - it is a device setting, not a record.\n");
                return 1;
            }
            snprintf(o.group, sizeof(o.group), "%s",
                     strcmp(argv[3], "-") == 0 ? "" : argv[3]);
            if (!occ_save_any(slot, &o)) { printf("Could not save slot %d.\n", slot); return 1; }
        }

        printf("Slot %d (%s) is called: %s\n", slot, o.label,
               o.group[0] ? o.group : "(no group name - the owner list is conjoined)");
        print_said_as(&o, slot);
        return 0;
    }

    // Re-voice any occasion, including a generated birthday - "someone wants a
    // Star Wars theme for their birthday" was the case that decided a derived
    // record must be editable at all.
    //
    // It writes through whichever table owns the slot, and that asymmetry is
    // the point: a birthday's DATE comes from the person and is rewritten every
    // time they are saved, while its theme is a choice and survives. Without a
    // way to make that choice the survival rule would be untestable and, worse,
    // unusable.
    if (strcmp(argv[1], "theme") == 0 && argc >= 3) {
        int slot = atoi(argv[2]);
        occasion_t o;
        if (slot == OCC_TRIP) { printf("Slot 0's theme is the audio set - see 'audio-set'.\n"); return 1; }
        if (!occ_effective_get(slot, &o)) { printf("Nothing in slot %d.\n", slot); return 1; }

        if (argc >= 4) {
            snprintf(o.theme, sizeof(o.theme), "%s",
                     strcmp(argv[3], "-") == 0 ? "" : argv[3]);
            if (!occ_save_any(slot, &o)) { printf("Could not save slot %d.\n", slot); return 1; }
        }
        printf("Slot %d (%s) speaks in: %s\n", slot, o.label,
               o.theme[0] ? o.theme : o.id);
        if (!o.theme[0]) printf("  (empty theme means it uses its own id, '%s')\n", o.id);
        return 0;
    }

    // The subscription half of the slot space. No feed fetches yet, so this is
    // how the assignment rule gets exercised at all - and the rule is the thing
    // worth testing, because its failure mode is silent: a slot handed to the
    // wrong record moves a band's "already spoken today" marks with it.
    if (strcmp(argv[1], "sub") == 0) {
        if (argc >= 6) {
            occasion_t o;
            memset(&o, 0, sizeof(o));
            o.feed_num = (uint8_t)atoi(argv[2]);
            if (o.feed_num == FEED_NONE) {
                printf("feed must be 1-255 (0 is the owner's own table)\n");
                return 1;
            }
            snprintf(o.id,   sizeof(o.id),   "%s", argv[3]);
            snprintf(o.label, sizeof(o.label), "%s", argv[3]);
            int y = 0, m = 0, d = 0;
            if (sscanf(argv[4], "%d-%d-%d", &y, &m, &d) != 3) {
                printf("date must be YYYY-MM-DD\n"); return 1;
            }
            o.year = (uint16_t)y; o.month = (uint8_t)m; o.day = (uint8_t)d;
            o.lead_days = (uint16_t)atoi(argv[5]);
            o.feed_prio = (argc >= 7) ? (uint8_t)atoi(argv[6]) : 0;
            o.flags     = OCC_F_ENABLED | OCC_F_MANAGED;
            if (!occ_sub_set(&o)) { printf("Could not store it.\n"); return 1; }
            printf("feed %u/%s -> slot %d (prio %u)\n", o.feed_num, o.id,
                   occ_sub_slot(o.feed_num, o.id, false), o.feed_prio);
            return 0;
        }
        if (argc == 4) {                       // `occasion sub <feed-num> <id>` = drop
            printf("%s\n", occ_sub_clear((uint8_t)atoi(argv[2]), argv[3])
                           ? "Dropped." : "Not found.");
            return 0;
        }
        printf("Usage: occasion sub <feed-num 1-255> <id> <YYYY-MM-DD> <lead> [prio]\n");
        printf("       occasion sub <feed-num> <id>            (drop it)\n");
        return 0;
    }

    if (strcmp(argv[1], "subs") == 0) {
        printf("slot  feed  id           prio  effective\n");
        for (int s = OCC_USER_MAX; s < OCC_SLOT_MAX; s++) {
            occasion_t o;
            if (!occ_effective_get(s, &o)) {
                // Not effective is not the same as not there - a shadowed
                // record still occupies its slot, and a listing that hid it
                // would make the next collision impossible to explain.
                occasion_t raw;
                if (!occ_raw_sub(s, &raw)) continue;
                printf("  %2d  %4u  %-12s %4u  shadowed\n",
                       s, raw.feed_num, raw.id, raw.feed_prio);
                continue;
            }
            printf("  %2d  %4u  %-12s %4u  yes\n", s, o.feed_num, o.id, o.feed_prio);
        }
        return 0;
    }

    // How many days it LASTS. Its own subcommand rather than another positional
    // on `set`, because `set` already takes six arguments in a fixed order and a
    // seventh optional one is how you end up silently setting a span when you
    // meant to set a label.
    //
    // Slot 0 is the trip, which is appcfg and not a record - so it is refused
    // here and pointed at `trip days`, the one writer for it.
    if (strcmp(argv[1], "span") == 0 && argc >= 3) {
        int slot = atoi(argv[2]);
        if (slot == OCC_TRIP) {
            printf("Slot 0 is the trip - use 'trip days <n>'.\n");
            return 1;
        }
        // occ_effective_get()/occ_save_any() and not occ_get()/occ_set(), for
        // the reason occ_save_any() is written up with: the pair that stops at
        // OCC_MAX made this command a no-op on the entire subscription range,
        // and a multi-day feed occasion - the exact thing a span is for - could
        // not be given one.
        occasion_t o;
        if (!occ_effective_get(slot, &o)) { printf("Nothing in slot %d.\n", slot); return 1; }
        if (argc >= 4) {
            int d = atoi(argv[3]);
            if (d < 1) d = 1;
            o.span_days = (uint16_t)(d - 1);           // stored as days AFTER the first
            if (!occ_save_any(slot, &o)) { printf("Could not save slot %d.\n", slot); return 1; }
        }
        printf("Slot %d (%s) lasts %d day(s).\n", slot, o.label, o.span_days + 1);
        if (o.span_days) printf("  add a 'during' clip to its set for a better line while it runs\n"
                                "  (falls back to 'today' until you do).\n");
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

        // WARN about a set that isn't on the device; do not refuse it.
        //
        // This used to return 1, and that was wrong for the same reason the card
        // API stopped doing it: a DATE is a fact, and the audio to say it is a
        // separate concern that arrives later. Refusing meant an anniversary
        // could not be written down until somebody had recorded an anniversary
        // voice - so the fact lived in a person's head, which is precisely where
        // this device exists to stop facts living.
        //
        // The reason for the original refusal still stands and is worth saying
        // out loud instead: with no set, the shared numbers still resolve, so
        // the occasion half-works rather than failing cleanly.
        char probe[MEDIA_DIR_MAX];
        bool have_set = media_set_dir(occ_theme(&o), probe, sizeof(probe));

        if (!occ_set(slot, &o)) { printf("Save failed (slot must be 1-%d).\n", OCC_MAX - 1); return 1; }
        sounds_occasions_mark_dirty();   // a new date can open a cue window today
        if (!have_set)
            printf("Note: no installed pack carries '%s', so this counts silently\n"
                   "      until one does. The date is recorded either way.\n", occ_theme(&o));
        printf("Slot %d is now %s %s (%s), %u day lead.\n", slot, o.icon, o.label, o.id, o.lead_days);
        return 0;
    }

    printf("Usage: occasion [list] | set <slot> <id> <date> <lead> [label] | clear <slot>\n");
    printf("       occasion owners <slot> [mom,dad|-] | group <slot> [the-gang|-]\n");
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
        if (appcfg_trip_len_known(&cfg))
            printf("Lasts: %d day(s)\n", cfg.trip_days);
        else
            printf("Lasts: UNKNOWN - counting it as 1 day until somebody says\n");
        printf("Set with: trip label <text> | trip icon <emoji> | trip days <n>\n");
        printf("('none' clears the icon; 'trip days unknown' puts the question back.)\n");
        return 0;
    }

    if (strcmp(argv[1], "label") == 0) {
        join_args(cfg.trip_label, sizeof(cfg.trip_label), argc, argv, 2);
    } else if (strcmp(argv[1], "icon") == 0) {
        if (strcmp(argv[2], "none") == 0) cfg.trip_icon[0] = '\0';
        else occ_icon_parse(cfg.trip_icon, sizeof(cfg.trip_icon), argv[2]);
    } else if (strcmp(argv[1], "days") == 0) {
        // `unknown` is a real answer to be able to give. It is the state every
        // device upgraded from v1 starts in, and without a way to reach it
        // deliberately the one behaviour worth testing here could only be
        // reached by owning a 1.5.0 device and no serial cable.
        if (strcmp(argv[2], "unknown") == 0 || strcmp(argv[2], "?") == 0) {
            cfg.trip_days = 0;
        } else {
            int d = atoi(argv[2]);
            cfg.trip_days = (d < 0) ? 0 : d;   // no silent promotion to 1
        }
    } else {
        printf("Usage: trip label <text> | trip icon <emoji> | trip days <n|unknown>\n");
        return 1;
    }

    if (appcfg_save(&cfg) != ESP_OK) { printf("Save failed.\n"); return 1; }
    if (appcfg_trip_len_known(&cfg))
        printf("Trip is now %s %s, lasting %d day(s)\n",
               cfg.trip_icon, cfg.trip_label, cfg.trip_days);
    else
        printf("Trip is now %s %s, length UNKNOWN - it will ask for one\n",
               cfg.trip_icon, cfg.trip_label);
    if (cfg.trip_days > 1)
        printf("  add a 'during' clip to the set for a better line while you're there\n"
               "  (falls back to 'today' until you do).\n");
    return 0;
}

// Force the "I need a hand" state on or off.
//
// Exists because the real trigger - a published pack whose firmware floor is
// above what's running - is not something you want to arrange on purpose just
// to hear the clip. Reaching that state for real means publishing a broken
// pack to a live URL, which is exactly the mistake this feature exists to
// announce; testing it that way would be using production as the test rig.
static int cmd_special(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "forget") == 0) {
        special_forget_all();
        countdown_sparkle_dirty();
        printf("Every special is owed again. The ring will sparkle within a few seconds.\n");
        return 0;
    }
    if (argc >= 2) { printf("Usage: special [forget]\n"); return 1; }

    // What the last sweep found, not a fresh one: the sweep borrows the script
    // table the tap path reads, and doing that from the console task while
    // somebody taps is the one thing this design is careful about.
    printf("A special is a line the pack marked worth waiting for. The ring\n"
           "sparkles while one is owed; the first tap that plays it stops.\n\n");
    int shown = 0;
    for (int i = 0; i < OCC_SLOT_MAX; i++) {
        occasion_t o;
        if (!occ_effective_get(i, &o)) continue;
        int st = countdown_special_state(i);
        int32_t span = 0; uint32_t rule = 0;
        bool mk = special_marker(i, &span, &rule);
        if (!st && !mk) continue;
        printf("  %-2d %-24s %-6s", i, o.label[0] ? o.label : o.id,
               st == 1 ? "owed" : st == 2 ? "heard" : "-");
        if (mk) printf("  last heard: rule %08x, span day %ld", (unsigned)rule, (long)span);
        printf("\n");
        shown++;
    }
    if (!shown) printf("  nothing special today.\n");
    printf("\n'special forget' re-arms every one of them - bench only.\n");
    return 0;
}

static int cmd_needhelp(int argc, char **argv)
{
    if (argc < 2) {
        printf("Needs help: %s\n", needhelp_active() ? "yes" : "no");
        if (needhelp_active()) printf("  %s\n", needhelp_text());

        // Which reasons, and which of them have earned the voice. Two masks,
        // and "spoken" is not otherwise observable without standing next to
        // the thing and tapping it - which is exactly the sort of check that
        // does not get made.
        struct { help_why_t bit; const char *name; } r[] = {
            { HELP_PACK_FW,  "pack needs newer firmware" },
            { HELP_NO_CLOCK, "no clock"                  },
            { HELP_TRIP_LEN, "trip length unknown"       },
        };
        help_why_t live = needhelp_why();
        for (unsigned i = 0; i < sizeof(r)/sizeof(r[0]); i++)
            if (live & r[i].bit)
                printf("  - %-26s %s\n", r[i].name,
                       needhelp_speaks(r[i].bit) ? "[spoken on tap]" : "[page only]");

        printf("Usage: needhelp on [version] | off\n");
        return 0;
    }
    if (strcmp(argv[1], "off") == 0) { needhelp_clear(HELP_ALL); printf("Cleared.\n"); return 0; }
    if (strcmp(argv[1], "on") == 0) {
        needhelp_set(HELP_PACK_FW, (argc >= 3) ? argv[2] : "9.9.9", true);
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
//
// TWO PACKS, one channel selector (#40). `assets-url <url>` still means the
// stable pack - every existing script, doc and habit keeps working - and
// `assets-url beta <url>` sets the one a beta unit uses. Which is live is not
// spelled here: it is whatever `channel` says, so one switch moves the firmware
// and its audio together. A beta build against the shipped pack is a pairing
// nobody published.
static int cmd_assets_url(int argc, char **argv)
{
    device_config_t cfg;
    appcfg_load(&cfg);

    if (argc < 2) {
        printf("Audio pack, by channel:\n");
        printf("  stable: %s\n", cfg.assets_url[0] ? cfg.assets_url : "(none)");
        printf("  beta  : %s\n", cfg.assets_beta_url[0]
                                 ? cfg.assets_beta_url
                                 : "(unset - falls back to stable)");
        const char *live = appcfg_assets_url(&cfg);
        printf("Syncing : %s\n", live[0] ? live : "(nothing - no pack set)");
        char ver[33];
        assets_pack_version(ver, sizeof(ver));
        if (ver[0]) printf("Applied : %s\n", ver);
        printf("Set with: assets-url [beta] <url>   ('none' to clear)\n");
        return 0;
    }

    // `assets-url beta ...` targets the beta pack; anything else is stable.
    // Deliberately not a URL that could be spelled "beta" - a bare word cannot
    // pass the scheme check below, so there is no ambiguity to resolve.
    const bool want_beta = (strcmp(argv[1], "beta") == 0);
    if (want_beta && argc < 3) {
        printf("Usage: assets-url beta <url>   (or 'assets-url beta none')\n");
        return 1;
    }
    const char *url  = want_beta ? argv[2] : argv[1];
    char       *dst  = want_beta ? cfg.assets_beta_url : cfg.assets_url;
    const size_t sz  = sizeof(cfg.assets_url);   // both fields are the same size

    if (strcmp(url, "none") == 0 || strcmp(url, "off") == 0) {
        dst[0] = '\0';
        if (appcfg_save(&cfg) != ESP_OK) { printf("Save failed.\n"); return 1; }
        // Clearing beta is not the same as clearing stable: beta falls back, so
        // say which of the two silences actually happened.
        if (want_beta)
            printf("Beta pack cleared - beta now syncs the stable pack.\n");
        else
            printf("Stable pack cleared - no asset sync will run on stable.\n");
        return 0;
    }

    if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) {
        printf("Refusing '%s' - must start with https:// or http://\n", url);
        return 1;
    }
    if (strlen(url) >= sz) {
        printf("Too long (%u chars, max %u).\n",
               (unsigned)strlen(url), (unsigned)sz - 1);
        return 1;
    }

    strncpy(dst, url, sz - 1);
    dst[sz - 1] = '\0';
    if (appcfg_save(&cfg) != ESP_OK) { printf("Save failed.\n"); return 1; }

    printf("%s audio pack set to %s\n", want_beta ? "Beta" : "Stable", dst);
    if (want_beta && cfg.ota_channel != OTA_CHAN_BETA)
        printf("This unit is on stable, so it will keep using the stable pack.\n");
    else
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
    // Channel-resolved, like every other pack read (#40).
    const char *pack = appcfg_assets_url(&cfg);
    const char *url  = (argc > 1) ? argv[1]
                     : (pack[0] ? pack : appcfg_ota_url(&cfg));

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

    if (r == ESP_ERR_REMOTE_BUSY) {
        printf("media sync: skipped - the device is busy with another sync or with remote support; try again in a moment.\n");
        return 1;
    }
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
static void cli_show_locked(anim_id_t anim, uint32_t rgb)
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
            leds_pulse_step(lvl, rgb ? rgb : PULSE_COLOR);
            vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
        }
        if (frames)
            printf("pulse: %d frames, level %d..%d (mean %ld)\n",
                   frames, lo, hi, sum / frames);
    } else {
        leds_play_rgb(anim, rgb);
        for (int guard = 0; audio_is_playing() && guard < 1500; guard++) {   // ~30 s cap
            leds_sustain_step_rgb(anim, rgb);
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
static void cli_show_seq(char paths[][CD_PATH_MAX], int n, anim_id_t anim, uint32_t rgb)
{
    leds_acquire();
    for (int i = 0; i < n; i++) audio_play(paths[i]);
    cli_show_locked(anim, rgb);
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

    // `countdown script` - the day rules the set a TAP would read declares.
    // Same reason `why` exists: the ordinary line plays whether a rule was
    // never parsed or its clips were never installed, and those need telling
    // apart.
    if (argc >= 2 && strcmp(argv[1], "script") == 0) {
        // WHICH SET, resolved the way a TAP resolves it - voice order and the
        // season rule included. Reporting the bare configured set is what made
        // this diagnostic disagree with the device in October: it printed pack
        // 1 and "rules: none" while a real tap was reading the Caretaker's
        // pack 3. A readout somebody authors a seasonal set against has to be
        // the one the device actually uses.
        //
        //   countdown script                 today's winner, as a tap sees it
        //   countdown script <theme>         that theme, season rule applied
        //   countdown script <theme> <pack>  that theme, from that pack
        char dir[MEDIA_DIR_MAX] = "";

        if (argc >= 3) {
            char pref[MEDIA_VOICE_ORDER_LEN] = "";
            const char *why;
            if (argc >= 4) {
                snprintf(pref, sizeof(pref), "%s", argv[3]);
                why = "you named it";
            } else {
                countdown_season_pack(pref, sizeof(pref));
                why = pref[0] ? "a season rule promotes it today" : "voice order only";
            }
            if (!media_set_dir_pref(pref, argv[2], dir, sizeof(dir))) {
                printf("no installed set carries theme '%s'\n", argv[2]);
                return 1;
            }
            printf("theme      : %s\n", argv[2]);
            printf("preference : %s  (%s)\n", pref[0] ? pref : "(none)", why);
        } else {
            // The button pseudo-band, so this asks the same question a tap of
            // the button would. A few KB: off the stack, as countdown.h says.
            cd_due_preview_t *pv = malloc(sizeof(*pv));
            if (!pv) { printf("out of memory\n"); return 1; }
            uint8_t btn[UID_LEN_MAX] = { 0 };   // len 0 IS the button pseudo-band
            countdown_due_preview(btn, 0, pv);
            if (pv->winner >= 0 && pv->winner < pv->n) {
                const cd_due_row_t *r = &pv->row[pv->winner];
                printf("today      : %s (%s), %d day(s)\n", r->label, r->id, r->days);
                printf("theme      : %s\n", r->theme);
                printf("voice      : %s\n", r->pack[0] ? r->pack : "(the floor)");
                snprintf(dir, sizeof(dir), "%s", r->dir);
            } else {
                // Nothing in window. Say so, rather than printing the configured
                // set as though it were today's answer.
                printf("today      : nothing in window%s%s\n",
                       pv->reason ? " - " : "", pv->reason ? pv->reason : "");
                printf("falling back to the configured set\n");
            }
            free(pv);
        }

        printf("set        : %s\n", dir[0] ? dir : "(configured)");
        countdown_script_dump_dir(dir[0] ? dir : NULL);
        return 0;
    }

    // `countdown due [uid-hex]` - exercise the real once-per-day-per-band gate
    // (uid defaults to the button pseudo-band). Fires at most once per day per
    // uid; run it twice to see the second call skip.
    if (argc >= 2 && strcmp(argv[1], "due") == 0) {
        uint8_t uid[UID_LEN_MAX] = { 0 };
        uint8_t ulen = 0;
        if (argc >= 3) ulen = parse_uid(argv[2], uid);
        static char paths[CD_MAX_CLIPS][CD_PATH_MAX];
        uint8_t  anim = 0;
        uint32_t rgb  = 0;
        int n = countdown_due(uid, ulen, paths, CD_MAX_CLIPS, &anim, &rgb);
        if (n > 0) {
            printf("due: FIRED -> %d clip(s)\n", n);
            for (int i = 0; i < n; i++) printf("   %s\n", paths[i]);
            char colour[10] = "default";
            if (rgb) snprintf(colour, sizeof(colour), "#%06lX", (unsigned long)rgb);
            printf("show: %-6s -> %-10s  colour %s\n",
                   countdown_show_source(), anim_name((anim_id_t)anim), colour);
            cli_show_seq(paths, n, (anim_id_t)anim, rgb);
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
        // Optional span, so "what does day four of a ten-day trip sound like"
        // can be asked without editing a date and waiting for tomorrow.
        int span = (argc > 2) ? atoi(argv[2]) : 0;
        if (span < 0) span = 0;
        static char paths[CD_MAX_CLIPS][CD_PATH_MAX];
        uint8_t  anim = 0;
        uint32_t rgb  = 0;
        int n = countdown_build(days, span, paths, CD_MAX_CLIPS, &anim, &rgb);
        if (n <= 0) {
            printf("%d day(s), span %d -> tier '%s' -> no clips\n",
                   days, span, countdown_tier_name(days, span));
            return 1;
        }
        printf("%d day(s), span %d -> tier '%s' -> %d clip(s):\n",
               days, span, countdown_tier_name(days, span), n);
        for (int i = 0; i < n; i++) printf("   %s\n", paths[i]);
        char colour[10] = "default";
        if (rgb) snprintf(colour, sizeof(colour), "#%06lX", (unsigned long)rgb);
        printf("show: %-6s -> %-10s  colour %s\n",
               countdown_show_source(), anim_name((anim_id_t)anim), colour);
        cli_show_seq(paths, n, (anim_id_t)anim, rgb);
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
    memset(&o, 0, sizeof(o));      // occ_get can fail, and the span is read either way
    if (a >= 0 && occ_get(a, &o)) printf("counting to     : %s (%s)\n", o.label, o.id);
    printf("days remaining  : %d\n", d);
    // The winning occasion's own span, so this says `during` on day four of the
    // trip rather than `after` - the same pair countdown_build() is handed.
    printf("tier            : %s\n", countdown_tier_name(d, (int)o.span_days));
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

// --- who a card is for ------------------------------------------------------
// The other half of `occasion owner`. One says whose birthday it is, this says
// who is holding the band - and the countdown only reaches second person when
// they are the same.
static const char *cli_kind(uint8_t k)
{
    switch (k) {
        case CARD_CLIP:  return "clip";
        case CARD_THEME: return "theme";
        case CARD_EVENT: return "event";
        default:         return "random";
    }
}

static void person_row(const char *uid_hex, uint8_t kind, const char *id,
                       uint8_t anim, void *ctx)
{
    (void)anim; (void)ctx;
    uint8_t uid[UID_LEN_MAX];
    uint8_t ulen = parse_uid(uid_hex, uid);
    char who[PERSON_ID_LEN] = "";
    if (ulen) store_get_person(uid, ulen, who, sizeof(who));
    printf("  %-16s %-7s %-16s %s\n", uid_hex, cli_kind(kind),
           id[0] ? id : "-", who[0] ? who : "-");
}

// The household's people, as records. Distinct from `person`, which answers
// "whose card is this" - that is a property of a CARD, and it went on working
// by string alone for months precisely because nothing here existed to check it
// against.
static void people_row(const person_t *p, void *ctx)
{
    (void)ctx;
    char born[8] = "-";
    if (p->birth_month) snprintf(born, sizeof(born), "%02u-%02u", p->birth_month, p->birth_day);
    int cards = 0, occs = 0;
    person_refs(p->id, &cards, &occs);
    printf("  %-14s %-16s %-6s %-10s %d card(s), %d occasion(s)  %s\n",
           p->id, p->label, born, person_reg_name(p->reg), cards, occs, p->aliases);
}

// What a voice calls somebody, and how often. `calls joe` lists; `calls joe add
// bud 3 Bud` adds a vocative clip `bud` at weight 3, shown as "Bud".
// What the device would say about itself, rendered locally.
//
// Being able to READ the payload before anything is sent is worth more than
// any assurance about it: the argument for on-by-default is that it is
// disclosed, and this is what disclosure looks like when it is real.
// The household's own record of what the reader did. Deliberately readable
// only here and on their own web page: it names cards and people, which is
// Household data, so it does not travel in telemetry and is not in the
// export either - a settings backup goes by email and lives in a downloads
// folder, and a month of family taps has no business riding along.
static int cmd_taplog(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "clear") == 0) {
        taplog_clear();
        printf("Log erased, file removed.\n");
        return 0;
    }

    int want = (argc >= 2) ? atoi(argv[1]) : 20;
    if (want < 1 || want > TAPLOG_MAX) want = 20;

    int n = taplog_count();
    printf("%d tap(s) recorded, newest first:\n", n);
    if (!n) { printf("  (nothing yet)\n"); return 0; }

    printf("  when          card             person      theme      said\n");
    bool any_random = false;
    for (int i = 0; i < want; i++) {
        taplog_rec_t r;
        if (!taplog_get(i, &r)) break;
        char when[16];
        if (r.day) snprintf(when, sizeof(when), "%d %02u:%02u",
                            (int)r.day, r.minute / 60, r.minute % 60);
        else       snprintf(when, sizeof(when), "(no clock)");
        char hx[UID_HEX_MAX + 2];
        uid_hex(r.uid, r.uid_len, hx, UID_HEX_MAX);
        // Mark rather than annotate: these rows are otherwise indistinguishable
        // from an unenrolled card, and the difference is that the SAME object
        // will appear as a different card on its next tap.
        if (uid_is_random(r.uid, r.uid_len)) {
            strncat(hx, " *", sizeof(hx) - strlen(hx) - 1);
            any_random = true;
        }
        printf("  %-13s %-16s %-11s %-10s %s\n", when, hx,
               r.person[0] ? r.person : "-", r.theme, r.spoke ? "yes" : "-");
    }
    if (any_random) {
        printf("  * a randomly generated id - a phone or watch, which invents a\n"
               "    new one every tap. It cannot be enrolled, and each line is\n"
               "    the same object wearing a different card.\n");
    }
    printf("Stays on this device. `taplog clear` erases it.\n");
    return 0;
}
static int cmd_telemetry(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "off") == 0) {
        tlm_set_enabled(false);
        printf("Telemetry off. The counters are cleared, not just held back.\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "on") == 0) {
        tlm_set_enabled(true);
        printf("Telemetry on. Counting from zero.\n");
        return 0;
    }

    if (argc >= 2 && strcmp(argv[1], "reset") == 0) {
        tlm_factory_reset();
        printf("Reset: new device id, zero boots, zero taps.\n");
        printf("Do this last, before the box closes - otherwise the recipient's\n"
               "first week arrives carrying the bench testing.\n");
        return 0;
    }

    // Send one now, rather than at the daily cadence. Worth its own verb
    // because the interesting answers are the ones that are NOT 200: a 429
    // means the receiver is over its daily cap and stored nothing, and the
    // counters have to survive that untouched. Printing the status is how
    // somebody watches that happen instead of trusting it.
    if (argc >= 2 && strcmp(argv[1], "send") == 0) {
        char    url[FEED_URL_LEN];
        uint8_t num = 0;
        if (!feedsync_telemetry_target(url, sizeof(url), &num)) {
            printf("Nowhere to send it.\n");
            printf("A report is addressed to a feed's publisher, never to the sky:\n"
                   "it needs telemetry on, a switched-on feed with check-ins\n"
                   "allowed ('feeds checkins <num> on', or a 'feeds manage' feed),\n"
                   "and a telemetry url in that feed's document.\n");
            return 1;
        }
        printf("Reporting to feed %u: %s\n", (unsigned)num, url);
        int code = feedsync_report_telemetry();
        if (code == 200)      printf("Stored. Taps-since and per-theme plays are back to zero.\n");
        else if (code == 429) printf("HTTP 429 - over the daily cap, and nothing was stored.\n"
                                     "The counters are untouched and go out next time.\n");
        else if (code > 0)    printf("HTTP %d - nothing stored, counters untouched.\n", code);
        else                  printf("No answer. Counters untouched.\n");
        return (code == 200) ? 0 : 1;
    }

    printf("Telemetry is %s.\n", tlm_enabled() ? "on" : "off");
    static char buf[512];
    if (tlm_payload(buf, sizeof(buf)) > 0) printf("%s\n", buf);

    // Where it would go, and why it would not. The endpoint is a property of a
    // subscription rather than a #define, so "nowhere" is a complete answer and
    // not a missing setting: a device with no feed has nobody the report would
    // be addressed to, and no question to ask about it.
    {
        char    url[FEED_URL_LEN];
        uint8_t num = 0;
        if (feedsync_telemetry_target(url, sizeof(url), &num))
            printf("Goes to feed %u: %s\n", (unsigned)num, url);
        else if (!tlm_enabled())
            printf("Goes nowhere: telemetry is off.\n");
        else
            printf("Goes nowhere: no switched-on feed with check-ins allowed has\n"
                   "published a telemetry url. A feed cannot allow itself -\n"
                   "'feeds checkins <num> on' is the household saying yes.\n");
    }
    printf("Usage: telemetry [on|off|send|reset]\n");
    return 0;
}

static int cmd_calls(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: calls <person>                     list them\n");
        printf("       calls <person> add <clip> [weight] [text...]\n");
        printf("       calls <person> poss <clip> [weight] [text...]   (possessive)\n");
        printf("       calls <person> del <index>   |   calls <person> clear\n");
        printf("A person with none recorded is called by their id, as before.\n");
        return 0;
    }
    const char *who = argv[1];

    person_t p;
    if (!person_get(who, &p)) { printf("No such person: %s\n", who); return 1; }

    if (argc >= 3 && (strcmp(argv[2], "add") == 0 || strcmp(argv[2], "poss") == 0)) {
        if (argc < 4) { printf("Which clip?\n"); return 1; }
        address_t a;
        memset(&a, 0, sizeof(a));
        a.form   = (strcmp(argv[2], "poss") == 0) ? ADDR_POSSESSIVE : ADDR_VOCATIVE;
        a.weight = (argc >= 5) ? (uint8_t)atoi(argv[4]) : 1;
        a.origin = ADDR_RECORDED;
        snprintf(a.clip, sizeof(a.clip), "%s", argv[3]);
        if (argc >= 6) join_args(a.text, sizeof(a.text), argc, argv, 5);
        else           snprintf(a.text, sizeof(a.text), "%s", argv[3]);

        esp_err_t r = addr_add(who, &a);
        if (r == ESP_ERR_INVALID_STATE) { printf("Already there (same clip and form).\n"); return 1; }
        if (r == ESP_ERR_NO_MEM)        { printf("That is %d already.\n", ADDR_MAX); return 1; }
        if (r != ESP_OK)                { printf("Could not save.\n"); return 1; }
    } else if (argc >= 3 && strcmp(argv[2], "pick") == 0) {
        // Draw repeatedly and print what comes out. The countdown's daily gate
        // makes rotation almost impossible to observe through real taps - you
        // get one name every few minutes - and "does it repeat" is a question
        // about the draw, not about the gate.
        int reps = (argc >= 4) ? atoi(argv[3]) : 10;
        if (reps < 1 || reps > 40) reps = 10;
        uint8_t form = (argc >= 5 && strcmp(argv[4], "poss") == 0)
                     ? ADDR_POSSESSIVE : ADDR_VOCATIVE;
        char clip[ADDR_CLIP_LEN];
        printf("%d draw(s), %s:\n ", reps, form ? "possessive" : "vocative");
        for (int i = 0; i < reps; i++)
            printf(" %s", addr_pick(who, countdown_audio_set(), form, clip, sizeof(clip))
                          ? clip : "(fallback)");
        printf("\n");
        return 0;
    } else if (argc >= 4 && strcmp(argv[2], "del") == 0) {
        if (addr_del(who, atoi(argv[3])) != ESP_OK) { printf("No such entry.\n"); return 1; }
    } else if (argc >= 3 && strcmp(argv[2], "clear") == 0) {
        addr_clear(who);
    }

    address_t list[ADDR_MAX];
    int n = addr_list(who, list, ADDR_MAX);
    if (!n) {
        printf("%s has no recorded names - the reader calls them '%s'.\n", p.label, who);
        return 0;
    }
    printf("  #  form  weight  clip             says\n");
    for (int i = 0; i < n; i++)
        printf("  %d  %-4s  %6u  %-16s %s%s\n", i,
               list[i].form == ADDR_POSSESSIVE ? "poss" : "voc",
               list[i].weight, list[i].clip, list[i].text,
               list[i].weight ? "" : "   (rested)");
    return 0;
}

static int cmd_people(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "list") == 0) {
        printf("id             label            born   generics   used by\n");
        person_list(people_row, NULL);
        printf("%d of %d.\n", person_count(), PERSON_MAX);
        printf("Usage: people add <id> [label]        people born <id> <MM-DD|->\n");
        printf("       people reg <id> <none|neutral|masculine|feminine>\n");
        printf("       people alias <id> <Joe,Joseph|->      people del <id>\n");
        return 0;
    }

    if (argc < 3) { printf("Which person?\n"); return 1; }
    const char *id = argv[2];

    if (strcmp(argv[1], "add") == 0) {
        person_t p;
        if (!person_get(id, &p)) { memset(&p, 0, sizeof(p)); snprintf(p.id, sizeof(p.id), "%s", id); }
        if (argc >= 4) join_args(p.label, sizeof(p.label), argc, argv, 3);
        esp_err_t r = person_set(&p);
        if (r != ESP_OK) {
            printf(r == ESP_ERR_INVALID_ARG
                   ? "id must be lower-case letters, digits or '-', under %d chars.\n"
                   : "Could not save (table full?).\n", PERSON_ID_LEN);
            return 1;
        }
        printf("%s (%s) saved.\n", p.id, p.label);
        return 0;
    }

    if (strcmp(argv[1], "del") == 0) {
        int cards = 0, occs = 0;
        person_refs(id, &cards, &occs);
        if (person_del(id) != ESP_OK) { printf("Could not remove %s.\n", id); return 1; }
        printf("%s removed.\n", id);
        // Said rather than done. Clearing them would be a destructive edit
        // nobody asked for; leaving them silently would have the countdown go
        // on looking for a recording of somebody who is gone.
        if (cards || occs)
            printf("  still named by %d card(s) and %d occasion(s) - clear those too,\n"
                   "  or they will go on asking for a name that is no longer here.\n",
                   cards, occs);
        return 0;
    }

    person_t p;
    if (!person_get(id, &p)) { printf("No such person: %s (try 'people add %s')\n", id, id); return 1; }

    if (strcmp(argv[1], "born") == 0 && argc >= 4) {
        int m = 0, d = 0;
        if (strcmp(argv[3], "-") == 0)              { p.birth_month = 0; p.birth_day = 0; }
        else if (sscanf(argv[3], "%d-%d", &m, &d) == 2 &&
                 m >= 1 && m <= 12 && d >= 1 && d <= 31) {
            p.birth_month = (uint8_t)m; p.birth_day = (uint8_t)d;
        } else { printf("date must be MM-DD, or '-' to forget it\n"); return 1; }
    } else if (strcmp(argv[1], "reg") == 0 && argc >= 4) {
        p.reg = person_reg_from(argv[3]);
        if (p.reg == REG_NONE && strcmp(argv[3], "none") != 0) {
            printf("generics: none | neutral | masculine | feminine\n"); return 1;
        }
    } else if (strcmp(argv[1], "alias") == 0 && argc >= 4) {
        if (strcmp(argv[3], "-") == 0) p.aliases[0] = '\0';
        else join_args(p.aliases, sizeof(p.aliases), argc, argv, 3);
    } else {
        printf("Usage: people add|born|reg|alias|del <id> ...\n");
        return 1;
    }

    if (person_set(&p) != ESP_OK) { printf("Could not save.\n"); return 1; }
    people_row(&p, NULL);
    return 0;
}

// Print one refresh report. Its own function because `feeds refresh` prints it
// for one feed and for all of them, and a second copy of this would be a second
// place for the counts to be labelled differently.
//
// Every line here answers a question somebody standing in front of the device
// has actually asked: where did that countdown come from, where did the other
// one go, and why is the thing the publisher swears they added not here.
static void feeds_print_report(const fsync_report_t *r)
{
    printf("  feed %u: %s", (unsigned)r->num, feedsync_result_name(r->result));
    if (r->http > 0) printf(" (HTTP %d)", r->http);
    if (r->note[0])  printf(" - %s", r->note);
    printf("\n");

    if (r->version[0]) printf("    version   : %s\n", r->version);
    if (r->moved)      printf("    relocated : the document moved its own url\n");

    if (r->occ_new || r->occ_kept || r->occ_gone)
        printf("    occasions : %d new, %d kept their slot, %d retired\n",
               r->occ_new, r->occ_kept, r->occ_gone);
    if (r->ppl_new || r->ppl_kept)
        printf("    people    : %d new, %d updated\n", r->ppl_new, r->ppl_kept);

    // The awkward half. Printed even when it is zero-shaped nothing, because
    // "it said everything was fine" is exactly how a half-applied feed hides.
    if (r->occ_nofit)
        printf("    NO ROOM for %d occasion(s) - %d subscription slots, all full.\n"
               "      The version was NOT recorded, so the next refresh retries\n"
               "      once this run's retirements have freed the slots.\n",
               r->occ_nofit, OCC_SUB_MAX);
    if (r->occ_bad)
        printf("    %d malformed occasion(s) dropped - see the log for which\n", r->occ_bad);
    if (r->occ_handmade)
        printf("    %d record(s) left alone: no MANAGED bit, so somebody typed\n"
               "      them in and a push may not replace them\n", r->occ_handmade);
    if (r->ppl_bad)
        printf("    %d person record(s) dropped\n", r->ppl_bad);
    if (r->people_refused)
        printf("    REFUSED people[]: this is a public feed. Only 'feeds manage'\n"
               "      may write the household's roster.\n");
    if (r->packs_ignored)
        printf("    ignored packs[]: v2 keeps one pack source on purpose\n");
    if (r->wants_more)
        printf("    the document asks to be a manage feed. It is public, and it\n"
               "      stays public - re-subscribe with 'feeds manage' if that is\n"
               "      what you meant.\n");
}

// The subscribed calendars: listing, subscribe/forget, and the fetch itself.
//
// The fetch is a separate verb rather than something `add` does on its way
// past, because a device that can list what it follows is diagnosable even when
// the network is not - and because the first thing anybody wants after typing a
// URL is to see what came back, on demand, rather than at the next six-hour
// housekeeping cycle.
//
// `feeds forget <n>` takes the DEVICE-LOCAL NUMBER rather than the id, and that
// is deliberate: the number is what every occasion record actually carries, so
// it is the thing worth being able to see and act on when a record looks wrong.
static int cmd_feeds(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "list") == 0) {
        int n = feeds_count();
        if (n == 0) {
            printf("No feeds subscribed.\n");
            // Two verbs, not one verb with a positional flag - which is what
            // this line used to offer, and it described an interface that has
            // never existed. `add` subscribes a stranger's calendar; `manage`
            // hands a publisher the keys to this household's people.
            printf("Add one:  feeds add    <id> <url> [label]   occasions only\n");
            printf("          feeds manage <id> <url> [label]   may also push people\n");
            printf("Then:     feeds refresh\n");
            return 0;
        }
        printf("%d feed(s), next number %u:\n", n, (unsigned)feeds_next_num());
        for (int i = 0; i < n; i++) {
            feed_t f;
            if (!feeds_at(i, &f)) continue;
            printf("  %u %-16s %-7s prio %-3u %s\n",
                   (unsigned)f.num, f.id, feed_kind_name(&f),
                   (unsigned)f.priority,
                   f.enabled ? "" : "(off)");
            printf("      %s\n", f.url[0] ? f.url : "(no url)");
            if (f.label[0])     printf("      label     : %s\n", f.label);
            if (f.publisher[0]) printf("      publisher : %s\n", f.publisher);
            if (f.default_theme[0]) printf("      theme     : %s\n", f.default_theme);
            if (f.checked_at)   printf("      checked   : %lu\n", (unsigned long)f.checked_at);
            else                printf("      checked   : never\n");
            if (f.version[0])   printf("      applied   : %s\n", f.version);

            // Where this feed's publisher takes reports, and - separately -
            // whether anything actually goes there. The two are shown apart on
            // purpose: a URL that is recorded but never used is the state a
            // public feed's telemetry section is always in, and a listing that
            // showed only the URL would read as "this is reporting to them".
            if (f.telemetry_url[0]) {
                printf("      reports to: %s\n", f.telemetry_url);
                if (!feed_sends_checkins(&f))
                    printf("                  (not used - check-ins not allowed for this feed:\n"
                           "                   feeds checkins %u on)\n", (unsigned)f.num);
                else if (!tlm_enabled())
                    printf("                  (not used - telemetry is switched off)\n");
                else if (!f.enabled)
                    printf("                  (not used - this feed is switched off)\n");
            }

            // How many occasions this feed actually placed. The number that
            // matters when a countdown appears from nowhere.
            int owned = 0;
            for (int slot = OCC_USER_MAX; slot < OCC_SLOT_MAX; slot++) {
                occasion_t o;
                if (occ_raw_sub(slot, &o) && o.feed_num == f.num) owned++;
            }
            printf("      occasions : %d\n", owned);
        }
        return 0;
    }

    // feeds checkins <num> on|off|default - the household's answer to "may this
    // calendar's publisher receive check-ins?" (2.0.5). Separate from manage.
    if (strcmp(argv[1], "checkins") == 0) {
        feed_t f;
        if (argc < 4 || !feeds_get((uint8_t)atoi(argv[2]), &f)) {
            printf("Usage: feeds checkins <num> on|off|default\n");
            return 1;
        }
        if      (strcmp(argv[3], "on") == 0)      f.checkins = FEED_CHK_ON;
        else if (strcmp(argv[3], "off") == 0)     f.checkins = FEED_CHK_OFF;
        else if (strcmp(argv[3], "default") == 0) f.checkins = FEED_CHK_UNSET;
        else { printf("Usage: feeds checkins <num> on|off|default\n"); return 1; }
        if (!feeds_set(&f)) { printf("Could not save.\n"); return 1; }
        if (f.checkins == FEED_CHK_ON) feedsync_report_soon();
        printf("Feed %u check-ins: %s.\n", (unsigned)f.num,
               feed_sends_checkins(&f) ? "allowed" : "not allowed");
        return 0;
    }

    // TWO VERBS, not one verb with a flag. `add` subscribes a stranger's
    // calendar; `manage` hands a publisher the keys to this household's people.
    // Those are different enough that typing them should feel different - a
    // positional argument somebody can forget is not a consent step.
    const bool adding  = (strcmp(argv[1], "add")    == 0);
    const bool manages = (strcmp(argv[1], "manage") == 0);
    if (adding || manages) {
        if (argc < 4) {
            printf("usage: feeds %s <id> <url> [label]\n", argv[1]);
            return 1;
        }
        feed_t f;
        memset(&f, 0, sizeof(f));
        snprintf(f.id,  sizeof(f.id),  "%s", argv[2]);
        snprintf(f.url, sizeof(f.url), "%s", argv[3]);
        if (strncmp(f.url, "https://", 8) != 0 && strncmp(f.url, "http://", 7) != 0) {
            printf("Refusing '%s' - must start with https:// or http://\n", f.url);
            return 1;
        }
        f.kind = manages ? FEED_KIND_MANAGE : FEED_KIND_PUBLIC;
        if (argc > 4) snprintf(f.label, sizeof(f.label), "%s", argv[4]);
        f.enabled = 1;

        uint8_t num = feeds_subscribe(&f);
        if (!num) { printf("Could not subscribe (table full, or bad id).\n"); return 1; }
        printf("Feed '%s' is number %u (%s).\n", f.id, (unsigned)num,
               feed_kind_name(&f));
        if (manages)
            printf("It may push people and name celebrants on this device.\n");
        else
            printf("It may offer occasions and recommend themes. Nothing else.\n");
        printf("Nothing has been fetched yet: run 'feeds refresh %u', or wait for\n"
               "the next housekeeping cycle.\n", (unsigned)num);
        return 0;
    }

    // Fetch now, rather than at the next six-hour cycle. The whole point of
    // having it on the console is that a publisher can change one line and see
    // what the device made of it inside a minute - and see the refusals, which
    // are the half that is invisible from their end.
    //
    // `force` skips the version/etag short-circuit only. It does not override
    // the household's switch and it does not widen what the feed may do; a
    // diagnostic flag that also handed out permissions would be a diagnostic
    // flag nobody could safely put on a web page.
    if (strcmp(argv[1], "refresh") == 0) {
        bool force = false;
        int  which = 0;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "force") == 0) force = true;
            else which = atoi(argv[i]);
        }

        if (feeds_count() == 0) { printf("No feeds subscribed.\n"); return 0; }

        // A refresh does TLS on this task while the LED loop may be mid-frame.
        // Same courtesy `update-now` pays: wait rather than stutter a show.
        if (app_moment_busy()) {
            printf("Something is playing - try again in a moment.\n");
            return 1;
        }

        if (which) {
            fsync_report_t r;
            feedsync_refresh((uint8_t)which, force, &r);
            feeds_print_report(&r);
            return (r.result == FSYNC_APPLIED || r.result == FSYNC_UNCHANGED) ? 0 : 1;
        }

        int n = feeds_count();
        for (int i = 0; i < n; i++) {
            feed_t f;
            if (!feeds_at(i, &f)) continue;
            fsync_report_t r;
            feedsync_refresh(f.num, force, &r);
            feeds_print_report(&r);
        }
        printf("'occasion subs' shows where everything landed.\n");
        return 0;
    }

    if (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0) {
        if (argc < 3) { printf("usage: feeds %s <num>\n", argv[1]); return 1; }
        feed_t f;
        if (!feeds_get((uint8_t)atoi(argv[2]), &f)) { printf("No such feed.\n"); return 1; }
        f.enabled = (strcmp(argv[1], "on") == 0);
        if (!feeds_set(&f)) { printf("Save failed.\n"); return 1; }
        printf("Feed %u ('%s') is %s.\n", (unsigned)f.num, f.id,
               f.enabled ? "on" : "off");
        // Turning a feed off leaves its occasions in place on purpose: off is
        // "stop refreshing", not "forget what you were told". `forget` is the
        // one that removes things, and it says how many.
        if (!f.enabled) printf("Its occasions stay until you 'feeds forget %u'.\n",
                               (unsigned)f.num);
        return 0;
    }

    if (strcmp(argv[1], "forget") == 0) {
        if (argc < 3) { printf("usage: feeds forget <num>\n"); return 1; }
        uint8_t num = (uint8_t)atoi(argv[2]);
        feed_t f;
        if (!feeds_get(num, &f)) { printf("No such feed.\n"); return 1; }
        int dropped = feeds_unsubscribe(num);
        if (dropped < 0) { printf("No such feed.\n"); return 1; }
        printf("Forgot feed %u ('%s') and %d occasion(s) it published.\n",
               (unsigned)num, f.id, dropped);
        printf("Number %u is retired - a new subscription gets %u.\n",
               (unsigned)num, (unsigned)feeds_next_num());
        return 0;
    }

    printf("usage: feeds [list\n");
    printf("             | add    <id> <url> [label]   offers occasions only\n");
    printf("             | manage <id> <url> [label]   may also push people\n");
    printf("             | refresh [<num>] [force]     fetch now and say what changed\n");
    printf("             | on <num> | off <num> | forget <num>]\n");
    printf("'force' skips the version/etag short-circuit. It does not override\n");
    printf("the household's switch, and it grants a feed nothing extra.\n");
    return 1;
}

static int cmd_person(int argc, char **argv)
{
    if (argc < 2) {
        printf("card             kind    action           person\n");
        store_list(person_row, NULL);
        printf("Usage: person <uid-hex> <id|->   ('-' = this card names nobody)\n");
        printf("A card with no person is fine - a utility card that just plays a\n");
        printf("sound should not be made to name somebody.\n");
        return 0;
    }
    uint8_t uid[UID_LEN_MAX];
    uint8_t ulen = parse_uid(argv[1], uid);
    if (!ulen) { printf("uid must be 8 or 14 hex chars, e.g. 04A1B2C3\n"); return 1; }

    if (argc >= 3) {
        const char *who = (strcmp(argv[2], "-") == 0) ? "" : argv[2];
        if (store_set_person(uid, ulen, who) != ESP_OK) { printf("Could not save.\n"); return 1; }
    }
    char who[PERSON_ID_LEN] = "";
    store_get_person(uid, ulen, who, sizeof(who));
    printf("%s is for: %s\n", argv[1], who[0] ? who : "(nobody)");
    return 0;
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
#if TRIGGER_USE_RC522
    if (argc >= 2 && strcmp(argv[1], "drop") == 0) {
        rc522_drop();
        printf("reader chip reset - it should be set up again within about 2 s\n");
        return 0;
    }
#endif
    if (argc >= 2 && strcmp(argv[1], "test") != 0) {
        printf("usage: reader test | reader watch [secs] | reader wake reqa|wupa | reader drop\n");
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

// ---------------------------------------------------------------------------
// time-set - hand the device a date, the way a browser will (#62).
//
// Every day boundary drives this product: the midnight pressure reset, the
// first-of-day bonus, the forced today/tomorrow clips, the pending sparkle.
// Testing any of that by WAITING for the calendar is not testing. This makes
// "pretend it is the 30th of October" a one-line command.
//
//   time-set 2026-10-30
//   time-set 2026-10-30 18:30
//   time-set 2026-10-30 18:30 GMT0BST,M3.5.0/1,M10.5.0
// ---------------------------------------------------------------------------
static int cmd_time_set(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: time-set <YYYY-MM-DD> [HH:MM] [posix-tz]\n");
        return 1;
    }
    struct tm tm = { 0 };
    if (sscanf(argv[1], "%d-%d-%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday) != 3) {
        printf("date must be YYYY-MM-DD\n");
        return 1;
    }
    tm.tm_year -= 1900;
    tm.tm_mon  -= 1;
    tm.tm_hour  = 12;      // midday, so applying a timezone can't shift the DATE
    tm.tm_min   = 0;

    int argi = 2;
    if (argc > argi && strchr(argv[argi], ':')) {
        sscanf(argv[argi], "%d:%d", &tm.tm_hour, &tm.tm_min);
        argi++;
    }
    const char *tz = (argc > argi) ? argv[argi] : NULL;

    // mktime() reads TZ, so apply the requested zone BEFORE converting. An
    // hour of drift here would defeat the point of testing a day boundary.
    if (tz && tz[0]) { setenv("TZ", tz, 1); tzset(); }
    else             ntp_apply_tz();

    tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t <= 0) { printf("could not convert that date\n"); return 1; }

    if (!ntp_set_from_epoch((int64_t)t, tz)) {
        printf("declined: the clock is NTP-synced, or the date is out of range.\n");
        printf("  (a browser is refused the same way - NTP always wins)\n");
        return 1;
    }

    struct tm now;
    if (ntp_localtime(&now)) {
        char buf[48];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M %Z", &now);
        printf("clock now : %s\n", buf);
    }
    printf("try       : countdown   (to see what this date does)\n");
    return 0;
}

// ---------------------------------------------------------------------------
// files [dir] | files rm <path> - the storage browser, on the console. Same
// rules as the web routes (fspath.h), deliberately: two sets of rules for one
// filesystem is how the stricter one stops meaning anything.
static int cmd_files(int argc, char **argv)
{
    char full[FSPATH_FULL_MAX];
    const char *why = NULL;

    if (argc >= 2 && strcmp(argv[1], "rm") == 0) {
        if (argc < 3) { printf("usage: files rm <path under my/>\n"); return 1; }
        // Into the bin, exactly as the web delete does - or, for an item already
        // in the bin, gone for good.
        bf_rc_t rc;
        if (strncmp(argv[2], BIN_REL "/", sizeof(BIN_REL)) == 0) {
            rc = bin_delete(argv[2] + sizeof(BIN_REL), &why);
            if (rc == BF_OK) printf("deleted %s for good\n", argv[2]);
        } else {
            char id[BIN_ID_MAX];
            rc = bin_move(argv[2], id, sizeof(id), &why);
            if (rc == BF_OK) printf("moved to the bin as %s  (files restore %s)\n", id, id);
        }
        if (rc != BF_OK) { printf("refused: %s\n", why ? why : "?"); return 1; }
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "restore") == 0) {
        char to[FSPATH_REL_MAX + 2];
        bf_rc_t rc = bin_restore(argv[2], to, sizeof(to), &why);
        if (rc != BF_OK) { printf("refused: %s\n", why ? why : "?"); return 1; }
        printf("restored to %s\n", to);
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "empty") == 0) {
        printf("bin emptied: %d item(s) removed for good\n", bin_empty());
        return 0;
    }
    if (argc >= 3 && (strcmp(argv[1], "flag") == 0 || strcmp(argv[1], "unflag") == 0)) {
        bool on = strcmp(argv[1], "flag") == 0;
        bf_rc_t rc = flag_set(argv[2], on, &why);
        if (rc != BF_OK) { printf("refused: %s\n", why ? why : "?"); return 1; }
        printf("%s %s\n", on ? "flagged" : "unflagged", argv[2]);
        return 0;
    }

    const char *rel = (argc >= 2) ? argv[1] : "";
    fspath_rc_t rc = fspath_check(rel, FSPATH_LIST, full, sizeof(full), &why);
    if (rc != FSPATH_OK) { printf("refused: %s\n", why); return 1; }
    DIR *d = opendir(full);
    if (!d) { printf("no such directory: %s\n", full); return 1; }

    struct dirent *e;
    int n = 0;
    long total = 0;
    while ((e = readdir(d)) != NULL) {
        char path[FSPATH_FULL_MAX + 256];
        snprintf(path, sizeof(path), "%s/%s", full, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) printf("  %-40s   <dir>\n", e->d_name);
        else { printf("  %-40s %8ld\n", e->d_name, (long)st.st_size); total += (long)st.st_size; }
        n++;
    }
    closedir(d);
    printf("%s: %d entr%s, %ld bytes in files\n", full, n, n == 1 ? "y" : "ies", total);
    return 0;
}

// Open lwIP sockets right now: every descriptor in lwIP's range that answers
// fcntl(). lwIP keeps no counter to read, and this is the number
// remote-support.md 13 says to measure before adding a permanent connection.
static int open_sockets(void)
{
    int n = 0;
    for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + CONFIG_LWIP_MAX_SOCKETS; fd++)
        if (fcntl(fd, F_GETFL) >= 0) n++;
    return n;
}

// ---------------------------------------------------------------------------
// volume - the knob as the firmware sees it. The raw reading is updated at the
// start of every clip and while one plays, so turn the knob, tap a card (or
// `play` a clip), then run this.
static int cmd_volume(int argc, char **argv)
{
    (void)argc; (void)argv;
    int raw = -1, vol = 0;
    audio_volume_get(&raw, &vol);
    if (raw < 0) printf("knob      : not read yet (play something first), or no knob\n");
    else         printf("knob raw  : %d of 4095\n", raw);
    printf("volume    : %d of 256%s\n", vol, vol == 0 ? " (silent)" : "");
    return 0;
}

// ---------------------------------------------------------------------------
// whatsnew [reset] - where this device stands on the "what's new" line.
static int cmd_whatsnew(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "reset") == 0) {
        store_set_flag(WHATSNEW_KEY, WHATSNEW_NEVER);
        printf("re-armed: it plays at the next online boot (if the clip is on flash)\n");
    }
    uint8_t heard = store_get_flag(WHATSNEW_KEY, WHATSNEW_NEVER);
    char clip[CD_PATH_MAX];
    bool have = audio_resolve(PROMPT_WHATS_NEW, clip, sizeof(clip));
    if (heard == WHATSNEW_NEVER) printf("heard     : never recorded\n");
    else                         printf("heard     : feature level %u\n", heard);
    printf("firmware  : feature level %d\n", FW_FEATURE_LEVEL);
    printf("owed      : %s\n", (heard == WHATSNEW_NEVER || heard < FW_FEATURE_LEVEL) ? "yes" : "no");
    printf("clip      : %s\n", have ? clip : "NOT on flash - it stays owed until it is");
    return 0;
}

// ---------------------------------------------------------------------------
// dev-date - a pretend "today" for the calendar, on the networked unit that
// time-set refuses. RAM only, it expires, and a reboot ends it (see ntp.h).
static int cmd_dev_date(int argc, char **argv)
{
    bool changed = false;
    if (argc >= 2) {
        bool was = ntp_dev_date_get(NULL, 0, NULL);
        if (strcmp(argv[1], "clear") == 0 || strcmp(argv[1], "off") == 0) {
            ntp_dev_date_clear();
            if (was) { countdown_reset_all(); sounds_occasions_mark_dirty(); changed = true; }
        } else {
            int y = 0, m = 0, d = 0;
            char tail;
            if (sscanf(argv[1], "%4d-%2d-%2d%c", &y, &m, &d, &tail) != 3) {
                printf("usage: dev-date [YYYY-MM-DD [hours] | clear]\n");
                return 1;
            }
            int hours = (argc >= 3) ? atoi(argv[2]) : 0;
            if (!ntp_dev_date_set(y, m, d, hours)) {
                printf("refused: the clock is not set yet, or there is no such date\n");
                return 1;
            }
            countdown_reset_all();
            sounds_occasions_mark_dirty();   // cue-pack windows follow the date too
            changed = true;
        }
    }

    char ymd[11];
    int left = 0;
    if (ntp_dev_date_get(ymd, sizeof(ymd), &left)) {
        printf("dev date  : %s for %d more min - calendar only, the real clock is unchanged\n",
               ymd, (left + 59) / 60);
    } else {
        printf("dev date  : none - the calendar uses the real date\n");
    }
    if (changed) {
        printf("greetings : reset for every band, so the next tap speaks\n");
        printf("try       : countdown due   (the real gate - it spends the greeting)\n");
    }
    return 0;
}

// ---------------------------------------------------------------------------
// www-local - keep a hand-flashed web page instead of the published one.
//
// The page is built into the firmware image and that copy always answers
// (portal.c, "Which copy of the page answers"). This override is how the bench
// iterates on the page without a reflash: while it is on, the page, favicon and
// logo are served from /spiffs/www/ when present, and asset sync leaves www/*
// alone so a hand-copied page is not downloaded back over.
//
// RAM only, so it is gone at the next boot. A dev override that survived a
// reboot would eventually be the reason someone's page never updated, months
// later, on a device nobody suspects.
// ---------------------------------------------------------------------------
static int cmd_www_local(int argc, char **argv)
{
    if (argc >= 2) {
        bool on = (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "1") == 0);
        assets_set_www_local(on);
    }
    if (assets_www_local()) {
        printf("www-local: ON  - serving the page from storage if present, sync keeps it (until reboot)\n");
    } else {
        printf("www-local: off - serving the page built into this firmware\n");
    }
    return 0;
}

// Print an orphan, up to a cap. `ctx` counts what has been shown.
#define AUDIT_SHOW_MAX 12
static void audit_name_orphan(const char *path, size_t bytes, void *ctx)
{
    int *shown = (int *)ctx;
    if (*shown >= AUDIT_SHOW_MAX) { (*shown)++; return; }
    if (*shown == 0) printf("orphans:\n");
    printf("  %-52s %7u bytes\n", path, (unsigned)bytes);
    (*shown)++;
}

// What is actually on this device, versus what it believes. See assets.h.
//
// Reports; never deletes. `remove` stays the only way a file leaves, because an
// audit that tidied up would be an implicit-delete rule reintroduced through a
// path nobody was reviewing as a deletion.
static int cmd_audit(int argc, char **argv)
{
    // `audit retire` - move the orphans aside. Asked for, never automatic, and
    // still only a rename: the bytes stay until the flash is short, and a pack
    // that lists one of them again gets it back without a download.
    if (argc >= 2 && strcmp(argv[1], "retire") == 0) {
        bool all = (argc >= 3 && strcmp(argv[2], "all") == 0);
        size_t bytes = 0;
        int n = assets_retire_orphans(all, &bytes);
        if (n == ASSETS_RETIRE_NO_RECORD)
            printf("refused: the record cannot be read, or lists nothing, so the\n"
                   "orphan list would be the whole bank. See the log.\n");
        else if (n == ASSETS_RETIRE_TOO_MANY)
            printf("refused: more orphans than one run should move. Look at\n"
                   "`audit` first; `audit retire all` if you really mean it.\n");
        else if (n == 0) printf("no orphans to retire\n");
        else printf("retired %d orphan(s), %u bytes, to the bin - recoverable\n"
                    "run `audit` again to see them counted as retired\n",
                    n, (unsigned)bytes);
        return 0;
    }

    // Name the first few, because the count tells you there is a problem and
    // the names are what you need to write the `remove` list that fixes it.
    // Bounded: an audit that dumps two hundred paths into a serial console is
    // an audit nobody reads to the end of.
    int shown = 0;
    assets_audit_t a;
    assets_audit(&a, audit_name_orphan, &shown);
    if (shown) printf("\n");

    size_t total = 0, used = 0;
    esp_littlefs_info("storage", &total, &used);

    printf("files on disk   : %d  (%u bytes)\n", a.on_disk, (unsigned)a.bytes_disk);
    printf("  tracked       : %d\n", a.tracked);
    printf("  protected     : %d  (sys/ and my/ - never removable)\n", a.protected_n);
    printf("  ORPHANS       : %d  (%u bytes)%s\n", a.orphans, (unsigned)a.bytes_orphan,
           a.orphans ? "  <- under pak/, listed by no manifest" : "");
    printf("  untracked     : %d  (%u bytes)  outside pak/ - expected for files\n"
           "                            baked into the flashed image (the page's\n"
           "                            icon and logo). Not a verdict.\n",
           a.untracked, (unsigned)a.bytes_untracked);
    printf("  missing       : %d  (in the record, gone from disk)\n", a.missing);
    printf("  retired       : %d  (%u bytes)  the pack stopped listing them, so\n"
           "                            they were renamed aside: silent, still here,\n"
           "                            and given back free if a pack lists them\n"
           "                            again. Destroyed only when the flash is\n"
           "                            short of room.\n",
           a.retired, (unsigned)a.bytes_retired);

    // The number that nearly bit us. A percentage rather than a raw byte count,
    // because "15448" means nothing at a glance and "94%" means one thing.
    int pct = a.record_max ? (int)((a.record_bytes * 100) / a.record_max) : 0;
    printf("record          : %u of %u bytes (%d%%)",
           (unsigned)a.record_bytes, (unsigned)a.record_max, pct);
    if (pct >= 75) printf("   <- roughly %u more files", (unsigned)((a.record_max - a.record_bytes) / 91));
    printf("\n");

    if (total)
        printf("storage         : %u of %u bytes used (%u%% free)\n",
               (unsigned)used, (unsigned)total,
               (unsigned)(total ? ((total - used) * 100 / total) : 0));

    if (a.orphans) {
        if (shown > AUDIT_SHOW_MAX) printf("  (%d more not shown)\n", shown - AUDIT_SHOW_MAX);
        printf("\n%d orphan(s) - under pak/, listed by no manifest and in no\n"
               "record, so nothing on this device can account for them.\n"
               "Nothing is deleted here, and nothing deletes them: `audit retire`\n"
               "renames them aside, which silences them and keeps the bytes. They\n"
               "come back free if a pack ever lists them again, and are destroyed\n"
               "only when a download needs the room.\n", a.orphans);
    }

    return 0;
}


// ---------------------------------------------------------------------------
// voice - which pack speaks, and when a different one takes over.
//
// The two settings are shown together because they are only meaningful
// together: the order is what a seasonal rule promotes a pack AHEAD of, and
// reading one without the other tells you half the answer.
//
//   voice                          show both, and what they resolve to now
//   voice order <slug,slug>        set the order ('-' clears it)
//   voice season <rules>           set the dated rules ('-' clears them)
//   voice test <MM-DD>             which pack the rules promote on that date
//
// `voice test` is the seasonal half of what `time-set` does for the calendar:
// checking the October rule should not need October, or moving the clock and
// remembering to put it back.
// ---------------------------------------------------------------------------
static int cmd_voice(int argc, char **argv)
{
    device_config_t cfg;
    appcfg_load(&cfg);

    if (argc >= 3 && strcmp(argv[1], "order") == 0) {
        const bool clear = strcmp(argv[2], "-") == 0;
        snprintf(cfg.voice_order, sizeof(cfg.voice_order), "%s", clear ? "" : argv[2]);
        appcfg_save(&cfg);
        media_set_voice_order(cfg.voice_order);
        countdown_set_audio_set(countdown_audio_set());   // re-resolve under the new order
    } else if (argc >= 3 && strcmp(argv[1], "season") == 0) {
        const bool clear = strcmp(argv[2], "-") == 0;
        snprintf(cfg.voice_season, sizeof(cfg.voice_season), "%s", clear ? "" : argv[2]);
        appcfg_save(&cfg);
        countdown_set_voice_season(cfg.voice_season);
        countdown_set_audio_set(countdown_audio_set());
    } else if (argc >= 3 && strcmp(argv[1], "test") == 0) {
        int m = 0, d = 0;
        if (sscanf(argv[2], "%d-%d", &m, &d) != 2) {
            printf("date must be MM-DD\n");
            return 1;
        }
        char who[MEDIA_VOICE_ORDER_LEN];
        countdown_season_at(cfg.voice_season, m * 100 + d, who, sizeof(who));
        printf("On %02d-%02d the rules promote: %s\n", m, d, who[0] ? who : "(nobody)");
        return 0;
    } else if (argc >= 2 && strcmp(argv[1], "preview") == 0) {
        // Heap, not the stack. OCC_SLOT_MAX is 64 and the struct is over a
        // hundred bytes, so the array is ~7.5 KB - more than the console task
        // has, and a stack overflow here would look like a random crash on a
        // read-only command.
        cd_preview_t *p = calloc(OCC_SLOT_MAX, sizeof(cd_preview_t));
        if (!p) { printf("out of memory\n"); return 1; }
        int n = countdown_voice_preview(p, OCC_SLOT_MAX);
        if (n <= 0) { free(p); printf("No occasions.\n"); return 0; }

        printf("%-4s %-18s %-14s %-22s %s\n", "slot", "occasion", "theme", "voice", "why");
        for (int i = 0; i < n; i++) {
            const char *why = p[i].pinned   ? "pinned"
                            : p[i].seasonal ? "season"
                            : p[i].pack[0]  ? "order"
                                            : "NOTHING CARRIES IT";
            printf("%-4d %-18.18s %-14.14s %-22.22s %s\n",
                   p[i].slot, p[i].label, p[i].theme,
                   p[i].pack[0] ? p[i].pack : "(floor only)", why);
        }
        free(p);
        printf("\nThe floor answers for anything with no pack, so those still\n"
               "count - just generically. A theme card overrides all of this\n"
               "for the tap it is tapped on.\n");
        return 0;
    } else if (argc >= 2) {
        printf("usage: voice [order <slugs>|season <rules>|test <MM-DD>|preview]\n");
        return 1;
    }

    printf("voice order : %s\n", cfg.voice_order[0]  ? cfg.voice_order  : "(install order)");
    printf("season rules: %s\n", cfg.voice_season[0] ? cfg.voice_season : "(none)");

    char who[MEDIA_VOICE_ORDER_LEN];
    countdown_season_now(who, sizeof(who));
    printf("today       : %s\n", who[0] ? who : "(no rule applies)");

    printf("packs, preferred first:\n");
    for (int i = 0; ; i++) {
        int num = media_pack_num_pref(i);
        if (num < 0) break;
        char dir[MEDIA_DIR_MAX];
        printf("  %d. pak/%d%s\n", i + 1, num,
               media_pack_dir(num, dir, sizeof(dir)) ? "" : "  (missing)");
    }

    char active[MEDIA_DIR_MAX];
    printf("active theme: %s -> %s\n", countdown_audio_set(),
           media_set_dir(countdown_audio_set(), active, sizeof(active)) ? active : "(floor only)");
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

    // --- card UID assembly (rc522_uid.c) ------------------------------------
    //
    // The reader on this unit answers version 0x00 and has never read a card,
    // so this is the only coverage the cascade logic has. It does not prove the
    // SPI or the timing - nothing without a chip can - but it does prove what
    // the answer bytes are taken to MEAN, which is the half that was written
    // out of the ISO 14443-3 tables rather than measured.
    //
    // The bytes below are real shapes, not invented ones: a MIFARE Classic
    // answers level 1 with its whole UID; an NTAG answers with 0x88 followed by
    // three of its seven, which is the case that used to be stored verbatim.
    printf("\n  card UID assembly (no reader needed):\n");
    {
        struct {
            const char *what;
            uint8_t l1[4], l2[4], sak2;
            bool     has_l2;
            rc522_stage_t want;
            uint8_t  want_len;
            uint8_t  want_uid[7];
        } uc[] = {
            { "4-byte MIFARE",
              {0x04,0xA1,0xB2,0xC3}, {0}, 0x08, false,
              RC522_OK, 4, {0x04,0xA1,0xB2,0xC3} },

            { "7-byte NTAG",
              {0x88,0x04,0xA1,0xB2}, {0xC3,0xD4,0xE5,0xF6}, 0x00, true,
              RC522_OK, 7, {0x04,0xA1,0xB2,0xC3,0xD4,0xE5,0xF6} },

            // The one the old driver got wrong: 0x88 must NOT survive into the
            // stored UID, and the byte after it must not be lost.
            { "7-byte, tag stripped",
              {0x88,0x11,0x22,0x33}, {0x44,0x55,0x66,0x77}, 0x00, true,
              RC522_OK, 7, {0x11,0x22,0x33,0x44,0x55,0x66,0x77} },

            // 10-byte: refused, never truncated into somebody else's card.
            { "10-byte refused (tag)",
              {0x88,0x01,0x02,0x03}, {0x88,0x04,0x05,0x06}, 0x00, true,
              RC522_WOKE, 0, {0} },

            // Same refusal from the other signal, which a malformed card can
            // give without the first.
            { "10-byte refused (SAK)",
              {0x88,0x01,0x02,0x03}, {0x04,0x05,0x06,0x07}, 0x04, true,
              RC522_WOKE, 0, {0} },
        };

        for (unsigned i = 0; i < sizeof(uc)/sizeof(uc[0]); i++, total++) {
            uint8_t uid[7] = {0}, len = 0;
            rc522_stage_t got = rc522_uid_assemble(
                uc[i].l1, uc[i].has_l2 ? uc[i].l2 : NULL, uc[i].sak2, uid, &len);
            bool ok = (got == uc[i].want);
            if (ok && uc[i].want == RC522_OK)
                ok = (len == uc[i].want_len) && memcmp(uid, uc[i].want_uid, len) == 0;

            printf("    %-22s -> ", uc[i].what);
            if (got == RC522_OK) { for (int b = 0; b < len; b++) printf("%02X", uid[b]); }
            else                 printf("refused");
            printf("  %s\n", ok ? "ok" : "FAIL");
            if (ok) pass++;
        }

        // BCC: the checksum that catches a card leaving the field mid-read.
        struct { uint8_t a[5]; bool want; const char *what; } bc[] = {
            { {0x04,0xA1,0xB2,0xC3, 0x04^0xA1^0xB2^0xC3}, true,  "BCC good" },
            { {0x04,0xA1,0xB2,0xC3, 0x00},                false, "BCC bad rejected" },
            { {0x00,0x00,0x00,0x00, 0x00},                true,  "BCC all zero" },
        };
        for (unsigned i = 0; i < sizeof(bc)/sizeof(bc[0]); i++, total++) {
            bool ok = (rc522_bcc_ok(bc[i].a) == bc[i].want);
            printf("    %-22s -> %s\n", bc[i].what, ok ? "ok" : "FAIL");
            if (ok) pass++;
        }

        // And the branch that decides whether to ask for level 2 at all.
        const uint8_t four[4] = {0x04,0xA1,0xB2,0xC3};
        const uint8_t seven[4] = {0x88,0x04,0xA1,0xB2};
        bool br = (!rc522_uid_needs_l2(four)) && rc522_uid_needs_l2(seven);
        printf("    %-22s -> %s\n", "needs-L2 branch", br ? "ok" : "FAIL");
        total++; if (br) pass++;
    }
    printf("\n");

    // The HTTP write guard. String matching where a mistake does not crash but
    // silently ACCEPTS, which is the failure mode worth a permanent test.
    printf("  write guard (Host / Origin matching)\n");
    portal_selftest(&pass, &total);
    printf("\n");

    // The owner list. Parsing whose failures are silent, on a record that is
    // permanent once it is sitting in somebody else's house.
    printf("  owner lists\n");
    occ_owners_selftest(&pass, &total);
    printf("\n");

    // The trip's length, including what an ABSENT NVS key reads back as. The
    // one value on this device whose wrong answer nobody would have noticed
    // until the morning of the trip, in a house with no serial port.
    printf("  trip length (v1 migration)\n");
    appcfg_selftest(&pass, &total);
    printf("\n");

    // And the other half of the same question: an occasion record written by
    // 1.5.0, read through today's struct. Every field appended since has to
    // read back meaning what that record already meant.
    printf("  v1 occasion record\n");
    occ_migration_selftest(&pass, &total);
    printf("\n");

    // And the v1 record the gift really holds ten of.
    printf("  v1 card enrollment\n");
    store_migration_selftest(&pass, &total);
    printf("\n");

    // Which voice answers when two packs carry the same theme. String parsing
    // again, and again the failure is inaudible from outside: the wrong
    // character says the sentence, and no log line reports it.
    printf("  voice order\n");
    media_order_selftest(&pass, &total);
    printf("\n");

    // Where a clip is looked for, and in what order. Paths rather than sounds:
    // the order is inaudible on a complete pack and only shows up on an
    // incomplete one, which is the device you cannot reach.
    printf("  clip search path\n");
    countdown_tier_selftest(&pass, &total);
    printf("\n");

    // And when a different voice takes over. Dates, so the interesting cases -
    // the window that crosses new year, two rules covering one day - are not
    // reachable by waiting for the clock.
    printf("  seasonal voice\n");
    countdown_season_selftest(&pass, &total);
    printf("\n");

    // Animation as content: naming/colour parsing, the anim.json decoration
    // chain, and the show block's precedence over the built-in ladder. Three
    // separate modules (leds.c, sounds.c, countdown.c) because that is where
    // the design put the three questions - binding, precedence, and the
    // distance ladder - and each is testable without the others.
    printf("  animation naming + colour\n");
    leds_anim_selftest(&pass, &total);
    printf("\n");

    printf("  anim.json decoration\n");
    sounds_anim_selftest(&pass, &total);
    printf("\n");

    printf("  show block (script.json)\n");
    countdown_show_selftest(&pass, &total);
    printf("\n");

    printf("  the heard marker\n");
    special_selftest(&pass, &total);
    countdown_sparkle_selftest(&pass, &total);
    printf("\n");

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
    // d->version is FW_VERSION now, not git-describe - PROJECT_VER is set from
    // config.h so the manifest and the binary cannot disagree. That is worth
    // more than the descriptor's old contents, but it left this line printing
    // the firmware version twice, so the commit comes from its own define.
    // A trailing '+' means the tree had uncommitted changes at configure time.
    printf("build     : %s  (%s)\n", MM_GIT_SHA, d->date);
    printf("partition : %s\n", run ? run->label : "?");       // ota_0 / ota_1
    printf("trigger   : %s\n", trigger_source());   // reader, or the button standing in
    if (assets_www_local())                         // only when set: silence means normal
        printf("www-local : ON (page: %s; clears on reboot)\n",
               portal_page_source());
#if WIFI_ENABLE
    device_config_t cfg;
    appcfg_load(&cfg);
    printf("name      : %s\n", cfg.device_name);         // friendly / .local / AP
    printf("device id : %s\n", wifi_device_id());
    printf("network   : %s\n", cfg.wifi_ssid[0] ? cfg.wifi_ssid : "(none configured)");
    printf("wifi      : %s\n", wifi_is_connected() ? "connected" : "not connected");
    if (!wifi_is_connected()) {
        // The reason, on the line where somebody already is. A failure that
        // only prints during boot has scrolled away by the time anyone looks.
        const wifi_diag_t *d = wifi_diag();
        if (d->attempts)
            printf("wifi why  : %d (%s)%s   - `wifi-diag` for the rest\n",
                   d->reason, wifi_reason_name(d->reason),
                   d->scanned ? (d->ssid_seen ? ", network was on air"
                                              : ", network NOT SEEN in scan") : "");
    }
#endif
    struct tm tm;
    if (ntp_localtime(&tm)) {
        char buf[64];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &tm);
        printf("time      : %s\n", buf);
    } else {
        printf("time      : not synced\n");
    }
    {
        char dev[11];
        int left = 0;
        if (ntp_dev_date_get(dev, sizeof(dev), &left))
            printf("dev date  : %s (%d min left) - the date above is the calendar's, not the real clock\n",
                   dev, (left + 59) / 60);
    }
    printf("sockets   : %d of %d open\n", open_sockets(), CONFIG_LWIP_MAX_SOCKETS);
    // Heap: the MP3 decoder and any future clip caching live here, and the
    // low-water mark is the number that actually matters - a comfortable
    // "free now" can still hide a near-miss during a burst.
    printf("heap      : %u free, %u low-water, %u largest block\n",
           (unsigned)heap_int_free(),
           (unsigned)heap_int_lowwater(),
           (unsigned)heap_int_largest());
    // PSRAM is a separate pool: the heap line above is internal RAM only.
    // "none found" on an image built with PSRAM means the module lacks it or
    // the die failed its boot test - the device still runs, internal-only.
#if CONFIG_SPIRAM
    if (esp_psram_is_initialized())
        printf("psram     : %u free of %u, %u low-water, %u largest block\n",
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
               (unsigned)esp_psram_get_size(),
               (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    else
        printf("psram     : none found\n");
#else
    printf("psram     : off in this build\n");
#endif

    // The two stores that can fill, reported together because they fill for
    // different reasons and the answer to "is there room for this?" was until
    // now arithmetic on a datasheet rather than something the device would say.
    // NVS counts 32-byte ENTRIES, not bytes - printed as entries so the number
    // means what NVS means by it.
    {
        size_t fs_used = 0, fs_total = 0;
        if (esp_littlefs_info("storage", &fs_total, &fs_used) == ESP_OK)
            printf("storage   : %u of %u bytes used (%u%% free)\n",
                   (unsigned)fs_used, (unsigned)fs_total,
                   fs_total ? (unsigned)(100u - (100u * fs_used / fs_total)) : 0u);

        nvs_stats_t ns;
        if (nvs_get_stats(NULL, &ns) == ESP_OK)
            printf("nvs       : %u of %u entries used (%u%% free, %u namespaces)\n",
                   (unsigned)ns.used_entries, (unsigned)ns.total_entries,
                   ns.total_entries ? (unsigned)(100u * ns.free_entries / ns.total_entries) : 0u,
                   (unsigned)ns.namespace_count);
    }

    // The confirmation channel, on the line where somebody with a cable already
    // is - the same two facts telemetry carries to the one device that has no
    // cable (docs/upgrade-staging.md §5). `layouts` is the set of tree shapes
    // on flash; `pack` is the receipt of the last CLEAN sync, never the version
    // last seen, so a half-finished pack shows here as the previous one.
    {
        assets_receipt_t rc;
        assets_receipt(&rc);
        if (!rc.readable) {
            printf("layouts   : unknown - installed.json could not be read\n");
            printf("pack      : unknown - installed.json could not be read\n");
        } else {
            char set[40] = "";
            for (int l = 1; l <= ASSETS_LAYOUT_MAX; l++)
                if (rc.layouts & ASSETS_LAYOUT_BIT(l))
                    snprintf(set + strlen(set), sizeof(set) - strlen(set), "%s%d", set[0] ? "+" : "", l);
            printf("layouts   : %s (mask %u; this image carries %d)\n",
                   set[0] ? set : "none", rc.layouts, STORAGE_LAYOUT);
            if (rc.version[0]) {
                printf("pack      : %s applied", rc.version);
                if (rc.layout) printf(" (claims layout %d)", rc.layout);
                printf("\n");
            } else {
                printf("pack      : none - no clean sync has been recorded\n");
            }
        }
    }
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
    cli_show_seq(paths, n, ANIM_PULSE, 0);
    return 0;
}

// `anim`                    -> the loaded cue table: id, animation, colour -
//                              what pak/<n>/anim.json actually decorated,
//                              provable without a card in hand.
// `anim play <name> [#rgb]` -> run one animation directly, optionally with a
//                              colour, for the fallback path when a bench
//                              pack sync is too deep to set up: proves the
//                              name parser and the colour threading even with
//                              nothing installed to bind them to a cue.
static int cmd_anim(int argc, char **argv)
{
    // The brownout cap. Read it with no argument, clear it with "clear", or set
    // a ceiling by hand. Worth having on the CLI rather than only in the boot
    // log because the question a support session actually asks is "why is this
    // one dimmer than mine", and the answer has to be one line away.
    if (argc >= 2 && strcmp(argv[1], "bodcap") == 0) {
        if (argc >= 3) {
            int v = (strcmp(argv[2], "clear") == 0) ? 0 : atoi(argv[2]);
            if (v < 0 || v > 255) { printf("cap must be 0-255, or \"clear\"\n"); return 1; }
            leds_brownout_set_cap((uint8_t)v);
        }
        uint8_t cap = leds_brownout_cap();
        if (cap) printf("brownout cap: %u/255 (latched - this unit has browned out)\n", cap);
        else     printf("brownout cap: none\n");
        return 0;
    }

    // Which way is up, for the sleepy wave. Two aids, because this is set down
    // a phone line as often as at a bench: the marker lights ONE pixel at the
    // configured bottom, so the question is "is the lit one at the bottom?"
    // rather than "does the wave look right?".
    if (argc >= 2 && strcmp(argv[1], "bottom") == 0) {
        device_config_t cfg;
        appcfg_load(&cfg);
        if (argc >= 3) {
            cfg.ring_bottom = atoi(argv[2]);
            appcfg_save(&cfg);
            leds_set_ring_bottom(cfg.ring_bottom);
        }
        printf("ring bottom: index %d of %d\n", cfg.ring_bottom, cfg.ring_leds);
        printf("showing the marker for 5 s - it should be at the bottom centre\n");
        leds_acquire();
        leds_bottom_marker();
        vTaskDelay(pdMS_TO_TICKS(5000));
        leds_fade_out();
        leds_release();
        return 0;
    }

    // The sleepy wave itself, without waiting for 11 p.m. `sleepy splash`
    // throws a tap's worth of water up the sides.
    if (argc >= 2 && strcmp(argv[1], "sleepy") == 0) {
        bool splash  = (argc >= 3 && strcmp(argv[2], "splash") == 0);
        bool pending = (argc >= 3 && strcmp(argv[2], "pending") == 0);
        printf("sleepy wave for 8 s%s%s\n",
               splash ? ", splashing" : "", pending ? ", with a sparkle" : "");
        leds_acquire();
        if (splash) leds_sleepy_splash();
        for (int i = 0; i < 8000 / FRAME_DELAY_MS; i++) {
            leds_sleepy_step(pending);
            vTaskDelay(pdMS_TO_TICKS(FRAME_DELAY_MS));
        }
        leds_fade_out();
        leds_release();
        return 0;
    }

    if (argc >= 2 && strcmp(argv[1], "play") == 0) {
        if (argc < 3) { printf("usage: anim play <name> [#RRGGBB]\n"); return 1; }
        int id = anim_from_name(argv[2]);
        if (id < 0) { printf("'%s' is not a known animation name\n", argv[2]); return 1; }
        uint32_t rgb = 0;
        if (argc >= 4 && !leds_parse_color(argv[3], &rgb)) {
            printf("'%s' is not a #RRGGBB colour\n", argv[3]);
            return 1;
        }
        printf("playing %s%s%s\n", anim_name((anim_id_t)id),
               rgb ? " colour " : "", rgb ? argv[3] : "");
        leds_acquire();
        leds_play_rgb((anim_id_t)id, rgb);
        leds_sustain_step_rgb((anim_id_t)id, rgb);   // one frame, so a solid
        vTaskDelay(pdMS_TO_TICKS(1500));             // landing colour holds
        leds_fade_out();                              // long enough to see it
        leds_release();
        return 0;
    }

    printf("%-16s %-10s %s\n", "cue", "anim", "colour");
    int n = sound_count();
    for (int i = 0; i < n; i++) {
        const char *path = sound_path(i);
        anim_id_t   a    = sound_anim(path);
        uint32_t    rgb  = sound_rgb(path);
        char colour[10] = "-";
        if (rgb) snprintf(colour, sizeof(colour), "#%06lX", (unsigned long)rgb);
        // The path only for a re-costumed cue: WHICH open pack won is the
        // question there, and the id alone cannot answer it.
        printf("%-16s %-10s %-8s%s%s\n", sound_id(i), anim_name(a), colour,
               sound_is_occasion(i) ? "  <- occasion pack " : "",
               sound_is_occasion(i) ? path : "");
    }
    if (n == 0) printf("(no cues found)\n");
    const char *live = sounds_occasion_packs();
    printf("occasion packs: %s\n", live[0] ? live : "(none open)");
    for (int p = 0; p < sound_pool_count(); p++)
        printf("pool: %s\n", sound_pool_path(p));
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

// ---------------------------------------------------------------------------
// remote - docs/remote-support.md / support/PROTOCOL.md. USB-only, on
// purpose: remote_router.c keeps "remote" off its own allowlist independent
// of this, so an operator can never reach these through the socket this
// command configures. Never prints the secret.
// ---------------------------------------------------------------------------
static int cmd_remote(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "url") == 0 && argc >= 3) {
        remote_cli_set_url(argv[2]);
        printf("Remote support url set. Reboot (or re-provision) to connect with it.\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "secret") == 0 && argc >= 3) {
        if (strlen(argv[2]) != 64) {
            printf("secret must be exactly 64 lower-case hex characters (32 bytes)\n");
            return 1;
        }
        remote_cli_set_secret_hex(argv[2]);
        printf("Remote support secret set (not printed here or ever).\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "policy") == 0 && argc >= 3) {
        if (strcmp(argv[2], "on") == 0)       { remote_cli_set_policy(1); printf("Policy: on.\n"); }
        else if (strcmp(argv[2], "off") == 0) { remote_cli_set_policy(0); printf("Policy: off - no socket at all.\n"); }
        else { printf("Usage: remote policy off|on\n"); return 1; }
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "audit") == 0) {
        int n = (argc >= 3) ? atoi(argv[2]) : 0;
        remote_cli_audit_dump(n);
        return 0;
    }
    if (argc >= 2) {
        printf("Usage: remote                    (show state)\n");
        printf("       remote url <ws(s)://host>\n");
        printf("       remote secret <64hex>\n");
        printf("       remote policy off|on\n");
        printf("       remote audit [n]          (session/command history, from disk)\n");
        return 1;
    }
    remote_cli_status();
    return 0;
}

// log [lines] - USB: unrestricted history from the ring remote_log.c keeps
// (installed only when remote support is built in). Remote: same command,
// gated by session + the router allowlist + audited, same as everything else
// this channel can run.
static int cmd_log(int argc, char **argv)
{
    int n = (argc >= 2) ? atoi(argv[1]) : 0;
    remote_log_dump(n);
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
    const esp_console_cmd_t anim_cmd = {
        .command = "anim",
        .help    = "Cue table, play one, the sleepy wave, or set the ring's bottom",
        .hint    = "[play <name> [#RRGGBB] | sleepy [splash|pending] | bottom [n] | bodcap [n|clear]]",
        .func    = &cmd_anim,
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
        .hint    = "[list | set <slot> <id> <date> <lead> [label] | clear <slot> | owners <slot> <mom,dad|-> | group <slot> <name|->]",
        .func    = &cmd_occasion,
    };
    const esp_console_cmd_t taplog_cmd = {
        .command = "taplog",
        .help    = "What this reader did, kept here and sent nowhere",
        .hint    = "[count|clear]",
        .func    = &cmd_taplog,
    };
    const esp_console_cmd_t chan_cmd = {
        .command = "channel",
        .help    = "Which OTA channel this unit follows: stable or beta",
        .hint    = "[stable|beta|stable-url <u>|beta-url <u>]",
        .func    = &cmd_channel,
    };
    const esp_console_cmd_t tlm_cmd = {
        .command = "telemetry",
        .help    = "What the device reports about itself, where it goes, and the switch",
        .hint    = "[on|off|send|reset]",
        .func    = &cmd_telemetry,
    };
    const esp_console_cmd_t calls_cmd = {
        .command = "calls",
        .help    = "What the voice calls somebody - several names, rotated",
        .hint    = "<person> [add|poss|del|clear ...]",
        .func    = &cmd_calls,
    };
    const esp_console_cmd_t people_cmd = {
        .command = "people",
        .help    = "The household's people: names, birthdays, what they may be called",
        .hint    = "[add|born|reg|alias|del <id> ...]",
        .func    = &cmd_people,
    };
    const esp_console_cmd_t feeds_cmd = {
        .command = "feeds",
        .help    = "The calendars this device follows, and what they published",
        .hint    = "[list | add|manage <id> <url> [label] | refresh [<num>] [force] "
                   "| on|off|forget <num>]",
        .func    = &cmd_feeds,
    };
    const esp_console_cmd_t person_cmd = {
        .command = "person",
        .help    = "Show or set who each card is for (drives \"your\" vs \"Joe's\")",
        .hint    = "[<uid-hex> <person|->]",
        .func    = &cmd_person,
    };
    const esp_console_cmd_t trip_cmd = {
        .command = "trip",
        .help    = "Show or set what slot 0 is called and its emoji",
        .hint    = "[label <text> | icon <emoji>]",
        .func    = &cmd_trip,
    };
    const esp_console_cmd_t special_cmd = {
        .command = "special",
        .help    = "What the pack marked worth waiting for, and what has been heard",
        .hint    = "[forget]",
        .func    = &cmd_special,
    };
    const esp_console_cmd_t needhelp_cmd = {
        .command = "needhelp",
        .help    = "Force the 'I need a hand' state, to hear it without breaking a pack",
        .hint    = "[on [version] | off]",
        .func    = &cmd_needhelp,
    };
    const esp_console_cmd_t assetsurl_cmd = {
        .command = "assets-url",
        .help    = "Show or set the audio pack per channel ('none' clears one)",
        .hint    = "[beta] [<url>|none]",
        .func    = &cmd_assets_url,
    };
    const esp_console_cmd_t voice_cmd = {
        .command = "voice",
        .help    = "Which pack speaks, and when a different one takes over",
        .hint    = "[order <slugs>|season <rules>|test <MM-DD>|preview]",
        .func    = &cmd_voice,
    };
    const esp_console_cmd_t countdown_cmd = {
        .command = "countdown",
        .help    = "Days to the trip; 'countdown <days>' force-plays that tier",
        .hint    = "[<days> [span] | due [uid] | why | script [theme [pack]]]",
        .func    = &cmd_countdown,
    };
    const esp_console_cmd_t reader_cmd = {
        .command = "reader",
        .help    = "Measure the card reader (scripted test, or a raw watch)",
        .hint    = "[test | watch [secs] | wake reqa|wupa]",
        .func    = &cmd_reader,
    };
    const esp_console_cmd_t timeset_cmd = {
        .command = "time-set",
        .help    = "Set the clock (and optionally the timezone) - for testing dates",
        .hint    = "<YYYY-MM-DD> [HH:MM] [posix-tz]",
        .func    = &cmd_time_set,
    };
    const esp_console_cmd_t volume_cmd = {
        .command = "volume",
        .help    = "The volume knob's raw reading and the volume it maps to",
        .func    = &cmd_volume,
    };
    const esp_console_cmd_t whatsnew_cmd = {
        .command = "whatsnew",
        .help    = "Whether the once-per-feature-release 'what's new' line is owed",
        .hint    = "[reset]",
        .func    = &cmd_whatsnew,
    };
    const esp_console_cmd_t files_cmd = {
        .command = "files",
        .help    = "Browse storage; bin, restore or flag files (same rules as the web browser)",
        .hint    = "[dir] | rm <path> | restore <id> | empty | flag|unflag <path>",
        .func    = &cmd_files,
    };
    const esp_console_cmd_t devdate_cmd = {
        .command = "dev-date",
        .help    = "Pretend today is another date, for the calendar only (RAM, expires)",
        .hint    = "[YYYY-MM-DD [hours] | clear]",
        .func    = &cmd_dev_date,
    };
    const esp_console_cmd_t wwwlocal_cmd = {
        .command = "www-local",
        .help    = "Serve the web page from storage instead of the built-in copy (dev only)",
        .hint    = "[on|off]",
        .func    = &cmd_www_local,
    };
    const esp_console_cmd_t audit_cmd = {
        .command = "audit",
        .help    = "What is on the filesystem vs what the device thinks; `audit retire` bins the orphans",
        .hint    = "[retire [all]]",
        .func    = &cmd_audit,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&audit_cmd));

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
    const esp_console_cmd_t wifiscan_cmd = {
        .command = "wifi-scan",
        .help    = "List the 2.4 GHz networks on air (optionally: wifi-scan <ssid>)",
        .func    = &cmd_wifi_scan,
    };
    const esp_console_cmd_t wifidiag_cmd = {
        .command = "wifi-diag",
        .help    = "Why the last Wi-Fi join succeeded or failed",
        .func    = &cmd_wifi_diag,
    };
    const esp_console_cmd_t wifirep_cmd = {
        .command = "wifi-report",
        .help    = "Show the Wi-Fi report the setup page serves; `wifi-report save` writes it",
        .func    = &cmd_wifi_report,
    };
    const esp_console_cmd_t wifitry_cmd = {
        .command = "wifi-try",
        .help    = "Test-join a network without saving: wifi-try <ssid> [password]",
        .func    = &cmd_wifi_try,
    };
    const esp_console_cmd_t wifiset_cmd = {
        .command = "wifi-set",
        .help    = "Save Wi-Fi credentials and reboot to join: wifi-set <ssid> [password]",
        .hint    = "<ssid> [password]",
        .func    = &cmd_wifi_set,
    };
#endif
    ESP_ERROR_CHECK(esp_console_cmd_register(&forget));
    ESP_ERROR_CHECK(esp_console_cmd_register(&factory));
    ESP_ERROR_CHECK(esp_console_cmd_register(&time_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&status_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&play_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&cheeky_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&anim_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&fetch_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&update_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&otaurl_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&updatenow_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&syncmedia_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&assetsurl_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&audioset_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&occasion_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&taplog_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&chan_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&tlm_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&calls_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&people_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&feeds_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&person_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&trip_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&special_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&needhelp_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&countdown_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&reader_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&timeset_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&devdate_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&files_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&whatsnew_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&volume_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&wwwlocal_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&voice_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&selftest_cmd));
#if WIFI_ENABLE
    ESP_ERROR_CHECK(esp_console_cmd_register(&updatemode_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&setname_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&wifiscan_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&wifidiag_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&wifitry_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&wifiset_cmd));
    ESP_ERROR_CHECK(esp_console_cmd_register(&wifirep_cmd));

    const esp_console_cmd_t remote_cmd = {
        .command = "remote",
        .help    = "Remote support: show state, or set url/secret/policy (USB only)",
        .hint    = "[url <ws(s)://host> | secret <64hex> | policy off|on]",
        .func    = &cmd_remote,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&remote_cmd));

    const esp_console_cmd_t log_cmd = {
        .command = "log",
        .help    = "Show recent log history (from the remote-support ring)",
        .hint    = "[lines]",
        .func    = &cmd_log,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&log_cmd));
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
    // 6 KB, not 3. This task runs cli_start(), which builds every registered
    // command as a local esp_console_cmd_t before handing it to the console -
    // so the stack requirement grows with the COMMAND LIST, quietly, and the
    // failure mode when it overflows is not a compile error or a bad command:
    // it is a device that reboot-loops the moment a USB cable is plugged in,
    // because that is what starts this task. Adding a fourth Wi-Fi diagnostic
    // command was enough to cross it. Sized with room for the next few.
    xTaskCreate(cli_wait_task, "cli_wait", 6144, NULL, 2, NULL);
}
