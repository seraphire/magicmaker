#include "myname.h"
#include "audio.h"       // AUDIO_VARIANT_MAX - a take is a variant
#include "media.h"       // MEDIA_SLUG_MAX
#include "address.h"     // ADDR_CLIP_LEN
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>

// The limits are restated in myname.h so the header stays free of the modules
// that own them. These keep the restatement honest.
_Static_assert(MYNAME_TAKE_MAX == AUDIO_VARIANT_MAX, "a take is an audio.c variant");
_Static_assert(MYNAME_TAKE_MAX <= 32, "myname_free_take reads a 32-bit map");
_Static_assert(MYNAME_SLUG_LEN == MEDIA_SLUG_MAX, "a voice is a pack slug");
_Static_assert(MYNAME_ID_LEN == ADDR_CLIP_LEN, "the longest id is an address clip");

static bool word_ok(const char *s, size_t max_len, bool underscore)
{
    size_t n = strlen(s);
    if (n == 0 || n > max_len) return false;
    if (s[0] == '-' || s[n - 1] == '-') return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c >= 'a' && c <= 'z') continue;
        if (c >= '0' && c <= '9') continue;
        if (c == '-') continue;
        if (c == '_' && underscore) continue;
        return false;                 // covers '.', '/', '\\', upper case, spaces
    }
    return true;
}

// Does `s` end in -<digits>? That spelling belongs to the variant parser.
static bool ends_in_take(const char *s)
{
    const char *dash = strrchr(s, '-');
    if (!dash || !dash[1]) return false;
    for (const char *d = dash + 1; *d; d++)
        if (*d < '0' || *d > '9') return false;
    return true;
}

bool myname_slug_ok(const char *slug)
{
    return slug && word_ok(slug, MYNAME_SLUG_LEN - 1, true);
}

bool myname_id_ok(const char *id)
{
    if (!id || !word_ok(id, MYNAME_ID_LEN - 1, false)) return false;
    if (ends_in_take(id)) return false;
    // The anonymous fallback the personal closers rest on (countdown.c). A
    // household recording of it would stand in for every unnamed person.
    if (strcmp(id, "somebody") == 0 || strcmp(id, "somebody-poss") == 0) return false;
    return true;
}

bool myname_dir(const char *voice, char *out, size_t sz)
{
    if (!out || !sz) return false;
    int n;
    if (!voice || !voice[0])           n = snprintf(out, sz, MYNAME_ROOT "name");
    else if (!myname_slug_ok(voice)) { out[0] = '\0'; return false; }
    else                               n = snprintf(out, sz, MYNAME_ROOT "pak/%s/name", voice);
    if (n <= 0 || (size_t)n >= sz) { out[0] = '\0'; return false; }
    return true;
}

bool myname_path(const char *voice, const char *id, int take, const char *ext,
                 char *out, size_t sz)
{
    if (!out || !sz) return false;
    out[0] = '\0';
    if (!myname_id_ok(id) || take < 0 || take >= MYNAME_TAKE_MAX) return false;
    if (!ext || (strcasecmp(ext, ".wav") != 0 && strcasecmp(ext, ".mp3") != 0)) return false;

    char dir[MYNAME_DIR_MAX];
    if (!myname_dir(voice, dir, sizeof(dir))) return false;

    int n = take ? snprintf(out, sz, "%s/%s-%d%s", dir, id, take, ext)
                 : snprintf(out, sz, "%s/%s%s", dir, id, ext);
    if (n <= 0 || (size_t)n >= sz) { out[0] = '\0'; return false; }
    return true;
}

int myname_split(const char *name, char *id, size_t id_sz, const char **ext)
{
    if (id && id_sz) id[0] = '\0';
    if (!name || !id || !id_sz) return -1;

    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) return -1;
    if (strcasecmp(dot, ".wav") != 0 && strcasecmp(dot, ".mp3") != 0) return -1;

    char stem[MYNAME_ID_LEN + 4];              // id + "-31"
    size_t len = (size_t)(dot - name);
    if (len >= sizeof(stem)) return -1;
    memcpy(stem, name, len);
    stem[len] = '\0';

    int take = 0;
    if (ends_in_take(stem)) {
        char *dash = strrchr(stem, '-');
        // "joe-02" and "joe-0" are spellings nothing here writes; the player
        // would read them as takes 2 and 0, and a delete by take would miss them.
        if (dash[1] == '0' || strlen(dash + 1) > 2) return -1;
        long v = strtol(dash + 1, NULL, 10);
        if (v >= MYNAME_TAKE_MAX) return -1;   // the player ignores these too
        take = (int)v;
        *dash = '\0';
    }

    if (!myname_id_ok(stem) || strlen(stem) >= id_sz) return -1;
    strcpy(id, stem);
    if (ext) *ext = dot;
    return take;
}

int myname_free_take(uint32_t taken)
{
    for (int v = 0; v < MYNAME_TAKE_MAX; v++)
        if (!(taken & (1u << v))) return v;
    return -1;
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

myname_kind_t myname_sniff(const uint8_t *b, size_t n, const char **why)
{
    const char *unused;
    if (!why) why = &unused;
    *why = "not a WAV or MP3";
    if (!b || n < 4) return MYNAME_BAD;

    if (memcmp(b, "RIFF", 4) == 0) {
        if (n < 12 || memcmp(b + 8, "WAVE", 4) != 0) { *why = "RIFF, but not a WAV"; return MYNAME_BAD; }

        // Walk the chunks the way audio.c does, so a LIST or fact chunk ahead of
        // fmt is accepted here exactly when the player would accept it.
        size_t off = 12;
        while (off + 8 <= n) {
            uint32_t csz = le32(b + off + 4);
            if (memcmp(b + off, "fmt ", 4) == 0) {
                if (csz < 16 || off + 8 + 16 > n) { *why = "WAV format chunk is cut short"; return MYNAME_BAD; }
                const uint8_t *f = b + off + 8;
                uint16_t fmt  = le16(f);
                uint16_t ch   = le16(f + 2);
                uint32_t rate = le32(f + 4);
                uint16_t bits = le16(f + 14);
                if (fmt != 1 && fmt != 0xFFFE) { *why = "WAV must be plain PCM, not compressed or floating point"; return MYNAME_BAD; }
                if (bits != 16)                { *why = "WAV must be 16-bit"; return MYNAME_BAD; }
                if (ch < 1 || ch > 2)          { *why = "WAV must be mono or stereo"; return MYNAME_BAD; }
                if (rate < 8000 || rate > 48000) { *why = "WAV sample rate must be 8000-48000 Hz"; return MYNAME_BAD; }
                *why = NULL;
                return MYNAME_WAV;
            }
            if (memcmp(b + off, "data", 4) == 0) { *why = "WAV has no format chunk before its audio"; return MYNAME_BAD; }
            uint64_t step = 8 + (uint64_t)csz + (csz & 1);   // chunks are word-aligned
            if (step > (uint64_t)(n - off)) break;
            off += (size_t)step;
        }
        *why = "WAV format chunk is not in the first bytes of the file";
        return MYNAME_BAD;
    }

    if (memcmp(b, "ID3", 3) == 0 || (b[0] == 0xFF && (b[1] & 0xE0) == 0xE0)) {
        *why = NULL;
        return MYNAME_MP3;
    }
    return MYNAME_BAD;
}
