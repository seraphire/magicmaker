// ---------------------------------------------------------------------------
// app.h - the few signals the main loop exposes to other modules.
//
// main.c owns the tap loop and the "moment" (sound + light show). Everything
// else here is a module with its own header; this is the small surface main.c
// offers back, rather than scattering extern declarations at call sites.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stdint.h>

// True while a moment is on screen - a sound playing with its animation, from
// the tap until the fade finishes.
//
// Used to keep heavy work off the animation: the network task waits for this
// before its startup update check (a TLS handshake at priority 5 lands on top
// of an animation loop at priority 1 and stutters it), and the web page's poll
// endpoint reports it so the page can back off while the lights are running.
bool app_moment_busy(void);

// True once the boot-time startup checks (check_for_updates("startup", ...)
// then feedsync_tick("startup"), in network_task()) have both finished - or
// once we know that branch will never run at all (setup/AP mode; the device
// never gets online). remote.c gates its first connect attempt on this: the
// installed.json re-hash inside that pair has been measured taking the heap
// low-water down to 4,068 B, well below what a TLS handshake needs.
bool app_startup_checks_done(void);

// True for the whole span of a check_for_updates()+feedsync_tick() pair -
// the startup one above, AND every later periodic housekeeping cycle - plus
// any ntp_sync() folded into that same block. remote.c uses this to park an
// idle connection (or refuse new session work) while it's set, for the same
// heap-pressure reason as app_startup_checks_done() above.
bool app_housekeeping_busy(void);

// Make the reader behave as though this band had just been tapped. Returns
// false if a tap is already queued, so a double-click cannot stack two.
//
// This hands the UID to the same slot a real tap uses when one arrives during a
// moment, which is the point: the show then runs on the main loop, in order,
// through the identical path - scan counter, countdown gating, cheeky on the
// third repeat, variant choice. A "play this file" shortcut would have tested
// none of that, and would have been running audio from the HTTP task while the
// LED loop was mid-frame.
bool app_play_band(const uint8_t *uid, uint8_t len);

// Tell the main loop the pack map is stale: something installed or removed a
// pack and `pak/<n>` no longer means what media_init() last scanned.
//
// Called from the network task after an asset sync that actually changed
// files, and NOT acted on there. media_init() begins by zeroing the pack
// count, so a rescan on the sync task opens a window in which a concurrent tap
// resolves against a device that believes it has no packs - and this is a
// reader whose entire job is that a tap can arrive at any moment. media.c
// holds no lock, so the fix is to rescan where nothing else is resolving:
// the main loop, when no moment is running.
//
// The bug this closes: a device that updates to v2 boots, scans an empty
// pak/, THEN downloads its packs - and never rebuilds the map, so it stays
// "floor only" until something reboots it. It can still count, because the
// numbers are sys/, so it sounds like it is working while saying only half a
// sentence. On a gift on a shelf, the next reboot could be days away.
void app_media_mark_stale(void);

// "Check now" from the Advanced page: bring the scheduled update check forward.
// Records the ask and wakes the network task, which runs the SAME
// check_for_updates()/feedsync code the 6 h schedule runs - nothing here
// fetches or installs anything itself. See main.c for the details.
#define APP_CHECK_PACKS     0x01   // audio pack (file by file) + every feed
#define APP_CHECK_FIRMWARE  0x02   // the full scheduled check: manifest, firmware, pack
#define APP_CHECK_FEEDS     0x04   // every subscribed feed, and nothing else: what the
                                   // page asks for right after a new subscription
enum {
    APP_CHECK_OK = 0,
    APP_CHECK_ERR_ARG,          // nothing valid asked for
    APP_CHECK_ERR_OFFLINE,      // no Wi-Fi (or setup mode)
    APP_CHECK_ERR_STARTING,     // the boot-time check has not finished yet
    APP_CHECK_ERR_BUSY,         // a check or sync is already running
};
int app_check_request(uint8_t what);

typedef struct {
    bool        busy;
    uint8_t     what;           // APP_CHECK_* while busy
    const char *stage;          // what it is doing now ("" when idle)
    int         secs;           // seconds since it was asked
    uint8_t     last_what;      // the last finished check (0 = none this boot)
    bool        last_ok;
    char        msg[200];       // its result, in words for the page
} app_check_status_t;
void app_check_status(app_check_status_t *out);
