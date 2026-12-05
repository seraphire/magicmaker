// ---------------------------------------------------------------------------
// remote.h - device side of docs/remote-support.md: an outbound WSS
// management channel, HMAC device auth, and an interactive session gated by
// remote_router.c's default-deny tables.
//
// Compiles to nothing but a stub when CONFIG_MM_REMOTE_SUPPORT is unset - see
// remote.c. Every declaration below exists in both builds so main.c and
// cli.c never need an #if around a call site.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include "esp_err.h"

// A heavy-work sync/check was skipped because remote support could not
// confirm it had released its memory in time (remote_heavy_work_begin()
// returned false - see below) or because another sync/update was already in
// progress (assets_heavy_lock() in assets.c). Its own code rather than
// ESP_ERR_INVALID_STATE (which real ESP-IDF OTA calls already return for
// unrelated reasons - a caller that can't tell those apart could print a
// misleading "skipped, retry" for an actual install failure) or ESP_FAIL
// (indistinguishable from a real network/host failure - callers need to
// retry SOON, not wait out a full housekeeping period, and need to say so).
//
// 0x20000 is the same "above every ESP-IDF base, and not in IDF's own name
// table" trick assets.h uses for ESP_ERR_ASSETS_BASE (0x10000) - offset by
// 0x10000 from that so the two families can never collide. Log it as a
// number (0x%x); esp_err_to_name() would answer "UNKNOWN ERROR".
//
// Visible in both remote ON and OFF builds (this header carries no #if) so
// callers (assets.c, ota.c, cli.c, main.c) never need one either.
#define ESP_ERR_REMOTE_BASE  0x20000
#define ESP_ERR_REMOTE_BUSY  (ESP_ERR_REMOTE_BASE + 1)

// Start the transport. Call once, after Wi-Fi STA holds an IP (main.c's
// online_setup()). Reads policy/url/secret from NVS itself; a disabled
// policy, or a missing secret/url, means this returns having opened no
// socket at all - never a socket that simply stays unauthenticated. Starts
// its own tasks and returns immediately; never blocks on a connect.
void remote_start(void);

// True for as long as an authenticated operator is attached RIGHT NOW - not
// "the management socket is connected" (docs/remote-support.md §3: "connected
// is not controlled"). Read-only outside remote.c; drives the LED indicator
// from inside it.
bool remote_session_active(void);

// Called from the SYNCING task (never remote's own worker/conn tasks - see
// below) immediately before it starts heavy network/flash work: a pack sync
// (assets.c's assets_sync_pack() wrapper) or a manifest/OTA check (ota.c's
// ota_update_from_manifest() wrapper), and from main.c right after each
// s_housekeeping_busy = true. Ends any live session (session.ack detached,
// reason "device busy: sync in progress") and tears the socket all the way
// down - not just a buffer park - so remote competes for zero heap during the
// sync. See docs/remote-support.md §13/§14.
//
// Returns true when there was nothing to tear down (the common case: no
// s_client, no session, and no connect in flight) or the worker confirmed
// teardown within 2000 ms. Returns false on a 2000 ms timeout (the worker
// was mid-job, OR a connect was still in flight and never released s_client
// in time - see the ownership rule below) OR when called from remote's own
// worker task, which would otherwise deadlock waiting on itself - a caller
// that gets false MUST NOT proceed with the heavy work this call, and must
// retry on its next cycle instead. Never blocks longer than 2 s either way.
//
// Ownership rule: exactly ONE task ever destroys a given client. The worker
// task normally owns every teardown (it owns the session/buffers/client).
// The ONE exception: while s_connecting is set, remote_conn_task owns
// s_client outright - it may be mid esp_websocket_client_init()/_start(), or
// mid its own re-check teardown (whose _stop() blocks until the client task
// exits, which can take a while). The worker must not read or touch
// s_client during that window - it waits for s_connecting to clear first
// (nearly all of its 2 s budget), and gives up rather than risk a double
// destroy if the conn task is still in there when that wait runs out.
// Safe for the conn task to own a client at all only because no session can
// exist before auth completes, so there is nothing for the worker to own
// yet. See remote.c's do_connect() and its
// reconnect branch.
bool remote_heavy_work_begin(void);

// --- USB-only CLI surface (cli.c's `remote ...` family) ---------------------
// Never call these from anywhere reachable over the socket - remote_router.c
// keeps "remote" off the allowlist for exactly this reason, checked
// independently of whatever this table says.
void remote_cli_set_url(const char *url);          // "" clears back to the compiled default
void remote_cli_set_secret_hex(const char *hex64);  // "" clears it; must be 64 lower-hex chars otherwise
void remote_cli_set_policy(int on);                 // 0 = off, 1 = on
void remote_cli_status(void);                       // prints the `remote` report; never prints the secret
void remote_cli_audit_dump(int max);                // `remote audit [n]` - reads straight from disk, no RAM copy
