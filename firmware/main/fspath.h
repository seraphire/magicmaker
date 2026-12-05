// ---------------------------------------------------------------------------
// fspath.h - which storage paths a file browser may list, read or delete.
//
// The web file browser (and the `files` console command) takes a path from the
// other side of a network. Everything that decides whether that path is allowed
// lives here, in one pure function with no filesystem and no ESP-IDF, so the
// host tests can walk every case - a path check that is only exercised by
// clicking around a page is a path check nobody has tested.
//
// Paths are RELATIVE to the storage root ("pak/1/set/1/tail-3.mp3"). They are
// REFUSED, never repaired: a path that would need cleaning up is not a path
// this device wrote. The rules, strictest last:
//
//   LIST    any directory on storage, "" being the root
//   READ    an audio file (.mp3/.wav) at the top level or under pak/, sys/, my/
//   DELETE  an audio file under my/ - the household's own recordings, and the
//           only place a delete means what it says:
//             pak/  is put back by the next asset sync, so a delete there is
//                   silently undone - remove a clip from the PACK instead
//             sys/  is the floor every voice falls back to
//             top   holds the image's own sounds (the boot chime among them),
//                   and uploaded cues have /api/sound/delete
//
// BAD: a leading '/', "." or ".." segments, empty segments, anything outside
// [A-Za-z0-9._-/], or longer than FSPATH_REL_MAX.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>

#define FSPATH_ROOT     "/spiffs"
#define FSPATH_REL_MAX  80
#define FSPATH_FULL_MAX (sizeof(FSPATH_ROOT) + 1 + FSPATH_REL_MAX)

// LEFTOVER: any file under pak/ - the path half of "is this a leftover". The
// other half (no installed pack lists it, so no sync would put it back) needs
// the install record, so it is asked in binflag.c's bin_move, not here.
typedef enum { FSPATH_LIST, FSPATH_READ, FSPATH_DELETE, FSPATH_LEFTOVER } fspath_op_t;
typedef enum { FSPATH_OK = 0, FSPATH_BAD, FSPATH_DENIED } fspath_rc_t;

// Check `rel` for `op`. On FSPATH_OK, `full` holds the absolute path
// ("/spiffs" for the root). Otherwise `full` is emptied and `*why` (optional)
// says why, in words fit for an HTTP error body.
fspath_rc_t fspath_check(const char *rel, fspath_op_t op,
                         char *full, size_t full_sz, const char **why);

// True for a name ending .mp3 or .wav, any case.
bool fspath_is_audio(const char *name);
