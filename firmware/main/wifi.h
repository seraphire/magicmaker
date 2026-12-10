// ---------------------------------------------------------------------------
// wifi.h - Wi-Fi bring-up: try to join the home network, or fall back to a
// SoftAP for provisioning. Stage 1 of the Wi-Fi/OTA roadmap.
//
// A network failure here must never stop the tap-show: every call returns and
// main() continues into the scanning loop regardless.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// One-time init: netif, default event loop, and the Wi-Fi driver (idle).
// Safe to call once at boot after NVS is initialised.
void wifi_init(void);

// Try to join `ssid`/`pass` as a station. Blocks up to `timeout_ms` waiting for
// an IP. Returns true if connected (got IP), false on timeout/auth failure.
bool wifi_connect_sta(const char *ssid, const char *pass, int timeout_ms);

// True from just before the radio starts until its transmit power has been
// stepped up to full (about a second). The LEDs stay dark and new audio waits
// while it is true, so their peaks never land on the radio's (2.0.3).
bool wifi_radio_settling(void);

// Milliseconds since the radio last finished settling (0 while settling or if
// it never has). Lets audio leave a gap after the radio, not just during it.
int wifi_radio_settled_ms(void);

// Start a SoftAP named `ap_ssid` (open network) for phone-based setup.
void wifi_start_ap(const char *ap_ssid);

// True while we currently hold an IP on the home network.
bool wifi_is_connected(void);

// After a failed boot join on a PROVISIONED device: keep retrying the connection
// forever in the background (auto-recover when Wi-Fi returns) instead of dropping
// to the setup AP. Call once when taking the stay-offline path.
void wifi_keep_retrying(void);

// One-shot: returns true once after a client joins the SoftAP (clears on read),
// so setup mode can prompt "you're connected - open the setup page".
bool wifi_ap_client_joined(void);

// Stable 4-hex-char per-device id from the MAC (e.g. "7A3F"). Uniquely names
// each board; used in the setup SSID and the mDNS hostname.
const char *wifi_device_id(void);

// Advertise this unit on the LAN as <host>.local, where <host> is derived from
// the device name (`instance`), falling back to magicmaker-<id> only for an
// empty/default name. `instance` is also the human-readable label. Call after
// joining.
void wifi_start_mdns(const char *instance);

// Re-point the extra mDNS names ("magicmaker", "magicmaker-<id>") at the
// current IP. They're delegated hostnames, which carry a literal address rather
// than tracking the interface, so a new DHCP lease has to be pushed into them -
// otherwise they keep answering with the old one, and a stale A record is worse
// than no answer because it resolves. Called from the GOT_IP handler.
void wifi_mdns_refresh_delegates(void);

// The advertised mDNS hostname in use (without ".local") - e.g. "magic" for a
// device named "magic". Empty string until wifi_start_mdns() has run.
const char *wifi_hostname(void);

// The hostname a given device name WOULD produce, without advertising it. The
// setup page needs this to tell the user where to find the reader after the
// reboot, at a point where the new name is saved but mDNS is still running under
// the old one (or, in AP mode, not running at all).
void wifi_hostname_for(const char *instance, char *out, size_t sz);

// ---------------------------------------------------------------------------
// Diagnostics
//
// A device that cannot join is also a device nobody can log into - no .local
// name, no page, no LAN. Everything the driver knows about WHY is delivered
// once, as an event, to a console nobody is watching, and is then gone. So it
// is kept here instead: the last scan's view of the target network and the last
// disconnect reason, in RAM, askable afterwards.
//
// The failures this exists for looked identical from the outside - "it won't
// connect to my hotspot" - and are completely different underneath: an SSID
// that never appeared in a scan (wrong band, wrong channel) is not a wrong
// password is not a WPA3 handshake the AP hung up on. Reason 201 vs 202 vs 204
// vs 210 answers that in one line, and asking the owner to read one line back
// is the only remote diagnosis this device will ever get.
// ---------------------------------------------------------------------------
typedef struct {
    bool     scanned;      // a scan has run this boot
    bool     ssid_seen;    // the target SSID was in the last scan
    int      aps_seen;     // how many APs that scan found at all (0 = deaf radio
                           // or nothing on air; distinguishes "can't see YOURS"
                           // from "can't see ANY", which are different faults)
    int8_t   rssi;         // of the target, when seen
    uint8_t  channel;      // ditto
    uint8_t  authmode;     // wifi_auth_mode_t of the target, when seen
    uint8_t  pairwise;     // wifi_cipher_type_t
    uint8_t  group;        // wifi_cipher_type_t
    int      reason;       // last STA_DISCONNECTED reason (0 = never disconnected)
    int      attempts;     // esp_wifi_connect() calls this boot
    bool     got_ip;       // held an IP at least once this boot
    char     ssid[33];     // what we were trying to join
    char     on_air[33];   // the router's own spelling when the name was typed
                           // in another case (ssidmatch.h); "" = no correction
} wifi_diag_t;

// The live record. Never NULL; zeroed until something has happened.
const wifi_diag_t *wifi_diag(void);

// Human names for the numbers above. Both always return a printable string -
// print the NUMBER as well, because an unrecognised code still has to travel.
const char *wifi_reason_name(int reason);
const char *wifi_auth_name(int authmode);

// Cipher names, for the same reason as the two above: "CCMP" travels, 4 does
// not. Exposed because the report needs to state what the AP asked for, and
// the cipher is the half of that which the authmode alone does not say.
const char *wifi_cipher_name(int cipher);

// The last scan's table as plain text, one network per line, ready to paste
// into an email. Empty until a scan has run.
//
// Kept as TEXT rather than as records because of who reads it: it leaves this
// device through a copy button on a page and arrives as an email from somebody
// who cannot be asked to run anything. A structured list would have to be
// rendered somewhere, and the only somewhere is here.
const char *wifi_scan_text(void);

// One sentence naming the most likely cause, for whoever is reading a console
// or (later) a page rather than an enum. Always returns something printable.
const char *wifi_diag_verdict(void);

// Scan all 2.4 GHz channels and log every AP found, flagging `want_ssid` if it
// is among them. Blocking, roughly two seconds. Fills the diag record above.
// Runs before every join: "is the network even on the air, and on a band this
// radio has?" is the first question and it used to be unanswerable in the field.
void wifi_scan_report(const char *want_ssid);
