#include "embedded.h"
#include <string.h>

#define CLIP(sym) extern const uint8_t _binary_##sym##_mp3_start[]; \
                  extern const uint8_t _binary_##sym##_mp3_end[];
CLIP(chime) CLIP(need_help) CLIP(wifi_setup) CLIP(wifi_trouble)
CLIP(browse_magicmaker) CLIP(update_failed) CLIP(update_done)

static const struct { const char *name; const uint8_t *start, *end; } T[] = {
#define ROW(n, sym) { n, _binary_##sym##_mp3_start, _binary_##sym##_mp3_end }
    ROW("chime",             chime),
    ROW("need-help",         need_help),          // = spiffs/sys/prompt/need-help.mp3
    ROW("wifi-setup",        wifi_setup),
    ROW("wifi-trouble",      wifi_trouble),
    ROW("browse-magicmaker", browse_magicmaker),
    ROW("update-failed",     update_failed),
    ROW("update-done",       update_done),
#undef ROW
};

const char *embedded_find(const char *logical, const uint8_t **data, size_t *len)
{
    if (!logical) return NULL;
    const char *base = strrchr(logical, '/');
    base = base ? base + 1 : logical;
    size_t n = strcspn(base, ".");                    // compare without the extension
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
        if (strlen(T[i].name) == n && strncmp(T[i].name, base, n) == 0) {
            if (data) *data = T[i].start;
            if (len)  *len  = (size_t)(T[i].end - T[i].start);
            return T[i].name;
        }
    }
    return NULL;
}
