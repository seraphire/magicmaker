#include "ota.h"
#include <string.h>
#include <stdlib.h>
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_ota_ops.h"
#include "esp_https_ota.h"
#include "esp_partition.h"
#include "mbedtls/sha256.h"
#include "mbedtls/pk.h"
#include "ota_pubkey.h"
#include <strings.h>
#include "esp_log.h"
#include "cJSON.h"
#include "verscmp.h"
#include "store.h"
#include "assets.h"
#include "appcfg.h"
#include "wifi.h"
#include "nvs.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "remote.h"        // remote_heavy_work_begin() - see ota_update_from_manifest() below

static const char *TAG = "ota";

// Manifest can now carry an asset list, so it's bigger than the old flat form.
#define OTA_MANIFEST_MAX 8192

bool ota_image_pending(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    return esp_ota_get_state_partition(run, &st) == ESP_OK &&
           st == ESP_OTA_IMG_PENDING_VERIFY;
}

bool ota_mark_valid(void)
{
    if (!ota_image_pending()) return false;
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK)
        ESP_LOGI(TAG, "OTA image confirmed healthy on '%s' (rollback cancelled)", run->label);
    else
        ESP_LOGW(TAG, "could not mark image valid");
    return true;                // this boot is a freshly-installed image
}

// --- health confirmation -----------------------------------------------------
//
// WHY THIS IS NOT ONE LINE IN app_main ANY MORE. The image used to confirm
// itself as soon as the LEDs and the reader were up - before the network task
// even existed. Everything after that line was unprotected: a crash in the net
// task, a TLS regression, a manifest the new parser rejects. The bootloader had
// already been told "keep this one", so a unit that could no longer update was
// kept that way, and on the gift the fix is a cable the household does not have.
//
// So the image now has to prove the one thing that matters for recovery: it can
// fetch a manifest. Rules, checked every few seconds while pending:
//
//   - nothing before OTA_CONFIRM_MIN_UP_S: a crash loop in the first minute
//     always rolls back, whatever else is true
//   - no update host to prove (setup mode, never provisioned, dormant manifest):
//     confirm on uptime - there is nothing this image could fail at
//   - a manifest fetched and parsed (the normal startup check, or our own probe
//     every OTA_CONFIRM_PROBE_S): confirm
//   - deadline passed and Wi-Fi NEVER came up: confirm. The household's router
//     is not this image's fault, and rolling back would not fix it
//   - deadline passed, Wi-Fi came up, no manifest ever: ROLL BACK. This image
//     can reach the network and still cannot update - the exact failure that
//     strands a unit
//
// Data migrations wait for on_confirmed(), so a rollback always lands on data
// the previous app wrote. The cost: legacy records stay hex-keyed for up to the
// deadline, and store_lookup() reads them read-only in the meantime.

static volatile bool s_manifest_ok = false;
static volatile bool s_confirmed   = true;     // ordinary boots are confirmed
static ota_confirm_cfg_t s_ccfg;
static char s_curl[256];

void ota_note_manifest_ok(void) { s_manifest_ok = true; }
bool ota_confirmed(void)        { return s_confirmed; }

static void confirm_now(const char *why)
{
    ESP_LOGW(TAG, "confirming this image: %s", why);
    ota_mark_valid();
    s_confirmed = true;
    if (s_ccfg.on_confirmed) s_ccfg.on_confirmed();
}

// One manifest fetch of our own, serialised with every other heavy job. Skips
// (returns false) rather than waits if something else holds the lock - that
// something is usually the startup check, which will report on its own.
static bool probe_manifest(void)
{
    if (!s_curl[0] || !assets_heavy_lock(0)) return false;
    ota_manifest_t m;
    bool ok = (ota_fetch_manifest(s_curl, &m) == 0);
    assets_heavy_unlock();
    return ok;
}

static void confirm_task(void *arg)
{
    (void)arg;
    bool     seen_wifi  = false;
    int64_t  last_probe = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        int64_t up = esp_timer_get_time() / 1000000;
        if (wifi_is_connected()) seen_wifi = true;
        if (up < OTA_CONFIRM_MIN_UP_S) continue;

        if (!s_ccfg.expect_update_host) { confirm_now("no update host to prove - stable for a minute"); break; }
        if (s_manifest_ok)              { confirm_now("update host reached");                          break; }

        if (wifi_is_connected() && up - last_probe >= OTA_CONFIRM_PROBE_S) {
            last_probe = up;
            if (probe_manifest()) { confirm_now("update host reached (own probe)"); break; }
        }

        if (up >= OTA_CONFIRM_DEADLINE_S) {
            if (!seen_wifi) { confirm_now("Wi-Fi never came up - not this image's fault"); break; }
            ESP_LOGE(TAG, "joined Wi-Fi but never reached %s in %d s - ROLLING BACK",
                     s_curl, OTA_CONFIRM_DEADLINE_S);
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_ota_mark_app_invalid_rollback_and_reboot();
            // Only returns if there is nothing to roll back to. Keeping the
            // image beats bricking it.
            confirm_now("rollback impossible - keeping this image");
            break;
        }
    }
    vTaskDelete(NULL);
}

void ota_confirm_start(const ota_confirm_cfg_t *cfg)
{
    memset(&s_ccfg, 0, sizeof(s_ccfg));
    if (cfg) s_ccfg = *cfg;
    s_curl[0] = '\0';
    if (cfg && cfg->manifest_url)
        snprintf(s_curl, sizeof(s_curl), "%s", cfg->manifest_url);
    s_ccfg.manifest_url = s_curl;

    if (!ota_image_pending()) {                 // ordinary boot: nothing to prove
        s_confirmed = true;
        if (s_ccfg.on_confirmed) s_ccfg.on_confirmed();
        return;
    }
    s_confirmed = false;
    ESP_LOGW(TAG, "fresh install, NOT yet confirmed: %s",
             s_ccfg.expect_update_host ? "waiting to reach the update host"
                                       : "confirming after a minute of uptime");
    if (xTaskCreate(confirm_task, "otaok", 6144, NULL, 4, NULL) != pdPASS) {
        // No task means no proof; the old behaviour is the safe fallback.
        confirm_now("could not start the confirm task");
    }
}

// The image a rollback just took away, if it is the one being offered again.
//
// 1.5.0 had no memory of a failed image: roll back, see the same "newer"
// version in the manifest, download it, crash, roll back - every few minutes,
// until somebody edited the manifest. The bootloader already remembers which
// slot it abandoned; this reads that slot's version (PROJECT_VER == FW_VERSION
// since 1.6).
//
// ONE RETRY, NOT ZERO. Any reboot before the image is confirmed counts as a
// failure to the bootloader - including somebody unplugging it in the first
// minute, which the bench did by accident on its first try. Refusing outright
// would let one power cut blacklist a good release forever. So the first
// rollback of a version earns one more attempt, and only a second rollback of
// the same version stops it. A fixed build has to carry a new version number.
#define RB_NS "ota"
static bool rolled_back_from(const char *version)
{
    const esp_partition_t *bad = esp_ota_get_last_invalid_partition();
    if (!bad || !version || !version[0]) return false;
    esp_app_desc_t d;
    if (esp_ota_get_partition_description(bad, &d) != ESP_OK) return false;
    if (strcmp(d.version, version) != 0) return false;

    nvs_handle_t h;
    if (nvs_open(RB_NS, NVS_READWRITE, &h) != ESP_OK) return true;   // can't count: be safe
    char seen[32] = "";
    size_t n = sizeof(seen);
    bool retried = (nvs_get_str(h, "rb_retry", seen, &n) == ESP_OK && strcmp(seen, version) == 0);
    if (!retried) {
        nvs_set_str(h, "rb_retry", version);       // remember the one retry is spent
        nvs_commit(h);
        ESP_LOGW(TAG, "%s rolled back once (crash or power cut?) - allowing ONE more try", version);
    }
    nvs_close(h);
    return retried;
}

// --- OTA install session state (single-flight) ------------------------------
static esp_ota_handle_t       s_handle  = 0;
static const esp_partition_t *s_part    = NULL;
static bool                   s_active  = false;
static size_t                 s_written = 0;

esp_err_t ota_begin(size_t size_hint)
{
    if (s_active) return ESP_ERR_INVALID_STATE;        // one session at a time

    const esp_partition_t *p = esp_ota_get_next_update_partition(NULL);
    if (!p) { ESP_LOGE(TAG, "no OTA partition"); return ESP_FAIL; }

    if (size_hint > p->size) {                         // reject oversize up front
        ESP_LOGE(TAG, "image %u > slot %u - rejected", (unsigned)size_hint, (unsigned)p->size);
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t r = esp_ota_begin(p, (size_hint ? size_hint : OTA_SIZE_UNKNOWN), &s_handle);
    if (r != ESP_OK) { ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(r)); return r; }

    s_part = p; s_active = true; s_written = 0;
    ESP_LOGI(TAG, "OTA begin -> '%s' (slot %u bytes)", p->label, (unsigned)p->size);
    return ESP_OK;
}

esp_err_t ota_write(const void *data, size_t len)
{
    if (!s_active) return ESP_ERR_INVALID_STATE;
    if (s_written + len > s_part->size) {              // hard cap = slot size
        ESP_LOGE(TAG, "image exceeds slot - aborting");
        ota_abort_session();
        return ESP_ERR_INVALID_SIZE;
    }
    esp_err_t r = esp_ota_write(s_handle, data, len);
    if (r != ESP_OK) { ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(r)); ota_abort_session(); return r; }
    s_written += len;
    return ESP_OK;
}

esp_err_t ota_finish(void)
{
    if (!s_active) return ESP_ERR_INVALID_STATE;

    esp_err_t r = esp_ota_end(s_handle);               // validates the image
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "image invalid: %s - firmware unchanged", esp_err_to_name(r));
        s_active = false; s_part = NULL;
        return r;
    }
    r = esp_ota_set_boot_partition(s_part);            // switch boot only if valid
    s_active = false;
    if (r != ESP_OK) { ESP_LOGE(TAG, "set_boot: %s", esp_err_to_name(r)); s_part = NULL; return r; }

    ESP_LOGI(TAG, "OTA complete: %u bytes -> next boot '%s'", (unsigned)s_written, s_part->label);
    s_part = NULL;
    return ESP_OK;
}

void ota_abort_session(void)
{
    if (s_active) {
        esp_ota_abort(s_handle);
        s_active = false; s_part = NULL; s_written = 0;
        ESP_LOGW(TAG, "OTA session aborted - firmware unchanged");
    }
}

size_t ota_bytes_written(void) { return s_written; }

// Accumulates response body into the caller's buffer as chunks arrive.
typedef struct { char *buf; size_t cap; size_t len; } fetch_ctx_t;

static esp_err_t on_event(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_DATA) {
        fetch_ctx_t *c = (fetch_ctx_t *)e->user_data;
        if (c && c->buf && c->cap) {
            size_t space = (c->cap - 1) - c->len;          // leave room for NUL
            size_t n = ((size_t)e->data_len < space) ? (size_t)e->data_len : space;
            if (n) {
                memcpy(c->buf + c->len, e->data, n);
                c->len += n;
                c->buf[c->len] = '\0';
            }
        }
    }
    return ESP_OK;
}

int ota_http_get(const char *url, char *out, size_t out_sz)
{
    if (out && out_sz) out[0] = '\0';
    fetch_ctx_t ctx = { .buf = out, .cap = out_sz, .len = 0 };

    esp_http_client_config_t cfg = {
        .url               = url,
        .event_handler     = on_event,
        .user_data         = &ctx,
        .crt_bundle_attach = esp_crt_bundle_attach,   // bundled root CAs
        .timeout_ms        = 10000,
    };
    esp_http_client_handle_t cl = esp_http_client_init(&cfg);
    if (!cl) return -1;

    esp_err_t r    = esp_http_client_perform(cl);
    int       code = esp_http_client_get_status_code(cl);
    esp_http_client_cleanup(cl);

    if (r != ESP_OK) {
        ESP_LOGW(TAG, "GET %s failed: %s", url, esp_err_to_name(r));
        return -1;
    }
    ESP_LOGI(TAG, "GET %s -> HTTP %d, %d bytes", url, code, (int)ctx.len);
    return (int)ctx.len;
}

int ota_parse_manifest(const char *json, ota_manifest_t *out)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) { ESP_LOGW(TAG, "manifest is not valid JSON"); return -1; }

    // Preferred (nested) shape: {"firmware":{"version":..,"url":..}, "assets":{..}}.
    // Falls back to the legacy flat shape {"version":..,"firmware_url":..} so old
    // manifests (and the on-device selftest) still parse.
    cJSON *fwobj = cJSON_GetObjectItem(root, "firmware");
    cJSON *ver, *fw, *sha, *sig;
    if (cJSON_IsObject(fwobj)) {
        ver = cJSON_GetObjectItem(fwobj, "version");
        fw  = cJSON_GetObjectItem(fwobj, "url");
        sha = cJSON_GetObjectItem(fwobj, "sha256");
        sig = cJSON_GetObjectItem(fwobj, "sig");
    } else {
        ver = cJSON_GetObjectItem(root, "version");
        fw  = cJSON_GetObjectItem(root, "firmware_url");
        sha = cJSON_GetObjectItem(root, "sha256");
        sig = cJSON_GetObjectItem(root, "sig");
    }
    out->sha256[0] = '\0';
    if (cJSON_IsString(sha) && strlen(sha->valuestring) == 64) {
        strncpy(out->sha256, sha->valuestring, sizeof(out->sha256) - 1);
        out->sha256[sizeof(out->sha256) - 1] = '\0';
    }
    out->sig[0] = '\0';
    if (cJSON_IsString(sig) && strlen(sig->valuestring) < sizeof(out->sig))
        strcpy(out->sig, sig->valuestring);
    // Optional self-relocation pointer - parsed regardless of the firmware
    // section (a manifest may relocate without shipping firmware).
    out->manifest_url[0] = '\0';
    cJSON *mu = cJSON_GetObjectItem(root, "manifest_url");
    if (cJSON_IsString(mu)) {
        strncpy(out->manifest_url, mu->valuestring, sizeof(out->manifest_url) - 1);
        out->manifest_url[sizeof(out->manifest_url) - 1] = '\0';
    }

    int rc = -1;
    if (cJSON_IsString(ver) && cJSON_IsString(fw)) {
        strncpy(out->version, ver->valuestring, sizeof(out->version) - 1);
        out->version[sizeof(out->version) - 1] = '\0';
        strncpy(out->firmware_url, fw->valuestring, sizeof(out->firmware_url) - 1);
        out->firmware_url[sizeof(out->firmware_url) - 1] = '\0';
        rc = 0;
    } else {
        ESP_LOGW(TAG, "manifest missing 'version' or 'firmware_url'");
    }
    cJSON_Delete(root);
    return rc;
}

int ota_fetch_manifest(const char *url, ota_manifest_t *out)
{
    char *buf = malloc(OTA_MANIFEST_MAX); // off-stack: TLS already uses a lot
    if (!buf) return -1;
    int n = ota_http_get(url, buf, OTA_MANIFEST_MAX);
    int rc = (n > 0) ? ota_parse_manifest(buf, out) : -1;
    free(buf);
    return rc;
}

static bool url_scheme_ok(const char *url)
{
    return strncmp(url, "https://", 8) == 0 || strncmp(url, "http://", 7) == 0;
}

// Hash `len` bytes of the slot the image was just written to.
//
// Read back from flash rather than hashed on the way in, because
// esp_https_ota owns the stream - it handles the redirect chain to GitHub's CDN
// and the TLS session, and reimplementing that to get at the bytes would trade
// a real risk for a cosmetic one. What landed on flash is also the thing we
// actually care about: a download that hashed correctly but wrote badly is
// still a broken image.
static esp_err_t hash_written_image(size_t len, char out_hex[65], uint8_t out_raw[32])
{
    const esp_partition_t *p = esp_ota_get_next_update_partition(NULL);
    if (!p || len == 0 || len > p->size) return ESP_ERR_INVALID_SIZE;

    uint8_t *buf = malloc(4096);
    if (!buf) return ESP_ERR_NO_MEM;

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);

    esp_err_t r = ESP_OK;
    for (size_t off = 0; off < len; ) {
        size_t n = len - off;
        if (n > 4096) n = 4096;
        r = esp_partition_read(p, off, buf, n);
        if (r != ESP_OK) break;
        mbedtls_sha256_update(&sha, buf, n);
        off += n;
    }

    unsigned char digest[32];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    free(buf);

    if (r != ESP_OK) return r;
    if (out_raw) memcpy(out_raw, digest, 32);
    static const char *hx = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { out_hex[i*2] = hx[digest[i] >> 4]; out_hex[i*2+1] = hx[digest[i] & 0xF]; }
    out_hex[64] = '\0';
    return ESP_OK;
}

// Base64 -> bytes. Small and local; mbedtls_base64_decode would pull the whole
// module in for one call site.
static int b64_decode(const char *in, uint8_t *out, size_t out_sz)
{
    static const char *A = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t acc = 0; int bits = 0; size_t n = 0;
    for (const char *p = in; *p; p++) {
        if (*p == '=' || *p == '\n' || *p == '\r' || *p == ' ') continue;
        const char *q = strchr(A, *p);
        if (!q) return -1;                       // not base64 - reject, don't guess
        acc = (acc << 6) | (uint32_t)(q - A);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= out_sz) return -1;
            out[n++] = (uint8_t)(acc >> bits);
        }
    }
    return (int)n;
}

// Is `sig_b64` a valid signature, by our key, over `digest`?
//
// The signature covers the image's SHA-256 rather than the manifest as a whole,
// so the manifest stays editable - retitle a release, add an asset, relocate the
// host - without re-signing. What's signed is the only thing that must not
// change: which bytes are the firmware.
static bool sig_ok(const uint8_t digest[32], const char *sig_b64)
{
    uint8_t sig[96];
    int siglen = b64_decode(sig_b64, sig, sizeof(sig));
    if (siglen <= 0) { ESP_LOGE(TAG, "signature is not valid base64"); return false; }

    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int r = mbedtls_pk_parse_public_key(&pk, OTA_PUBKEY_DER, sizeof(OTA_PUBKEY_DER));
    if (r != 0) { ESP_LOGE(TAG, "built-in public key won't parse (%d)", r); mbedtls_pk_free(&pk); return false; }

    r = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, 32, sig, (size_t)siglen);
    mbedtls_pk_free(&pk);
    if (r != 0) { ESP_LOGE(TAG, "signature does NOT verify (mbedtls %d)", r); return false; }
    return true;
}

esp_err_t ota_install_from_url(const char *url, const char *expect_sha256,
                               const char *expect_sig)
{
    if (!url || !url_scheme_ok(url)) {
        ESP_LOGE(TAG, "refusing non-http(s) url");
        return ESP_ERR_INVALID_ARG;
    }
    esp_http_client_config_t http = {
        .url               = url,
        .crt_bundle_attach = esp_crt_bundle_attach,   // TLS via bundled root CAs
        .timeout_ms        = 20000,
        .keep_alive_enable = true,
        // A GitHub release URL 302s to a signed CDN link that runs to several
        // hundred characters of query string. The default 512-byte TX buffer
        // can't hold that request line, and the redirect fails as an opaque
        // "Failed to open HTTP connection". Give it room.
        .buffer_size       = 2048,
        .buffer_size_tx    = 2048,
    };
    // Follow the redirect chain to the CDN host.
    esp_https_ota_config_t cfg = {
        .http_config           = &http,
        .partial_http_download = false,
    };

    ESP_LOGI(TAG, "OTA download: %s", url);

    // The step-by-step API rather than the one-shot esp_https_ota(), for one
    // reason: the one-shot call sets the boot partition itself, so there is no
    // moment between "the image is on flash" and "the device will boot it" in
    // which to check anything. Here finish() is ours to withhold.
    esp_https_ota_handle_t h = NULL;
    esp_err_t r = esp_https_ota_begin(&cfg, &h);
    if (r != ESP_OK) { ESP_LOGE(TAG, "OTA begin failed: %s", esp_err_to_name(r)); return r; }

    while ((r = esp_https_ota_perform(h)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) { }
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "OTA download failed: %s", esp_err_to_name(r));
        esp_https_ota_abort(h);
        return r;
    }
    if (!esp_https_ota_is_complete_data_received(h)) {
        ESP_LOGE(TAG, "OTA download truncated - discarding");
        esp_https_ota_abort(h);
        return ESP_FAIL;
    }

    // One hash, two questions. Identity: is this the image the manifest named?
    // Authenticity: did the key-holder say so? Both answered here, in the gap
    // between "written to flash" and "will boot", which is the whole reason
    // finish() is withheld above.
    {
        int len = esp_https_ota_get_image_len_read(h);
        char got[65];
        uint8_t digest[32];
        if (len <= 0 || hash_written_image((size_t)len, got, digest) != ESP_OK) {
            ESP_LOGE(TAG, "could not hash the written image - discarding");
            esp_https_ota_abort(h);
            return ESP_FAIL;
        }

        if (expect_sha256 && expect_sha256[0]) {
            if (strcasecmp(got, expect_sha256) != 0) {
                // Never reached the boot partition, so the running firmware is
                // untouched and the next check simply tries again.
                ESP_LOGE(TAG, "sha256 MISMATCH - refusing to install");
                ESP_LOGE(TAG, "  manifest %.16s...  image %.16s...", expect_sha256, got);
                esp_https_ota_abort(h);
                return ESP_FAIL;
            }
            ESP_LOGI(TAG, "image sha256 verified (%.16s...)", got);
        } else {
            ESP_LOGW(TAG, "manifest carries no sha256");
        }

        // Unsigned is REFUSED, not merely warned about. A check that can be
        // skipped by omitting a field is not a check - anyone able to serve a
        // manifest could simply leave the signature out. The escape hatch is
        // the AP upload, which reaches a different function entirely.
        if (!expect_sig || !expect_sig[0]) {
            ESP_LOGE(TAG, "manifest is UNSIGNED - refusing to install over the air");
            ESP_LOGE(TAG, "  (to install anyway: hold the button at power-on and upload it)");
            esp_https_ota_abort(h);
            return ESP_FAIL;
        }
        if (!sig_ok(digest, expect_sig)) {
            ESP_LOGE(TAG, "signature check FAILED - refusing to install");
            esp_https_ota_abort(h);
            return ESP_FAIL;
        }
        ESP_LOGI(TAG, "signature verified - image is ours");
    }

    r = esp_https_ota_finish(h);             // validates the header, sets boot
    if (r == ESP_OK) ESP_LOGI(TAG, "image installed - reboot to run it");
    else             ESP_LOGE(TAG, "OTA finish failed: %s", esp_err_to_name(r));
    return r;
}

// Whether ota_update_from_manifest() (below) is running right now - set for
// the whole window BEFORE its own malloc(OTA_MANIFEST_MAX), so remote.c's
// heavy_work_now() can gate on the manifest fetch and the assets_sync_json()
// re-hash, not just on the assets_sync_pack() call inside this function.
static volatile bool s_ota_check_busy = false;

// The version the last manifest we could parse offered - for the page's
// "Check now" answer. Display only; nothing decides anything from it.
static char s_last_offered[24];
const char *ota_last_offered(void) { return s_last_offered; }
bool ota_check_busy(void) { return s_ota_check_busy; }

static esp_err_t ota_update_from_manifest_impl(const char *manifest_url,
                                   const char *cur_version, bool *installed,
                                   bool verify_assets)
{
    if (installed) *installed = false;

    // Fetch the manifest once; both the asset sync and the firmware check read it.
    char *json = malloc(OTA_MANIFEST_MAX);
    if (!json) return ESP_FAIL;
    int n = ota_http_get(manifest_url, json, OTA_MANIFEST_MAX);
    if (n <= 0) { free(json); return ESP_FAIL; }

    // Assets FIRST: new firmware may reference new sounds, so land the media
    // before switching the app slot. Media with old firmware is harmless; new
    // firmware missing its media is not - so if assets fail, we defer firmware.
    int assets_updated = 0;
    bool assets_ok = (assets_sync_json(json, &assets_updated) == ESP_OK);
    if (assets_updated > 0)
        ESP_LOGI(TAG, "synced %d asset file(s) from manifest", assets_updated);

    // Everything below needs only the parsed fields, which ota_manifest_t holds
    // as its own copies. Free the text BEFORE the pack sync: it is the biggest
    // job this device does, and it used to run with this 8 KB still allocated
    // for no reason (RAM audit, 15 Sep 2026).
    ota_manifest_t m;
    int prc = ota_parse_manifest(json, &m);
    free(json);
    json = NULL;
    if (prc == 0) ota_note_manifest_ok();      // proof for a pending image (ota_confirm_start)
    if (prc == 0) snprintf(s_last_offered, sizeof(s_last_offered), "%s", m.version);

    // The device's own audio pack, if it has one. Separate URL, separate
    // document, usually a private one - the public firmware manifest can't
    // carry a personal voice bank.
    //
    // A pack failure does NOT defer the firmware, and the difference from the
    // block above is the whole point. Those assets ship in the same document as
    // the firmware, so new code may need them. A pack is somebody's personal
    // audio on somebody's own host - the firmware never references it, and it
    // is the thing most likely to be offline, moved, or paid up until last
    // Tuesday. Coupling them means one dead host freezes firmware updates
    // permanently, including the update that would fix whatever else is wrong.
    {
        device_config_t pcfg;
        appcfg_load(&pcfg);
        const char *pack_url = appcfg_assets_url(&pcfg);   // channel-resolved (#40)
        if (pack_url[0]) {
            int pack_updated = 0;
            if (assets_sync_pack(pack_url, cur_version, &pack_updated, NULL,
                                 verify_assets) != ESP_OK)
                ESP_LOGW(TAG, "audio pack did not sync - continuing (will retry next check)");
            if (pack_updated > 0)
                ESP_LOGI(TAG, "synced %d file(s) from the audio pack", pack_updated);
        }
    }

    // Self-relocation: if the manifest names a new manifest_url, adopt it for
    // future checks (host migration). Persisted only - we do NOT re-fetch it
    // this run, which sidesteps any A->B->A redirect loop. No setup-mode gate:
    // this manifest is already trusted to deliver firmware, so trusting it to
    // move the pointer is the same trust boundary.
    if (m.manifest_url[0] && url_scheme_ok(m.manifest_url)) {
        device_config_t cfg;
        appcfg_load(&cfg);
        // Relocates the CURRENT channel only. A beta manifest that moved the
        // stable pointer would silently re-aim a shipped device at a build
        // nobody meant it to have - which is exactly what two channels exist
        // to prevent, so the relocation has to respect them too.
        const char *cur = appcfg_ota_url(&cfg);
        if (strcmp(cur, m.manifest_url) != 0) {
            if (strlen(m.manifest_url) < sizeof(cfg.manifest_url)) {
                ESP_LOGW(TAG, "%s manifest relocated: '%s' -> '%s'",
                         appcfg_channel_name(&cfg), cur, m.manifest_url);
                appcfg_set_ota_url(&cfg, m.manifest_url);
                appcfg_save(&cfg);
            } else {
                ESP_LOGW(TAG, "new manifest URL too long (%u) - keeping current",
                         (unsigned)strlen(m.manifest_url));
            }
        }
    }

    // Firmware: install only if the manifest version is newer - UNLESS a channel
    // change has armed a one-shot "different is enough".
    //
    // A beta carries a fourth component (1.6.0.1) so it sorts above the stable
    // it is based on, which makes the return journey a downgrade by every
    // measure the device has. Strictly-newer therefore strands a unit on beta
    // permanently, reporting "up to date" the whole time. `channel` sets the
    // flag; it is cleared as soon as it has been acted on, so this widens the
    // rule for exactly one check and never becomes a standing licence to
    // downgrade - which a mistakenly rolled-back manifest could otherwise use
    // to walk every device in the field backwards.
    esp_err_t rc = ESP_OK;
    const bool switching = store_get_flag("chan_switch", 0) != 0;
    const int  vc        = version_cmp(m.version, cur_version);
    const bool due       = switching ? (vc != 0) : (vc > 0);

    if (switching && vc != 0)
        ESP_LOGW(TAG, "channel switch: taking %s over %s (not newer, but asked for)",
                 m.version, cur_version);

    bool resolved = false;

    if (prc == 0 && due && rolled_back_from(m.version)) {
        // Not "resolved": a channel switch stays armed for the next version.
        ESP_LOGE(TAG, "refusing %s: this device rolled back from it twice - "
                      "publish a fixed build under a NEW version", m.version);
        rc = ESP_FAIL;
    } else if (prc == 0 && due) {
        if (!assets_ok) {
            ESP_LOGW(TAG, "assets incomplete - deferring firmware %s->%s until they sync",
                     cur_version, m.version);
        } else {
            ESP_LOGI(TAG, "updating %s -> %s from %s", cur_version, m.version, m.firmware_url);
            rc = ota_install_from_url(m.firmware_url, m.sha256, m.sig);
            if (rc == ESP_OK) {
                resolved = true;
                if (installed) *installed = true;
                // A manifest-driven update is *self-initiated*, not "unexpectedly
                // online", so the reboot into the new image should be silent.
                // One-shot: the boot path clears it after skipping the greeting.
                // (Only this path sets it - web-upload pushes and `ota-url` still
                // announce, as intended.)
                store_set_flag("quiet_boot", 1);
            }
        }
    } else {
        ESP_LOGI(TAG, "firmware up to date (running %s)", cur_version);
        // A manifest we could read that offers exactly what we already run has
        // answered the question the switch asked - the channels agree here.
        if (prc == 0) resolved = true;
    }

    // Disarm, but only once the switch has actually been settled. A failed
    // fetch, an unparsable manifest, deferred assets or a failed install all
    // leave it armed, so the retry still gets the widened rule instead of
    // silently reverting to strictly-newer and stranding the unit again.
    if (switching && resolved) {
        store_set_flag("chan_switch", 0);
        ESP_LOGI(TAG, "channel switch settled - back to newer-only");
    }

    // Surface an asset failure even when no firmware update was due, so the
    // caller/user knows a re-run is needed.
    if (rc == ESP_OK && !assets_ok) rc = ESP_FAIL;
    return rc;
}

esp_err_t ota_update_from_manifest(const char *manifest_url,
                                   const char *cur_version, bool *installed,
                                   bool verify_assets)
{
    // Serialise first (assets.h): two heavy-work callers must never run at
    // once. Recursive, because THIS function's own nested call into
    // assets_sync_pack() below takes it again on the same task.
    if (!assets_heavy_lock(1000)) {
        ESP_LOGW(TAG, "another sync/update is in progress - skipped (0x%x)", ESP_ERR_REMOTE_BUSY);
        if (installed) *installed = false;
        return ESP_ERR_REMOTE_BUSY;
    }

    s_ota_check_busy = true;   // heavy_work_now() sees this before any fetch
                                // starts, and for every exit path below

    esp_err_t r;
    // Hand-off to remote.c, gating the WHOLE check - the manifest fetch and
    // assets_sync_json()'s installed.json re-hash are both heap-heavy and
    // both happen before assets_sync_pack() is ever reached. When this flag
    // is already set, the nested assets_sync_pack() call inside _impl below
    // finds remote already torn down (s_client NULL, no session), so its own
    // remote_heavy_work_begin() call is a cheap immediate true - not a
    // second wait.
    if (!remote_heavy_work_begin()) {
        ESP_LOGW(TAG, "update check skipped: remote support has not released memory yet - will retry (0x%x)",
                 ESP_ERR_REMOTE_BUSY);
        if (installed) *installed = false;
        r = ESP_ERR_REMOTE_BUSY;
    } else {
        r = ota_update_from_manifest_impl(manifest_url, cur_version, installed, verify_assets);
    }

    s_ota_check_busy = false;   // covers every exit path above (the two
                                // skips, plus every _impl exit: early fetch
                                // failure, deferred/skipped install, a clean
                                // run) - never cleared inside _impl itself.
    assets_heavy_unlock();      // …and releases the lock here, outside _impl
    return r;
}
