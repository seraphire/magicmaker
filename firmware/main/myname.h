// ---------------------------------------------------------------------------
// myname.h - where the household's own name recordings are filed, and what
// may be filed there.
//
// cd_name() has always looked in my/ first, and nothing ever wrote to it - so a
// household could not be named in its own voice without a USB cable and a
// filename it had to guess. This is the grammar the upload route and the
// resolver share, kept free of the filesystem so the host tests run it as-is.
//
// Two scopes, and only two:
//
//   my/name/<id>                 every voice uses it
//   my/pak/<slug>/name/<id>      only that voice does
//
// By SLUG, never by pack number - see media.h. A number is device-local and is
// never reused, so a reinstalled voice would come back under a new one and the
// recording would be stranded where nothing asks for it.
//
// A take is an audio.c variant: <id>.wav is take 0, <id>-2.wav is take 2. That
// is why an id may not END in -<digits> - "joe-2" is take 2 of "joe", not a
// name - and it is the whole reason this file exists rather than a sanitiser.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MYNAME_ROOT      "/spiffs/my/"
#define MYNAME_ID_LEN    24   // == ADDR_CLIP_LEN: an address clip is the longest id
#define MYNAME_SLUG_LEN  32   // == MEDIA_SLUG_MAX
#define MYNAME_TAKE_MAX  32   // == AUDIO_VARIANT_MAX
#define MYNAME_DIR_MAX   (sizeof(MYNAME_ROOT "pak/") - 1 + (MYNAME_SLUG_LEN - 1) + sizeof("/name"))
#define MYNAME_PATH_MAX  96

// A name id that can be a file: [a-z0-9-], 1-23 characters, no dash at either
// end, not ending in -<digits>, and not the reserved anonymous fallback.
bool myname_id_ok(const char *id);

// An installed pack's slug as it may appear in a path: [a-z0-9_-], 1-31, no
// dash at either end. Says nothing about whether the pack is installed.
bool myname_slug_ok(const char *slug);

// "/spiffs/my/name" for an empty or NULL voice, "/spiffs/my/pak/<slug>/name"
// otherwise. False for a slug that fails myname_slug_ok().
bool myname_dir(const char *voice, char *out, size_t sz);

// The file for one take. `ext` is ".wav" or ".mp3", either case.
bool myname_path(const char *voice, const char *id, int take, const char *ext,
                 char *out, size_t sz);

// Read a directory entry back: "joe-poss-3.mp3" -> id "joe-poss", take 3, ext
// ".mp3". -1 for anything that is not a take this module could have written,
// which includes the upload's own temp file.
int myname_split(const char *filename, char *id, size_t id_sz, const char **ext);

// The lowest take not set in `taken` (bit N = take N present), or -1 if full.
int myname_free_take(uint32_t taken);

typedef enum { MYNAME_BAD = 0, MYNAME_WAV, MYNAME_MP3 } myname_kind_t;

// Judge an upload on its first bytes. A WAV has to be one audio.c will play -
// 16-bit PCM, mono or stereo - because the player refuses anything else at the
// moment somebody taps, which is the worst time to find out. `why` explains a
// MYNAME_BAD in words a person can act on.
myname_kind_t myname_sniff(const uint8_t *b, size_t n, const char **why);
