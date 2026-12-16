// bootlog - the device's own log, kept in memory from power-on and readable
// over the LAN at GET /api/log, so a timing question can be answered hours
// later without a cable (opening the USB console restarts the reader, which
// throws away exactly the state somebody wanted to see).
//
// Three parts, so idle chatter can never push out what matters:
//   boot   - the first BOOTLOG_BOOT_BYTES of output after power-on, pinned.
//            Once full it stops; nothing ever overwrites it.
//   clips  - the last BOOTLOG_CLIP_LINES per-clip timing lines (audio.c),
//            kept apart from the general log for the same reason.
//   recent - a ring of everything else, newest kept.
//
// All of it lives in PSRAM (8 MB, nearly all free), allocated once at install
// and never freed. If PSRAM is missing the log just stays off.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_http_server.h"

#define BOOTLOG_BOOT_BYTES   (48 * 1024)
#define BOOTLOG_RING_BYTES   (64 * 1024)
#define BOOTLOG_CLIP_LINES   64
#define BOOTLOG_CLIP_LEN     200

// Hook esp_log. Call as early in app_main as possible: whatever is logged
// before this goes only to the console.
void bootlog_install(void);

// One per-clip timing line (no trailing newline needed). Also logged normally.
void bootlog_clip(const char *line);

// Empty the recent ring and the clip lines (after someone has downloaded them).
// The boot section stays: it is pinned on purpose, and is only ever one boot.
void bootlog_clear(void);

// Stream the log as text/plain. part: NULL or "all", "boot", "clips", "recent".
esp_err_t bootlog_send(httpd_req_t *req, const char *part);
