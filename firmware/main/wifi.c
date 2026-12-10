#include "wifi.h"
#include "ssidmatch.h"
#include "esp_timer.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "mdns.h"
#include "dhcpserver/dhcpserver.h"
#include "config.h"

static const char *TAG = "wifi";

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static EventGroupHandle_t s_events;
static esp_netif_t *s_ap_netif  = NULL;
static bool     s_inited    = false;
static bool     s_connected = false;
static int      s_retries   = 0;
static volatile bool s_ap_join_pending = false;   // a client just joined the SoftAP
static bool     s_ever_connected = false;         // got an IP at least once this boot
static bool     s_keep_retrying  = false;         // provisioned-but-offline: retry forever
static bool     s_switching      = false;         // leaving one network for another, on purpose
static bool     s_started        = false;         // esp_wifi_start() has been called
static volatile bool s_settling  = false;         // radio starting: see wifi_radio_settling()
static int64_t  s_settling_since = 0;             // esp_timer_get_time() when it was set
static int64_t  s_settled_us     = 0;             // ... and when the ramp last finished
static char     s_mdns_host[32] = { 0 };          // actual advertised <host> (no .local)
static wifi_diag_t s_diag;                        // see wifi.h
static char     s_scan_txt[1024];                 // last scan, as pasteable text
#define STA_MAX_RETRY 5

// ---------------------------------------------------------------------------
// Names for the numbers
//
// The reason code is the whole diagnosis and it arrives as a bare integer. A
// log line reading "reason 15" is the same amount of help as no log line at
// all to anyone reading it over the phone, and this device's failures happen
// in other people's houses.
// ---------------------------------------------------------------------------
const char *wifi_reason_name(int reason)
{
    switch (reason) {
    case 0:                                     return "none";
    case WIFI_REASON_UNSPECIFIED:               return "unspecified";
    case WIFI_REASON_AUTH_EXPIRE:               return "auth expired";
    case WIFI_REASON_AUTH_LEAVE:                return "deauthenticated by AP";
    case WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY:return "disassociated (idle)";
    case WIFI_REASON_ASSOC_TOOMANY:             return "AP full (too many clients)";
    case WIFI_REASON_ASSOC_LEAVE:               return "disassociated by AP";
    case WIFI_REASON_ASSOC_NOT_AUTHED:          return "associated but not authenticated";
    case WIFI_REASON_IE_INVALID:                return "invalid IE";
    case WIFI_REASON_MIC_FAILURE:               return "MIC failure";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:    return "4-way handshake timeout (usually a wrong password)";
    case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT:  return "group key update timeout";
    case WIFI_REASON_IE_IN_4WAY_DIFFERS:        return "IE differs in 4-way handshake";
    case WIFI_REASON_GROUP_CIPHER_INVALID:      return "group cipher rejected";
    case WIFI_REASON_PAIRWISE_CIPHER_INVALID:   return "pairwise cipher rejected";
    case WIFI_REASON_AKMP_INVALID:              return "AKM rejected (security mismatch)";
    case WIFI_REASON_UNSUPP_RSN_IE_VERSION:     return "unsupported RSN IE version";
    case WIFI_REASON_INVALID_RSN_IE_CAP:        return "invalid RSN capabilities (often PMF mismatch)";
    case WIFI_REASON_802_1X_AUTH_FAILED:        return "802.1X auth failed";
    case WIFI_REASON_CIPHER_SUITE_REJECTED:     return "cipher suite rejected";
    case WIFI_REASON_TIMEOUT:                   return "timeout";
    case WIFI_REASON_INVALID_PMKID:             return "invalid PMKID";
    case WIFI_REASON_BEACON_TIMEOUT:            return "beacon timeout (AP went away / out of range)";
    case WIFI_REASON_NO_AP_FOUND:               return "no AP found with that SSID";
    case WIFI_REASON_AUTH_FAIL:                 return "authentication failed";
    case WIFI_REASON_ASSOC_FAIL:                return "association failed";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:         return "handshake timeout";
    case WIFI_REASON_CONNECTION_FAIL:           return "connection failed";
    case WIFI_REASON_ROAMING:                   return "roaming";
    case WIFI_REASON_SA_QUERY_TIMEOUT:          return "SA query timeout";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
                                                return "AP found, but its security is one we can't do";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
                                                return "AP found, but weaker than our authmode threshold";
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
                                                return "AP found, but weaker than our RSSI threshold";
    default:                                    return "(unlisted)";
    }
}

const char *wifi_auth_name(int authmode)
{
    switch (authmode) {
    case WIFI_AUTH_OPEN:            return "open";
    case WIFI_AUTH_WEP:             return "WEP";
    case WIFI_AUTH_WPA_PSK:         return "WPA";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2";
    case WIFI_AUTH_ENTERPRISE:      return "WPA2-Enterprise";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3";
    case WIFI_AUTH_WAPI_PSK:        return "WAPI";
    case WIFI_AUTH_OWE:             return "OWE";
    case WIFI_AUTH_WPA3_ENT_192:    return "WPA3-Ent-192";
    case WIFI_AUTH_WPA3_EXT_PSK:    return "WPA3-ext";
    case WIFI_AUTH_WPA3_EXT_PSK_MIXED_MODE: return "WPA3-ext-mixed";
    case WIFI_AUTH_DPP:             return "DPP";
    case WIFI_AUTH_WPA3_ENTERPRISE: return "WPA3-Enterprise";
    case WIFI_AUTH_WPA2_WPA3_ENTERPRISE: return "WPA2/WPA3-Enterprise";
    case WIFI_AUTH_WPA_ENTERPRISE:  return "WPA-Enterprise";
    default:                        return "?";
    }
}

const char *wifi_cipher_name(int c)
{
    switch (c) {
    case WIFI_CIPHER_TYPE_NONE:       return "none";
    case WIFI_CIPHER_TYPE_WEP40:      return "WEP40";
    case WIFI_CIPHER_TYPE_WEP104:     return "WEP104";
    case WIFI_CIPHER_TYPE_TKIP:       return "TKIP";
    case WIFI_CIPHER_TYPE_CCMP:       return "CCMP";
    case WIFI_CIPHER_TYPE_TKIP_CCMP:  return "TKIP+CCMP";
    case WIFI_CIPHER_TYPE_AES_CMAC128:return "AES-CMAC128";
    case WIFI_CIPHER_TYPE_GCMP:       return "GCMP";
    case WIFI_CIPHER_TYPE_GCMP256:    return "GCMP256";
    default:                          return "?";
    }
}

const wifi_diag_t *wifi_diag(void) { return &s_diag; }
const char *wifi_scan_text(void) { return s_scan_txt; }

// The reason codes are only useful to somebody who already knows them, and the
// person holding the device does not. Order matters: "never saw the network"
// beats any stale reason code from a previous attempt.
const char *wifi_diag_verdict(void)
{
    const wifi_diag_t *d = &s_diag;

    if (d->got_ip && s_connected)
        return "connected.";
    if (d->attempts == 0 && d->scanned && d->ssid_seen)
        return "on air and joinable - nothing has tried to join it yet.";
    if (d->scanned && !d->ssid_seen && d->aps_seen == 0)
        return "the radio saw NOTHING at all - suspect the antenna or the board, "
               "not the network.";
    if (d->scanned && !d->ssid_seen)
        return "that network was not on 2.4 GHz air. Check the spelling (it is "
               "case-sensitive) and that the router or hotspot is not 5 GHz only.";

    switch (d->reason) {
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_AUTH_FAIL:
        return "the network answered but the key exchange failed - usually the "
               "password.";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_INVALID_RSN_IE_CAP:
    case WIFI_REASON_AKMP_INVALID:
    case WIFI_REASON_PAIRWISE_CIPHER_INVALID:
    case WIFI_REASON_CIPHER_SUITE_REJECTED:
        return "security mismatch - the network wants something this radio did "
               "not offer.";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "the network is there but weaker security than we asked for.";
    case WIFI_REASON_ASSOC_TOOMANY:
        return "the network is full and turned us away.";
    case WIFI_REASON_BEACON_TIMEOUT:
        return "we were joined and then lost the AP - range, or it restarted.";
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_CONNECTION_FAIL:
        return "association failed - the AP saw us and would not complete the join.";
    case 0:
        return "no attempt has failed yet.";
    default:
        return "no single likely cause; see the reason code above.";
    }
}


// ---------------------------------------------------------------------------
// Transmit power: start low, then step up
//
// Power drops to 11 dBm the moment the radio is running (wifi_tx_start_low),
// so its first bursts - probe requests, the hotspot's first beacons - draw
// less from the supply. Then it steps up to full so range is unchanged. Not
// done with the sdkconfig ceiling (CONFIG_ESP_PHY_MAX_WIFI_TX_POWER): that
// also caps every later esp_wifi_set_max_tx_power() - tried on the bench,
// 10 Dec 2026, and the ramp stayed at 11 dBm. Bench, 10 Dec 2026: magic.local reset as its setup hotspot
// came up on a Qi/fast-charge brick, and not on a PC port.
// ---------------------------------------------------------------------------
// Never longer than WIFI_SETTLE_MAX_MS, whatever happens to the code that
// should clear it: dark LEDs and held audio are a cost, not a state to get
// stuck in.
#define WIFI_SETTLE_MAX_MS 5000
static void settling_begin(void)
{
    s_settling_since = esp_timer_get_time();
    s_settling = true;
}
int wifi_radio_settled_ms(void)
{
    if (wifi_radio_settling() || !s_settled_us) return 0;
    int64_t ms = (esp_timer_get_time() - s_settled_us) / 1000;
    return ms > 1000000 ? 1000000 : (int)ms;
}
bool wifi_radio_settling(void)
{
    return s_settling &&
           esp_timer_get_time() - s_settling_since < (int64_t)WIFI_SETTLE_MAX_MS * 1000;
}

static void wifi_tx_ramp_up(int8_t target)
{
    static const int8_t steps[] = { 56, 68, WIFI_TX_FULL_QDBM };
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        if (steps[i] > target) {
            vTaskDelay(pdMS_TO_TICKS(WIFI_TX_RAMP_STEP_MS));
            esp_wifi_set_max_tx_power(target);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(WIFI_TX_RAMP_STEP_MS));
        esp_err_t rc = esp_wifi_set_max_tx_power(steps[i]);
        if (rc != ESP_OK) {
            ESP_LOGW(TAG, "tx power step %d failed: %s", steps[i], esp_err_to_name(rc));
            s_settled_us = esp_timer_get_time();
            s_settling = false;
            return;
        }
    }
    int8_t now = 0;
    esp_wifi_get_max_tx_power(&now);
    ESP_LOGI(TAG, "tx power up to %.2f dBm (started at %.2f)", now / 4.0, WIFI_TX_START_QDBM / 4.0);
    s_settled_us = esp_timer_get_time();
    s_settling = false;
}

// Right after esp_wifi_start(): the API refuses before it (NOT_STARTED).
static void wifi_tx_start_low(void)
{
    esp_err_t rc = esp_wifi_set_max_tx_power(WIFI_TX_START_QDBM);
    if (rc != ESP_OK) ESP_LOGW(TAG, "tx power start-low failed: %s", esp_err_to_name(rc));
}

// Before a stop/start: drop back to the start level, so the next start does
// not inherit full power from this run. Fails harmlessly if not started.
static void wifi_tx_drop(void)
{
    if (s_started) esp_wifi_set_max_tx_power(WIFI_TX_START_QDBM);
}

// ---------------------------------------------------------------------------
// The scan
//
// First question of any join failure, and the only one the device could never
// answer for itself: is the network on the air at all, on a channel this radio
// is allowed to use? An ESP32-S3 is 2.4 GHz only, and a phone hotspot or a
// router that has quietly settled on 5 GHz is INVISIBLE here - not refused,
// not mis-authenticated, just absent. That failure and a wrong password look
// exactly the same from the kitchen.
// ---------------------------------------------------------------------------
void wifi_scan_report(const char *want_ssid)
{
    if (!s_inited) wifi_init();

    // A scan needs a RUNNING driver, and the one caller that matters most has
    // not started one: setup mode never joins anything, so on the boot where
    // somebody is finally looking at the page there would be nothing to show.
    // Start a station just long enough to look around; whoever called us next
    // (wifi_start_ap) stops it again on its way past.
    if (!s_started) {
        settling_begin();                  // whoever runs next (join or AP) clears it
        esp_wifi_set_mode(WIFI_MODE_STA);
        if (esp_wifi_start() != ESP_OK) {
            ESP_LOGW(TAG, "cannot start the radio to scan");
            s_settling = false;
            return;
        }
        s_started = true;
        wifi_tx_start_low();
    }

    wifi_scan_config_t sc = {
        .ssid = NULL, .bssid = NULL, .channel = 0,
        .show_hidden = true,                       // a hidden target still proves it's there
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = { .min = 80, .max = 160 },   // ~1.8 s over 11 channels
    };

    if (want_ssid && want_ssid[0] && strcmp(want_ssid, s_diag.ssid) != 0) {
        // New subject: the join history belongs to the old one and would read
        // as this one's.
        snprintf(s_diag.ssid, sizeof(s_diag.ssid), "%s", want_ssid);
        s_diag.reason   = 0;
        s_diag.attempts = 0;
        s_diag.got_ip   = false;
    }
    s_diag.scanned   = false;
    s_diag.ssid_seen = false;
    s_diag.on_air[0] = '\0';
    s_diag.aps_seen  = 0;
    s_scan_txt[0]    = '\0';

    esp_err_t rc = esp_wifi_scan_start(&sc, true);   // blocking
    if (rc != ESP_OK) {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(rc));
        return;
    }

    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    s_diag.scanned  = true;
    s_diag.aps_seen = n;

    if (n == 0) {
        // Nothing at all, not even the neighbours. That is a different fault
        // from "yours isn't here" and points at the radio, not the router.
        ESP_LOGW(TAG, "scan: NO networks found on 2.4 GHz");
        snprintf(s_scan_txt, sizeof(s_scan_txt),
                 "  (no 2.4 GHz networks at all were found)\n");
        return;
    }

    if (n > 24) n = 24;                              // enough to see the neighbourhood
    wifi_ap_record_t *aps = calloc(n, sizeof(*aps));
    if (!aps) { esp_wifi_clear_ap_list(); return; }
    esp_wifi_scan_get_ap_records(&n, aps);

    wifi_country_t country = { 0 };
    if (esp_wifi_get_country(&country) == ESP_OK)
        ESP_LOGI(TAG, "scan: country '%.2s' ch %d..%d, policy %s",
                 country.cc, country.schan,
                 country.schan + country.nchan - 1,
                 country.policy == WIFI_COUNTRY_POLICY_AUTO ? "auto" : "manual");

    // Which of these did they mean? Exact first; otherwise the one name that
    // differs only in case (Ben, 10 Dec 2026: the bench would not join until
    // the name was typed over serial with the router's exact capitals).
    const char *names[24];
    for (int i = 0; i < n; i++) names[i] = (const char *)aps[i].ssid;
    const char *target = ssid_pick(want_ssid, names, n);
    if (target && strcmp(target, want_ssid) != 0) {
        snprintf(s_diag.on_air, sizeof(s_diag.on_air), "%s", target);
        ESP_LOGW(TAG, "scan: '%s' is on air as '%s' - joining that spelling",
                 want_ssid, target);
    }

    ESP_LOGI(TAG, "scan: %u network(s)  (2.4 GHz only - this radio has no 5 GHz)", n);
    for (int i = 0; i < n; i++) {
        const wifi_ap_record_t *a = &aps[i];
        bool mine = target && strcmp((const char *)a->ssid, target) == 0;
        ESP_LOGI(TAG, "  %c ch%-3d %4d dBm  %-18s %s/%s  %.32s%s",
                 mine ? '>' : ' ', a->primary, a->rssi,
                 wifi_auth_name(a->authmode),
                 wifi_cipher_name(a->pairwise_cipher), wifi_cipher_name(a->group_cipher),
                 (const char *)a->ssid,
                 a->ssid[0] ? "" : "(hidden)");
        // Same row, for the report that leaves the device. Truncation is fine
        // and deliberate: the target is sorted by signal and a house with
        // twenty neighbours does not need all twenty to make the diagnosis.
        size_t used = strlen(s_scan_txt);
        if (used + 64 < sizeof(s_scan_txt))
            snprintf(s_scan_txt + used, sizeof(s_scan_txt) - used,
                     "  %c ch%-3d %4d dBm  %-10s %.32s%s\n",
                     mine ? '>' : ' ', a->primary, a->rssi,
                     wifi_auth_name(a->authmode),
                     (const char *)a->ssid, a->ssid[0] ? "" : "(hidden)");

        if (mine && !s_diag.ssid_seen) {
            s_diag.ssid_seen = true;
            s_diag.rssi      = a->rssi;
            s_diag.channel   = a->primary;
            s_diag.authmode  = a->authmode;
            s_diag.pairwise  = a->pairwise_cipher;
            s_diag.group     = a->group_cipher;
        }
    }
    free(aps);
    esp_wifi_clear_ap_list();

    if (want_ssid && want_ssid[0]) {
        if (s_diag.ssid_seen)
            ESP_LOGI(TAG, "scan: '%s' IS on air - ch %d, %d dBm, %s (%s/%s)",
                     want_ssid, s_diag.channel, s_diag.rssi,
                     wifi_auth_name(s_diag.authmode),
                     wifi_cipher_name(s_diag.pairwise), wifi_cipher_name(s_diag.group));
        else
            ESP_LOGW(TAG, "scan: '%s' NOT FOUND. Check the spelling and that "
                          "the network offers 2.4 GHz.",
                     want_ssid);
    }
}

// ---------------------------------------------------------------------------
// Events
//
// Every Wi-Fi event is logged by name, not just the two we act on. The events
// between "starting" and "failed" are where the story is: CONNECTED-then-
// DISCONNECTED is a security or DHCP problem, never-CONNECTED is association,
// and telling those apart from the outside is guesswork.
// ---------------------------------------------------------------------------
static const char *sta_event_name(int32_t id)
{
    switch (id) {
    case WIFI_EVENT_STA_START:          return "STA_START";
    case WIFI_EVENT_STA_STOP:           return "STA_STOP";
    case WIFI_EVENT_STA_CONNECTED:      return "STA_CONNECTED";
    case WIFI_EVENT_STA_DISCONNECTED:   return "STA_DISCONNECTED";
    case WIFI_EVENT_STA_AUTHMODE_CHANGE:return "STA_AUTHMODE_CHANGE";
    case WIFI_EVENT_SCAN_DONE:          return "SCAN_DONE";
    case WIFI_EVENT_AP_START:           return "AP_START";
    case WIFI_EVENT_AP_STOP:            return "AP_STOP";
    case WIFI_EVENT_AP_STACONNECTED:    return "AP_STACONNECTED";
    case WIFI_EVENT_AP_STADISCONNECTED: return "AP_STADISCONNECTED";
    case WIFI_EVENT_HOME_CHANNEL_CHANGE:return "HOME_CHANNEL_CHANGE";
    default:                            return "(other)";
    }
}

// One place that calls esp_wifi_connect(), so the attempt count and the return
// code are recorded every time rather than at three call sites minus one.
static void try_connect(const char *why)
{
    s_diag.attempts++;
    esp_err_t rc = esp_wifi_connect();
    if (rc == ESP_OK)
        ESP_LOGI(TAG, "connect attempt %d (%s)", s_diag.attempts, why);
    else
        ESP_LOGW(TAG, "connect attempt %d (%s) refused: %s",
                 s_diag.attempts, why, esp_err_to_name(rc));
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id != WIFI_EVENT_STA_DISCONNECTED)
        ESP_LOGD(TAG, "event: %s", sta_event_name(id));

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        // Deliberately does NOT connect here. The join sequence scans first,
        // and a scan started while the driver is mid-connect is aborted - so
        // the connect is issued explicitly by wifi_connect_sta() once the scan
        // has finished and reported.
        ESP_LOGI(TAG, "station started");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        wifi_event_sta_connected_t *e = (wifi_event_sta_connected_t *)data;
        ESP_LOGI(TAG, "associated with '%.32s' ch %d, %s, "
                      "BSSID %02x:%02x:%02x:%02x:%02x:%02x - waiting for DHCP",
                 (const char *)e->ssid, e->channel, wifi_auth_name(e->authmode),
                 e->bssid[0], e->bssid[1], e->bssid[2],
                 e->bssid[3], e->bssid[4], e->bssid[5]);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = (wifi_event_sta_disconnected_t *)data;
        s_connected  = false;
        s_diag.reason = e->reason;
        ESP_LOGW(TAG, "disconnected from '%.32s': reason %d (%s), rssi %d",
                 (const char *)e->ssid, e->reason, wifi_reason_name(e->reason),
                 e->rssi);

        if (s_switching) {
            // We asked for this. Reconnecting here would drag the station back
            // to the network we are trying to leave, using the config we are
            // about to replace.
            ESP_LOGI(TAG, "(left on purpose - switching networks)");
            return;
        }

        if (s_ever_connected || s_keep_retrying) {
            // Joined once this boot, OR provisioned-but-offline (wifi_keep_retrying):
            // keep reconnecting forever so the device rides out router reboots /
            // outages over its long life. (The driver spaces these out.)
            try_connect("background retry, unlimited");
        } else if (s_retries < STA_MAX_RETRY) {
            s_retries++;
            ESP_LOGW(TAG, "retry %d/%d", s_retries, STA_MAX_RETRY);
            try_connect("boot join retry");
        } else {
            ESP_LOGE(TAG, "giving up after %d tries; last reason %d (%s)",
                     STA_MAX_RETRY, s_diag.reason, wifi_reason_name(s_diag.reason));
            xEventGroupSetBits(s_events, WIFI_FAIL_BIT);   // boot join failed -> open AP
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Got IP " IPSTR " mask " IPSTR " gw " IPSTR "%s",
                 IP2STR(&e->ip_info.ip), IP2STR(&e->ip_info.netmask),
                 IP2STR(&e->ip_info.gw), e->ip_changed ? " (changed)" : "");
        esp_netif_dns_info_t dns;
        if (esp_netif_get_dns_info(e->esp_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK)
            ESP_LOGI(TAG, "DNS " IPSTR, IP2STR(&dns.ip.u_addr.ip4));
        s_retries        = 0;
        s_connected      = true;
        s_ever_connected = true;
        s_diag.got_ip    = true;
        // Delegated mDNS names carry a literal address, so a new lease has to
        // be pushed into them or they keep advertising the old one - which is
        // worse than not answering, because a stale A record resolves.
        wifi_mdns_refresh_delegates();
        xEventGroupSetBits(s_events, WIFI_CONNECTED_BIT);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        s_ap_join_pending = true;               // phone joined the setup AP
    }
}

// One-shot: true (once) after a client connects to the SoftAP, so the app can
// prompt "you're connected - visit the setup page". Clears on read.
bool wifi_ap_client_joined(void)
{
    bool j = s_ap_join_pending;
    s_ap_join_pending = false;
    return j;
}

void wifi_init(void)
{
    if (s_inited) return;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_events = xEventGroupCreate();

    esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &on_wifi_event, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    s_inited = true;
}

// What we are actually asking the driver for. Printed once per join, because
// every field here is a way to be invisibly incompatible with somebody else's
// router, and "what did we send" was previously only answerable by reading the
// source of the exact build on the device.
static void log_sta_config(const wifi_config_t *wc)
{
    ESP_LOGI(TAG, "sta cfg: scan=%s sort=%s threshold=%s/%d dBm "
                  "pmf=%s%s bssid_lock=%s ch_hint=%d retries=%d",
             wc->sta.scan_method == WIFI_FAST_SCAN ? "fast(first match)" : "all-channel",
             wc->sta.sort_method == WIFI_CONNECT_AP_BY_SIGNAL ? "signal" : "security",
             wifi_auth_name(wc->sta.threshold.authmode), wc->sta.threshold.rssi,
             wc->sta.pmf_cfg.capable ? "capable" : "not-capable",
             wc->sta.pmf_cfg.required ? "+required" : "",
             wc->sta.bssid_set ? "yes" : "no",
             wc->sta.channel, wc->sta.failure_retry_cnt);
}

bool wifi_connect_sta(const char *ssid, const char *pass, int timeout_ms)
{
    if (!s_inited) wifi_init();

    // Already associated somewhere? The driver REFUSES a connect in that state
    // - "sta is connected, disconnect before connecting to new ap" - and then
    // does nothing at all. No CONNECTED, no DISCONNECTED, no error return: the
    // caller just waits out its whole timeout and reports a failure that never
    // happened. Leave the old network first, and suppress the disconnect that
    // causes so the retry path does not immediately undo it.
    if (s_connected) {
        ESP_LOGI(TAG, "leaving the current network first");
        s_switching = true;
        esp_wifi_disconnect();
        for (int i = 0; i < 40 && s_connected; i++) vTaskDelay(pdMS_TO_TICKS(25));
        s_switching = false;
    }

    s_retries        = 0;
    s_connected      = false;
    s_ever_connected = false;      // a fresh attempt, not a reconnect
    s_keep_retrying  = false;
    s_diag.reason    = 0;
    s_diag.attempts  = 0;
    s_diag.got_ip    = false;
    snprintf(s_diag.ssid, sizeof(s_diag.ssid), "%s", ssid ? ssid : "");
    xEventGroupClearBits(s_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    wifi_config_t wc = { 0 };
    strncpy((char *)wc.sta.ssid,     ssid, sizeof(wc.sta.ssid) - 1);
    strncpy((char *)wc.sta.password, pass, sizeof(wc.sta.password) - 1);
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;   // accept whatever the AP offers

    // Look at EVERY channel and pick the strongest match, rather than joining
    // the first beacon that answers. Costs a scan's worth of time on a network
    // with one AP and is the difference between working and not on a house with
    // several - which is what a mesh, an extender or a guest SSID all are.
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    // PMF: capable, never required. Stated rather than left to the {0} default
    // ONLY so the log line above reports something meaningful - ESP-IDF 5.5
    // deprecates `capable` and forces it true internally, so this line changes
    // no behaviour and was never a candidate cause of a failed join. Written
    // down because it LOOKS like the answer to "WPA3 hotspot won't connect"
    // and cost an hour once already.
    //
    // `required` stays false deliberately: it would refuse plain WPA2, which is
    // exactly what the network this device lives on runs.
    wc.sta.pmf_cfg.capable  = true;
    wc.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    if (!s_started) settling_begin();  // LEDs dark, audio waits: see wifi_tx_ramp_up
    ESP_ERROR_CHECK(esp_wifi_start());
    s_started = true;
    wifi_tx_start_low();

#if WIFI_DIAG_NO_POWERSAVE
    // The modem stays awake (see config.h for why: a dozing modem misses the
    // ACKs a page reply waits on, and the page stalls for a retransmit). Costs
    // idle current on a mains-powered device, which is why it is a switch.
    esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ps != ESP_OK) ESP_LOGW(TAG, "could not turn power save off: %s", esp_err_to_name(ps));
    else              ESP_LOGI(TAG, "Wi-Fi power save off (mains powered)");
#endif

    log_sta_config(&wc);
    wifi_scan_report(ssid);        // is it even on the air, and on our band?

    // Typed in another case: join the router's own spelling. The scan has to
    // come first, so the config is set again here, before the connect.
    if (s_diag.on_air[0]) {
        memset(wc.sta.ssid, 0, sizeof(wc.sta.ssid));
        strncpy((char *)wc.sta.ssid, s_diag.on_air, sizeof(wc.sta.ssid) - 1);
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
        ssid = s_diag.on_air;
    }

    wifi_tx_ramp_up(WIFI_TX_FULL_QDBM);   // scanned at low power; join at full
    ESP_LOGI(TAG, "Joining '%s' (timeout %d ms)...", ssid, timeout_ms);
    try_connect("boot join");

    EventBits_t bits = xEventGroupWaitBits(
        s_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "Connected to '%s'", ssid);
        return true;
    }
    // Say WHY, here, at the point somebody stops reading. "Could not join" on
    // its own sent two separate debugging sessions looking at the password.
    ESP_LOGW(TAG, "Could not join '%s' after %d attempt(s): %s%s (reason %d: %s)",
             ssid, s_diag.attempts,
             s_diag.scanned ? (s_diag.ssid_seen ? "network was on air" : "network NOT SEEN in scan")
                            : "no scan",
             (bits & WIFI_FAIL_BIT) ? "" : ", timed out",
             s_diag.reason, wifi_reason_name(s_diag.reason));
    return false;
}

// Make the SoftAP's DHCP server hand out its own address (192.168.4.1) as the
// DNS server, so clients send every lookup to our catch-all - without this the
// captive portal never triggers.
static void ap_offer_self_as_dns(void)
{
    esp_netif_dhcps_stop(s_ap_netif);

    esp_netif_dns_info_t dns = { 0 };
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = esp_ip4addr_aton("192.168.4.1");
    esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns);

    dhcps_offer_t offer_dns = OFFER_DNS;           // enable the DNS DHCP option
    esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET,
                           ESP_NETIF_DOMAIN_NAME_SERVER, &offer_dns, sizeof(offer_dns));

    esp_netif_dhcps_start(s_ap_netif);
}

void wifi_start_ap(const char *ap_ssid)
{
    if (!s_inited) wifi_init();

    wifi_tx_drop();                                 // the AP starts low too
    esp_wifi_stop();                                // clean switch out of STA if it ran
    s_started = false;

    wifi_config_t wc = { 0 };
    strncpy((char *)wc.ap.ssid, ap_ssid, sizeof(wc.ap.ssid) - 1);
    wc.ap.ssid_len       = strlen(ap_ssid);
    wc.ap.channel        = 1;
    wc.ap.max_connection = WIFI_AP_MAX_CONN;
    wc.ap.authmode       = WIFI_AUTH_OPEN;         // open network, no password

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wc));
    settling_begin();                               // LEDs dark, audio waits
    ESP_ERROR_CHECK(esp_wifi_start());
    s_started = true;
    wifi_tx_start_low();

    ap_offer_self_as_dns();
    wifi_tx_ramp_up(WIFI_TX_AP_QDBM);   // the phone is in the same room

    ESP_LOGI(TAG, "SoftAP '%s' up - join it, then browse to 192.168.4.1", ap_ssid);
}

bool wifi_is_connected(void)
{
    return s_connected;
}

// The boot join gave up (5 tries) but we ARE provisioned - keep trying forever in
// the background so the device auto-recovers when Wi-Fi returns, instead of being
// trapped in the setup AP over a transient outage. Resumes the attempts now.
void wifi_keep_retrying(void)
{
    s_keep_retrying = true;
    s_retries = 0;
    try_connect("keep-retrying");
}

const char *wifi_device_id(void)
{
    static char id[5] = { 0 };
    if (id[0]) return id;                          // computed once
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);        // from efuse; no wifi needed
    snprintf(id, sizeof(id), "%02X%02X", mac[4], mac[5]);
    return id;
}

// Hostname follows the device name so "<name>.local" is memorable. Sanitize to
// a valid mDNS label: lower-case, only [a-z0-9-], spaces/underscores -> '-', no
// doubled or trailing hyphens. If the name is empty or still the generic default
// ("magicmaker"), fall back to the per-device "magicmaker-<id>" so two unnamed
// units can't collide on the network.
//
// Separate from wifi_start_mdns() because the setup page needs to answer "where
// will this device be after it reboots?" - a question about a name that has been
// saved but not yet applied.
void wifi_hostname_for(const char *instance, char *out, size_t sz)
{
    if (!out || sz == 0) return;
    int n = 0;
    char prev = '-';
    for (const char *p = instance ? instance : ""; *p && n < (int)sz - 1; p++) {
        char c = (char)tolower((unsigned char)*p);
        if (c == '.') break;                         // a hostname is one label; stop
                                                     // at the first dot (e.g. drop ".local")
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            out[n++] = c; prev = c;
        } else if ((c == ' ' || c == '-' || c == '_') && prev != '-' && n > 0) {
            out[n++] = '-'; prev = '-';
        }
    }
    while (n > 0 && out[n - 1] == '-') n--;         // strip trailing hyphen
    out[n] = '\0';

    if (n == 0 || strcmp(out, "magicmaker") == 0)   // unnamed / default -> unique
        snprintf(out, sz, "magicmaker-%s", wifi_device_id());
}

// ---------------------------------------------------------------------------
// The device answers on THREE names, because one name has to serve three jobs
// it can't all do well:
//
//   magicmaker.local        constant on every unit. THE SPOKEN NAME - short
//                           enough to say out loud and remember. "magicmaker
//                           dash zero eff eight five dot local" is not, and
//                           nobody transcribes it correctly while annoyed.
//   magicmaker-<id>.local   unique forever, derived from the MAC. THE PRINTED
//                           /QR NAME - nobody types it, which is exactly what
//                           made it a bad spoken name and makes it a good
//                           scanned one. Also the only name that reaches THIS
//                           reader once a house has two.
//   <their name>.local      the primary, whatever they called it. Daily use.
//
// The point isn't redundancy, it's that renaming used to silently break every
// written and spoken reference to the device. Now the first two are constants:
// a Help clip, the setup prompts, a printed card, anything written a year from
// now can name them and stay correct forever.
//
// The extras are DELEGATED hostnames, which carry an explicit address - so they
// have to be refreshed whenever the IP moves (DHCP renewal, reconnect after an
// outage). mdns_refresh_delegates() below does that, called from the GOT_IP
// handler.
static char s_delegate[2][32];      // the extra names actually registered
static int  s_delegate_n = 0;

static void delegate_set_addr(const char *name)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (!sta || esp_netif_get_ip_info(sta, &ip) != ESP_OK || ip.ip.addr == 0) return;

    mdns_ip_addr_t addr = { 0 };
    addr.addr.type = ESP_IPADDR_TYPE_V4;
    addr.addr.u_addr.ip4.addr = ip.ip.addr;
    addr.next = NULL;

    // add() first; if it's already there, set_address() moves it to the new IP.
    if (mdns_delegate_hostname_add(name, &addr) != ESP_OK)
        mdns_delegate_hostname_set_address(name, &addr);
}

void wifi_mdns_refresh_delegates(void)
{
    for (int i = 0; i < s_delegate_n; i++) delegate_set_addr(s_delegate[i]);
}

static void delegate_add(const char *name, const char *primary)
{
    // Skip the one that IS the primary - an unnamed device is already
    // "magicmaker-<id>", and delegating a name to itself is at best a no-op.
    if (strcmp(name, primary) == 0) return;
    if (s_delegate_n >= (int)(sizeof(s_delegate) / sizeof(s_delegate[0]))) return;

    strncpy(s_delegate[s_delegate_n], name, sizeof(s_delegate[0]) - 1);
    s_delegate[s_delegate_n][sizeof(s_delegate[0]) - 1] = '\0';
    s_delegate_n++;
    delegate_set_addr(name);
}

void wifi_start_mdns(const char *instance)
{
    static bool started = false;
    if (!started) {
        if (mdns_init() != ESP_OK) { ESP_LOGE(TAG, "mDNS init failed"); return; }
        started = true;
    }

    char host[32];
    wifi_hostname_for(instance, host, sizeof(host));

    strncpy(s_mdns_host, host, sizeof(s_mdns_host) - 1);   // remember for wifi_hostname()
    s_mdns_host[sizeof(s_mdns_host) - 1] = '\0';

    mdns_hostname_set(host);
    if (instance && instance[0]) mdns_instance_name_set(instance);

    // Re-registering from scratch on a rename: drop what we had first.
    for (int i = 0; i < s_delegate_n; i++) mdns_delegate_hostname_remove(s_delegate[i]);
    s_delegate_n = 0;

    char idhost[32];
    snprintf(idhost, sizeof(idhost), "magicmaker-%s", wifi_device_id());
    delegate_add("magicmaker", host);
    delegate_add(idhost,       host);

    ESP_LOGI(TAG, "mDNS also answering: %s", s_delegate_n ? s_delegate[0] : "(none)");
    if (s_delegate_n > 1) ESP_LOGI(TAG, "mDNS also answering: %s", s_delegate[1]);
    // Note: the browsable _http._tcp service is advertised later, when the
    // persistent LAN page ships with the countdown stage.
    ESP_LOGI(TAG, "mDNS up: %s.local  (\"%s\")", host, instance ? instance : "");
}

// The actual mDNS hostname in use (without the ".local"), e.g. "magic" so the
// device is at "magic.local". Follows the device name - NOT always
// "magicmaker-<id>". Empty until wifi_start_mdns() has run.
const char *wifi_hostname(void)
{
    return s_mdns_host;
}
