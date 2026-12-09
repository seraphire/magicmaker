// ---------------------------------------------------------------------------
// assets.h - ship MEDIA (and web assets) over the air, alongside firmware.
//
// esp_https_ota only swaps the app slot; sounds/animations live on the LittleFS
// data partition. This module syncs those files to match the manifest's
// "assets" section, downloading only the files whose sha256 differs from what's
// already installed (tracked in /spiffs/installed.json). Each file is streamed
// to "<name>.new", hash-verified, then atomically renamed over the original, so
// a power cut never leaves a half-written asset.
//
// Manifest "assets" section:
//   "assets": {
//     "base_url": "https://host/magicmaker/assets/",
//     "files": [
//       { "path": "Program/welcome-magic.wav", "sha256": "a1b2...", "bytes": 47554 },
//       ...
//     ],
//     "remove": [ "old-prompt.wav" ]   // optional: retire files no longer needed
//   }
// A file's on-flash path is /spiffs/<path>; <path> is sanitized (no "..",
// no leading '/', restricted charset) so a manifest can't escape the FS. The
// "remove" list is explicit (not "delete anything not in files") so a bad
// manifest can't wipe the device.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

// A manifest that is too big to apply. Its own code rather than ESP_FAIL,
// because the three ways a sync can end are three different facts about the
// world and a caller that cannot tell them apart cannot say anything useful:
//
//   ESP_OK + *deferred        the document is fine, this device is too old for
//                             it yet. Not a failure - see requires_fw below,
//                             and never allowed to block the firmware update
//                             that would qualify the device.
//   ESP_FAIL                  something went wrong out there: a file would not
//                             fetch, a hash did not match, the host went away.
//                             Retry and it may well work.
//   ESP_ERR_ASSETS_TOO_MANY_FILES
//                             the DOCUMENT is wrong and will be exactly as
//                             wrong on every retry. Nobody's network is at
//                             fault and nothing on the device can fix it; the
//                             thing that has to change is the manifest.
//
// 0x10000 is above every base ESP-IDF hands out (they all sit inside 16 bits),
// so this cannot collide with a code IDF adds later. It is not in IDF's name
// table either, so log it as a number - esp_err_to_name() answers "UNKNOWN
// ERROR" for it, which is worse than the digits.
#define ESP_ERR_ASSETS_BASE            0x10000
#define ESP_ERR_ASSETS_TOO_MANY_FILES  (ESP_ERR_ASSETS_BASE + 1)

// Sync the data FS to the "assets" section of a manifest JSON string. Downloads
// only changed/new files (per-file sha256 vs /spiffs/installed.json). A manifest
// with no "assets" section is a no-op success. Needs Wi-Fi up + clock set (TLS).
//
// `n_updated` (optional) receives the number of files actually downloaded.
// Returns ESP_OK if the FS matches the manifest (incl. "nothing to do"),
// ESP_ERR_ASSETS_TOO_MANY_FILES if it lists more files than can be applied (in
// which case NOTHING is applied), or ESP_FAIL if the manifest was malformed or
// any listed file failed to fetch/verify. Partial progress is persisted, so a
// re-run resumes.
esp_err_t assets_sync_json(const char *manifest_json, int *n_updated);

// Fetch and apply an audio PACK - a manifest of its own, at its own URL, holding
// only assets. This is what `assets_url` in the device config points at, and the
// reason it exists is that the firmware manifest is public: anything listed
// there is published, with no unlisted state. A pack is per device.
//
// Two gates the raw applier doesn't have:
//
//   "requires_fw": "1.2.0"  - a bank built for newer firmware may reference
//       clips that older code never asks for, which fails silently rather than
//       loudly. Below the floor, this logs and returns ESP_OK with 0 updated:
//       DEFERRED, not failed, so it can never block the very firmware update
//       that would qualify the device.
//
//   "version": "…"          - short-circuits the common case. Without it every
//       housekeeping cycle re-fetches the list to conclude nothing happened.
//       The applied version is stored WITH the URL it came from: once each
//       owner supplies their own audio, version 3 here and version 3 there are
//       unrelated documents, so a URL change invalidates automatically.
//
// A "firmware" object in a pack is ignored - firmware comes from manifest_url
// only, so a mistyped or hostile assets_url cannot talk a device into
// installing an image.
//
//   "include": [ "sets/xmas.json", "sets/halloween.json" ]
//
// Sub-packs, each an ordinary assets document, fetched and applied one at a
// time. Three themed occasions take the bank past 270 files against a 128-entry
// cap and a 16 KB buffer; splitting the document keeps peak memory flat where
// growing the buffer would not. Relative paths resolve against the parent
// manifest's directory. Depth 1 - an include inside an include is ignored.
//
// A failing sub-pack costs its own set, not the bank: the others still apply,
// but the run fails so the pack version isn't recorded and the next check
// retries. Per-set publishing falls out of this - tweaking one Christmas line
// republishes ~6 KB instead of re-listing 270 unchanged clips.
// `deferred` (optional) is set true when the firmware floor turned the sync
// away. Without it, "0 files, no errors" reads identically to "already up to
// date", which is the one thing a deferral must not look like.
//
// A top-level document over the file cap returns ESP_ERR_ASSETS_TOO_MANY_FILES
// and applies NOTHING - not its own files and not its includes. "Refuse the
// whole manifest" has to include the sets hanging off it, or the refusal leaves
// behind the same half-installed tree it exists to prevent.
//
// `force` skips the version short-circuit and checks every file against what is
// actually on flash. Pass it whenever a person asked for this sync: the
// short-circuit assumes nothing changed locally, and a file deleted on the
// device leaves the version unchanged, so a cached "already applied" is exactly
// the wrong answer to someone typing `sync-media` because a sound went missing.
// The scheduled path passes false - that's where the saved round trips matter.
esp_err_t assets_sync_pack(const char *url, const char *cur_fw,
                           int *n_updated, bool *deferred, bool force);

// True for the entire duration of a call to assets_sync_pack() above -
// including the installed.json load/re-hash it can trigger, which is the
// heap-heaviest part. remote.c gates connecting (and allocating its buffers)
// on this being false; see its own comment for why.
bool assets_sync_busy(void);

// One recursive lock shared by every heavy-work wrapper in the firmware -
// assets.c's own assets_sync_pack() and ota.c's ota_update_from_manifest() -
// so two syncs/checks never run at once regardless of which task started
// each (main.c's periodic housekeeping vs. a person typing `sync-media` or
// `update-now`, say). Lives here rather than in remote.c so both wrappers can
// reach it whether or not CONFIG_MM_REMOTE_SUPPORT is even on - remote
// support being disabled must not also disable "don't run two syncs at
// once". `wait_ms` is a plain millisecond wait (not a FreeRTOS TickType_t) so
// this header doesn't need to pull FreeRTOS types in just to declare this.
//
// Recursive: ota.c's wrapper holds it across its own nested call into
// assets_sync_pack(), on the SAME task - a plain mutex would deadlock there.
// Returns false if `wait_ms` elapses without acquiring it; the caller must
// not proceed and should report ESP_ERR_REMOTE_BUSY (remote.h) rather than
// running alongside another sync.
bool assets_heavy_lock(int wait_ms);
void assets_heavy_unlock(void);

// True for the entire span either assets_sync_pack() or
// ota_update_from_manifest() (or both, nested on the same task) is inside
// its own assets_heavy_lock() - i.e. a recursion-depth counter, not just
// "is the mutex held". This is what remote.c's heavy_work_now() gates on
// now, in place of the assets_sync_busy() || ota_check_busy() pair: it's the
// ONE signal that matches the lock those wrappers already serialise on.
bool assets_heavy_active(void);

// The pack version currently applied, or "" if none. Written into `out`.
void assets_pack_version(char *out, size_t sz);

// --- the receipt, and the layouts derived from it ---------------------------
//
// docs/upgrade-staging.md §3.1 and §5. The question these answer is the one
// the gift cannot be asked over a cable: DID THE PRE-LOAD FINISH, and which
// shapes of tree are on that flash right now.
//
// A layout is a SET, never a stored number. During a staged migration a device
// legitimately has both trees at once - that is the whole point of pre-loading
// - and a scalar has no true answer in the one state worth reporting. Derived
// every time it is asked for, from three facts that cannot disagree with the
// tree they describe:
//
//   bit 0   layout 1   v1's tree (flat cd/ + Program/). Witness: the FILE
//                      Program/start-mode (.wav or .mp3) - v1's PROMPT_START, a
//                      hard-coded path the old app cannot run without and not a
//                      pooled id, so its absence is unambiguous. A bare Program/
//                      directory is not evidence: nothing ever creates or
//                      removes one, so it would be a latch, not a probe.
//   bit 1   layout 2   v2's tree (sys/ + pak/<n>/ + my/). Witness: the FILE
//                      sys/prompt/start-mode (.mp3 or .wav), which the storage
//                      image and the system pack both carry. NOT asserted from
//                      STORAGE_LAYOUT: a unit that took V2 over the air (the
//                      gift) got a new APP and kept its old storage, so what
//                      this build's image holds says nothing about its flash.
//                      Until the pre-load lands sys/, the bit is honestly off.
//   bit n   layout n+1 whatever the last CLEAN pack run claimed, via "layout"
//                      beside "version" in its manifest. Absent is no claim.
//
// The receipt is not a second assertion about the tree. It is written by the
// one code path that has just sha256-verified every file in the document,
// includes and all, and by nothing else - so it can only ever say "complete"
// after complete is already true. A pack that half-landed leaves the previous
// receipt exactly where it was.
#define ASSETS_LAYOUT1_WITNESS  "/spiffs/Program/start-mode"      // + .wav or .mp3
#define ASSETS_LAYOUT2_WITNESS  "/spiffs/sys/prompt/start-mode"   // + .mp3 or .wav
#define ASSETS_LAYOUT_MAX       8                  // bits 0..7 of `layouts`
#define ASSETS_LAYOUT_BIT(n)    (1u << ((n) - 1))

typedef struct {
    // false when installed.json could not be read THIS TIME - oversize, out of
    // memory, or unparseable. That is not "no receipt", and a caller must say
    // nothing rather than report an empty pack the device did in fact apply.
    // Absent means leave alone at the far end; a wrong value does not.
    bool     readable;
    char     version[33];      // the last CLEAN run's version, "" if none
    int      layout;           // the layout that run claimed, 0 for no claim
    unsigned layouts;          // the bitmask above, with the claim folded in
} assets_receipt_t;

// Read-only; costs one parse of installed.json and one stat().
void assets_receipt(assets_receipt_t *out);

// The firmware version the last sync said it needed, when that sync came back
// DEFERRED. "" once a sync gets through. Recorded because the caller wants to
// tell somebody which version is wanted, and re-fetching the manifest just to
// re-read one string it already parsed would be silly.
const char *assets_pack_requires(void);

// Development override: while set, asset sync leaves www/* alone so a
// hand-flashed page survives. RAM only, off at every boot, and surfaced in
// `status` - see SHIPPING, "Testing a page change".
bool assets_www_local(void);
void assets_set_www_local(bool on);

// --- audit: what is actually on this device, versus what it thinks ----------
//
// The device is maintained remotely and will be maintained autonomously, so
// "somebody plugs a cable in and looks" is not an answer. Two things drift and
// neither is visible today:
//
//   ORPHANS. `remove` is explicit-only, and deliberately so - an implicit
//   "delete anything not listed" rule lets one bad manifest wipe the audio. The
//   cost of that correct decision is that files nothing lists any more simply
//   stay, across every migration, forever. Nothing counts them.
//
//   HEADROOM. installed.json is a fixed-ceiling document that grows with the
//   file count, and on 20 Aug it was ~10 files from the edge. That ceiling now
//   fails loudly (see installed_load), but loud is only useful to somebody
//   listening - the number belongs somewhere it can be READ, before it trips.
//
// AUDITING IS NOT COLLECTION. Nothing here deletes. `remove` stays the only way
// a file leaves, because an audit that tidied up would reintroduce exactly the
// implicit-delete hazard the explicit list exists to prevent - and it would do
// it from a code path nobody was reviewing as a deletion. This reports; a
// person (or a manifest) decides.
typedef struct {
    int    tracked;        // entries in installed.json (excluding _pack)
    int    on_disk;        // files found under the deployed roots
    int    orphans;        // under pak/, in no manifest: a REAL orphan
    int    untracked;      // outside pak/, in no manifest - see below
    int    missing;        // in the record, absent from disk (a deleted sound)
    int    protected_n;    // sys/ and my/ - present, never orphans, never removed
    int    retired;        // renamed aside because the pack stopped listing them:
                           // kept, inaudible, and free to bring back. NOT
                           // orphans - the device put them there on purpose.
    size_t bytes_disk;     // total bytes of everything found
    size_t bytes_orphan;   // what the orphans cost
    size_t bytes_untracked;
    size_t bytes_retired;  // what the bin is holding, and could give back
    size_t record_bytes;   // installed.json as it stands
    size_t record_max;     // the ceiling it is measured against
} assets_audit_t;

// Walk the deployed tree and fill `out`. Read-only and safe to call any time;
// it hashes nothing, so it costs a directory walk rather than the ~9 seconds a
// full verify does.
//
// `on_orphan` (may be NULL) is called once per orphan with its path and size.
// A callback rather than a list in the struct: the count is the number anybody
// watching remotely wants, and the NAMES are only useful to somebody about to
// write a `remove` list - so the caller decides how many to keep and the audit
// carries no buffer it has to guess the size of.
void assets_audit(assets_audit_t *out,
                  void (*on_orphan)(const char *path, size_t bytes, void *ctx),
                  void *ctx);

// Retire every orphan the audit finds: rename each aside, exactly as a pack
// dropping a file does. Returns how many moved; `bytes_out` (optional) gets
// what they were holding.
//
// NOT called by any sync. The automatic sweep walks the install record and has
// evidence - it knows what the run listed - while an orphan has no record to
// be checked against, so "abandoned" rests entirely on the walk. That is a
// thin basis for touching files on a device in somebody else's house, so this
// is something a person asks for. It is still only a rename: the bytes stay
// until the flash is short, and a pack that lists the file again gets it back.
// Refusals, so a caller can say WHICH rather than "it did nothing".
#define ASSETS_RETIRE_NO_RECORD (-1)   // the record is unreadable or lists nothing
#define ASSETS_RETIRE_TOO_MANY  (-2)   // over the cap, and `all` was not asked for

// `all` goes past the cap. It exists because an operator is allowed to mean
// it, and it is a separate word rather than the default because the number
// should be looked at first: the two-file case stays one command, and a
// list the size of the whole bank makes somebody stop.
int assets_retire_orphans(bool all, size_t *bytes_out);
// The cap one ordinary clean-up retires up to; -1 when the record is unusable.
int assets_orphan_cap(void);

// Destroy every retired file now, rather than waiting for a download to need
// the room. What "Clean up storage" on the page asks for: a person looked at
// the list and said go. Returns the bytes freed. Takes no lock of its own -
// the caller holds assets_heavy_lock so no sync is bringing one back mid-walk.
size_t assets_purge_retired(void);

// Does installed.json list `rel`? 1 = listed, 0 = not listed, -1 = cannot tell
// (no record, a damaged one, one without its pack state, or - for a file under
// pak/<n>/ - one that does not list pak/<n>/pack.json, i.e. does not know that
// pack at all). Read a block at a time, never parsed whole. A pak/ file it does
// not list is what `audit` calls an orphan - a leftover no sync would restore.
int assets_record_lists(const char *rel);

// Is `s` one complete, well-formed JSON value? Allocates nothing. How the record
// load tells "ran out of memory mid-parse" (keep the record) from "malformed"
// (rebuild it) when cJSON_Parse returns NULL for both.
bool assets_json_well_formed(const char *s);
