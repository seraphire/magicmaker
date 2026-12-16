// ---------------------------------------------------------------------------
// audio.h - I2S playback of WAV and MP3 files, MAX98357A friendly.
//
// A dedicated task owns the I2S channel. When nothing is playing it streams
// silence continuously (this is what keeps the amp from crackling - the same
// trick as the vintage-radio noise test). A play request interrupts the
// silence, streams the file, then returns to silence.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Mounts SPIFFS, sets up I2S, and starts the audio task. Call once at boot.
void audio_init(void);

// Request playback of a clip (e.g. "/spiffs/chime.wav"). Non-blocking: it
// returns immediately and the file plays on the audio task. Marks the engine
// "playing" synchronously so audio_is_playing() is true on return.
//
// The extension in the path is a *logical* name. If that exact file isn't
// there, the other audio extension is tried - so a clip can be re-encoded from
// WAV to MP3 (or back) by the build script without touching the firmware, and
// without rewriting the paths already stored in NVS against enrolled bands.
void audio_play(const char *path);

// Resolve a logical clip path to the file actually on disk, trying the given
// path first and then the same name with the other audio extension. Writes the
// winner to `out` and returns true; returns false if neither exists. Callers
// that need to know whether a clip is present (rather than play it) use this
// so their idea of "missing" matches the player's.
bool audio_resolve(const char *path, char *out, size_t out_sz);

// ---------------------------------------------------------------------------
// Variant selection - the one place that knows "a name is a family of files".
//
// Three separate things were doing this and two of them were wrong in the same
// way. A logical name stands for every clip behind it:
//
//     chime.mp3, chime-1.mp3, chime-2.mp3     ->  "chime" picks one of three
//     cd/tail-1.mp3 ... cd/tail-13.mp3        ->  "cd/tail" picks one of thirteen
//     chime-2.mp3                             ->  "chime-2" is a family of ONE
//
// That last line is why the trailing "-N" is NOT stripped: a stored path
// pointing at a specific variant means "play exactly this", and pinning has to
// keep working. Nor does it confuse a name that merely contains hyphens -
// "be-our-guest" only splits on a suffix that is entirely digits.
//
// Enumerates by READING THE DIRECTORY, not by probing name-1, name-2 until
// something is missing. Probing silently truncates a family at the first hole:
// retire cd/tail-7 and tail-8 through tail-13 become unreachable, six of
// thirteen closers gone with no error anywhere. Packs can now retire files, so
// that hole is a thing a person can punch from another machine.
// ---------------------------------------------------------------------------
#define AUDIO_VARIANT_MAX 32

// Variant numbers present for `logical`, ascending, where 0 means the bare name
// (no -N suffix). Returns how many were written to `out`. Zero means nothing on
// disk answers to that name at all.
int audio_variants(const char *logical, uint8_t *out, int max);

// Concrete path for one variant number, resolved to whichever extension is
// actually on disk. False if that variant isn't there.
bool audio_variant_path(const char *logical, uint8_t variant, char *out, size_t out_sz);

// Pick one variant at random, avoiding `avoid` when the family has more than
// one member (pass 0xFF for "no preference"). Writes the concrete path.
// Returns the variant number chosen, or -1 if the family is empty.
int audio_pick_variant(const char *logical, uint8_t avoid, char *out, size_t out_sz);

// --- the folder memory (audiovar.c) -------------------------------------------
// audio_variants() keeps each folder's audio stems after reading it, because
// reading a 77-file pack folder costs ~0.4 s on this LittleFS and a spoken
// sentence asked for it twice per clip (Ben, 9 Dec 2026: a 3 s tap). Bounded:
// AUDIO_VC_SLOTS folders, AUDIO_VC_BUDGET bytes in all, and a folder bigger than
// AUDIO_VC_ENTRY_MAX is simply read every time, as before.
#define AUDIO_VC_SLOTS      8
#define AUDIO_VC_BUDGET     6144
#define AUDIO_VC_ENTRY_MAX  3072

// EVERY write to storage calls this once it is done - create, write, rename,
// delete, mkdir, rmdir - so no folder is answered from before it. It is cheap
// (a counter, and freeing at most eight buffers). The hooked paths:
//   assets.c   pack sync: file write + rename, tombstone/restore, prune, mkdir
//   binflag.c  bin, restore, purge, empty, flags file
//   portal.c   file upload and delete, name upload, mkdir, 1.5.0 removal
//   countdown.c the selftest's touch/remove of name clips
// Not hooked, because they never write inside an audio folder: taplog.c,
// remote_audit.c, netdiag.c, instrec.c (installed.json).
void audio_fs_changed(void);

// Drop one folder's memory - given a clip's path or the folder itself. The
// player calls it when a clip it was handed cannot be found or opened.
void audio_forget_dir(const char *path_or_dir);

typedef struct {
    uint32_t hits, reads, evictions, too_big, invalidations, forgets, stale;
    size_t   bytes;        // heap held right now
    int      entries;      // folders held right now
    uint32_t generation;
} audio_vc_stats_t;
void audio_vc_stats(audio_vc_stats_t *out);
void audio_vc_reset_stats(void);
// Off = every lookup reads storage, as before the memory existed (tests compare).
void audio_vc_enable(bool on);

// True from the moment audio_play() is called until the file finishes.
bool audio_is_playing(void);

// Running counts: clips that started playing, and clips that could NOT start
// because their decoder or buffers did not fit in memory (a pack sync holding
// the heap, say). Compare before and after an audio_play() to learn which
// happened. A missing or unreadable clip changes neither count.
uint32_t audio_starts(void);
uint32_t audio_start_failures(void);

// The volume knob: its last raw ADC reading (0..4095, -1 if never read or no
// knob) and the volume it maps to (0..256). For calibrating the dead zones.
void audio_volume_get(int *raw, int *volume);

// Loudness of what's coming out right now, 0-255, for driving LEDs from the
// sound. This is a peak-hold that decays a little on every read, so it tracks
// the rhythm of a voice rather than the waveform - poll it once per animation
// frame. Raw sample amplitude would strobe; syllables are what you want to see.
// Reads as 0 when nothing is playing.
uint8_t audio_level(void);

// Cut the current clip short and drop anything queued behind it. The streaming
// loops check this between buffer writes, so a long clip stops promptly instead
// of running to the end. A later audio_play() is unaffected.
void audio_stop(void);

// Ask before starting each clip: while fn() returns true, playback waits (at
// most ~2 s). main.c points it at wifi_radio_settling() so the amp's peak
// never lands on the radio's start-up burst. NULL = never wait.
void audio_set_hold_check(bool (*fn)(void));

// Wait (up to max_ms) until nothing is playing or queued. For background work
// that writes flash or leans on the filesystem - a pack sync - to step around
// a clip rather than through it. True if audio went quiet in time.
bool audio_wait_quiet(int max_ms);

// Queue with audio_play(): a short two-note tone generated in memory, for a
// tap that arrives before start-up has finished. Never touches storage.
#define AUDIO_TONE_EARLY "tone:early"
