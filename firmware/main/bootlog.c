// bootlog.c - see bootlog.h.
//
// The hook runs in whatever task logged, so it stays short: format into a
// stack line, then copy under a spinlock. No allocation, no blocking, nothing
// that can wait on the network or the filesystem - the audio task logs through
// here too, and the whole point of this file is to measure that task's timing,
// not to change it.
#include "bootlog.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <inttypes.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "config.h"
#include "freertos/FreeRTOS.h"

static char       *s_boot;               // pinned boot section
static size_t      s_boot_len;
static char       *s_ring;               // recent, circular
static uint32_t    s_ring_total;         // bytes ever written to the ring
static char      (*s_clips)[BOOTLOG_CLIP_LEN];
static uint32_t    s_clip_total;         // clip lines ever written
static vprintf_like_t s_prev;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static void put_locked(const char *line, size_t len)
{
    // Boot section first, until it is full; after that, only the ring. A line
    // never straddles the two: if it does not fit whole, the boot section is
    // closed and the line starts the ring, so neither part opens mid-line.
    if (s_boot && s_boot_len < BOOTLOG_BOOT_BYTES) {
        if (s_boot_len + len <= BOOTLOG_BOOT_BYTES) {
            memcpy(s_boot + s_boot_len, line, len);
            s_boot_len += len;
            return;
        }
        s_boot_len = BOOTLOG_BOOT_BYTES;          // closed
    }
    if (!s_ring) return;
    uint32_t base = s_ring_total;
    for (size_t i = 0; i < len; i++)
        s_ring[(base + i) % BOOTLOG_RING_BYTES] = line[i];
    s_ring_total = base + (uint32_t)len;
}

static int bootlog_vprintf(const char *fmt, va_list ap)
{
    char line[224];
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(line, sizeof(line), fmt, ap2);
    va_end(ap2);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
        if (len == sizeof(line) - 1) line[len - 1] = '\n';   // cut: keep the line break
        portENTER_CRITICAL(&s_mux);
        put_locked(line, len);
        portEXIT_CRITICAL(&s_mux);
    }
    return s_prev ? s_prev(fmt, ap) : vprintf(fmt, ap);
}

void bootlog_install(void)
{
    if (s_prev || s_boot) return;
    s_boot  = heap_caps_malloc(BOOTLOG_BOOT_BYTES, MALLOC_CAP_SPIRAM);
    s_ring  = heap_caps_malloc(BOOTLOG_RING_BYTES, MALLOC_CAP_SPIRAM);
    s_clips = heap_caps_calloc(BOOTLOG_CLIP_LINES, BOOTLOG_CLIP_LEN, MALLOC_CAP_SPIRAM);
    if (!s_boot || !s_ring || !s_clips) {
        heap_caps_free(s_boot); heap_caps_free(s_ring); heap_caps_free(s_clips);
        s_boot = s_ring = NULL; s_clips = NULL;
        ESP_LOGW("bootlog", "no PSRAM - the in-memory log is off");
        return;
    }
    s_prev = esp_log_set_vprintf(bootlog_vprintf);
}

void bootlog_clip(const char *line)
{
    if (!s_clips || !line) return;
    portENTER_CRITICAL(&s_mux);
    char *slot = s_clips[s_clip_total % BOOTLOG_CLIP_LINES];
    strncpy(slot, line, BOOTLOG_CLIP_LEN - 1);
    slot[BOOTLOG_CLIP_LEN - 1] = '\0';
    s_clip_total++;
    portEXIT_CRITICAL(&s_mux);
}

void bootlog_clear(void)
{
    portENTER_CRITICAL(&s_mux);
    s_ring_total = 0;
    s_clip_total = 0;
    portEXIT_CRITICAL(&s_mux);
}

// --- reading ---------------------------------------------------------------
// Copied out in small pieces under the lock and sent outside it: holding a
// spinlock across a socket write would stall every task that logs.

#define CHUNK 1024

static esp_err_t send_boot(httpd_req_t *req, char *tmp)
{
    httpd_resp_sendstr_chunk(req, "=== boot (pinned, first output after power-on) ===\n");
    size_t off = 0;
    for (;;) {
        size_t n = 0;
        portENTER_CRITICAL(&s_mux);
        if (off < s_boot_len) {
            n = s_boot_len - off;
            if (n > CHUNK) n = CHUNK;
            memcpy(tmp, s_boot + off, n);
        }
        portEXIT_CRITICAL(&s_mux);
        if (!n) break;
        if (httpd_resp_send_chunk(req, tmp, n) != ESP_OK) return ESP_FAIL;
        off += n;
    }
    return ESP_OK;
}

static esp_err_t send_clips(httpd_req_t *req, char *tmp)
{
    httpd_resp_sendstr_chunk(req, "\n=== clips (newest last) ===\n");
    uint32_t total;
    portENTER_CRITICAL(&s_mux);
    total = s_clip_total;
    portEXIT_CRITICAL(&s_mux);
    uint32_t first = total > BOOTLOG_CLIP_LINES ? total - BOOTLOG_CLIP_LINES : 0;
    for (uint32_t i = first; i < total; i++) {
        portENTER_CRITICAL(&s_mux);
        bool gone = s_clip_total - i > BOOTLOG_CLIP_LINES;   // overwritten meanwhile
        if (!gone) memcpy(tmp, s_clips[i % BOOTLOG_CLIP_LINES], BOOTLOG_CLIP_LEN);
        portEXIT_CRITICAL(&s_mux);
        if (gone) continue;
        tmp[BOOTLOG_CLIP_LEN - 1] = '\0';
        size_t n = strlen(tmp);
        tmp[n++] = '\n';
        if (httpd_resp_send_chunk(req, tmp, n) != ESP_OK) return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t send_recent(httpd_req_t *req, char *tmp)
{
    httpd_resp_sendstr_chunk(req, "\n=== recent (after the boot section; oldest may be cut) ===\n");
    uint32_t pos, end;
    portENTER_CRITICAL(&s_mux);
    end = s_ring_total;
    portEXIT_CRITICAL(&s_mux);
    pos = end > BOOTLOG_RING_BYTES ? end - BOOTLOG_RING_BYTES : 0;
    bool first = pos > 0;          // ring wrapped: skip to the first whole line
    while (pos < end) {
        size_t n = end - pos;
        if (n > CHUNK) n = CHUNK;
        portENTER_CRITICAL(&s_mux);
        // A writer may have lapped us since the last piece; jump past whatever
        // it overwrote rather than send torn text.
        if (s_ring_total - pos > BOOTLOG_RING_BYTES) {
            pos = s_ring_total - BOOTLOG_RING_BYTES;
            first = true;
            n = 0;
        } else {
            for (size_t i = 0; i < n; i++) tmp[i] = s_ring[(pos + i) % BOOTLOG_RING_BYTES];
        }
        portEXIT_CRITICAL(&s_mux);
        if (!n) continue;
        size_t skip = 0;
        if (first) {
            while (skip < n && tmp[skip] != '\n') skip++;
            if (skip < n) { skip++; first = false; }
        }
        if (n > skip && httpd_resp_send_chunk(req, tmp + skip, n - skip) != ESP_OK) return ESP_FAIL;
        pos += n;
    }
    return ESP_OK;
}

esp_err_t bootlog_send(httpd_req_t *req, const char *part)
{
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!s_boot) return httpd_resp_sendstr(req, "in-memory log is off (no PSRAM)\n");

    char head[200];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char when[32];
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S %Z", &tm);
    snprintf(head, sizeof(head),
             "firmware %s (%s)  uptime %" PRId64 " s  now %s  reset reason %d\n"
             "(times in brackets are ms since power-on)\n\n",
             FW_VERSION, esp_app_get_description()->version, esp_timer_get_time() / 1000000,
             when, (int)esp_reset_reason());
    httpd_resp_sendstr_chunk(req, head);

    char *tmp = malloc(CHUNK > BOOTLOG_CLIP_LEN ? CHUNK : BOOTLOG_CLIP_LEN);
    if (!tmp) { httpd_resp_sendstr_chunk(req, "out of memory\n"); return httpd_resp_send_chunk(req, NULL, 0); }
    bool all = !part || !part[0] || strcmp(part, "all") == 0;
    esp_err_t r = ESP_OK;
    if (r == ESP_OK && (all || strcmp(part, "boot") == 0))   r = send_boot(req, tmp);
    if (r == ESP_OK && (all || strcmp(part, "clips") == 0))  r = send_clips(req, tmp);
    if (r == ESP_OK && (all || strcmp(part, "recent") == 0)) r = send_recent(req, tmp);
    free(tmp);
    if (r != ESP_OK) return r;
    return httpd_resp_send_chunk(req, NULL, 0);
}
