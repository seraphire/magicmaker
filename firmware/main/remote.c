// ---------------------------------------------------------------------------
// remote.c - device side of docs/remote-support.md / support/PROTOCOL.md.
//
// Whole file is a stub unless CONFIG_MM_REMOTE_SUPPORT=y - see the #else at
// the bottom. When the option is off, remote.o holds nothing but that stub.
//
// RAM DISCIPLINE - rewritten after a hardware run on magic2 caught the first
// version costing ~69 KB of PERMANENT .bss even with the policy DISABLED:
// static arrays are sized into the image whether or not the code path that
// fills them ever runs. The rule now is:
//   - every buffer over a few hundred bytes is a HEAP pointer, NULL until
//     something concrete decides it is needed (policy enabled AND actually
//     connecting; a session actually attached);
//   - the audit log has NO ram ring at all - see remote_audit.c, which
//     writes straight to its file;
//   - the log-history ring, the HTTP response frame and the cli.out/log
//     streaming scratch buffer are allocated once (at connect, or at session
//     attach) and freed on the matching teardown - never per frame, per the
//     earlier fragmentation review, and never permanently, per this one.
//
// A SECOND hardware run (booting the healthy non-remote image) measured
// heap low-water at 4,068 bytes during the installed.json re-hash alone -
// thinner than the connect-time largest-block check can see, because that
// check is sampled before the spike. So connecting (and allocating anything)
// is now also gated on heavy_work_now() (see that function below), not just
// on heap size - see remote_conn_task().
//
// A THIRD hardware run, once connected, measured low-water falling to
// 5,380 B after one `GET /api/files?...` over the http loopback tunnel plus
// `log 20`, while attached with no sync running - i.e. remote itself can be
// the spike. heavy_work_now() (below) is the gate on the way IN (don't
// connect/attach while something else is heavy); the buffer-park logic in
// remote_worker_task() is the mirror of that once a session IS attached -
// it can't refuse to exist, so it sheds its own big buffers instead.
//
// Everything else matches the §17a bench-spike findings: the WS event
// handler (client's own task) only ever does small bounded sends or hands a
// `cli`/`http` frame to the worker queue; the worker task is the only place
// esp_console_run()/esp_http_client run; the connect task owns backoff.
// ---------------------------------------------------------------------------
#include "sdkconfig.h"
#include "heapstat.h"

#if CONFIG_MM_REMOTE_SUPPORT

#include "remote.h"
#include "remote_router.h"
#include "remote_log.h"
#include "remote_audit.h"
#include "config.h"
#include "wifi.h"
#include "leds.h"
#include "needhelp.h"
#include "assets.h"        // assets_heavy_active() - see heavy_work_now()
#include "app.h"          // app_startup_checks_done/app_housekeeping_busy - see heavy_work_now()
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_console.h"
#include "esp_websocket_client.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "nvs.h"
#include "mbedtls/md.h"
#include "cJSON.h"

static const char *TAG = "remote";

// ---------------------------------------------------------------------------
// NVS: namespace "remote". secret (blob32) / url (string) / policy (u8,
// absent = unset).
// ---------------------------------------------------------------------------
#define NVS_NS        "remote"
#define SECRET_BYTES  32
#define URL_MAX       128

static uint8_t s_secret[SECRET_BYTES];
static bool    s_have_secret = false;
static char    s_url[URL_MAX] = "";

typedef enum { POLICY_UNSET = 0xFF, POLICY_OFF = 0, POLICY_ON = 1 } policy_t;

static policy_t nvs_policy_raw(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return POLICY_UNSET;
    uint8_t v = POLICY_UNSET;
    esp_err_t r = nvs_get_u8(h, "policy", &v);
    nvs_close(h);
    return (r == ESP_OK) ? (policy_t)v : POLICY_UNSET;
}

// Default when unset is DISABLED. The one exception: a freshly-provisioned
// device with a secret AND a url but no explicit switch yet - treated as ON,
// so leaving the workshop with real credentials doesn't need a second,
// easy-to-forget step.
static bool policy_enabled(void)
{
    policy_t p = nvs_policy_raw();
    if (p == POLICY_OFF) return false;
    if (p == POLICY_ON)  return true;
    return s_have_secret && s_url[0] != '\0';
}

static void load_creds(void)
{
    s_have_secret = false;
    s_url[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof(s_secret);
    if (nvs_get_blob(h, "secret", s_secret, &n) == ESP_OK && n == SECRET_BYTES) s_have_secret = true;
    size_t un = sizeof(s_url);
    if (nvs_get_str(h, "url", s_url, &un) != ESP_OK) s_url[0] = '\0';
    nvs_close(h);
    if (!s_url[0] && CONFIG_MM_REMOTE_DEFAULT_URL[0])
        snprintf(s_url, sizeof(s_url), "%s", CONFIG_MM_REMOTE_DEFAULT_URL);
}

#if CONFIG_MM_REMOTE_ALLOW_PLAIN_WS   // only the bench plain-ws:// check uses it
static bool host_is_private_or_loopback(const char *host, size_t n)
{
    if (n == 9 && strncmp(host, "localhost", 9) == 0) return true;
    unsigned a = 0, b = 0, c = 0, d = 0;
    char buf[64];
    if (n >= sizeof(buf)) return false;
    memcpy(buf, host, n); buf[n] = '\0';
    if (sscanf(buf, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255) return false;
    if (a == 127) return true;
    if (a == 10)  return true;
    if (a == 192 && b == 168) return true;
    if (a == 172 && b >= 16 && b <= 31) return true;
    return false;
}
#endif

#if CONFIG_MM_REMOTE_DEBUG_JOB_HEAP_MIN
// The heap-caps local-minimum monitor is one global, and a job's pre-run
// audit happens INSIDE that job's monitoring window. So audit_note() pauses
// the job's monitor, measures its own append, folds both minima into this
// carry, and resumes it; the worker reads min(carry, its own) at job end.
// Debug-only and approximate if the client task audits a refusal at the same
// moment (both touch the one global monitor).
static size_t s_job_min_carry = SIZE_MAX;
static bool   s_job_mon_active;
#endif

// audit_note(): a thin printf-style wrapper around remote_audit.c's
// append-only log (see remote_audit.h for why there is no RAM copy). Every
// routed command, refusal, proxied write and session start/end goes through
// here (docs/remote-support.md §10). Keep the format attribute directly above
// the function - anything between them steals it.
__attribute__((format(printf, 1, 2)))
static void audit_note(const char *fmt, ...)
{
    time_t now = time(NULL);
    struct tm tmv; localtime_r(&now, &tmv);
    char text[REMOTE_AUDIT_TEXT_MAX];
    va_list ap; va_start(ap, fmt); vsnprintf(text, sizeof(text), fmt, ap); va_end(ap);
#if CONFIG_MM_REMOTE_DEBUG_JOB_HEAP_MIN
    // Measure only: how long one append really takes, and how much heap it
    // dips, since a pre-run audit sits in front of every command.
    if (s_job_mon_active) {
        size_t m = heap_int_lowwater();
        if (m < s_job_min_carry) s_job_min_carry = m;
        heap_caps_monitor_local_minimum_free_size_stop();
    }
    size_t  audit_free0 = heap_int_free();
    bool    audit_mon   = heap_caps_monitor_local_minimum_free_size_start() == ESP_OK;
    int64_t audit_t0    = esp_timer_get_time();
#endif
    remote_audit_note_ts((int32_t)(now / 86400), (uint16_t)(tmv.tm_hour * 60 + tmv.tm_min), text);
#if CONFIG_MM_REMOTE_DEBUG_JOB_HEAP_MIN
    long long audit_ms = (long long)((esp_timer_get_time() - audit_t0) / 1000);
    long audit_ram = -1;
    if (audit_mon) {
        size_t m = heap_int_lowwater();
        heap_caps_monitor_local_minimum_free_size_stop();
        audit_ram = (long)audit_free0 - (long)m;
        if (s_job_mon_active && m < s_job_min_carry) s_job_min_carry = m;
    }
    if (s_job_mon_active) heap_caps_monitor_local_minimum_free_size_start();
    ESP_LOGI(TAG, "audit: %s (write %lld ms, ram %ld B)", text, audit_ms, audit_ram);
#else
    ESP_LOGI(TAG, "audit: %s", text);
#endif
}

// ---------------------------------------------------------------------------
// The one gate every heap-heavy remote.c decision goes through: don't open a
// new socket, don't hold an idle one, and don't take on new session work
// while any of the device's own big spikes are in flight.
//   - !app_startup_checks_done(): the boot-time check_for_updates()+
//     feedsync_tick() pair (main.c's network_task(), "startup" branch)
//     hasn't finished yet. A hardware run measured the installed.json
//     re-hash inside that pair alone taking heap low-water down to 4,068 B -
//     well under what a TLS handshake needs, and remote can be CONNECTED
//     before this pair even starts (measured: 7.9 s vs the startup check).
//   - app_housekeeping_busy(): the same pair running again on the periodic
//     housekeeping cycle (plus any ntp_sync() folded into it).
//   - assets_heavy_active(): assets.c's lock-depth counter, true for the
//     entire span EITHER of assets.c's or ota.c's heavy-work wrapper holds
//     assets_heavy_lock() (assets.h) - a pack sync, a manifest/OTA check
//     (including assets_sync_json()'s installed.json re-hash, which runs
//     INSIDE ota_update_from_manifest() before assets_sync_pack() is ever
//     reached), or both nested on the same task. Replaces the earlier
//     assets_sync_busy() || ota_check_busy() pair with the ONE signal that
//     actually matches the lock those wrappers already serialise on - those
//     two flags still exist (assets.c/ota.c) and are still reported in logs/
//     `remote status`, but remote.c no longer depends on them directly.
// ---------------------------------------------------------------------------
static bool heavy_work_now(void)
{
    return !app_startup_checks_done() || app_housekeeping_busy() || assets_heavy_active();
}

// ---------------------------------------------------------------------------
// Session state + the two buffers that live only as long as a session does.
// session_set()'s ordering is deliberate both ways: attaching allocates
// buffers and lights the indicator BEFORE authority is granted; detaching
// withdraws authority BEFORE the indicator goes out and only MARKS the
// buffers for freeing - the actual free happens on the worker task, between
// jobs, so a job that is mid-flight when a detach lands on the (different)
// event-handler task can never run against memory that was just freed out
// from under it.
// ---------------------------------------------------------------------------
static volatile bool s_session_active = false;
static int64_t       s_session_deadline_us = 0;
static volatile bool s_tail_on = false;
static uint32_t      s_tail_cursor = 0;

#define HTTP_HDR_MAX    96      // reserved prefix region inside s_http_frame
#define HTTP_RAW_MAX    8192    // raw response body cap, PROTOCOL.md (was 16384)

// HTTP_FRAME_MAX arithmetic - recomputed from the escaping logic, not
// guessed. It is HTTP_HDR_MAX + an escaped-body budget + a closing tail:
//   - closing tail: the longest suffix run_http_job() appends is
//     `","truncated":false}` = 20 bytes; http_evt()'s own `- 24` cap leaves
//     4 bytes of slack on top of that, unchanged here.
//   - escaped-body budget: NOT sized for the full 6x worst case a run of
//     control bytes could produce (json_escape_into() turns each byte < 0x20
//     into `\u00XX`, 6 chars) - that would need HTTP_RAW_MAX*6 = 49,152 bytes
//     for the body alone, which would defeat the point of shrinking this
//     buffer. http_evt()/json_escape_into() already truncate cleanly
//     (truncated:true) if a response needs more room than it's given, so a
//     real response (portal.c's own JSON bodies: mostly printable ASCII,
//     occasional `\"`/`\n`) never has to hit that path. The previous sizing
//     (16384 raw / 20480 frame) worked out to a ~1.243x escape margin
//     (20480 - 96 - 24 = 20360; 20360/16384 ≈ 1.243). That is too tight for
//     the responses this channel actually carries: every portal /api/* body
//     is JSON, and every `"` in it becomes `\"` - a /api/files listing is
//     ~20% quotes, so a near-cap listing would hit truncated:true and the
//     console would get unparseable JSON. Budget 1.5x instead:
//     8192 * 1.5 = 12288 escaped + 96 hdr + 24 closing = 12408, rounded up.
//     Costs ~2 KB more than 1.24x, and only while a session is attached.
#define HTTP_FRAME_MAX  12416   // = 96 (hdr) + 12288 (escaped body, 1.5x raw) + 32 (closing + slack)
#define STREAM_FRAME_MAX 2200   // cli.out / log chunk frames

static char *s_http_frame   = NULL;   // session-lifetime; NULL when no session
static char *s_stream_frame = NULL;   // ditto
static volatile bool s_free_session_buffers_pending = false;

// Set whenever remote.c itself tore the socket down (a session attached or
// not) because heavy work started - see worker_heavy_work_teardown() below.
// Read by ws_event_handler()'s DISCONNECTED/CLOSED case so our own
// esp_websocket_client_stop()/_destroy() doesn't also schedule a fast
// reconnect; remote_conn_task()'s normal (gated) connect path brings the
// socket back once heavy work ends.
static volatile bool s_parked_for_heavy_work = false;

// Real mutual exclusion over s_client's entire lifecycle (create/start/stop/
// destroy/NULL-assign) - a flag handshake (an earlier version of this file
// used s_connecting) cannot fix this: the worker's flag CHECK and the conn
// task's flag SET-then-touch-s_client aren't atomic with each other, so no
// ordering of flag writes closes the window where both tasks read a client
// pointer the other is about to free. This is that window's actual lock.
// Created in remote_start(), before either task exists.
//
// Three rules, together the whole discipline:
//   1. remote_conn_task never holds it across a blocking wait - not the
//      reconnect backoff (vTaskDelay before taking it), not anything else.
//      It takes the lock only around "re-check state, then start/init the
//      client, then re-check and tear down if heavy work won the race" -
//      bounded, near-synchronous work (esp_websocket_client_start() hands
//      off to the client's own task rather than blocking for the handshake).
//   2. ws_event_handler (the client's OWN task) NEVER takes it, under any
//      circumstance - see that function's own comment for why: it would
//      deadlock against esp_websocket_client_stop(), which blocks until
//      THAT task exits.
//   3. The worker holds it only for the narrow stop/destroy/NULL/ring-free
//      span inside worker_heavy_work_teardown() - session teardown (which
//      never touches s_client) happens before/without it.
static SemaphoreHandle_t s_client_lock = NULL;

bool remote_session_active(void) { return s_session_active; }

static void tail_set(bool on);   // fwd decl

static bool alloc_session_buffers(void)
{
    s_http_frame   = heap_caps_malloc(HTTP_FRAME_MAX, MALLOC_CAP_8BIT);
    s_stream_frame = heap_caps_malloc(STREAM_FRAME_MAX, MALLOC_CAP_8BIT);
    if (s_http_frame && s_stream_frame) return true;
    free(s_http_frame); s_http_frame = NULL;
    free(s_stream_frame); s_stream_frame = NULL;
    return false;
}

// Only ever called from the worker task - see the header comment above.
static void free_session_buffers_now(void)
{
    free(s_http_frame);   s_http_frame = NULL;
    free(s_stream_frame); s_stream_frame = NULL;
}

static void session_set(bool on, const char *why)
{
    if (on) {
        if (heavy_work_now()) {
            audit_note("session attach refused: device busy: sync in progress");
            return;   // caller (handle_frame) still owes an ack - see there
        }
        if (!alloc_session_buffers()) {
            ESP_LOGE(TAG, "session buffer allocation failed (largest block %u)",
                     (unsigned)heap_int_largest());
            audit_note("session attach refused: low memory");
            return;
        }
        leds_set_remote_indicator(true);
        s_session_active = true;
        audit_note("session attached (%s)", why ? why : "server");
    } else {
        bool was_active = s_session_active;
        s_session_active = false;
        leds_set_remote_indicator(false);
        tail_set(false);
        if (was_active) s_free_session_buffers_pending = true;
        audit_note("session detached (%s)", why ? why : "server");
    }
}

// ---------------------------------------------------------------------------
// Transport state
// ---------------------------------------------------------------------------
static esp_websocket_client_handle_t s_client = NULL;
static char     s_device_id[8] = "";
static char     s_uri[URL_MAX + 32];
static bool     s_authed = false;
static bool     s_use_tls = true;
static bool     s_ready_to_connect = false;   // creds/URI valid; the supervisor + conn_task do the rest
static int64_t  s_backoff_ms = 1000;
static volatile bool s_reconnect_now = false;

// ---------------------------------------------------------------------------
// Task lifecycle - see the big comment above remote_worker_task() for the
// full state machine. Summary of the fields:
//   - s_worker_task_handle / s_conn_task_handle: NULL whenever that task does
//     not exist (never created yet, or fully exited). Only ever WRITTEN by
//     the supervisor (on create) or by the task's own exit act (on delete,
//     via task_exit_now()) - never by any other task.
//   - s_worker_alive / s_conn_alive: true from very early in each task's own
//     startup until its own exit act clears it, PAIRED with the handle-NULL
//     write under s_client_lock (see task_exit_now()). This is the field
//     remote_heavy_work_begin() and the supervisor actually trust - a task
//     handle can look non-NULL for a moment after vTaskDelete(NULL) because
//     that call only MARKS the task for deletion; the idle task frees the
//     TCB/stack later (prvCheckTasksWaitingTermination), so a bare handle
//     check is not proof the RAM is back yet, and eTaskGetState() on a
//     handle that might already be reclaimed is undefined - these two flags
//     are what avoid both problems.
// ---------------------------------------------------------------------------
static TaskHandle_t   s_worker_task_handle = NULL;
static TaskHandle_t   s_conn_task_handle   = NULL;
static volatile bool  s_worker_alive = false;
static volatile bool  s_conn_alive   = false;

// True from the moment the supervisor decides to create a pair (still under
// s_client_lock, before either xTaskCreate() call) until both handles are
// assigned. Closes a real gap the alive flags alone don't: xTaskCreate()
// hands back a handle to the CALLER synchronously, but a task only sets its
// OWN alive flag once it actually runs - and the supervisor runs on the
// esp_timer task at priority 22, while worker/conn run at priority 5, so
// there is a real window, not just a theoretical one, where a handle exists,
// the task hasn't run yet, and neither alive flag is set. Without this flag,
// locked_idle() could see "no client, no session, both alive flags false"
// and declare idle DURING that exact window.
static volatile bool s_tasks_creating = false;
// Set when the supervisor wanted to clear s_tasks_creating but the 0-tick
// lock take failed (contended by a task's own exit act, or by
// remote_heavy_work_begin()'s poll) - serviced at the top of the next tick.
// s_tasks_creating itself stays true the whole time, so nothing can be
// fooled into treating the pair as idle while this is pending.
static volatile bool s_tasks_creating_clear_pending = false;

// The supervisor: one periodic esp_timer, created once in remote_start() and
// never destroyed. Runs on the shared esp_timer task - see its own comment
// for the hard constraints that follow from that (no blocking, no TLS/client
// calls, at most one short log per state change).
static esp_timer_handle_t s_supervisor_timer = NULL;
static int64_t  s_supervisor_backoff_until_us = 0;   // set on a failed xTaskCreate; the supervisor retries after this
static volatile bool s_startup_abort = false;         // told to a freshly-created worker when its paired conn task failed to create

// docs/remote-support.md §13/§17 measurement aid: how many times the
// supervisor has (re)created the task pair, and the smallest largest-free-
// block reading ever seen right after a recreate - `remote` prints both, so
// a hardware run can tell whether repeated create/delete cycles are
// fragmenting the heap over time instead of just checking one cycle.
static uint32_t s_task_cycle_count = 0;
static uint32_t s_min_largest_after_recreate = 0xFFFFFFFFu;
// The "before" heap reading for the CURRENT cycle, taken on the supervisor
// (timer task) right before creating the worker - logged, with the "after"
// reading, on the WORKER task's own first pass instead of here, so the
// supervisor itself never prints a six-number heap line (see the RAM round's
// fix-round item D: the esp_timer task's own stack is small and this is not
// where a multi-line log belongs).
static unsigned s_cycle_heap_before = 0;
static unsigned s_cycle_blk_before  = 0;
static unsigned s_cycle_lw_before   = 0;

#define BACKOFF_MIN_MS   1000
#define BACKOFF_MAX_MS 120000

// ---------------------------------------------------------------------------
// Two families of outbound frame, split by which task may call them - see
// ws_event_handler's own comment and s_client_lock's own comment for why
// this split exists at all (the client task can never take s_client_lock;
// the worker task must, because the conn task's reconnect branch can
// stop/destroy s_client concurrently and a bare, unlocked read/write of it
// from the worker would race that exactly the way this file's other
// s_client_lock uses are meant to prevent).
//
// worker_send_text()/worker_send_json(): ONLY from the worker task. Takes
// s_client_lock briefly (200 ms budget - this must never be the reason a
// job or status update stalls the worker noticeably) around the actual
// write, and only sends when the client is live AND authed. Returns
// whether the frame actually went out; a dropped frame is fine as-is - the
// DO/console side already time out a missing reply on their own, and
// nothing on the device depends on one of these sends succeeding.
//
// evt_send_json(): ONLY from the ws client's own task (ws_event_handler,
// and everything handle_frame calls synchronously from it - hello,
// auth.response, and every direct reply handle_frame sends without going
// through the job queue). MUST NEVER take s_client_lock - see
// ws_event_handler's own comment for the deadlock this would cause against
// esp_websocket_client_stop().
// ---------------------------------------------------------------------------
static bool worker_send_text(const char *buf, size_t len)
{
    if (!buf || !len) return false;
    if (xSemaphoreTake(s_client_lock, pdMS_TO_TICKS(200)) != pdTRUE) return false;
    bool sent = false;
    if (s_client && s_authed && esp_websocket_client_is_connected(s_client)) {
        esp_websocket_client_send_text(s_client, buf, len, pdMS_TO_TICKS(2000));
        sent = true;
    }
    xSemaphoreGive(s_client_lock);
    return sent;
}

static bool worker_send_json(cJSON *obj)
{
    char *s = cJSON_PrintUnformatted(obj);
    bool sent = false;
    if (s) {
        sent = worker_send_text(s, strlen(s));
        cJSON_free(s);
    }
    cJSON_Delete(obj);
    return sent;
}

static void evt_send_json(cJSON *obj)
{
    char *s = cJSON_PrintUnformatted(obj);
    if (s) {
        esp_websocket_client_send_text(s_client, s, strlen(s), pdMS_TO_TICKS(2000));
        cJSON_free(s);
    }
    cJSON_Delete(obj);
}

// Small fixed-buffer JSON-string escaper shared by the two streamed senders
// below and by the HTTP response builder. Truncates rather than overflowing.
static size_t json_escape_into(char *dst, size_t dst_cap, size_t dst_used,
                               const char *data, size_t len, bool *truncated)
{
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)data[i];
        char one[8]; const char *esc = NULL;
        switch (c) {
        case '"':  esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\n': esc = "\\n";  break;
        case '\r': esc = "\\r";  break;
        case '\t': esc = "\\t";  break;
        default:
            if (c < 0x20) { snprintf(one, sizeof(one), "\\u%04x", c); esc = one; }
        }
        size_t elen = esc ? strlen(esc) : 1;
        if (dst_used + elen >= dst_cap) { if (truncated) *truncated = true; break; }
        if (esc) memcpy(dst + dst_used, esc, elen);
        else     dst[dst_used] = (char)c;
        dst_used += elen;
    }
    return dst_used;
}

// Fixed JSON punctuation is copied VERBATIM (never through json_escape_into,
// which exists only for untrusted chunk content - running it over literal
// text like `"chunk":"` would double-escape the quotes already in it).
static size_t append_literal(char *dst, size_t cap, size_t used, const char *lit, size_t litlen)
{
    size_t room = (used < cap) ? (cap - used) : 0;
    if (litlen > room) litlen = room;
    if (litlen) memcpy(dst + used, lit, litlen);
    return used + litlen;
}

// WORKER task only (fopencookie'd stdout during run_cli_job()).
static void send_cli_out(int seq, const char *chunk, size_t len)
{
    if (!len || !s_stream_frame) return;
    char prefix[40];
    int plen = snprintf(prefix, sizeof(prefix), "{\"t\":\"cli.out\",\"seq\":%d,\"chunk\":\"", seq);
    if (plen < 0) return;
    size_t n = append_literal(s_stream_frame, STREAM_FRAME_MAX, 0, prefix, (size_t)plen);
    n = json_escape_into(s_stream_frame, STREAM_FRAME_MAX, n, chunk, len, NULL);
    if (n < STREAM_FRAME_MAX - 3) { s_stream_frame[n++] = '"'; s_stream_frame[n++] = '}'; }
    worker_send_text(s_stream_frame, n);
}

// WORKER task only (the tail pump, in remote_worker_task()'s own loop).
static void send_log_chunk(const char *chunk, size_t len)
{
    if (!len || !s_stream_frame) return;
    static const char pre[] = "{\"t\":\"log\",\"chunk\":\"";
    size_t n = append_literal(s_stream_frame, STREAM_FRAME_MAX, 0, pre, sizeof(pre) - 1);
    n = json_escape_into(s_stream_frame, STREAM_FRAME_MAX, n, chunk, len, NULL);
    if (n < STREAM_FRAME_MAX - 3) { s_stream_frame[n++] = '"'; s_stream_frame[n++] = '}'; }
    worker_send_text(s_stream_frame, n);
}

// Called from BOTH tasks (the worker's own 60 s heartbeat; handle_frame's
// auth-ok reply, on the ws client task) - `from_worker` picks the matching
// unlocked/locked sender. See worker_send_json()/evt_send_json() above.
static void send_status(bool from_worker)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "t", "status");
    cJSON_AddStringToObject(o, "fw", FW_VERSION);
    cJSON_AddNumberToObject(o, "up", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(o, "help", (double)needhelp_why());
    cJSON_AddNumberToObject(o, "heap", (double)heap_int_free());
    cJSON_AddNumberToObject(o, "blk", (double)heap_int_largest());
    cJSON_AddNumberToObject(o, "lw", (double)heap_int_lowwater());
    cJSON_AddBoolToObject(o, "session", s_session_active);
    cJSON_AddBoolToObject(o, "busy", heavy_work_now());   // console: "Device busy: sync in progress"
    if (from_worker) worker_send_json(o); else evt_send_json(o);
}

// Called from BOTH tasks (the worker's own teardown/session-expiry; handle_frame's
// attach/detach handling, on the ws client task) - see send_status() above.
static void send_session_ack(bool from_worker, bool attached, const char *reason)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "t", "session.ack");
    cJSON_AddStringToObject(o, "state", attached ? "attached" : "detached");
    if (reason) cJSON_AddStringToObject(o, "reason", reason);
    if (from_worker) worker_send_json(o); else evt_send_json(o);
}

// Called from BOTH tasks (run_cli_job()'s own result, on the worker;
// enqueue_or_refuse()'s and handle_frame's "busy"/job-alloc-failed
// refusals, on the ws client task) - see send_status() above.
static void send_cli_end(bool from_worker, int seq, int rc, bool truncated, const char *reason)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "t", "cli.end");
    cJSON_AddNumberToObject(o, "seq", seq);
    cJSON_AddNumberToObject(o, "rc", rc);
    cJSON_AddBoolToObject(o, "truncated", truncated);
    if (reason) cJSON_AddStringToObject(o, "reason", reason);
    if (from_worker) worker_send_json(o); else evt_send_json(o);
}

// CLIENT task only (handle_frame's log.tail branch - there is no worker-side
// caller).
static void send_log_tail_ack(bool on, const char *reason)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "t", "log.tail.ack");
    cJSON_AddBoolToObject(o, "on", on);
    if (reason) cJSON_AddStringToObject(o, "reason", reason);
    evt_send_json(o);
}

// Small, infrequent refusals (no session / not allowed / busy) - a short
// literal string body, so cJSON's own copy costs nothing worth avoiding.
// Called from BOTH tasks - see send_cli_end() above; same split for the
// same reasons (run_http_job() on the worker; enqueue_or_refuse()/
// handle_frame's job-alloc-failed refusals on the ws client task).
static void send_http_res_small(bool from_worker, int seq, int status, const char *body)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "t", "http.res");
    cJSON_AddNumberToObject(o, "seq", seq);
    cJSON_AddNumberToObject(o, "status", status);
    cJSON_AddStringToObject(o, "ct", "text/plain");
    cJSON_AddStringToObject(o, "body", body ? body : "");
    cJSON_AddBoolToObject(o, "truncated", false);
    if (from_worker) worker_send_json(o); else evt_send_json(o);
}

static void tail_set(bool on)
{
    if (on == s_tail_on) return;
    s_tail_on = on;
    if (on) {
        s_tail_cursor = remote_log_cursor_now();
        esp_log_level_set("websocket_client", ESP_LOG_WARN);
        esp_log_level_set("transport_ws",     ESP_LOG_WARN);
        esp_log_level_set("transport_base",   ESP_LOG_WARN);
        esp_log_level_set("esp-tls",          ESP_LOG_WARN);
    } else {
        esp_log_level_set("websocket_client", ESP_LOG_INFO);
        esp_log_level_set("transport_ws",     ESP_LOG_INFO);
        esp_log_level_set("transport_base",   ESP_LOG_INFO);
        esp_log_level_set("esp-tls",          ESP_LOG_INFO);
    }
    audit_note("log tail %s", on ? "on" : "off");
}

// ---------------------------------------------------------------------------
// The verifier. ONE function, ONE call site. mbedTLS md, per PROTOCOL.md:
//   mac = lower-hex( HMAC-SHA256( key = secret, msg = "<nonce_hex>:<ID>" ) )
// ---------------------------------------------------------------------------
static bool compute_auth_response(const char *nonce_hex, char out_hex[65])
{
    if (!s_have_secret) return false;
    char msg[32 + 1 + sizeof(s_device_id)];
    snprintf(msg, sizeof(msg), "%s:%s", nonce_hex, s_device_id);
    unsigned char mac[32];
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!info) return false;
    if (mbedtls_md_hmac(info, s_secret, SECRET_BYTES, (const unsigned char *)msg, strlen(msg), mac) != 0)
        return false;
    static const char hexd[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { out_hex[i*2] = hexd[mac[i]>>4]; out_hex[i*2+1] = hexd[mac[i]&0x0F]; }
    out_hex[64] = '\0';
    return true;
}

// ---------------------------------------------------------------------------
// Job pool: ONE small fixed slot (kept `static` - the review's proof bar was
// "no remote symbol over 512 bytes in .bss", not just an aggregate budget,
// so this is sized and counted to clear that on its own). One slot is not a
// functional narrowing: the single worker task only ever runs one job at a
// time regardless of how many slots exist, and a second frame arriving
// before the first finishes already gets a spoken "busy" rather than
// queueing - PROTOCOL.md's per-seq request/response shape does not depend on
// more than one being in flight. `body` is a per-job heap pointer, sized to
// the actual request and freed by job_free() - a small, short-lived
// allocation for an interactive operator's own POST, not a standing buffer.
// Field widths follow real ceilings rather than round numbers: JOB_LINE_MAX
// covers "files rm " + fspath.h's FSPATH_REL_MAX (80) with room to spare;
// JOB_CT_MAX covers "application/x-www-form-urlencoded" (34 chars).
// ---------------------------------------------------------------------------
// JOB_TEARDOWN is a priority sentinel, not a pool job: remote_heavy_work_begin()
// (running on whatever task started the heavy work, never remote's own)
// pushes ONE static instance to the FRONT of s_job_q so the worker wakes
// immediately instead of on its 5 s idle timeout. See worker_heavy_work_teardown().
typedef enum { JOB_CLI, JOB_HTTP, JOB_TEARDOWN } job_kind_t;

#define JOB_LINE_MAX 110
#define JOB_PATH_MAX 100
#define JOB_CT_MAX   40
#define JOB_POOL_N   1

typedef struct {
    job_kind_t kind;
    int        seq;
    char       line[JOB_LINE_MAX];
    char       method[8];
    char       path[JOB_PATH_MAX];
    char       ct[JOB_CT_MAX];
    char      *body;       // heap, NULL if none
} job_t;

static job_t         s_job_pool[JOB_POOL_N];
static QueueHandle_t s_job_free_q = NULL;
static QueueHandle_t s_job_q      = NULL;

// Given by the worker once worker_heavy_work_teardown() finishes; taken (with
// a 2000 ms cap) by remote_heavy_work_begin() on the caller's task. A single
// static instance is fine: only one heavy-work episode is ever in flight at a
// time, because the callers (assets.c's/ota.c's sync wrappers, main.c's
// housekeeping) all run serially on the same network/syncing task.
static SemaphoreHandle_t s_teardown_done_sem = NULL;
static job_t             s_teardown_job;   // no pool slot - .kind is all the worker reads

static job_t *job_alloc(void)
{
    int idx;
    if (!s_job_free_q || xQueueReceive(s_job_free_q, &idx, 0) != pdTRUE) return NULL;
    job_t *j = &s_job_pool[idx];
    memset(j, 0, sizeof(*j));
    return j;
}

static void job_free(job_t *j)
{
    free(j->body); j->body = NULL;
    int idx = (int)(j - s_job_pool);
    xQueueSend(s_job_free_q, &idx, 0);
}

// --- CLI capture: fopencookie streaming stdout into send_cli_out(), bounded
// at 8 KB total, chunked as it's produced. No buffer of its own beyond the
// stdio 512-byte one - each chunk goes straight out over send_cli_out().
typedef struct { int seq; size_t total; bool truncated; } cli_cap_t;
#define CLI_CAP_MAX 8192

static ssize_t cli_cap_write(void *cookie, const char *data, size_t n)
{
    cli_cap_t *c = (cli_cap_t *)cookie;
    size_t take = n;
    if (c->total + take > CLI_CAP_MAX) { take = (c->total < CLI_CAP_MAX) ? (CLI_CAP_MAX - c->total) : 0; c->truncated = true; }
    if (take) { send_cli_out(c->seq, data, take); c->total += take; }
    return (ssize_t)n;
}
static int cli_cap_close(void *cookie) { (void)cookie; return 0; }

// Measurement (docs/remote-support.md §13/§14): one line per completed job
// so a hardware capture can say which command dipped the heap, not just that
// something did. Serial log only, deliberately NOT audit_note(): the audit is
// the household's record of who asked for what and what was refused - the
// request itself is audited before it runs - and heap numbers are
// diagnostics. Each audit append was measured at ~590 ms and ~7 K of
// filesystem buffers on magic2 (15 Sep), which this line used to add to
// every request.
static void log_job_done(const char *kind, const char *text)
{
    char snip[25];   // first 24 chars of the line/path + NUL
    snprintf(snip, sizeof(snip), "%s", text ? text : "");
    unsigned heap = (unsigned)heap_int_free();
    unsigned blk  = (unsigned)heap_int_largest();
    unsigned lw   = (unsigned)heap_int_lowwater();
    ESP_LOGI(TAG, "job done: %s %s heap free %u largest %u low-water %u", kind, snip, heap, blk, lw);
}

// OWNERSHIP: run_cli_job()/run_http_job() free their job themselves, with
// job_free() BEFORE the final reply (cli.end / http.res) goes out, on every
// path. The reply is the client's "done" signal - a console that sends its
// next request the moment it sees one used to land in the gap before the slot
// came back and get a spurious "busy" (seen on magic2, 15 Sep). Anything
// needed after the free is copied out first: once returned, the slot can be
// re-used (and memset) by the client task at any moment.
static void run_cli_job(job_t *j)
{
    int  seq = j->seq;
    char label[25];
    snprintf(label, sizeof(label), "%.24s", j->line);   // truncation intended; precision keeps -Wformat-truncation quiet

    if (!remote_session_active()) {
        audit_note("refused cli: no session");
        job_free(j);
        send_cli_end(true, seq, -1, false, "no session");
        return;
    }
    if (heavy_work_now()) {
        audit_note("refused cli: device busy: sync in progress");
        job_free(j);
        send_cli_end(true, seq, -1, false, "device busy: sync in progress");
        return;
    }
    if (!remote_router_cli_allowed(j->line)) {
        audit_note("refused cli: %s", j->line);
        job_free(j);
        send_cli_end(true, seq, -1, false, "not allowed");
        return;
    }
    audit_note("cli: %s", j->line);

    cli_cap_t cap = { .seq = seq };
    cookie_io_functions_t io = { .read = NULL, .write = cli_cap_write, .seek = NULL, .close = cli_cap_close };
    FILE *cap_f = fopencookie(&cap, "w", io);
    int rc = -1;
    if (cap_f) {
        setvbuf(cap_f, NULL, _IOFBF, 512);
        FILE *saved = stdout;
        stdout = cap_f;
        esp_console_run(j->line, &rc);
        fflush(cap_f);
        stdout = saved;
        fclose(cap_f);
    }
    job_free(j);   // the command has finished; nothing below reads the job
    // Fix-round item C: cheap re-check right before the send, not a retry or
    // an abort of the esp_console command that just ran (which already
    // completed by this point regardless) - if heavy work started while it
    // was running, the safety net is likely already tearing the socket down
    // (or about to), so building and sending this result is wasted work
    // under exactly the heap pressure this whole file exists to protect.
    // worker_send_text() would silently drop it anyway once the client is
    // gone, but skipping the attempt outright avoids the wasted formatting/
    // escaping work in the meantime.
    if (heavy_work_now()) {
        audit_note("cli result dropped: device busy: sync in progress");
        log_job_done("cli", label);
        return;
    }
    send_cli_end(true, seq, rc, cap.truncated, NULL);
    log_job_done("cli", label);
}

// --- HTTP loopback proxy ----------------------------------------------------
// PROTOCOL.md §11. Host is the device's own mDNS name (or the loopback
// address) - never an Origin header - so portal.c's write guard
// (write_allowed()/host_is_ours()) treats this exactly like a same-origin
// request; see host_is_ours() in portal.c. The response body is
// JSON-escaped DIRECTLY into the outgoing frame buffer as HTTP_EVENT_ON_DATA
// chunks arrive - one buffer, not a raw-body copy plus a second cJSON-
// escaped copy - with a reserved header region filled in and shifted into
// place once the real status code is known. GET /api/file and /api/name*
// never reach here: refused at the allowlist (remote_router.c), because this
// channel is text-only and was never meant to carry binary.
static size_t s_http_body_written;   // escaped bytes written into s_http_frame + HTTP_HDR_MAX
static size_t s_http_raw_count;      // raw (pre-escape) bytes seen, for the HTTP_RAW_MAX cap
static bool   s_http_truncated;

static esp_err_t http_evt(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA || !s_http_frame) return ESP_OK;
    size_t cap = HTTP_FRAME_MAX - HTTP_HDR_MAX - 24;   // room for the closing tail
    const char *data = (const char *)evt->data;
    size_t len = (size_t)evt->data_len;
    for (size_t i = 0; i < len && s_http_raw_count < HTTP_RAW_MAX; i++, s_http_raw_count++) {
        size_t before = s_http_body_written;
        s_http_body_written = json_escape_into(s_http_frame + HTTP_HDR_MAX, cap, before, data + i, 1, &s_http_truncated);
        if (s_http_body_written == before && !s_http_truncated) break;   // buffer full, escaper gave up silently otherwise
    }
    if (s_http_raw_count >= HTTP_RAW_MAX) s_http_truncated = true;
    return ESP_OK;
}

// Frees its own job before the final reply - see OWNERSHIP above run_cli_job().
static void run_http_job(job_t *j)
{
    int  seq = j->seq;
    char label[25];
    snprintf(label, sizeof(label), "%.24s", j->path);   // truncation intended (see run_cli_job)

    if (!remote_session_active()) {
        audit_note("refused http: no session");
        job_free(j);
        send_http_res_small(true, seq, 403, "no session");
        return;
    }
    if (heavy_work_now()) {
        audit_note("refused http: device busy: sync in progress");
        job_free(j);
        send_http_res_small(true, seq, 503, "device busy: sync in progress");
        return;
    }
    if (!remote_router_http_allowed(j->method, j->path)) {
        audit_note("refused http: %s %s", j->method, j->path);
        job_free(j);
        send_http_res_small(true, seq, 403, "not allowed");
        return;
    }
    audit_note(strcmp(j->method, "POST") == 0 ? "http write: %s %s" : "http: %s %s", j->method, j->path);

    char url[JOB_PATH_MAX + 24];
    snprintf(url, sizeof(url), "http://127.0.0.1%s", j->path);

    s_http_body_written = 0; s_http_raw_count = 0; s_http_truncated = false;

    esp_http_client_config_t cfg = {
        .url = url,
        .method = (strcmp(j->method, "POST") == 0) ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .event_handler = http_evt,
        .timeout_ms = 5000,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { job_free(j); send_http_res_small(true, seq, 500, "client init failed"); return; }

    const char *hn = wifi_hostname();
    char host_hdr[64];
    if (hn && hn[0]) snprintf(host_hdr, sizeof(host_hdr), "%s.local", hn);
    else             snprintf(host_hdr, sizeof(host_hdr), "127.0.0.1");
    esp_http_client_set_header(c, "Host", host_hdr);   // never an Origin header

    if (j->body) {
        const char *ct = j->ct[0] ? j->ct : "application/x-www-form-urlencoded";
        esp_http_client_set_header(c, "Content-Type", ct);
        esp_http_client_set_post_field(c, j->body, (int)strlen(j->body));
    }

    esp_err_t err = esp_http_client_perform(c);
    int status = (err == ESP_OK) ? esp_http_client_get_status_code(c) : 502;
    esp_http_client_close(c);       // no keep-alive to 127.0.0.1 - one socket, one request
    esp_http_client_cleanup(c);
    // The request (and j->body) is done with; the response lives in
    // s_http_frame, which the job never owned.
    job_free(j);

    if (!s_http_frame) { send_http_res_small(true, seq, 500, "no buffer"); return; }

    char hdr[HTTP_HDR_MAX];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "{\"t\":\"http.res\",\"seq\":%d,\"status\":%d,\"ct\":\"application/json\",\"body\":\"",
                        seq, status);
    if (hlen < 0) hlen = 0;
    if ((size_t)hlen > HTTP_HDR_MAX) hlen = HTTP_HDR_MAX;   // shouldn't happen; seq/status are small ints

    memmove(s_http_frame + hlen, s_http_frame + HTTP_HDR_MAX, s_http_body_written);
    memcpy(s_http_frame, hdr, (size_t)hlen);
    size_t total = (size_t)hlen + s_http_body_written;

    const char *suffix = s_http_truncated ? "\",\"truncated\":true}" : "\",\"truncated\":false}";
    size_t suflen = strlen(suffix);
    if (total + suflen < HTTP_FRAME_MAX) {
        memcpy(s_http_frame + total, suffix, suflen);
        total += suflen;
    }
    // Fix-round item C: same cheap re-check as run_cli_job(), same reasoning
    // - the HTTP fetch above already ran to completion (nothing here to
    // abort), but if heavy work started while it was in flight, sending this
    // now is likely wasted work against a socket that's already gone or
    // about to be.
    if (heavy_work_now()) {
        audit_note("http result dropped: device busy: sync in progress");
        log_job_done("http", label);
        return;
    }
    worker_send_text(s_http_frame, total);   // WORKER task (run_http_job)
    log_job_done("http", label);
}

// ---------------------------------------------------------------------------
// Full teardown for heavy work - the ONE routine, run only on the worker
// task (it owns the session/s_http_frame/s_stream_frame outright, and
// s_client for the narrow span it holds s_client_lock - see that variable's
// own comment for the three-rule discipline). Reached two ways:
//   - the fast path: a JOB_TEARDOWN sentinel jumped the queue because some
//     other task called remote_heavy_work_begin();
//   - the safety net: remote_worker_task()'s own per-loop poll, for heavy
//     work that started without going through that hook.
// Ordering matters both within (a) and across (a)-(d): authority (session)
// ends before the indicator goes dark (session_set's own job), which ends
// before the socket goes down, which ends before the log ring goes away -
// so nothing downstream ever runs against a resource that is already gone.
//
// This is also already the RAM-round's "free most recently allocated first"
// order, not just a safety order: at connect time, remote_log_alloc() runs
// BEFORE the client is created (see do_connect()), and the session buffers
// (if any) are allocated only later still, at session attach - so freeing
// session buffers (b), then the client (c), then the ring (d) frees the
// youngest allocation first and the oldest one last, the same shape as a
// stack unwinding. Nothing further to change here for that reason; noted so
// a future edit to either allocation order doesn't quietly break it.
// ---------------------------------------------------------------------------
static void worker_heavy_work_teardown(void)
{
    unsigned heap_before = (unsigned)heap_int_free();
    unsigned blk_before  = (unsigned)heap_int_largest();

    // Whether this call actually tore anything down, vs. a harmless no-op
    // (a JOB_TEARDOWN or safety-net pass landing after some other path -
    // the safety net, or another queued sentinel - already did the work).
    // Both no-ops and real teardowns must stay harmless either way; this is
    // purely about what the log below says, so field logs aren't
    // misleading about a run that did nothing.
    bool did_something = s_session_active;

    // (a) Session first, WITHOUT s_client_lock - this only touches session
    // state/buffers, which the worker owns outright and never shares with
    // the conn task. session_set(false, ...) drops authority, THEN the
    // indicator, THEN tail - see its own comment.
    if (s_session_active) {
        session_set(false, "device busy: sync in progress");   // audits "session detached (...)"
        send_session_ack(true, false, "device busy: sync in progress");   // WORKER, before s_client_lock is ever taken below
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    // (b) The two session-lifetime buffers. free() of a NULL pointer is a
    // no-op, so this is safe whether or not (a) ran. Still no lock needed -
    // worker-owned.
    free_session_buffers_now();

    // (c) The socket itself - the ONE thing genuinely shared with the conn
    // task, so this is the only part of the function that takes
    // s_client_lock. 1700 ms of the caller's 2 s budget: (a) above can cost
    // up to ~100 ms, leaving headroom for this wait plus the logging below.
    if (xSemaphoreTake(s_client_lock, pdMS_TO_TICKS(1700)) != pdTRUE) {
        // The conn task is still holding it (mid connect/reconnect setup,
        // or mid its own re-check teardown) past our budget - do NOT touch
        // s_client (we don't own it right now) and do NOT confirm.
        // remote_heavy_work_begin() then times out on its own 2 s wait, and
        // its caller (assets.c/ota.c/main.c) already treats that as "skip
        // this cycle, retry in 60 s".
        ESP_LOGW(TAG, "remote teardown not confirmed: client lock busy (connect in flight)");
        return;
    }
    // If s_client is still non-NULL, the conn task never got to it (or
    // finished setting it up before heavy work started) - tear it down:
    // stop AND destroy, never just stop, so the client's task/stack/tx-rx
    // buffers are actually given back, not just idled. If it's already
    // NULL, the conn task's own re-check teardown got there first - nothing
    // left to do here but the flags/ring below, a harmless no-op on top of
    // what that path already did.
    if (s_client) {
        did_something = true;
        esp_websocket_client_stop(s_client);
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
    }
    // s_parked_for_heavy_work keeps the DISCONNECTED/CLOSED handler from
    // fighting this (or the conn task's own equivalent) with a fast
    // reconnect; set unconditionally, same as the conn task's paths.
    s_parked_for_heavy_work = true;
    s_authed = false;
    remote_log_free();   // (d) the log ring, still under the lock
    xSemaphoreGive(s_client_lock);

    if (did_something) {
        unsigned heap_after = (unsigned)heap_int_free();
        unsigned blk_after   = (unsigned)heap_int_largest();
        unsigned lw          = (unsigned)heap_int_lowwater();
        ESP_LOGI(TAG, "remote torn down for heavy work: heap before free %u largest %u | "
                      "after free %u largest %u low-water %u",
                 heap_before, blk_before, heap_after, blk_after, lw);
        audit_note("remote torn down for heavy work: heap before free %u largest %u | "
                   "after free %u largest %u low-water %u",
                   heap_before, blk_before, heap_after, blk_after, lw);
    } else {
        // A second (or later) call landing after some other path already
        // tore everything down - harmless, but NOT worth an "I did
        // something" heap line: nothing here was freed, so before/after
        // numbers would just be noise dressed up as a real event. Debug
        // level only, not audited - there's nothing for the household to
        // see a record of.
        ESP_LOGD(TAG, "remote teardown: nothing live");
    }

    // (e) Confirm. Harmless to give with nobody waiting (the safety-net
    // path) - the count is drained by remote_heavy_work_begin()'s own
    // xSemaphoreTake(..., 0) before its next real wait.
    if (s_teardown_done_sem) xSemaphoreGive(s_teardown_done_sem);
}

// The pure locked test - "is there truly nothing left, including any task
// mid-exit or mid-CREATE". vTaskDelete(NULL) only MARKS a task for deletion
// (prvCheckTasksWaitingTermination on the idle task does the actual free) -
// so `!s_worker_alive && !s_conn_alive` alone is necessary but not
// sufficient; nor is `!s_worker_task_handle && !s_conn_task_handle` alone
// enough on its own, since a handle is assigned (by xTaskCreate's out-param,
// synchronously on the CALLER's task) before the new task has necessarily
// run even once to set its own alive flag - real on this device, since the
// supervisor runs on the esp_timer task at priority 22 and worker/conn run
// at priority 5. `s_tasks_creating` (set by the supervisor, under this same
// lock, before either xTaskCreate() call, cleared once both handles are
// assigned) is what closes that window. All six fields are read together,
// under one lock take, so this can never observe a half-exited or
// half-created pair as either fully gone or fully live.
//
// Returns false immediately (no wait, no log) when not idle, or when the
// lock itself is contended within `lock_wait` - callers decide what to do
// next either way. Never delays and never logs - see settle_after_exit()
// for the one-time settle+log a caller runs ONLY after this has gone from
// false to true (i.e. this call actually had to wait for something to
// exit), so a nested remote_heavy_work_begin() call that finds everything
// already idle on its very first check (the common case: an ota.c wrapper
// calling into its own nested assets_sync_pack() on the same task) never
// pays the settle delay or logs a redundant confirmation the outer call
// already made.
static bool locked_idle(TickType_t lock_wait)
{
    if (!s_client_lock) return true;   // remote never started at all
    if (xSemaphoreTake(s_client_lock, lock_wait) != pdTRUE) return false;
    bool idle = !s_client && !s_session_active
             && !s_worker_alive && !s_conn_alive
             && !s_worker_task_handle && !s_conn_task_handle
             && !s_tasks_creating;
    xSemaphoreGive(s_client_lock);
    return idle;
}

// Run EXACTLY ONCE per remote_heavy_work_begin() call, and only on the path
// where locked_idle() first turned true after having been false (a real
// teardown/exit was waited out) - never on the immediate-idle fast path.
// Gives the idle task a couple of ticks to actually reclaim an exited task's
// TCB/stack before logging the heap numbers this call is promising its
// caller, then logs how long the whole wait took, measured from
// `begin_start` (the tick remote_heavy_work_begin() itself was entered).
static void settle_after_exit(TickType_t begin_start)
{
    // Two 20 ms passes is comfortably inside the 5 s budget and is enough in
    // practice for the idle task to run at least once on a lightly loaded
    // device; it is a courtesy delay, not a guarantee, which is why the
    // heap numbers below are logged AFTER it, not assumed.
    vTaskDelay(pdMS_TO_TICKS(20));
    vTaskDelay(pdMS_TO_TICKS(20));

    unsigned elapsed_ms = (unsigned)((xTaskGetTickCount() - begin_start) * portTICK_PERIOD_MS);
    unsigned heap = (unsigned)heap_int_free();
    unsigned blk  = (unsigned)heap_int_largest();
    unsigned lw   = (unsigned)heap_int_lowwater();
    ESP_LOGI(TAG, "remote idle confirmed after %u ms - heap free %u largest %u low-water %u",
             elapsed_ms, heap, blk, lw);
}

// See remote.h. Runs on whatever task is about to start heavy work - never
// remote's own worker/conn tasks.
bool remote_heavy_work_begin(void)
{
    TickType_t begin_start = xTaskGetTickCount();   // for settle_after_exit()'s "after %u ms" log

    // Called from the worker task itself would deadlock: it would be
    // waiting on a confirmation only itself can give, from a job it can
    // never get around to running until this call returns. Refuse instead
    // of blocking - remote_router.c also keeps sync-media/update-check off
    // the remote CLI allowlist for exactly this reason (they'd always hit
    // this path and always time out).
    if (s_worker_task_handle && xTaskGetCurrentTaskHandle() == s_worker_task_handle) {
        ESP_LOGW(TAG, "remote_heavy_work_begin() called from remote's own worker task - refusing (would deadlock)");
        return false;
    }

    // The common case: nothing live to tear down (e.g. at boot, before the
    // first connect, a nested call from ota.c's wrapper into its own
    // assets_sync_pack() on the same task, or - now that both tasks exit for
    // the whole duration of heavy work - a SECOND heavy-work call arriving
    // while remote is already torn down from a first one) or remote support
    // was never started at all. No settle delay, no log - see
    // locked_idle()'s and settle_after_exit()'s own comments for why.
    if (locked_idle(pdMS_TO_TICKS(200))) return true;

    if (!s_job_q || !s_teardown_done_sem) return true;

    // STATE is the truth here; the semaphore is only a wake-up hint, never
    // the thing actually being waited for. An earlier version treated a
    // give as the confirmation itself and lost it in exactly the case a
    // hardware run hit: the worker's own per-loop safety net can tear
    // things down (and give) between this drain and the queued
    // JOB_TEARDOWN even being looked at, so that give landed before/around
    // the drain and was eaten - the queued sentinel then ran as a genuine
    // no-op and gave a SECOND time, after this function had already timed
    // out on the first (lost) one. Polling state directly - under
    // s_client_lock, the same way locked_idle() does - can't lose an edge
    // the way a semaphore give can: it's either true right now or it isn't,
    // whichever task most recently made it so.
    xSemaphoreTake(s_teardown_done_sem, 0);   // drain any stale give - a hint only now, see above
    job_t *pj = &s_teardown_job;
    s_teardown_job.kind = JOB_TEARDOWN;
    if (xQueueSendToFront(s_job_q, &pj, 0) != pdTRUE) {
        // Not fatal any more: a full queue (despite the +1 headroom in
        // remote_start() - shouldn't happen) just means this particular
        // request didn't get queued, but the worker's own safety-net poll
        // still tears down on its own cadence regardless of whether a
        // JOB_TEARDOWN is sitting in the queue - so the wait loop below
        // still has something to wait FOR. Logged as info, not a warning:
        // nothing has failed yet.
        ESP_LOGI(TAG, "remote teardown request not queued (job queue full) - waiting on state instead");
    }

    // Nudge both tasks awake immediately, under the lock, rather than
    // waiting for the queued sentinel alone: the conn task's own waits
    // (connect-defer, reconnect backoff, its idle loop delay - see
    // remote_conn_task()) are ulTaskNotifyTake()s precisely so this can cut
    // them short instead of leaving it to a poll interval. The worker wakes
    // from the queued JOB_TEARDOWN directly (xQueueSendToFront() unblocks a
    // task waiting in xQueueReceive() immediately on its own), so this give
    // is a secondary, harmless nudge for it - see remote_worker_task()'s own
    // comment on why it also consumes a pending notify each pass.
    if (xSemaphoreTake(s_client_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (s_worker_task_handle) xTaskNotifyGive(s_worker_task_handle);
        if (s_conn_task_handle)   xTaskNotifyGive(s_conn_task_handle);
        xSemaphoreGive(s_client_lock);
    }

    // Elapsed time, not an absolute deadline: `now >= deadline` misreads a
    // deadline that wrapped past zero (xTaskGetTickCount() wraps ~49.7 days
    // at 1 kHz) as already passed. Unsigned subtraction survives the wrap.
    //
    // Budget raised from 2000 to 5000 ms (fix-round item C): 2 s was tight
    // against worker_send_text()'s own up-to-2000 ms session.ack send
    // timeout PLUS a short CLI job that might be mid-flight when the
    // teardown sentinel is queued - both can legitimately eat into this
    // wait before the worker even reaches the teardown call.
    TickType_t start = xTaskGetTickCount();
    const TickType_t budget = pdMS_TO_TICKS(5000);
    for (;;) {
        // Torn down, by whichever path got there first (the queued
        // sentinel, or the safety net), AND both tasks have made it to
        // their own exit act (or never existed) - that's the actual
        // condition this function exists to guarantee, not "did I
        // personally see a give". If the worker's own teardown instead
        // bailed because s_client_lock was busy (a connect in flight - see
        // worker_heavy_work_teardown()'s own comment), s_client is still
        // non-NULL here, locked_idle() returns false, and this loop
        // correctly keeps waiting until the deadline rather than declaring
        // success early.
        if (locked_idle(pdMS_TO_TICKS(50))) {
            settle_after_exit(begin_start);   // ran the wait loop at least once - a real exit happened, see its own comment
            return true;
        }
        TickType_t elapsed = xTaskGetTickCount() - start;   // unsigned subtraction survives the wrap
        if (elapsed >= budget) break;
        TickType_t left = budget - elapsed;
        // Sleep on the semaphore rather than spin: a give wakes this
        // immediately for the common case, but never trusted on its own -
        // the next loop pass re-checks state regardless. Re-checks at
        // least every 100 ms even with no give at all, so a give that
        // still gets lost to some future interleaving can't stall this
        // past a bounded, short re-poll.
        xSemaphoreTake(s_teardown_done_sem, left < pdMS_TO_TICKS(100) ? left : pdMS_TO_TICKS(100));
    }
    ESP_LOGW(TAG, "remote teardown not confirmed within 5 s");
    return false;
}

// ---------------------------------------------------------------------------
// TASK LIFECYCLE - both remote_worker_task and remote_conn_task are now
// short-lived: created together by remote_supervisor_cb() only when a
// connection is wanted and heavy work is clear, and self-deleted together
// (independently, each via its own call below) the moment heavy work starts.
// This is the RAM round: while remote is enabled but not connected, and
// during any heavy_work_now() span, NEITHER task exists and their 8192+4096
// byte stacks are given back, not just their buffers/client/ring (which were
// already freed on every heavy-work teardown before this round).
//
// State machine, per task:
//   NOT CREATED -> (supervisor) -> ALIVE, running its normal loop
//   ALIVE -> (this task's own loop notices heavy_work_now() && !s_client &&
//             !s_session_active) -> EXITING (task_exit_now(): log, clear
//             this task's own handle+alive flag together under
//             s_client_lock, vTaskDelete(NULL)) -> NOT CREATED (once the
//             idle task reclaims the TCB/stack - see locked_idle()/
//             settle_after_exit()). The worker has a second, independent
//             trigger for the same EXITING act: s_startup_abort, checked
//             every pass through its loop (not just at entry - see B in the
//             fix-round notes), for the rollback path where the supervisor
//             created this task but its paired conn task then failed.
//
// Rules that keep this safe:
//   - Only the supervisor ever WRITES a handle from NULL to non-NULL
//     (xTaskCreate's out-param). Only a task's own task_exit_now() call ever
//     writes its own handle back to NULL - never one task deleting another.
//   - A task only reaches its exit check with NO lock held, s_client == NULL,
//     the log ring freed, and !s_session_active - task_exit_now() re-checks
//     this and ESP_LOGE (not abort - field device) if it's ever violated.
//   - remote_log_exclude_task(): the worker sets it to its OWN handle as the
//     very first thing it does (not the supervisor, not do_connect() - a
//     deleted TCB's address can be reused by an unrelated task, so the
//     exclusion must always name either the CURRENT worker or nobody) and
//     clears it to NULL as the last thing it does before exiting.
//   - remote_heavy_work_begin() and the supervisor both gate on
//     s_worker_alive/s_conn_alive AND s_worker_task_handle/s_conn_task_handle
//     AND s_tasks_creating together (see locked_idle()), never on a bare
//     handle-non-NULL check and never on eTaskGetState() - a handle can be
//     non-NULL for a little while after vTaskDelete(NULL) without the RAM
//     actually being back yet, and can ALSO be non-NULL before the task it
//     names has run even once to set its own alive flag.
//   - The supervisor resets s_job_q/s_job_free_q under s_client_lock before
//     creating a new worker (see remote_supervisor_cb()), so a leftover
//     JOB_TEARDOWN sentinel from the outgoing generation can never reach the
//     new one; enqueue_or_refuse() also refuses outright whenever
//     !s_worker_alive, as a second, independent guard.
// ---------------------------------------------------------------------------
// `why` names the path that got here, for the log only: most exits are
// heavy work, but the startup-abort and lone-conn exits are not.
static void task_exit_now(TaskHandle_t *self_handle, volatile bool *self_alive, const char *name, const char *why)
{
    if (s_client || s_session_active || remote_log_allocated()) {
        ESP_LOGE(TAG, "%s exiting with something still live (client=%p session=%d ring=%d) - should never happen",
                 name, (void *)s_client, (int)s_session_active, (int)remote_log_allocated());
    }
    unsigned heap = (unsigned)heap_int_free();
    unsigned blk  = (unsigned)heap_int_largest();
    unsigned lw   = (unsigned)heap_int_lowwater();
    ESP_LOGI(TAG, "%s: exiting (%s) - heap free %u largest %u low-water %u", name, why, heap, blk, lw);

    // Both writes must land together - see locked_idle()'s own comment for
    // why a caller polling these fields needs to see them change atomically
    // with each other, not handle-NULL one tick and alive-false the next.
    if (xSemaphoreTake(s_client_lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        *self_handle = NULL;
        *self_alive  = false;
        xSemaphoreGive(s_client_lock);
    } else {
        // Should never happen at this point (no other task has a reason to
        // hold the lock for 200 ms here) - fall back to an unlocked write
        // rather than get stuck exiting: a stuck exit defeats the entire
        // point of this round, and a narrow, theoretical ordering gap here
        // is a smaller risk than that.
        ESP_LOGW(TAG, "%s: exit lock contended - clearing state unlocked", name);
        *self_handle = NULL;
        *self_alive  = false;
    }
    vTaskDelete(NULL);   // never returns
}

// ---------------------------------------------------------------------------
// The worker task: the only place esp_console_run()/esp_http_client run, the
// 60 s status heartbeat, the 250 ms live-log-tail pump, the session-TTL
// watchdog, the deferred session-buffer free, and heavy-work teardown (the
// JOB_TEARDOWN fast path above, plus a per-loop safety net for heavy work
// that started without it).
//
// A NOTE ON SENDS FROM THIS TASK: run_cli_job(), run_http_job(), send_status()
// and the session-deadline/tail code below all send through worker_send_json()/
// worker_send_text() (see their own comment, above send_status()) - never
// evt_send_json(), and never a bare esp_websocket_client_send_text(). That
// means every one of these sends takes s_client_lock itself, briefly, so
// they can't race the conn task's reconnect branch stopping/destroying
// s_client out from under them - including the case that used to be an open
// gap here: a job dequeued just before a disconnect, which still sends its
// "no session" refusal (job processing runs unconditionally, ABOVE the
// `if (!s_authed) continue;` guard below) even after ws_event_handler has
// already ended the session and armed a reconnect the conn task may act on
// around the same moment. worker_send_json()'s own s_client/s_authed check
// (under the lock) also means that particular refusal now silently drops
// rather than sending on a dead connection - fine, per its own comment: the
// DO/console already time out a missing reply.
// ---------------------------------------------------------------------------
// One live-log-tail pass: read what's new in the ring since s_tail_cursor and
// send it. A separate noinline function so its buffers exist only while it
// runs - GCC sizes a function's frame once at entry, block-scoped arrays
// included, so inside remote_worker_task() these ~2.1 K sat under every job
// the worker ran (worker headroom was 3,076 B after `audit`, 16 Sep).
static __attribute__((noinline)) void tail_pump_once(void)
{
    char chunk[2048];
    uint32_t newcur; size_t dropped;
    size_t n = remote_log_read(s_tail_cursor, chunk, sizeof(chunk), &newcur, &dropped);
    s_tail_cursor = newcur;
    if (dropped) {
        char note[48];
        int dn = snprintf(note, sizeof(note), "[... %u bytes dropped]\n", (unsigned)dropped);
        send_log_chunk(note, (size_t)dn);
    }
    if (n) send_log_chunk(chunk, n);
}

static void remote_worker_task(void *arg)
{
    (void)arg;
    // FIRST statement, always - see the TASK LIFECYCLE comment above for why
    // this can't be done by the supervisor or by do_connect() instead.
    remote_log_exclude_task((void *)xTaskGetCurrentTaskHandle());
    s_worker_alive = true;

    // Fix-round item D: the supervisor (esp_timer task) records only the
    // "before" heap numbers and a bare cycle number (s_cycle_heap_before/
    // s_cycle_blk_before/s_cycle_lw_before, s_task_cycle_count - see
    // remote_supervisor_cb()); the full six-number before/after line is
    // logged HERE, on the worker's own task, on its very first pass, so the
    // small esp_timer task never carries a multi-line log.
    ESP_LOGI(TAG, "remote worker: task pair created (cycle %u) - heap before free %u largest %u low-water %u | "
                  "after free %u largest %u low-water %u",
             (unsigned)s_task_cycle_count, s_cycle_heap_before, s_cycle_blk_before, s_cycle_lw_before,
             (unsigned)heap_int_free(), (unsigned)heap_int_largest(),
             (unsigned)heap_int_lowwater());

    int64_t next_status_us = 0;
    int64_t next_tail_us   = 0;

    for (;;) {
        // Checked every pass, not just at entry (fix-round item B): a stale
        // s_startup_abort from an earlier generation can never survive into
        // this one (the supervisor clears it, under s_client_lock, before
        // creating a new generation - see remote_supervisor_cb()), and a
        // genuine one set AFTER this task already passed an entry-only check
        // would otherwise be missed for a whole idle cycle - a real risk on
        // this dual-core part, where the supervisor runs on the OTHER core
        // (esp_timer task) and can finish its own conn-create failure and
        // set this flag while this task is already past a one-time check.
        if (s_startup_abort) {
            // The supervisor created this task but then failed to create its
            // paired conn task (OOM, or CONFIG_MM_REMOTE_TEST_FAIL_CONN_CREATE
            // exercising this path on the bench) - rather than have the
            // supervisor vTaskDelete() a task it didn't create the exit act
            // for (see the TASK LIFECYCLE rule: only a task deletes itself),
            // this task exits itself, through the exact same paired-clear
            // act every other exit uses.
            s_startup_abort = false;
            remote_log_exclude_task(NULL);
            task_exit_now(&s_worker_task_handle, &s_worker_alive, "worker", "conn create failed");
        }

        job_t *j = NULL;
        // A short 250 ms receive timeout, not the earlier 5000 ms (fix-round
        // item C) - FreeRTOS has no single primitive to wait on a queue AND
        // a task notification together, so rather than build one, this task
        // polls both on a short, cheap cadence (the same one the tail pump
        // below already uses). A queued JOB_TEARDOWN still wakes this
        // immediately on its own regardless of the timeout
        // (xQueueSendToFront() unblocks a task already waiting in
        // xQueueReceive()); a bare notify with nothing queued
        // (remote_heavy_work_begin()'s nudge to a task that had nothing to
        // tear down) is now picked up within 1000 ms instead of up to 5 s.
        // Drained (not acted on directly - the loop's own state checks below
        // are what actually act) so it never accumulates.
        if (xQueueReceive(s_job_q, &j, pdMS_TO_TICKS(1000)) == pdTRUE && j) {
            if (j->kind == JOB_TEARDOWN) {
                worker_heavy_work_teardown();
            } else {
#if CONFIG_MM_REMOTE_DEBUG_JOB_HEAP_MIN
                // Copied before the run: run_*_job() frees the job itself.
                bool is_cli = (j->kind == JOB_CLI);
                char mon_label[25];
                snprintf(mon_label, sizeof(mon_label), "%.24s", is_cli ? j->line : j->path);
                // ESP_FAIL means someone else already has the monitor running;
                // stopping theirs would corrupt their reading, so just skip.
                s_job_min_carry  = SIZE_MAX;
                bool heap_mon    = heap_caps_monitor_local_minimum_free_size_start() == ESP_OK;
                s_job_mon_active = heap_mon;   // audit_note() pauses/resumes it around its own measurement
#endif
                // Each frees j itself, before its final reply (OWNERSHIP,
                // above run_cli_job()) - j must not be touched after this.
                if (j->kind == JOB_CLI) run_cli_job(j);
                else                    run_http_job(j);
                j = NULL;
#if CONFIG_MM_REMOTE_DEBUG_JOB_HEAP_MIN
                if (heap_mon) {
                    s_job_mon_active = false;
                    size_t m = heap_int_lowwater();
                    heap_caps_monitor_local_minimum_free_size_stop();
                    unsigned local_min = (unsigned)(m < s_job_min_carry ? m : s_job_min_carry);
                    ESP_LOGI(TAG, "job heap local min: %s %s %u", is_cli ? "cli" : "http", mon_label, local_min);
                } else {
                    ESP_LOGW(TAG, "job heap local min: monitor already active elsewhere - not measured");
                }
#endif
            }
        }
        ulTaskNotifyTake(pdTRUE, 0);

        // Safe to free here: this task is the only one that ever runs a job,
        // so nothing is using these buffers between the line above and here.
        if (s_free_session_buffers_pending) { free_session_buffers_now(); s_free_session_buffers_pending = false; }

        // Safety net: heavy work that started WITHOUT going through
        // remote_heavy_work_begin()'s fast path still gets caught here, on
        // this same up-to-250ms idle cadence (was up to 5 s before the
        // shorter receive timeout above) - full teardown, the one routine
        // above, never a second copy. Covers both the no-session and
        // attached-session cases; a JOB_TEARDOWN already handled just above
        // makes this a harmless no-op next pass (s_client is NULL,
        // s_session_active is false by then).
        if (heavy_work_now() && (s_client || s_session_active)) {
            ESP_LOGI(TAG, "heavy work detected on poll - tearing down (safety net)");
            worker_heavy_work_teardown();
        }

        // Exit act (see the TASK LIFECYCLE comment above remote_worker_task
        // and task_exit_now() itself). Reached whether the teardown above
        // was a real one (JOB_TEARDOWN or the safety net just above) or a
        // no-op (heavy work was already fully torn down by an earlier pass,
        // or never had anything to tear down at all) - either way, once
        // heavy work is in progress AND nothing remote-side is live, this
        // task's job is done until the supervisor recreates it.
        if (heavy_work_now() && !s_client && !s_session_active) {
            remote_log_exclude_task(NULL);
            task_exit_now(&s_worker_task_handle, &s_worker_alive, "worker", "heavy work in progress");
        }

        if (!s_authed) continue;
        int64_t now = esp_timer_get_time();

        if (now >= next_status_us) { send_status(true); next_status_us = now + 60LL * 1000000; }

        if (s_session_active && now >= s_session_deadline_us) {
            session_set(false, "expired");
            send_session_ack(true, false, "expired");
        }

        if (s_tail_on && now >= next_tail_us) {
            // noinline ON PURPOSE: its 2 K chunk[] must not live in this
            // task's frame, where it would sit under every job (and under the
            // TLS send nested inside a job's printf). Don't fold it back in.
            tail_pump_once();
            next_tail_us = now + 250000;
        }
    }
}

// ---------------------------------------------------------------------------
// Frame handling for the WS event handler below (enqueue_or_refuse, handle_frame,
// send_hello) - all of it, like ws_event_handler itself, runs on
// esp_websocket_client's OWN task. See ws_event_handler's own comment for
// the one hard rule that follows from that: none of this ever touches
// s_client_lock.
// ---------------------------------------------------------------------------
static void enqueue_or_refuse(job_t *j)
{
    // Guard against a job queued with no worker alive to ever dequeue it -
    // in practice this can't happen (no client exists without a worker: the
    // supervisor creates the pair together - see the TASK LIFECYCLE comment
    // above remote_worker_task), but a queued job would otherwise sit there
    // indefinitely with nobody refusing it, and a JOB_TEARDOWN cleared by
    // the supervisor's own queue reset (remote_supervisor_cb()) means this
    // check can never be fooled by a stale generation's leftovers either.
    if (!s_worker_alive) {
        audit_note(j->kind == JOB_CLI ? "refused cli: worker not ready" : "refused http: worker not ready");
        if (j->kind == JOB_CLI) send_cli_end(false, j->seq, -1, false, "device restarting connection");
        else                    send_http_res_small(false, j->seq, 503, "device restarting connection");
        job_free(j);
        return;
    }
    // INVARIANT: a plain "busy" is only ever sent BEFORE a job runs - here
    // (queue full) and at the two job_alloc() failures in handle_frame().
    // The console retries "busy" quietly (console.html retryIfBusy()), which
    // is only safe because nothing ran. Never send "busy" from a job that
    // has started (a non-idempotent command would run twice); use a
    // different reason instead. The converse also matters: a job that ran
    // returns its slot BEFORE its final reply (OWNERSHIP, above
    // run_cli_job()), so a client that waits for each reply never sees
    // "busy" at all - that one is a genuine overlap.
    if (xQueueSend(s_job_q, &j, pdMS_TO_TICKS(50)) != pdTRUE) {
        audit_note(j->kind == JOB_CLI ? "refused cli: busy" : "refused http: busy");
        if (j->kind == JOB_CLI) send_cli_end(false, j->seq, -1, false, "busy");
        else                    send_http_res_small(false, j->seq, 503, "busy");
        job_free(j);
    }
}

static void handle_frame(const char *data, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(data, len);
    if (!root) return;
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "t");
    const char *type = cJSON_IsString(t) ? t->valuestring : NULL;
    if (!type) { cJSON_Delete(root); return; }

    if (strcmp(type, "auth.challenge") == 0) {
        const cJSON *n = cJSON_GetObjectItemCaseSensitive(root, "nonce");
        char mac[65];
        if (cJSON_IsString(n) && compute_auth_response(n->valuestring, mac)) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "t", "auth.response");
            cJSON_AddStringToObject(o, "mac", mac);
            evt_send_json(o);   // CLIENT task (handle_frame, synchronous from ws_event_handler)
        } else {
            audit_note("auth: no secret configured, cannot answer challenge");
        }
    } else if (strcmp(type, "auth.result") == 0) {
        const cJSON *ok = cJSON_GetObjectItemCaseSensitive(root, "ok");
        if (cJSON_IsTrue(ok)) {
            s_authed = true;
            s_backoff_ms = BACKOFF_MIN_MS;
            audit_note("auth ok");
            send_status(false);
        } else {
            const cJSON *reason = cJSON_GetObjectItemCaseSensitive(root, "reason");
            s_authed = false;
            audit_note("auth denied: %s", cJSON_IsString(reason) ? reason->valuestring : "?");
            s_backoff_ms = BACKOFF_MAX_MS;
        }
    } else if (strcmp(type, "session") == 0) {
        const cJSON *state = cJSON_GetObjectItemCaseSensitive(root, "state");
        const char *sv = cJSON_IsString(state) ? state->valuestring : "";
        if (strcmp(sv, "attached") == 0) {
            if (heavy_work_now()) {
                send_session_ack(false, false, "device busy: sync in progress");
            } else {
                const cJSON *ttl = cJSON_GetObjectItemCaseSensitive(root, "ttl");
                int64_t server_ttl_s = cJSON_IsNumber(ttl) ? (int64_t)ttl->valuedouble : CONFIG_MM_REMOTE_SESSION_TTL_S;
                int64_t ttl_s = (server_ttl_s < CONFIG_MM_REMOTE_SESSION_TTL_S) ? server_ttl_s : CONFIG_MM_REMOTE_SESSION_TTL_S;
                if (ttl_s < 0) ttl_s = 0;
                s_session_deadline_us = esp_timer_get_time() + ttl_s * 1000000;
                session_set(true, "server");
                send_session_ack(false, s_session_active, s_session_active ? NULL : "low memory");
            }
        } else if (strcmp(sv, "detached") == 0) {
            session_set(false, "server");
            send_session_ack(false, false, NULL);
        }
    } else if (strcmp(type, "log.tail") == 0) {
        const cJSON *on = cJSON_GetObjectItemCaseSensitive(root, "on");
        bool want = cJSON_IsTrue(on);
        if (want && !s_session_active) { audit_note("refused log.tail: no session"); send_log_tail_ack(false, "no session"); }
        else { tail_set(want); send_log_tail_ack(s_tail_on, NULL); }
    } else if (strcmp(type, "cli") == 0) {
        const cJSON *seq  = cJSON_GetObjectItemCaseSensitive(root, "seq");
        const cJSON *line = cJSON_GetObjectItemCaseSensitive(root, "line");
        if (cJSON_IsString(line)) {
            job_t *j = job_alloc();
            if (j) {
                j->kind = JOB_CLI;
                j->seq  = cJSON_IsNumber(seq) ? seq->valueint : 0;
                snprintf(j->line, sizeof(j->line), "%s", line->valuestring);
                enqueue_or_refuse(j);
            } else {
                // Nothing ran - safe for the console to retry (see the
                // INVARIANT comment in enqueue_or_refuse()).
                audit_note("refused cli: busy");
                send_cli_end(false, cJSON_IsNumber(seq) ? seq->valueint : 0, -1, false, "busy");
            }
        }
    } else if (strcmp(type, "http") == 0) {
        const cJSON *seq    = cJSON_GetObjectItemCaseSensitive(root, "seq");
        const cJSON *method = cJSON_GetObjectItemCaseSensitive(root, "method");
        const cJSON *path   = cJSON_GetObjectItemCaseSensitive(root, "path");
        const cJSON *ct     = cJSON_GetObjectItemCaseSensitive(root, "ct");
        const cJSON *body   = cJSON_GetObjectItemCaseSensitive(root, "body");
        if (cJSON_IsString(method) && cJSON_IsString(path)) {
            job_t *j = job_alloc();
            if (j) {
                j->kind = JOB_HTTP;
                j->seq  = cJSON_IsNumber(seq) ? seq->valueint : 0;
                snprintf(j->method, sizeof(j->method), "%s", method->valuestring);
                snprintf(j->path, sizeof(j->path), "%s", path->valuestring);
                if (cJSON_IsString(ct)) snprintf(j->ct, sizeof(j->ct), "%s", ct->valuestring);
                if (cJSON_IsString(body)) {
                    size_t bl = strlen(body->valuestring);
                    j->body = malloc(bl + 1);
                    if (j->body) memcpy(j->body, body->valuestring, bl + 1);
                }
                enqueue_or_refuse(j);
            } else {
                // Nothing ran - safe for the console to retry (see the
                // INVARIANT comment in enqueue_or_refuse()).
                audit_note("refused http: busy");
                send_http_res_small(false, cJSON_IsNumber(seq) ? seq->valueint : 0, 503, "busy");
            }
        }
    }
    cJSON_Delete(root);
}

// CLIENT task only (ws_event_handler, on WEBSOCKET_EVENT_CONNECTED).
static void send_hello(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "t", "hello");
    cJSON_AddStringToObject(o, "id", s_device_id);
    evt_send_json(o);
}

// ---------------------------------------------------------------------------
// WS event handler - runs on esp_websocket_client's OWN task.
//
// MUST NEVER take s_client_lock, under any circumstance, in this function or
// anything it calls (handle_frame() and everything handle_frame calls,
// including every evt_send_json() - never worker_send_json()/
// worker_send_text() here, those are the WORKER task's variants; see their
// own comment above send_status()). Reason: esp_websocket_client_stop() - called
// by whoever holds the lock (the conn task's own teardown, or the worker's)
// - BLOCKS until the client's own task (THIS task) returns to idle. If this
// function ever blocked trying to acquire a lock that same stopper is
// holding while waiting for this task to finish, that's a deadlock: the
// stopper can't proceed until this task exits, and this task can't proceed
// until the stopper releases the lock it's waiting to acquire before it can
// even call stop(). Every send this function makes (directly, or via
// handle_frame) is safe WITHOUT the lock precisely because it runs
// synchronously on this task: nobody else's stop() can be completing against
// this same client while this task is still inside its own callback -
// stop() is what's waiting on that to be true, not something already past it.
// ---------------------------------------------------------------------------
static void ws_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *data)
{
    (void)arg; (void)base;
    esp_websocket_event_data_t *evt = (esp_websocket_event_data_t *)data;
    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "connected");
        s_authed = false;
        send_hello();
        break;
    case WEBSOCKET_EVENT_DATA:
        if (evt->op_code == 0x01 && evt->data_len > 0 &&
            evt->payload_offset == 0 && evt->data_len == evt->payload_len)
            handle_frame(evt->data_ptr, (size_t)evt->data_len);
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_ERROR:
    case WEBSOCKET_EVENT_CLOSED:
        // We did this on purpose (remote_worker_task parking an idle
        // connection for heavy work) - don't also schedule a fast reconnect;
        // remote_conn_task's normal gated connect path brings it back.
        if (s_parked_for_heavy_work) break;
        if (s_authed || s_session_active) ESP_LOGW(TAG, "socket lost - session is gone, indicator down");
        s_authed = false;
        if (s_session_active) session_set(false, "socket lost");
        s_reconnect_now = true;
        break;
    default:
        break;
    }
}

// The actual heavy connect: log-ring alloc + client init + start. Deferred
// here (out of remote_start()) so it can be gated on heavy_work_now() and
// on the largest-free-block check, and re-tried the same way a reconnect is.
//
// Called ONLY with s_client_lock already held by remote_conn_task (see its
// own comment on s_client_lock for the three-rule discipline) - that is
// what makes the two re-checks below (and their teardown-on-the-spot) safe:
// no other task can be touching s_client while this function runs, so there
// is no possibility of racing the worker's own teardown here.
static void do_connect(void)
{
    ESP_LOGI(TAG, "heap before connect: free %u, largest block %u, low-water %u",
             (unsigned)heap_int_free(),
             (unsigned)heap_int_largest(),
             (unsigned)heap_int_lowwater());

    // A real connect attempt starting means any earlier heavy-work parking
    // episode is over - clear the flag so a LATER genuine socket loss gets
    // the normal reconnect path again instead of being silently swallowed.
    s_parked_for_heavy_work = false;

    remote_log_alloc();   // best-effort - a failed alloc just means no `log` history

    esp_websocket_client_config_t cfg = {
        .uri                    = s_uri,
        .disable_auto_reconnect = true,
        .ping_interval_sec      = 90,
        .network_timeout_ms     = 10000,
        .task_stack             = 8192,
        .buffer_size            = 4096,
    };
    if (s_use_tls) cfg.crt_bundle_attach = esp_crt_bundle_attach;

    s_client = esp_websocket_client_init(&cfg);
    if (!s_client) { ESP_LOGE(TAG, "client init failed"); return; }

    // Re-check: heavy work may have started during the init call above (it
    // isn't free - TLS/buffer setup) - specifically, a caller may have set
    // its busy flag / taken the heavy lock and be waiting on
    // remote_heavy_work_begin()'s queued-teardown path right now, having
    // found this client not yet built when it took its own snapshot under
    // s_client_lock. We're still holding that same lock (see this
    // function's own comment), so finishing that half-built client off
    // here - rather than leaving it for the worker to find - is safe and
    // avoids a pointless wait on the worker's side.
    if (heavy_work_now()) {
        ESP_LOGI(TAG, "heavy work started during connect setup - aborting (conn task)");
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
        remote_log_free();
        s_parked_for_heavy_work = true;
        return;
    }

    esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    // NOTE: the exclusion is set by the worker task itself, as the very
    // first thing it does on startup - not here. See the TASK LIFECYCLE
    // comment above remote_worker_task for why: a handle read here could
    // race the worker's own exit/recreate cycle, and a deleted TCB's
    // address can be reused by an unrelated task.

    esp_err_t r = esp_websocket_client_start(s_client);
    ESP_LOGI(TAG, "starting: %s (%s)", s_uri, esp_err_to_name(r));

    // Second re-check, after start - same reasoning as above; the window
    // between init and start (event registration) is real too.
    if (heavy_work_now()) {
        ESP_LOGI(TAG, "heavy work started right after connect start - tearing down (conn task)");
        esp_websocket_client_stop(s_client);
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
        remote_log_free();
        s_parked_for_heavy_work = true;
    }
}

// Reconnect + the deferred initial connect, both gated the same way: never
// while heavy_work_now() is true (startup checks pending, housekeeping, or a
// sync running), never onto a heap too fragmented for the transport in use.
// Driven from its own task so a DISCONNECTED event (the client's own task)
// never calls back into the same client synchronously.
// Largest-free-block floor before a connect/reconnect is allowed to spend
// heap on a client. TLS needs the bigger margin (mbedTLS session + buffers);
// plain ws:// (bench only, MM_REMOTE_ALLOW_PLAIN_WS) still allocates a real
// esp_websocket_client (task stack + tx/rx buffers) so it gets a floor too,
// just a lower one.
//
// WHAT THIS FLOOR IS FOR (revised 17 Sep 2026, measured): it is a cheap "the
// heap is obviously gone, don't bother" check - NOT an attempt to predict
// whether a handshake will fit. The TLS value was 40 KB, a guess, and that
// guess was worse than no guess: seven measured TLS connects (floors 24,576
// and 0) all succeeded, with connected local minima of 58,444 / 67,700 /
// 67,340 / 62,732 and 66,376 / 39,256 / 67,448 - worst 39,256, none close to
// failing. Meanwhile a 40 KB floor refused connects that would have worked,
// and on a heap whose largest run had degraded to 38,900 it refused every
// one FOREVER: remote support was locked out for the rest of the boot by its
// own guess. A too-strict floor is unrecoverable; letting a handshake fail
// costs one backoff. 32,768 would have allowed every connect measured but
// still would not have let that 38,900 case recover, hence 24,576.
#define CONNECT_BLOCK_FLOOR_TLS  (24 * 1024)
#define CONNECT_BLOCK_FLOOR_WS   (16 * 1024)

static void remote_conn_task(void *arg)
{
    (void)arg;
    s_conn_alive = true;   // see the TASK LIFECYCLE comment above remote_worker_task
    TickType_t task_start = xTaskGetTickCount();   // fix-round item B: the >5s-lone-conn safety net below
    // One "have I already logged this deferral" flag per call site, so a
    // stretch of repeated defers (housekeeping can run for seconds) logs
    // once at the start of the episode instead of every 2 s. Cleared the
    // moment that site actually proceeds.
    static bool s_connect_defer_logged   = false;
    static bool s_reconnect_defer_logged = false;

    for (;;) {
        // Exit act - mirrors the worker's own check (see the TASK LIFECYCLE
        // comment above remote_worker_task and task_exit_now() itself).
        // Bare reads of s_client/s_session_active here, without
        // s_client_lock, are the same style this task already uses at the
        // top of this branch below (re-checked under the lock before
        // anything is actually touched) - this is only a decision to exit,
        // never a decision to free anything.
        if (heavy_work_now() && !s_client && !s_session_active) {
            task_exit_now(&s_conn_task_handle, &s_conn_alive, "conn", "heavy work in progress");
        }
        // Fix-round item B, second half: if this task's paired worker never
        // made it (the supervisor's conn-create failed AFTER the worker
        // already existed is the one pairing that can't happen by
        // construction - worker is always created first - but a worker that
        // exits via s_startup_abort right after this task somehow still got
        // created, or any other path that could leave a conn task alone)
        // and stays that way for more than 5 s, exit rather than let a lone
        // conn task persist indefinitely. Guarded on the same !s_client &&
        // !s_session_active precondition every exit needs (see
        // task_exit_now()'s own ESP_LOGE check) - if a client somehow IS
        // live with no worker to hand it to, that is a different, worse
        // anomaly than this check exists to catch, and exiting here would
        // abandon it rather than surface it; just warn instead.
        if (!s_worker_alive && (xTaskGetTickCount() - task_start) > pdMS_TO_TICKS(5000)) {
            if (!s_client && !s_session_active) {
                ESP_LOGW(TAG, "conn task: no worker for over 5 s - exiting rather than persist alone");
                task_exit_now(&s_conn_task_handle, &s_conn_alive, "conn", "no worker");
            } else {
                ESP_LOGW(TAG, "conn task: no worker for over 5 s AND a client/session is still live - unexpected");
            }
        }
        if (s_ready_to_connect && !s_client) {
            if (heavy_work_now()) {
                if (!s_connect_defer_logged) {
                    ESP_LOGI(TAG, "connect deferred: startup/housekeeping/sync in progress");
                    s_connect_defer_logged = true;
                }
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));   // woken early by remote_heavy_work_begin()'s notify - see remote_worker_task's own comment on the same trade-off
                continue;
            }
            size_t blk  = heap_int_largest();
            size_t need = s_use_tls ? CONNECT_BLOCK_FLOOR_TLS : CONNECT_BLOCK_FLOOR_WS;
            if (blk < need) {
                if (!s_connect_defer_logged) {
                    ESP_LOGW(TAG, "connect deferred: largest free block %u bytes (need %u)",
                             (unsigned)blk, (unsigned)need);
                    s_connect_defer_logged = true;
                }
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
                continue;
            }
            s_connect_defer_logged = false;

            // Take s_client_lock for the whole connect attempt - see its
            // own comment. portMAX_DELAY is fine here: only the worker's
            // teardown ever contends for it, briefly, and this task has
            // nothing else useful to do meanwhile.
            xSemaphoreTake(s_client_lock, portMAX_DELAY);
            // Re-check under the lock: the heavy_work_now()/block-size
            // checks above ran WITHOUT it, so a sync could have started (or
            // another connect attempt landed) in between.
            if (!s_client && !heavy_work_now()) {
                do_connect();   // init, re-check, start, re-check, tear down as needed - all still under the lock
            }
            xSemaphoreGive(s_client_lock);
        } else if (s_reconnect_now) {
            if (heavy_work_now()) {
                if (!s_reconnect_defer_logged) {
                    ESP_LOGI(TAG, "reconnect deferred: startup/housekeeping/sync in progress");
                    s_reconnect_defer_logged = true;
                }
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
                continue;
            }
            s_reconnect_now = false;
            int64_t jitter = esp_random() % (s_backoff_ms / 4 + 1);
            // Sleep WITHOUT s_client_lock - never hold it across a blocking
            // wait. Chunked into <=2000 ms slices (same granularity as the
            // connect-defer waits above) and woken early by a notify (fix-
            // round item C), rather than one long vTaskDelay(backoff_ms) -
            // backoff_ms can reach 120000, and this task must notice heavy
            // work starting and exit (see the heavy_work_now() check at the
            // top of this loop) within roughly remote_heavy_work_begin()'s
            // budget, not after a two-minute nap.
            {
                int64_t remaining = s_backoff_ms + jitter;
                while (remaining > 0 && !heavy_work_now()) {
                    int64_t slice = remaining < 2000 ? remaining : 2000;
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(slice));
                    remaining -= slice;
                }
                if (heavy_work_now()) {
                    // Re-arm: this reconnect attempt never happened, so the
                    // normal branch above still owes one once heavy work
                    // clears. The top-of-loop check (next pass) is what
                    // actually exits this task.
                    s_reconnect_now = true;
                    continue;
                }
            }
            size_t blk  = heap_int_largest();
            size_t need = s_use_tls ? CONNECT_BLOCK_FLOOR_TLS : CONNECT_BLOCK_FLOOR_WS;
            if (blk < need) {
                if (!s_reconnect_defer_logged) {
                    ESP_LOGW(TAG, "reconnect deferred: largest free block %u bytes (need %u)",
                             (unsigned)blk, (unsigned)need);
                    s_reconnect_defer_logged = true;
                }
                s_backoff_ms = (s_backoff_ms * 2 < BACKOFF_MAX_MS) ? s_backoff_ms * 2 : BACKOFF_MAX_MS;
                // Re-arm: s_reconnect_now was cleared above, before the wait.
                // Without this a single low-memory deferral leaves the device
                // offline until reboot - nothing else ever sets it again.
                s_reconnect_now = true;
                continue;
            }
            s_reconnect_defer_logged = false;
            s_backoff_ms = (s_backoff_ms * 2 < BACKOFF_MAX_MS) ? s_backoff_ms * 2 : BACKOFF_MAX_MS;

            // Take the lock only now, around the actual start attempt - see
            // s_client_lock's own comment. Everything above (especially the
            // backoff sleep) ran without it, so re-check state under the
            // lock before touching s_client at all: the worker's teardown
            // may have already stopped/destroyed this exact client while we
            // were asleep, or heavy work may have started since. Checking
            // s_client for NULL alone would already catch that (the worker
            // clears it atomically under the same lock before releasing),
            // s_parked_for_heavy_work is kept as an explicit second signal
            // of the same fact.
            xSemaphoreTake(s_client_lock, portMAX_DELAY);
            if (s_client && !heavy_work_now() && !s_parked_for_heavy_work) {
                ESP_LOGI(TAG, "reconnecting...");
                esp_websocket_client_start(s_client);
                // Re-check: heavy work may have started during the start()
                // call itself.
                if (heavy_work_now()) {
                    ESP_LOGI(TAG, "heavy work started right after reconnect start - tearing down (conn task)");
                    esp_websocket_client_stop(s_client);
                    esp_websocket_client_destroy(s_client);
                    s_client = NULL;
                    remote_log_free();
                    s_parked_for_heavy_work = true;
                }
            }
            xSemaphoreGive(s_client_lock);
            // If s_client turned out to be NULL above (the worker got to it
            // first), there's nothing more to do here - the normal
            // "s_ready_to_connect && !s_client" branch picks it back up on
            // a later pass, once heavy_work_now() clears.
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));   // fix-round item C - see the connect-defer branch above for why
    }
}

// ---------------------------------------------------------------------------
// The supervisor: one esp_timer, periodic, 1000 ms, created once in
// remote_start() and never destroyed. Runs on the SHARED esp_timer task
// (default 3584-byte stack) - hard constraints follow from that, all
// enforced in this function's own body, not just documented:
//   - NEVER block. The only synchronisation primitive touched is
//     s_client_lock, and only with a 0-tick xSemaphoreTake - if it's busy
//     (an exiting task's own paired clear, or remote_heavy_work_begin()'s
//     poll), this tick just does nothing and the next tick (<=1 s later)
//     tries again. No vTaskDelay, no blocking queue/semaphore wait, ever.
//   - No TLS, no esp_websocket_client calls, no allocation beyond
//     xTaskCreate itself - all of that stays in do_connect(), on the conn
//     task, exactly as before.
//   - At most one short ESP_LOGI/W per state change (a successful create, or
//     a failed one) - not a log every tick.
// ---------------------------------------------------------------------------
// Rolls back s_tasks_creating (fix-round item A2/B) - a 0-tick take, since
// this is only ever called from the supervisor itself (never blocks). If the
// lock is momentarily contended, leaves it true and defers to the pending
// flag rather than spin or block - see s_tasks_creating_clear_pending's own
// comment and the top of remote_supervisor_cb().
static void supervisor_clear_creating(void)
{
    if (xSemaphoreTake(s_client_lock, 0) == pdTRUE) {
        s_tasks_creating = false;
        s_tasks_creating_clear_pending = false;
        xSemaphoreGive(s_client_lock);
    } else {
        s_tasks_creating_clear_pending = true;
    }
}

static void remote_supervisor_cb(void *arg)
{
    (void)arg;

    // Service a previously-deferred clear of s_tasks_creating first, before
    // any of the gates below - see s_tasks_creating_clear_pending's own
    // comment. Independent of everything else here: this only ever
    // un-sticks state this same function already committed to on an earlier
    // tick.
    if (s_tasks_creating_clear_pending) supervisor_clear_creating();

    if (!s_ready_to_connect) return;                          // remote.c decided not to run at all - see remote_start()
    if (s_worker_task_handle || s_conn_task_handle) return;    // a pair exists or is still mid-exit - cheap skip, no lock
    if (s_worker_alive || s_conn_alive) return;                // belt-and-braces vs. the handle check above
    if (s_tasks_creating) return;                               // a create from an earlier tick is still in flight (or its clear is still pending above)
    int64_t now = esp_timer_get_time();
    if (now < s_supervisor_backoff_until_us) return;           // recent xTaskCreate failure - cooling off
    if (heavy_work_now()) return;                              // cheap skip WITHOUT the lock - re-checked below (fix-round item A1)

    // 0-tick only - see this function's own header comment. Busy here just
    // means try again next tick; there is nothing worth blocking for.
    if (xSemaphoreTake(s_client_lock, 0) != pdTRUE) return;

    // Re-check heavy_work_now() NOW THAT THE LOCK IS HELD (fix-round item
    // A1) - the bare check above ran without it, so a sync could have
    // started in the window between that check and this one; creating a
    // pair right as heavy work begins would just have it torn down again
    // almost immediately, an extra create/delete cycle against the very
    // fragmentation concern this whole round exists to avoid.
    if (heavy_work_now()) { xSemaphoreGive(s_client_lock); return; }

    // Re-check the SAME "is anything still live or mid-exit" conditions now
    // that the lock is actually held - the bare reads above are only a
    // cheap skip so this doesn't take the lock on every single tick while
    // nothing has changed; this is the one that is trusted, together with
    // the reset below happening atomically with it, so nothing can create a
    // second worker while an old one is still mid-exit, and no job from an
    // outgoing generation can survive into a new one.
    bool clear = !s_worker_task_handle && !s_conn_task_handle
              && !s_worker_alive && !s_conn_alive && !s_tasks_creating;
    if (!clear) { xSemaphoreGive(s_client_lock); return; }

    // Job-pool sanity check (fix-round item E), before the reset that would
    // otherwise silently paper over it: the free queue should always hold
    // exactly JOB_POOL_N tokens by the time one generation ends and the next
    // begins (job_free() gives one back for every job_alloc(), and the pool
    // only ever runs one job at a time) - a short count means something
    // leaked a token. Worth a log, not worth refusing the reset over.
    UBaseType_t free_waiting = uxQueueMessagesWaiting(s_job_free_q);
    if (free_waiting != (UBaseType_t)JOB_POOL_N) {
        ESP_LOGW(TAG, "job pool not full at generation reset (%u/%u)", (unsigned)free_waiting, (unsigned)JOB_POOL_N);
    }

    // Reset the job plumbing for the NEW worker generation BEFORE it starts.
    // A leftover JOB_TEARDOWN sentinel (or, in principle, a stale CLI/HTTP
    // job - JOB_POOL_N==1 makes that vanishingly unlikely in practice) from
    // the outgoing generation must never reach the new one and be mistaken
    // for a live signal against a session that hasn't even attached yet.
    // Chose a full queue reset over tagging jobs with a generation counter:
    // simpler, and sufficient given the single in-flight-job model this file
    // already uses everywhere else (JOB_POOL_N == 1).
    xQueueReset(s_job_q);
    xQueueReset(s_job_free_q);
    for (int i = 0; i < JOB_POOL_N; i++) xQueueSend(s_job_free_q, &i, 0);

    // Both cleared/set together, under this same lock hold, right before
    // creation actually starts (fix-round items A2/B):
    //   - s_startup_abort=false: a stale abort from a PREVIOUS rollback must
    //     never reach a brand-new worker that hasn't even had a chance yet.
    //   - s_tasks_creating=true: closes the window between a handle being
    //     assigned (xTaskCreate's out-param, synchronous on THIS task) and
    //     the new task actually running far enough to set its own alive
    //     flag - real on this part, where the supervisor runs on the
    //     esp_timer task at priority 22 and worker/conn run at priority 5.
    s_startup_abort  = false;
    s_tasks_creating = true;

    xSemaphoreGive(s_client_lock);

    // "Before" heap numbers for THIS cycle - logged, with the "after"
    // reading, on the WORKER's own first pass instead of here (fix-round
    // item D: the esp_timer task's own log stays to at most one short line
    // per create event, never a six-number heap dump - see
    // s_cycle_heap_before's own comment and remote_worker_task()'s first
    // few statements).
    s_cycle_heap_before = (unsigned)heap_int_free();
    s_cycle_blk_before  = (unsigned)heap_int_largest();
    s_cycle_lw_before   = (unsigned)heap_int_lowwater();
    s_task_cycle_count++;

    // Fixed order: worker first, then conn - never the other way round, and
    // never both created "together" via some other mechanism. This matters
    // for the failure-rollback branch just below, and keeps every hardware
    // capture comparable across cycles.
    // Handles go straight into the statics through xTaskCreate's out-param.
    // FreeRTOS writes *pxCreatedTask before the new task is made ready, so the
    // handle is set before the task can run and its own exit clear always lands
    // after it. Assigning from a local afterwards could overwrite the NULL a
    // fast-exiting task already wrote, leaving a dead handle that blocks every
    // later create and every sync until reboot.
    // 10240, not 8192: after a session CLI job (esp_console_run) the worker
    // measured only ~1.6-1.8 K of headroom, and only status/log/api-files
    // were ever measured. Costs ~2 K only while remote is connected - the
    // pair is freed at every heavy-work teardown, so sync floors don't move.
    BaseType_t wr = xTaskCreate(remote_worker_task, "remote_wk", 10240, NULL, 5, &s_worker_task_handle);
    if (wr != pdPASS) {
        ESP_LOGW(TAG, "remote supervisor: worker task create failed - backing off 5 s");
        s_supervisor_backoff_until_us = now + 5LL * 1000000;
        supervisor_clear_creating();   // nothing was created - roll s_tasks_creating back too
        return;
    }

#if CONFIG_MM_REMOTE_TEST_FAIL_CONN_CREATE
    // Bench-only test hook (Kconfig.projbuild) - behave as though the conn
    // xTaskCreate() below failed, but only on the FIRST generation after
    // boot, so the rollback path just below (s_startup_abort, the worker's
    // own task_exit_now(), this function's 5 s backoff) can be exercised on
    // demand rather than waiting for a genuine OOM.
    static bool s_test_fail_conn_done = false;
    BaseType_t cr;
    if (!s_test_fail_conn_done) {
        s_test_fail_conn_done = true;
        ESP_LOGW(TAG, "remote supervisor: CONFIG_MM_REMOTE_TEST_FAIL_CONN_CREATE - simulating a conn create failure");
        cr = pdFAIL;
    } else {
        cr = xTaskCreate(remote_conn_task, "remote_conn", 4096, NULL, 5, &s_conn_task_handle);
    }
#else
    BaseType_t cr = xTaskCreate(remote_conn_task, "remote_conn", 4096, NULL, 5, &s_conn_task_handle);
#endif
    if (cr != pdPASS) {
        // Half a pair exists. Never vTaskDelete() the worker from here -
        // that would be this (the supervisor's) task deleting another task,
        // which the TASK LIFECYCLE rule forbids everywhere else in this
        // file and there is no reason to make an exception here. Instead,
        // tell the worker to exit itself (fix-round item B): set the flag it
        // now checks every loop pass (not just at entry), queue the
        // (harmless - nothing to tear down yet) teardown sentinel so its
        // xQueueReceive() unblocks immediately regardless of its own
        // timeout, and notify it too, the same belt-and-braces nudge
        // remote_heavy_work_begin() uses. s_worker_task_handle is left set
        // until that self-exit clears it, so this function's own
        // "still mid-exit" check above keeps working meanwhile.
        ESP_LOGW(TAG, "remote supervisor: conn task create failed - worker will self-exit, backing off 5 s");
        s_startup_abort = true;
        job_t *pj = &s_teardown_job;
        s_teardown_job.kind = JOB_TEARDOWN;
        xQueueSendToFront(s_job_q, &pj, 0);
        // Locked and NULL-checked: the worker may already have exited (a NULL
        // handle asserts in xTaskNotifyGive) or be mid-exit. If the lock is
        // busy, skip it - the sentinel queued just above already wakes it.
        if (xSemaphoreTake(s_client_lock, 0) == pdTRUE) {
            if (s_worker_task_handle) xTaskNotifyGive(s_worker_task_handle);
            xSemaphoreGive(s_client_lock);
        }
        s_supervisor_backoff_until_us = now + 5LL * 1000000;
        supervisor_clear_creating();
        return;
    }

    unsigned blk_after = (unsigned)heap_int_largest();
    if (blk_after < s_min_largest_after_recreate) s_min_largest_after_recreate = blk_after;
    // ONE short line (fix-round item D) - the full six-number before/after
    // line is logged by the worker's own first loop pass instead, using
    // s_cycle_heap_before/s_cycle_blk_before/s_cycle_lw_before recorded above.
    ESP_LOGI(TAG, "remote supervisor: tasks created (cycle %u)", (unsigned)s_task_cycle_count);

    supervisor_clear_creating();
}

// ---------------------------------------------------------------------------
// remote_start() - lightweight: validate policy/creds/URL, compute the URI,
// and stand up the small, permanent, never-freed objects: the job pool, the
// two synchronisation primitives, and the supervisor timer. NO tasks here
// any more - the supervisor (above) creates the worker+conn pair only once a
// connection is wanted and heavy work is clear, and deletes them the moment
// heavy work starts (see the TASK LIFECYCLE comment above remote_worker_task).
// Disabled (policy off/unset with no creds, or missing secret/url) returns
// here having done none of that - no ring, no tasks, no allocation at all.
// ---------------------------------------------------------------------------
void remote_start(void)
{
#if CONFIG_MM_REMOTE_ALLOW_PLAIN_WS
    ESP_LOGW(TAG, "*** MM_REMOTE_ALLOW_PLAIN_WS is ON - this build will accept "
                  "plain ws:// to private/loopback hosts. NEVER ship this. ***");
#endif

    snprintf(s_device_id, sizeof(s_device_id), "%s", wifi_device_id());
    load_creds();
    int audit_conv = remote_audit_load();
    if (audit_conv >= 0)
        ESP_LOGI(TAG, "audit: converted %d entries from the old ring file into %s", audit_conv, REMOTE_AUDIT_OLD_PATH);
    else if (audit_conv == REMOTE_AUDIT_LEGACY_UNREADABLE)
        ESP_LOGW(TAG, "audit: old ring file %s was not in the expected format - removed", REMOTE_AUDIT_LEGACY_PATH);
    else if (audit_conv == REMOTE_AUDIT_LEGACY_KEPT)
        ESP_LOGW(TAG, "audit: converting the old ring file failed - kept, will retry next boot");

    if (!policy_enabled()) { ESP_LOGI(TAG, "remote support: disabled (policy)"); return; }
    if (!s_have_secret || !s_url[0]) {
        ESP_LOGW(TAG, "remote support enabled but missing %s%s%s - not connecting",
                 !s_have_secret ? "a secret" : "",
                 (!s_have_secret && !s_url[0]) ? " and " : "",
                 !s_url[0] ? "a url" : "");
        return;
    }

    const char *host_start = NULL;
    if (strncmp(s_url, "wss://", 6) == 0)      { s_use_tls = true;  host_start = s_url + 6; }
    else if (strncmp(s_url, "ws://", 5) == 0)  { s_use_tls = false; host_start = s_url + 5; }
    else { ESP_LOGE(TAG, "remote url must start with wss:// (or ws:// on a bench build)"); return; }

    if (!s_use_tls) {
#if !CONFIG_MM_REMOTE_ALLOW_PLAIN_WS
        (void)host_start;   // only the bench build inspects the host
        ESP_LOGE(TAG, "plain ws:// refused - MM_REMOTE_ALLOW_PLAIN_WS is off");
        return;
#else
        size_t hn = 0;
        while (host_start[hn] && host_start[hn] != '/' && host_start[hn] != ':') hn++;
        if (!host_is_private_or_loopback(host_start, hn)) {
            ESP_LOGE(TAG, "plain ws:// refused - host is not private/loopback");
            return;
        }
#endif
    }

    snprintf(s_uri, sizeof(s_uri), "%s/device/%s", s_url, s_device_id);

    // Heap before ANY of the small permanent objects below - the RAM round's
    // own instruction: allocate these once, here, early, and never free/
    // recreate them, so they sit low and don't fragment the middle of the
    // heap the way a client/ring/session buffer allocated much later would.
    unsigned heap_before = (unsigned)heap_int_free();
    unsigned blk_before  = (unsigned)heap_int_largest();
    unsigned lw_before   = (unsigned)heap_int_lowwater();
    ESP_LOGI(TAG, "remote started: heap free %u largest %u low-water %u", heap_before, blk_before, lw_before);

    s_job_free_q = xQueueCreate(JOB_POOL_N, sizeof(int));
    for (int i = 0; i < JOB_POOL_N; i++) xQueueSend(s_job_free_q, &i, 0);
    // +1 of headroom over the pool size: JOB_TEARDOWN is a priority sentinel,
    // not a pool job, and remote_heavy_work_begin() must always be able to
    // xQueueSendToFront() it even when the one real job slot is already
    // queued - otherwise the send fails and a caller that must not proceed
    // without a confirmed teardown times out for no reason.
    s_job_q = xQueueCreate(JOB_POOL_N + 1, sizeof(job_t *));

    s_teardown_done_sem = xSemaphoreCreateBinary();

    // Real mutual exclusion over s_client's lifecycle - see its own comment
    // for the three-rule discipline. Created here, next to the other
    // queues/semaphores, before either task that uses it exists. A plain
    // (non-recursive) mutex: nothing that takes it ever needs to re-take it
    // on the same task - do_connect() runs entirely inside the conn task's
    // own already-held lock, never re-entering, and the worker's teardown
    // takes it exactly once per call.
    s_client_lock = xSemaphoreCreateMutex();
    if (!s_client_lock) {
        ESP_LOGE(TAG, "client lock creation failed - remote support not starting");
        return;
    }

    remote_log_install();   // just the vprintf hook - no allocation until do_connect()

    // The supervisor: ONE periodic esp_timer, created here and never
    // destroyed - see remote_supervisor_cb()'s own comment for the hard
    // constraints it runs under. No tasks are created here any more; the
    // supervisor creates the worker+conn pair only once a connection is
    // wanted and heavy work is clear (see the TASK LIFECYCLE comment above
    // remote_worker_task), so they can be created late and deleted as a
    // unit instead of living for the device's whole uptime.
    const esp_timer_create_args_t sup_args = {
        .callback = remote_supervisor_cb,
        .name     = "remote_sup",
    };
    if (esp_timer_create(&sup_args, &s_supervisor_timer) != ESP_OK) {
        ESP_LOGE(TAG, "remote supervisor timer creation failed - remote support will not connect");
        return;   // s_ready_to_connect stays false - the queues/lock above are harmless, unused leftovers
    }
    esp_timer_start_periodic(s_supervisor_timer, 1000000);   // 1000 ms

    unsigned heap_after = (unsigned)heap_int_free();
    unsigned blk_after  = (unsigned)heap_int_largest();
    unsigned lw_after   = (unsigned)heap_int_lowwater();
    ESP_LOGI(TAG, "remote started: small objects allocated - heap free %u largest %u low-water %u",
             heap_after, blk_after, lw_after);

    s_ready_to_connect = true;   // the supervisor + remote_conn_task take it from here
}

// ---------------------------------------------------------------------------
// USB-only CLI surface.
// ---------------------------------------------------------------------------
void remote_cli_set_url(const char *url)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (url && url[0]) nvs_set_str(h, "url", url); else nvs_erase_key(h, "url");
    nvs_commit(h); nvs_close(h);
}

void remote_cli_set_secret_hex(const char *hex64)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (!hex64 || !hex64[0]) {
        nvs_erase_key(h, "secret");
    } else if (strlen(hex64) == 64) {
        uint8_t bin[32]; bool ok = true;
        for (int i = 0; i < 32 && ok; i++) {
            char b[3] = { hex64[i*2], hex64[i*2+1], 0 }; char *end = NULL;
            unsigned long v = strtoul(b, &end, 16);
            if (end != b + 2) ok = false;
            bin[i] = (uint8_t)v;
        }
        if (ok) nvs_set_blob(h, "secret", bin, sizeof(bin));
    }
    nvs_commit(h); nvs_close(h);
}

void remote_cli_set_policy(int on)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "policy", on ? POLICY_ON : POLICY_OFF);
    nvs_commit(h); nvs_close(h);
}

void remote_cli_status(void)
{
    load_creds();
    policy_t p = nvs_policy_raw();
    printf("policy    : %s\n", p == POLICY_OFF ? "off" : p == POLICY_ON ? "on"
                              : (s_have_secret && s_url[0] ? "unset (enabled - secret+url present)" : "unset (disabled - no default)"));
    printf("url       : %s\n", s_url[0] ? s_url : "(none)");
    printf("secret    : %s\n", s_have_secret ? "yes" : "no");
    printf("connected : %s\n", (s_client && esp_websocket_client_is_connected(s_client)) ? "yes" : "no");
    printf("authed    : %s\n", s_authed ? "yes" : "no");
    printf("session   : %s\n", s_session_active ? "attached" : "detached");
    if (s_session_active) {
        int64_t left = (s_session_deadline_us - esp_timer_get_time()) / 1000000;
        printf("ttl left  : %lld s\n", (long long)(left > 0 ? left : 0));
    }
    printf("log tail  : %s\n", s_tail_on ? "on" : "off");
    printf("sync busy : %s\n", assets_sync_busy() ? "yes" : "no");
#if CONFIG_MM_REMOTE_ALLOW_PLAIN_WS
    printf("transport : %s\n", s_use_tls ? "wss" : "ws (BENCH)");
#else
    printf("transport : %s\n", s_use_tls ? "wss" : "ws (refused: plain ws disabled)");
#endif
    printf("heap      : free %u, largest block %u, low-water %u\n",
           (unsigned)heap_int_free(),
           (unsigned)heap_int_largest(),
           (unsigned)heap_int_lowwater());
    printf("worker task : %s\n", s_worker_task_handle ? "alive" : "not running");
    printf("conn task   : %s\n", s_conn_task_handle   ? "alive" : "not running");
    if (s_worker_task_handle)
        printf("worker stack headroom : %u words\n", (unsigned)uxTaskGetStackHighWaterMark(s_worker_task_handle));
    if (s_conn_task_handle)
        printf("conn stack headroom   : %u words\n", (unsigned)uxTaskGetStackHighWaterMark(s_conn_task_handle));
    // Fix-round item D: the supervisor itself runs on the SHARED esp_timer
    // task (default 3584-byte stack) - print its headroom too, since that
    // stack is not remote's own and this is the only place watching it.
    // uxTaskGetStackHighWaterMark() returns BYTES on ESP-IDF (unlike vanilla
    // FreeRTOS, which returns words). xTaskGetHandle() can legitimately
    // return NULL (name not found, or not yet created this early in boot) -
    // guarded rather than assumed.
    {
        TaskHandle_t timer_h = xTaskGetHandle("esp_timer");
        if (timer_h)
            printf("esp_timer task stack headroom : %u bytes\n", (unsigned)uxTaskGetStackHighWaterMark(timer_h));
        else
            printf("esp_timer task stack headroom : (task handle not found)\n");
    }
    // Supervisor state - see remote_supervisor_cb()'s own comment for what
    // each of these actually means (the 1 s poll cadence, the 0-tick lock,
    // the backoff after a failed xTaskCreate).
    printf("supervisor  : %s\n",
           heavy_work_now() ? "waiting (heavy work in progress)"
           : (s_worker_task_handle || s_conn_task_handle) ? "tasks running"
           : (esp_timer_get_time() < s_supervisor_backoff_until_us) ? "backing off after a failed task create"
           : "idle (creates on next 1 s tick)");
    printf("task cycles : %u created; min largest-free-block seen right after a recreate: %u\n",
           (unsigned)s_task_cycle_count,
           (s_min_largest_after_recreate == 0xFFFFFFFFu) ? 0 : (unsigned)s_min_largest_after_recreate);
}

static void audit_dump_one(const remote_audit_rec_t *r, void *ctx)
{
    (void)ctx;
    printf("day %-6ld %02u:%02u  %s\n", (long)r->day, r->minute / 60, r->minute % 60, r->text);
}

void remote_cli_audit_dump(int max)
{
    // One open per file, not one per entry (up to 400 entries now).
    if (remote_audit_foreach(max, audit_dump_one, NULL) == 0) printf("(no remote-support audit entries)\n");
}

#else  // !CONFIG_MM_REMOTE_SUPPORT ---------------------------------------------
#include "remote.h"
#include <stdio.h>
void remote_start(void) { }
bool remote_session_active(void) { return false; }
// Nothing to tear down when remote support isn't even built in - always
// "safe to proceed".
bool remote_heavy_work_begin(void) { return true; }
void remote_cli_set_url(const char *url) { (void)url; }
void remote_cli_set_secret_hex(const char *hex64) { (void)hex64; }
void remote_cli_set_policy(int on) { (void)on; }
void remote_cli_status(void) { printf("remote support is not built into this firmware (CONFIG_MM_REMOTE_SUPPORT=n).\n"); }
void remote_cli_audit_dump(int max) { (void)max; printf("remote support is not built into this firmware.\n"); }
#endif
