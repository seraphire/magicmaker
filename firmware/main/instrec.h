// ---------------------------------------------------------------------------
// instrec.h - installed.json, read and written a piece at a time.
//
// The install record maps every file a pack delivered to a prefix of its
// sha256, plus the pack state under "_pack". It used to be parsed whole with
// cJSON: the text in one block plus ~30 KB of small allocations for the tree,
// at the moment the boot sync is already holding a manifest. On magic2 that took
// heap low-water to 180 bytes (15 Sep 2026). PSRAM is reserved for the voice
// assistant, so the answer is not more memory but less of it.
//
// Here the file is streamed through a 256-byte window and never held whole.
// What stays in RAM is one table of small entries - a 64-bit hash of the path
// (the path text is not kept), the 8-byte hash prefix and some flags - in ONE
// allocation: 244 files is ~6 KB. A save streams the old file into the new one,
// applying the table as it goes, so paths it never changed are copied from
// flash rather than remembered.
//
// THE FILE FORMAT IS UNCHANGED: {"path":"<16 hex>", ..., "_pack":{...}}. Older
// firmware, assets_record_lists() and the host tests read it as before.
//
// A 64-bit path hash can in principle collide. At a few hundred paths the odds
// are around 1 in 10^14, and the cost of a collision is bounded: the record is
// a cache confirmed by hashing the file on any doubt, never the truth.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>

#define IR_HEX       16      // hash characters kept per file
#define IR_PACK_MAX  256     // the "_pack" object's text, kept whole
#define IR_PACK_KEY  "_pack"

typedef enum {
    IR_OK = 0,      // read
    IR_ABSENT,      // no file: a first run, not a fault
    IR_EMPTY,       // zero bytes
    IR_TOO_BIG,     // at or over the ceiling: ignored, never copied
    IR_MALFORMED,   // not the JSON object a record is: rebuilt by the next save
    IR_NOMEM,       // could not hold the table: never saved over
} ir_status_t;

typedef struct ir_table ir_table_t;

// Read `path` (refused at `max` bytes or more). *out always gets a table the
// rest of this API accepts - empty for anything but IR_OK - or NULL if even
// that could not be allocated, which every call below also accepts. `bytes`
// (optional) gets the file's size.
ir_status_t ir_load(const char *path, size_t max, ir_table_t **out, long *bytes);
void        ir_free(ir_table_t *t);

size_t ir_count(const ir_table_t *t);     // files listed (not counting _pack)
size_t ir_pending(const ir_table_t *t);   // files added since the last save

// Is `path` listed with this content? 1 = yes, 0 = listed but different or
// unreadable, -1 = not listed. `short_form` (optional) says whether the entry
// is already the IR_HEX-character prefix this build writes, as opposed to the
// full hash an older build left.
int  ir_match(const ir_table_t *t, const char *path, const char *sha, bool *short_form);
bool ir_has(const ir_table_t *t, const char *path);

// Record `path` as holding `sha` (64 or at least IR_HEX hex characters).
// False when it could not be kept: no memory, or a table that failed to load
// for lack of memory. The file is unaffected either way.
bool ir_set(ir_table_t *t, const char *path, const char *sha);
void ir_del(ir_table_t *t, const char *path);

// The "_pack" object's text, e.g. {"url":"...","version":"v3"}. False if none.
bool ir_pack(const ir_table_t *t, char *json, size_t sz);
// Replace it (NULL removes it). False if the text is too long to keep.
bool ir_pack_set(ir_table_t *t, const char *json);

typedef enum {
    IR_SAVED = 0,       // written and renamed into place
    IR_SAVED_SLIM,      // over `max`: only _pack was written (the cache is re-hashed next time)
    IR_REFUSED_NOMEM,   // the load could not hold the table: the old file is kept
    IR_SAVE_FAILED,     // an I/O failure or a record that changed underneath: old file kept
} ir_save_t;

// Stream the old file (when it loaded as a record) into `tmp` with this
// table's changes applied, then rename `tmp` over `path`. `bytes` (optional)
// gets the size written.
ir_save_t ir_save(ir_table_t *t, const char *path, const char *tmp, size_t max, size_t *bytes);

// Every usable file key in `path`, in file order, without a table. Returns the
// count, or -1 when the file is absent, too big or not a record.
int ir_each(const char *path, size_t max, void (*cb)(const char *key, void *ctx), void *ctx);
