#include "netdiag.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "wifi.h"
#include "appcfg.h"
#include "ntp.h"
#include "config.h"

static const char *TAG = "netdiag";

// Under sys/ deliberately. assets.c protects that directory BY PLACE rather
// than by a list of names, so an audio pack install can never delete this -
// and the one moment this file matters is the moment after something went
// wrong. media.c's "next-pack" already lives here for the same reason.
#define REPORT_PATH "/spiffs/sys/wifi-last.txt"
#define REPORT_TMP  "/spiffs/sys/wifi-last.tmp"

#define REPORT_MAX 3072

int netdiag_render(char *out, size_t sz)
{
    if (!out || sz == 0) return 0;

    const wifi_diag_t *d = wifi_diag();
    device_config_t cfg;
    appcfg_load(&cfg);

    // When the failure happened. On the device this is written for there is
    // very often no clock at all - it never reached the internet, which is the
    // whole complaint - so say so rather than printing 1970 and letting a
    // reader quietly conclude the report is junk. Uptime still orders events.
    char when[64];
    struct tm tm;
    if (ntp_localtime_real(&tm)) {
        strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S %Z", &tm);
    } else {
        snprintf(when, sizeof(when), "clock never set; %llu s after power-on",
                 (unsigned long long)(esp_timer_get_time() / 1000000));
    }

    const char *air;
    if (!d->scanned)             air = "no scan was run";
    else if (d->ssid_seen)       air = "YES";
    else if (d->aps_seen == 0)   air = "NO - and no other network was found either";
    else                         air = "NO - it was not on the air";

    int n = snprintf(out, sz,
        "MagicMaker Wi-Fi report\n"
        "-----------------------\n"
        "device    : %s (%s)\n"
        "firmware  : %s (%s)\n"
        "when      : %s\n"
        "\n"
        "network   : %s\n"
        "found?    : %s\n",
        cfg.device_name, wifi_device_id(),
        FW_VERSION, MM_GIT_SHA,
        when,
        d->ssid[0] ? d->ssid : (cfg.wifi_ssid[0] ? cfg.wifi_ssid : "(none set)"),
        air);

    if (d->scanned && d->ssid_seen && n > 0 && (size_t)n < sz)
        n += snprintf(out + n, sz - n,
                      "signal    : %d dBm on channel %d\n"
                      "security  : %s, pairwise %s, group %s\n",
                      d->rssi, d->channel,
                      wifi_auth_name(d->authmode),
                      wifi_cipher_name(d->pairwise), wifi_cipher_name(d->group));

    if (n > 0 && (size_t)n < sz)
        n += snprintf(out + n, sz - n,
            "tries     : %d\n"
            "error     : %d (%s)\n"
            "got an IP : %s\n"
            "\n"
            "most likely: %s\n",
            d->attempts,
            d->reason, wifi_reason_name(d->reason),
            d->got_ip ? "yes" : "no",
            wifi_diag_verdict());

    // What WE asked for. Without it the reader states the AP's terms and stays
    // silent about its own, which makes "is this a security mismatch?"
    // unanswerable from the report - the one question it is most often asked.
    //
    // Static text on purpose. Every line here is a compile-time or
    // set-once-per-join fact, so it cannot drift from what the device did, and
    // it costs nothing to be certain of.
    if (n > 0 && (size_t)n < sz)
        n += snprintf(out + n, sz - n,
            "\nwhat this reader offered\n"
            "  minimum security : WPA2. (Asked as \"any\", but the driver raises it\n"
            "                     to WPA2 whenever the password is 8 characters or\n"
            "                     more - which is why an old WPA/TKIP-only network\n"
            "                     is refused, with error 211.)\n"
            "  WPA3 (SAE)       : supported, including hash-to-element\n"
            "  management frames: capable, not required (so a WPA2/WPA3 network\n"
            "                     may pick either)\n"
            "  scan             : all channels, strongest access point first\n"
            "  bands            : 2.4 GHz only - this radio has no 5 GHz\n");

    const char *scan = wifi_scan_text();
    if (scan && scan[0] && n > 0 && (size_t)n < sz)
        n += snprintf(out + n, sz - n,
            "\nnetworks in range (2.4 GHz only - this reader has no 5 GHz):\n%s",
            scan);

    if (n < 0) n = 0;
    if ((size_t)n >= sz) n = (int)sz - 1;
    out[n] = '\0';
    return n;
}

bool netdiag_load(char *out, size_t sz)
{
    if (!out || sz == 0) return false;
    FILE *f = fopen(REPORT_PATH, "r");
    if (!f) return false;
    size_t got = fread(out, 1, sz - 1, f);
    fclose(f);
    out[got] = '\0';
    return got > 0;
}

void netdiag_save(void)
{
    char *now = malloc(REPORT_MAX);
    if (!now) return;
    netdiag_render(now, REPORT_MAX);

    // Unchanged? Don't write. A reader that fails the same way every morning
    // would otherwise rewrite this file every morning for years, to say a thing
    // it already said.
    char *was = malloc(REPORT_MAX);
    if (was) {
        bool same = netdiag_load(was, REPORT_MAX) && strcmp(was, now) == 0;
        free(was);
        if (same) { free(now); return; }
    }

    // Temp-then-rename: a power cut mid-write would otherwise leave a truncated
    // report on screen, which is worse than no report - it looks like an answer.
    FILE *f = fopen(REPORT_TMP, "w");
    if (!f) { ESP_LOGW(TAG, "cannot write %s", REPORT_TMP); free(now); return; }
    size_t len = strlen(now);
    bool ok = fwrite(now, 1, len, f) == len;
    fclose(f);
    free(now);

    if (!ok) { remove(REPORT_TMP); return; }
    remove(REPORT_PATH);                    // rename() will not clobber on LittleFS
    if (rename(REPORT_TMP, REPORT_PATH) != 0) {
        ESP_LOGW(TAG, "cannot rename into %s", REPORT_PATH);
        remove(REPORT_TMP);
        return;
    }
    ESP_LOGI(TAG, "Wi-Fi report saved - readable from the setup page after a reboot");
}

bool netdiag_have(void)
{
    if (wifi_diag()->attempts > 0) return true;
    // Setup mode: no join was tried, but a scan ran on the way in and that IS
    // the report there. Without this the section would be hidden on the one
    // screen it was built for.
    if (wifi_diag()->scanned) return true;
    struct stat st;
    return stat(REPORT_PATH, &st) == 0 && st.st_size > 0;
}

int netdiag_report(char *out, size_t sz)
{
    // A join was attempted this boot: that is the live truth and it outranks
    // anything on disk.
    if (wifi_diag()->attempts > 0) return netdiag_render(out, sz);

    const wifi_diag_t *d = wifi_diag();
    int n = 0;

    // Setup mode. Nothing was joined - that is what setup mode IS - but the
    // radio had a look around on its way to raising the access point, and that
    // look is often the entire answer. Put it FIRST: it describes the house as
    // it is right now, while the saved report below describes a previous boot
    // and may be days old.
    if (d->scanned) {
        n = snprintf(out, sz,
            "What this reader can see right now\n"
            "----------------------------------\n"
            "looking for : %s\n"
            "found?      : %s\n",
            d->ssid[0] ? d->ssid : "(no network saved yet)",
            d->ssid_seen ? "YES" : (d->aps_seen ? "NO - it is not on the air"
                                                : "NO - and nothing else is either"));

        if (d->ssid_seen && n > 0 && (size_t)n < sz)
            n += snprintf(out + n, sz - n,
                          "signal      : %d dBm on channel %d\n"
                          "security    : %s, pairwise %s, group %s\n",
                          d->rssi, d->channel,
                          wifi_auth_name(d->authmode),
                          wifi_cipher_name(d->pairwise), wifi_cipher_name(d->group));

        const char *scan = wifi_scan_text();
        if (scan && scan[0] && n > 0 && (size_t)n < sz)
            n += snprintf(out + n, sz - n,
                "\nnetworks in range (2.4 GHz only - this reader has no 5 GHz):\n%s",
                scan);

        if (n < 0) n = 0;
        if ((size_t)n >= sz) { out[sz - 1] = '\0'; return (int)sz - 1; }
    }

    // Then whatever the last failure was, if one was ever written down.
    if ((size_t)n + 64 < sz) {
        char *tail = out + n;
        size_t room = sz - n;
        int hdr = n ? snprintf(tail, room, "\n\nThe last time it could not join\n"
                                           "-------------------------------\n") : 0;
        if (hdr > 0 && (size_t)hdr < room) {
            if (netdiag_load(tail + hdr, room - hdr)) return n + hdr + (int)strlen(tail + hdr);
            tail[0] = '\0';                 // nothing saved: drop the header again
            return n;
        }
        if (!n && netdiag_load(out, sz)) return (int)strlen(out);
    }

    if (n) return n;
    return snprintf(out, sz, "No Wi-Fi problem has been recorded on this reader.\n");
}
