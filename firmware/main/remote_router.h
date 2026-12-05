// ---------------------------------------------------------------------------
// remote_router.h - the device-side allowlists from support/PROTOCOL.md,
// "Device-side allowlists (default deny)".
//
// Pure string logic, deliberately with no ESP-IDF dependency: it takes a
// line/method/path and returns a bool, nothing else, so it can be linked into
// test/host and exercised with no board, no console, no NVS - the same
// reasoning fspath.c is tested that way. remote.c is the only real caller.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>

// Judges one whole CLI line exactly as the operator's `cli` frame carried it
// (e.g. "status", "person joe", "files rm my/joe-1.wav"), already trimmed of
// leading/trailing space. Default-deny: a command this table has never heard
// of - including one added to cli.c after this file was written - is refused,
// not merely unrecognised. See PROTOCOL.md's CLI table for the source list.
bool remote_router_cli_allowed(const char *line);

// Judges one proxied HTTP request (method + path, query string tolerated on
// path). Implements PROTOCOL.md's HTTP table: GET /api/* except the two
// audio-bearing routes (this channel is text-only, capped at 16 KB - see
// remote.c's proxy comment for why those two are refused rather than
// truncated), and exactly three POST paths. Everything else, 403.
bool remote_router_http_allowed(const char *method, const char *path);
