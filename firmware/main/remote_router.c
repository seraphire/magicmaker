// ---------------------------------------------------------------------------
// remote_router.c - one table, one file, default-deny.
//
// docs/remote-support.md §8: "a CLI command added next year is NOT remotely
// callable until somebody writes it into the table on purpose." That is the
// property this file exists to hold, more than today's exact contents of the
// tables - so a command not mentioned here, on either side, is refused. There
// is no denylist to fall through if this file is simply out of date.
//
// The NEVER list is checked FIRST and independently of the ALLOW table below
// it, so a command that gets added to the allow table by a future edit still
// cannot reach one of these - defence in depth against exactly the mistake
// this table exists to prevent (docs/remote-support.md §8, "never on the
// list, at any point, under any argument").
// ---------------------------------------------------------------------------
#include "remote_router.h"
#include <string.h>

// s starts with prefix, and prefix is either the whole line or ends at a
// space - so "occasion" does not also match a hypothetical "occasions" typo,
// and "person" alone (no id) is still caught by the NEVER-adjacent callers
// that require an argument.
static bool starts_with_word(const char *s, const char *prefix)
{
    size_t n = strlen(prefix);
    if (strncmp(s, prefix, n) != 0) return false;
    return s[n] == '\0' || s[n] == ' ';
}

static bool token_exact(const char *line, const char *word)
{
    size_t n = strlen(word);
    return strncmp(line, word, n) == 0 && line[n] == '\0';
}

// Never, under any argument - even one that would otherwise parse as a
// harmless read. See the file header.
static const char *const NEVER[] = {
    "remote",         // this router's own control surface (never itself)
    "factory-reset", "forget-wifi",
    // wifi-set strands the device by design if it is wrong: `forget-wifi` at
    // least falls back to the setup AP somebody can still reach, while a
    // wifi-set pointed at a network that does not exist leaves nothing on air
    // to connect to and no way back except physical access to the console. The
    // default-deny at the bottom of this function already refuses it, so this
    // line is belt and braces - but it is the entry that says it is deliberate,
    // and it is what stops a future broader `wifi-*` rule from quietly
    // admitting it.
    "wifi-set",
    "time-set", "dev-date",     // the clock audit timestamps are read against
    "www-local",                // ships arbitrary HTML to every future visitor
    "update-now", "ota-url",    // a second OTA path - docs/remote-support.md §12
    "assets-url", "channel",    // repoints the household's whole audio pack
    "set-name",                 // renames the Wi-Fi AP / mDNS identity
    "anim",                     // drives the strip directly - see §7: remote
                                 // must never be able to touch the indicator
    "update-mode",              // arms the SoftAP / firmware-upload path
    // update-check, sync-media: both run ON remote's own worker task (the
    // only place esp_console_run() runs). Both now call, deep inside,
    // remote_heavy_work_begin() - which would have that same worker task
    // wait on a confirmation only itself can ever give, from a job it can
    // never get around to running until the wait returns. A guard inside
    // remote_heavy_work_begin() refuses instead of deadlocking (compares
    // xTaskGetCurrentTaskHandle() against the worker handle), but that just
    // means these two would ALWAYS time out and ALWAYS skip the sync - never
    // a useful remote command, only a guaranteed failure. They also
    // contradict the rule these changes exist to enforce: heavy work and a
    // live session never coexist, so "run a sync while attached" is not a
    // request this router can grant even in principle. Use the settings page
    // (which reaches these paths without the remote session in the way) or
    // wait for the device's own housekeeping cycle.
    "update-check", "sync-media",
};

// Commands allowed with NO argument at all. wifi-scan alone takes an
// optional argument (an SSID) among what remains here - PROTOCOL.md lists it
// bare, so the remote form is the narrower one on purpose: an operator who
// wants a non-default target uses the device's own settings page, not this
// channel.
static const char *const BARE[] = {
    "status", "time", "wifi-report", "wifi-scan", "selftest",
    "needhelp", "feeds", "taplog", "audit", "calls",
};

// "files" [dir] | "files rm" <path>. Anything else under `files` (e.g. a
// future "files mkdir") is refused until this table is edited on purpose.
// fspath.c's my/-only rule still applies underneath `rm` - this is a second,
// independent gate, not the only one.
static bool files_allowed(const char *rest)
{
    if (rest[0] == '\0') return true;                     // bare "files"
    if (starts_with_word(rest, "rm")) {
        const char *path = rest + 2;
        while (*path == ' ') path++;
        return path[0] != '\0';                           // "files rm <path>"
    }
    return strchr(rest, ' ') == NULL;                      // "files <dir>", one token
}

// "person <id>" - exactly one argument, no sub-options.
static bool person_allowed(const char *rest)
{
    return rest[0] != '\0' && strchr(rest, ' ') == NULL;
}

// "log" [lines] - bare, or one all-digit argument (how many lines to show).
// Never a free-form argument: this is the same channel a `files rm` path
// travels over, and a numeric-only line count is the one shape that cannot
// be mistaken for anything else this table would need to reason about.
static bool log_allowed(const char *rest)
{
    if (rest[0] == '\0') return true;
    if (strchr(rest, ' ')) return false;
    for (const char *p = rest; *p; p++) if (*p < '0' || *p > '9') return false;
    return true;
}

bool remote_router_cli_allowed(const char *line)
{
    if (!line || !line[0]) return false;

    for (size_t i = 0; i < sizeof(NEVER) / sizeof(NEVER[0]); i++)
        if (starts_with_word(line, NEVER[i])) return false;

    for (size_t i = 0; i < sizeof(BARE) / sizeof(BARE[0]); i++)
        if (token_exact(line, BARE[i])) return true;

    if (starts_with_word(line, "person")) {
        const char *rest = line + 6;
        while (*rest == ' ') rest++;
        return person_allowed(rest);
    }
    if (starts_with_word(line, "files")) {
        const char *rest = line + 5;
        while (*rest == ' ') rest++;
        return files_allowed(rest);
    }
    if (starts_with_word(line, "log")) {
        const char *rest = line + 3;
        while (*rest == ' ') rest++;
        return log_allowed(rest);
    }

    return false;   // not on the table: default-deny
}

// path may carry a query string ("?dir=my"); compare only the part before it.
static bool path_is(const char *path, const char *p)
{
    size_t n = strlen(p);
    if (strncmp(path, p, n) != 0) return false;
    return path[n] == '\0' || path[n] == '?';
}

bool remote_router_http_allowed(const char *method, const char *path)
{
    if (!method || !path || path[0] != '/') return false;

    if (strcmp(method, "GET") == 0) {
        // GET /api/file returns the raw bytes of an audio clip, and the name-
        // recording routes (/api/names, /api/name/<slug>, /api/name/<slug>/
        // audio, ...) return audio the same way. This channel is JSON text
        // capped at 16 KB (PROTOCOL.md), and was never meant to carry binary
        // - bulk stays on HTTPS (docs/remote-support.md §12). Refused here,
        // at the allowlist, rather than fetched and then 403/415'd after the
        // fact: one mechanism decides what crosses this channel, not two.
        if (path_is(path, "/api/file"))            return false;
        if (strncmp(path, "/api/name", 9) == 0)     return false;   // /api/names*, /api/name/*
        return strncmp(path, "/api/", 5) == 0;
    }
    if (strcmp(method, "POST") == 0) {
        return path_is(path, "/api/file/delete")
            || path_is(path, "/api/file/bin")
            || path_is(path, "/api/file/flag");
    }
    return false;
}
