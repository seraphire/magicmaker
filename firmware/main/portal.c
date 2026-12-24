#include "portal.h"
#include "bootlog.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <limits.h>          // INT_MIN - occ_days_remaining's "cannot answer"
#include <unistd.h>          // unlink() - drop a partial upload
#include <sys/stat.h>
#include <dirent.h>          // listing my/ name recordings
#include "esp_littlefs.h"    // free-space check before accepting a file
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "nvs.h"
#include "cJSON.h"
#include "appcfg.h"
#include "ntp.h"
#include "assets.h"
#include "feedsync.h"
#include "telemetry.h"
#include "store.h"
#include "bands.h"
#include "sounds.h"
#include "cuepack.h"     // CUEPACK_CSV_MAX - an occasion's cue packs
#include "countdown.h"
#include "media.h"       // media_set_voice_order - applying a saved voice order
#include "occasions.h"
#include "person.h"
#include "address.h"
#include "audio.h"       // audio_variants/audio_resolve - takes of a name
#include "myname.h"
#include "binflag.h"     // name deletes go to the recycle bin
#include "feeds.h"
#include "needhelp.h"
#include "leds.h"
#include "quiet.h"
#include "webota.h"
#include "ota.h"         // ota_confirmed() - the 1.5.0 removal waits for it
#include "wifi.h"
#include "netdiag.h"
#include "config.h"
#include "app.h"
#include "fspath.h"      // the storage browser's path rules
#include "binflag.h"     // its recycle bin and removal flags
#include "voicerule.h"   // refusing a season rule the device would misread
#include "remote.h"      // ESP_ERR_REMOTE_BUSY - a sync refused while support is connected

static const char *TAG = "portal";
static httpd_handle_t s_httpd;
static TaskHandle_t   s_dns_task;
static volatile bool  s_dns_run;

// true = SoftAP setup/recovery (setup fields live); false = normal LAN config.
static bool s_ap_mode;

// The SoftAP's own address; every DNS answer points here.
#define AP_IP_STR "192.168.4.1"

// ===========================================================================
// The config page. The markup carries {{TOKEN}} placeholders;
// send_config_page() streams it and splices in the live values below. The
// AP-vs-LAN security logic stays in C (which fragments get injected), never in
// the served file.
//
// WHICH COPY OF THE PAGE ANSWERS - the one built into this image.
//
// The page used to live only on the data filesystem at /spiffs/www/, and reach
// a device through the OTA manifest's assets block. That made the page and the
// firmware two deliveries that could arrive separately, and on the upgrade that
// matters they do: a .bin installed by hand from the setup page carries no
// page, so a 1.5.0 device taking a v2 app went on serving the 1.5.0 page - no
// Occasions, no People - in front of firmware that templates a different set of
// {{TOKEN}}s. keys[]/vals[] below are positional against the page's tokens, so
// "a page from another version" is not merely old, it can be wrong.
//
// So the page, the favicon and the logo are EMBED_FILES (main/CMakeLists.txt)
// and the built-in copy always answers. It cannot be missing, and it cannot be
// from a different version than the code substituting into it. The old
// "serving minimal fallback" Wi-Fi stub is gone because the case it covered -
// no page on storage - no longer leaves the device without one.
//
// The copy on storage is still read in exactly one case: `www-local on` at the
// console, the bench override for iterating on the page without a reflash. It
// is RAM only, so no shipped device can be left serving a stale stored page.
// ===========================================================================
#define PAGE_DIR  "/spiffs/www/"
#define PAGE_PATH PAGE_DIR "index.html"

extern const uint8_t www_index_start[]   asm("_binary_index_html_start");
extern const uint8_t www_index_end[]     asm("_binary_index_html_end");
extern const uint8_t www_favicon_start[] asm("_binary_favicon_ico_start");
extern const uint8_t www_favicon_end[]   asm("_binary_favicon_ico_end");
extern const uint8_t www_logo_start[]    asm("_binary_logo_png_start");
extern const uint8_t www_logo_end[]      asm("_binary_logo_png_end");

// The stored copy of a www file, but only while the bench override asks for it.
// NULL means "use the built-in one" - including when the override is on and the
// file is not there, because a missing bench file must not cost the page.
static FILE *www_local_open(const char *path, const char *mode)
{
    if (!assets_www_local()) return NULL;
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) return NULL;
    return fopen(path, mode);
}

const char *portal_page_source(void)
{
    struct stat st;
    if (assets_www_local() && stat(PAGE_PATH, &st) == 0 && st.st_size > 0)
        return "storage (www-local)";
    return "built-in";
}

// Setup-mode firmware controls vs the normal-mode locked note.
// Colours live in the page's CSS variables so these blocks follow the light/dark
// theme; anything hardcoded here would stay dark-mode on a light page.
static const char FW_LIVE[] =
"<p><a href='/update'>Upload a firmware .bin &#8594;</a></p>";
static const char FW_LOCKED[] =
"<p class='note'>Manifest &amp; firmware upload are locked in normal mode. "
"To change them, hold the button while powering the device on until it opens "
"its <b>MagicMaker Setup</b> Wi-Fi. Reboot to return to normal.</p>";

// Forget/Factory only exist in setup mode.
static const char ADMIN_FORMS[] =
"<hr class='sep'>"
"<form method='POST' action='/forget' style='margin-bottom:.6em'>"
"<button type='submit' class='btn-warn'>Forget Wi-Fi</button></form>"
"<form method='POST' action='/factory'>"
"<button type='submit' class='btn-danger'>Factory reset (erase everything)</button></form>"
"<p><small>Forget Wi-Fi keeps your cards &amp; settings. Factory reset erases all of it.</small></p>";

// The Wi-Fi report block, injected only when there is a report to show.
//
// Its whole job is to get a diagnosis out of a house we cannot reach and into
// an email. So it is deliberately NOT a pretty summary: the person reading the
// screen is not the person who can interpret it, and anything the page
// helpfully leaves out is gone.
static const char WIFIDIAG_BLOCK[] =
"<h2 id='wifireport'>Wi-Fi trouble report</h2>"
"<p class='hint'>The reader kept a note of the last time it could not join a "
"network. If someone is helping you, copy this and send it to them &mdash; it "
"says far more than &ldquo;it won&rsquo;t connect&rdquo;.</p>"
"<pre id='wifiRep' class='report'>Loading&hellip;</pre>"
"<p><button type='button' class='rowbtn' id='wifiCopyBtn'>&#128203; Copy report</button> "
"<span class='hint' id='wifiCopyMsg'></span></p>"
"<p class='hint'>It includes the names of the Wi-Fi networks in range of the "
"reader, so that whoever is helping can see what it could and could not find.</p>";


// ===========================================================================
// Tiny form helpers: URL-decode in place and pull one field out of an
// application/x-www-form-urlencoded body.
// ===========================================================================
static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(char *s)
{
    char *o = s;
    for (char *p = s; *p; p++) {
        if (*p == '+') {
            *o++ = ' ';
        } else if (*p == '%' && p[1] && p[2]) {
            int hi = hexval(p[1]), lo = hexval(p[2]);
            if (hi >= 0 && lo >= 0) { *o++ = (char)(hi * 16 + lo); p += 2; }
            else *o++ = *p;
        } else {
            *o++ = *p;
        }
    }
    *o = '\0';
}

// Copy the value of `key` from a urlencoded body into out (URL-decoded).
// Returns true if the key was present.
static bool form_get(const char *body, const char *key, char *out, size_t sz)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            const char *e = strchr(v, '&');
            size_t n = e ? (size_t)(e - v) : strlen(v);
            if (n >= sz) n = sz - 1;
            memcpy(out, v, n);
            out[n] = '\0';
            url_decode(out);
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

// ===========================================================================
// HTTP handlers
// ===========================================================================
// Build + send the setup/config page. In AP mode we serve THIS for every URL
// (the commercial captive-portal pattern - WiFiManager et al.): a phone's
// connectivity probe gets a real page as a 200 instead of a redirect, which is
// what makes the OS "Sign in" window pop on its own. No 302s, no Host games -
// modern browsers/Android fight both.
// Stream `tpl`, replacing each {{TOKEN}} with its value. Unknown tokens are
// emitted verbatim (a stray "{{" in the file is harmless). Chunked so the page
// never needs a big contiguous buffer. Finalizes the response.
// Token substitution, streamed off the filesystem rather than out of a buffer
// that has to hold the whole page.
//
// A token can straddle a read boundary, so the window keeps back any trailing
// bytes that might be the start of one and re-reads on top of them. The two
// stopping conditions are the ones that matter:
//
//   * a "{{" with no "}}" anywhere in a full window - emitted literally, so an
//     unclosed brace in the markup cannot wedge the loop;
//   * end of file with a partial token pending - also emitted literally, which
//     is what render_template did with the same input.
//
// TPL_WINDOW bounds the longest substitutable token, not the page. 1 KB against
// tokens like "{{RINGFIRST}}" is four orders of magnitude of headroom, and the
// guard above means overrunning it degrades to "prints the token" rather than
// to anything worse.
//
// ON THE HEAP, NOT THE STACK, and that is not a preference. The first version
// declared it as a local and the device panicked on the first request: the HTTP
// task's stack has to carry LittleFS's own read path underneath this - the crash
// was inside lfs_bd_read/esp_partition_read, and the second one landed in the
// scheduler with a corrupted task list, which is what stack overflow looks like
// once it has had a moment to spread. One kilobyte was enough.
#define TPL_WINDOW 1024

// Where the template's bytes come from: the stored file (bench override only)
// or the copy built into this image. One window-filling read over either, so
// the streamer below has a single loop and the 1 KB window stays the only
// buffer - the built-in copy is already contiguous in flash, and copying it
// whole into RAM to get a `const char *` would throw away the reason the
// streamer exists. (fmemopen() is not in ESP-IDF's newlib, so a FILE * over
// memory is not an option.)
typedef struct {
    FILE          *f;      // non-NULL: read the stored file
    const uint8_t *p;      // otherwise: the built-in bytes still to send
    size_t         left;
} tpl_src_t;

static size_t tpl_read(tpl_src_t *s, char *dst, size_t n)
{
    if (s->f) return fread(dst, 1, n, s->f);
    size_t k = (n < s->left) ? n : s->left;
    memcpy(dst, s->p, k);
    s->p    += k;
    s->left -= k;
    return k;
}

static esp_err_t stream_template(httpd_req_t *req, tpl_src_t *src,
                                 const char *const keys[], const char *const vals[], int ntok)
{
    char *buf = malloc(TPL_WINDOW);
    if (!buf) return ESP_FAIL;
    size_t have = 0;
    bool   eof  = false;

    while (!eof || have) {
        // Only ask for more when there is somewhere to put it. fread(..., 0, ...)
        // returns 0, which is indistinguishable from end-of-file here - so a full
        // window would have been read as "the page ended", silently truncating
        // everything after it.
        if (!eof && have < TPL_WINDOW) {
            size_t n = tpl_read(src, buf + have, TPL_WINDOW - have);
            if (n == 0) eof = true;
            have += n;
        }

        size_t i = 0, flush = 0;
        while (i < have) {
            if (buf[i] != '{') { i++; continue; }

            // A lone '{' at the very end might be the first half of "{{".
            if (i + 1 >= have) {
                if (eof) { i++; continue; }
                break;
            }
            if (buf[i + 1] != '{') { i++; continue; }

            size_t j = i + 2;
            while (j + 1 < have && !(buf[j] == '}' && buf[j + 1] == '}')) j++;

            if (j + 1 >= have) {
                // No closer yet. Fetch more - unless there is no more to fetch,
                // or the window is already full, in which case this is not a
                // token and pretending otherwise would loop forever.
                if (!eof && !(i == 0 && have == TPL_WINDOW)) break;
                i++;
                continue;
            }

            if (i > flush) httpd_resp_send_chunk(req, buf + flush, i - flush);

            size_t klen = j - (i + 2);
            int matched = 0;
            for (int k = 0; k < ntok; k++) {
                if (strlen(keys[k]) == klen && strncmp(buf + i + 2, keys[k], klen) == 0) {
                    if (vals[k] && vals[k][0])
                        httpd_resp_send_chunk(req, vals[k], HTTPD_RESP_USE_STRLEN);
                    matched = 1;
                    break;
                }
            }
            if (!matched) httpd_resp_send_chunk(req, buf + i, j + 2 - i);  // leave as-is

            i = j + 2;
            flush = i;
        }

        if (i > flush) httpd_resp_send_chunk(req, buf + flush, i - flush);

        // Keep whatever was not consumed and read on top of it.
        if (i < have) memmove(buf, buf + i, have - i);
        have -= i;

        if (eof && have == 0) break;
        if (eof && i == 0) {                 // nothing consumable left; emit it
            httpd_resp_send_chunk(req, buf, have);
            break;
        }
    }
    free(buf);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t send_config_page(httpd_req_t *req)
{
    device_config_t cfg;
    appcfg_load(&cfg);

    char date[16];                                 // native <input type=date> wants YYYY-MM-DD
    snprintf(date, sizeof(date), "%04d-%02d-%02d",
             cfg.trip_year, cfg.trip_month, cfg.trip_day);

    // The Wi-Fi / manifest block. In setup mode these are the whole point, so
    // they're live inputs. On the home LAN they're locked anyway, and rendering
    // them as disabled boxes was just noise - an empty password field you can't
    // read or set, and a "show password" toggle with nothing to show. Show the
    // useful part (which network, is it up) as read-only status instead.
    // " (version N)" if a pack has been applied - the answer to "did the audio
    // I sent actually land?", which a URL alone doesn't give.
    char packver[64] = "";
    {
        char v[33];
        assets_pack_version(v, sizeof(v));
        if (v[0]) snprintf(packver, sizeof(packver), " <small>version %s</small>", v);
    }

    char *wifi = malloc(1024);
    if (!wifi) return ESP_FAIL;
    if (s_ap_mode) {
        snprintf(wifi, 1024,
            "<label>Wi-Fi network</label><input name='ssid' value='%s'>"
            "<label>Wi-Fi password</label><input name='pass' type='password' placeholder='(unchanged)'>"
            "<label class='chk'><input type='checkbox' id='showpw'>Show password</label>"
            "<label>Update manifest URL</label><input name='manif' value='%s'>"
            "<label>Audio pack URL</label><input name='assetu' value='%s' placeholder='(none)'>"
            "<small>Optional, and private to this device - where its sounds come from.</small>",
            cfg.wifi_ssid, cfg.manifest_url, cfg.assets_url);
    } else {
        snprintf(wifi, 1024,
            "<div class='status'>Wi-Fi: <b>%s</b> %s<br>"
            "Updates: <b>%s</b><br>"
            "Audio pack: <b>%s</b>%s<br>"
            "<small>To change these, hold the button while powering the device on.</small></div>",
            cfg.wifi_ssid[0] ? cfg.wifi_ssid : "(none)",
            wifi_is_connected() ? "<span class='ok'>&#10003; connected</span>" : "(not connected)",
            cfg.manifest_url[0] ? cfg.manifest_url : "(none)",
            cfg.assets_url[0] ? cfg.assets_url : "(none)",
            packver);
    }

    char idlecol[10];
    snprintf(idlecol, sizeof(idlecol), "#%06lX", (unsigned long)(cfg.idle_color & 0xFFFFFF));
    char host[64], ring[8], face[8], gap[8];
    snprintf(host, sizeof(host), "%s.local", wifi_hostname());
    snprintf(ring, sizeof(ring), "%d", cfg.ring_leds);
    snprintf(face, sizeof(face), "%d", cfg.mickey_leds);
    snprintf(gap,  sizeof(gap),  "%d", cfg.gap_leds);

    // keys[] and vals[] are positional: removing one without the other shifts
    // every substitution after it, silently, and the page renders wrong values
    // into the wrong fields. Keep them edited together.
    // EMPTY when the length is unknown, not "1". The number field then renders
    // blank, which is the only rendering that asks a question - printing 1 was
    // the page agreeing with a value nobody had entered, and a browser that
    // posts the form back with 1 still in it would make the guess permanent.
    // Blank posts as absent, and absent means leave alone.
    //
    // Still clamped when it IS known: the clamp is also what lets the buffer be
    // small enough for -Wformat-truncation to stay quiet about an int that
    // could in principle be ten digits wide.
    char ttrail[8];
    snprintf(ttrail, sizeof(ttrail), "%d", (cfg.trip_trail < 0 || cfg.trip_trail > 60) ? 7 : cfg.trip_trail);
    char tdays[12] = "";
    if (appcfg_trip_len_known(&cfg)) {
        int td = cfg.trip_days;
        if (td > 366) td = 366;
        snprintf(tdays, sizeof(tdays), "%d", td);
    }

    // The Wi-Fi report section. Rendered empty on a device that has never
    // failed to join - an empty diagnostic box on a healthy reader teaches
    // people to ignore the box.
    const char *wifidiag = netdiag_have() ? WIFIDIAG_BLOCK : "";

    // Quiet hours, rendered for the page's two time inputs. "HH:MM" is what an
    // <input type=time> both reads and posts; the save handler also takes a
    // plain minute count, for the scripts that are not this page.
    char qfrom[8], qto[8], ringbot[8];
    snprintf(qfrom,   sizeof(qfrom),   "%02d:%02d",
             (cfg.quiet_from_min / 60) % 24, cfg.quiet_from_min % 60);
    snprintf(qto,     sizeof(qto),     "%02d:%02d",
             (cfg.quiet_to_min   / 60) % 24, cfg.quiet_to_min   % 60);
    snprintf(ringbot, sizeof(ringbot), "%d", cfg.ring_bottom);

    // Every address this reader answers to, so somebody about to rename it -
    // which moves {{HOST}} - can bookmark one that will not move first.
    // magicmaker-<id> is fixed for the life of the board; magicmaker is shared
    // by every unit still called that; the IP is whatever the router handed out.
    char altnames[1024] = "";
    if (!s_ap_mode) {
        char ip[20] = "";
        esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        esp_netif_ip_info_t ii;
        if (sta && esp_netif_get_ip_info(sta, &ii) == ESP_OK && ii.ip.addr)
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ii.ip));
        snprintf(altnames, sizeof(altnames),
            "<p class=\"hint\">This reader answers to all of these:</p><ul class=\"hint\">"
            "<li><a href=\"http://magicmaker-%s.local/\">magicmaker-%s.local</a> &mdash; "
            "<b>never changes</b>, whatever the name. Bookmark this one before renaming.</li>"
            "<li><a href=\"http://%s/\">%s</a> &mdash; follows the device name.</li>"
            "<li><a href=\"http://magicmaker.local/\">magicmaker.local</a> &mdash; shared by every "
            "reader on this network that answers to it, so not a safe bookmark if there is more than one.</li>"
            "%s%s%s%s%s</ul>",
            wifi_device_id(), wifi_device_id(), host, host,
            ip[0] ? "<li><a href=\"http://" : "", ip, ip[0] ? "/\">" : "", ip,
            ip[0] ? "</a> &mdash; the network address; the router may change it.</li>" : "");
    }

    const char *keys[] = { "SUFFIX", "NAME", "DATE", "TRIPDAYS", "NOTRIP", "WIFI",
                           "WIFIDIAG",
                           "FW", "ADMIN", "FWVER", "DEVID",
                           "BOOTAU", "IDLECOL", "HOST", "RING", "FACE", "GAP",
                           "RINGFIRST",
                           "QUIETON", "QFROM", "QTO", "RINGBOT", "ALTNAMES", "TTRAIL" };
    const char *vals[] = {
        s_ap_mode ? "Setup" : "Config",
        cfg.device_name,
        date,
        tdays,
        cfg.countdown_enabled ? "" : "checked",    // "No trip planned" box state
        wifi,                                      // live inputs (AP) or status (LAN)
        wifidiag,
        s_ap_mode ? FW_LIVE : FW_LOCKED,
        s_ap_mode ? ADMIN_FORMS : "",
        FW_VERSION,
        wifi_device_id(),
        cfg.boot_audio_enabled ? "checked" : "",
        idlecol,
        host,
        ring,
        face,
        gap,
        cfg.ring_first ? "checked" : "",
        cfg.quiet_on ? "checked" : "",
        qfrom,
        qto,
        ringbot,
        altnames,
        ttrail,
    };
    const int ntok = sizeof(keys) / sizeof(keys[0]);

    // STREAM the template rather than slurping it.
    //
    // This used to read the whole file into one malloc, guarded by
    // `st.st_size < 32768` and a comment saying "the page is ~1.5 KB". The page
    // reached 40 KB the day the People tab landed, so the guard started failing
    // and the device served the emergency Wi-Fi form instead - which looks
    // exactly like a device that has lost its settings, and is actually a
    // device that has grown a feature. Streaming removes the cliff: the page
    // can be any size, and peak RAM is the 1 KB window.
    //
    // The built-in copy answers unless the bench override says otherwise - see
    // "Which copy of the page answers" at the top of this file.
    tpl_src_t src = {
        .f    = www_local_open(PAGE_PATH, "r"),
        .p    = www_index_start,
        .left = (size_t)(www_index_end - www_index_start),
    };

    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_type(req, "text/html");

    esp_err_t rc = stream_template(req, &src, keys, vals, ntok);
    if (src.f) fclose(src.f);
    free(wifi);
    return rc;
}

static esp_err_t root_get(httpd_req_t *req)
{
    return send_config_page(req);   // ignore Host; the page is the page
}

// Serve one of the page's static files: the built-in copy, or the stored one
// while the bench override is on and the file exists.
static esp_err_t serve_www(httpd_req_t *req, const char *path, const char *ctype,
                           const uint8_t *start, const uint8_t *end)
{
    httpd_resp_set_type(req, ctype);
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=86400");

    FILE *f = www_local_open(path, "rb");
    if (!f) return httpd_resp_send(req, (const char *)start, (ssize_t)(end - start));

    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) { fclose(f); return ESP_FAIL; }
    fclose(f);
    return httpd_resp_send_chunk(req, NULL, 0);
}

// The real favicon + the corner logo. Registered explicitly so they win over
// the AP catch-all.
static esp_err_t favicon_get(httpd_req_t *req)
{
    return serve_www(req, PAGE_DIR "favicon.ico", "image/x-icon", www_favicon_start, www_favicon_end);
}

// A request for the logo means a browser is laying the page out, not just
// probing it - see portal_page_seen(). It's the only honest "they found it"
// signal we have in AP mode, where every URL answers with the page.
static volatile bool s_page_seen = false;
bool portal_page_seen(void)       { return s_page_seen; }
void portal_clear_page_seen(void) { s_page_seen = false; }

static esp_err_t logo_get(httpd_req_t *req)
{
    s_page_seen = true;
    return serve_www(req, PAGE_DIR "logo.png", "image/png", www_logo_start, www_logo_end);
}

// A small task that waits, then reboots - lets the HTTP response flush first.
// 4 KB, not 2: the log hook puts a 224-byte line on this stack before printf
// does its own work, and esp_restart() runs Wi-Fi's shutdown here too. On the
// bench (23 Dec 2026) a restart asked for from the page came back as a crash.
#define REBOOT_STACK 4096
static void reboot_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));
    ESP_LOGW(TAG, "Rebooting to apply new configuration");
    esp_restart();
}

// Setup mode only. The credentials are saved, the reader is about to reboot onto
// the home network, and this page - served from the SoftAP that is seconds from
// vanishing - is orphaned. Rather than "you can close this page", hand the user
// over: say what is happening, show the address to type, and quietly probe for
// the device coming back up on the LAN.
//
// The probe is an <img> load rather than fetch(): an image load is not subject
// to CORS (only reading its pixels is), so this needs nothing on the device side
// beyond the favicon already served. Cache-busted per attempt so a failed lookup
// is not remembered.
//
// The instructions are the feature and the redirect is the bonus, because three
// things here are outside our control: the phone may come back on cellular
// rather than Wi-Fi, Android's mDNS resolution of ".local" is unreliable before
// 12, and iOS's captive-portal webview tends to close itself the moment the
// network changes. In any of those cases the user still knows where to go.
#define HANDOFF_MAX 2048
static void send_handoff_page(httpd_req_t *req, const char *device_name)
{
    // Where the reader will be AFTER the reboot - derived from the name just
    // saved, which is not necessarily the one mDNS is advertising right now.
    char host[32];
    wifi_hostname_for(device_name, host, sizeof(host));

    char *page = malloc(HANDOFF_MAX);
    if (!page) {                       // no room for the nice version; say the essentials
        httpd_resp_sendstr(req,
            "<!DOCTYPE html><meta charset='utf-8'>"
            "<h2>&#9989; Saved</h2><p>The reader is restarting and will join your network.</p>");
        return;
    }

    int len = snprintf(page, HANDOFF_MAX,
        "<!DOCTYPE html><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Saved</title>"
        "<body style='font-family:system-ui,-apple-system,sans-serif;background:#101018;"
        "color:#eee;padding:2em;line-height:1.55;max-width:34em;margin:0 auto'>"
        "<h2>&#9989; Saved</h2>"
        "<p>The reader is restarting and joining your Wi-Fi network.</p>"
        "<p id='s' style='color:#ffd54a'><b>Waiting for it to come back&hellip;</b></p>"
        "<p style='color:#aaa;font-size:.92em'>Your phone should rejoin your home Wi-Fi by "
        "itself once this setup network disappears. If it does not, switch back by hand "
        "&mdash; this page keeps looking, and will jump to the reader as soon as it answers.</p>"
        // Both links are written out here rather than filled in by script: a
        // captive-portal webview that blocks JS still gets a working way in.
        "<p style='color:#aaa;font-size:.92em'>You can also just open "
        "<a href='http://%s.local/' style='color:#ffd54a'>http://%s.local/</a> yourself.</p>"
        "<p style='margin-top:1.5em'><a href='http://%s.local/' "
        "style='display:inline-block;background:#ffd54a;color:#101018;padding:.75em 1.3em;"
        "border-radius:.4em;text-decoration:none;font-weight:600'>Go to MagicMaker &rarr;</a></p>"
        "<script>"
        "var h='http://%s.local/',n=0,cur=null;"
        "function tick(){"
        "if(++n===15)document.getElementById('s').innerHTML="
        "'<b>Still waiting.</b> Check that your phone is back on your home Wi-Fi.';"
        "if(cur)cur.onload=cur.onerror=null;"   // a late reply from a stale probe is noise
        "cur=new Image();"
        "cur.onload=function(){location.replace(h);};"
        "cur.src=h+'favicon.ico?'+n;}"
        "tick();setInterval(tick,2000);"
        "</script></body>", host, host, host, host);

    // Truncation would cut the <script> mid-statement and quietly kill the
    // redirect while the page still looked fine. Say so rather than wonder.
    if (len >= HANDOFF_MAX) ESP_LOGE(TAG, "handoff page truncated (%d >= %d)", len, HANDOFF_MAX);

    httpd_resp_sendstr(req, page);
    free(page);
}

static esp_err_t save_post(httpd_req_t *req)
{
    int total = req->content_len;
    if (total <= 0 || total > 1024) total = 1024;
    char *body = calloc(1, total + 1);
    if (!body) return ESP_FAIL;

    int off = 0;
    while (off < total) {
        int r = httpd_req_recv(req, body + off, total - off);
        if (r <= 0) { free(body); return ESP_FAIL; }
        off += r;
    }

    device_config_t cfg;
    appcfg_load(&cfg);                 // keep existing values as defaults

    // Always-editable config (day-to-day, allowed in normal mode too).
    char buf[131];
    int old_y = cfg.trip_year, old_m = cfg.trip_month, old_d = cfg.trip_day;
    if (form_get(body, "name", buf, sizeof(buf))) {
        bands_sanitize_name(buf);          // same rules as band names
        strncpy(cfg.device_name, buf, sizeof(cfg.device_name) - 1);
    }
    // Native <input type=date> posts "YYYY-MM-DD". (Older three-box form still
    // parsed as a fallback so a stale cached page keeps working.)
    if (form_get(body, "trip", buf, sizeof(buf)) && buf[0]) {
        int y = 0, m = 0, d = 0;
        if (sscanf(buf, "%d-%d-%d", &y, &m, &d) == 3 && y > 0 && m >= 1 && d >= 1) {
            cfg.trip_year = y; cfg.trip_month = m; cfg.trip_day = d;
        }
    } else {
        if (form_get(body, "ty", buf, sizeof(buf))) cfg.trip_year  = atoi(buf);
        if (form_get(body, "tm", buf, sizeof(buf))) cfg.trip_month = atoi(buf);
        if (form_get(body, "td", buf, sizeof(buf))) cfg.trip_day   = atoi(buf);
    }

    // How long it lasts, from the page rather than only from the CLI. Being
    // CLI-only is why the trip sat at one day for weeks while the date was
    // right there on the form and obviously correct - the field that was wrong
    // was the one nothing showed.
    //
    // Absent leaves it alone. A script posting a date should not be silently
    // shortening somebody's holiday to a day.
    // 0 is accepted and MEANS unknown - a script can put the device back into
    // "I do not know" deliberately. An empty field posts as absent, which is
    // still leave-alone rather than a clear: a browser that has never been told
    // the length must not be able to erase one set from the CLI by saving the
    // Look and sound tab.
    if (form_get(body, "tdays", buf, sizeof(buf)) && buf[0]) {
        int d = atoi(buf);
        if (d >= 0 && d <= 366) cfg.trip_days = d;
    }
    // Welcome-home days after the trip (#65). Same absent-means-leave-alone.
    if (form_get(body, "ttrail", buf, sizeof(buf)) && buf[0]) {
        int d = atoi(buf);
        if (d >= 0 && d <= 60) cfg.trip_trail = d;
    }
    // CHECKBOXES, and the reason this is not two lines.
    //
    // An HTML checkbox posts nothing when unticked, so for a browser "absent"
    // genuinely means off. For anything else - curl, a script, the way this
    // device is actually driven - absent means "I did not mention it", and
    // treating that as off is how a one-field POST silently switched off the
    // countdown, the power-on greeting and the LED order in one go. Done that,
    // to this device, and had to restore from a backup.
    //
    // The page now posts a hidden `form=config`, which is the only honest way to
    // tell the two apart: the browser declares that the payload is complete, and
    // nothing else does. Absent a declaration, absent means LEAVE ALONE - the
    // same rule as every other write endpoint here.
    //
    // A script can still SET one, explicitly: bootau=1 / bootau=0.
    const bool whole_form = form_get(body, "form", buf, sizeof(buf));

    #define CFG_FLAG(key, field) do {                                          \
        if (form_get(body, (key), buf, sizeof(buf)))                           \
            (field) = !(buf[0] == '0' || strcmp(buf, "off")   == 0 ||          \
                                         strcmp(buf, "false") == 0);           \
        else if (whole_form) (field) = false;                                  \
    } while (0)

    CFG_FLAG("bootau",    cfg.boot_audio_enabled);
    CFG_FLAG("ringfirst", cfg.ring_first);
    CFG_FLAG("quieton",   cfg.quiet_on);

    // "No trip planned" is the inverse: ticked means no countdown.
    if (form_get(body, "notrip", buf, sizeof(buf)))
        cfg.countdown_enabled = (buf[0] == '0' || strcmp(buf, "off")   == 0 ||
                                                  strcmp(buf, "false") == 0);
    else if (whole_form) cfg.countdown_enabled = true;
    #undef CFG_FLAG

    // Quiet hours, and which way is up. Both accept "HH:MM" from the page's
    // time inputs and a plain minute count from a script, because the page is
    // not the only thing that drives this device and a support session typing
    // 1380 should not have to know the other spelling.
    #define CFG_TIME(key, field) do {                                          \
        if (form_get(body, (key), buf, sizeof(buf)) && buf[0]) {               \
            int hh = 0, mm = 0;                                                \
            if (sscanf(buf, "%d:%d", &hh, &mm) == 2)      (field) = hh * 60 + mm; \
            else if (sscanf(buf, "%d", &hh)    == 1)      (field) = hh;        \
            if ((field) < 0 || (field) > 1439) (field) = 0;                    \
        }                                                                      \
    } while (0)
    CFG_TIME("qfrom", cfg.quiet_from_min);
    CFG_TIME("qto",   cfg.quiet_to_min);
    #undef CFG_TIME

    if (form_get(body, "ringbot", buf, sizeof(buf)) && buf[0])
        cfg.ring_bottom = atoi(buf);

    // WHICH VOICE, and WHEN. Always-editable for the same reason audio_set is:
    // they change which clips play, nothing about who can reach the device.
    //
    // Empty is a legitimate value for both - it means "no preference" and "no
    // seasonal rule" - so unlike the URLs above these deliberately do NOT test
    // buf[0]. A household must be able to clear a rule from the page, and
    // requiring non-empty would make the October rule permanent once set.
    // Explicit precision rather than a bare %s: `buf` is the shared form
    // scratch and is larger than either field, so the compiler cannot prove the
    // copy fits and -Werror=format-truncation refuses it. Bounding it here says
    // what was meant anyway - take what fits, drop the rest.
    if (form_get(body, "vorder", buf, sizeof(buf)))
        snprintf(cfg.voice_order, sizeof(cfg.voice_order), "%.*s",
                 (int)sizeof(cfg.voice_order) - 1, buf);
    if (form_get(body, "vseason", buf, sizeof(buf)))
        snprintf(cfg.voice_season, sizeof(cfg.voice_season), "%.*s",
                 (int)sizeof(cfg.voice_season) - 1, buf);

    if (form_get(body, "idlecol", buf, sizeof(buf)) && buf[0]) {
        const char *h = (buf[0] == '#') ? buf + 1 : buf;      // "#RRGGBB" from <input type=color>
        cfg.idle_color = (uint32_t)strtoul(h, NULL, 16) & 0xFFFFFF;
    }
    // LED layout is per-device: every build is wired a little differently and one
    // OTA image serves several units. Clamped to what the buffers are sized for.
    if (form_get(body, "ring", buf, sizeof(buf)) && buf[0]) {
        int v = atoi(buf);
        if (v >= 1 && v <= RING_LED_MAX) cfg.ring_leds = v;
    }
    if (form_get(body, "face", buf, sizeof(buf)) && buf[0]) {
        int v = atoi(buf);
        if (v >= 0 && v <= MICKEY_LED_MAX) cfg.mickey_leds = v;
    }
    // Absent leaves it alone, as everything here does - a partial POST from a
    // script that predates this field must not silently rejoin the segments.
    if (form_get(body, "gap", buf, sizeof(buf)) && buf[0]) {
        int v = atoi(buf);
        if (v >= 0 && v <= GAP_LED_MAX) cfg.gap_leds = v;
    }

    // If the trip date moved, re-arm every band. Otherwise the once-a-day gate
    // hides the new count until tomorrow, which reads exactly like the date
    // failing to save.
    if (cfg.trip_year != old_y || cfg.trip_month != old_m || cfg.trip_day != old_d)
        countdown_reset_all();

    // Setup-only fields: honored ONLY in AP setup mode. Even if a crafted POST
    // smuggles them in over the LAN, they're ignored here (defense past the
    // disabled inputs). Empty values are skipped so a blank field never wipes.
    if (s_ap_mode) {
        if (form_get(body, "ssid", buf, sizeof(buf)) && buf[0]) {
            strncpy(cfg.wifi_ssid, buf, sizeof(cfg.wifi_ssid) - 1);
            // Being set up is not being updated: record the current feature
            // level so "what's new" stays quiet. Only when NOTHING is recorded
            // - re-joining Wi-Fi on a device that is owed the line must not
            // quietly cancel it.
            if (store_get_flag(WHATSNEW_KEY, WHATSNEW_NEVER) == WHATSNEW_NEVER)
                store_set_flag(WHATSNEW_KEY, FW_FEATURE_LEVEL);
        }
        if (form_get(body, "pass", buf, sizeof(buf)) && buf[0])
            strncpy(cfg.wifi_password, buf, sizeof(cfg.wifi_password) - 1);
        if (form_get(body, "manif", buf, sizeof(buf)) && buf[0])
            strncpy(cfg.manifest_url, buf, sizeof(cfg.manifest_url) - 1);
        // Setup-mode only, and deliberately NOT relaxed to the LAN the way
        // /api/sound was. That endpoint can add a file beside the reward
        // sounds; this one is a redirect - point it elsewhere and the next
        // sync rewrites Program/ and cd/ wholesale, in the device's own voice.
        // Contained blast radius is what earned upload its LAN access, and a
        // pack URL has none.
        //
        // It is the one field here that must be clearable, though: "stop
        // syncing audio from anywhere" has to be expressible, and an empty box
        // is how someone would say it.
        if (form_get(body, "assetu", buf, sizeof(buf))) {
            strncpy(cfg.assets_url, buf, sizeof(cfg.assets_url) - 1);
            cfg.assets_url[sizeof(cfg.assets_url) - 1] = '\0';
        }
    }
    free(body);

    appcfg_save(&cfg);

    // Apply the look immediately - the buffers are sized to the *_MAX ceilings,
    // so changing counts or colour needs no reboot. Makes dialling in the LED
    // layout for a new build a live edit rather than a flash-and-see cycle.
    leds_set_idle_color(cfg.idle_color);
    leds_set_layout(cfg.ring_leds, cfg.mickey_leds, cfg.gap_leds, cfg.ring_first);
    leds_set_ring_bottom(cfg.ring_bottom);
    quiet_refresh();          // or the page reports a window the ring ignores

    // Same idea for the voice: stored AND applied, or the page would report a
    // saved rule that the next tap ignores until somebody power-cycles. The
    // re-resolve is what actually moves the active set - handing the current id
    // back through the new order, exactly as the pack rescan does.
    media_set_voice_order(cfg.voice_order);
    countdown_set_voice_season(cfg.voice_season);
    countdown_set_audio_set(countdown_audio_set());

    httpd_resp_set_type(req, "text/html");
    if (s_ap_mode) {
        send_handoff_page(req, cfg.device_name);
        xTaskCreate(reboot_task, "reboot", REBOOT_STACK, NULL, 5, NULL);   // apply Wi-Fi change
    } else {
        // Normal-mode config change (name / trip date) - no reboot needed.
        // Re-point mDNS so "<name>.local" follows the new name immediately.
        wifi_start_mdns(cfg.device_name);
        // The page saves by fetch and stays where it is when it sees this; a
        // plain form post (no script) still gets the page below.
        httpd_resp_set_hdr(req, "X-MM-Saved", "inline");
        httpd_resp_sendstr(req,
            "<!DOCTYPE html><meta charset='utf-8'>"
            "<body style='font-family:sans-serif;background:#101018;color:#eee;padding:2em'>"
            "<h2>&#9989; Saved</h2><p>Settings updated. "
            "<a href='/' style='color:#ffd54a'>Back</a></p>"
            "<p style='color:#999;font-size:.9em'>If you renamed the device, it may take a "
            "moment for the new <b>.local</b> name to resolve (your computer caches the old one).</p></body>");
    }
    return ESP_OK;
}

// Setup-only: refuse destructive actions over the normal-mode LAN server.
static bool setup_only_or_403(httpd_req_t *req)
{
    if (s_ap_mode) return true;
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_sendstr(req, "not allowed in normal mode - enter setup mode "
                            "(hold the button while powering on)");
    return false;
}

// "Forget Wi-Fi": clear just the credentials, keep enrolled cards + settings.
static esp_err_t forget_post(httpd_req_t *req)
{
    if (!setup_only_or_403(req)) return ESP_OK;
    appcfg_clear_wifi();
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req,
        "<!DOCTYPE html><meta charset='utf-8'>"
        "<body style='font-family:sans-serif;background:#101018;color:#eee;padding:2em'>"
        "<h2>Wi-Fi forgotten</h2><p>Restarting into setup - reconnect to the "
        "MagicMaker setup network.</p></body>");
    xTaskCreate(reboot_task, "reboot", REBOOT_STACK, NULL, 5, NULL);
    return ESP_OK;
}

// "Factory reset": wipe everything (Wi-Fi, enrolled cards, flags) back to box.
static esp_err_t factory_post(httpd_req_t *req)
{
    if (!setup_only_or_403(req)) return ESP_OK;
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req,
        "<!DOCTYPE html><meta charset='utf-8'>"
        "<body style='font-family:sans-serif;background:#101018;color:#eee;padding:2em'>"
        "<h2>Factory reset</h2><p>Everything erased. Restarting fresh.</p></body>");
    store_factory_reset();
    xTaskCreate(reboot_task, "reboot", REBOOT_STACK, NULL, 5, NULL);
    return ESP_OK;
}

// Captive-portal catch-all: in AP mode EVERY unmatched URL - including the OS
// connectivity probes (/generate_204, /hotspot-detect.html, /ncsi.txt, ...) -
// gets the setup page as a 200. A non-204 / non-"Success" response is exactly
// what makes Android/iOS/Windows decide "captive portal" and pop their own
// sign-in window; serving the page in place (no redirect, no IP in the bar)
// avoids the HTTPS/redirect fights modern clients put up.
static esp_err_t captive_serve(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    return send_config_page(req);
}

// ===========================================================================
// Band manager JSON API. Day-to-day config, so it works in normal (LAN) mode
// too. A band's "action" is a sound id from sounds.c, incl. "random".
// ===========================================================================
static int read_body(httpd_req_t *req, char *buf, size_t sz)
{
    int total = req->content_len;
    if (total <= 0) { buf[0] = '\0'; return 0; }
    if (total > (int)sz - 1) total = sz - 1;
    int off = 0;
    while (off < total) {
        int r = httpd_req_recv(req, buf + off, total - off);
        if (r <= 0) return -1;
        off += r;
    }
    buf[off] = '\0';
    return off;
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!s) { httpd_resp_send_500(req); return ESP_FAIL; }
    httpd_resp_set_type(req, "application/json");
    esp_err_t r = httpd_resp_sendstr(req, s);
    cJSON_free(s);
    return r;
}

// Bytes back to hex is store.c's uid_hex() - one encoder, so the canonical
// string a handler logs is byte-for-byte the key the record is under. A second
// copy here was fine while every UID was four bytes and is a divergence waiting
// to happen now that they are not.

// Hex back to bytes, accepting either width a card can have: 8 characters for a
// 4-byte UID, 14 for a 7-byte one. The LENGTH comes back too, because it is
// part of the identity - see store.h. Anything else is rejected rather than
// read as far as it goes, which would turn a typo into a different card.
static bool hex_to_uid(const char *s, uint8_t *u, uint8_t *len)
{
    if (!s) return false;
    size_t n = strlen(s);
    if (n != 8 && n != UID_LEN_MAX * 2) return false;

    for (size_t i = 0; i < n / 2; i++) {
        int hi = hexval(s[i*2]), lo = hexval(s[i*2 + 1]);
        if (hi < 0 || lo < 0) return false;
        u[i] = (uint8_t)(hi * 16 + lo);
    }
    if (len) *len = (uint8_t)(n / 2);
    return true;
}

// The wire name for each action kind. Strings and not the enum's number,
// because a number in JSON is a value somebody has to look up, and the one
// place that mapping should exist is here.
static const char *kind_name(uint8_t k)
{
    switch (k) {
        case CARD_CLIP:  return "clip";
        case CARD_THEME: return "theme";
        case CARD_EVENT: return "event";
        default:         return "random";
    }
}

static uint8_t kind_from(const char *s)
{
    if (!s || !s[0])              return CARD_RANDOM;
    if (strcmp(s, "clip")  == 0) return CARD_CLIP;
    if (strcmp(s, "theme") == 0) return CARD_THEME;
    if (strcmp(s, "event") == 0) return CARD_EVENT;
    return CARD_RANDOM;
}

// store_list callback -> append one band object to the JSON array.
static void band_to_json(const char *uid_hex, uint8_t kind, const char *id,
                         uint8_t anim, void *ctx)
{
    cJSON *arr = (cJSON *)ctx;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "uid", uid_hex);
    char nm[BAND_NAME_MAX + 1]; bands_get_name(uid_hex, nm, sizeof(nm));
    cJSON_AddStringToObject(o, "name", nm);
    cJSON_AddStringToObject(o, "kind", kind_name(kind));
    cJSON_AddStringToObject(o, "id", id);
    // `sound` stays for the page that already reads it. It is only
    // meaningful for a clip card, so anything else reports random rather
    // than handing back a theme id in a field the page will treat as a clip.
    cJSON_AddStringToObject(o, "sound",
                            (kind == CARD_CLIP && id[0]) ? id : SOUND_RANDOM_ID);
    cJSON_AddNumberToObject(o, "anim", anim);
    cJSON_AddNumberToObject(o, "cdmode", countdown_get_mode(uid_hex));

    // Who the card is FOR. Read here rather than joined on the page,
    // because it lives under its own NVS key and the page would otherwise
    // need a second round trip per band to find out.
    uint8_t u[UID_LEN_MAX], ulen = 0;
    char who[PERSON_ID_LEN] = "";
    if (hex_to_uid(uid_hex, u, &ulen)) store_get_person(u, ulen, who, sizeof(who));
    cJSON_AddStringToObject(o, "person", who);
    cJSON_AddItemToArray(arr, o);
}

// --- people -----------------------------------------------------------------
// Household data, served only over the local network to whoever already has the
// device on their Wi-Fi. It is never published and never leaves in telemetry -
// see docs/data-model-v2.md §1.
// The STORED half of a person, written in one place because two consumers want
// it: this page's /api/people, and the backup. They have to agree on every key
// name - a backup whose `born_month` the page calls something else restores
// into a device that then shows no birthday - and the way to guarantee that is
// not to write the list twice.
static void person_fields_json(cJSON *o, const person_t *p)
{
    cJSON_AddStringToObject(o, "id",    p->id);
    cJSON_AddStringToObject(o, "label", p->label);
    // Month and day as separate numbers rather than a "12-05" string, so the
    // page never has to parse a date it did not format - and 0 stays plainly
    // "not known" instead of becoming an empty string that also means error.
    cJSON_AddNumberToObject(o, "born_month", p->birth_month);
    cJSON_AddNumberToObject(o, "born_day",   p->birth_day);
    cJSON_AddStringToObject(o, "reg",     person_reg_name(p->reg));
    cJSON_AddStringToObject(o, "aliases", p->aliases);
}

static void person_to_json(const person_t *p, void *ctx)
{
    cJSON *o = cJSON_CreateObject();
    person_fields_json(o, p);

    int cards = 0, occs = 0;
    person_refs(p->id, &cards, &occs);
    cJSON_AddNumberToObject(o, "cards",     cards);
    cJSON_AddNumberToObject(o, "occasions", occs);

    cJSON_AddItemToArray((cJSON *)ctx, o);
}

// What each occasion will sound like, before anybody taps.
//
// Derived on the way past and never stored - media_set_dir() is a RAM walk, so
// there is nothing here worth caching, and a cached answer would be wrong from
// the moment a pack was installed until something refreshed it.
//
// `pack` is a SLUG and never a number, per media.h: a number that reaches a
// screen is a bug. `why` is spelled out rather than left to be inferred from
// the other fields, because the whole point of this endpoint is answering "why
// did it sound like that" to somebody who should not have to know the rules.
// The voice as the device holds it: order, season, what the season picks
// today (a dev date moves "today"), the packs in resolved order, and each
// occasion's pack. One builder for GET and for the POST that just changed it.
// A stored slug csv as a JSON array: plain strings, or with `installed`
// {"slug":"halloween-sounds","installed":true} objects.
static void slugs_json(cJSON *arr, const char *csv, bool installed)
{
    if (!arr || !csv) return;
    const char *p = csv;
    while (*p) {
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        char slug[CUEPACK_SLUG_MAX];
        if (len > 0 && len < sizeof(slug)) {
            memcpy(slug, p, len);
            slug[len] = '\0';
            if (!installed) {
                cJSON_AddItemToArray(arr, cJSON_CreateString(slug));
            } else {
                cJSON *o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "slug", slug);
                cJSON_AddBoolToObject(o, "installed", media_pack_num_by_slug(slug) >= 0);
                cJSON_AddItemToArray(arr, o);
            }
        }
        if (!end) break;
        p = end + 1;
    }
}

// Is pak/<num> a VOICE pack, and what does it call itself? Read off its own
// pack.json when a page asks (media.h: display strings are not cached). A
// pack.json with no "kind" predates the field; it counts as a voice only if it
// carries themes, since a cue pack never does. `label` falls back to `slug`.
static bool pack_is_voice(int num, const char *slug, char *label, size_t sz)
{
    snprintf(label, sz, "%s", slug);
    char path[48];
    snprintf(path, sizeof(path), "/spiffs/pak/%d/pack.json", num);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char *buf = malloc(4097);
    if (!buf) { fclose(f); return false; }
    size_t got = fread(buf, 1, 4096, f);
    fclose(f);
    buf[got] = '\0';
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) return false;

    const cJSON *kind = cJSON_GetObjectItem(root, "kind");
    const cJSON *lab  = cJSON_GetObjectItem(root, "label");
    const cJSON *sets = cJSON_GetObjectItem(root, "sets");
    bool voice = cJSON_IsString(kind) ? strcmp(kind->valuestring, "voice") == 0
                                      : (cJSON_IsArray(sets) && cJSON_GetArraySize(sets) > 0);
    if (cJSON_IsString(lab) && lab->valuestring[0]) snprintf(label, sz, "%s", lab->valuestring);
    cJSON_Delete(root);
    return voice;
}

static cJSON *voice_state_json(void)
{
    device_config_t cfg;
    appcfg_load(&cfg);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "order",  cfg.voice_order);
    cJSON_AddStringToObject(root, "season", cfg.voice_season);

    char today[MEDIA_VOICE_ORDER_LEN];
    countdown_season_now(today, sizeof(today));
    cJSON_AddStringToObject(root, "season_today", today);
    // The calendar-linked cue packs layered right now, winner first - the same
    // kind of fact as season_today, and it follows a dev date the same way.
    slugs_json(cJSON_AddArrayToObject(root, "cue_packs_live"), sounds_occasion_packs(), false);

    cJSON *packs = cJSON_AddArrayToObject(root, "packs");
    for (int i = 0; ; i++) {
        int num = media_pack_num_pref(i);
        if (num < 0) break;
        char slug[MEDIA_SLUG_MAX];
        if (media_pack_slug(num, slug, sizeof(slug))) cJSON_AddItemToArray(packs, cJSON_CreateString(slug));
    }

    // Only the packs a season or an order can sensibly name: kind "voice", in
    // voice order. "packs" above stays every installed pack, for its callers.
    cJSON *voices = cJSON_AddArrayToObject(root, "voices");
    for (int i = 0; ; i++) {
        int num = media_pack_num_pref(i);
        if (num < 0) break;
        char slug[MEDIA_SLUG_MAX], label[64];
        if (!media_pack_slug(num, slug, sizeof(slug))) continue;
        if (!pack_is_voice(num, slug, label, sizeof(label))) continue;
        cJSON *v = cJSON_CreateObject();
        cJSON_AddStringToObject(v, "slug",  slug);
        cJSON_AddStringToObject(v, "label", label);
        cJSON_AddItemToArray(voices, v);
    }

    cJSON *arr = cJSON_AddArrayToObject(root, "occasions");
    cd_preview_t *p = calloc(OCC_SLOT_MAX, sizeof(cd_preview_t));
    if (p) {
        int n = countdown_voice_preview(p, OCC_SLOT_MAX);
        for (int i = 0; i < n; i++) {
            cJSON *j = cJSON_CreateObject();
            cJSON_AddNumberToObject(j, "slot",  p[i].slot);
            cJSON_AddStringToObject(j, "label", p[i].label);
            cJSON_AddStringToObject(j, "theme", p[i].theme);
            cJSON_AddStringToObject(j, "pack",  p[i].pack);
            cJSON_AddBoolToObject  (j, "pinned",   p[i].pinned);
            cJSON_AddBoolToObject  (j, "seasonal", p[i].seasonal);
            cJSON_AddStringToObject(j, "why",
                p[i].pinned   ? "pinned" :
                p[i].seasonal ? "season" :
                p[i].pack[0]  ? "order"  : "none");
            cJSON_AddItemToArray(arr, j);
        }
        free(p);
    }
    return root;
}

static esp_err_t api_voice_get(httpd_req_t *req)
{
    return send_json(req, voice_state_json());
}

static esp_err_t voice_fail(httpd_req_t *req, const char *status, const char *msg)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "ok", false);
    cJSON_AddStringToObject(j, "error", msg);
    httpd_resp_set_status(req, status);
    return send_json(req, j);
}

static bool pack_installed(const char *slug)
{
    for (int i = 0; i < media_pack_count(); i++) {
        char have[MEDIA_SLUG_MAX];
        if (media_pack_slug(media_pack_num(i), have, sizeof(have)) && strcmp(have, slug) == 0) return true;
    }
    return false;
}

static void note_uninstalled(const char *slug, void *arg)
{
    cJSON *arr = arg;
    if (pack_installed(slug)) return;
    const cJSON *it;
    cJSON_ArrayForEach(it, arr)
        if (cJSON_IsString(it) && strcmp(it->valuestring, slug) == 0) return;
    cJSON_AddItemToArray(arr, cJSON_CreateString(slug));
}

// POST /api/voice  JSON {"season":"MM-DD..MM-DD=pack;...", "order":"pack,pack"}
//
// ABSENT MEANS LEAVE ALONE; "" (or null) clears. Both fields are checked before
// either is stored (voicerule.h), so a refused request changes nothing. Stored
// and applied live, exactly as /save does, and answered with GET /api/voice's
// object plus "ok" and "not_installed": the slugs the request named that no
// installed pack has - a warning, not a refusal, because naming a pack before
// installing it is allowed.
static esp_err_t api_voice_post(httpd_req_t *req)
{
    char body[512];
    if (req->content_len <= 0)                 return voice_fail(req, "400 Bad Request", "empty body");
    if (req->content_len >= (int)sizeof(body)) return voice_fail(req, "400 Bad Request", "body too long");
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    cJSON *root = cJSON_Parse(body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return voice_fail(req, "400 Bad Request", "body must be a JSON object");
    }
    const cJSON *js = cJSON_GetObjectItem(root, "season");
    const cJSON *jo = cJSON_GetObjectItem(root, "order");
    if (!js && !jo) {
        cJSON_Delete(root);
        return voice_fail(req, "400 Bad Request", "nothing to change - send season and/or order");
    }

    char season[VOICE_RULE_TEXT_MAX], order[VOICE_RULE_TEXT_MAX], why[200];
    const char *err = NULL;
    #define TAKE(j, name, dst) do {                                                  \
        if (!(j) || err) break;                                                      \
        if (cJSON_IsNull(j)) { (dst)[0] = '\0'; break; }                            \
        if (!cJSON_IsString(j)) { err = name " must be a string or null"; break; }   \
        if (strlen((j)->valuestring) >= sizeof(dst)) {                               \
            err = name " is longer than 127 characters"; break; }                    \
        snprintf((dst), sizeof(dst), "%s", (j)->valuestring);                        \
    } while (0)
    TAKE(js, "season", season);
    TAKE(jo, "order",  order);
    #undef TAKE
    bool has_s = js != NULL, has_o = jo != NULL;
    cJSON_Delete(root);
    if (err) return voice_fail(req, "400 Bad Request", err);
    if (has_s && !voice_season_ok(season, why, sizeof(why))) return voice_fail(req, "400 Bad Request", why);
    if (has_o && !voice_order_ok(order,  why, sizeof(why))) return voice_fail(req, "400 Bad Request", why);

    device_config_t cfg;
    appcfg_load(&cfg);
    if (has_s) snprintf(cfg.voice_season, sizeof(cfg.voice_season), "%.*s", (int)sizeof(cfg.voice_season) - 1, season);
    if (has_o) snprintf(cfg.voice_order,  sizeof(cfg.voice_order),  "%.*s", (int)sizeof(cfg.voice_order) - 1,  order);
    appcfg_save(&cfg);

    // Applied the way /save applies them, or the next tap ignores the rule
    // until somebody power-cycles.
    media_set_voice_order(cfg.voice_order);
    countdown_set_voice_season(cfg.voice_season);
    countdown_set_audio_set(countdown_audio_set());
    ESP_LOGI(TAG, "voice set over the API:%s%s", has_s ? " season" : "", has_o ? " order" : "");

    cJSON *out = voice_state_json();
    cJSON_AddBoolToObject(out, "ok", true);
    cJSON *ni = cJSON_AddArrayToObject(out, "not_installed");
    if (has_s) voice_slugs(season, true,  note_uninstalled, ni);
    if (has_o) voice_slugs(order,  false, note_uninstalled, ni);
    return send_json(req, out);
}

static esp_err_t api_people_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr  = cJSON_AddArrayToObject(root, "people");
    person_list(person_to_json, arr);
    cJSON_AddNumberToObject(root, "max", PERSON_MAX);
    return send_json(req, root);
}

static esp_err_t api_person_post(httpd_req_t *req)
{
    char body[512];
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    char id[PERSON_ID_LEN];
    if (!form_get(body, "id", id, sizeof(id))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no id"); return ESP_OK;
    }

    // Read-modify-write, so the page can send one field without silently
    // clearing the others. A form that posts a label should not be able to
    // forget somebody's birthday by omission.
    person_t p;
    if (!person_get(id, &p)) {
        memset(&p, 0, sizeof(p));
        snprintf(p.id, sizeof(p.id), "%s", id);
    }

    // Each field reads into a buffer its own size, so an over-long value is cut
    // by form_get at the point it is read rather than by a copy afterwards -
    // which is where a 64-byte alias buffer would have silently overrun a
    // 32-byte label.
    char lbl[PERSON_LABEL_LEN];
    if (form_get(body, "label", lbl, sizeof(lbl))) {
        bands_sanitize_name(lbl);                 // same rules as a band name
        snprintf(p.label, sizeof(p.label), "%s", lbl);
    }

    char reg[16];
    if (form_get(body, "reg", reg, sizeof(reg))) p.reg = person_reg_from(reg);

    char ali[PERSON_ALIAS_LEN];
    if (form_get(body, "aliases", ali, sizeof(ali))) {
        // Not bands_sanitize_name(): PERSON_ALIAS_LEN is twice BAND_NAME_MAX, so
        // the name cap would cut "Joe,Joseph,Joey,Jojo,Joseph M" in half and save
        // the remainder without a word about it. form_get has already bounded the
        // length to the buffer; the character strip is all that is wanted here.
        bands_sanitize_text(ali);
        snprintf(p.aliases, sizeof(p.aliases), "%s", ali);
    }

    char buf[16];
    if (form_get(body, "born", buf, sizeof(buf))) {
        int m = 0, d = 0;
        if (buf[0] == '\0' || strcmp(buf, "-") == 0) { p.birth_month = 0; p.birth_day = 0; }
        else if (sscanf(buf, "%d-%d", &m, &d) == 2 &&
                 m >= 1 && m <= 12 && d >= 1 && d <= 31) {
            p.birth_month = (uint8_t)m; p.birth_day = (uint8_t)d;
        } else {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "born must be MM-DD"); return ESP_OK;
        }
    }

    esp_err_t r = person_set(&p);
    if (r == ESP_ERR_INVALID_ARG) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "id must be lower-case letters, digits or '-'");
        return ESP_OK;
    }
    if (r != ESP_OK) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "full"); return ESP_OK; }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

static esp_err_t api_person_delete(httpd_req_t *req)
{
    char body[128];
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    char id[PERSON_ID_LEN];
    if (!form_get(body, "id", id, sizeof(id))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no id"); return ESP_OK;
    }

    // Counted BEFORE the delete, and reported back rather than acted on. The
    // page tells the owner what still names this person; it does not quietly
    // clear six cards on their behalf.
    int cards = 0, occs = 0;
    person_refs(id, &cards, &occs);
    person_del(id);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "cards",     cards);
    cJSON_AddNumberToObject(root, "occasions", occs);
    return send_json(req, root);
}

// --- addresses --------------------------------------------------------------
// What a voice calls a person. Household plane like the person itself, and the
// half of it that is genuinely irreplaceable: a birthdate can be asked for
// again, but "we call him Bud" is a thing somebody noticed once and typed in,
// and it currently exists only here and only over a serial cable.
//
// Wire names rather than the enum's numbers, for the reason kind_name() gives
// further up: a number in JSON is a value somebody has to look up, and this
// file is meant to be readable by the person whose backup it is.
//
// Both readers are TOTAL - an unrecognised word reads as the safe default
// rather than rejecting the record, which is the same rule person_reg_from()
// follows. A restore that dropped a nickname because a later firmware had
// spelled its origin differently would lose the exact thing this is here to
// protect.
static const char *addr_form_name(uint8_t f)
{
    return (f == ADDR_POSSESSIVE) ? "possessive" : "vocative";
}

static uint8_t addr_form_from(const char *s)
{
    return (s && strcmp(s, "possessive") == 0) ? ADDR_POSSESSIVE : ADDR_VOCATIVE;
}

static const char *addr_origin_name(uint8_t o)
{
    switch (o) {
        case ADDR_GENERIC: return "generic";
        case ADDR_SYNTH:   return "synth";
        default:           return "recorded";
    }
}

static uint8_t addr_origin_from(const char *s)
{
    if (!s) return ADDR_RECORDED;
    if (strcmp(s, "generic") == 0) return ADDR_GENERIC;
    if (strcmp(s, "synth")   == 0) return ADDR_SYNTH;
    return ADDR_RECORDED;
}

// --- settings export / import ----------------------------------------------
// One file holding everything the owner chose, so a change that has to break
// stored data can ship without un-enrolling anybody: export, update, import.
//
// An ENDPOINT rather than something scraped out of the rendered page. The page
// shows only what it happens to draw - it has never listed the LED layout or
// the idle colour - and it changes shape every time the HTML does. Restoring is
// the half that matters, and you cannot restore from a screenshot.
//
// WI-FI IS NOT IN HERE AT ALL - not the password, and not the SSID either.
//
// The password is obvious: this is a file people mail to themselves, and a
// plaintext credential in it outlives every good intention about where it gets
// stored. The SSID is the less obvious half. It could not be imported anyway -
// applying a network name without its password takes a working device offline,
// the one state where the web page can't be reached to undo it - so carrying it
// bought nothing and put the name of somebody's home network in a file that
// travels. A field that can only be read and never applied is not a backup of
// anything; it is just a leak with a schema.
//
// Re-provisioning is the button-hold setup portal, which is where it belongs.
#define EXPORT_SCHEMA 1

// ---------------------------------------------------------------------------
// POST /api/time  {"epoch":1793491200,"tz":"EST5EDT,M3.2.0,M11.1.0"}
//
// The browser knows both, and it is already talking to us. NTP serves UTC and
// carries no timezone by design, so the zone can only ever be told to us - and
// on a device with no internet (a demo on a phone hotspot, a house with no
// Wi-Fi) this is the ONLY way it learns the date at all.
//
// Deliberately not authenticated beyond being on the device's own network:
// so is every other setting here, and a wrong clock is recoverable.
// ---------------------------------------------------------------------------
// --- /api/time ---------------------------------------------------------------
// The calendar's clock as JSON: the real time, the date the calendar is using,
// the dev date if one is active, and what a tap would say today. One builder for
// GET and for a POST that carried dev_date, so the two cannot drift apart.
//
// `due` is countdown_due_preview(), not countdown_due(): asking must not spend
// a band's greeting. See countdown.h for why the answer is a chance, not a roll.
// Its own frame, and noinline so the compiler cannot fold it back in: a
// device_config_t is about a kilobyte, and time_state_json() goes on to run the
// whole occasion walk underneath it - which loads another one - on the web
// server's stack. That stacking is what overflowed it.
static __attribute__((noinline)) const char *clock_src_name(void)
{
    device_config_t cfg;
    appcfg_load(&cfg);
    return cfg.clock_src == CLOCK_SRC_NTP      ? "ntp"
         : cfg.clock_src == CLOCK_SRC_BROWSER  ? "browser"
         : cfg.clock_src == CLOCK_SRC_ESTIMATE ? "estimate"
                                               : "set";
}

static cJSON *time_state_json(const uint8_t *uid, uint8_t uid_len)
{
    cJSON *j = cJSON_CreateObject();
    if (!j) return NULL;

    struct tm t;
    char buf[40];
    bool set = ntp_localtime_real(&t);
    if (set) {
        strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S%z", &t);
        cJSON_AddStringToObject(j, "real", buf);
    } else {
        cJSON_AddNullToObject(j, "real");
    }

    cJSON_AddStringToObject(j, "clock", set ? clock_src_name() : "none");

    if (ntp_localtime(&t)) {
        strftime(buf, sizeof(buf), "%Y-%m-%d", &t);
        cJSON_AddStringToObject(j, "today", buf);
    } else {
        cJSON_AddNullToObject(j, "today");
    }

    char dev[11];
    int left = 0;
    if (ntp_dev_date_get(dev, sizeof(dev), &left)) cJSON_AddStringToObject(j, "dev_date", dev);
    else                                           cJSON_AddNullToObject(j, "dev_date");
    cJSON_AddNumberToObject(j, "expires_in_s", left);

    cJSON *due = cJSON_AddObjectToObject(j, "due");
    cd_due_preview_t *pv = malloc(sizeof(*pv));
    if (!due || !pv) {
        if (due) cJSON_AddStringToObject(due, "reason", "out of memory");
        free(pv);
        return j;
    }
    countdown_due_preview(uid, uid_len, pv);

    cJSON_AddStringToObject(due, "band", uid_len ? "card" : "button");
    if (pv->reason) cJSON_AddStringToObject(due, "reason", pv->reason);
    else            cJSON_AddNullToObject(due, "reason");

    if (pv->winner >= 0) {
        const cd_due_row_t *w = &pv->row[pv->winner];
        cJSON_AddStringToObject(due, "winner", w->id);
        cJSON_AddStringToObject(due, "theme", w->theme);
        cJSON_AddStringToObject(due, "pack", w->pack);
        cJSON_AddStringToObject(due, "dir", w->dir);
        cJSON_AddNumberToObject(due, "days", w->days);
        cJSON_AddStringToObject(due, "tier", pv->tier ? pv->tier : "");
        cJSON_AddBoolToObject(due, "forced", w->forced);
        cJSON_AddNumberToObject(due, "chance", w->chance);
    } else {
        cJSON_AddNullToObject(due, "winner");
    }

    cJSON *clips = cJSON_AddArrayToObject(due, "clips");
    for (int i = 0; clips && i < pv->clips; i++)
        cJSON_AddItemToArray(clips, cJSON_CreateString(pv->paths[i]));

    cJSON *rows = cJSON_AddArrayToObject(due, "occasions");
    for (int i = 0; rows && i < pv->n; i++) {
        const cd_due_row_t *r = &pv->row[i];
        cJSON *o = cJSON_CreateObject();
        if (!o) break;
        cJSON_AddStringToObject(o, "id", r->id);
        cJSON_AddStringToObject(o, "label", r->label);
        cJSON_AddNumberToObject(o, "days", r->days);
        cJSON_AddNumberToObject(o, "span", r->span);
        cJSON_AddStringToObject(o, "theme", r->theme);
        cJSON_AddStringToObject(o, "pack", r->pack);
        cJSON_AddStringToObject(o, "dir", r->dir);
        cJSON_AddNumberToObject(o, "chance", r->chance);
        cJSON_AddBoolToObject(o, "forced", r->forced);
        cJSON_AddBoolToObject(o, "not_theirs", r->not_theirs);
        cJSON_AddBoolToObject(o, "would_win", i == pv->winner);
        cJSON_AddItemToArray(rows, o);
    }
    free(pv);
    return j;
}

static esp_err_t send_json_obj(httpd_req_t *req, cJSON *j)
{
    char *s = j ? cJSON_PrintUnformatted(j) : NULL;
    cJSON_Delete(j);
    if (!s) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory"); return ESP_OK; }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t rc = httpd_resp_sendstr(req, s);
    free(s);
    return rc;
}

// GET /api/time[?uid=<hex>] - the state above. `uid` previews a specific card
// (an owners-only occasion answers differently for its owner); absent means the
// button, the same default `countdown due` uses.
static esp_err_t api_time_get(httpd_req_t *req)
{
    uint8_t u[UID_LEN_MAX], ulen = 0;
    char q[64], hex[24];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK
        && httpd_query_key_value(q, "uid", hex, sizeof(hex)) == ESP_OK && hex[0]) {
        if (!hex_to_uid(hex, u, &ulen)) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "uid must be hex");
            return ESP_OK;
        }
    }
    esp_err_t rc = send_json_obj(req, time_state_json(u, ulen));
    // This handler does the most work of any on the server's task (the
    // preview walks every occasion and assembles a sentence), so it reports
    // what stack it left. The first version overflowed.
    ESP_LOGI(TAG, "GET /api/time: httpd stack headroom %u bytes",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    return rc;
}

// POST /api/time - JSON, unlike most of this API, because it always was.
//
//   {"epoch":N,"tz":"..."}          the browser clock, exactly as before
//   {"dev_date":"YYYY-MM-DD"}       pretend today is that date (dev_hours 1-24,
//                                   default 4); "" or null ends it
//
// ABSENT MEANS LEAVE ALONE: a body without dev_date never touches a dev date,
// and a body with only dev_date never touches the clock. A dev date answers with
// the full state, so the caller sees what it just caused.
static esp_err_t api_time_post(httpd_req_t *req)
{
    char buf[192];
    int  len = req->content_len < (int)sizeof(buf) - 1 ? req->content_len : (int)sizeof(buf) - 1;
    int  got = httpd_req_recv(req, buf, len);
    if (got <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty"); return ESP_OK; }
    buf[got] = '\0';

    cJSON *root = cJSON_Parse(buf);
    if (!root) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_OK; }

    cJSON *je = cJSON_GetObjectItem(root, "epoch");
    cJSON *jz = cJSON_GetObjectItem(root, "tz");
    cJSON *jd = cJSON_GetObjectItem(root, "dev_date");
    cJSON *jh = cJSON_GetObjectItem(root, "dev_hours");

    if (!jd) {
        int64_t epoch = cJSON_IsNumber(je) ? (int64_t)je->valuedouble : 0;
        const char *tz = cJSON_IsString(jz) ? jz->valuestring : NULL;

        bool ok = ntp_set_from_epoch(epoch, tz);
        cJSON_Delete(root);

        // "declined" is a normal answer, not an error: an NTP-synced device says no
        // to a phone, and the page should treat that as fine rather than a failure.
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, ok ? "{\"ok\":true}" : "{\"ok\":false,\"reason\":\"declined\"}");
        return ESP_OK;
    }

    // A clock in the same body is still honoured - but first, so a dev date is
    // measured from the clock the caller just supplied.
    if (je || jz) {
        int64_t epoch = cJSON_IsNumber(je) ? (int64_t)je->valuedouble : 0;
        ntp_set_from_epoch(epoch, cJSON_IsString(jz) ? jz->valuestring : NULL);
    }

    bool was = ntp_dev_date_get(NULL, 0, NULL);
    const char *refused = NULL;
    if (cJSON_IsNull(jd) || (cJSON_IsString(jd) && !jd->valuestring[0])) {
        ntp_dev_date_clear();
        // Only when one was active: a defensive clear must not re-arm every
        // band's greeting on a device that was never pretending.
        if (was) { countdown_reset_all(); sounds_occasions_mark_dirty(); }
    } else if (cJSON_IsString(jd)) {
        int y = 0, m = 0, d = 0;
        char tail;
        int hours = cJSON_IsNumber(jh) ? (int)jh->valuedouble : 0;
        if (sscanf(jd->valuestring, "%4d-%2d-%2d%c", &y, &m, &d, &tail) != 3) {
            cJSON_Delete(root);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "dev_date must be YYYY-MM-DD");
            return ESP_OK;
        }
        if (ntp_dev_date_set(y, m, d, hours)) {
            // Same as a trip-date change: without it the daily gate hides the
            // new date's words until tomorrow, and stepping day by day is the
            // whole point.
            countdown_reset_all();
            sounds_occasions_mark_dirty();     // cue-pack windows follow the date too
        } else {
            refused = "no clock yet, or no such date";
        }
    } else {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "dev_date must be a string or null");
        return ESP_OK;
    }
    cJSON_Delete(root);

    cJSON *j = time_state_json(NULL, 0);
    if (j) {
        cJSON_AddBoolToObject(j, "ok", refused == NULL);
        if (refused) cJSON_AddStringToObject(j, "error", refused);
    }
    return send_json_obj(req, j);
}

// The STORED half of an occasion. Written once, for the same reason
// person_fields_json() exists: the backup and the occasion routes further down
// have to agree on every key name, and the way to guarantee that is not to keep
// two lists of them. A backup whose `trail_days` the page spells differently
// restores an occasion the page then cannot edit, and neither half looks wrong
// on its own.
//
// Derived state is deliberately absent. Which phase an occasion is in, and how
// many days away it is, are recomputed from the clock on every call and never
// stored - occasions.h argues that at length - so the API adds them because a
// screen wants them, and a backup must not carry them because a backup is owner
// intent and a phase is a fact with an expiry date.
//
// `flags` goes out as the raw byte as well as (in the API) named booleans. The
// byte is what round-trips: a bit this build has no name for is a bit a later
// build gave a meaning to, and dropping it from a backup would quietly clear it
// on restore.
static void occ_fields_json(cJSON *j, const occasion_t *o)
{
    cJSON_AddStringToObject(j, "id",    o->id);
    cJSON_AddStringToObject(j, "label", o->label);
    cJSON_AddStringToObject(j, "icon",  o->icon);
    cJSON_AddNumberToObject(j, "year",  o->year);
    cJSON_AddNumberToObject(j, "month", o->month);
    cJSON_AddNumberToObject(j, "day",   o->day);
    cJSON_AddNumberToObject(j, "lead_days", o->lead_days);
    cJSON_AddNumberToObject(j, "flags", o->flags);
    // Everything v2 added, none of which used to be exported - so a restore
    // silently dropped WHOSE an occasion is, WHICH VOICE says it, and HOW
    // LONG it lasts. The anniversary exists to be owned by two people and came
    // back owned by nobody; the trip came back one day long.
    // THE FIRST ENTRY OF `owners` BELOW, and nothing else. It is emitted for
    // the same reason the record still carries it: it is what a build older
    // than v6 reads, and what every script and every curl in a notebook already
    // sends. A reader that wants the whole answer wants `owners`.
    cJSON_AddStringToObject(j, "owner", o->owner);
    cJSON_AddStringToObject(j, "theme", o->theme);
    cJSON_AddNumberToObject(j, "trail_days", o->trail_days);
    cJSON_AddNumberToObject(j, "span_days",  o->span_days);
    cJSON_AddNumberToObject(j, "feed_num",   o->feed_num);

    // WHOSE IT IS, IN ORDER. An ARRAY and not the stored comma-separated
    // string, because JSON already has an ordered list and the ORDER IS THE
    // SETTING: "Mom and Dad" and "Dad and Mom" are the same two slugs, the
    // record cannot say which one this house says out loud, and a caller
    // handed a string would have to re-split it - which is one more place to
    // get a separator wrong, on the one artefact nobody gets to re-do.
    //
    // Read through occ_owner_at() rather than off the field, so a v5 record
    // that only ever had `owner` arrives here as a list of one instead of as an
    // empty array. Everything above this line in the file already cannot tell
    // the two apart, and neither should the wire.
    cJSON *own = cJSON_AddArrayToObject(j, "owners");
    if (own) {
        char slug[PERSON_ID_LEN];
        for (int n = 0; occ_owner_at(o, n, slug, sizeof(slug)); n++)
            cJSON_AddItemToArray(own, cJSON_CreateString(slug));
    }

    // What to call them INSTEAD of conjoining the list. Emitted even when it is
    // empty, and that is deliberate: an absent key means "this firmware has no
    // such field" and an empty string means "this household chose no group
    // name", and an importer has to be able to tell those apart.
    cJSON_AddStringToObject(j, "group", o->group);
}

// person_list callback -> one person object into the backup's `people` array.
//
// Deliberately NOT person_to_json: that one also reports how many cards and
// occasions name this person, and both of those are derived by scanning records
// that are already in this same file. A stored copy of a derived number is a
// number that can be wrong, and on a restore it would be wrong immediately -
// the counts describe the device the backup came off, not the one it lands on.
static void person_export_json(const person_t *p, void *ctx)
{
    cJSON *o = cJSON_CreateObject();
    person_fields_json(o, p);
    cJSON_AddItemToArray((cJSON *)ctx, o);
}

// person_list callback -> "<person-id>": [ ...their addresses... ]
//
// Hung off the person rather than flattened into rows carrying a person field,
// because that is how they are stored (one blob per person) and because it
// gives the import's "absent means leave alone" an obvious unit: a person who
// is not a key here is a person this file says nothing about. Flattened, the
// import would have to infer absence by scanning, and "no rows for Joe" and
// "Joe has no names" would be the same bytes.
//
// Somebody with nothing recorded contributes no key at all. That is not a
// special case being smuggled in - on the device those really are one state,
// because addr_clear() erases the record rather than storing a count of zero.
static void addr_export_json(const person_t *p, void *ctx)
{
    address_t list[ADDR_MAX];
    int n = addr_list(p->id, list, ADDR_MAX);
    if (n <= 0) return;

    cJSON *arr = cJSON_AddArrayToObject((cJSON *)ctx, p->id);
    if (!arr) return;
    for (int i = 0; i < n; i++) {
        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "voice",  list[i].voice);
        cJSON_AddStringToObject(a, "text",   list[i].text);
        cJSON_AddStringToObject(a, "clip",   list[i].clip);
        cJSON_AddStringToObject(a, "form",   addr_form_name(list[i].form));
        cJSON_AddStringToObject(a, "origin", addr_origin_name(list[i].origin));
        cJSON_AddNumberToObject(a, "weight", list[i].weight);
        cJSON_AddItemToArray(arr, a);
    }
}

static esp_err_t api_export_get(httpd_req_t *req)
{
    device_config_t cfg;
    appcfg_load(&cfg);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "schema", EXPORT_SCHEMA);
    cJSON_AddStringToObject(root, "firmware", FW_VERSION);
    cJSON_AddStringToObject(root, "device_name", cfg.device_name);

    cJSON *c = cJSON_AddObjectToObject(root, "config");
    cJSON_AddNumberToObject(c, "trip_year",  cfg.trip_year);
    cJSON_AddNumberToObject(c, "trip_month", cfg.trip_month);
    cJSON_AddNumberToObject(c, "trip_day",   cfg.trip_day);
    cJSON_AddStringToObject(c, "trip_label", cfg.trip_label);
    cJSON_AddStringToObject(c, "trip_icon",  cfg.trip_icon);
    // How long the trip LASTS. Missing here until now, so a restored backup put
    // the household back on a one-day trip - the exact wrong value, because it
    // is also the default, so nothing about it looks restored-incorrectly.
    cJSON_AddNumberToObject(c, "trip_days",  cfg.trip_days);
    cJSON_AddBoolToObject  (c, "countdown_enabled", cfg.countdown_enabled);
    cJSON_AddBoolToObject  (c, "idle_led_enabled",  cfg.idle_led_enabled);
    cJSON_AddBoolToObject  (c, "boot_audio_enabled",cfg.boot_audio_enabled);
    cJSON_AddNumberToObject(c, "idle_color",  cfg.idle_color);
    cJSON_AddNumberToObject(c, "ring_leds",   cfg.ring_leds);
    cJSON_AddNumberToObject(c, "mickey_leds", cfg.mickey_leds);
    cJSON_AddNumberToObject(c, "gap_leds",    cfg.gap_leds);
    cJSON_AddBoolToObject  (c, "ring_first",  cfg.ring_first);
    cJSON_AddNumberToObject(c, "ring_bottom", cfg.ring_bottom);
    cJSON_AddNumberToObject(c, "quiet_from_min", cfg.quiet_from_min);
    cJSON_AddNumberToObject(c, "quiet_to_min",   cfg.quiet_to_min);
    cJSON_AddBoolToObject  (c, "quiet_on",       cfg.quiet_on);
    cJSON_AddStringToObject(c, "audio_set",   cfg.audio_set);
    cJSON_AddStringToObject(c, "voice_order", cfg.voice_order);
    cJSON_AddStringToObject(c, "voice_season", cfg.voice_season);
    // The timezone is owner intent, not cached content: it is told to the
    // device and cannot be recovered from anywhere else. clock_src stays out
    // - that is a fact about a boot, not a preference.
    cJSON_AddStringToObject(c, "tz",          cfg.tz);
    cJSON_AddStringToObject(c, "manifest_url",cfg.manifest_url);
    cJSON_AddStringToObject(c, "assets_url",  cfg.assets_url);
    // Both beta pointers travel with a backup; the CHANNEL deliberately does
    // not. Restoring a bench unit's backup onto the gift must not quietly put
    // the gift on beta - and these two are inert until something does.
    cJSON_AddStringToObject(c, "ota_beta_url",   cfg.ota_beta_url);
    cJSON_AddStringToObject(c, "assets_beta_url",cfg.assets_beta_url);

    // Slot 0 is the trip and lives in config above, so it is not repeated here.
    cJSON *occ = cJSON_AddArrayToObject(root, "occasions");
    // The FULL slot space. This ran to OCC_MAX, so every generated birthday -
    // slots 16 and up - was missing from the backup while appearing to be
    // there. An export is the one artefact whose whole job is to be complete,
    // and §4.2 says a derived birthday may be re-themed and renamed: those
    // edits live nowhere else, so leaving them out loses them for good.
    for (int i = 1; i < OCC_SLOT_MAX; i++) {
        occasion_t o;
        if (!occ_raw_any(i, &o)) continue;
        cJSON *j = cJSON_CreateObject();
        cJSON_AddNumberToObject(j, "slot", i);
        occ_fields_json(j, &o);
        cJSON_AddItemToArray(occ, j);
    }

    // --- the household itself ------------------------------------------------
    // People and their addresses are HOUSEHOLD plane, and that is the whole
    // argument for their being here rather than a nice-to-have on the end of
    // the list. Catalogue is replaceable and Device state is rebuildable;
    // neither is true of a person (docs/data-model-v2.md §1). The birthdate
    // somebody typed in, the register they chose, and the nickname a voice was
    // recorded saying exist in exactly one place - this device's NVS.
    //
    // A backup that carried config, occasions and bands and stopped there put
    // the household back with every countdown intact and nobody left to name in
    // them: the occasions kept their `owner` slugs, and every slug pointed at a
    // person the device no longer held. That failure is silent at restore time
    // and only shows up as a reader that has stopped saying anybody's name.
    //
    // It leaves the device only over the LAN, to whoever already has it on
    // their Wi-Fi, in a file the owner asked for by pressing a button. It is
    // never published, never in telemetry, and never in a feed.
    cJSON *ppl = cJSON_AddArrayToObject(root, "people");
    person_list(person_export_json, ppl);

    cJSON *adr = cJSON_AddObjectToObject(root, "addresses");
    person_list(addr_export_json, adr);

    cJSON *bands = cJSON_AddArrayToObject(root, "bands");
    store_list(band_to_json, bands);      // same shape /api/bands already serves

    httpd_resp_set_hdr(req, "Content-Disposition",
                       "attachment; filename=\"magicmaker-settings.json\"");
    return send_json(req, root);
}

// Small readers that leave the current value alone when a key is absent, so a
// file written by an older firmware imports what it knows and nothing else.
// A partial file is a normal thing to receive, not an error.
static void j_str(cJSON *o, const char *k, char *dst, size_t sz)
{
    cJSON *v = cJSON_GetObjectItem(o, k);
    if (cJSON_IsString(v) && v->valuestring) snprintf(dst, sz, "%s", v->valuestring);
}
static void j_int(cJSON *o, const char *k, int *dst)
{
    cJSON *v = cJSON_GetObjectItem(o, k);
    if (cJSON_IsNumber(v)) *dst = v->valueint;
}
static void j_bool(cJSON *o, const char *k, bool *dst)
{
    cJSON *v = cJSON_GetObjectItem(o, k);
    if (cJSON_IsBool(v)) *dst = cJSON_IsTrue(v);
}

// POST /api/import - restore a file produced by /api/export.
//
// Everything in the file is INPUT, not a promise: it has been round-tripped
// through a text editor and an email client by the time it comes back. Values
// are clamped, ids are checked against what the device actually has, and
// anything unrecognised is skipped rather than stored.
static esp_err_t api_import_post(httpd_req_t *req)
{
    // 32768 until people and addresses joined the file, and that number had
    // quietly become smaller than a full export. Count the ceiling: 63 occasion
    // objects at ~310 bytes is 20 KB - `owners` and `group` added roughly 80 to
    // each of them - 16 people at 8 addresses each is another 14 KB, the people
    // themselves 2 KB, config under 1 KB - roughly 37 KB
    // before a single band. A backup this device WROTE would have been refused
    // by this device as too large, which is the worst possible shape for a cap:
    // it fails at restore time, on the one file that cannot be regenerated.
    //
    // The cost of raising it is one bigger malloc below - 48 KB against a
    // largest free block measured at 73 KB. That allocation can fail, and when
    // it does the owner gets a 500 and retries. A cap cannot be retried.
    int len = req->content_len;
    if (len <= 0 || len > 49152) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body missing or too large");
        return ESP_OK;
    }

    // Heap, not stack: a hundred bands is comfortably past any sane stack
    // frame, and the httpd task's stack is not ours to blow.
    char *buf = malloc((size_t)len + 1);
    if (!buf) { httpd_resp_send_500(req); return ESP_FAIL; }
    if (read_body(req, buf, (size_t)len + 1) < 0) { free(buf); return ESP_FAIL; }

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not valid JSON");
        return ESP_OK;
    }

    cJSON *schema = cJSON_GetObjectItem(root, "schema");
    if (!cJSON_IsNumber(schema) || schema->valueint > EXPORT_SCHEMA) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "this file is from a newer firmware than this device");
        return ESP_OK;
    }

    int n_occ = 0, n_band = 0, n_ppl = 0, n_adr = 0;

    // --- config -------------------------------------------------------------
    cJSON *c = cJSON_GetObjectItem(root, "config");
    if (cJSON_IsObject(c)) {
        device_config_t cfg;
        appcfg_load(&cfg);                       // start from what's here, so a
                                                 // partial file edits rather
                                                 // than replaces
        j_int (c, "trip_year",  &cfg.trip_year);
        j_int (c, "trip_month", &cfg.trip_month);
        j_int (c, "trip_day",   &cfg.trip_day);
        j_str (c, "trip_label", cfg.trip_label, sizeof(cfg.trip_label));
        j_str (c, "trip_icon",  cfg.trip_icon,  sizeof(cfg.trip_icon));
        j_int (c, "trip_days",  &cfg.trip_days);
        j_bool(c, "countdown_enabled",  &cfg.countdown_enabled);
        j_bool(c, "idle_led_enabled",   &cfg.idle_led_enabled);
        j_bool(c, "boot_audio_enabled", &cfg.boot_audio_enabled);
        j_int (c, "ring_leds",   &cfg.ring_leds);
        j_int (c, "mickey_leds", &cfg.mickey_leds);
        j_int (c, "gap_leds",    &cfg.gap_leds);
        j_bool(c, "ring_first",  &cfg.ring_first);
        j_int (c, "ring_bottom", &cfg.ring_bottom);
        j_int (c, "quiet_from_min", &cfg.quiet_from_min);
        j_int (c, "quiet_to_min",   &cfg.quiet_to_min);
        j_bool(c, "quiet_on",       &cfg.quiet_on);
        j_str (c, "audio_set",   cfg.audio_set,    sizeof(cfg.audio_set));
        j_str (c, "voice_order", cfg.voice_order,  sizeof(cfg.voice_order));
        j_str (c, "voice_season",cfg.voice_season, sizeof(cfg.voice_season));
        j_str (c, "tz",          cfg.tz,           sizeof(cfg.tz));
        j_str (c, "manifest_url",cfg.manifest_url, sizeof(cfg.manifest_url));
        j_str (c, "assets_url",  cfg.assets_url,   sizeof(cfg.assets_url));
        // Absent means leave alone (j_str returns without touching the field),
        // so an older backup keeps whatever this unit already has. No channel
        // here on purpose - see the export side.
        j_str (c, "ota_beta_url",    cfg.ota_beta_url,    sizeof(cfg.ota_beta_url));
        j_str (c, "assets_beta_url", cfg.assets_beta_url, sizeof(cfg.assets_beta_url));

        cJSON *ic = cJSON_GetObjectItem(c, "idle_color");
        if (cJSON_IsNumber(ic)) cfg.idle_color = (uint32_t)ic->valuedouble & 0x00FFFFFF;

        // Clamp what a bad value would break. A month of 0 or an LED count of
        // 9000 doesn't fail loudly - it produces a device that behaves oddly
        // and gives no hint why.
        if (cfg.trip_month < 1 || cfg.trip_month > 12) cfg.trip_month = 1;
        if (cfg.trip_day   < 1 || cfg.trip_day   > 31) cfg.trip_day   = 1;
        if (cfg.trip_year  < 2000 || cfg.trip_year > 2200) cfg.trip_year = 2027;
        // Out of range falls back to UNKNOWN, not to 1. A backup carrying a
        // nonsense length is a backup that does not know the answer, and saying
        // so is recoverable - silently writing 1 is the E1 bug arriving through
        // a second door. An ABSENT key is untouched by j_int above, which is how
        // a v1 export (there is no trip_days in one) restores as unknown too.
        // A year is already absurd for a holiday and is the point past which
        // "days until" stops being the question.
        if (cfg.trip_days < 0 || cfg.trip_days > 366) cfg.trip_days = 0;
        if (cfg.ring_leds   < 0) cfg.ring_leds   = 0;
        if (cfg.mickey_leds < 0) cfg.mickey_leds = 0;

        j_str(root, "device_name", cfg.device_name, sizeof(cfg.device_name));
        bands_sanitize_name(cfg.device_name);

        // appcfg_load above filled cfg.wifi_ssid/password from NVS and nothing
        // here overwrote them, so saving the whole struct preserves them. The
        // import path reads no Wi-Fi keys at all - a file that carried them
        // would be ignored, not honoured.
        appcfg_save(&cfg);

        // Apply the imported timezone now. Saving alone leaves the running
        // clock on the old zone until a reboot, and "I restored my settings and
        // the time is wrong" would be a bug nobody could see the cause of.
        ntp_apply_tz();
    }

    // --- occasions ----------------------------------------------------------
    // The two halves of the table are restored with DIFFERENT rules, because
    // they are owned by different things.
    //
    // USER SLOTS (1..OCC_MAX) are replaced, not merged: the file is a snapshot
    // of what the owner had, and merging would silently resurrect an occasion
    // they deleted before exporting. Slot 0 isn't a record, so it isn't cleared.
    //
    // SUBSCRIBED SLOTS are upserted by (feed_num, id) and never wholesale
    // cleared. Two reasons, and the second is the one that bites:
    //
    //   * the slot NUMBER is device-local bookkeeping - occ_sub_set() chooses
    //     it from (feed, id), so honouring an exported number would fight the
    //     allocator and would be meaningless on a different device anyway;
    //   * clearing them would destroy every generated birthday whenever an
    //     OLDER backup is restored - a file written before the export carried
    //     slots 16+ at all. They regenerate only when a person is next saved,
    //     so the household would lose them and get no hint why.
    //
    // What an import therefore cannot do is REMOVE a subscribed occasion. That
    // is correct: those belong to the feed or the person that generates them,
    // not to a settings backup.
    cJSON *occ = cJSON_GetObjectItem(root, "occasions");
    if (cJSON_IsArray(occ)) {
        for (int i = 1; i < OCC_MAX; i++) occ_clear(i);

        cJSON *j = NULL;
        cJSON_ArrayForEach(j, occ) {
            if (!cJSON_IsObject(j)) continue;
            occasion_t o;
            memset(&o, 0, sizeof(o));

            int slot = 0, year = 0, month = 0, day = 0, lead = 0, flags = 0;
            int trail = 0, span = 0, feed = 0;
            j_int(j, "slot", &slot);
            j_int(j, "trail_days", &trail);
            j_int(j, "span_days",  &span);
            j_int(j, "feed_num",   &feed);
            j_str(j, "theme", o.theme, sizeof(o.theme));
            j_int(j, "year", &year);
            j_int(j, "month", &month);
            j_int(j, "day", &day);
            j_int(j, "lead_days", &lead);
            j_int(j, "flags", &flags);
            j_str(j, "id",    o.id,    sizeof(o.id));
            j_str(j, "label", o.label, sizeof(o.label));
            j_str(j, "icon",  o.icon,  sizeof(o.icon));

            // --- whose it is ------------------------------------------------
            // KEY BY KEY, and absent means leave alone - which here means
            // "leave the zeroed struct alone", because an occasion is rebuilt
            // from the file rather than read-modify-written.
            //
            // `owners` WINS OVER `owner` when both are present, and that
            // ordering is the whole of the compatibility story. `owner` is the
            // first entry of `owners`, so a file carrying both carries one fact
            // twice; honouring `owner` afterwards would silently cut an
            // anniversary back down to one person, and the half that survived
            // would be the right half, which is exactly what makes it hard to
            // notice.
            //
            // Both go through occ_owners_set() and never into the fields. It is
            // the one writer that keeps `owner` equal to the first entry, and a
            // restore that set `owners` by hand would produce a record THIS
            // build reads correctly and the previous one reads as nobody's -
            // the worst possible outcome for a file whose whole job is to
            // survive a firmware change.
            //
            // EXPORT_SCHEMA DELIBERATELY STAYS AT 1. An older firmware reading
            // this file skips `owners` and `group` it has no reader for and
            // restores the `owner` it does - which is a correct single-owner
            // restore, not a corrupt one. Bumping the number would instead make
            // that firmware refuse the ENTIRE file: the bands, the people, the
            // addresses and the nicknames, all lost to protect two keys it was
            // always going to ignore safely. Tolerance runs in both directions
            // here, which is what a schema number would take away.
            cJSON *jown = cJSON_GetObjectItem(j, "owners");
            if (cJSON_IsArray(jown)) {
                char   csv[OCC_OWNERS_LEN] = "";
                size_t used = 0;
                cJSON *s = NULL;
                cJSON_ArrayForEach(s, jown) {
                    if (!cJSON_IsString(s) || !s->valuestring || !s->valuestring[0]) continue;
                    size_t vlen = strlen(s->valuestring);
                    // Stop short rather than store half a slug. occ_owners_set()
                    // caps the COUNT at OCC_OWNERS_MAX and has no way to know
                    // that the last name it was handed was cut in two by a
                    // buffer - it would accept "chari" as a person and the
                    // countdown would spend a year asking for a recording of
                    // somebody who does not exist.
                    if (used + vlen + (used ? 1u : 0u) + 1u > sizeof(csv)) break;
                    if (used) csv[used++] = ',';
                    memcpy(csv + used, s->valuestring, vlen);
                    used += vlen;
                    csv[used] = '\0';
                }
                occ_owners_set(&o, csv);
            } else {
                char one[PERSON_ID_LEN] = "";
                j_str(j, "owner", one, sizeof(one));
                if (one[0]) occ_owners_set(&o, one);
            }
            j_str(j, "group", o.group, sizeof(o.group));

            if (month < 1 || month > 12 || day < 1 || day > 31) continue;
            if (lead  < 0 || lead  > 3650) lead  = 0;
            if (trail < 0 || trail > 3650) trail = 0;
            if (span  < 0 || span  > 3650) span  = 0;
            if (feed  < 0 || feed  > 255)  feed  = 0;

            o.year       = (uint16_t)year;
            o.month      = (uint8_t)month;
            o.day        = (uint8_t)day;
            o.lead_days  = (uint16_t)lead;
            o.trail_days = (uint16_t)trail;
            o.span_days  = (uint16_t)span;
            o.flags      = (uint8_t)flags;
            o.feed_num   = (uint8_t)feed;
            bands_sanitize_name(o.label);

            if (o.feed_num != FEED_NONE) {
                // Subscribed: the slot comes from (feed, id), not from the file.
                if (occ_sub_set(&o)) n_occ++;
            } else {
                if (slot < 1 || slot >= OCC_MAX) continue;
                if (occ_set(slot, &o)) n_occ++;
            }
        }
    }

    // --- people --------------------------------------------------------------
    // MERGED, never replaced, and the asymmetry with the occasions above is
    // deliberate rather than an oversight.
    //
    // A user occasion is replaced because the file is a snapshot of a list the
    // owner curated, and merging would resurrect one they had deleted. A person
    // is not a list entry. It is the only record that somebody exists, and it is
    // pointed at by cards (store_set_person), by occasions (`owner`), and by
    // every recording filed under their slug - none of which this file can
    // repair. Deleting somebody because an older backup predates them would
    // break all three at once and could not be undone from anything here. So:
    // people present in the file are upserted, people absent are left alone.
    //
    // Field level too, for the reason api_person_post gives: person_get() first,
    // so a file that carries a label and no birthdate edits the label and keeps
    // the birthday.
    //
    // AND IT RUNS AFTER THE OCCASIONS, which matters more than the ordering of
    // two adjacent blocks usually does. Every person_set() regenerates that
    // person's birthday (person.c:107-148), rewriting its DATE and its OWNER and
    // nothing else. Run before the occasions, the freshly generated record would
    // be overwritten by the one from the file and the two orders would agree.
    // Run after, the person record - the one place a birthdate is supposed to
    // live - gets the last word: a hand-edited backup whose birthday occasion
    // disagrees with its person comes back consistent instead of carrying the
    // disagreement forward, and somebody whose birthdate was cleared has their
    // generated countdown dropped rather than restored from a stale copy.
    //
    // Which answers the question directly: NO explicit regeneration call belongs
    // here. person_set() already does it, exactly once each, in an order that
    // makes the derived record agree with the record it is derived from. Calling
    // it again afterwards could only repeat work or, worse, run it in an order
    // where the imported occasion won.
    cJSON *ppl = cJSON_GetObjectItem(root, "people");
    if (cJSON_IsArray(ppl)) {
        cJSON *j = NULL;
        cJSON_ArrayForEach(j, ppl) {
            if (!cJSON_IsObject(j)) continue;

            char id[PERSON_ID_LEN] = "";
            j_str(j, "id", id, sizeof(id));
            if (!id[0]) continue;              // no key, nothing to store it under

            person_t p;
            if (!person_get(id, &p)) {
                memset(&p, 0, sizeof(p));
                snprintf(p.id, sizeof(p.id), "%s", id);
            }

            j_str(j, "label",   p.label,   sizeof(p.label));
            j_str(j, "aliases", p.aliases, sizeof(p.aliases));

            // Both fields lose control and HTML characters; only the LABEL takes
            // the BAND_NAME_MAX cap, because only the label is that narrow.
            // PERSON_ALIAS_LEN is twice BAND_NAME_MAX, so capping the alias list
            // would hand back half of somebody's names from a restore - precisely
            // the loss this whole block exists to stop, and it would look like the
            // backup had never held them. j_str has already bounded both fields to
            // their own buffers, which is the real limit. /api/person makes the
            // same pair of calls, so a saved alias list and an imported one keep
            // the same characters and the same length.
            bands_sanitize_name(p.label);
            bands_sanitize_text(p.aliases);

            // Absent leaves the register alone; a spelling this build does not
            // know reads as REG_NONE, which is the quiet default rather than the
            // chatty one. An empty string is not "unknown" here - it is simply
            // not a value, so it is skipped and the stored one stands.
            char reg[16] = "";
            j_str(j, "reg", reg, sizeof(reg));
            if (reg[0]) p.reg = person_reg_from(reg);

            // Seeded from what is stored, so a file carrying neither key leaves
            // the birthday where it was. person_set() enforces both-or-neither,
            // so half a date from a hand-edit cannot generate a birthday on the
            // first of something.
            int bm = p.birth_month, bd = p.birth_day;
            j_int(j, "born_month", &bm);
            j_int(j, "born_day",   &bd);
            if (bm < 0 || bm > 12) bm = 0;
            if (bd < 0 || bd > 31) bd = 0;
            p.birth_month = (uint8_t)bm;
            p.birth_day   = (uint8_t)bd;

            if (person_set(&p) == ESP_OK) n_ppl++;
        }
    }

    // --- addresses -----------------------------------------------------------
    // Keyed by person, and the key's PRESENCE is the whole instruction. Absent
    // means leave that person's names exactly as they are, the same rule every
    // other field here follows. Present means "this is the list" - including
    // present and empty, which is how a backup records that somebody's
    // nicknames were taken away.
    //
    // Replaced rather than merged for that person, because addr_add() refuses a
    // duplicate (same clip and form): a merge could only ever add and never
    // remove, so restoring the same backup twice would accumulate every nickname
    // the household had ever tried and never let go of one.
    //
    // One fidelity gap worth knowing about rather than working around here: a
    // RESTED address (weight 0 - kept but not drawn) comes back at weight 1,
    // because addr_add() promotes a zero weight on the way in. The export
    // carries the 0 faithfully; it is the store that will not hold it on a
    // fresh add. Fixing that belongs in address.c, not in a special case here.
    cJSON *adr = cJSON_GetObjectItem(root, "addresses");
    if (cJSON_IsObject(adr)) {
        cJSON *pe = NULL;
        cJSON_ArrayForEach(pe, adr) {
            if (!cJSON_IsArray(pe) || !pe->string || !pe->string[0]) continue;

            // Only for somebody this device actually holds - which, because the
            // people block ran first, includes everybody this file just created.
            // An address set with no person is the orphan person_del() cascades
            // to prevent: it would sit in NVS invisibly and be adopted whole by
            // the next person to take that slug.
            person_t who;
            if (!person_get(pe->string, &who)) continue;

            addr_clear(pe->string);

            cJSON *j = NULL;
            cJSON_ArrayForEach(j, pe) {
                if (!cJSON_IsObject(j)) continue;

                address_t a;
                memset(&a, 0, sizeof(a));
                j_str(j, "voice", a.voice, sizeof(a.voice));
                j_str(j, "text",  a.text,  sizeof(a.text));
                j_str(j, "clip",  a.clip,  sizeof(a.clip));

                char word[16] = "";
                j_str(j, "form", word, sizeof(word));
                a.form = addr_form_from(word);
                word[0] = '\0';
                j_str(j, "origin", word, sizeof(word));
                a.origin = addr_origin_from(word);

                int weight = 1;
                j_int(j, "weight", &weight);
                if (weight < 0)   weight = 0;
                if (weight > 255) weight = 255;
                a.weight = (uint8_t)weight;

                bands_sanitize_name(a.text);      // it is shown on a page
                if (addr_add(pe->string, &a) == ESP_OK) n_adr++;
            }
        }
    }

    // --- bands --------------------------------------------------------------
    // Merged, not replaced: an enrollment is tied to a physical card, and
    // wiping the ones absent from the file would punish someone for importing
    // an older backup after adding a card.
    cJSON *bands = cJSON_GetObjectItem(root, "bands");
    if (cJSON_IsArray(bands)) {
        cJSON *j = NULL;
        cJSON_ArrayForEach(j, bands) {
            if (!cJSON_IsObject(j)) continue;

            char uidhex[24] = "", name[80] = "", sid[24] = "";
            int anim = 0, cdmode = 0;
            j_str(j, "uid",   uidhex, sizeof(uidhex));
            j_str(j, "name",  name,   sizeof(name));
            j_str(j, "sound", sid,    sizeof(sid));
            j_int(j, "anim",   &anim);
            j_int(j, "cdmode", &cdmode);

            uint8_t u[UID_LEN_MAX], ulen = 0;
            if (!hex_to_uid(uidhex, u, &ulen)) continue;

            // An unknown sound id means the audio pack isn't installed yet.
            // Fall back to random rather than dropping the band: the name and
            // the countdown mode are still worth keeping, and the sound can be
            // set again once the pack lands.
            char path[64];
            if (!sound_path_for_id(sid, path, sizeof(path))) sid[0] = '\0';
            if (anim < 0 || anim >= ANIM_COUNT) anim = ANIM_CELEBRATE;

            bands_sanitize_name(name);
            if (store_save(u, ulen, sid[0] ? CARD_CLIP : CARD_RANDOM,
                           sid, (uint8_t)anim) != ESP_OK) continue;
            if (name[0]) bands_set_name(uidhex, name);
            countdown_set_mode(uidhex, cdmode);
            n_band++;
        }
    }

    cJSON_Delete(root);

    // The trip date may have moved, so drop every "already greeted today" mark
    // - otherwise the new count stays hidden until tomorrow, which looks
    // exactly like the import not having worked.
    countdown_reset_all();
    // And the whole occasion table has just been rewritten, subscription slots
    // included, so every cue window this device thought was open is a window
    // belonging to the record that used to be there. The cue packs themselves
    // are NOT in the file and are not restored: they are the feed's, keyed by
    // slot, and the next refresh republishes them. What this line fixes is the
    // minute in between, where the device would go on playing the old set for
    // an occasion the import replaced.
    sounds_occasions_mark_dirty();

    ESP_LOGI(TAG, "import: %d occasion(s), %d person(s), %d name(s), %d band(s)",
             n_occ, n_ppl, n_adr, n_band);

    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddNumberToObject(res, "occasions", n_occ);
    cJSON_AddNumberToObject(res, "bands", n_band);
    // Reported separately rather than folded into a total, because they answer
    // different questions and a restore is the moment somebody is checking:
    // "did my people come back" is not "did my countdowns come back".
    cJSON_AddNumberToObject(res, "people",    n_ppl);
    cJSON_AddNumberToObject(res, "addresses", n_adr);
    return send_json(req, res);
}

// GET /api/bands -> { bands:[...], sounds:[...], last:{...} }
static esp_err_t api_bands_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();

    cJSON *bands = cJSON_AddArrayToObject(root, "bands");
    store_list(band_to_json, bands);

    cJSON *sounds = cJSON_AddArrayToObject(root, "sounds");
    for (int i = 0; i < sound_count(); i++) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddStringToObject(s, "id", sound_id(i));
        cJSON_AddStringToObject(s, "label", sound_label(i));
        cJSON_AddItemToArray(sounds, s);
    }
    cJSON *rnd = cJSON_CreateObject();
    cJSON_AddStringToObject(rnd, "id", SOUND_RANDOM_ID);
    cJSON_AddStringToObject(rnd, "label", "\xF0\x9F\x8E\xB2 Random");   // 🎲 Random
    cJSON_AddItemToArray(sounds, rnd);

    cJSON *last = cJSON_AddObjectToObject(root, "last");
    char lh[UID_HEX_MAX];
    if (bands_last_scan(lh, sizeof(lh))) {
        cJSON_AddStringToObject(last, "uid", lh);
        char nm[BAND_NAME_MAX + 1]; bands_get_name(lh, nm, sizeof(nm));
        cJSON_AddStringToObject(last, "name", nm);
        uint8_t u[UID_LEN_MAX], ulen = 0; char buf[CARD_ID_LEN]; uint8_t a, k = CARD_INFER;
        bool registered = hex_to_uid(lh, u, &ulen) && store_lookup(u, ulen, &k, buf, sizeof(buf), &a);
        char sid[CARD_ID_LEN] = "";
        if (registered && k == CARD_CLIP) sound_id_for_path(buf, sid, sizeof(sid));
        if (registered) cJSON_AddStringToObject(last, "kind", kind_name(k));
        cJSON_AddStringToObject(last, "sound", sid);
        cJSON_AddBoolToObject(last, "registered", registered);
    }
    return send_json(req, root);
}

// POST /api/band  (uid, name, sound) -> create/update a band.
static esp_err_t api_band_post(httpd_req_t *req)
{
    char body[512];
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    char uidhex[24], name[80], sid[CARD_ID_LEN], kbuf[12];
    if (!form_get(body, "uid", uidhex, sizeof(uidhex))) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no uid"); return ESP_OK; }

    uint8_t u[UID_LEN_MAX], ulen = 0;
    char path[64] = "";
    if (!hex_to_uid(uidhex, u, &ulen)) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad uid"); return ESP_OK; }

    // ABSENT MEANS LEAVE IT ALONE. Every field here used to fall back to a
    // default when the form did not send it, which is fine for one big form
    // that always sends everything and wrong for everything else: posting a
    // card's person cleared its name and reset its sound to random, because
    // neither was in the body. The device is driven far more often by a script
    // or a sync than by the page, and those send one field at a time.
    //
    // Empty is still distinguishable from absent - `name=` clears the name,
    // `sound=random` sets the random action - so nothing loses the ability to
    // be unset, it just has to be said.
    uint8_t kind;
    bool have_kind  = form_get(body, "kind",  kbuf, sizeof(kbuf));
    bool have_sound = form_get(body, "sound", sid,  sizeof(sid));

    if (have_kind) {
        kind = kind_from(kbuf);
        if (!form_get(body, "id", sid, sizeof(sid))) sid[0] = '\0';
    } else if (have_sound) {
        // The existing page posts `sound` and nothing else, and goes on meaning
        // what it always meant: a clip card, or random.
        kind = (strcmp(sid, SOUND_RANDOM_ID) == 0) ? CARD_RANDOM : CARD_CLIP;
    } else {
        // Neither: keep whatever the card already does.
        uint8_t a = 0;
        kind = CARD_RANDOM;
        sid[0] = '\0';
        if (!store_lookup(u, ulen, &kind, sid, sizeof(sid), &a)) {
            kind = CARD_RANDOM;
            sid[0] = '\0';
        }
    }
    if (kind == CARD_RANDOM) sid[0] = '\0';

    // Only a CLIP id has to name something that exists right now. A theme or an
    // occasion may legitimately be named before its pack is installed - refusing
    // those would make the card un-settable until the audio lands, which is
    // backwards: the card is how you say what you want.
    if (kind == CARD_CLIP && !sound_path_for_id(sid, path, sizeof(path))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad sound"); return ESP_OK;
    }

    char canon[UID_HEX_MAX]; uid_hex(u, ulen, canon, sizeof(canon));
    // Store the ID. `path` was only ever resolved here to pick the animation,
    // and it stays that way - the file it names may be replaced by a theme, but
    // the animation belongs to the action, not the file.
    store_save(u, ulen, kind, sid,
               (uint8_t)(path[0] ? sound_anim(path) : ANIM_CELEBRATE));

    // Same rule: only touched when the body says so.
    if (form_get(body, "name", name, sizeof(name))) {
        bands_sanitize_name(name);        // strip control/HTML chars, cap length
        bands_set_name(canon, name);
    } else {
        bands_get_name(canon, name, sizeof(name));   // for the log line below
    }

    // Optional, and absence means "leave it alone" rather than "nobody" -
    // the sound form and the person form are different forms, and posting
    // one must not silently clear the other. "-" is how you say nobody.
    char whobuf[PERSON_ID_LEN];
    if (form_get(body, "person", whobuf, sizeof(whobuf)))
        store_set_person(u, ulen, strcmp(whobuf, "-") == 0 ? "" : whobuf);

    char modebuf[8];
    if (form_get(body, "cdmode", modebuf, sizeof(modebuf)))   // only when the form sends it
        countdown_set_mode(canon, atoi(modebuf));
    ESP_LOGI(TAG, "band saved: %s '%s' -> %s %s", canon, name, kind_name(kind), sid);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

// POST /api/sound?name=<file>  -> store an uploaded reward sound.
//
// Raw octet-stream, deliberately not multipart, so there is no boundary parsing
// of untrusted input - the same choice webota.c made for firmware.
//
// Allowed on the LAN rather than gated to setup mode, because the blast radius
// is contained instead: a name is a bare filename with no path, so writes can
// only ever land beside the reward sounds. Program/, cd/ and www/ are
// unreachable from here, meaning the worst a stranger on the Wi-Fi can do is add
// a silly noise - not overwrite a voice prompt, the countdown bank, or the page
// itself. Firmware upload and factory reset stay locked; they are a different
// risk class.
#define SND_MAX_BYTES  (1024 * 1024)   // a reward clip is a few seconds; the
                                       // largest in the bank is ~25 KB
#define SND_CHUNK      2048
#define SND_FREE_SLACK (256 * 1024)    // never fill the last of the partition -
                                       // LittleFS needs room to compact

// A bare filename: letters, digits, dash, underscore, then .mp3 or .wav. No
// dots elsewhere, so ".." cannot form; no separators, so no directory can be
// named. Rejecting is much cheaper than sanitising something into safety.
static bool sound_name_ok(const char *n)
{
    size_t len = strlen(n);
    if (len < 5 || len > 28) return false;

    const char *dot = strrchr(n, '.');
    if (!dot || dot == n) return false;
    if (strcasecmp(dot, ".mp3") != 0 && strcasecmp(dot, ".wav") != 0) return false;

    for (const char *p = n; p < dot; p++) {
        if (*p >= 'a' && *p <= 'z') continue;
        if (*p >= 'A' && *p <= 'Z') continue;
        if (*p >= '0' && *p <= '9') continue;
        if (*p == '-' || *p == '_')  continue;
        return false;                       // covers '.', '/', '\\' and the rest
    }
    return true;
}

// Enough of a check to reject something that is plainly not audio. A full decode
// at the door would cost seconds; this catches the common mistakes - a text
// file, an image, a truncated download - and the decoder still refuses the rest.
static bool looks_like_audio(const uint8_t *b, int n, const char *name)
{
    if (n < 4) return false;
    const char *dot = strrchr(name, '.');
    if (dot && strcasecmp(dot, ".wav") == 0)
        return memcmp(b, "RIFF", 4) == 0;
    if (memcmp(b, "ID3", 3) == 0) return true;              // tagged MP3
    return b[0] == 0xFF && (b[1] & 0xE0) == 0xE0;           // bare MPEG sync
}

static esp_err_t api_sound_post(httpd_req_t *req)
{
    char query[96] = { 0 }, name[32] = { 0 };
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no name"); return ESP_OK;
    }
    url_decode(name);
    if (!sound_name_ok(name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
            "name must be letters/digits/-/_ ending .mp3 or .wav, no folders");
        return ESP_OK;
    }

    int total = req->content_len;
    if (total <= 0)             { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty"); return ESP_OK; }
    if (total > SND_MAX_BYTES)  { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "too big (1 MB max)"); return ESP_OK; }

    size_t fs_total = 0, fs_used = 0;
    if (esp_littlefs_info("storage", &fs_total, &fs_used) == ESP_OK &&
        (fs_used + (size_t)total + SND_FREE_SLACK) > fs_total) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not enough free space");
        return ESP_OK;
    }

    char path[64];
    snprintf(path, sizeof(path), "/spiffs/%s", name);
    FILE *f = fopen(path, "wb");
    if (!f) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "cannot open"); return ESP_OK; }

    char *buf = malloc(SND_CHUNK);
    if (!buf) { fclose(f); unlink(path); httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom"); return ESP_OK; }

    int  remaining = total;
    bool ok = true, checked = false;
    while (remaining > 0) {
        int want = (remaining < SND_CHUNK) ? remaining : SND_CHUNK;
        int rd = httpd_req_recv(req, buf, want);
        if (rd == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (rd <= 0) { ok = false; break; }
        if (!checked) {                       // judge it on the first bytes, so a
            checked = true;                   // bad file costs one chunk, not 1 MB
            if (!looks_like_audio((const uint8_t *)buf, rd, name)) { ok = false; break; }
        }
        if (fwrite(buf, 1, (size_t)rd, f) != (size_t)rd) { ok = false; break; }
        remaining -= rd;
    }
    free(buf);
    fclose(f);

    if (!ok) {
        unlink(path);                         // never leave a half file behind:
        audio_fs_changed();
                                              // a truncated clip would be found
                                              // by discovery and played
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "upload failed or not audio");
        return ESP_OK;
    }

    audio_fs_changed();                       // the clip folders' memory too
    sounds_init();                            // rescan so it appears in the list
                                              // straight away, no reboot
    ESP_LOGI(TAG, "sound uploaded: %s (%d bytes)", name, total);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "bytes", total);
    cJSON_AddNumberToObject(root, "sounds", sound_count());
    return send_json(req, root);
}

// POST /api/sound/delete?name=<file>  -> remove a reward sound.
//
// The other half of upload, and it has to exist: a device that can be given a
// file it cannot be rid of is a device someone needs a USB cable to rescue.
//
// Same containment as upload - a bare filename, so only the reward-sound root is
// reachable and the prompts, the countdown bank and the page cannot be touched.
// A built-in can be deleted, which is deliberate: "I don't want that one" is a
// fair thing to want, and a reflash restores it. A band still pointing at a
// deleted sound simply plays nothing, which is the same outcome as a bank that
// never had the clip.
static esp_err_t api_sound_delete(httpd_req_t *req)
{
    char query[96] = { 0 }, name[32] = { 0 };
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no name"); return ESP_OK;
    }
    url_decode(name);
    if (!sound_name_ok(name)) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad name"); return ESP_OK; }

    // The stored name is logical: a clip uploaded as .wav may sit on flash as
    // the .mp3 the build produced, so try both rather than report a false miss.
    char path[64];
    bool gone = false;
    const char *exts[] = { "", ".mp3", ".wav" };
    char stem[32];
    snprintf(stem, sizeof(stem), "%s", name);
    char *dot = strrchr(stem, '.');
    if (dot) *dot = '\0';
    for (int i = 0; i < 3 && !gone; i++) {
        if (i == 0) snprintf(path, sizeof(path), "/spiffs/%s", name);
        else        snprintf(path, sizeof(path), "/spiffs/%s%s", stem, exts[i]);
        if (unlink(path) == 0) gone = true;
    }
    audio_fs_changed();

    sounds_init();                            // rescan so the list follows at once
    ESP_LOGI(TAG, "sound delete %s: %s", name, gone ? "removed" : "not found");

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", gone);
    cJSON_AddNumberToObject(root, "sounds", sound_count());
    return send_json(req, root);
}

// ===========================================================================
// The household's own name recordings - see myname.h for the layout.
//
//   POST /api/name?person=&form=&voice=[&clip=]   raw audio body -> a new take
//   GET  /api/names                               everything filed under my/
//   GET  /api/name/audio?voice=&id=&take=         one take, for the browser
//   POST /api/name/delete   voice, id, take       remove one take
//
// NOTHING THE CLIENT SENDS BECOMES A PATH. The id is derived from a person the
// device holds (or one of that person's addresses), the voice has to be an
// installed pack, and myname_path() builds the rest. Same containment argument
// as reward sounds: the worst a stranger on the Wi-Fi can do is add a take.
//
// Required keys are required, never defaulted. `voice=` empty is the
// every-voice scope, but a request with no voice key at all is refused - a
// script that forgot it should not land a recording in the scope that
// outranks every voice's general reading.
// ===========================================================================
#define NAME_TMP "upload.part"   // not .wav/.mp3, so no enumeration ever sees it

static esp_err_t name_fail(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, msg);
    return ESP_OK;
}

// One query value, URL-decoded: 1 present, 0 absent, -1 too long. Too long is
// its own answer because a truncated id is a DIFFERENT valid id.
static int q_get(const char *q, const char *key, char *out, size_t sz)
{
    esp_err_t r = httpd_query_key_value(q, key, out, sz);
    if (r == ESP_ERR_NOT_FOUND) { out[0] = '\0'; return 0; }
    if (r != ESP_OK)            { out[0] = '\0'; return -1; }
    url_decode(out);
    return 1;
}

static int take_parse(const char *s)
{
    if (!s || !s[0]) return -1;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (*end || v < 0 || v >= MYNAME_TAKE_MAX) return -1;
    return (int)v;
}

static bool voice_installed(const char *slug)
{
    char s[MEDIA_SLUG_MAX];
    for (int i = 0; ; i++) {
        int num = media_pack_num_pref(i);
        if (num < 0) return false;
        if (media_pack_slug(num, s, sizeof(s)) && strcmp(s, slug) == 0) return true;
    }
}

// The pack's own display label, straight off its pack.json (media.h: labels
// are read when a human is looking, not cached). Empty when unreadable, and
// the page falls back to the slug.
static void pack_label(int num, char *out, size_t sz)
{
    if (sz) out[0] = '\0';
    char path[48];
    snprintf(path, sizeof(path), "/spiffs/pak/%d/pack.json", num);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char *buf = malloc(8192);
    if (!buf) { fclose(f); return; }
    size_t n = fread(buf, 1, 8191, f);
    fclose(f);
    buf[n] = '\0';
    cJSON *j = cJSON_Parse(buf);
    free(buf);
    const cJSON *l = cJSON_GetObjectItemCaseSensitive(j, "label");
    if (cJSON_IsString(l) && l->valuestring) snprintf(out, sz, "%s", l->valuestring);
    cJSON_Delete(j);
}

// mkdir -p. LittleFS images drop empty directories, so none of my/ can be
// assumed to exist (taplog.c makes /spiffs/my and nothing below it).
static void name_mkdir_p(const char *dir)
{
    char tmp[MYNAME_DIR_MAX];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char *s = tmp + sizeof("/spiffs"); *s; s++)
        if (*s == '/') { *s = '\0'; mkdir(tmp, 0777); *s = '/'; }
    mkdir(tmp, 0777);
    audio_fs_changed();
}

// Which id does this person, in this form, get recorded under? NULL on
// success, otherwise a reason. With no clip it is the id put_name() falls back
// to; with one, the clip has to be one of this person's addresses in this form
// - an address is the only way a clip id is ever spoken.
static const char *name_id_for(const char *person, bool poss, const char *clip,
                               char *id, size_t sz)
{
    person_t p;
    if (!person[0] || !person_get(person, &p)) return "no such person";

    if (!clip[0]) {
        snprintf(id, sz, "%s%s", p.id, poss ? "-poss" : "");
    } else {
        address_t a[ADDR_MAX];
        int n = addr_list(p.id, a, ADDR_MAX);
        uint8_t want = poss ? ADDR_POSSESSIVE : ADDR_VOCATIVE;
        int hit = -1;
        for (int i = 0; i < n && hit < 0; i++)
            if (a[i].form == want && strcmp(a[i].clip, clip) == 0) hit = i;
        if (hit < 0) return "clip is not one of this person's addresses in that form";
        snprintf(id, sz, "%s", a[hit].clip);
    }

    if (!myname_id_ok(id))
        return "that name cannot be a recording: ids are a-z, 0-9 and dashes, may not end in "
               "-<digits> (that spelling is a second take), and 'somebody' is reserved";
    return NULL;
}

static esp_err_t api_name_post(httpd_req_t *req)
{
    char q[200] = "";
    char person[PERSON_ID_LEN], form[16], voice[MYNAME_SLUG_LEN], clip[MYNAME_ID_LEN];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK)
        return name_fail(req, "400 Bad Request", "query missing or too long");

    int hp = q_get(q, "person", person, sizeof(person));
    int hf = q_get(q, "form",   form,   sizeof(form));
    int hv = q_get(q, "voice",  voice,  sizeof(voice));
    int hc = q_get(q, "clip",   clip,   sizeof(clip));
    if (hp < 0 || hf < 0 || hv < 0 || hc < 0)
        return name_fail(req, "400 Bad Request", "a query value is too long");
    if (hp == 0 || hf == 0 || hv == 0)
        return name_fail(req, "400 Bad Request",
                         "person, form and voice are required (voice= empty means every voice)");

    bool poss;
    if      (strcmp(form, "vocative")   == 0) poss = false;
    else if (strcmp(form, "possessive") == 0) poss = true;
    else return name_fail(req, "400 Bad Request", "form must be vocative or possessive");

    if (voice[0] && (!myname_slug_ok(voice) || !voice_installed(voice)))
        return name_fail(req, "400 Bad Request", "voice is not an installed pack");

    char id[MYNAME_ID_LEN];
    const char *why = name_id_for(person, poss, clip, id, sizeof(id));
    if (why) return name_fail(req, strcmp(why, "no such person") == 0 ? "404 Not Found"
                                                                      : "400 Bad Request", why);

    int total = req->content_len;
    if (total <= 0)            return name_fail(req, "400 Bad Request", "empty");
    if (total > SND_MAX_BYTES) return name_fail(req, "400 Bad Request", "too big (1 MB max)");

    // Short of room, the recycle bin gives way before the upload is refused -
    // Ben's retention rule: binned things are kept until somebody empties the
    // bin, EXCEPT that a new recording takes its room from the oldest of them.
    // Asked again after the purge, because freed bytes are only a promise until
    // the filesystem's own count agrees.
    size_t fs_total = 0, fs_used = 0, purged = 0;
    if (esp_littlefs_info("storage", &fs_total, &fs_used) == ESP_OK &&
        (fs_used + (size_t)total + SND_FREE_SLACK) > fs_total) {
        purged = bin_purge_for(fs_used + (size_t)total + SND_FREE_SLACK - fs_total);
        if (purged) ESP_LOGW(TAG, "name upload: purged %u bytes from the bin for room", (unsigned)purged);
        if (esp_littlefs_info("storage", &fs_total, &fs_used) != ESP_OK ||
            (fs_used + (size_t)total + SND_FREE_SLACK) > fs_total)
            return name_fail(req, "400 Bad Request", "not enough free space");
    }

    // The next free take - never an existing one. audio_variants() is the
    // player's own enumeration, so "free" here means free to the resolver too,
    // across .wav and .mp3 alike.
    char dir[MYNAME_DIR_MAX], logical[MYNAME_PATH_MAX];
    myname_dir(voice, dir, sizeof(dir));
    snprintf(logical, sizeof(logical), "%s/%s", dir, id);
    uint8_t have[MYNAME_TAKE_MAX];
    uint32_t taken = 0;
    int nh = audio_variants(logical, have, MYNAME_TAKE_MAX);
    for (int i = 0; i < nh; i++) taken |= 1u << have[i];
    int take = myname_free_take(taken);
    if (take < 0) return name_fail(req, "409 Conflict", "all 32 takes are used - delete one first");

    name_mkdir_p(dir);

    // TEMP, THEN RENAME. A reward sound is written straight to its final name
    // and unlinked on a caught error; a power cut is not a caught error, and the
    // half file it leaves would enumerate as a take and fail at a tap. The temp
    // name is invisible to every enumeration until the rename makes it whole.
    char tmp[MYNAME_PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s/" NAME_TMP, dir);
    FILE *f = fopen(tmp, "wb");
    if (!f) return name_fail(req, "500 Internal Server Error", "cannot open");

    char *buf = malloc(SND_CHUNK);
    if (!buf) { fclose(f); unlink(tmp); return name_fail(req, "500 Internal Server Error", "oom"); }

    int remaining = total, stalls = 0;
    bool ok = true, first = true;
    myname_kind_t kind = MYNAME_BAD;
    why = "upload interrupted";
    while (remaining > 0 && ok) {
        int want = (remaining < SND_CHUNK) ? remaining : SND_CHUNK;
        int got = 0;
        // Fill the chunk before judging it: the first recv can be a handful of
        // bytes, and the WAV check needs the whole header.
        while (got < want) {
            int rd = httpd_req_recv(req, buf + got, want - got);
            // Bounded, unlike the reward-sound loop: each timeout is the
            // server's whole recv window, and this task is the only one
            // serving the page. A client that stalls three times has gone.
            if (rd == HTTPD_SOCK_ERR_TIMEOUT) { if (++stalls > 3) { ok = false; break; } continue; }
            if (rd <= 0) { ok = false; break; }
            got += rd;
        }
        if (!ok) break;
        if (first) {
            first = false;
            kind = myname_sniff((const uint8_t *)buf, (size_t)got, &why);
            if (kind == MYNAME_BAD) { ok = false; break; }
        }
        if (fwrite(buf, 1, (size_t)got, f) != (size_t)got) { ok = false; why = "write failed"; break; }
        remaining -= got;
    }
    free(buf);
    if (fclose(f) != 0 && ok) { ok = false; why = "write failed"; }

    if (!ok) {
        unlink(tmp);
        return name_fail(req, "400 Bad Request", why ? why : "upload failed");
    }

    char final[MYNAME_PATH_MAX];
    if (!myname_path(voice, id, take, kind == MYNAME_WAV ? ".wav" : ".mp3", final, sizeof(final)) ||
        rename(tmp, final) != 0) {
        unlink(tmp);
        audio_fs_changed();
        return name_fail(req, "500 Internal Server Error", "could not file the recording");
    }
    audio_fs_changed();                       // a new take is in a name folder
    ESP_LOGI(TAG, "name recorded: %s (%d bytes)", final, total);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject  (root, "ok", true);
    cJSON_AddStringToObject(root, "person", person);
    cJSON_AddStringToObject(root, "form",   form);
    cJSON_AddStringToObject(root, "voice",  voice);
    cJSON_AddStringToObject(root, "id",     id);
    cJSON_AddNumberToObject(root, "take",   take);
    cJSON_AddStringToObject(root, "format", kind == MYNAME_WAV ? "wav" : "mp3");
    cJSON_AddNumberToObject(root, "bytes",  total);
    cJSON_AddNumberToObject(root, "bin_purged", (double)purged);   // bytes the bin gave up; 0 normally
    return send_json(req, root);
}

// Who each file belongs to, loaded once per listing rather than an NVS read per
// file per person.
typedef struct {
    char      id[PERSON_ID_LEN];
    int       n;
    address_t a[ADDR_MAX];
} name_who_t;

typedef struct { name_who_t *w; int n; } name_ppl_t;

static void name_collect(const person_t *p, void *ctx)
{
    name_ppl_t *c = (name_ppl_t *)ctx;
    if (c->n >= PERSON_MAX) return;
    name_who_t *w = &c->w[c->n++];
    snprintf(w->id, sizeof(w->id), "%s", p->id);
    w->n = addr_list(p->id, w->a, ADDR_MAX);
}

static void name_tag(const name_ppl_t *c, const char *id, cJSON *o)
{
    for (int i = 0; i < c->n; i++) {
        const name_who_t *w = &c->w[i];
        size_t l = strlen(w->id);
        const char *form = NULL;
        bool clip = false;
        if (strcmp(id, w->id) == 0) form = "vocative";
        else if (strncmp(id, w->id, l) == 0 && strcmp(id + l, "-poss") == 0) form = "possessive";
        else for (int k = 0; k < w->n && !form; k++)
            if (strcmp(w->a[k].clip, id) == 0) {
                form = (w->a[k].form == ADDR_POSSESSIVE) ? "possessive" : "vocative";
                clip = true;
            }
        if (form) {
            cJSON_AddStringToObject(o, "person", w->id);
            cJSON_AddStringToObject(o, "form",   form);
            cJSON_AddBoolToObject  (o, "clip",   clip);
            return;
        }
    }
    // Orphans are listed, not hidden: a recording for somebody since removed
    // still takes space, and the list is the only way to find it to delete it.
    cJSON_AddStringToObject(o, "person", "");
    cJSON_AddStringToObject(o, "form",   "");
    cJSON_AddBoolToObject  (o, "clip",   false);
}

static void name_scan(const char *voice, bool installed, const name_ppl_t *c, cJSON *arr)
{
    char dir[MYNAME_DIR_MAX];
    if (!myname_dir(voice, dir, sizeof(dir))) return;
    DIR *d = opendir(dir);
    if (!d) return;

    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char id[MYNAME_ID_LEN], path[MYNAME_PATH_MAX];
        const char *ext = NULL;
        int take = myname_split(e->d_name, id, sizeof(id), &ext);
        if (take < 0) continue;

        struct stat st;
        long bytes = (myname_path(voice, id, take, ext, path, sizeof(path)) &&
                      stat(path, &st) == 0) ? (long)st.st_size : -1;

        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "voice",     voice);
        cJSON_AddBoolToObject  (o, "installed", installed);
        cJSON_AddStringToObject(o, "id",        id);
        cJSON_AddNumberToObject(o, "take",      take);
        cJSON_AddStringToObject(o, "format",    strcasecmp(ext, ".mp3") == 0 ? "mp3" : "wav");
        cJSON_AddNumberToObject(o, "bytes",     bytes);
        name_tag(c, id, o);
        cJSON_AddItemToArray(arr, o);
    }
    closedir(d);
}

static esp_err_t api_names_get(httpd_req_t *req)
{
    name_ppl_t c = { .w = calloc(PERSON_MAX, sizeof(name_who_t)), .n = 0 };
    if (!c.w) return name_fail(req, "500 Internal Server Error", "oom");
    person_list(name_collect, &c);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "max_bytes", SND_MAX_BYTES);
    cJSON_AddNumberToObject(root, "takes_max", MYNAME_TAKE_MAX);

    cJSON *voices = cJSON_AddArrayToObject(root, "voices");
    for (int i = 0; ; i++) {
        int num = media_pack_num_pref(i);
        if (num < 0) break;
        char slug[MEDIA_SLUG_MAX], label[64];
        if (!media_pack_slug(num, slug, sizeof(slug)) || !myname_slug_ok(slug)) continue;
        pack_label(num, label, sizeof(label));
        cJSON *v = cJSON_CreateObject();
        cJSON_AddStringToObject(v, "slug",  slug);
        cJSON_AddStringToObject(v, "label", label);
        cJSON_AddItemToArray(voices, v);
    }

    cJSON *arr = cJSON_AddArrayToObject(root, "names");
    name_scan("", true, &c, arr);
    DIR *d = opendir(MYNAME_ROOT "pak");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
            if (myname_slug_ok(e->d_name))
                name_scan(e->d_name, voice_installed(e->d_name), &c, arr);
        closedir(d);
    }
    free(c.w);
    return send_json(req, root);
}

static esp_err_t api_name_audio_get(httpd_req_t *req)
{
    char q[128] = "", voice[MYNAME_SLUG_LEN], id[MYNAME_ID_LEN], tk[8];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK)
        return name_fail(req, "400 Bad Request", "query missing or too long");
    if (q_get(q, "voice", voice, sizeof(voice)) < 0 ||
        q_get(q, "id", id, sizeof(id)) <= 0 || q_get(q, "take", tk, sizeof(tk)) <= 0)
        return name_fail(req, "400 Bad Request", "id and take are required");

    int take = take_parse(tk);
    char want[MYNAME_PATH_MAX], path[MYNAME_PATH_MAX];
    if (take < 0 || !myname_path(voice, id, take, ".wav", want, sizeof(want)))
        return name_fail(req, "400 Bad Request", "bad voice, id or take");
    if (!audio_resolve(want, path, sizeof(path)))      // .wav is logical; may be .mp3
        return name_fail(req, "404 Not Found", "no such take");

    FILE *f = fopen(path, "rb");
    if (!f) return name_fail(req, "404 Not Found", "no such take");
    char *buf = malloc(SND_CHUNK);
    if (!buf) { fclose(f); return name_fail(req, "500 Internal Server Error", "oom"); }

    const char *dot = strrchr(path, '.');
    httpd_resp_set_type(req, (dot && strcasecmp(dot, ".mp3") == 0) ? "audio/mpeg" : "audio/wav");
    size_t n;
    esp_err_t r = ESP_OK;
    while (r == ESP_OK && (n = fread(buf, 1, SND_CHUNK, f)) > 0)
        r = httpd_resp_send_chunk(req, buf, (ssize_t)n);
    free(buf);
    fclose(f);
    if (r == ESP_OK) r = httpd_resp_send_chunk(req, NULL, 0);
    return r;
}

// binflag.h's result codes as HTTP statuses, as the file routes map them.
static const char *name_bf_status(bf_rc_t rc)
{
    switch (rc) {
        case BF_BAD:       return "400 Bad Request";
        case BF_DENIED:    return "403 Forbidden";
        case BF_NOT_FOUND: return "404 Not Found";
        case BF_CONFLICT:  return "409 Conflict";
        case BF_FULL:      return "507 Insufficient Storage";
        default:           return "500 Internal Server Error";
    }
}

static esp_err_t api_name_delete(httpd_req_t *req)
{
    char body[160];
    // Refused rather than cut: read_body() truncates, and a truncated
    // "take=12" is a valid "take=1" - the wrong recording, deleted.
    if (req->content_len >= (int)sizeof(body))
        return name_fail(req, "400 Bad Request", "body too long");
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    // One longer than valid, so an over-long value fails validation instead of
    // being cut into a different valid one.
    char voice[MYNAME_SLUG_LEN + 1], id[MYNAME_ID_LEN + 1], tk[8];
    bool hv = form_get(body, "voice", voice, sizeof(voice));
    bool hi = form_get(body, "id",    id,    sizeof(id));
    bool ht = form_get(body, "take",  tk,    sizeof(tk));
    if (!hv || !hi || !ht)
        return name_fail(req, "400 Bad Request",
                         "voice, id and take are all required (voice may be empty for every voice)");

    int take = take_parse(tk);
    if (take < 0)                              return name_fail(req, "400 Bad Request", "take must be 0-31");
    if (!myname_id_ok(id))                     return name_fail(req, "400 Bad Request", "bad id");
    if (voice[0] && !myname_slug_ok(voice))    return name_fail(req, "400 Bad Request", "bad voice");

    // Both spellings: a take is one logical clip whichever extension it landed
    // on. The voice need NOT be installed - removing a voice must not make its
    // recordings undeletable.
    //
    // TO THE BIN, never unlink - one delete behaviour everywhere, Ben's call. A
    // recording of somebody's child saying a name exists nowhere else, and this
    // is a tap-sized cross on a phone. bin_move() takes a storage-relative path
    // and one file at a time, so each spelling that exists is moved on its own.
    int removed = 0;
    const char *exts[] = { ".wav", ".mp3" };
    cJSON *ids = cJSON_CreateArray();
    for (int i = 0; i < 2; i++) {
        char path[MYNAME_PATH_MAX];
        struct stat st;
        if (!myname_path(voice, id, take, exts[i], path, sizeof(path)) || stat(path, &st) != 0) continue;
        if (strncmp(path, "/spiffs/", sizeof("/spiffs/") - 1) != 0) continue;   // always true today

        char bin_id[BIN_ID_MAX];
        const char *why = NULL;
        bf_rc_t rc = bin_move(path + sizeof("/spiffs/") - 1, bin_id, sizeof(bin_id), &why);
        if (rc != BF_OK) {
            cJSON_Delete(ids);
            ESP_LOGW(TAG, "name delete %s: the bin refused (%d) %s", path, (int)rc, why ? why : "");
            return name_fail(req, name_bf_status(rc), why ? why : "could not move the take to the bin");
        }
        cJSON_AddItemToArray(ids, cJSON_CreateString(bin_id));
        removed++;
    }
    ESP_LOGI(TAG, "name delete voice='%s' id=%s take=%d: %d binned", voice, id, take, removed);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject  (root, "ok", removed > 0);
    cJSON_AddNumberToObject(root, "removed", removed);
    cJSON_AddBoolToObject  (root, "binned", removed > 0);
    cJSON_AddItemToObject  (root, "ids", ids);          // bin ids, for a restore
    return send_json(req, root);
}

// --- /api/files, /api/file, /api/file/delete|bin|flag: the storage browser ---
// fspath.h decides every path; binflag.h owns the bin and the flags. Nothing
// here turns client text into a filesystem path itself: a path is checked
// there, or refused. A value the parser had to truncate is refused too - cut
// short, "my/name/joe-12.wav" is a different, valid file.
static esp_err_t fs_fail(httpd_req_t *req, const char *status, const char *msg)
{
    cJSON *j = cJSON_CreateObject();
    if (j) {
        cJSON_AddBoolToObject(j, "ok", false);
        cJSON_AddStringToObject(j, "error", msg ? msg : "bad path");
    }
    httpd_resp_set_status(req, status);
    return send_json_obj(req, j);
}

static esp_err_t fs_refuse(httpd_req_t *req, fspath_rc_t rc, const char *why)
{
    return fs_fail(req, rc == FSPATH_DENIED ? "403 Forbidden" : "400 Bad Request", why);
}

static esp_err_t bf_refuse(httpd_req_t *req, bf_rc_t rc, const char *why)
{
    const char *status = rc == BF_BAD       ? "400 Bad Request"
                       : rc == BF_DENIED    ? "403 Forbidden"
                       : rc == BF_NOT_FOUND ? "404 Not Found"
                       : rc == BF_CONFLICT  ? "409 Conflict"
                       : rc == BF_FULL      ? "507 Insufficient Storage"
                                            : "500 Internal Server Error";
    return fs_fail(req, status, why);
}

// Pull one query value, URL-decoded. 1 = present, 0 = absent, -1 = too long.
static int fs_query(httpd_req_t *req, const char *key, char *out, size_t sz)
{
    char q[FSPATH_REL_MAX * 3 + 64];
    out[0] = '\0';
    esp_err_t r = httpd_req_get_url_query_str(req, q, sizeof(q));
    if (r == ESP_ERR_HTTPD_RESULT_TRUNC) return -1;
    if (r != ESP_OK) return 0;
    r = httpd_query_key_value(q, key, out, sz);
    if (r == ESP_ERR_HTTPD_RESULT_TRUNC) return -1;
    if (r != ESP_OK) { out[0] = '\0'; return 0; }
    url_decode(out);
    return 1;
}

// One form value from a POST body read whole. 1 = present, 0 = absent, -1 = too long.
static int fs_form(const char *body, const char *key, char *out, size_t sz)
{
    char tmp[FSPATH_REL_MAX * 3 + 4];
    if (!form_get(body, key, tmp, sizeof(tmp))) { out[0] = '\0'; return 0; }
    if (strchr(tmp, '%') || strchr(tmp, '+')) url_decode(tmp);
    if (strlen(tmp) >= sz) { out[0] = '\0'; return -1; }
    snprintf(out, sz, "%s", tmp);
    return 1;
}

// Storage names are slugs by construction. One that would need escaping in
// JSON is left out of a listing rather than half-escaped into it.
static bool fs_name_plain(const char *n)
{
    for (; *n; n++) if ((unsigned char)*n < 0x20 || *n == '"' || *n == '\\' || (unsigned char)*n > 0x7e) return false;
    return true;
}

typedef struct { httpd_req_t *req; int n; esp_err_t r; } flag_out_t;

static void flag_row(const char *rel, void *arg)
{
    flag_out_t *o = arg;
    if (o->r != ESP_OK || !fs_name_plain(rel)) return;
    char line[FSPATH_REL_MAX + 8];
    int n = snprintf(line, sizeof(line), "%s\"%s\"", o->n ? "," : "", rel);
    if (n > 0 && (size_t)n < sizeof(line)) { o->r = httpd_resp_send_chunk(o->req, line, n); o->n++; }
}

// GET /api/files?dir=<rel>[&offset=N][&limit=M]
//   {"ok":true,"dir":"pak/1","offset":0,
//    "entries":[{"name":"set","dir":true},
//               {"name":"a.mp3","dir":false,"size":1234,"play":true,"delete":false,"flagged":false}],
//    "next":null}
// Inside my/.bin the entries are items: "from" (where it came from) and
// "restore":true, and their .from sidecars are not listed.
//
// GET /api/files?flags=1  ->  {"ok":true,"flags":["pak/1/set/1/a.mp3", ...]}
static esp_err_t api_files_get(httpd_req_t *req)
{
    char rel[FSPATH_REL_MAX + 2], num[12];
    if (fs_query(req, "flags", num, sizeof(num)) > 0 && num[0] == '1') {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        flag_out_t o = { .req = req, .n = 0, .r = httpd_resp_sendstr_chunk(req, "{\"ok\":true,\"flags\":[") };
        flag_each(flag_row, &o);
        if (o.r == ESP_OK) o.r = httpd_resp_sendstr_chunk(req, "]}");
        if (o.r == ESP_OK) o.r = httpd_resp_send_chunk(req, NULL, 0);
        return o.r;
    }

    if (fs_query(req, "dir", rel, sizeof(rel)) < 0) return fs_fail(req, "400 Bad Request", "path too long");
    int offset = 0, limit = 200;
    if (fs_query(req, "offset", num, sizeof(num)) > 0) offset = atoi(num);
    if (fs_query(req, "limit",  num, sizeof(num)) > 0) limit  = atoi(num);
    if (offset < 0) offset = 0;
    if (limit < 1) limit = 1;
    if (limit > 500) limit = 500;

    char full[FSPATH_FULL_MAX];
    const char *why;
    fspath_rc_t rc = fspath_check(rel, FSPATH_LIST, full, sizeof(full), &why);
    if (rc != FSPATH_OK) return fs_refuse(req, rc, why);

    DIR *d = opendir(full);
    if (!d) return fs_fail(req, "404 Not Found", "no such directory");

    // The directory as fspath normalised it (a trailing '/' dropped).
    const char *reldir = full + strlen(FSPATH_ROOT);
    if (*reldir == '/') reldir++;
    bool in_bin = strcmp(reldir, BIN_REL) == 0;

    const size_t LSZ = FSPATH_FULL_MAX + 512;
    char *line = malloc(LSZ);
    if (!line) { closedir(d); return fs_fail(req, "500 Internal Server Error", "no memory"); }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    int n = snprintf(line, LSZ, "{\"ok\":true,\"dir\":\"%s\",\"offset\":%d,\"entries\":[", reldir, offset);
    esp_err_t r = httpd_resp_send_chunk(req, line, n);

    struct dirent *e;
    int idx = 0, sent = 0;
    bool more = false;
    while (r == ESP_OK && (e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (!fs_name_plain(e->d_name)) continue;
        // Inside the bin, only items: not their sidecars, and not the bin's own
        // bookkeeping (.next), which is a dot name.
        if (in_bin && (bin_is_sidecar(e->d_name) || e->d_name[0] == '.')) continue;
        if (idx++ < offset) continue;
        if (sent >= limit) { more = true; break; }

        char path[FSPATH_FULL_MAX + 256];
        snprintf(path, sizeof(path), "%s/%s", full, e->d_name);
        struct stat st;
        bool isdir = (e->d_type == DT_DIR);
        long size = -1;
        if (stat(path, &st) == 0) { isdir = S_ISDIR(st.st_mode); size = (long)st.st_size; }

        if (isdir) {
            n = snprintf(line, LSZ, "%s{\"name\":\"%s\",\"dir\":true}", sent ? "," : "", e->d_name);
        } else {
            // What this row allows, asked of the same rules the routes enforce,
            // so the page never offers a button the device will refuse.
            char child[FSPATH_REL_MAX + 258], chk[FSPATH_FULL_MAX];
            snprintf(child, sizeof(child), "%s%s%s", reldir, *reldir ? "/" : "", e->d_name);
            bool play = fspath_check(child, FSPATH_READ,   chk, sizeof(chk), NULL) == FSPATH_OK;
            bool del  = fspath_check(child, FSPATH_DELETE, chk, sizeof(chk), NULL) == FSPATH_OK;
            // Inside the bin every item can be deleted for good - a binned pak/
            // leftover is not audio under my/, so fspath's DELETE rule said no
            // while the delete route (which checks the bin id) said yes.
            if (in_bin) del = bin_id_ok(e->d_name);
            // A pak/ file the install record does not list is a leftover: it goes
            // to the bin like a recording. One block-at-a-time read of the record
            // per file, so a pak/ listing costs a little more than any other.
            bool in_pak = !in_bin && strncmp(child, "pak/", 4) == 0;
            bool leftover = in_pak && assets_record_lists(child) == 0;
            if (leftover) del = true;
            int w = snprintf(line, LSZ, "%s{\"name\":\"%s\",\"dir\":false,\"size\":%ld,\"play\":%s,\"delete\":%s",
                             sent ? "," : "", e->d_name, size, play ? "true" : "false", del ? "true" : "false");
            if (in_bin) {
                char from[FSPATH_REL_MAX + 2];
                bool known = bin_origin(e->d_name, from, sizeof(from)) && fs_name_plain(from);
                w += snprintf(line + w, LSZ - w, ",\"from\":%s%s%s,\"restore\":%s",
                              known ? "\"" : "", known ? from : "null", known ? "\"" : "",
                              known ? "true" : "false");
            } else if (in_pak || (play && !strncmp(child, "sys/", 4))) {
                w += snprintf(line + w, LSZ - w, ",\"flagged\":%s", flag_is(child) ? "true" : "false");
            }
            if (in_pak) w += snprintf(line + w, LSZ - w, ",\"leftover\":%s", leftover ? "true" : "false");
            w += snprintf(line + w, LSZ - w, "}");
            n = w;
        }
        if (n > 0 && (size_t)n < LSZ) { r = httpd_resp_send_chunk(req, line, n); sent++; }
    }
    closedir(d);

    if (r == ESP_OK) {
        n = more ? snprintf(line, LSZ, "],\"next\":%d}", offset + sent)
                 : snprintf(line, LSZ, "],\"next\":null}");
        r = httpd_resp_send_chunk(req, line, n);
    }
    free(line);
    if (r == ESP_OK) r = httpd_resp_send_chunk(req, NULL, 0);
    return r;
}

// --- the purposed Storage view ------------------------------------------------
// Bytes and files under `dir`, recursively. Bounded depth: the tree is shallow
// by construction (pak/<n>/set/<m>/file), and a loop in a corrupt filesystem
// must not take the web task with it.
static void tree_size(const char *dir, int depth, uint32_t *bytes, uint32_t *files)
{
    if (depth > 6) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    char path[300];
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' && (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0'))) continue;
        if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path)) continue;
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) tree_size(path, depth + 1, bytes, files);
        else { *bytes += (uint32_t)st.st_size; (*files)++; }
    }
    closedir(d);
}

// Sizes are SLOW on LittleFS: every stat() walks the path, and the bench's ~500
// files took 12 s. So they are measured by a background task and cached; the
// page gets every pack's identity at once and the sizes when they are ready
// ("sizing": true means ask again shortly). Cached for SIZE_TTL_S - packs change
// on a sync, a handful of times a day at most.
#define SIZE_TTL_S   600
#define SIZE_PACKS   8
#define SIZE_AREAS   4               // sys, my, www, legacy - in that order
static const char *const AREA_DIR[SIZE_AREAS]  = { "sys", "my", "www", "legacy" };
static const char *const AREA_WHAT[SIZE_AREAS] = {
    "System prompts and the floor (always kept)",
    "Recordings made on this reader",
    "Web page copy on storage",
    "Left from 1.5.0 (Program/, cd/, root clips)",
};
// What is INSIDE a pack, by what each part is for. A pack's top level is
//   name/    the voice saying people's names    - shared by all its sets
//   cue/     tap sounds                         - shared by all its sets
//   common/  the voice's generic lines (d1, until, tail...) - shared
//   set/<m>/ one theme's own lines              - just that set
// and anything else (pack.json, anim.json) is bookkeeping. The page asks "how
// much of this pack is shared and how much belongs to one set", and this is
// the answer, counted in the same pass that measures the size.
#define SIZE_PARTS   5               // name, cue, common, set (all), other
#define SIZE_SETS    8
enum { PART_NAME, PART_CUE, PART_COMMON, PART_SET, PART_OTHER };
static const char *const PART_KEY[SIZE_PARTS] = { "names", "cues", "common", "sets", "other" };
typedef struct {
    uint32_t bytes[SIZE_PARTS], files[SIZE_PARTS], clips[SIZE_PARTS];  // clips: .mp3/.wav only
    uint16_t people;                 // distinct names in name/ (ben-1, ben-poss-2 -> ben)
    uint8_t  nsets;
    int      set_num[SIZE_SETS];
    uint32_t set_bytes[SIZE_SETS], set_files[SIZE_SETS], set_clips[SIZE_SETS];
} pack_parts_t;

static bool is_clip(const char *n)
{
    const char *dot = strrchr(n, '.');
    return dot && (strcasecmp(dot, ".mp3") == 0 || strcasecmp(dot, ".wav") == 0);
}

// A clip the name filter or a sync retired is renamed x.mp3.gone and sits in
// the bin until Tidy up empties it (assets.c, TOMB_EXT). It is no longer part
// of the pack: the Storage page counts the bin separately, so counting it here
// as well made Walt's Names read "29 people" on a reader that knows nobody.
static bool is_binned(const char *n)
{
    size_t l = strlen(n);
    return l > 5 && strcmp(n + l - 5, ".gone") == 0;
}

// tree_size, also counting the audio files: a set's script.json is a file but
// not something the voice says, and "how many lines" should not count it.
static void part_walk(const char *dir, int depth, uint32_t *bytes, uint32_t *files, uint32_t *clips)
{
    if (depth > 6) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    char path[300];
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' || is_binned(e->d_name)) continue;
        if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path)) continue;
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) part_walk(path, depth + 1, bytes, files, clips);
        else { *bytes += (uint32_t)st.st_size; (*files)++; if (is_clip(e->d_name)) (*clips)++; }
    }
    closedir(d);
}
static struct {
    volatile bool ready, busy;
    int64_t  at;                                 // esp_timer us when measured
    int      pack_num[SIZE_PACKS];
    uint32_t pack_bytes[SIZE_PACKS], pack_files[SIZE_PACKS];
    pack_parts_t parts[SIZE_PACKS];
    int      npacks;
    uint32_t area_bytes[SIZE_AREAS], area_files[SIZE_AREAS];
} s_sz;

// "ben-poss-2.mp3" -> "ben": drop the extension, a trailing -<digits> (the
// rotation) and a trailing -poss (the possessive). What is left is the person.
static void name_root(const char *file, char *out, size_t sz)
{
    snprintf(out, sz, "%s", file);
    char *dot = strrchr(out, '.');
    if (dot) *dot = '\0';
    char *dash = strrchr(out, '-');
    if (dash && dash[1]) {
        const char *q = dash + 1;
        while (*q >= '0' && *q <= '9') q++;
        if (*q == '\0') *dash = '\0';
    }
    size_t n = strlen(out);
    if (n > 5 && strcmp(out + n - 5, "-poss") == 0) out[n - 5] = '\0';
}

#define PEOPLE_MAX 96
static uint16_t count_people(const char *dir)
{
    char (*seen)[24] = malloc(PEOPLE_MAX * sizeof(*seen));
    if (!seen) return 0;
    uint16_t n = 0;
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL && n < PEOPLE_MAX) {
            if (e->d_name[0] == '.' || is_binned(e->d_name)) continue;
            char root[24];
            name_root(e->d_name, root, sizeof(root));
            if (!root[0]) continue;
            bool dup = false;
            for (int i = 0; i < n && !dup; i++) dup = strcmp(seen[i], root) == 0;
            if (!dup) snprintf(seen[n++], sizeof(seen[0]), "%s", root);
        }
        closedir(d);
    }
    free(seen);
    return n;
}

// One pack, split by part. The sum of every part is the pack's size and file
// count, so the totals the page has always shown do not change.
static void pack_parts(const char *pak, pack_parts_t *pp, uint32_t *bytes, uint32_t *files)
{
    memset(pp, 0, sizeof(*pp));
    DIR *d = opendir(pak);
    if (!d) return;
    struct dirent *e;
    char path[300];
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' || is_binned(e->d_name)) continue;
        if (snprintf(path, sizeof(path), "%s/%s", pak, e->d_name) >= (int)sizeof(path)) continue;
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (!S_ISDIR(st.st_mode)) {
            pp->bytes[PART_OTHER] += (uint32_t)st.st_size; pp->files[PART_OTHER]++;
            if (is_clip(e->d_name)) pp->clips[PART_OTHER]++;
            continue;
        }
        if (strcmp(e->d_name, "set") == 0) {
            DIR *sd = opendir(path);
            if (!sd) continue;
            struct dirent *se;
            char sp[300];
            while ((se = readdir(sd)) != NULL) {
                if (se->d_name[0] == '.' || is_binned(se->d_name)) continue;
                if (snprintf(sp, sizeof(sp), "%s/%s", path, se->d_name) >= (int)sizeof(sp)) continue;
                uint32_t b = 0, f = 0, c = 0;
                struct stat sst;
                if (stat(sp, &sst) != 0) continue;
                if (S_ISDIR(sst.st_mode)) part_walk(sp, 2, &b, &f, &c);
                else { b = (uint32_t)sst.st_size; f = 1; c = is_clip(se->d_name); }
                pp->bytes[PART_SET] += b; pp->files[PART_SET] += f; pp->clips[PART_SET] += c;
                char *end;
                long m = strtol(se->d_name, &end, 10);
                if (*end == '\0' && pp->nsets < SIZE_SETS) {
                    pp->set_num[pp->nsets] = (int)m;
                    pp->set_bytes[pp->nsets] = b; pp->set_files[pp->nsets] = f;
                    pp->set_clips[pp->nsets] = c;
                    pp->nsets++;
                }
            }
            closedir(sd);
            continue;
        }
        int k = strcmp(e->d_name, "name") == 0   ? PART_NAME
              : strcmp(e->d_name, "cue") == 0    ? PART_CUE
              : strcmp(e->d_name, "common") == 0 ? PART_COMMON : PART_OTHER;
        part_walk(path, 1, &pp->bytes[k], &pp->files[k], &pp->clips[k]);
        if (k == PART_NAME) pp->people = count_people(path);
    }
    closedir(d);
    for (int k = 0; k < SIZE_PARTS; k++) { *bytes += pp->bytes[k]; *files += pp->files[k]; }
}

static void size_task(void *arg)
{
    (void)arg;
    uint32_t pb[SIZE_PACKS] = {0}, pf[SIZE_PACKS] = {0}, ab[SIZE_AREAS] = {0}, af[SIZE_AREAS] = {0};
    int pn[SIZE_PACKS], np = 0;
    // Heap, not stack: eight packs' worth is ~1.3 KB and this task has 4 KB.
    pack_parts_t *pp = calloc(SIZE_PACKS, sizeof(pack_parts_t));
    for (int i = 0; i < media_pack_count() && np < SIZE_PACKS; i++) {
        char dir[MEDIA_DIR_MAX];
        int num = media_pack_num(i);
        if (!media_pack_dir(num, dir, sizeof(dir))) continue;
        pn[np] = num;
        if (pp) pack_parts(dir, &pp[np], &pb[np], &pf[np]);
        else    tree_size(dir, 0, &pb[np], &pf[np]);
        np++;
    }
    DIR *d = opendir("/spiffs");
    if (d) {
        struct dirent *e;
        char path[300];
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.' || strcmp(e->d_name, "pak") == 0) continue;
            snprintf(path, sizeof(path), "/spiffs/%s", e->d_name);
            struct stat st;
            if (stat(path, &st) != 0) continue;
            int k = 3;                                   // legacy unless named
            for (int i = 0; i < 3; i++) if (strcmp(e->d_name, AREA_DIR[i]) == 0) k = i;
            if (S_ISDIR(st.st_mode)) tree_size(path, 0, &ab[k], &af[k]);
            else if (strcmp(e->d_name, "installed.json") != 0) { ab[3] += (uint32_t)st.st_size; af[3]++; }
        }
        closedir(d);
    }
    memcpy(s_sz.pack_num, pn, sizeof(pn));
    memcpy(s_sz.pack_bytes, pb, sizeof(pb)); memcpy(s_sz.pack_files, pf, sizeof(pf));
    if (pp) { memcpy(s_sz.parts, pp, SIZE_PACKS * sizeof(pack_parts_t)); free(pp); }
    else memset(s_sz.parts, 0, sizeof(s_sz.parts));
    memcpy(s_sz.area_bytes, ab, sizeof(ab)); memcpy(s_sz.area_files, af, sizeof(af));
    s_sz.npacks = np;
    s_sz.at = esp_timer_get_time();
    s_sz.ready = true;
    s_sz.busy = false;
    vTaskDelete(NULL);
}

// GET /api/packs[?fresh=1] -> what is on the reader, by PURPOSE rather than by
// folder: each installed pack with the identity its own pack.json carries
// (label, kind, voice, summary, its sets), its size, where packs come from, and
// the rest of the partition grouped the way a person thinks about it. The Files
// view is still there for the folder-by-folder answer; this is the one that
// says "pak/3" is the Halloween Caretaker and takes 1.1 MB.
static esp_err_t api_packs_get(httpd_req_t *req)
{
    char fresh[4] = "";
    fs_query(req, "fresh", fresh, sizeof(fresh));
    bool stale = !s_sz.ready || fresh[0] == '1' ||
                 (esp_timer_get_time() - s_sz.at) > (int64_t)SIZE_TTL_S * 1000000;
    if (stale && !s_sz.busy) {
        s_sz.busy = true;
        if (fresh[0] == '1') s_sz.ready = false;
        if (xTaskCreate(size_task, "fssize", 4096, NULL, 2, NULL) != pdPASS) s_sz.busy = false;
    }
    bool have = s_sz.ready;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "sizing", s_sz.busy);
    size_t total = 0, used = 0;
    if (esp_littlefs_info("storage", &total, &used) == ESP_OK) {
        cJSON_AddNumberToObject(root, "total", (double)total);
        cJSON_AddNumberToObject(root, "used",  (double)used);
    }
    {   // Where packs come from: the pack address and the version last APPLIED.
        device_config_t cfg;
        appcfg_load(&cfg);
        char ver[40] = "";
        assets_pack_version(ver, sizeof(ver));
        cJSON *src = cJSON_AddObjectToObject(root, "source");
        cJSON_AddStringToObject(src, "url", appcfg_assets_url(&cfg));
        cJSON_AddStringToObject(src, "version", ver);
    }

    cJSON *packs = cJSON_AddArrayToObject(root, "packs");
    for (int i = 0; i < media_pack_count(); i++) {
        int num = media_pack_num(i);
        char dir[MEDIA_DIR_MAX], mp[MEDIA_DIR_MAX + 16];
        if (!media_pack_dir(num, dir, sizeof(dir))) continue;
        snprintf(mp, sizeof(mp), "%s/pack.json", dir);
        cJSON *j = NULL;
        FILE *f = fopen(mp, "rb");
        if (f) {
            char *buf = malloc(4097);
            if (buf) { size_t n = fread(buf, 1, 4096, f); buf[n] = '\0'; j = cJSON_Parse(buf); free(buf); }
            fclose(f);
        }
        if (!j) j = cJSON_CreateObject();      // a pack with no readable identity still has a size
        cJSON_DeleteItemFromObject(j, "n");
        cJSON_AddNumberToObject(j, "num", num);
        for (int k = 0; have && k < s_sz.npacks; k++) if (s_sz.pack_num[k] == num) {
            cJSON_AddNumberToObject(j, "bytes", s_sz.pack_bytes[k]);
            cJSON_AddNumberToObject(j, "files", s_sz.pack_files[k]);
            // {"names":{"bytes","files","people"},"cues":{...},"common":{...},
            //  "sets":{...},"other":{...},"set":[{"n","bytes","files"}]}
            const pack_parts_t *pp = &s_sz.parts[k];
            cJSON *parts = cJSON_AddObjectToObject(j, "parts");
            for (int q = 0; parts && q < SIZE_PARTS; q++) {
                cJSON *o = cJSON_AddObjectToObject(parts, PART_KEY[q]);
                cJSON_AddNumberToObject(o, "bytes", pp->bytes[q]);
                cJSON_AddNumberToObject(o, "files", pp->files[q]);
                cJSON_AddNumberToObject(o, "clips", pp->clips[q]);
                if (q == PART_NAME) cJSON_AddNumberToObject(o, "people", pp->people);
            }
            cJSON *sa = parts ? cJSON_AddArrayToObject(parts, "set") : NULL;
            for (int q = 0; sa && q < pp->nsets; q++) {
                cJSON *o = cJSON_CreateObject();
                cJSON_AddNumberToObject(o, "n", pp->set_num[q]);
                cJSON_AddNumberToObject(o, "bytes", pp->set_bytes[q]);
                cJSON_AddNumberToObject(o, "files", pp->set_files[q]);
                cJSON_AddNumberToObject(o, "clips", pp->set_clips[q]);
                cJSON_AddItemToArray(sa, o);
            }
        }
        cJSON_AddItemToArray(packs, j);
    }
    cJSON *areas = cJSON_AddArrayToObject(root, "areas");
    for (int k = 0; have && k < SIZE_AREAS; k++) {
        if (!s_sz.area_files[k]) continue;
        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "dir",  AREA_DIR[k]);
        cJSON_AddStringToObject(a, "what", AREA_WHAT[k]);
        cJSON_AddNumberToObject(a, "bytes", s_sz.area_bytes[k]);
        cJSON_AddNumberToObject(a, "files", s_sz.area_files[k]);
        cJSON_AddItemToArray(areas, a);
    }
    return send_json(req, root);
}

// --- storage upkeep: check, clean up, fetch missing --------------------------
// The two buttons on the Packs view. Both are slow - a LittleFS walk is seconds,
// a sync is minutes - so a handler only STARTS a job and the page polls
// GET /api/storage for where it got to. One job at a time.
//
// "Clean up" never decides for itself what is unneeded. A pack file goes only
// if the install record (what the last sync was told to keep) does not list it
// - assets_audit's orphans - through the same capped, logged retire `audit
// retire` uses; then retired files and the my/ recycle bin are destroyed.
// sys/, my/ recordings that are not in the bin, and 1.5.0's Program/ (the audio
// fallback reads it) are never touched.
//
// "Fetch missing" is `sync-media`: a forced pack sync, which re-checks every
// file against the pack and downloads what is absent or damaged.
static struct {
    volatile bool busy;
    char     job[10];                // "check" | "cleanup" | "fetch"
    bool     have;                   // a check has completed at least once
    int64_t  at;                     // esp_timer us of that check
    assets_audit_t a;
    int      cap;                    // orphans one ordinary clean-up may retire; -1 = none
    uint32_t bin_bytes, bin_files;
    bool     last_ok, refused;
    const char *volatile stage;      // what the running job is doing now, for the page
    int64_t  started;                // esp_timer us the running job began
    char     last_job[10];
    char     msg[200];               // what the last cleanup/fetch did, for a person
    struct {                         // what 1.5.0 left - see v1_scan()
        uint32_t files, bytes;
        bool     confirmed;          // this image is confirmed (no rollback pending)
        int      nneed;              // V2 clips missing that the old tree stands in for
        char     need[4][40];        // the first few of them, for the page
    } v1;
} s_st;

// --- what 1.5.0 left ---------------------------------------------------------
// An upgraded unit still carries its whole 1.5.0 tree: Program/ (prompts), cd/
// (countdown lines) and the tap sounds at the partition root - about 4 MB on
// the gift. V2 reads almost none of it. Two things do still lean on it, and
// they are the whole reason this is a button and not a pack `remove`:
//
//   - audio.c's legacy_name(): a sys/prompt/X that is not on flash plays
//     Program/X, and a missing sys/cue/chime plays the root chime. needhelp.c
//     does the same for the help pool. So the tree may go only once every
//     Program/ clip has its sys/prompt/ twin, and the chime its sys/cue/ one.
//   - a rollback to 1.5.0. That app has only this tree to speak from, and
//     without it is mute (docs/upgrade-staging.md 3.6). So the tree may go only
//     once this image is confirmed - and the page says, before anyone presses
//     it, that this is the end of going back.
//
// What is removed: Program/, cd/, and the regular files at the root - never
// sys/, my/, www/, pak/, installed.json, or a dotfile. Nothing is recorded
// about the job: the next scan reads what is still there, so a removal cut
// short by a power cut just shows the rest, and pressing again finishes it.
#define V1_WITNESS_NAME  "start-mode"     // ASSETS_LAYOUT1_WITNESS - goes last

static bool v1_root_file(const char *name)
{
    return name[0] != '.' && strcmp(name, "installed.json") != 0;
}

// Does V2's own tree hold `name` (any extension) in `dir`?
static bool v2_has(const char *dir, const char *name)
{
    char stem[64], want[160];
    snprintf(stem, sizeof(stem), "%s", name);
    char *dot = strrchr(stem, '.');
    if (dot) *dot = '\0';
    snprintf(want, sizeof(want), "%s%s.mp3", dir, stem);
    return audio_resolve(want, NULL, 0);
}

static void v1_need(const char *what)
{
    if (s_st.v1.nneed < 4)
        snprintf(s_st.v1.need[s_st.v1.nneed], sizeof(s_st.v1.need[0]), "%s", what);
    s_st.v1.nneed++;
}

static void v1_scan(void)
{
    uint32_t b = 0, f = 0;
    s_st.v1.nneed = 0;
    tree_size("/spiffs/Program", 0, &b, &f);
    tree_size("/spiffs/cd", 0, &b, &f);
    DIR *d = opendir("/spiffs");
    if (d) {
        struct dirent *e;
        char path[300];
        while ((e = readdir(d)) != NULL) {
            if (!v1_root_file(e->d_name)) continue;
            snprintf(path, sizeof(path), "/spiffs/%s", e->d_name);
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            b += (uint32_t)st.st_size; f++;
            char stem[40];
            snprintf(stem, sizeof(stem), "%.39s", e->d_name);
            char *dot = strrchr(stem, '.');
            if (dot) *dot = '\0';
            if (strcmp(stem, "chime") == 0 && !v2_has("/spiffs/sys/cue/", e->d_name))
                v1_need("sys/cue/chime");
        }
        closedir(d);
    }
    d = opendir("/spiffs/Program");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            if (!v2_has("/spiffs/sys/prompt/", e->d_name)) {
                char what[40];
                snprintf(what, sizeof(what), "sys/prompt/%.24s", e->d_name);
                v1_need(what);
            }
        }
        closedir(d);
    }
    s_st.v1.files = f;
    s_st.v1.bytes = b;
    s_st.v1.confirmed = ota_confirmed() && !ota_image_pending();
}

// Delete everything under `dir` (depth-first), then `dir` itself. One entry at
// a time with the directory closed in between, rather than unlinking under an
// open readdir(). `keep` (a stem, may be NULL) is left for the caller to take
// last. Returns false on the first thing that would not go.
static bool v1_rm_tree(const char *dir, int depth, const char *keep, uint32_t *files, uint32_t *bytes)
{
    if (depth > 6) return false;
    char path[300];
    for (;;) {
        DIR *d = opendir(dir);
        if (!d) return true;                          // already gone
        struct dirent *e;
        bool found = false;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.' && (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0'))) continue;
            if (keep && strncmp(e->d_name, keep, strlen(keep)) == 0 && e->d_name[strlen(keep)] == '.') continue;
            if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path)) continue;
            found = true;
            break;
        }
        closedir(d);
        if (!found) break;
        struct stat st;
        if (stat(path, &st) != 0) return false;
        if (S_ISDIR(st.st_mode)) {
            if (!v1_rm_tree(path, depth + 1, NULL, files, bytes)) return false;
        } else {
            if (unlink(path) != 0) { ESP_LOGE(TAG, "1.5.0 removal: could not delete %s", path); return false; }
            (*files)++; *bytes += (uint32_t)st.st_size;
        }
    }
    if (keep) return true;                            // the caller removes it after the keeper
    if (rmdir(dir) != 0) { ESP_LOGE(TAG, "1.5.0 removal: could not remove %s", dir); return false; }
    return true;
}

static void storage_remove_v1(void)
{
    if (!assets_heavy_lock(0)) { s_st.refused = true; return; }
    s_st.stage = "checking V2 has its own copy of everything";
    v1_scan();
    if (!s_st.v1.confirmed) {
        assets_heavy_unlock();
        s_st.last_ok = false;
        snprintf(s_st.msg, sizeof(s_st.msg), "Not yet: this firmware has not finished confirming itself, "
                 "and until it does the reader may still need to go back to 1.5.0.");
        return;
    }
    if (s_st.v1.nneed > 0) {
        assets_heavy_unlock();
        s_st.last_ok = false;
        snprintf(s_st.msg, sizeof(s_st.msg), "Not yet: %d V2 clip(s) are missing and the 1.5.0 copies stand in "
                 "for them (first: %s). Fetch missing, then try again.", s_st.v1.nneed, s_st.v1.need[0]);
        return;
    }
    ESP_LOGW(TAG, "removing what 1.5.0 left: %u file(s), %u B", (unsigned)s_st.v1.files, (unsigned)s_st.v1.bytes);
    uint32_t f = 0, b = 0;
    bool ok = true;
    s_st.stage = "removing the 1.5.0 countdown lines (cd/)";
    ok = v1_rm_tree("/spiffs/cd", 0, NULL, &f, &b);
    if (ok) {
        s_st.stage = "removing the 1.5.0 tap sounds";
        char path[300];
        for (;;) {                                    // one at a time, as in v1_rm_tree
            DIR *d = opendir("/spiffs");
            if (!d) break;
            struct dirent *e;
            bool found = false;
            struct stat st;
            while ((e = readdir(d)) != NULL) {
                if (!v1_root_file(e->d_name)) continue;
                snprintf(path, sizeof(path), "/spiffs/%s", e->d_name);
                if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) { found = true; break; }
            }
            closedir(d);
            if (!found) break;
            if (unlink(path) != 0) { ESP_LOGE(TAG, "1.5.0 removal: could not delete %s", path); ok = false; break; }
            f++; b += (uint32_t)st.st_size;
        }
    }
    // Program/ last, and its layout witness last of all: while any of the old
    // tree is still here, the device keeps saying it has the 1.5.0 layout.
    if (ok) {
        s_st.stage = "removing the 1.5.0 prompts (Program/)";
        ok = v1_rm_tree("/spiffs/Program", 0, V1_WITNESS_NAME, &f, &b)
          && v1_rm_tree("/spiffs/Program", 0, NULL, &f, &b);
    }
    audio_fs_changed();                               // whatever was removed, ok or not
    assets_heavy_unlock();
    s_sz.ready = false;
    s_st.last_ok = ok;
    if (ok)
        snprintf(s_st.msg, sizeof(s_st.msg), "Removed what 1.5.0 left: %u file(s), %u KB freed. "
                 "This reader can no longer go back to 1.5.0.", (unsigned)f, (unsigned)((b + 1023) / 1024));
    else
        snprintf(s_st.msg, sizeof(s_st.msg), "Removed %u file(s) (%u KB), then one would not delete. "
                 "Press again to finish; nothing V2 uses was touched.", (unsigned)f, (unsigned)((b + 1023) / 1024));
}

static void storage_check(void)
{
    v1_scan();

    assets_audit_t a;
    assets_audit(&a, NULL, NULL);
    uint32_t bb = 0, bf = 0;
    tree_size("/spiffs/" BIN_REL, 0, &bb, &bf);
    s_st.a = a;
    s_st.cap = assets_orphan_cap();
    s_st.bin_bytes = bb;
    s_st.bin_files = bf / 2;         // every binned item has a .from sidecar
    s_st.at = esp_timer_get_time();
    s_st.have = true;
}

static void storage_cleanup(bool all)
{
    if (!assets_heavy_lock(0)) {
        // Not kept as the "last" result: the page shows the sync while it runs,
        // and a stale "busy" line after it finished would only confuse.
        s_st.refused = true;
        return;
    }
    // Each step is a walk of the whole pack tree, and LittleFS stats are slow -
    // on the bench (~300 files) the job takes a minute or two. The page shows
    // which step it is on, so a minute does not look like a hang.
    int was_retired = s_st.have ? s_st.a.retired : 0;
    size_t lb = 0;
    s_st.stage = "finding and setting aside leftovers";
    int n = assets_retire_orphans(all, &lb);
    s_st.stage = "deleting set-aside files";
    size_t tb = assets_purge_retired();
    s_st.stage = "emptying the recycle bin";
    int binned = bin_empty();
    assets_heavy_unlock();
    s_sz.ready = false;              // the Packs sizes are out of date now
    s_st.last_ok = n >= 0;
    if (n == ASSETS_RETIRE_NO_RECORD)
        snprintf(s_st.msg, sizeof(s_st.msg),
                 "Emptied the bin (%d item(s)). Left pack files alone: the install record "
                 "can't be read, so nothing can tell which are unneeded. A sync rebuilds it.", binned);
    else if (n == ASSETS_RETIRE_TOO_MANY)
        snprintf(s_st.msg, sizeof(s_st.msg),
                 "Emptied the bin (%d item(s)). Left pack files alone: more look unneeded than "
                 "one clean-up should remove, which can mean the record is wrong. "
                 "Look them over, then use Remove anyway.", binned);
    else
        snprintf(s_st.msg, sizeof(s_st.msg),
                 "Removed %d leftover pack file(s) and %d item(s) from the bin; %u KB freed.",
                 n + was_retired, binned, (unsigned)((tb + 1023) / 1024));
    (void)lb;
}

static void storage_fetch(void)
{
    if (!wifi_is_connected()) {
        s_st.last_ok = false;
        snprintf(s_st.msg, sizeof(s_st.msg), "Not connected to Wi-Fi.");
        return;
    }
    device_config_t cfg;
    appcfg_load(&cfg);
    const char *pack = appcfg_assets_url(&cfg);
    const char *url  = pack[0] ? pack : appcfg_ota_url(&cfg);
    if (!url[0]) {
        s_st.last_ok = false;
        snprintf(s_st.msg, sizeof(s_st.msg), "No pack address is set, so there is nowhere to fetch from.");
        return;
    }
    // Don't cut a sound off mid-word: the TLS handshake starves the audio loop.
    while (app_moment_busy()) vTaskDelay(pdMS_TO_TICKS(100));
    int updated = 0;
    bool deferred = false;
    esp_err_t r = assets_sync_pack(url, FW_VERSION, &updated, &deferred, true);
    s_sz.ready = false;
    s_st.last_ok = (r == ESP_OK);
    if (r == ESP_ERR_REMOTE_BUSY)
        snprintf(s_st.msg, sizeof(s_st.msg), "The reader is busy with another sync. Try again in a minute.");
    else if (deferred)
        snprintf(s_st.msg, sizeof(s_st.msg), "The pack needs newer firmware than this reader has, so nothing was fetched.");
    else if (r == ESP_OK)
        snprintf(s_st.msg, sizeof(s_st.msg), updated ? "Fetched %d file(s); everything now matches the pack."
                                                     : "Nothing was missing; everything matches the pack.", updated);
    else
        snprintf(s_st.msg, sizeof(s_st.msg), "Fetched %d file(s), but some failed. It will try again on its own later.", updated);
}

static void storage_task(void *arg)
{
    (void)arg;
    s_st.refused = false;
    s_st.started = esp_timer_get_time();
    s_st.stage = strcmp(s_st.job, "fetch") == 0 ? "checking every file against the pack" : "";
    if      (strcmp(s_st.job, "cleanup") == 0)  storage_cleanup(false);
    else if (strcmp(s_st.job, "cleanall") == 0) storage_cleanup(true);
    else if (strcmp(s_st.job, "fetch") == 0)   storage_fetch();
    else if (strcmp(s_st.job, "removev1") == 0) storage_remove_v1();
    if (strcmp(s_st.job, "check") != 0 && !s_st.refused) snprintf(s_st.last_job, sizeof(s_st.last_job), "%s", s_st.job);
    if (strcmp(s_st.job, "check") != 0) s_st.stage = "counting what is left";
    storage_check();                 // every job ends with fresh numbers
    s_st.busy = false;
    vTaskDelete(NULL);
}

static bool storage_start(const char *job)
{
    if (s_st.busy) return false;
    s_st.busy = true;
    snprintf(s_st.job, sizeof(s_st.job), "%s", job);
    // A sync needs the stack the network task has; a walk needs far less, but
    // one size keeps this simple and the task only lives for the job.
    if (xTaskCreate(storage_task, "fsjob", 10240, NULL, 3, NULL) != pdPASS) { s_st.busy = false; return false; }
    return true;
}

// GET /api/storage -> {"busy","job","checked","leftovers":{files,bytes},
//   "retired":{..},"bin":{..},"missing","last":{"job","ok","msg"}}
// The first GET (or one more than SIZE_TTL_S after the last check) starts a check.
static esp_err_t api_storage_get(httpd_req_t *req)
{
    if (!s_st.busy && (!s_st.have || (esp_timer_get_time() - s_st.at) > (int64_t)SIZE_TTL_S * 1000000))
        storage_start("check");
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "busy", s_st.busy);
    cJSON_AddStringToObject(j, "job", s_st.busy ? s_st.job : "");
    if (s_st.busy) {
        cJSON_AddStringToObject(j, "stage", s_st.stage ? s_st.stage : "");
        cJSON_AddNumberToObject(j, "secs", (double)((esp_timer_get_time() - s_st.started) / 1000000));
    }
    // A pack sync of the reader's own (boot, hourly, or remote) holds the same
    // lock a clean-up needs, so the page waits it out rather than offering a
    // button that would only say "busy".
    cJSON_AddBoolToObject(j, "syncing", !s_st.busy && assets_heavy_active());
    cJSON_AddBoolToObject(j, "checked", s_st.have);
    if (s_st.have) {
        cJSON *o = cJSON_AddObjectToObject(j, "leftovers");
        cJSON_AddNumberToObject(o, "files", s_st.a.orphans);
        cJSON_AddNumberToObject(o, "bytes", (double)s_st.a.bytes_orphan);
        // More than one ordinary clean-up will remove: the page says so on the
        // button instead of promising a number the job then refuses.
        cJSON_AddNumberToObject(o, "cap", s_st.cap);
        cJSON_AddBoolToObject(o, "over", s_st.cap >= 0 && s_st.a.orphans > s_st.cap);
        o = cJSON_AddObjectToObject(j, "retired");
        cJSON_AddNumberToObject(o, "files", s_st.a.retired);
        cJSON_AddNumberToObject(o, "bytes", (double)s_st.a.bytes_retired);
        o = cJSON_AddObjectToObject(j, "bin");
        cJSON_AddNumberToObject(o, "files", s_st.bin_files);
        cJSON_AddNumberToObject(o, "bytes", s_st.bin_bytes);
        cJSON_AddNumberToObject(j, "missing", s_st.a.missing);
        // What 1.5.0 left, and whether it may go yet - see v1_scan().
        cJSON *v = cJSON_AddObjectToObject(j, "v1");
        cJSON_AddNumberToObject(v, "files", s_st.v1.files);
        cJSON_AddNumberToObject(v, "bytes", s_st.v1.bytes);
        cJSON_AddBoolToObject(v, "confirmed", s_st.v1.confirmed);
        cJSON *need = cJSON_AddArrayToObject(v, "needs");
        for (int i = 0; i < s_st.v1.nneed && i < 4; i++)
            cJSON_AddItemToArray(need, cJSON_CreateString(s_st.v1.need[i]));
        cJSON_AddNumberToObject(v, "nneeds", s_st.v1.nneed);
        cJSON_AddBoolToObject(v, "ready", s_st.v1.files > 0 && s_st.v1.confirmed && s_st.v1.nneed == 0);
    }
    if (s_st.last_job[0]) {
        cJSON *o = cJSON_AddObjectToObject(j, "last");
        cJSON_AddStringToObject(o, "job", s_st.last_job);
        cJSON_AddBoolToObject(o, "ok", s_st.last_ok);
        cJSON_AddStringToObject(o, "msg", s_st.msg);
    }
    return send_json(req, j);
}

// POST /api/storage  (form: action=cleanup|cleanall|fetch|check). cleanall is
// cleanup past the quarter cap - the page asks the person first. It still
// refuses when the install record is unreadable or empty. -> {"ok":true} or 409 when a job is running.
static esp_err_t api_storage_post(httpd_req_t *req)
{
    char body[48];
    if (req->content_len >= (int)sizeof(body)) return fs_fail(req, "400 Bad Request", "body too long");
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;
    char action[12];
    if (fs_form(body, "action", action, sizeof(action)) <= 0 ||
        (strcmp(action, "cleanup") && strcmp(action, "cleanall") && strcmp(action, "fetch") && strcmp(action, "check")
         && strcmp(action, "removev1")))
        return fs_fail(req, "400 Bad Request", "action must be cleanup, cleanall, fetch, check or removev1");
    // The one that cannot be undone, and ends going back to 1.5.0: the page's
    // typed confirmation travels with it, so nothing posts it by accident.
    if (strcmp(action, "removev1") == 0) {
        char conf[12];
        if (fs_form(body, "confirm", conf, sizeof(conf)) <= 0 || strcmp(conf, "remove") != 0)
            return fs_fail(req, "400 Bad Request", "removev1 needs confirm=remove");
    }
    if (!storage_start(action)) return fs_fail(req, "409 Conflict", "already working on storage - wait for it to finish");
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "ok", true);
    return send_json(req, j);
}

// "Check now" on the Advanced page - see app_check_request() in main.c. These
// two only record the ask and report on it; the network task runs the same
// check the 6 h schedule runs.
static const char *check_name(uint8_t w)
{
    return (w & APP_CHECK_FIRMWARE) ? "firmware" : (w & APP_CHECK_PACKS) ? "packs" :
           (w & APP_CHECK_FEEDS) ? "feeds" : "";
}

// GET /api/check -> {"busy","what","stage","secs","last":{"what","ok","msg"}}
static esp_err_t api_check_get(httpd_req_t *req)
{
    app_check_status_t st;
    app_check_status(&st);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "busy", st.busy);
    cJSON_AddStringToObject(j, "what", check_name(st.what));
    if (st.busy) {
        cJSON_AddStringToObject(j, "stage", st.stage);
        cJSON_AddNumberToObject(j, "secs", st.secs);
    }
    // The reader's own scheduled sync, or a storage job, holds the same lock.
    cJSON_AddBoolToObject(j, "syncing", !st.busy && (assets_heavy_active() || app_housekeeping_busy()));
    cJSON_AddStringToObject(j, "running", FW_VERSION);
    if (st.last_what) {
        cJSON *o = cJSON_AddObjectToObject(j, "last");
        cJSON_AddStringToObject(o, "what", check_name(st.last_what));
        cJSON_AddBoolToObject(o, "ok", st.last_ok);
        cJSON_AddStringToObject(o, "msg", st.msg);
    }
    return send_json(req, j);
}

// POST /api/check  (form: what=packs|firmware|feeds) -> {"ok":true}, or an error:
//   409 already checking / still starting up, 503 no Wi-Fi.
static esp_err_t api_check_post(httpd_req_t *req)
{
    char body[48];
    if (req->content_len >= (int)sizeof(body)) return fs_fail(req, "400 Bad Request", "body too long");
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;
    char what[12];
    uint8_t w = 0;
    if (fs_form(body, "what", what, sizeof(what)) > 0) {
        if      (strcmp(what, "packs") == 0)    w = APP_CHECK_PACKS;
        else if (strcmp(what, "firmware") == 0) w = APP_CHECK_FIRMWARE;
        else if (strcmp(what, "feeds") == 0)    w = APP_CHECK_FEEDS;
    }
    if (!w) return fs_fail(req, "400 Bad Request", "what must be packs, firmware or feeds");
    switch (app_check_request(w)) {
    case APP_CHECK_OK: break;
    case APP_CHECK_ERR_OFFLINE:
        return fs_fail(req, "503 Service Unavailable", "The reader is not on Wi-Fi, so it cannot check.");
    case APP_CHECK_ERR_STARTING:
        return fs_fail(req, "409 Conflict", "The reader is still doing its start-up check. Try again in a minute.");
    case APP_CHECK_ERR_BUSY:
        return fs_fail(req, "409 Conflict", "The reader is already checking or syncing. Wait for it to finish.");
    default:
        return fs_fail(req, "400 Bad Request", "nothing to check");
    }
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "ok", true);
    return send_json(req, j);
}

// GET /api/file?path=<rel> - the bytes of one audio file, for an <audio> element.
// Binned items play too: the bin is where you check what you are about to lose.
static esp_err_t api_file_get(httpd_req_t *req)
{
    char rel[FSPATH_REL_MAX + 2];
    int q = fs_query(req, "path", rel, sizeof(rel));
    if (q < 0)  return fs_fail(req, "400 Bad Request", "path too long");
    if (q == 0) return fs_fail(req, "400 Bad Request", "path is required");

    char full[FSPATH_FULL_MAX];
    const char *why;
    fspath_rc_t rc = fspath_check(rel, FSPATH_READ, full, sizeof(full), &why);
    if (rc != FSPATH_OK) return fs_refuse(req, rc, why);

    FILE *f = fopen(full, "rb");
    if (!f) return fs_fail(req, "404 Not Found", "no such file");
    char *buf = malloc(SND_CHUNK);
    if (!buf) { fclose(f); return fs_fail(req, "500 Internal Server Error", "no memory"); }

    const char *dot = strrchr(full, '.');
    httpd_resp_set_type(req, (dot && strcasecmp(dot, ".mp3") == 0) ? "audio/mpeg" : "audio/wav");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    size_t got;
    esp_err_t r = ESP_OK;
    while (r == ESP_OK && (got = fread(buf, 1, SND_CHUNK, f)) > 0)
        r = httpd_resp_send_chunk(req, buf, (ssize_t)got);
    free(buf);
    fclose(f);
    if (r == ESP_OK) r = httpd_resp_send_chunk(req, NULL, 0);
    return r;
}

// POST /api/file/delete  (form: path=<rel>)
//   a recording under my/   -> moved to the bin:  {"ok":true,"path":...,"binned":true,"id":"000042-joe-0.wav"}
//   an item in my/.bin/      -> removed for good:  {"ok":true,"path":...,"binned":false}
// Nothing is rescanned: the name resolver and /api/names read my/ live, and the
// bin is not a place either of them looks.
static esp_err_t api_file_delete(httpd_req_t *req)
{
    char body[FSPATH_REL_MAX * 3 + 16];
    // Refused rather than cut, for the same reason as the query.
    if (req->content_len >= (int)sizeof(body)) return fs_fail(req, "400 Bad Request", "body too long");
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    char rel[FSPATH_REL_MAX + 2];
    int got = fs_form(body, "path", rel, sizeof(rel));
    if (got < 0) return fs_fail(req, "400 Bad Request", "path too long");
    if (got == 0 || !rel[0]) return fs_fail(req, "400 Bad Request", "path is required");

    const char *why = NULL;
    cJSON *j = NULL;
    if (strncmp(rel, BIN_REL "/", sizeof(BIN_REL)) == 0) {
        bf_rc_t rc = bin_delete(rel + sizeof(BIN_REL), &why);
        if (rc != BF_OK) return bf_refuse(req, rc, why);
        if ((j = cJSON_CreateObject())) {
            cJSON_AddBoolToObject(j, "ok", true);
            cJSON_AddStringToObject(j, "path", rel);
            cJSON_AddBoolToObject(j, "binned", false);
        }
    } else {
        char id[BIN_ID_MAX];
        bf_rc_t rc = bin_move(rel, id, sizeof(id), &why);
        if (rc != BF_OK) return bf_refuse(req, rc, why);
        if ((j = cJSON_CreateObject())) {
            cJSON_AddBoolToObject(j, "ok", true);
            cJSON_AddStringToObject(j, "path", rel);
            cJSON_AddBoolToObject(j, "binned", true);
            cJSON_AddStringToObject(j, "id", id);
        }
    }
    return send_json_obj(req, j);
}

// POST /api/file/bin  (form: action=restore&id=<bin id> | action=empty)
//   restore -> {"ok":true,"id":...,"path":"my/name/joe-0.wav"}   409 if that path is taken
//   empty   -> {"ok":true,"removed":3}
static esp_err_t api_file_bin(httpd_req_t *req)
{
    char body[BIN_ID_MAX * 3 + 48];
    if (req->content_len >= (int)sizeof(body)) return fs_fail(req, "400 Bad Request", "body too long");
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    char action[16];
    if (fs_form(body, "action", action, sizeof(action)) <= 0)
        return fs_fail(req, "400 Bad Request", "action must be restore or empty");

    cJSON *j = NULL;
    if (strcmp(action, "empty") == 0) {
        int removed = bin_empty();
        if ((j = cJSON_CreateObject())) {
            cJSON_AddBoolToObject(j, "ok", true);
            cJSON_AddNumberToObject(j, "removed", removed);
        }
    } else if (strcmp(action, "restore") == 0) {
        char id[BIN_ID_MAX], to[FSPATH_REL_MAX + 2];
        if (fs_form(body, "id", id, sizeof(id)) <= 0) return fs_fail(req, "400 Bad Request", "id is required");
        const char *why = NULL;
        bf_rc_t rc = bin_restore(id, to, sizeof(to), &why);
        if (rc != BF_OK) return bf_refuse(req, rc, why);
        if ((j = cJSON_CreateObject())) {
            cJSON_AddBoolToObject(j, "ok", true);
            cJSON_AddStringToObject(j, "id", id);
            cJSON_AddStringToObject(j, "path", to);
        }
    } else {
        return fs_fail(req, "400 Bad Request", "action must be restore or empty");
    }
    return send_json_obj(req, j);
}

// POST /api/file/flag  (form: path=<rel>&on=1|0)  ->  {"ok":true,"path":...,"flagged":true}
// Pack and system clips only; ABSENT `on` means on.
static esp_err_t api_file_flag(httpd_req_t *req)
{
    char body[FSPATH_REL_MAX * 3 + 24];
    if (req->content_len >= (int)sizeof(body)) return fs_fail(req, "400 Bad Request", "body too long");
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    char rel[FSPATH_REL_MAX + 2], on[4];
    int got = fs_form(body, "path", rel, sizeof(rel));
    if (got < 0) return fs_fail(req, "400 Bad Request", "path too long");
    if (got == 0 || !rel[0]) return fs_fail(req, "400 Bad Request", "path is required");
    bool set = !(fs_form(body, "on", on, sizeof(on)) > 0 && on[0] == '0');

    const char *why = NULL;
    bf_rc_t rc = flag_set(rel, set, &why);
    if (rc != BF_OK) return bf_refuse(req, rc, why);

    cJSON *j = cJSON_CreateObject();
    if (j) {
        cJSON_AddBoolToObject(j, "ok", true);
        cJSON_AddStringToObject(j, "path", rel);
        cJSON_AddBoolToObject(j, "flagged", set);
    }
    return send_json_obj(req, j);
}

// POST /api/band/play  (uid) -> behave as though that band had just been tapped.
//
// Not a "play this file" endpoint on purpose. It queues the UID for the main
// loop, so the moment runs where every moment runs and takes the whole path:
// the scan counter moves, the countdown gates the same way, a third press in a
// row still earns a cheeky line, and variants rotate. Playing audio straight
// from this handler would have tested none of that, and would have started a
// clip from the HTTP task while the LED loop was mid-frame.
static esp_err_t api_band_play(httpd_req_t *req)
{
    char body[128];
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    char uidhex[24];
    uint8_t u[UID_LEN_MAX], ulen = 0;
    if (!form_get(body, "uid", uidhex, sizeof(uidhex))) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no uid");  return ESP_OK; }
    if (!hex_to_uid(uidhex, u, &ulen))                  { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad uid"); return ESP_OK; }

    bool queued = app_play_band(u, ulen);
    ESP_LOGI(TAG, "web play %s: %s", uidhex, queued ? "queued" : "busy");

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", queued);
    return send_json(req, root);
}

// GET /api/band/preview?uid=XX -> the clip a tap on this band would play right
// now, as a path /api/file can serve, so the page can play it in the BROWSER
// ("Play here") instead of on the device.
//
// Same chain a tap walks in main.c celebrate(): the stored id through
// sound_resolve_cue (theme default, floor), "random" drawn from the same pool,
// then sound_pick for the variant - so a pooled sound previews a different
// variant each press, exactly as taps do. What it deliberately does NOT do is the
// countdown or cheeky line a tap may say instead: those are composed per tap and
// per day; this is "what does this band sound like".
//
//   {"ok":true,"path":"pak/2/cue/chime.mp3","why":"..."}   playable
//   {"ok":false,"why":"..."}                                 nothing to preview
static esp_err_t api_band_preview(httpd_req_t *req)
{
    char uidhex[24];
    uint8_t u[UID_LEN_MAX], ulen = 0;
    if (fs_query(req, "uid", uidhex, sizeof(uidhex)) <= 0 || !hex_to_uid(uidhex, u, &ulen)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad uid");
        return ESP_OK;
    }

    cJSON *root = cJSON_CreateObject();
    uint8_t kind = CARD_INFER, a = 0;
    char id[64] = "";
    if (!store_lookup(u, ulen, &kind, id, sizeof(id), &a)) {
        cJSON_AddBoolToObject(root, "ok", false);
        cJSON_AddStringToObject(root, "why", "this band is not enrolled");
        return send_json(req, root);
    }

    char logical[CD_PATH_MAX] = "";
    const char *why = "";
    bool want_random = (kind != CARD_CLIP || !id[0]);   // a tap plays a random cue for these
    if (!want_random) {
        cue_why_t w = sound_resolve_cue(id, logical, sizeof(logical));
        why = sound_cue_why_text(w);
        if (w == CUE_RANDOM) want_random = true;
        else if (w == CUE_NONE) logical[0] = '\0';
    }
    if (want_random) {
        int n = sound_random_count();
        const char *any = (n > 0) ? sound_random_path((int)(esp_random() % (uint32_t)n)) : NULL;
        if (any) snprintf(logical, sizeof(logical), "%s", any);
        why = "random - a different cue each tap";
    }

    char pick[CD_PATH_MAX] = "", real[CD_PATH_MAX] = "";
    if (logical[0]) sound_pick(logical, pick, sizeof(pick));
    const char *pre = "/spiffs/";
    if (pick[0] && audio_resolve(pick, real, sizeof(real)) && strncmp(real, pre, strlen(pre)) == 0) {
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "path", real + strlen(pre));
    } else {
        cJSON_AddBoolToObject(root, "ok", false);
        if (!why[0]) why = "no clip on the device for this band";
    }
    cJSON_AddStringToObject(root, "why", why);
    return send_json(req, root);
}

// POST /api/band/delete  (uid) -> remove a band (enrollment + name).
static esp_err_t api_band_delete(httpd_req_t *req)
{
    char body[128];
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;
    char uidhex[24];
    uint8_t u[UID_LEN_MAX], ulen = 0;
    if (!form_get(body, "uid", uidhex, sizeof(uidhex)) || !hex_to_uid(uidhex, u, &ulen)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad uid");
        return ESP_OK;
    }
    char canon[UID_HEX_MAX]; uid_hex(u, ulen, canon, sizeof(canon));
    store_erase(u, ulen);
    bands_clear_name(canon);
    ESP_LOGI(TAG, "band deleted: %s", canon);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

// POST /api/reboot -> restart the device (saves a trip to the plug).
static esp_err_t api_reboot(httpd_req_t *req)
{
    ESP_LOGW(TAG, "reboot requested from the web page");
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    esp_err_t r = send_json(req, root);
    xTaskCreate(reboot_task, "reboot", REBOOT_STACK, NULL, 5, NULL);   // after the reply flushes
    return r;
}

// ===========================================================================
// GET /api/log[?part=boot|clips|recent] -> the in-memory log (bootlog.c) as
// text. Same access as every other GET on this page: the LAN. It holds the
// same URLs /api/packs and /api/feeds already show, nothing more.
//
// POST /api/log  action=clear -> empty the recent ring and clip lines once
// they have been downloaded (the boot section stays pinned).
// POST /api/log  tag=<log tag or *>&level=<none|error|warn|info|debug|verbose>
// -> more (or less) detail for one area until the next restart. Never saved:
// a reader left chatty forever is a reader that fills its own log.
static esp_err_t api_log_get(httpd_req_t *req)
{
    char q[48], part[16] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK)
        httpd_query_key_value(q, "part", part, sizeof(part));
    return bootlog_send(req, part);
}

static esp_err_t api_log_post(httpd_req_t *req)
{
    char body[96], tag[24] = "", lvl[12] = "", action[12] = "";
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;
    if (form_get(body, "action", action, sizeof(action)) && strcmp(action, "clear") == 0) {
        bootlog_clear();
        ESP_LOGI(TAG, "log cleared from the web page (boot section kept)");
        cJSON *root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        return send_json(req, root);
    }
    form_get(body, "tag", tag, sizeof(tag));
    form_get(body, "level", lvl, sizeof(lvl));
    static const char *names[] = { "none", "error", "warn", "info", "debug", "verbose" };
    int level = -1;
    for (int i = 0; i < 6; i++) if (strcmp(lvl, names[i]) == 0) level = i;
    if (!tag[0] || level < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "need tag and level (none|error|warn|info|debug|verbose)");
        return ESP_OK;
    }
    esp_log_level_set(tag, (esp_log_level_t)level);
    ESP_LOGW(TAG, "log level for '%s' set to %s until restart (web)", tag, names[level]);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

// POST /api/countdown/replay (uid) -> let this band play the countdown again today.
// Change-detection poll. Deliberately tiny: this is the one endpoint that runs
// every couple of seconds, so it answers "has anything happened?" in ~40 bytes
// and the page only re-fetches the 500-odd byte band list when the sequence
// moves. Hand-built rather than cJSON - allocating an object per poll to emit
// three fields is more work than the answer.
//
// `busy` lets the page stay out of the way while a moment is playing. The HTTP
// task runs at priority 5 against the animation loop's 1, so a poll preempts a
// show; a few hundred bytes won't be visible, but there's no reason to find out
// during the one second someone is watching the lights.
static esp_err_t api_scan(httpd_req_t *req)
{
    char last[UID_HEX_MAX];
    if (!bands_last_scan(last, sizeof(last))) last[0] = '\0';

    // `help` rides the poll the page already makes rather than getting its own
    // endpoint: the notice has to appear on a page that's already open, and a
    // second poll would double the traffic to say "still nothing" almost every
    // time. It is plain text the page renders - deliberately not a URL for the
    // page to follow, because it describes a condition rather than an action.
    // The clock rides the same poll, for the same reason. `clock` is the SOURCE
    // - "set from a phone" and "synced" are different confidences and the owner
    // should be able to see which one they have, rather than a time that looks
    // equally authoritative either way.
    char when[40] = "";
    struct tm lt;
    if (ntp_localtime(&lt)) strftime(when, sizeof(when), "%a %d %b, %H:%M", &lt);

    device_config_t ccfg;
    appcfg_load(&ccfg);
    const char *csrc = !when[0]                             ? ""
                     : ccfg.clock_src == CLOCK_SRC_NTP      ? "synced"
                     : ccfg.clock_src == CLOCK_SRC_BROWSER  ? "set from a phone"
                     : ccfg.clock_src == CLOCK_SRC_ESTIMATE ? "estimated - open this page to correct it"
                                                            : "";

    // Sized for every reason being live at once. needhelp_text() joins them,
    // and a truncated body is not a shorter message - it is invalid JSON, so
    // the page's poll throws and the banner never appears at all.
    // A dev date rides the poll too: the page has to say DEV DATE the moment
    // one is set from somewhere else, not after a reload.
    char devd[11];
    ntp_dev_date_get(devd, sizeof(devd), NULL);

    char body[740];
    int n = snprintf(body, sizeof(body),
                     "{\"n\":%u,\"uid\":\"%s\",\"busy\":%s,\"help\":\"%s\","
                     "\"time\":\"%s\",\"clock\":\"%s\",\"dev\":\"%s\"}",
                     (unsigned)bands_scan_seq(), last,
                     app_moment_busy() ? "true" : "false",
                     needhelp_active() ? needhelp_text() : "",
                     when, csrc, devd);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, n);
}

// GET /api/wifi-report -> the Wi-Fi failure report, as plain text.
//
// Text/plain and not JSON, because its destination is an email. What the page
// copies to the clipboard is byte-for-byte what this returns; a JSON wrapper
// would only mean the page had to unwrap it and re-render it, with two more
// places for the report to arrive mangled.
static esp_err_t api_wifi_report(httpd_req_t *req)
{
    char *body = malloc(6144);
    if (!body) return ESP_FAIL;
    int n = netdiag_report(body, 6144);

    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t rc = httpd_resp_send(req, body, n);
    free(body);
    return rc;
}

static esp_err_t api_cd_replay(httpd_req_t *req)
{
    char body[128];
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;
    char uidhex[24];
    uint8_t u[UID_LEN_MAX], ulen = 0;
    if (!form_get(body, "uid", uidhex, sizeof(uidhex)) || !hex_to_uid(uidhex, u, &ulen)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad uid");
        return ESP_OK;
    }
    char canon[UID_HEX_MAX]; uid_hex(u, ulen, canon, sizeof(canon));
    countdown_reset_today(canon);
    ESP_LOGI(TAG, "countdown reset-today: %s", canon);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

// ===========================================================================
// Occasions and feeds, over HTTP.
//
// Both were console-only on a device that is otherwise administered through a
// web page - and, more to the point, on a device that is going to be given
// away. The gift has no serial port and will never be on this LAN again, so
// "we can add their anniversary later" has been quietly assuming a management
// channel that did not exist. This is the near half of it: the household can
// edit its own calendar, and can subscribe to the feed that will carry the far
// half.
//
// NOTHING HERE IS AUTHENTICATED, and that is not an oversight in this block -
// it is the standing position of this whole server (see /api/time above), which
// treats "you are already on the household's Wi-Fi" as the credential. These
// routes inherit that exposure, and two of them are destructive:
// /api/occasion/delete drops a countdown, and /api/feed/delete drops a
// subscription AND every occasion it published. No handler in this file checks
// Content-Type either, so all of them are reachable from a cross-origin form
// POST on any page somebody in the house happens to open.
//
// The cheap barrier that WOULD work is worth naming rather than half-applying.
// A browser form can only send urlencoded, multipart or text/plain, so a route
// insisting on application/json could not be posted to cross-origin without a
// preflight this device would fail. It is not taken here: applying it to these
// two routes while /api/band/delete, /api/person/delete and /api/import stay
// open would buy the appearance of a boundary rather than a boundary, and it
// would mean these routes alone did not speak the form encoding every other
// route and the page's own post() helper use. If it is ever wanted it belongs
// on all of them at once, as one decision, with the page changed to match.
//
// What IS taken is the consistency the destructive routes already offer: say
// what was destroyed. api_person_delete counts the references before it deletes
// and reports them back; /api/feed/delete reports the occasions it dropped, and
// GET /api/feeds carries the same count BEFORE the button is pressed, so a page
// can warn instead of apologise.
// ===========================================================================

// One spelling of "yes" for every boolean field below. A checkbox posts "on", a
// script posts "1", a hand-written curl posts "true", and none of them is
// wrong; what would be wrong is three handlers disagreeing about which.
static bool form_yes(const char *v)
{
    return v && (strcmp(v, "1")    == 0 || strcmp(v, "true") == 0 ||
                 strcmp(v, "on")   == 0 || strcmp(v, "yes")  == 0);
}

// A form field that means one bit of a flags byte. ABSENT LEAVES THE BIT AS IT
// WAS, like every other field in this file - and for one of these it is
// load-bearing rather than merely tidy. OCC_F_USER_OFF is "the owner turned
// this off and it stays off"; a POST that set a label and cleared that bit by
// omission would be the exact failure the flag exists to prevent, arriving
// through the page instead of through a sync.
static void form_flag(const char *body, const char *key, uint8_t *flags, uint8_t bit)
{
    char v[8];
    if (!form_get(body, key, v, sizeof(v))) return;
    if (form_yes(v)) *flags |= bit;
    else             *flags &= (uint8_t)~bit;
}

// A numeric form field, clamped rather than refused. Same reasoning the import
// gives for its clamps: a lead time of 90000 does not fail loudly, it produces
// a device that behaves oddly with no hint why, and a value pinned at the
// boundary is something somebody can see and correct.
static bool form_num(const char *body, const char *key, int *out, int lo, int hi)
{
    char v[12];
    if (!form_get(body, key, v, sizeof(v))) return false;
    int n = atoi(v);
    if (n < lo) n = lo;
    if (n > hi) n = hi;
    *out = n;
    return true;
}

static const char *occ_phase_name(occ_phase_t p)
{
    switch (p) {
        case OCC_DORMANT: return "dormant";
        case OCC_LEADUP:  return "leadup";
        case OCC_DURING:  return "during";
        case OCC_TAIL:    return "tail";
        default:          return "done";
    }
}

// The flags byte as named booleans. Names and not the number, for the reason
// kind_name() gives at the band API: a number in JSON is a value somebody has
// to look up. OCC_F_USER_OFF in particular is a switch a person is going to be
// shown on a page, and "the owner turned this off" is not a thing to spell as 8.
static void occ_flags_json(cJSON *j, uint8_t flags)
{
    cJSON_AddBoolToObject(j, "enabled",     (flags & OCC_F_ENABLED)     != 0);
    cJSON_AddBoolToObject(j, "annual",      (flags & OCC_F_ANNUAL)      != 0);
    cJSON_AddBoolToObject(j, "managed",     (flags & OCC_F_MANAGED)     != 0);
    cJSON_AddBoolToObject(j, "user_off",    (flags & OCC_F_USER_OFF)    != 0);
    cJSON_AddBoolToObject(j, "owners_only", (flags & OCC_F_OWNERS_ONLY) != 0);
    // Named "voice_pinned" and not "no_season": the page asks "keep this
    // occasion's own voice?", which is the question a household is answering.
    cJSON_AddBoolToObject(j, "voice_pinned", (flags & OCC_F_VOICE_PINNED) != 0);
}

// One slot, as the API serves it: what is stored, plus what is derived, plus
// which of the two calendars it came out of.
//
// `table` is spelled out rather than left to be worked out from the number. The
// split between the owner's own occasions and a subscription is the single most
// important thing about this list - it decides whether a record can be deleted,
// whether its date is going to be rewritten under you, and which switch turns
// it off - and a page that had to know OCC_USER_MAX to tell them apart would
// get it wrong the first time that constant moved. It has moved once already.
//
// From an occ_view_t: the record and everything derived from it, worked out
// once. The list gets its views from occ_each() (one pass over the calendar);
// the single-slot GET builds one from the per-slot functions below.
static void occ_view_json(cJSON *j, int slot, const occ_view_t *v)
{
    const occasion_t *o = &v->o;
    cJSON_AddNumberToObject(j, "slot", slot);
    cJSON_AddStringToObject(j, "table",
                            (slot == OCC_TRIP)      ? "trip" :
                            (slot < OCC_USER_MAX)   ? "user" : "sub");
    occ_fields_json(j, o);
    cJSON_AddNumberToObject(j, "feed_prio", o->feed_prio);
    occ_flags_json(j, o->flags);

    // Which audio set actually speaks it - `theme` when it has one, else its
    // own id. Through occ_theme() and never re-derived here: "empty means id"
    // is exactly the kind of default that otherwise gets implemented three
    // times and disagreed about twice.
    cJSON_AddStringToObject(j, "speaks_in", occ_theme(o));

    // The calendar-linked cue packs this occasion names, in the feed's order
    // (earlier wins). Always present; only a subscription slot can carry any.
    const char *cues = v->cues;
    // The stored value carries the cue window in front of the slugs, so it is
    // split here rather than handed to a page that would render "0,0|horns".
    int cue_lead, cue_trail;
    const char *cue_slugs = cuepack_split(cues, &cue_lead, &cue_trail);
    slugs_json(cJSON_AddArrayToObject(j, "cues"), cue_slugs, true);
    // Sent only when there are packs to which it applies. A window with no
    // packs is not a fact about this occasion, it is a leftover. ALL means a
    // record written before cue windows existed; reported as the whole window
    // rather than as a number, because that is what it means.
    if (cue_slugs[0]) {
        if (cue_lead == CUEPACK_WINDOW_ALL) {
            cJSON_AddStringToObject(j, "cue_window", "whole");
        } else {
            cJSON_AddNumberToObject(j, "cue_lead_days",  cue_lead);
            cJSON_AddNumberToObject(j, "cue_trail_days", cue_trail);
        }
    }

    // Slot 0 is the trip, and it is not a record - it is synthesised from
    // appcfg on every read, so there is one writer for it and this is not it.
    cJSON_AddBoolToObject(j, "editable", slot != OCC_TRIP);

    occ_phase_t ph = v->phase;
    cJSON_AddStringToObject(j, "phase", occ_phase_name(ph));
    cJSON_AddBoolToObject(j, "in_window", v->in_window);
    if (ph == OCC_DURING) cJSON_AddNumberToObject(j, "day_of", v->day_of);

    // Omitted rather than sent as INT_MIN when the clock is not set or the slot
    // cannot answer. A page can then say "the reader does not know the date"
    // instead of rendering -2147483648 days.
    if (v->days != INT_MIN) cJSON_AddNumberToObject(j, "days", v->days);

    // Is today one of this occasion's special days, and has anybody heard it?
    // "owed" is what the ring is sparkling for; "heard" is the same day after
    // somebody tapped. ABSENT means there is nothing special about today,
    // which is the ordinary case and the one a page should say nothing about.
    //
    // Read from the last sweep rather than worked out here - countdown.c says
    // why at length, and the short of it is that working it out means borrowing
    // the table the tap path reads, which the web server's task may not do.
    int spk = countdown_special_state(slot);
    if (spk) cJSON_AddStringToObject(j, "sparkle", spk == 1 ? "owed" : "heard");

    // A subscription record whose id the owner's own table already holds is
    // SHADOWED: it keeps its slot and it never speaks. Reported rather than
    // hidden, for the reason occ_raw_sub() is documented with - a listing that
    // dropped it would make the collision impossible to explain, and the page
    // is the only place anybody would ever see the explanation.
    if (slot >= OCC_USER_MAX) cJSON_AddBoolToObject(j, "shadowed", v->shadowed);
}

// One slot on its own, through the per-slot functions. Cheap enough for one.
static void occ_slot_json(cJSON *j, int slot, const occasion_t *o)
{
    occ_view_t *v = calloc(1, sizeof(*v));
    if (!v) return;
    v->o = *o;
    occasion_t eff;
    v->shadowed  = (slot >= OCC_USER_MAX) && !occ_effective_get(slot, &eff);
    v->days      = occ_days_remaining(slot);
    v->phase     = occ_phase(slot);
    v->in_window = occ_in_window(slot);
    v->day_of    = occ_day_of(slot);
    if (slot >= OCC_USER_MAX) occ_cues_get(slot, v->cues, sizeof(v->cues));
    occ_view_json(j, slot, v);
    free(v);
}

static void occ_list_add(int slot, const occ_view_t *v, void *ctx)
{
    cJSON *j = cJSON_CreateObject();
    occ_view_json(j, slot, v);
    cJSON_AddItemToArray((cJSON *)ctx, j);
}

// GET /api/occasions -> { occasions:[...], user_max, slot_max, active, ... }
static esp_err_t api_occasions_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr  = cJSON_AddArrayToObject(root, "occasions");

    // The FULL slot space, read RAW. Anything enumerating this table wants
    // occ_raw_any() and not occ_effective_get() - occasions.h says so where the
    // two are declared - because a shadowed record is still a record, and an
    // editor that could not see it could not un-shadow it either.
    //
    // Slot 0 is included, flagged, and not editable here. Leaving it out of the
    // one list called "occasions" is how the console's listing ended up being
    // the only place the household's whole calendar ever appeared at once.
    //
    // One pass (occ_each), which also answers `active` below. Asking the
    // per-slot functions about every slot read the calendar thousands of times
    // and took over a second on the bench.
    int active = occ_each(occ_list_add, arr);

    // The device's "today" (a dev date moves it), so the Occasions page can
    // draw from this one answer. It used to wait on GET /api/time for this one
    // string - and /api/time builds a full spoken preview, ~3 s on the bench,
    // which is why the list appeared seconds after the page.
    {
        struct tm t;
        char d[16];
        if (ntp_localtime(&t)) { strftime(d, sizeof(d), "%Y-%m-%d", &t); cJSON_AddStringToObject(root, "today", d); }
        else cJSON_AddNullToObject(root, "today");
    }
    slugs_json(cJSON_AddArrayToObject(root, "cue_packs_live"), sounds_occasion_packs(), false);
    cJSON_AddNumberToObject(root, "user_max",  OCC_USER_MAX);
    cJSON_AddNumberToObject(root, "slot_max",  OCC_SLOT_MAX);
    cJSON_AddNumberToObject(root, "trip_slot", OCC_TRIP);
    // How many owners one occasion may hold, for the same reason `user_max` is
    // here: a page that knew the number would go on offering a fifth name after
    // the constant moved, and the only sign would be a save that came back one
    // name shorter than it went out. occ_owners_set() caps silently by design -
    // so the number has to travel if anything upstream is to stop before it.
    cJSON_AddNumberToObject(root, "owners_max", OCC_OWNERS_MAX);
    // So a page can label feed 255's records as birthdays this device derives,
    // rather than as a feed nobody can find in the feed list.
    cJSON_AddNumberToObject(root, "people_feed", FEED_PEOPLE);
    // Which one would speak right now. Derived on this call like everything
    // else about phase; -1 ("nothing is in window") is a normal answer.
    cJSON_AddNumberToObject(root, "active", active);
    return send_json(req, root);
}

// GET /api/occasion?slot=N -> one slot, same shape as a row of the list above.
static esp_err_t api_occasion_get(httpd_req_t *req)
{
    char query[64] = "", val[12] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "slot", val, sizeof(val)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no slot"); return ESP_OK;
    }

    int slot = atoi(val);
    occasion_t o;
    if (slot < 0 || slot >= OCC_SLOT_MAX || !occ_raw_any(slot, &o)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "nothing in that slot");
        return ESP_OK;
    }

    cJSON *root = cJSON_CreateObject();
    occ_slot_json(root, slot, &o);
    return send_json(req, root);
}

// POST /api/occasion  (slot, and any of id/label/icon/date/lead_days/
// trail_days/span_days/theme/owner/owners/group/enabled/user_off/owners_only)
static esp_err_t api_occasion_post(httpd_req_t *req)
{
    // 768 and not 512, because read_body() TRUNCATES rather than refusing: it
    // clamps to the buffer, reads that much and returns happily, so an
    // over-long body loses whatever fields were at the end of it and answers
    // 200. `owners` is up to four slugs and three commas, and a comma is three
    // bytes once urlencoded - the full form with a 31-character label already
    // came within a few dozen bytes of 512 before this field existed. The cost
    // of the headroom is a quarter of a kilobyte of stack in the httpd task;
    // the cost of not having it is a save that appears to work and silently
    // drops whose the occasion is.
    char body[768];
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    char val[16];
    if (!form_get(body, "slot", val, sizeof(val))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no slot"); return ESP_OK;
    }
    int slot = atoi(val);

    if (slot == OCC_TRIP) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
            "slot 0 is the trip - it is a device setting, not a record: POST /save");
        return ESP_OK;
    }
    if (slot < 1 || slot >= OCC_SLOT_MAX) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "slot out of range");
        return ESP_OK;
    }

    occasion_t o;
    if (!occ_raw_any(slot, &o)) {
        // Creating, and only in the owner's own range. A subscription slot is
        // chosen by occ_sub_set() from (feed_num, id) and is never passed in -
        // occ_sub_slot() explains why at length, and it is not really about
        // slots: a caller free to choose one is a caller free to choose a
        // DIFFERENT one next time, which moves every band's "already spoken
        // today" mark with it. There is also nothing to refresh a hand-made
        // subscription record and nothing to remove it, so it would outlive
        // the feed it claims to have come from.
        if (slot >= OCC_USER_MAX) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                "that subscription slot is empty - subscribed occasions are "
                "placed by their feed, never by slot number");
            return ESP_OK;
        }
        memset(&o, 0, sizeof(o));
        o.flags = OCC_F_ENABLED;      // you are adding it on purpose; it is on
    }

    // From here every field is ABSENT MEANS LEAVE IT ALONE, empty means clear.
    // The rule api_band_post arrived at the hard way, and it matters more here:
    // this device is driven by a script far more often than by the page, and
    // one of the fields below is the switch whose whole job is to survive
    // things it did not ask for.
    //
    // Each reads into a buffer its own size, so an over-long value is cut where
    // it is read rather than by a copy afterwards.
    char id[OCC_ID_LEN];
    if (form_get(body, "id", id, sizeof(id))) {
        // A subscribed record's id is its ADDRESS: the slot is derived from
        // (feed_num, id), so renaming one would write it into a different slot
        // and leave the original behind - two countdowns to the same thing,
        // with the band marks attached to whichever was there first.
        if (slot >= OCC_USER_MAX && strcmp(id, o.id) != 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                "a subscribed occasion's id is how its feed addresses it and "
                "cannot be changed here - set a label or a theme instead");
            return ESP_OK;
        }
        snprintf(o.id, sizeof(o.id), "%s", id);
    }

    char label[OCC_LABEL_LEN];
    if (form_get(body, "label", label, sizeof(label))) {
        bands_sanitize_name(label);
        snprintf(o.label, sizeof(o.label), "%s", label);
    }

    // Read into a buffer bigger than the stored icon, because the CODEPOINT
    // form is longer than what it encodes to: "U+1F468+200D+1F373" is 19 bytes
    // and becomes 11. occ_icon_parse() takes either that or literal UTF-8 (the
    // page sends literal) and never cuts a sequence in half.
    char icon[48];
    if (form_get(body, "icon", icon, sizeof(icon)))
        occ_icon_parse(o.icon, sizeof(o.icon), strcmp(icon, "-") == 0 ? "" : icon);

    // THE DATE AND "IS IT ANNUAL" ARE ONE FIELD, because they are one fact.
    // "12-25" recurs every year, "2027-01-19" happens once. A separate annual
    // checkbox could disagree with the date it applies to - year 0 and not
    // annual is a record counting down to the year nobody - and the console's
    // `occasion set` already spells it exactly this way.
    char date[16];
    if (form_get(body, "date", date, sizeof(date))) {
        unsigned y = 0, m = 0, d = 0;
        if (sscanf(date, "%u-%u-%u", &y, &m, &d) == 3) {
            o.year   = (uint16_t)y;
            o.flags &= (uint8_t)~OCC_F_ANNUAL;
        } else if (sscanf(date, "%u-%u", &m, &d) == 2) {
            o.year   = 0;                       // annual: the year is ignored
            o.flags |= OCC_F_ANNUAL;
        } else {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "date must be MM-DD (yearly) or YYYY-MM-DD (once)");
            return ESP_OK;
        }
        if (m < 1 || m > 12 || d < 1 || d > 31) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "that is not a date");
            return ESP_OK;
        }
        o.month = (uint8_t)m;
        o.day   = (uint8_t)d;
    }

    int n = 0;
    if (form_num(body, "lead_days",  &n, 0, 3650)) o.lead_days  = (uint16_t)n;
    if (form_num(body, "trail_days", &n, 0, 3650)) o.trail_days = (uint16_t)n;
    // Stored as days AFTER the first, so 0 is a one-day occasion - the value
    // every record written before the field existed already had. The name is
    // the struct's name on purpose: renaming it to "how many days" for the wire
    // would put a +1 in two places and eventually in only one of them.
    if (form_num(body, "span_days",  &n, 0, 3650)) o.span_days  = (uint16_t)n;

    char theme[THEME_ID_LEN];
    if (form_get(body, "theme", theme, sizeof(theme)))
        snprintf(o.theme, sizeof(o.theme), "%s", strcmp(theme, "-") == 0 ? "" : theme);

    // WHOSE IT IS, IN ORDER. ONE COMMA-SEPARATED FIELD, not a repeated one, and
    // the reason is sixty lines from the top of this file: form_get() finds the
    // FIRST `key=` and stops at the next '&', so `owners=joe&owners=sam`
    // would arrive here as "joe" with the rest dropped and no error - the
    // silent half-save this whole handler is written to avoid. Making it work
    // would mean a second body shape that only this one route in the server
    // speaks, and every other caller of form_get() would be one refactor away
    // from meeting it.
    //
    // The file already has the precedent, and it is the same kind of field: a
    // person's `aliases` is "Joe,Joseph" in exactly this spelling. So is the
    // stored `owners`. So is `occasion owners` at the console. One spelling of
    // a list on the wire, in NVS and at the prompt, and no separator to get
    // wrong on the way between them.
    //
    // Through occ_owners_set() and never into the fields: it trims, drops
    // empties and duplicates, caps at OCC_OWNERS_MAX and - the part that
    // matters - keeps `owner` equal to the first entry. A handler that wrote
    // `owners` itself would store a record this build reads correctly and the
    // previous one reads as nobody's.
    //
    // `owner` is still accepted and still means a single owner. It applies ONLY
    // when `owners` is absent, because `owners` is the ordered truth and
    // `owner` is its first entry: a script that sent both and got `owner` last
    // would have its anniversary quietly cut back to one person. "-" as well as
    // empty means nobody in both, because the card route next door spells it
    // that way for the very same kind of field, and a script driving both
    // should not have to remember which one wanted which.
    char owners[OCC_OWNERS_LEN];
    char owner[PERSON_ID_LEN];
    if (form_get(body, "owners", owners, sizeof(owners)))
        occ_owners_set(&o, strcmp(owners, "-") == 0 ? "" : owners);
    else if (form_get(body, "owner", owner, sizeof(owner)))
        occ_owners_set(&o, strcmp(owner, "-") == 0 ? "" : owner);

    // What to call them INSTEAD of conjoining. Its own field rather than an
    // entry in the list above, because it is not a person: two owners splice
    // ("Joe and Sam's"), three or more cannot be, and those either name
    // the group or get the neutral line.
    //
    // NOT CHECKED AGAINST WHAT THIS DEVICE CAN ACTUALLY SAY, on purpose. A
    // group name is an ordinary name - same directory, same two forms - so the
    // capability rule already covers it unchanged: one with no `-poss` recorded
    // simply is not used and the line finishes without it. Nothing breaks, and
    // nothing is stored wrong. Refusing the choice here would make the device
    // argue with a household about a decision they have already made, for a
    // reason that is about the catalogue rather than about them; typing "the
    // gang" IS how somebody discovers they want it. The page says plainly that
    // the line will leave it out until a recording exists, which is the honest
    // half of this and the only half that belongs in an interface.
    char group[PERSON_ID_LEN];
    if (form_get(body, "group", group, sizeof(group)))
        snprintf(o.group, sizeof(o.group), "%s", strcmp(group, "-") == 0 ? "" : group);

    form_flag(body, "enabled",     &o.flags, OCC_F_ENABLED);
    form_flag(body, "user_off",    &o.flags, OCC_F_USER_OFF);
    form_flag(body, "owners_only", &o.flags, OCC_F_OWNERS_ONLY);
    form_flag(body, "voice_pinned", &o.flags, OCC_F_VOICE_PINNED);
    // OCC_F_MANAGED is not settable from here, and OCC_F_ANNUAL is set by the
    // date above. `managed` means "a sync owns this record and may replace or
    // delete it": a household able to tick that on an occasion they typed in
    // would be granting a future feed permission to overwrite their own work,
    // through a checkbox whose consequence arrives weeks later with nothing to
    // connect the two. The sync sets it on what the sync wrote. Nothing else.

    if (!o.id[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "an occasion needs an id - it names its audio set");
        return ESP_OK;
    }
    if (o.month < 1 || o.month > 12 || o.day < 1 || o.day > 31) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "an occasion needs a date: MM-DD or YYYY-MM-DD");
        return ESP_OK;
    }

    // THE SLOT CHOOSES THE WRITER, and this one line is most of why this
    // handler exists rather than a second copy of the console's.
    //
    // `occasion span` and `occasion owner` read with occ_get(), which stops at
    // OCC_MAX - so on any subscription slot, including every birthday this
    // device generates, they reported "no occasion in slot N" and changed
    // nothing. (Both are fixed now, through occ_save_any() in cli.c, and this
    // line is what they were fixed to.) Getting it wrong here would mean the
    // page could not turn off the one class of occasion the page exists to
    // turn off.
    bool ok = (slot < OCC_USER_MAX) ? occ_set(slot, &o) : occ_sub_set(&o);
    if (!ok) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not save");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "occasion slot %d saved: %s (%s)%s", slot, o.label, o.id,
             (o.flags & OCC_F_USER_OFF) ? " [owner turned it off]" : "");

    // THE CUE PACKS ARE NOT WRITTEN HERE, AND THAT IS NOT AN OMISSION.
    //
    // A subscription occasion's cue packs are a side record in NVS namespace
    // "occq", keyed by SLOT (occasions.h). Nothing above touches it, and the
    // reason it survives this save is worth stating where somebody reading the
    // line above will look for it: occ_sub_set() addresses the record by
    // (feed_num, id), both of which are read-modify-written from what is
    // already stored - `id` is refused outright when it differs and `feed_num`
    // has no form field at all - so the write lands in the SAME slot it was
    // read from, and the packs keyed to that slot are still the right packs.
    // test/host/tests/test_occslot.c holds that to be true, including with a
    // freed slot sitting in front of the record being edited, which is the one
    // shape that could move it.
    //
    // The page cannot SET them either, and that half is a decision rather than
    // a gap: naming a cue pack is a publisher's act, the sync rewrites the
    // record on every refresh, and a household's typed-in pack would be gone
    // within six hours with nothing to say why.
    //
    // What DOES have to happen is this: every field above that the cue window
    // is measured against - the date, the span, the lead, and both switches -
    // has just possibly moved. sounds.c re-derives the open packs from those,
    // so without this an edit is correct in NVS, correct in the reply below,
    // and up to a minute stale in what the device actually plays. The dev date
    // and the trip date already mark it for exactly this reason.
    sounds_occasions_mark_dirty();

    // Read back rather than echoing what we assembled, so the reply is what is
    // actually stored - including the fields occ_set() clamped or refused.
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    occasion_t after;
    if (occ_raw_any(slot, &after)) occ_slot_json(root, slot, &after);
    return send_json(req, root);
}

// POST /api/occasion/delete  (slot)
static esp_err_t api_occasion_delete(httpd_req_t *req)
{
    char body[64];
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    char val[16];
    if (!form_get(body, "slot", val, sizeof(val))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no slot"); return ESP_OK;
    }
    int slot = atoi(val);

    if (slot == OCC_TRIP) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
            "slot 0 is the trip - untick 'no trip planned' instead");
        return ESP_OK;
    }
    if (slot < 1 || slot >= OCC_SLOT_MAX) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "slot out of range");
        return ESP_OK;
    }

    occasion_t o;
    if (!occ_raw_any(slot, &o)) {
        // Already empty is the state that was asked for. A page that deleted
        // twice, or a script re-running, gets what it wanted rather than an
        // error about a record that is already gone.
        cJSON *root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddBoolToObject(root, "cleared", false);
        return send_json(req, root);
    }

    if (slot >= OCC_USER_MAX) {
        // REFUSED, and the refusal is the feature.
        //
        // A subscription record does not belong to this page. Its feed's next
        // refresh puts it back, and a generated birthday comes back the next
        // time that person is saved (person.c:107-148). A delete button that
        // silently un-deletes itself is worse than no delete button - and it is
        // precisely what OCC_F_USER_OFF is for: turn a pushed event off and
        // have it stay off. Say that, rather than performing a deletion
        // something else is going to undo without telling anybody.
        //
        // The two things that DO remove one are removals of its SOURCE:
        // /api/feed/delete for a feed's occasions, removing the person for a
        // birthday. Both are deliberate acts about where the record came from.
        cJSON *root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", false);
        cJSON_AddStringToObject(root, "reason", "subscribed");
        cJSON_AddNumberToObject(root, "feed_num", o.feed_num);
        cJSON_AddStringToObject(root, "detail",
            (o.feed_num == FEED_PEOPLE)
            ? "this birthday is generated from a person on this device - switch "
              "it off with user_off, or remove the person"
            : "this occasion belongs to a feed - switch it off with user_off, "
              "or unsubscribe the feed to drop all of its occasions");
        return send_json(req, root);
    }

    bool ok = occ_clear(slot);
    ESP_LOGI(TAG, "occasion slot %d cleared: %s", slot, ok ? o.label : "FAILED");
    // A user occasion carries no cue packs, but it can still SHADOW a
    // subscribed one with the same id (occ_effective_get) - so deleting it
    // hands that feed's occasion back its voice, and its cue packs with it.
    if (ok) sounds_occasions_mark_dirty();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", ok);
    cJSON_AddBoolToObject(root, "cleared", ok);
    return send_json(req, root);
}

// --- feeds ------------------------------------------------------------------

// How many occasions this feed has actually placed. The same sweep `feeds list`
// does, and the number that matters twice: when a countdown appears from
// nowhere, and before an unsubscribe takes them all away.
static int feed_occasion_count(uint8_t num)
{
    int n = 0;
    for (int slot = OCC_USER_MAX; slot < OCC_SLOT_MAX; slot++) {
        occasion_t o;
        if (occ_raw_sub(slot, &o) && o.feed_num == num) n++;
    }
    return n;
}

static void feed_to_json(cJSON *j, const feed_t *f)
{
    cJSON_AddNumberToObject(j, "num",   f->num);
    cJSON_AddStringToObject(j, "id",    f->id);
    cJSON_AddStringToObject(j, "label", f->label);
    cJSON_AddStringToObject(j, "url",   f->url);
    cJSON_AddStringToObject(j, "publisher",     f->publisher);
    cJSON_AddStringToObject(j, "default_theme", f->default_theme);

    // Through feed_kind_name() and feed_may_manage(), never by comparing
    // `kind` here. feeds.h is explicit that every capability check goes through
    // that one function because a comparison written five times is a comparison
    // written wrong once - and the wrong one would hand a stranger's calendar
    // the right to write names into this household.
    cJSON_AddStringToObject(j, "kind",       feed_kind_name(f));
    cJSON_AddBoolToObject  (j, "may_manage", feed_may_manage(f));

    cJSON_AddBoolToObject  (j, "enabled",  f->enabled != 0);
    cJSON_AddNumberToObject(j, "priority", f->priority);

    // Check-ins (2.0.5): whether the publisher ASKS for them (its document
    // names an address - the address itself stays off the page, it is the
    // receiver's secret), what the household answered ("on", "off", or
    // "default" = never answered), and what that adds up to.
    cJSON_AddBoolToObject  (j, "asks_checkins", f->telemetry_url[0] != '\0');
    cJSON_AddStringToObject(j, "checkins",
        f->checkins == FEED_CHK_ON ? "on" : f->checkins == FEED_CHK_OFF ? "off" : "default");
    cJSON_AddBoolToObject  (j, "sends_checkins", feed_sends_checkins(f));

    // This device's own answers about the feed, not facts about it: when it
    // last looked, and which document it last managed to apply in full.
    cJSON_AddNumberToObject(j, "checked_at", f->checked_at);
    cJSON_AddStringToObject(j, "version",    f->version);

    // Carried on the LISTING and not only in the unsubscribe reply, because
    // that is what makes /api/feed/delete honest: feeds_unsubscribe() takes
    // every one of these with it, and a page that can only learn the number
    // afterwards can only apologise.
    cJSON_AddNumberToObject(j, "occasions", feed_occasion_count(f->num));
}

// GET /api/feeds -> { feeds:[...], max, next_num }
static esp_err_t api_feeds_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr  = cJSON_AddArrayToObject(root, "feeds");

    for (int i = 0; i < feeds_count(); i++) {
        feed_t f;
        if (!feeds_at(i, &f)) continue;
        cJSON *j = cJSON_CreateObject();
        feed_to_json(j, &f);
        cJSON_AddItemToArray(arr, j);
    }

    cJSON_AddNumberToObject(root, "max", FEED_MAX);
    // Monotonic and never reused, so a page can say which number a new
    // subscription will get - and why the one just removed is not coming back.
    cJSON_AddNumberToObject(root, "next_num", feeds_next_num());
    return send_json(req, root);
}

// POST /api/feed  (num to update | id to subscribe; url, kind, label,
//                  publisher, theme, priority, enabled)
static esp_err_t api_feed_post(httpd_req_t *req)
{
    // Sized by the URL, which is the only long field here - the rest are an id,
    // a label, a publisher and three short words. Kept to 512 like the band
    // route because feed_t is ~450 bytes and feeds_get() reads through a 768-
    // byte buffer of its own: this runs on the httpd task's 4 KB stack, and
    // that stack is not ours to blow (the same reason the import uses the heap).
    char body[512];
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    feed_t f;
    bool   updating = false;
    char   val[16];

    if (form_get(body, "num", val, sizeof(val))) {
        // Addressed by the DEVICE-LOCAL NUMBER, which is what every occasion
        // record actually carries - the same reason `feeds forget` takes one
        // rather than an id.
        int num = atoi(val);
        if (num < 1 || num > 255 || !feeds_get((uint8_t)num, &f)) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no feed with that number");
            return ESP_OK;
        }
        updating = true;
    } else {
        char id[FEED_ID_LEN];
        if (!form_get(body, "id", id, sizeof(id)) || !id[0]) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "give a num to change a feed, or an id to subscribe one");
            return ESP_OK;
        }
        // An id already subscribed is an UPDATE that keeps its number -
        // feeds_subscribe() does the keeping, and that is the whole reason
        // lookups key on the id. Read the record first so this handler's
        // absent-means-leave-alone holds on that path too: starting from a
        // zeroed struct, re-running the same setup step would have wiped the
        // label, the publisher and the priority.
        if (!feeds_by_id(id, &f)) {
            memset(&f, 0, sizeof(f));
            snprintf(f.id, sizeof(f.id), "%s", id);
            f.enabled = 1;               // you are subscribing it; it is on
        }
    }

    // THE HOUSEHOLD DECLARES THE KIND, AT SUBSCRIBE TIME. feeds.h calls that
    // the whole point of the split rather than a detail of it, so it is worth
    // saying what makes it structurally true rather than merely observed:
    // `kind` has exactly one source in this handler and it is this form field.
    // Nothing here reads a document, and nothing here may - a `visibility`
    // field inside a feed would be a feed asserting its own trust level, and
    // any public feed could then claim it and earn the right to write names
    // into the Household plane. A document is evidence, never authorisation.
    //
    // On a NEW subscription it is REQUIRED and has no default. The console
    // makes the same point with two verbs, `feeds add` and `feeds manage`,
    // because a positional argument somebody can forget is not a consent step -
    // and a missing form field is exactly that forgettable argument. Defaulting
    // it either way would be this code answering on the household's behalf:
    // default to manage and a stranger gets the keys; default to public and an
    // answer that was never given looks like one that was.
    //
    // On an UPDATE it is absent-means-leave-alone like everything else, so
    // editing a feed's label cannot quietly change what that feed may do.
    char kind[12];
    if (form_get(body, "kind", kind, sizeof(kind))) {
        if      (strcmp(kind, "manage") == 0) f.kind = FEED_KIND_MANAGE;
        else if (strcmp(kind, "public") == 0) f.kind = FEED_KIND_PUBLIC;
        else {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "kind must be 'public' or 'manage'");
            return ESP_OK;
        }
    } else if (!updating && f.num == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
            "kind is required to subscribe: 'public' offers occasions and "
            "recommends themes; 'manage' may also push people into this household");
        return ESP_OK;
    }

    char url[FEED_URL_LEN];
    if (form_get(body, "url", url, sizeof(url))) {
        // Refused rather than fixed up, exactly as the console refuses it. A
        // feed URL that is not http(s) is a typo or the wrong thing pasted, and
        // quietly prefixing a scheme would store a subscription that fails much
        // later, at fetch time, where nothing connects it to this moment.
        if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "url must start with https:// or http://");
            return ESP_OK;
        }
        snprintf(f.url, sizeof(f.url), "%s", url);
    }

    char label[FEED_LABEL_LEN];
    if (form_get(body, "label", label, sizeof(label))) {
        bands_sanitize_name(label);
        snprintf(f.label, sizeof(f.label), "%s", label);
    }

    char pub[FEED_PUB_LEN];
    if (form_get(body, "publisher", pub, sizeof(pub))) {
        bands_sanitize_name(pub);        // it is displayed as who is trusted
        snprintf(f.publisher, sizeof(f.publisher), "%s", pub);
    }

    char theme[THEME_ID_LEN];
    if (form_get(body, "theme", theme, sizeof(theme)))
        snprintf(f.default_theme, sizeof(f.default_theme), "%s",
                 strcmp(theme, "-") == 0 ? "" : theme);

    int n = 0;
    if (form_num(body, "priority", &n, 0, 255)) f.priority = (uint8_t)n;

    char en[8];
    if (form_get(body, "enabled", en, sizeof(en))) f.enabled = form_yes(en) ? 1 : 0;

    // The household's check-ins answer for this calendar (2.0.5). Absent means
    // leave alone, like every field here; "default" puts it back to never-
    // answered, which is the 2.0.4 rule (manage calendars only).
    bool chk_on = false;
    char chk[10];
    if (form_get(body, "checkins", chk, sizeof(chk))) {
        if      (strcmp(chk, "on") == 0)      { f.checkins = FEED_CHK_ON; chk_on = true; }
        else if (strcmp(chk, "off") == 0)       f.checkins = FEED_CHK_OFF;
        else if (strcmp(chk, "default") == 0)   f.checkins = FEED_CHK_UNSET;
        else {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "checkins must be 'on', 'off' or 'default'");
            return ESP_OK;
        }
    }

    // checked_at, etag, version and telemetry_url are never read from the body,
    // and their absence from this handler is the point rather than an omission.
    // feeds.c calls them THIS DEVICE's answers, not the caller's: they exist
    // only because a fetch happened, so a caller supplying one would be
    // asserting a fetch that did not. Both paths above started from the stored
    // record, so they survive an edit untouched with nothing here copying them.

    uint8_t num;
    if (updating) {
        if (!feeds_set(&f)) {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not save");
            return ESP_OK;
        }
        num = f.num;
    } else {
        num = feeds_subscribe(&f);
        if (!num) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "could not subscribe - the feed table is full, "
                                "or that id is unusable");
            return ESP_OK;
        }
    }

    // `f` IS what was stored - feeds_subscribe() writes a copy of it and only
    // sets the number - so the reply is read out of it rather than out of a
    // second feed_t re-read from NVS. That would have been another 450 bytes of
    // frame and a 768-byte read buffer under it, on a stack that has none to
    // spare, to learn something already in hand.
    f.num = num;
    ESP_LOGI(TAG, "feed %u ('%s') %s from the web page as %s", (unsigned)num,
             f.id, updating ? "updated" : "subscribed", feed_kind_name(&f));

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    feed_to_json(root, &f);
    // What was actually granted, in the words the console uses, so the answer
    // to "what did I just agree to" comes back with the thing agreed to rather
    // than living only in a header file.
    cJSON_AddStringToObject(root, "granted", feed_may_manage(&f)
        ? "may offer occasions, and may push people into this household"
        : "may offer occasions and recommend themes - nothing else");
    // Nothing is fetched by this route. Said out loud because a subscription
    // that has placed no occasions looks broken otherwise.
    cJSON_AddBoolToObject(root, "fetched", false);
    // Said yes just now: the next feeds check sends one rather than waiting a day.
    if (chk_on) feedsync_report_soon();
    return send_json(req, root);
}

// GET  /api/telemetry -> {on, disclosed, to:{num,label}|null, why, last:{at,code,num}}
// POST /api/telemetry  (on=1|0)
//
// The reader's own check-ins switch (2.0.5). Until now only the console could
// reach it, which on a reader without a cable meant nobody could. This decides
// WHETHER the reader reports; the calendar's own answer decides WHERE (see
// feed_sends_checkins). Off clears the counters, as the console's `telemetry
// off` always has - "off" means the numbers stop existing, not merely stop
// being sent.
static void telemetry_json(cJSON *root)
{
    cJSON_AddBoolToObject(root, "on", tlm_enabled());
    cJSON_AddBoolToObject(root, "disclosed", !tlm_needs_disclosure());

    char    url[FEED_URL_LEN];
    uint8_t num = 0;
    if (feedsync_telemetry_target(url, sizeof(url), &num)) {
        feed_t f;
        cJSON *to = cJSON_AddObjectToObject(root, "to");
        cJSON_AddNumberToObject(to, "num", num);
        cJSON_AddStringToObject(to, "label",
            feeds_get(num, &f) ? (f.label[0] ? f.label : f.id) : "");
        cJSON_AddStringToObject(root, "why", "");
    } else {
        cJSON_AddNullToObject(root, "to");
        cJSON_AddStringToObject(root, "why", !tlm_enabled() ? "off" : "nowhere");
    }

    uint32_t at = 0; int code = 0; uint8_t lnum = 0;
    feedsync_report_last(&at, &code, &lnum);
    cJSON *last = cJSON_AddObjectToObject(root, "last");
    cJSON_AddNumberToObject(last, "at",   at);
    cJSON_AddNumberToObject(last, "code", code);
    cJSON_AddNumberToObject(last, "num",  lnum);
}

static esp_err_t api_telemetry_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    telemetry_json(root);
    return send_json(req, root);
}

static esp_err_t api_telemetry_post(httpd_req_t *req)
{
    char body[32];
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;
    char val[8];
    if (!form_get(body, "on", val, sizeof(val))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "give on=1 or on=0");
        return ESP_OK;
    }
    bool on = form_yes(val);
    if (on != tlm_enabled()) {
        tlm_set_enabled(on);
        ESP_LOGI(TAG, "check-ins switched %s from the web page", on ? "on" : "off");
    }
    if (on) feedsync_report_soon();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    telemetry_json(root);
    return send_json(req, root);
}

// POST /api/feed/delete  (num) -> unsubscribe, AND drop its occasions.
// POST /api/feed/reset  (num) -> put this feed's occasions back to what the
// document says, undoing the household's switched-off / theme / name / emoji
// choices on them, and switch the feed back on. The page confirms first. It
// fetches before it changes anything, so an unreachable publisher leaves the
// device exactly as it was.
static esp_err_t api_feed_reset(httpd_req_t *req)
{
    char body[64];
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;
    char val[16];
    if (!form_get(body, "num", val, sizeof(val))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no num"); return ESP_OK;
    }
    int num = atoi(val);
    feed_t f;
    if (num < 1 || num > 254 || !feeds_get((uint8_t)num, &f)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no feed with that number");
        return ESP_OK;
    }
    // A network fetch from the web task: serialised with the pack sync and the
    // update check, which hold the same lock, rather than racing them for heap.
    cJSON *root = cJSON_CreateObject();
    if (!assets_heavy_lock(3000)) {
        cJSON_AddBoolToObject(root, "ok", false);
        cJSON_AddStringToObject(root, "why", "the device is busy syncing - try again in a minute");
        return send_json(req, root);
    }
    fsync_report_t rep;
    fsync_t r = feedsync_reset((uint8_t)num, &rep);
    assets_heavy_unlock();
    sounds_occasions_mark_dirty();          // cue windows may have opened or closed

    cJSON_AddBoolToObject(root, "ok", r == FSYNC_APPLIED);
    cJSON_AddStringToObject(root, "result", feedsync_result_name(r));
    if (rep.note[0]) cJSON_AddStringToObject(root, "why", rep.note);
    cJSON_AddNumberToObject(root, "occasions", rep.occ_new + rep.occ_kept);
    return send_json(req, root);
}

static esp_err_t api_feed_delete(httpd_req_t *req)
{
    char body[64];
    if (read_body(req, body, sizeof(body)) < 0) return ESP_FAIL;

    char val[16];
    if (!form_get(body, "num", val, sizeof(val))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no num"); return ESP_OK;
    }
    int num = atoi(val);

    feed_t f;
    if (num < 1 || num > 255 || !feeds_get((uint8_t)num, &f)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no feed with that number");
        return ESP_OK;
    }

    // feeds_unsubscribe() drops this feed's occasions too, and that is not
    // optional - feeds.h says an orphaned subscription record keeps its slot,
    // keeps shadowing whatever else wants that occasion id, and has no feed
    // left whose refresh could ever remove it. So the consequence is SURFACED
    // rather than hidden: the count comes back here, and the same count is on
    // every row of GET /api/feeds so a page can warn before anybody presses it.
    int dropped = feeds_unsubscribe((uint8_t)num);
    if (dropped < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no feed with that number");
        return ESP_OK;
    }
    ESP_LOGW(TAG, "feed %u ('%s') unsubscribed from the web page; %d occasion(s) dropped",
             (unsigned)num, f.id, dropped);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "id", f.id);
    cJSON_AddNumberToObject(root, "dropped", dropped);
    // The number it had is retired, never handed out again: every occasion
    // record from the old feed would otherwise start pointing at the new one.
    cJSON_AddNumberToObject(root, "next_num", feeds_next_num());
    return send_json(req, root);
}

// ===========================================================================
// DNS catch-all: answer every A query with the SoftAP address.
// ===========================================================================
static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) { ESP_LOGE(TAG, "DNS socket failed"); vTaskDelete(NULL); return; }

    struct sockaddr_in addr = {
        .sin_family      = AF_INET,
        .sin_port        = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "DNS bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "DNS catch-all up (all names -> " AP_IP_STR ")");

    uint8_t buf[512];
    while (s_dns_run) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen);
        if (n < (int)sizeof(uint16_t) * 6) continue;   // too small to be a query

        // Turn the query into an answer: set QR + fixed one-answer counts.
        buf[2] |= 0x80;          // QR = response
        buf[3] |= 0x80;          // RA
        buf[6] = 0; buf[7] = 1;  // ANCOUNT = 1
        buf[8] = 0; buf[9] = 0;  // NSCOUNT = 0
        buf[10] = 0; buf[11] = 0;// ARCOUNT = 0

        int len = n;             // append the answer after the original question
        uint8_t ans[] = {
            0xC0, 0x0C,          // name -> pointer to the question
            0x00, 0x01,          // type A
            0x00, 0x01,          // class IN
            0x00, 0x00, 0x00, 0x05, // TTL 5s (short: don't let clients cache us
                                    // as the resolver after they leave the AP)
            0x00, 0x04,          // RDLENGTH 4
            192, 168, 4, 1,      // RDATA = 192.168.4.1
        };
        if (len + (int)sizeof(ans) <= (int)sizeof(buf)) {
            memcpy(buf + len, ans, sizeof(ans));
            len += sizeof(ans);
            sendto(sock, buf, len, 0, (struct sockaddr *)&from, flen);
        }
    }
    close(sock);
    vTaskDelete(NULL);
}

// ===========================================================================
// ---------------------------------------------------------------------------
// THE WRITE GUARD - what stops a web page the household visits from
// reconfiguring their reader.
//
// This server has no authentication, deliberately (see the note at the config
// handler). That decision was about a PASSWORD: on a household gift a password
// is a support burden and a thing to lose, and it does not address the actual
// vector. The actual vector is that every write route here is reachable by a
// plain cross-site form POST. An attacker needs no secret - only the hostname,
// which is printed on the box.
//
// So `POST http://magic.local/api/person/delete` from an advert on any page
// anybody in that house opens used to work. Nothing on the wire distinguished
// it from the device's own page.
//
// Two checks, because they stop different attacks and either alone is porous:
//
//   ORIGIN  A cross-site POST carries `Origin: https://wherever`. The device's
//           own page carries its own origin, which by definition equals the
//           Host it just addressed. So "Origin, if present, must match Host"
//           separates them without the device needing to know its own URL.
//
//   HOST    Origin alone loses to DNS REBINDING: the attacker's page is served
//           from evil.com, evil.com's DNS then answers with this device's LAN
//           address, and the browser - which is not lying - sends
//           `Origin: http://evil.com` and `Host: evil.com`. They MATCH. The
//           origin check waves it through. Requiring Host to be a name this
//           device actually answers to is what closes it, and it is the half
//           people leave out.
//
// An ABSENT Origin is allowed. Non-browser clients (curl, the CLI, a script)
// send none, and they are not the threat - a program already running on the
// LAN with intent does not need a browser's help. `Origin: null`, which is what
// a sandboxed iframe sends, is refused: it is explicitly not same-origin.
//
// NOT relied on here, though it is real: a cross-origin form physically cannot
// set `Content-Type: application/json` without a preflight this server never
// answers. The JSON routes check it themselves; it is defence in depth, not the
// boundary.
//
// (`s_ap_mode` is the file-scope flag declared with the other portal state.)

// Everything up to ':' - a Host header may carry a port and an Origin always
// carries a scheme. Returns the length of the host portion.
static size_t authority_host_len(const char *s)
{
    size_t n = 0;
    while (s[n] && s[n] != ':' && s[n] != '/') n++;
    return n;
}

static bool ieq(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return false;
    }
    return true;
}

// A bare dotted-quad. Reaching us by address means the caller already knew it,
// which rebinding cannot arrange - rebinding hands the browser a NAME.
static bool host_is_ipv4(const char *h, size_t n)
{
    int digits = 0, dots = 0;
    for (size_t i = 0; i < n; i++) {
        if (h[i] == '.') { if (digits == 0) return false; dots++; digits = 0; }
        else if (h[i] >= '0' && h[i] <= '9') { if (++digits > 3) return false; }
        else return false;
    }
    return dots == 3 && digits > 0;
}

// Is this a name we actually answer to? Kept in step with wifi.c's mDNS
// registration - it publishes the hostname plus the two delegated names, and
// this list is those, which is why it cites them rather than restating them.
static bool host_is_ours(const char *h, size_t n)
{
    if (n == 0) return false;
    if (host_is_ipv4(h, n)) return true;
    if (n == 9 && ieq(h, "localhost", 9)) return true;

    // Trailing ".local" is optional in the comparison so that both
    // "magic2.local" and a bare "magic2" are accepted.
    size_t base = n;
    if (n > 6 && ieq(h + n - 6, ".local", 6)) base = n - 6;

    const char *hn = wifi_hostname();                 // may be "" before mDNS starts
    if (hn && hn[0] && strlen(hn) == base && ieq(h, hn, base)) return true;

    if (base == 10 && ieq(h, "magicmaker", 10)) return true;

    char idhost[32];
    snprintf(idhost, sizeof(idhost), "magicmaker-%s", wifi_device_id());
    if (strlen(idhost) == base && ieq(h, idhost, base)) return true;

    return false;
}

// The guard's parsing, as a table, run by `selftest`.
//
// Here rather than in a throwaway harness for the reason the UID cases are:
// this is string matching where an off-by-one does not crash, it silently
// ACCEPTS - and a guard that accepts is indistinguishable from no guard at all
// until somebody is looking for it. Shipping the cases means they re-run on
// every build, on the hardware, forever.
//
// The interesting cases are the confusable ones, and they are built from THIS
// device's own name so the test is meaningful whatever it is called: a name
// that merely contains ours must fail, at either end.
void portal_selftest(int *pass, int *total)
{
    const char *hn = wifi_hostname();
    if (!hn || !hn[0]) hn = "magicmaker";

    char mine[64], suffixed[128], prefixed[128], idhost[48];
    snprintf(mine,     sizeof(mine),     "%s.local", hn);
    snprintf(suffixed, sizeof(suffixed), "%s.local.evil.com", hn);   // ours, then theirs
    snprintf(prefixed, sizeof(prefixed), "evil.com.%s.local", hn);   // theirs, then ours
    snprintf(idhost,   sizeof(idhost),   "magicmaker-%s.local", wifi_device_id());

    struct { const char *host; bool want; } cases[] = {
        { mine,                    true  },
        { hn,                      true  },   // bare, no .local
        { idhost,                  true  },
        { "magicmaker.local",      true  },
        { "127.0.0.1",             true  },   // dotted quad
        { "192.168.4.1",           true  },   // the SoftAP address
        { "localhost",             true  },
        { suffixed,                false },   // <<< the rebinding shape
        { prefixed,                false },
        { "evil.com",              false },
        { "",                      false },
        { ".local",                false },
        { "1.2.3",                 false },   // not four octets
        { "1.2.3.4.5",             false },
        { "10.0.0.1.evil.com",     false },
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++, (*total)++) {
        const char *h = cases[i].host;
        bool got = host_is_ours(h, authority_host_len(h));
        bool ok  = (got == cases[i].want);
        printf("  host %-28s -> %-4s %s\n", h[0] ? h : "(empty)",
               got ? "ours" : "deny", ok ? "ok" : "FAIL");
        if (ok) (*pass)++;
    }

    // Port and path must not leak into the comparison - a Host of
    // "<ours>:8080" is us, and "evil.com/<ours>.local" is not.
    struct { const char *in; size_t want; } lens[] = {
        { "magic.local",        11 },
        { "magic.local:80",     11 },
        { "192.0.2.10:8787",    10 },
        { "evil.com/x",          8 },
    };
    for (unsigned i = 0; i < sizeof(lens) / sizeof(lens[0]); i++, (*total)++) {
        size_t got = authority_host_len(lens[i].in);
        bool ok = (got == lens[i].want);
        printf("  authority %-20s -> %2u   %s\n", lens[i].in, (unsigned)got,
               ok ? "ok" : "FAIL");
        if (ok) (*pass)++;
    }
}

static bool write_allowed(httpd_req_t *req, const char **why)
{
    // SETUP MODE IS EXEMPT, and this is a judgement rather than an oversight.
    // The SoftAP answers its own DNS for every name so that the captive page
    // opens by itself, so `Host` is whatever the phone's connectivity check
    // asked for and cannot be validated. The only client is somebody who just
    // joined a network named after the device, in their own house, holding the
    // card. Against that, breaking setup is the larger harm by a distance -
    // this is the one session the device will ever have.
    if (s_ap_mode) return true;

    char host[64] = {0};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
        *why = "no Host header";
        return false;
    }
    size_t hn = authority_host_len(host);
    if (!host_is_ours(host, hn)) {
        *why = "Host is not a name this device answers to";
        return false;
    }

    char origin[96] = {0};
    if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK)
        return true;                                  // no Origin: not a browser
    if (origin[0] == '\0') return true;

    const char *sep = strstr(origin, "://");
    if (!sep) { *why = "Origin is not an absolute URL"; return false; }   // incl. "null"

    const char *oh = sep + 3;
    size_t on = authority_host_len(oh);
    if (on != hn || !ieq(oh, host, hn)) {
        *why = "Origin does not match Host - cross-site write";
        return false;
    }
    return true;
}

// Every POST goes through here; see the REG macro, which installs it rather
// than trusting each handler to remember. The real handler rides in user_ctx,
// which nothing else in this file uses.
static esp_err_t guarded_post(httpd_req_t *req)
{
    const char *why = "refused";
    if (!write_allowed(req, &why)) {
        // Logged at WARN with the reason, because the first time this fires it
        // will be someone's own browser doing something reasonable and the log
        // is the only place that can say which check objected.
        char host[64] = {0}, origin[96] = {0};
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
        httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
        ESP_LOGW(TAG, "write refused on %s: %s (Host='%s' Origin='%s')",
                 req->uri, why, host, origin[0] ? origin : "-");
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"cross-site write refused\"}");
        return ESP_FAIL;
    }
    // Function pointer through void*. Not strictly conforming C, universally
    // fine on this ABI, and the alternative - a parallel lookup table - is a
    // second thing to keep in step with the first.
    return ((esp_err_t (*)(httpd_req_t *))req->user_ctx)(req);
}

void portal_start(bool ap_mode)
{
    s_ap_mode = ap_mode;

    // DNS catch-all + captive redirect are an AP concern only. On the home LAN
    // we're a plain config server that must not hijack other hostnames.
    if (ap_mode) {
        s_dns_run = true;
        xTaskCreate(dns_task, "dns", 3072, NULL, 5, &s_dns_task);
    }

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.lru_purge_enable = true;
    // Said out loud rather than inherited: the server holds max_open_sockets
    // + 3 of CONFIG_LWIP_MAX_SOCKETS (16). At the old 10 it held all of them,
    // so a feed fetch while a browser was connected had none. Seven clients
    // leaves six for outbound fetches and, later, a support connection.
    hc.max_open_sockets = 7;
    // Raised from the 4096 default when addresses joined the export, because
    // that path now nests four deep on this task's stack and the arithmetic
    // stopped being comfortable: api_export_get holds a device_config_t (~800
    // bytes), person_list adds a person_t, addr_export_json an address_t[8]
    // (448), addr_list an addr_set_t (452), and set_load a read buffer of 516 -
    // about 2.6 KB before NVS and cJSON add their own frames underneath.
    //
    // 2 KB of heap, once, against a stack overflow in the one handler whose
    // whole job is to hand back the only copy of the household's data. The
    // import took the other route out of the same problem and put its buffer on
    // the heap; this path cannot, because the sizes are other modules' structs.
    // 10240, up from 6144, for GET /api/time: its preview walks every occasion,
    // and the trip's record loads the whole device config (~1 KB) at the bottom
    // of that walk. At 6144 it overflowed - twice, in different places - which
    // is what an exhausted stack looks like. The handler logs its headroom.
    hc.stack_size = 10240;
    // Not headroom for long: this hit its ceiling the moment export/import
    // arrived, and httpd_register_uri_handler returns an error rather than
    // failing loudly - so the LAST handler registered simply wasn't there, and
    // the symptom was a 404 mid-upload that read like the device crashing.
    // Registration failures are checked below now, so a full table says so.
    // 21 registered here plus webota's. Raised from 24 when the three /api
    // person routes landed - which is exactly the case the comment above
    // describes, so it is worth saying that the check caught it rather than a
    // 404 on somebody's phone.
    //
    // Raised again to 34 for the occasion and feed routes: seven more here,
    // making 28 plus webota's 2. Headroom rather than exactly 30, because the
    // last two times this number was raised it was raised to exactly what fit.
    //
    // 40 for the four name-recording routes and GET /api/time: 35 here plus
    // webota's 2 is 37, and three spare, for the same reason.
    // 44: the storage browser's three routes made it exactly 40 (portal 36 +
    // webota 2... counted at registration, which logs any that do not fit),
    // and the last three raises all stopped at exactly what fit.
    hc.max_uri_handlers = 56;          // page/assets/config/api + webota (54 in use)
    if (ap_mode) hc.uri_match_fn = httpd_uri_match_wildcard;
    if (httpd_start(&s_httpd, &hc) != ESP_OK) {
        ESP_LOGE(TAG, "HTTP server failed to start");
        return;
    }

    // Register through this, never directly: a full handler table is reported
    // as a return value, and dropping it means the route just isn't there. That
    // fails as a 404 at the moment somebody uses the feature, nowhere near the
    // boot log that could have explained it.
    // It also installs the write guard on every POST, HERE rather than at the
    // top of each handler. Eighteen handlers each remembering to call a guard
    // is eighteen chances to forget, and the one that forgets is invisible -
    // it works perfectly, for everybody, including the attacker. Doing it at
    // registration means a route added to this block next year is guarded
    // because it is a POST, not because somebody remembered.
    #define REG(u) do { \
        if ((u)->method == HTTP_POST) { \
            (u)->user_ctx = (void *)(u)->handler; \
            (u)->handler  = guarded_post; \
        } \
        esp_err_t _r = httpd_register_uri_handler(s_httpd, (u)); \
        if (_r != ESP_OK) ESP_LOGE(TAG, "URI %s NOT registered (%s) - raise max_uri_handlers", \
                                   (u)->uri, esp_err_to_name(_r)); \
    } while (0)

    httpd_uri_t api_logg  = { .uri = "/api/log",              .method = HTTP_GET,  .handler = api_log_get };
    httpd_uri_t api_logp  = { .uri = "/api/log",              .method = HTTP_POST, .handler = api_log_post };
    httpd_uri_t api_exp   = { .uri = "/api/export",           .method = HTTP_GET,  .handler = api_export_get };
    httpd_uri_t api_time  = { .uri = "/api/time",             .method = HTTP_POST, .handler = api_time_post };
    httpd_uri_t api_timeg = { .uri = "/api/time",             .method = HTTP_GET,  .handler = api_time_get };
    httpd_uri_t api_imp   = { .uri = "/api/import",           .method = HTTP_POST, .handler = api_import_post };
    httpd_uri_t root    = { .uri = "/",            .method = HTTP_GET,  .handler = root_get };
    httpd_uri_t favicon = { .uri = "/favicon.ico", .method = HTTP_GET,  .handler = favicon_get };
    httpd_uri_t logo    = { .uri = "/logo.png",    .method = HTTP_GET,  .handler = logo_get };
    httpd_uri_t save    = { .uri = "/save",        .method = HTTP_POST, .handler = save_post };
    httpd_uri_t forget  = { .uri = "/forget",      .method = HTTP_POST, .handler = forget_post };
    httpd_uri_t factory = { .uri = "/factory",     .method = HTTP_POST, .handler = factory_post };
    httpd_uri_t api_bands = { .uri = "/api/bands",        .method = HTTP_GET,  .handler = api_bands_get };
    httpd_uri_t api_voice = { .uri = "/api/voice",        .method = HTTP_GET,  .handler = api_voice_get };
    httpd_uri_t api_voicep= { .uri = "/api/voice",        .method = HTTP_POST, .handler = api_voice_post };
    httpd_uri_t api_ppl   = { .uri = "/api/people",       .method = HTTP_GET,  .handler = api_people_get };
    httpd_uri_t api_pset  = { .uri = "/api/person",       .method = HTTP_POST, .handler = api_person_post };
    httpd_uri_t api_pdel  = { .uri = "/api/person/delete",.method = HTTP_POST, .handler = api_person_delete };
    httpd_uri_t api_save  = { .uri = "/api/band",         .method = HTTP_POST, .handler = api_band_post };
    httpd_uri_t api_del   = { .uri = "/api/band/delete",  .method = HTTP_POST, .handler = api_band_delete };
    httpd_uri_t api_play  = { .uri = "/api/band/play",    .method = HTTP_POST, .handler = api_band_play };
    httpd_uri_t api_prev  = { .uri = "/api/band/preview", .method = HTTP_GET,  .handler = api_band_preview };
    httpd_uri_t api_snd   = { .uri = "/api/sound",        .method = HTTP_POST, .handler = api_sound_post };
    httpd_uri_t api_snddel= { .uri = "/api/sound/delete", .method = HTTP_POST, .handler = api_sound_delete };
    httpd_uri_t api_rep   = { .uri = "/api/countdown/replay", .method = HTTP_POST, .handler = api_cd_replay };
    httpd_uri_t api_scan_ = { .uri = "/api/scan",             .method = HTTP_GET,  .handler = api_scan };
    httpd_uri_t api_wrep  = { .uri = "/api/wifi-report",      .method = HTTP_GET,  .handler = api_wifi_report };
    httpd_uri_t api_rbt   = { .uri = "/api/reboot",           .method = HTTP_POST, .handler = api_reboot };
    // Occasions and feeds. Plural GETs list, singular routes address one - the
    // same shape /api/bands and /api/band already have, so a reader who has
    // seen one has seen all of them.
    httpd_uri_t api_occs  = { .uri = "/api/occasions",      .method = HTTP_GET,  .handler = api_occasions_get };
    httpd_uri_t api_occ   = { .uri = "/api/occasion",       .method = HTTP_GET,  .handler = api_occasion_get };
    httpd_uri_t api_occset= { .uri = "/api/occasion",       .method = HTTP_POST, .handler = api_occasion_post };
    httpd_uri_t api_occdel= { .uri = "/api/occasion/delete",.method = HTTP_POST, .handler = api_occasion_delete };
    httpd_uri_t api_feeds = { .uri = "/api/feeds",          .method = HTTP_GET,  .handler = api_feeds_get };
    httpd_uri_t api_feed  = { .uri = "/api/feed",           .method = HTTP_POST, .handler = api_feed_post };
    httpd_uri_t api_tlm_g = { .uri = "/api/telemetry",      .method = HTTP_GET,  .handler = api_telemetry_get };
    httpd_uri_t api_tlm_p = { .uri = "/api/telemetry",      .method = HTTP_POST, .handler = api_telemetry_post };
    httpd_uri_t api_fdel  = { .uri = "/api/feed/delete",    .method = HTTP_POST, .handler = api_feed_delete };
    httpd_uri_t api_frst  = { .uri = "/api/feed/reset",     .method = HTTP_POST, .handler = api_feed_reset };
    // The household's own name recordings (myname.h).
    httpd_uri_t api_names = { .uri = "/api/names",          .method = HTTP_GET,  .handler = api_names_get };
    httpd_uri_t api_name  = { .uri = "/api/name",           .method = HTTP_POST, .handler = api_name_post };
    httpd_uri_t api_naud  = { .uri = "/api/name/audio",     .method = HTTP_GET,  .handler = api_name_audio_get };
    httpd_uri_t api_ndel  = { .uri = "/api/name/delete",    .method = HTTP_POST, .handler = api_name_delete };
    // The storage browser (fspath.h).
    httpd_uri_t api_files = { .uri = "/api/files",          .method = HTTP_GET,  .handler = api_files_get };
    httpd_uri_t api_file  = { .uri = "/api/file",           .method = HTTP_GET,  .handler = api_file_get };
    httpd_uri_t api_packs = { .uri = "/api/packs",          .method = HTTP_GET,  .handler = api_packs_get };
    httpd_uri_t api_fldel = { .uri = "/api/file/delete",    .method = HTTP_POST, .handler = api_file_delete };
    httpd_uri_t api_flbin = { .uri = "/api/file/bin",       .method = HTTP_POST, .handler = api_file_bin };
    httpd_uri_t api_flflg = { .uri = "/api/file/flag",      .method = HTTP_POST, .handler = api_file_flag };
    httpd_uri_t api_stg   = { .uri = "/api/storage",        .method = HTTP_GET,  .handler = api_storage_get };
    httpd_uri_t api_stgp  = { .uri = "/api/storage",        .method = HTTP_POST, .handler = api_storage_post };
    httpd_uri_t api_chk   = { .uri = "/api/check",          .method = HTTP_GET,  .handler = api_check_get };
    httpd_uri_t api_chkp  = { .uri = "/api/check",          .method = HTTP_POST, .handler = api_check_post };
    REG(&root);
    REG(&favicon);
    REG(&logo);
    REG(&save);
    REG(&forget);
    REG(&factory);
    REG(&api_time);
    REG(&api_timeg);
    REG(&api_bands);
    REG(&api_voice);
    REG(&api_voicep);
    REG(&api_ppl);
    REG(&api_pset);
    REG(&api_pdel);
    REG(&api_save);
    REG(&api_del);
    REG(&api_play);
    REG(&api_prev);
    REG(&api_snd);
    REG(&api_snddel);
    REG(&api_rep);
    REG(&api_scan_);
    REG(&api_wrep);
    REG(&api_rbt);
    REG(&api_exp);
    REG(&api_imp);
    REG(&api_occs);
    REG(&api_occ);
    REG(&api_occset);
    REG(&api_occdel);
    REG(&api_feeds);
    REG(&api_feed);
    REG(&api_tlm_g);
    REG(&api_tlm_p);
    REG(&api_fdel);
    REG(&api_frst);
    REG(&api_names);
    REG(&api_name);
    REG(&api_naud);
    REG(&api_ndel);
    REG(&api_files);
    REG(&api_file);
    REG(&api_packs);
    REG(&api_fldel);
    REG(&api_flbin);
    REG(&api_flflg);
    REG(&api_stg);
    REG(&api_stgp);
    REG(&api_chk);
    REG(&api_chkp);
    REG(&api_logg);
    REG(&api_logp);

    // Upload routes always exist; the gate decides if they do anything. In setup
    // mode we enable them; in normal mode they stay locked (403) until the
    // serial console explicitly opens them (CLI 'update-mode').
    webota_register(s_httpd);
    webota_set_upload_enabled(ap_mode);

    if (ap_mode) {
        // Any other path (OS probes, typos) -> just serve the setup page (200).
        httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, captive_serve);
        ESP_LOGI(TAG, "Setup portal ready at http://" AP_IP_STR "/");
    } else {
        ESP_LOGI(TAG, "Config server ready at http://%s.local/  (or the LAN IP)", wifi_hostname());
    }
}

void portal_stop(void)
{
    s_dns_run = false;
    if (s_httpd) { httpd_stop(s_httpd); s_httpd = NULL; }
}
