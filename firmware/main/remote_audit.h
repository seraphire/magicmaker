// ---------------------------------------------------------------------------
// remote_audit.h - the on-device record of remote-support activity
// (docs/remote-support.md §10): every session start/end, routed command,
// refusal and proxied write.
//
// NO RAM ring. The very first version kept one (200 * ~88 bytes = 17.6 KB,
// permanently in .bss - see the hardware review that caught it: a device
// with remote support compiled in but its policy DISABLED still carried that
// cost, because a `static` array is sized into the image whether or not the
// code path that uses it ever runs).
//
// APPEND-ONLY, two files, chosen for the device's health (Ben, 16 Sep:
// "whatever is best for the overall health of the device"):
//   - Records are fixed-size and only ever appended to REMOTE_AUDIT_PATH, one
//     fopen("ab") / fwrite / fclose per note - no handle kept open, so nothing
//     sits unflushed at a power cut, and each note touches only the file's
//     last block (least flash wear). The v2 ring patched a record mid-file
//     and rewrote a header at offset 0 on every note, which on copy-on-write
//     LittleFS rewrote most of the 17.6 KB file: 501-788 ms and ~7 K of RAM
//     per note on magic2 (15 Sep).
//   - At REMOTE_AUDIT_MAX records the file is renamed to
//     REMOTE_AUDIT_OLD_PATH (replacing the previous one) and a fresh file
//     starts, so the household sees the last REMOTE_AUDIT_MAX to
//     2 * REMOTE_AUDIT_MAX entries.
//   - No header: counts come from file sizes at load. LittleFS commits a
//     file's size atomically at close, so a power cut can leave at most a
//     short tail, which load detects (size not a multiple of a record) and
//     rotates away before the next append. Each record also carries a CRC,
//     so a record damaged any other way reads as "(damaged entry)", never as
//     garbage text.
//   - Rotation is rename(.log -> .old) over the old one (atomic on LittleFS);
//     only if that fails is .old removed and the rename tried again. A power
//     cut between those leaves the full .log, which rotates on the next note -
//     one of the two files always survives. If the current file ends in a
//     partial record and the rename still fails, the note is DROPPED rather
//     than appended after the partial record (a lost entry beats a misaligned
//     log), and the rotation is retried on the next note.
//
// Deliberately free of ESP-IDF and of any clock dependency (the caller
// supplies day/minute, already resolved) so this is pure stdio/POSIX and can
// be linked into test/host with the same fs_shim.h treatment as assets.c and
// binflag.c - see test/host/Makefile.
// ---------------------------------------------------------------------------
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define REMOTE_AUDIT_MAX          200   // records per file; up to 2x this are visible
#define REMOTE_AUDIT_TEXT_MAX     80
#define REMOTE_AUDIT_PATH         "/spiffs/.remote-audit.log"
#define REMOTE_AUDIT_OLD_PATH     "/spiffs/.remote-audit.old"
#define REMOTE_AUDIT_TMP_PATH     "/spiffs/.remote-audit.tmp"   // legacy conversion only
// The v2 ring file (magic "RAU2", 8-byte header, 200 slots). Converted once
// at load into REMOTE_AUDIT_OLD_PATH, oldest first, then removed.
#define REMOTE_AUDIT_LEGACY_PATH  "/spiffs/.remote-audit.bin"

typedef struct {
    int32_t  day;      // days since the epoch
    uint16_t minute;   // minute of the local day, 0-1439
    uint16_t crc;      // CRC-16/CCITT over day, minute and text (was padding in v2)
    char     text[REMOTE_AUDIT_TEXT_MAX];
} remote_audit_rec_t;  // 88 bytes, same size as v2's record

// remote_audit_load() results, for the caller's log line.
#define REMOTE_AUDIT_NO_LEGACY          (-1)  // nothing to convert (the normal case)
#define REMOTE_AUDIT_LEGACY_UNREADABLE  (-2)  // old file not in the v2 format: removed
#define REMOTE_AUDIT_LEGACY_KEPT        (-3)  // conversion failed (e.g. disk full): old file kept, retried next load

// Recover the record counts from the files, converting a v2 ring file first
// if one exists. Returns the number of entries converted (>= 0), or one of
// the REMOTE_AUDIT_* results above. Safe with no files at all. Also the reset
// between host-test cases.
int  remote_audit_load(void);

// Append one record (one open/write/close). `text` is truncated to
// REMOTE_AUDIT_TEXT_MAX-1. Returns when the record is committed or failed -
// callers audit a request BEFORE running it.
void remote_audit_note_ts(int32_t day, uint16_t minute, const char *text);

// 0 .. 2 * REMOTE_AUDIT_MAX.
int  remote_audit_count(void);

// Newest first: index 0 is the most recent entry, across both files (the
// current file's records, then the previous file's). Returns false past
// count(). A record failing its CRC comes back as "(damaged entry)".
bool remote_audit_get(int i, remote_audit_rec_t *out);

// The same order as get(0), get(1), ..., but opening each file once: calls
// fn for up to `max` entries (max <= 0: all), newest first. Returns how many
// were delivered. Use this for dumps - get() reopens the file per entry.
int  remote_audit_foreach(int max, void (*fn)(const remote_audit_rec_t *r, void *ctx), void *ctx);
