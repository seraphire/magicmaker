// ---------------------------------------------------------------------------
// binflag.h - the recycle bin for my/, and removal flags for pack clips.
//
// THE BIN. Deleting a household recording (a name take, anything under my/)
// moves it to my/.bin/ instead of destroying it: a recording of somebody's
// child saying a name exists nowhere else, and a tap on the wrong row of a
// phone-sized list should be undoable. Each item is two files:
//
//   my/.bin/000042-joe-0.wav        the recording, moved (never copied)
//   my/.bin/000042-joe-0.wav.from   one line: where it came from
//
// The number is a SEQUENCE, not a time - the clock may be unset, and "oldest"
// has to mean something anyway. The next item takes the highest number already
// in the bin plus one, so nothing in the bin is ever overwritten.
//
// Retention: kept until somebody empties the bin, except that an upload which
// needs room takes it from the OLDEST binned items first (bin_purge_for).
//
// Invisible to everything that plays: the name resolver and /api/names read
// my/name/ and my/pak/<slug>/name/ only, and pack discovery reads pak/. A dot
// directory beside them is not a place any of them look.
//
// FLAGS. A pack or system clip cannot be deleted on the device (fspath.h says
// why), but it can be FLAGGED: a line in my/flags.txt, which no sync touches.
// Flags mark LEFTOVER files for clearing on the device itself - they are not a
// message to the pack source, and nothing off the device reads them. How a
// flagged leftover is then actually removed is still to be decided.
//
// Everything here reads and writes a line or a directory entry at a time. No
// allocation is bigger than a path: see assets.c on what a fragmented heap
// does to anything that needs one large block.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "fspath.h"

#define BIN_REL     "my/.bin"
#define BIN_ID_MAX  72            // "000042-" + a basename
#define FLAGS_REL   "my/flags.txt"
#define FLAGS_MAX   200

typedef enum {
    BF_OK = 0,
    BF_BAD,          // not a usable path or id                  -> 400
    BF_DENIED,       // a real path this cannot act on             -> 403
    BF_NOT_FOUND,    //                                            -> 404
    BF_CONFLICT,     // restoring onto something that is there     -> 409
    BF_FULL,         // the bin's numbering or the flag list is full -> 507
    BF_IO,           // the filesystem said no                     -> 500
} bf_rc_t;

// Move a recording under my/ into the bin. `id` gets its bin id.
bf_rc_t bin_move(const char *rel, char *id, size_t id_sz, const char **why);

// Put a binned item back where it came from. Refuses (BF_CONFLICT) when that
// path - or the same take under the other audio extension - is occupied.
bf_rc_t bin_restore(const char *id, char *to, size_t to_sz, const char **why);

// Remove one binned item for good.
bf_rc_t bin_delete(const char *id, const char **why);

// Remove everything in the bin for good. Returns how many items went.
int bin_empty(void);

// Remove binned items, oldest first, until at least `bytes_needed` have been
// freed or the bin is empty. Returns the bytes freed.
size_t bin_purge_for(size_t bytes_needed);

// Where a binned item came from. False if the id is not a bin id or the record
// of its origin is missing.
bool bin_origin(const char *id, char *from, size_t sz);

bool bin_id_ok(const char *id);          // "000042-joe-0.wav", audio, no sidecar
bool bin_is_sidecar(const char *name);   // "*.from"

// Flag (on) or unflag a pack or system clip. Idempotent.
bf_rc_t flag_set(const char *rel, bool on, const char **why);
bool    flag_is(const char *rel);
// Calls `cb` for every flagged path, in list order. Returns the count.
int     flag_each(void (*cb)(const char *rel, void *arg), void *arg);
