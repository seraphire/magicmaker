// ---------------------------------------------------------------------------
// remote_log.h - an ~8 KB RAM ring fed by esp_log_set_vprintf(), so a remote
// operator can read recent log history (`log` over the socket) and tail it
// live, without a second copy of every ESP_LOG call site.
//
// Installed only when CONFIG_MM_REMOTE_SUPPORT=y (remote.c calls
// remote_log_install() once, from remote_start()). Compiles to stubs
// otherwise, same as remote.c/remote.h.
// ---------------------------------------------------------------------------
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

// Hook esp_log_set_vprintf(), chaining to whatever was installed before
// (USB's own log output is unaffected - this only ADDS a copy into the ring).
// Cheap and safe to call even when nothing is connected: the hook itself is
// tiny, and it no-ops (beyond chaining through) until remote_log_alloc() has
// actually given it a ring to write into.
void remote_log_install(void);

// Allocate the 4 KB ring on the heap. Called by remote.c only once it has
// decided to actually connect (policy on, secret+url present, no sync
// running) - never unconditionally, and never as a `static` array: a
// hardware run measured 8 KB of permanent .bss from an earlier version that
// got this wrong. Returns false (and leaves logging as a no-op) if the
// allocation fails. Idempotent.
bool remote_log_alloc(void);

// Give the ring back. Resets the read cursor space too - a fresh
// remote_log_alloc() after this starts empty, which is correct: a `log.tail`
// or `log` from a NEW connection was never promised history from before it.
void remote_log_free(void);

bool remote_log_allocated(void);

// Copy up to `outsz` bytes starting at ring-position `from` into `out`.
// `from`/`*new_cursor` are absolute byte counters (monotonic, never wrap) -
// callers keep the returned cursor and pass it back next time. If the writer
// has lapped the requested position, `*dropped` is set to how many bytes were
// lost and `from` is silently advanced to the oldest byte still held.
size_t remote_log_read(uint32_t from, char *out, size_t outsz,
                        uint32_t *new_cursor, size_t *dropped);

// The current write position - what a fresh `log.tail on` should start
// reading from (so tailing shows only what's logged AFTER it was requested).
uint32_t remote_log_cursor_now(void);

// Print the whole ring's last `max_lines` lines to stdout (0 = all of it).
// Used by the `log` CLI command, on USB and (session-gated, audited) remote.
void remote_log_dump(int max_lines);

// Exclude a task's own output from the ring - used once, for the worker task
// that also drives the live tail pump, so a tail frame can never feed itself.
void remote_log_exclude_task(void *task_handle);
