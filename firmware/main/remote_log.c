// ---------------------------------------------------------------------------
// remote_log.c - see remote_log.h. Whole file is a stub unless
// CONFIG_MM_REMOTE_SUPPORT=y, matching remote.c.
//
// The ring is a HEAP pointer, NULL until remote_log_alloc() is called - never
// a `static` array. A hardware run caught the earlier version costing 8 KB of
// permanent .bss even with remote support's policy disabled, because a
// `static` buffer is sized into the image regardless of whether the code path
// that fills it ever runs. remote.c calls remote_log_alloc() only once it has
// actually decided to connect (policy on, secret+url present, no sync
// running) and remote_log_free() to give it back.
// ---------------------------------------------------------------------------
#include "sdkconfig.h"

#if CONFIG_MM_REMOTE_SUPPORT

#include "remote_log.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

#define RING_SIZE 4096   // down from an earlier 8192 - v0 history, not an archive

static char             *s_ring = NULL;   // NULL = not allocated (disabled or not yet connected)
static volatile uint32_t s_write_total = 0;
static portMUX_TYPE       s_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t     s_prev = NULL;
static TaskHandle_t       s_excluded = NULL;
static bool                s_hooked = false;

// Whether a short spinlock critical section is safe here: esp_log's vprintf
// hook in this codebase is only ever reached from ordinary task context - the
// two ISRs elsewhere (RC522/RMT internals) never call ESP_LOG from inside the
// handler. If that ever changes, this needs to become a lock-free
// single-producer design (an atomic write index, no critical section) instead
// - noted here rather than discovered later.
//
// USE-AFTER-FREE, closed: every s_ring access below - here, remote_log_read(),
// remote_log_alloc()/_free() themselves - used to test `if (s_ring)` OUTSIDE
// s_mux and only index/free it inside (or, for _free(), with no lock at all).
// A task preempted between that test and the critical section, on a device
// where the syncing task logs heavily at exactly the moment remote.c tears
// the ring down, could resume into a critical section indexing memory
// remote_log_free() had already handed back to the allocator. The rule now,
// everywhere in this file: never index s_ring, and never decide whether to,
// outside portENTER_CRITICAL(&s_mux)/portEXIT_CRITICAL(&s_mux) - an outer
// `if (s_ring)` may still exist as a CHEAP SKIP (avoid taking the lock at
// all in the common "not allocated" case), but every path that would
// actually touch s_ring re-tests it again once inside the critical section,
// and trusts only that second test. Never malloc or free while holding the
// spinlock either - remote_log_alloc()/_free() below build/tear down the
// pointer outside the lock and only swap it in/out atomically inside.
static int remote_vprintf(const char *fmt, va_list ap)
{
    if (s_ring) {   // cheap skip only - see the header comment above
        char line[256];
        va_list ap2;
        va_copy(ap2, ap);
        int n = vsnprintf(line, sizeof(line), fmt, ap2);
        va_end(ap2);

        if (n > 0 && xTaskGetCurrentTaskHandle() != s_excluded) {
            size_t len = (size_t)n;
            if (len >= sizeof(line)) len = sizeof(line) - 1;
            portENTER_CRITICAL(&s_mux);
            if (s_ring) {   // re-test: remote_log_free() may have run since the skip check above
                uint32_t base = s_write_total;
                for (size_t i = 0; i < len; i++)
                    s_ring[(base + i) % RING_SIZE] = line[i];
                s_write_total = base + (uint32_t)len;
            }
            portEXIT_CRITICAL(&s_mux);
        }
    }
    return s_prev ? s_prev(fmt, ap) : vprintf(fmt, ap);
}

void remote_log_install(void)
{
    if (s_hooked) return;
    s_prev = esp_log_set_vprintf(remote_vprintf);
    s_hooked = true;
}

// Malloc OUTSIDE the critical section (never safe inside a spinlock), then
// decide ATOMICALLY, inside a short one, whether this call's allocation is
// the one that gets installed - a second/concurrent call finds s_ring
// already set and frees its own redundant candidate, AFTER releasing the
// lock, never before.
bool remote_log_alloc(void)
{
    if (s_ring) return true;   // cheap skip - see remote_vprintf's header comment

    char *candidate = heap_caps_malloc(RING_SIZE, MALLOC_CAP_8BIT);
    if (!candidate) return false;

    portENTER_CRITICAL(&s_mux);
    if (s_ring) {
        portEXIT_CRITICAL(&s_mux);
        free(candidate);   // someone else already won - outside the lock
        return true;
    }
    s_ring = candidate;
    s_write_total = 0;
    portEXIT_CRITICAL(&s_mux);
    return true;
}

// Take the pointer out from under everyone ATOMICALLY (inside the lock, so
// remote_vprintf()'s/remote_log_read()'s own re-test can never see a ring
// that's already freed but not yet NULLed), THEN free it OUTSIDE the lock -
// free() is not spinlock-safe either.
void remote_log_free(void)
{
    portENTER_CRITICAL(&s_mux);
    char *p = s_ring;
    s_ring = NULL;
    s_write_total = 0;
    portEXIT_CRITICAL(&s_mux);
    free(p);
}

// Advisory only - unlocked, may be stale the instant it returns if another
// task's remote_log_alloc()/_free() lands right after. Every caller either
// doesn't care (a status field) or is about to go through remote_log_read()
// (below), which re-tests under the lock and is the one that actually
// matters.
bool remote_log_allocated(void) { return s_ring != NULL; }

// Under the same spinlock remote_vprintf() uses for the ring itself - a
// deleted task's TCB address can be reused by an unrelated task, so this
// single pointer write needs the same memory-ordering guarantee across
// cores as everything else in this file, not just atomicity. Called by the
// worker task twice per generation: with its own handle, as the very first
// thing it does on startup, and with NULL, as the last thing it does before
// it exits - see remote.c's TASK LIFECYCLE comment above remote_worker_task.
void remote_log_exclude_task(void *task_handle)
{
    portENTER_CRITICAL(&s_mux);
    s_excluded = (TaskHandle_t)task_handle;
    portEXIT_CRITICAL(&s_mux);
}

size_t remote_log_read(uint32_t from, char *out, size_t outsz,
                        uint32_t *new_cursor, size_t *dropped)
{
    *dropped = 0;
    if (!s_ring) { *new_cursor = from; return 0; }   // cheap skip only - see remote_vprintf's header comment

    portENTER_CRITICAL(&s_mux);
    if (!s_ring) {   // re-test: remote_log_free() may have run since the skip check above
        portEXIT_CRITICAL(&s_mux);
        *new_cursor = from;
        return 0;
    }
    uint32_t total = s_write_total;
    uint32_t avail = total - from;
    if (avail > RING_SIZE) {
        *dropped = avail - RING_SIZE;
        from = total - RING_SIZE;
        avail = RING_SIZE;
    }
    size_t n = (avail < outsz) ? avail : outsz;
    for (size_t i = 0; i < n; i++) out[i] = s_ring[(from + i) % RING_SIZE];
    portEXIT_CRITICAL(&s_mux);

    *new_cursor = from + (uint32_t)n;
    return n;
}

uint32_t remote_log_cursor_now(void)
{
    portENTER_CRITICAL(&s_mux);
    uint32_t t = s_write_total;
    portEXIT_CRITICAL(&s_mux);
    return t;
}

// Walks the ring in small pieces (a stack-local 200-byte buffer, not a static
// one, and not a whole-ring copy) rather than snapshotting it. `max_lines` is
// honoured with two such passes: the first counts newlines to work out how
// many to skip, the second prints everything after that point. 0 = print the
// whole ring.
#define WALK_CHUNK 200

static int count_newlines_from(uint32_t start, uint32_t total)
{
    int n = 0;
    char buf[WALK_CHUNK];
    uint32_t cur = start;
    while (cur < total) {
        uint32_t nc; size_t dropped;
        size_t got = remote_log_read(cur, buf, sizeof(buf), &nc, &dropped);
        if (!got) break;
        for (size_t i = 0; i < got; i++) if (buf[i] == '\n') n++;
        cur = nc;
    }
    return n;
}

// The ring position immediately after the `skip`-th newline at or past
// `start` - i.e. where printing should resume to show only the lines after
// the ones being skipped. skip <= 0 means "don't skip anything".
static uint32_t skip_newlines(uint32_t start, uint32_t total, int skip)
{
    if (skip <= 0) return start;
    char buf[WALK_CHUNK];
    uint32_t pos = start;
    while (pos < total) {
        uint32_t nc; size_t dropped;
        size_t got = remote_log_read(pos, buf, sizeof(buf), &nc, &dropped);
        if (!got) break;
        for (size_t i = 0; i < got; i++) {
            if (buf[i] == '\n' && --skip == 0) return pos + (uint32_t)i + 1;
        }
        pos = nc;
    }
    return pos;   // ran out - shouldn't happen since `skip` came from counting the same way
}

void remote_log_dump(int max_lines)
{
    if (!s_ring) { printf("(log history not available - not currently connected)\n"); return; }

    uint32_t total = remote_log_cursor_now();
    uint32_t start = (total > RING_SIZE) ? (total - RING_SIZE) : 0;

    if (max_lines > 0) {
        int have = count_newlines_from(start, total);
        start = skip_newlines(start, total, have - max_lines);
    }

    char buf[WALK_CHUNK];
    uint32_t cur = start;
    while (cur < total) {
        uint32_t nc; size_t dropped;
        size_t got = remote_log_read(cur, buf, sizeof(buf), &nc, &dropped);
        if (!got) break;
        fwrite(buf, 1, got, stdout);
        cur = nc;
    }
}

#else  // !CONFIG_MM_REMOTE_SUPPORT
#include "remote_log.h"
#include <stdio.h>
void remote_log_install(void) { }
bool remote_log_alloc(void) { return false; }
void remote_log_free(void) { }
bool remote_log_allocated(void) { return false; }
size_t remote_log_read(uint32_t from, char *out, size_t outsz, uint32_t *new_cursor, size_t *dropped)
{ (void)from; (void)out; (void)outsz; if (new_cursor) *new_cursor = 0; if (dropped) *dropped = 0; return 0; }
uint32_t remote_log_cursor_now(void) { return 0; }
void remote_log_dump(int max_lines) { (void)max_lines; printf("remote support is not built into this firmware.\n"); }
void remote_log_exclude_task(void *task_handle) { (void)task_handle; }
#endif
