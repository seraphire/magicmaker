// ---------------------------------------------------------------------------
// appcfg.h - device configuration in NVS (Wi-Fi creds, trip date, flags).
//
// Separate from store.c (which holds per-card enrollments). Stored as
// individual NVS keys in the "appcfg" namespace so future firmware can migrate
// one field at a time. Every field has a compiled-in default, so a fresh or
// wiped device always starts with a valid config.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "config.h"   // THEME_ID_LEN
#include "media.h"    // MEDIA_VOICE_ORDER_LEN

// Bump when the on-disk shape changes so older saves can be migrated.
#define APPCFG_VERSION 4

// Seasonal voice rules, as text. Two windows and their slugs fit comfortably;
// a household needing more than that wants a different mechanism, not a bigger
// string.
#define VOICE_SEASON_LEN 128

// Where the current clock came from. Not persisted as a preference - it is a
// fact about this boot - but stored so the page can show it after a reload.
#define CLOCK_SRC_NONE    0
#define CLOCK_SRC_BROWSER 1   // a phone told us; good enough to count days
#define CLOCK_SRC_NTP     2   // authoritative; always wins
#define CLOCK_SRC_ESTIMATE 3  // seeded from the last time we knew, after a
                              // reboot with no network. Counts days, drifts,
                              // and says so on the page - the alternative is a
                              // device with no date at all, which looks fine
                              // and silently stops counting down (#63)

typedef struct {
    char wifi_ssid[33];      // home network SSID (empty = not provisioned)
    char wifi_password[65];  // WPA2 passphrase

    char device_name[33];    // friendly name (used in AP SSID suffix later)

    int  trip_year;          // Disney trip target date
    int  trip_month;
    int  trip_day;
    // How many days the trip LASTS, counting the first and the last. A 19-30
    // January trip is 12.
    //
    // ZERO MEANS UNKNOWN - it does not mean one day, and the difference is the
    // whole history of this field. v1 had no such key, so every device upgraded
    // from 1.5.0 reads back nothing here; the compiled default used to be 1, so
    // a twelve-day holiday became a one-day holiday SILENTLY. Nothing on the
    // page looked wrong, because one day is a legitimate answer - the error
    // would first have shown itself on the morning of the 20th, in a house with
    // no serial port. Zero is the honest reading of a key that was never
    // written, and needhelp turns it into a question somebody can answer
    // (HELP_TRIP_LEN).
    //
    // For SPEAKING, unknown behaves as a single day - see appcfg_trip_len().
    // That is the safe direction: it under-claims rather than announcing "day
    // four of the trip" on the strength of a guess.
    //
    // It lives here rather than on the occasion record because slot 0 IS this
    // config rather than a copy of it. Without this, the one occasion the whole
    // gift was built around would be the only one that could not have a span.
    int  trip_days;
    // Days the trip keeps talking AFTER it ends - Walt's "welcome home" lines
    // (the trip set's after-1..after-7). Then it rolls on to whatever occasion
    // is next. Default 7 because the audio for exactly that exists; 0 = go
    // quiet the day after (#65).
    int  trip_trail;

    bool countdown_enabled;
    bool idle_led_enabled;

    // Play the power-on greeting and the "online" chime? Off is for the times
    // it lives on a desk and you'd rather it woke up quietly.
    bool boot_audio_enabled;

    // Idle-glow colour, 0x00RRGGBB. Defaults to the classic slow blue breathe.
    uint32_t idle_color;

    // Physical LED layout, per device - every build is wired slightly
    // differently and one OTA image serves several units.
    int  ring_leds;
    int  mickey_leds;
    bool ring_first;

    // DEAD PIXELS BETWEEN THE RING AND THE FACE - spare strand left over when
    // the cut ran long for the ring. The chain is ring, gap, face (or face,
    // gap, ring; see ring_first). Zero on every V1 unit, and zero is what an
    // older NVS record with no such key reads as, so the deployed units are
    // unaffected by this field existing. See config.h GAP_LED_COUNT.
    int  gap_leds;

    // WHICH PIXEL IS THE BOTTOM of the ring, as an offset from index 0.
    //
    // Index 0 is bottom centre on both units built so far, with the bottom pair
    // 0 and ring_leds-1, and 0 here means exactly that. The offset exists
    // because other builds may be wired differently and a mis-seated ring is
    // cheap to fix in software and expensive to fix in a case that is already
    // shut - the gift's rotation cannot be measured again by anyone in that
    // house. Only the sleepy wave reads it; a wrong value makes the wave look
    // rotated, never broken.
    int  ring_bottom;

    // --- quiet hours: when the device does not SPEAK (docs/quiet-hours.md) ---
    // Local times as minutes since midnight, 0..1439. A window whose end is
    // before its start wraps past midnight, which is the normal case: 23:00 to
    // 06:00 is 23*60 and 6*60. from == to is EMPTY, never all day.
    //
    // Minutes and not "23:00" because every consumer wants the number and
    // parsing a string at 3 a.m. has one more way to be wrong.
    int  quiet_from_min;
    int  quiet_to_min;

    // Shipped ON, because the gift is in someone else's house and the kind
    // failure is silence, not a device that speaks into a sleeping room. It is
    // still treated as off without a valid clock AND a timezone - see quiet.h.
    bool quiet_on;

    // POSIX TZ string, e.g. "EST5EDT,M3.2.0,M11.1.0". The RULES, not an offset:
    // an offset is correct until the first daylight-saving change and then
    // silently wrong for months, which is worse than being wrong now because
    // nothing announces it. localtime_r() consults the rules on every call, so
    // a transition needs no wake-up and no special handling.
    //
    // NTP carries no timezone - it serves UTC, by design - so the device cannot
    // derive this and has to be told. The browser already knows (#62).
    char tz[48];

    // Where the clock came from: CLOCK_SRC_*. Shown on the page, because
    // "set from your phone" and "synced" are different confidences and the
    // owner should be able to see which one they have.
    uint8_t clock_src;

    char manifest_url[129];  // OTA update manifest for the STABLE channel

    // The BETA manifest, and the channel that chooses between them.
    //
    // Two published points rather than one editable URL, because the thing this
    // prevents is not inconvenience - it is handing the people this was built
    // for a half-finished build. A bench unit sits on beta and the gift sits on
    // stable, and publishing a beta then CANNOT reach the gift. With a single
    // URL that separation exists only as long as nobody mistypes.
    //
    // Empty beta_url falls back to the stable one, so a device set to beta
    // before a beta exists checks stable rather than nothing at all.
    char ota_beta_url[129];
    uint8_t ota_channel;     // 0 = stable, 1 = beta. 0 is what an existing
                             // device reads back, which is the safe one.

    // Audio pack manifest, PER DEVICE. Empty = no asset sync at all, which is
    // the default: one reader can carry a birthday set that no other reader and
    // no public repository ever sees.
    //
    // Deliberately separate from manifest_url. That one is public - anything
    // listed in it is published, and there is no unlisted state - so a voice
    // bank licensed for personal use only, or a clip recorded for one
    // particular child, cannot live there.
    char assets_url[129];

    // The BETA pack, chosen by the SAME ota_channel that picks the firmware.
    //
    // One switch, both artifacts, for the reason the firmware split exists: a
    // build and the audio it expects are one thing. A unit on beta running a
    // beta firmware against the shipped pack is a combination nobody published
    // and nobody tested, and `requires_fw` cannot express it - that is a floor,
    // one number, moving one way, for every device at once. It cannot say "this
    // pack is for the unit on my desk".
    //
    // The real cost this removes: there is exactly ONE live pack today and
    // publishing IS the change - no version bump, no go-live, every device
    // within six hours. So iterating audio meant iterating against the gift.
    //
    // Empty falls back to assets_url, same rule as ota_beta_url, so switching a
    // unit to beta never silently strips its audio.
    char assets_beta_url[129];

    // Which occasion's countdown framing to speak, BY ID - "trip" is the one
    // this was built for; xmas, halloween and bday are the reason the bank got
    // split. An ID and never a path: it resolves through media.c to whichever
    // `pak/<n>/set/<m>/` currently carries that theme, and a stored path would
    // point at the wrong pack the first time one was reinstalled. (This said
    // "a directory under /spiffs/cd/sets/", which stopped existing when the
    // layout moved to numbered packs.) Not setup-gated: it changes which audio
    // plays, nothing about who can reach the device.
    char audio_set[THEME_ID_LEN];

    // What slot 0 is called. "The trip" was baked into the firmware, which made
    // the one occasion every device definitely has the only one that couldn't
    // be renamed - and a reader that outlives this trip needs to count down to
    // something else without a rebuild.
    char trip_label[32];

    // One emoji for the trip, UTF-8. The stored occasions carry their own; the
    // trip's lives here because slot 0 is synthesised from this config rather
    // than stored as a record - see occasions.h. Sixteen bytes for the reason
    // given there: an emoji is rarely one character.
    char trip_icon[16];

    // WHICH VOICE ANSWERS when two packs both carry a theme. A comma-separated
    // list of pack slugs, most preferred first; anything unlisted follows in
    // install order, so empty is the behaviour every device had before this
    // existed. See media.h - the parsing and the fallback walk live there,
    // because media.c is the only thing that knows what is installed.
    //
    // Config and not an occasion field: "the Caretaker outranks Walter" is one
    // household-wide fact, and writing it per occasion is that same fact copied
    // until two of them disagree.
    char voice_order[MEDIA_VOICE_ORDER_LEN];

    // WHEN A DIFFERENT VOICE TAKES OVER. Zero or more dated rules, each
    // promoting one pack ahead of the order for the days it covers:
    //
    //     10-01..10-31=halloween-caretaker
    //     12-15..01-05=winter-voice;10-01..10-31=halloween-caretaker
    //
    // MM-DD..MM-DD=slug, semicolons between. No year: these recur, which is the
    // whole point - "October is spooky" is not a fact about 2026. A window whose
    // end is before its start WRAPS the new year, so 12-15..01-05 is twenty-two
    // days and not an empty set.
    //
    // One rule reaches every occasion at once, which is why this is a rule and
    // not a field on each one. An occasion that should NOT follow it says so
    // itself, with OCC_F_VOICE_PINNED - the exception belongs on the thing being
    // excepted, where somebody wondering why a birthday is not spooky will look
    // for it.
    //
    // Empty is no rules, which is every device before this existed.
    char voice_season[VOICE_SEASON_LEN];

    uint32_t config_version;
} device_config_t;

// Load config from NVS, filling defaults for any missing keys. Never fails:
// an unreadable store just yields the compiled-in defaults.
void appcfg_load(device_config_t *cfg);

// Persist the whole config. Returns ESP_OK on success.
esp_err_t appcfg_save(const device_config_t *cfg);

// True once a non-empty SSID is stored (i.e. the device is provisioned).
bool appcfg_has_wifi(const device_config_t *cfg);

// Wipe only the Wi-Fi credentials (recovery). Leaves trip date, flags, and all
// card enrollments untouched.
void appcfg_clear_wifi(void);

// --- trip length -----------------------------------------------------------
// ONE resolver, for the same reason as the OTA channel below. "How long is the
// trip" is asked by the countdown, the page, the CLI, the export and the
// import, and it was already spelled four different ways: `> 0 ? n : 1` twice,
// a clamp to 1 on render, and another clamp to 1 on import. Copies of a default
// agree right up until the default changes - and this one just did, from 1 to
// 0. Two of those copies would have gone on quietly meaning "one day".
bool appcfg_trip_len_known(const device_config_t *cfg);

// The length to SPEAK with. Unknown counts as a single day, which is what the
// device has always done; what changed is that it no longer BELIEVES it, and
// says so on the page. Never returns 0 - a zero-length trip is not a thing.
int  appcfg_trip_len(const device_config_t *cfg);

// Cheap enough to test without a device, and the one piece of this whose
// failure is silent: proves that an absent NVS key reads back as unknown
// rather than as one day. See cmd_selftest.
void appcfg_selftest(int *pass, int *total);

// --- OTA channel -----------------------------------------------------------
// Which manifest this device actually checks. ONE resolver, because "stable or
// beta" is a question asked from the boot check, the CLI and the web page, and
// three copies of it would eventually disagree about which build a unit is on -
// which is the one thing this split exists to make impossible.
#define OTA_CHAN_STABLE 0
#define OTA_CHAN_BETA   1

const char *appcfg_ota_url(const device_config_t *cfg);
const char *appcfg_channel_name(const device_config_t *cfg);

// The audio pack this device actually syncs, resolved through the same channel.
// Every sync site must go through this rather than reading assets_url directly,
// for the reason given above appcfg_ota_url: one resolver, or the boot check and
// the OTA check eventually disagree about which pack a unit is carrying.
const char *appcfg_assets_url(const device_config_t *cfg);

// Point the CURRENT channel somewhere new. A manifest is allowed to relocate
// itself, and this is what keeps that from crossing channels: a beta manifest
// moves the beta pointer and cannot touch stable. Without it, publishing a beta
// that relocates would silently re-aim the shipped unit.
void appcfg_set_ota_url(device_config_t *cfg, const char *url);
