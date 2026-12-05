#include "fspath.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>

bool fspath_is_audio(const char *name)
{
    if (!name) return false;
    const char *dot = strrchr(name, '.');
    return dot && (strcasecmp(dot, ".mp3") == 0 || strcasecmp(dot, ".wav") == 0);
}

static fspath_rc_t fail(fspath_rc_t rc, const char *msg, char *full, size_t full_sz,
                        const char **why)
{
    if (full && full_sz) full[0] = '\0';
    if (why) *why = msg;
    return rc;
}

fspath_rc_t fspath_check(const char *rel, fspath_op_t op,
                         char *full, size_t full_sz, const char **why)
{
    if (why) *why = NULL;
    if (!rel || !full || full_sz == 0) return fail(FSPATH_BAD, "no path", full, full_sz, why);
    if (rel[0] == '/') return fail(FSPATH_BAD, "paths are relative to storage - no leading /", full, full_sz, why);

    size_t len = strlen(rel);
    if (len > FSPATH_REL_MAX) return fail(FSPATH_BAD, "path too long", full, full_sz, why);

    // A trailing slash names a directory, which only a listing asks for.
    // Stripped into a copy so the checks below see one spelling.
    char p[FSPATH_REL_MAX + 1];
    memcpy(p, rel, len + 1);
    if (len && p[len - 1] == '/') {
        if (op != FSPATH_LIST) return fail(FSPATH_BAD, "a file path cannot end in /", full, full_sz, why);
        p[--len] = '\0';
    }

    for (size_t i = 0; i < len; i++) {
        char c = p[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
               || c == '.' || c == '_' || c == '-' || c == '/';
        if (!ok) return fail(FSPATH_BAD, "unexpected character in path", full, full_sz, why);
    }

    // Segment by segment, on the text: no empty ones and no "." or "..". Never
    // by resolving it - there is no realpath() on this filesystem to trust.
    if (len) {
        const char *seg = p;
        for (;;) {
            const char *slash = strchr(seg, '/');
            size_t n = slash ? (size_t)(slash - seg) : strlen(seg);
            if (n == 0) return fail(FSPATH_BAD, "empty path segment", full, full_sz, why);
            if ((n == 1 && seg[0] == '.') || (n == 2 && seg[0] == '.' && seg[1] == '.'))
                return fail(FSPATH_BAD, "\".\" and \"..\" are not allowed", full, full_sz, why);
            if (!slash) break;
            seg = slash + 1;
        }
    }

    // The top directory, or "" for a file sitting at the root.
    char top[8] = "";
    const char *first = strchr(p, '/');
    if (first) {
        size_t n = (size_t)(first - p);
        if (n < sizeof(top)) { memcpy(top, p, n); top[n] = '\0'; }
        else                 { strcpy(top, "?"); }       // longer than any root we allow
    }
    bool at_root = (first == NULL);

    if (op == FSPATH_READ || op == FSPATH_DELETE) {
        if (!len) return fail(FSPATH_BAD, "no file named", full, full_sz, why);
        if (!fspath_is_audio(p))
            return fail(FSPATH_DENIED, "only .mp3 and .wav files", full, full_sz, why);
    }
    if (op == FSPATH_LEFTOVER) {
        if (!len) return fail(FSPATH_BAD, "no file named", full, full_sz, why);
        if (strcmp(top, "pak") != 0)
            return fail(FSPATH_DENIED, "only files under pak/ can be leftovers", full, full_sz, why);
    }
    if (op == FSPATH_READ
        && !(at_root || !strcmp(top, "pak") || !strcmp(top, "sys") || !strcmp(top, "my")))
        return fail(FSPATH_DENIED, "only audio at the top level or under pak/, sys/ or my/",
                    full, full_sz, why);
    if (op == FSPATH_DELETE && strcmp(top, "my") != 0) {
        const char *msg =
              !strcmp(top, "pak") ? "pak/ is restored by the next asset sync - remove the clip from the pack instead"
            : !strcmp(top, "sys") ? "sys/ is the floor every voice falls back to - rebuild the image to change it"
            : at_root             ? "top-level sounds belong to the image; uploaded cues have /api/sound/delete"
                                  : "only recordings under my/ can be deleted";
        return fail(FSPATH_DENIED, msg, full, full_sz, why);
    }

    int w = len ? snprintf(full, full_sz, "%s/%s", FSPATH_ROOT, p)
                : snprintf(full, full_sz, "%s", FSPATH_ROOT);
    if (w < 0 || (size_t)w >= full_sz) return fail(FSPATH_BAD, "path too long", full, full_sz, why);
    return FSPATH_OK;
}
