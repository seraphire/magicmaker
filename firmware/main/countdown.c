#include "countdown.h"
#include "sounds.h"   // sounds_init - the cue table layers over the active set
#include "media.h"    // the pack map: turns pak/<n> back into a name
#include <string.h>
#include <strings.h>   // strcasecmp - extension match in pack_has_names()
#include <dirent.h>    // opendir    - "does this pack ship names at all"
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <sys/stat.h>
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "nvs.h"
#include "ntp.h"
#include "appcfg.h"
#include "occasions.h"
#include "store.h"
#include "address.h"
#include "leds.h"
#include "audio.h"
#include "cJSON.h"   // <set>/script.json - the day rules below
#include "special.h" // the heard marker: what stops the sparkle
#include "pending.h" // the sparkle itself, shared with needhelp
#include "cdpress.h" // CD_STEP/CD_CAP, and how far-off dates climb (cd_chance)

static const char *TAG = "countdown";

#define SYS_NUM     "/spiffs/sys/num/"  // the counting bank, shipped in the image
#define MY_DIR      "/spiffs/my/"       // recorded here, never published, and
                                        // the only copy that exists - see
                                        // media.h for the whole layout
#define NS          "cd"        // NVS namespace: per-band state

// Unit stepping - which unit we reach for first, so the spoken number stays 1-31
// and is always a single whole recording. These choose the STARTING tier only:
// put_count() steps to a coarser unit when the bank has no clip for it, so the
// recordings, not these numbers, have the final say on resolution.
#define CD_TIER_DAYS   0
#define CD_TIER_WEEKS  1
#define CD_TIER_MONTHS 2
#define CD_TIER_YEARS  3
#define CD_DAYS_MAX    31       // beyond this, start at weeks
#define CD_WEEKS_MAX   59       // beyond this, start at months
#define DAYS_PER_MONTH 30.44f
#define DAYS_PER_YEAR  365.25f

// Months stop at eleven and years take over, because "seventeen months" is not
// how anyone speaks. Years stop at two, because past that the honest answer is
// not a number at all - see `distant` in put_count().
#define CD_MONTHS_MAX  11
#define CD_YEARS_MAX   2

// How long the device counts UP after the date before it stops giving numbers.
// It used to run to CD_WEEKS_MAX - two months of "forty-one days since our
// trip" - which is a number that gets sadder every morning. A day is enough:
// the day after still wants marking, and everything past that is better served
// by a warm standalone line than by an increasing integer.
#define CD_SINCE_MAX   1

// How often it speaks at all - a different question from which unit it speaks
// in, though both used to share one constant. That coupling meant swapping the
// audio bank would silently move the "every day" window, so they're separate now
// even though the values happen to match today.
#define CD_DAILY_WINDOW  31     // inside this many days, speak every day
#define CD_WEEKLY_WINDOW 59     // out to here weekly, beyond it fortnightly


// Sentinel in cd_rec_t.day meaning "play on the next tap regardless" - set by
// the web page's "Again today". Real day numbers are days-since-1970, so any
// negative value is unambiguous.
#define CD_FORCE (-1)

// --- where a clip lives -----------------------------------------------------
// The bank is split by what actually varies:
//
//   sys/num/         d4, w2, m6, and      "four days" is four days whether it's
//                                         a trip, a birthday or Christmas
//   pak/<n>/set/<m>/ preamble, lead-*,    THIS is what makes it a Disney trip
//                    tail-*, cheeky-* …
//
// so a new occasion is ~54 clips instead of a second copy of all 90.
//
// Resolution is a search path - active set first, shared underneath - with one
// rule that matters more than it looks:
//
//   WHICHEVER DIRECTORY ANSWERS FOR A NAME OWNS THE WHOLE FAMILY.
//
// Not a per-file union. If the birthday set ships any tail-*, its tails are the
// entire pool. Union them and a birthday countdown would occasionally close
// with a Disney line, at random - rare enough to read as a glitch, wrong enough
// to break the illusion. Masking is the difference between "a set" and "some
// extra files".
static char s_set[THEME_ID_LEN] = "trip";

// The active theme's directory, resolved through the pack map once per change
// rather than per clip: "/spiffs/pak/1/set/2". Empty when no installed pack
// carries this theme, which is not an error - it is a device whose voice pack
// has not arrived yet, and it still counts, because counting is the floor.
static char s_setdir[MEDIA_DIR_MAX] = "";

// The seasonal rules, cached here rather than read from NVS on the tap path.
// countdown_due() resolves the audio set on EVERY tap, and appcfg_load() is a
// flash read; the rule changes when somebody edits it, which is when main.c and
// the portal hand it over.
static char s_season[VOICE_SEASON_LEN] = "";

void countdown_set_voice_season(const char *rules)
{
    snprintf(s_season, sizeof(s_season), "%s", rules ? rules : "");
}

// Which pack today's rules promote, or "" for none.
//
// Rules are "MM-DD..MM-DD=slug", semicolons between. NARROWEST WINDOW WINS when
// two cover today, because a three-day rule is a more specific statement than a
// month and that is the same principle the rest of the tree resolves by. It
// also needs no configuring and can be explained in a sentence, which is the
// test occasions.c applies to its own tiebreak.
//
// No clock, no season. An estimated or browser-set date is fine - being a day
// out at the edge of October is a wrong voice for one evening, not a wrong
// answer - but with no date at all there is nothing to compare and the rule is
// simply not consulted.
// MMDD as a day of the year, 1-365. Leap years ignored: this number is only
// ever used to compare one window's length against another's, so being a day
// out from March onward changes no answer.
//
// It exists because MMDD ARITHMETIC IS NOT DAYS, which is not obvious and cost
// a real bug: 11-01 minus 10-30 is 71 in MMDD and three in days, so a
// three-day window measured that way looked WIDER than the month it sits
// inside and lost the narrowest-wins tie-break to it. Containment still tests
// MMDD directly - that comparison is sound, because MMDD does sort correctly
// within a year. Only the width was wrong.
static int mmdd_yday(int mmdd)
{
    static const int cum[13] = { 0, 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    const int m = mmdd / 100, d = mmdd % 100;
    if (m < 1 || m > 12 || d < 1 || d > 31) return -1;
    return cum[m] + d;
}

// `today` is MMDD. Split from season_pack() so the selftest can ask it about
// the 15th of October without waiting for October - the same reason `time-set`
// exists.
static void season_pack_at(const char *rules, int today, char *out, size_t sz)
{
    if (sz) out[0] = '\0';
    if (!rules || !rules[0]) return;

    int best = 0;                      // width in days of the winning window
    const char *p = rules;
    while (*p) {
        while (*p == ';' || *p == ' ') p++;
        if (!*p) break;

        int m1, d1, m2, d2, used = 0;
        if (sscanf(p, "%d-%d..%d-%d=%n", &m1, &d1, &m2, &d2, &used) == 4 && used > 0) {
            const char *slug = p + used;
            const char *end  = strchr(slug, ';');
            size_t slen = end ? (size_t)(end - slug) : strlen(slug);

            const int from = m1 * 100 + d1, to = m2 * 100 + d2;
            // A window whose end precedes its start wraps the new year, so
            // 12-15..01-05 is a real twenty-two days rather than nothing.
            const bool in = (from <= to) ? (today >= from && today <= to)
                                         : (today >= from || today <= to);
            // Width in DAYS, inclusive, so a single-day rule is 1 rather than
            // 0. That keeps `best == 0` meaning "nothing has won yet" and
            // nothing else, so a tie always goes to the rule written first.
            const int fy = mmdd_yday(from), ty = mmdd_yday(to);
            int width = (fy < 0 || ty < 0) ? 0
                      : (ty >= fy) ? (ty - fy + 1) : (365 - fy + ty + 1);
            if (in && width > 0 && slen && slen < sz && (best == 0 || width < best)) {
                best = width;
                snprintf(out, sz, "%.*s", (int)slen, slug);
            }
        }

        const char *next = strchr(p, ';');
        if (!next) break;
        p = next + 1;
    }
}

// No clock, no season. An estimated or browser-set date is fine - being a day
// out at the edge of October is a wrong voice for one evening, not a wrong
// answer - but with no date at all there is nothing to compare against and the
// rule is simply not consulted.
static void season_pack(char *out, size_t sz)
{
    if (sz) out[0] = '\0';
    struct tm now;
    if (!ntp_localtime(&now)) return;
    season_pack_at(s_season, (now.tm_mon + 1) * 100 + now.tm_mday, out, sz);
}

// Both halves of the season, for the CLI and anything else that wants to ask
// without waiting for the date. Thin wrappers so the parsing itself stays
// static and there is still only one implementation of it.
void countdown_season_at(const char *rules, int mmdd, char *out, size_t sz)
{
    season_pack_at(rules, mmdd, out, sz);
}

void countdown_season_now(char *out, size_t sz)
{
    season_pack(out, sz);
}

int countdown_voice_preview(cd_preview_t *out, int max)
{
    if (!out || max <= 0) return 0;
    int n = 0;

    for (int slot = 0; slot < OCC_SLOT_MAX && n < max; slot++) {
        occasion_t o;
        if (!occ_effective_get(slot, &o)) continue;

        cd_preview_t *p = &out[n];
        memset(p, 0, sizeof(*p));
        p->slot   = slot;
        p->pinned = (o.flags & OCC_F_VOICE_PINNED) != 0;
        snprintf(p->label, sizeof(p->label), "%s", o.label);
        snprintf(p->theme, sizeof(p->theme), "%s", occ_theme(&o));

        // EXACTLY what countdown_due() does, and it has to stay that way: a
        // preview that resolves by its own logic is a second answer to the
        // question, and the two would drift the first time either moved.
        char pref[MEDIA_VOICE_ORDER_LEN] = "";
        if (!p->pinned) season_pack(pref, sizeof(pref));

        if (media_set_dir_pref(pref, p->theme, p->dir, sizeof(p->dir))) {
            int num = media_dir_pack_num(p->dir);
            if (num > 0) media_pack_slug(num, p->pack, sizeof(p->pack));
            // Seasonal only if the rule's pack is the one that actually
            // answered. A rule naming an uninstalled pack still applies to the
            // DAY and changes nothing about the VOICE, and reporting it as the
            // reason would explain the sound by something that did not cause it.
            p->seasonal = pref[0] && p->pack[0] && strcmp(pref, p->pack) == 0;
        }
        n++;
    }
    return n;
}

// The dated rules, as a table, run by `selftest`.
//
// String parsing against a calendar, where every failure is quiet: the wrong
// character says the sentence, or the right one says it a month early, and
// nothing logs either. The wrap-around case cannot be reached by waiting for
// the clock in any reasonable test, and the tie-break is a judgement call that
// somebody will want to change - both are reasons to pin them down here.
void countdown_season_selftest(int *pass, int *total)
{
    char got[MEDIA_VOICE_ORDER_LEN];

    #define CHK(label, cond) do { (*total)++; bool _ok = (cond); \
        printf("  season %-32s -> %s\n", (label), _ok ? "ok" : "FAIL"); \
        if (_ok) (*pass)++; } while (0)

    const char *oct = "10-01..10-31=halloween-caretaker";
    season_pack_at(oct, 1015, got, sizeof(got));
    CHK("15 Oct is in October", !strcmp(got, "halloween-caretaker"));
    season_pack_at(oct, 1001, got, sizeof(got));
    CHK("1 Oct - inclusive start", !strcmp(got, "halloween-caretaker"));
    season_pack_at(oct, 1031, got, sizeof(got));
    CHK("31 Oct - inclusive end", !strcmp(got, "halloween-caretaker"));
    season_pack_at(oct, 1101, got, sizeof(got));
    CHK("1 Nov is out", got[0] == '\0');
    season_pack_at(oct, 615, got, sizeof(got));
    CHK("June is out", got[0] == '\0');

    // The window that crosses the new year. 12-15..01-05 is twenty-two real
    // days; read as a plain range it is empty, and Christmas would be silent.
    const char *win = "12-15..01-05=winter-voice";
    season_pack_at(win, 1220, got, sizeof(got));
    CHK("wrap: 20 Dec is in", !strcmp(got, "winter-voice"));
    season_pack_at(win, 102, got, sizeof(got));
    CHK("wrap: 2 Jan is in", !strcmp(got, "winter-voice"));
    season_pack_at(win, 110, got, sizeof(got));
    CHK("wrap: 10 Jan is out", got[0] == '\0');
    season_pack_at(win, 701, got, sizeof(got));
    CHK("wrap: July is out", got[0] == '\0');

    // Overlap. NARROWEST WINS - a three-day rule is a more specific statement
    // than a month. Change this and change docs/pack-identity 4.4.
    const char *both = "10-01..10-31=halloween-caretaker;10-30..11-01=birthday-voice";
    season_pack_at(both, 1030, got, sizeof(got));
    CHK("overlap: narrower wins", !strcmp(got, "birthday-voice"));
    season_pack_at(both, 1015, got, sizeof(got));
    CHK("overlap: wider still applies", !strcmp(got, "halloween-caretaker"));

    // A single day is the narrowest statement there is, so it beats the month
    // it sits inside - and two rules of equal width go to whichever was
    // written first, which is the only tie-break that can be explained.
    const char *oneday = "10-01..10-31=halloween-caretaker;10-30..10-30=one-day";
    season_pack_at(oneday, 1030, got, sizeof(got));
    CHK("single day beats the month", !strcmp(got, "one-day"));
    const char *tie = "10-01..10-31=first-written;10-01..10-31=second";
    season_pack_at(tie, 1015, got, sizeof(got));
    CHK("equal widths: first wins", !strcmp(got, "first-written"));

    season_pack_at("", 1015, got, sizeof(got));
    CHK("no rules, no season", got[0] == '\0');
    season_pack_at("garbage", 1015, got, sizeof(got));
    CHK("unparseable is ignored", got[0] == '\0');
    season_pack_at("10-01..10-31=", 1015, got, sizeof(got));
    CHK("empty slug is ignored", got[0] == '\0');

    #undef CHK
}

// `allow_season` is false only for an occasion carrying OCC_F_VOICE_PINNED.
static void set_audio_set_ex(const char *id, bool allow_season)
{
    char next[THEME_ID_LEN];
    snprintf(next, sizeof(next), "%s", (id && id[0]) ? id : "trip");

    char pref[MEDIA_VOICE_ORDER_LEN] = "";
    if (allow_season) season_pack(pref, sizeof(pref));

    char dir[MEDIA_DIR_MAX] = "";
    bool found = media_set_dir_pref(pref, next, dir, sizeof(dir));

    // Compare the RESOLVED DIRECTORY, not just the theme id. One id now answers
    // to two packs depending on the date, so "same theme as last tap" stopped
    // being the same question as "same clips as last tap" - and getting this
    // wrong would leave October's device speaking September's voice until
    // something else happened to change the set.
    //
    // This also subsumes the boot case the id comparison needed a second test
    // for: the config load runs before the filesystem is mounted, so it resolves
    // to nothing, and the call after media_init() then differs and proceeds.
    if (strcmp(next, s_set) == 0 && strcmp(dir, s_setdir) == 0) return;

    snprintf(s_set, sizeof(s_set), "%s", next);
    snprintf(s_setdir, sizeof(s_setdir), "%s", dir);
    if (!found) {
        s_setdir[0] = '\0';
        ESP_LOGW(TAG, "no installed pack carries theme '%s' - floor only", s_set);
    } else if (pref[0] && strstr(s_setdir, "/pak/")) {
        ESP_LOGI(TAG, "theme '%s' -> %s (season prefers %s)", s_set, s_setdir, pref);
    }

    // The cue table is layered over this set, so it has to be rebuilt when the
    // set changes - otherwise October's device keeps answering taps with July's
    // sounds until it reboots. Guarded by the comparison above because
    // countdown_due() calls this on every tap and a rescan reads the
    // filesystem.
    sounds_init();
}

// Every caller outside the occasion contest: the season applies. A theme card,
// a config load and the CLI are all saying "speak as this theme", and none of
// them is the pinned-occasion case.
void countdown_set_audio_set(const char *id) { set_audio_set_ex(id, true); }

const char *countdown_audio_set(void) { return s_set; }

// Logical base path for `name`, or false if nothing anywhere answers to it.
// ".wav" is a logical extension throughout - audio_resolve accepts the .mp3 the
// build script may have produced instead, so a re-encode never empties a pool.
// `sz` is deliberately kept under CD_PATH_MAX so a name plus its "-N.wav"
// suffix always fits - the compiler can not infer that, and a silent truncation
// here would produce a path that resolves to nothing.
// The search path, most specific first:
//
//   0. <set dir>/<name>              the active theme's own framing
//   1. <speaking pack>/common/<name> that pack's generics, IN ITS OWN VOICE
//   2. /spiffs/sys/num/<name>        the floor - counting, shipped in the image
//
// Three entries, where there were five and then two. The three that went spelled
// the pre-numbering layouts (cd/sets/<id>/, a flattened cd/, cd/num/) and were
// carried for devices that might still be holding an old pack. No device has
// ever been flashed, so there are none, and a search path kept for a
// hypothetical costs a filesystem probe on every clip of every tap.
//
// Set before shared is what makes a set a set (see the masking note above).
// The floor must never outrank a theme's own reading of a word, or every theme
// would count in the same voice whatever it shipped. Being in the image makes
// sys/ the most RELIABLE source, which is a different property from being the
// most specific - and only specificity earns precedence.
//
// TIER 1 IS ROADMAP #84, AND IT SITS WHERE IT DOES FOR THE REASON cd_name()
// GIVES: a set that lacks a word should fall back to the SHARED BANK, not to a
// different speaker. Before this tier existed, the Caretaker's sets - which
// carry no number clips of their own - reached straight past his recorded
// d1-d13, w2-w4 and m1-m4 into the floor, and he counted in somebody else's
// voice in the middle of his own sentence. The generic half of a line ("to go!",
// "and counting!") is the same sentence in a trip, a birthday and an
// anniversary, and a pack now has somewhere to say it once.
//
// It hangs off the PACK, not the set, which is what makes it shared across that
// pack's themes and invisible to every other pack. The floor stays the
// cross-pack tier; this one is the cross-THEME tier for one voice. Complementary
// rather than competing - see audio-rules.md, and #84 for the argument against
// putting these clips in sys/ instead.
//
// A set that resolved to no pack (the floor-only case, or a directory outside
// pak/) simply has no tier 1: media_dir_pack_num() returns -1 and the tier is
// skipped rather than guessed at.
#define CD_TIERS 3

// Which directory tier `t` would look in. Split out so the selftest can assert
// the ORDER without the clips having to exist - the same reason season_pack_at()
// takes a date instead of reading the clock. Returns false when a tier does not
// apply to the current set.
static bool cd_tier_path(int t, const char *name, char *out, size_t sz)
{
    switch (t) {
    case 0:
        if (!s_setdir[0]) return false;
        snprintf(out, sz, "%s/%s", s_setdir, name);
        return true;

    case 1: {
        if (!s_setdir[0]) return false;
        char pak[MEDIA_DIR_MAX];
        if (!media_pack_dir(media_dir_pack_num(s_setdir), pak, sizeof(pak))) return false;
        snprintf(out, sz, "%s/common/%s", pak, name);
        return true;
    }

    default:
        snprintf(out, sz, SYS_NUM "%s", name);
        return true;
    }
}

static bool cd_logical(const char *name, char *out, size_t sz)
{
    uint8_t probe[1];
    if (sz > CD_PATH_MAX - 4) sz = CD_PATH_MAX - 4;

    for (int t = 0; t < CD_TIERS; t++) {
        if (!cd_tier_path(t, name, out, sz)) continue;
        if (audio_variants(out, probe, 1) > 0) return true;
    }

    out[0] = '\0';
    return false;
}

static bool have(const char *name)
{
    char p[CD_PATH_MAX];
    return cd_logical(name, p, sizeof(p));
}

// Defined with the people below; the name cases in the selftest need it.
static bool cd_name(const char *id, char *out, size_t sz);

static bool selftest_touch(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    fputs("x", f);
    bool ok = fclose(f) == 0;
    audio_fs_changed();
    return ok;
}

// The clip search path, asserted as PATHS rather than as sounds. cd_logical()
// itself cannot be tested without the clips being installed, and the thing worth
// pinning is not whether a particular file exists on this device - it is which
// directories are consulted and in what order. Getting that order wrong is
// inaudible on a complete pack and only shows up on an incomplete one, in
// somebody else's house.
void countdown_tier_selftest(int *pass, int *total)
{
    #define CHK(label, cond) do { (*total)++; bool _ok = (cond); \
        printf("  tier   %-32s -> %s\n", (label), _ok ? "ok" : "FAIL"); \
        if (_ok) (*pass)++; } while (0)

    char saved[MEDIA_DIR_MAX];
    snprintf(saved, sizeof(saved), "%s", s_setdir);

    char p[CD_PATH_MAX];

    // The Caretaker speaking: pak/3, his birthday set. This is the case #84
    // exists for - his sets carry no numbers at all.
    snprintf(s_setdir, sizeof(s_setdir), "/spiffs/pak/3/set/1");

    CHK("0: the set's own framing", cd_tier_path(0, "d1", p, sizeof(p)) &&
        !strcmp(p, "/spiffs/pak/3/set/1/d1"));
    CHK("1: his pack's shared bank", cd_tier_path(1, "d1", p, sizeof(p)) &&
        !strcmp(p, "/spiffs/pak/3/common/d1"));
    CHK("2: the floor, last", cd_tier_path(2, "d1", p, sizeof(p)) &&
        !strcmp(p, SYS_NUM "d1"));

    // The shared bank belongs to the PACK, so a different set in the same pack
    // reaches the same bank - that is what makes it shared across his themes.
    snprintf(s_setdir, sizeof(s_setdir), "/spiffs/pak/3/set/2");
    CHK("1: shared across that pack's sets", cd_tier_path(1, "tail", p, sizeof(p)) &&
        !strcmp(p, "/spiffs/pak/3/common/tail"));

    // And another pack's bank is invisible to it. A voice never borrows from a
    // voice; it borrows from the floor, which belongs to nobody.
    snprintf(s_setdir, sizeof(s_setdir), "/spiffs/pak/1/set/1");
    CHK("1: another pack gets its own", cd_tier_path(1, "tail", p, sizeof(p)) &&
        !strcmp(p, "/spiffs/pak/1/common/tail"));

    // Floor-only: no set resolved, so tiers 0 and 1 do not apply and the floor
    // still answers. The themeless occasion, and the boot window before the
    // filesystem is mounted.
    s_setdir[0] = '\0';
    CHK("no set: tier 0 does not apply", !cd_tier_path(0, "d1", p, sizeof(p)));
    CHK("no set: tier 1 does not apply", !cd_tier_path(1, "d1", p, sizeof(p)));
    CHK("no set: the floor still answers", cd_tier_path(2, "d1", p, sizeof(p)) &&
        !strcmp(p, SYS_NUM "d1"));

    // A set directory that is not under pak/ has no pack, so it has no shared
    // bank either - skipped rather than guessed at.
    snprintf(s_setdir, sizeof(s_setdir), "/spiffs/elsewhere");
    CHK("no pack: tier 1 is skipped", !cd_tier_path(1, "d1", p, sizeof(p)));
    CHK("no pack: tier 0 still works", cd_tier_path(0, "d1", p, sizeof(p)) &&
        !strcmp(p, "/spiffs/elsewhere/d1"));

    // NAMES, against real files. cd_name() asks the filesystem, so the honest
    // test puts a take where each layer would find it and asks which answers:
    // the household's shared recording, then the speaking voice's own ahead of
    // it, then a DIFFERENT voice, which must not hear the first voice's copy.
    // Needs two installed packs; a device with fewer skips the cases. The id is
    // well-formed but not one anybody is called, and both files are removed.
    int voice_a = media_pack_num_pref(0), voice_b = media_pack_num_pref(1);
    char slug_a[MEDIA_SLUG_MAX];
    if (voice_a > 0 && voice_b > 0 && media_pack_slug(voice_a, slug_a, sizeof(slug_a))) {
        const char *id = "zz-selftest";
        // dir is sized to what it can hold (15 + 31 + 5), so the compiler can
        // prove the longer buffers built from it never truncate.
        char dir[64], shared[160], mine[160], want_shared[160], want_mine[160];
        snprintf(dir,         sizeof(dir),         MY_DIR "pak/%s", slug_a);
        mkdir("/spiffs/my", 0777);
        mkdir(MY_DIR "name", 0777);
        mkdir(MY_DIR "pak", 0777);
        mkdir(dir, 0777);
        snprintf(dir,         sizeof(dir),         MY_DIR "pak/%s/name", slug_a);
        mkdir(dir, 0777);
        audio_fs_changed();
        snprintf(shared,      sizeof(shared),      MY_DIR "name/%s.wav", id);
        snprintf(want_shared, sizeof(want_shared), MY_DIR "name/%s", id);
        snprintf(mine,        sizeof(mine),        "%s/%s.wav", dir, id);
        snprintf(want_mine,   sizeof(want_mine),   "%s/%s", dir, id);

        bool made = selftest_touch(shared);
        snprintf(s_setdir, sizeof(s_setdir), "/spiffs/pak/%d/set/1", voice_a);
        CHK("name: the shared take answers", made && cd_name(id, p, sizeof(p)) &&
            !strcmp(p, want_shared));

        made = made && selftest_touch(mine);
        CHK("name: this voice's own beats it", made && cd_name(id, p, sizeof(p)) &&
            !strcmp(p, want_mine));

        snprintf(s_setdir, sizeof(s_setdir), "/spiffs/pak/%d/set/1", voice_b);
        CHK("name: another voice gets shared", made && cd_name(id, p, sizeof(p)) &&
            !strcmp(p, want_shared));

        remove(mine);
        remove(shared);
        audio_fs_changed();
        CHK("name: removed, nothing answers", !cd_name(id, p, sizeof(p)));
    } else {
        printf("  tier   name cases skipped - needs two installed packs\n");
    }

    snprintf(s_setdir, sizeof(s_setdir), "%s", saved);
    #undef CHK
}

// Who is tapping, and whose occasion it is. Empty = unknown, which is exactly
// the behaviour this device had before names existed.
static char s_tapper[PERSON_ID_LEN] = "";
static char s_owner[PERSON_ID_LEN]  = "";
// The ordered list, and what to call them instead of conjoining it. `s_owner`
// stays as the first entry so every existing single-owner path reads unchanged.
static char s_owners[OCC_OWNERS_LEN] = "";
static char s_group[PERSON_ID_LEN]   = "";

void countdown_set_people(const char *tapper, const char *owners_csv, const char *group)
{
    snprintf(s_tapper, sizeof(s_tapper), "%s", tapper     ? tapper     : "");
    snprintf(s_owners, sizeof(s_owners), "%s", owners_csv ? owners_csv : "");
    snprintf(s_group,  sizeof(s_group),  "%s", group      ? group      : "");

    // First entry, or empty. Derived here rather than passed so the two cannot
    // be handed in disagreeing with each other.
    occasion_t tmp = {0};
    snprintf(tmp.owners, sizeof(tmp.owners), "%s", s_owners);
    if (!occ_owner_at(&tmp, 0, s_owner, sizeof(s_owner))) s_owner[0] = '\0';
}

// Is the person who tapped one of the people this occasion belongs to? That is
// the whole of what decides grammatical person, and with two owners either of
// them tapping should hear "your anniversary" rather than their partner's name.
static bool tapper_is_owner(void)
{
    if (!s_tapper[0]) return false;
    occasion_t tmp = {0};
    snprintf(tmp.owners, sizeof(tmp.owners), "%s", s_owners);
    return occ_is_owner(&tmp, s_tapper);
}

// NAMES RESOLVE LAYER-MAJOR - the opposite of every other clip here, and the
// one place in the media layout where the search order changes. Worth stating
// at the function rather than leaving to be inferred from the loop.
//
//   1. my/pak/<slug>/name/<id>   your own recording, for the speaking voice
//   2. pak/<p>/set/<s>/name/<id> the character's own reading
//   3. my/name/<id>              your own recording, shared
//   4. pak/<ACTIVE>/name/<id>    the speaking pack's own shared bank
//   5. pak/<others>/name/<id>    anybody else's, in voice order
//
// Four and five were one step - "every pack, install order" - which read as
// pack-scoped and was not. See the note at the loop itself; it is the
// difference between the Caretaker saying a name and Walter saying it in the
// middle of the Caretaker's sentence.
//
// LAYER first, ROOT second. Your own recording still beats the pack's - but
// only WITHIN a layer, and the character's layer is asked first.
//
// cd_logical() is root-major: the most specific PLACE wins. For a name the
// question is instead WHICH VOICE SAYS IT, and that is the whole point of a
// name - so the character's layer is asked first and only then the shared one.
//
// Get this backwards and the failure is audible rather than visible. One home
// recording of "Joe!" would silently replace every character's reading of it,
// everywhere, forever - and a Cake Fairy birthday that borrows one word from a
// different speaker mixes two people inside one sentence. You find that by
// listening, which is the worst way to find anything. A missing character
// rendition should fall back to the shared bank, not to a different speaker.
// Does pack `num` ship a name bank at all - any file in pak/<num>/name/?
//
// The question is about the DIRECTORY, not about one id, which is what makes
// this masking rather than a per-name fallback: "he has names" is a fact about
// the pack, and a pack that has them and is missing one has a gap to fix, not a
// neighbour to borrow from.
static bool pack_has_names(int num)
{
    char dir[MEDIA_DIR_MAX + 8];
    snprintf(dir, sizeof(dir), "/spiffs/pak/%d/name", num);
    DIR *d = opendir(dir);
    if (!d) return false;

    bool any = false;
    struct dirent *e;
    while (!any && (e = readdir(d)) != NULL) {
        const char *dot = strrchr(e->d_name, '.');
        if (dot && (strcasecmp(dot, ".wav") == 0 || strcasecmp(dot, ".mp3") == 0)) any = true;
    }
    closedir(d);
    return any;
}

static bool cd_name(const char *id, char *out, size_t sz)
{
    uint8_t probe[1];
    if (!id || !id[0]) { if (sz) out[0] = '\0'; return false; }
    if (sz > CD_PATH_MAX - 4) sz = CD_PATH_MAX - 4;

    // The speaking pack, by number, lifted from s_setdir. Asked for twice: for
    // the household's recording filed against this voice, and for the bank
    // order in the shared layer. -1 when nothing is speaking from a pack.
    int active = media_dir_pack_num(s_setdir);

    // --- the character's layer ---
    if (s_setdir[0]) {
        // my/ files a personal rendition against the VOICE, by slug (myname.h).
        // Not by set number: that meant "set 3 of whichever pack", so one
        // recording filed for Walter also answered for the Caretaker. And not
        // by pack number, which a reinstall changes.
        char slug[MEDIA_SLUG_MAX];
        if (active > 0 && media_pack_slug(active, slug, sizeof(slug))) {
            snprintf(out, sz, MY_DIR "pak/%s/name/%s", slug, id);
            if (audio_variants(out, probe, 1) > 0) return true;
        }
        snprintf(out, sz, "%s/name/%s", s_setdir, id);
        if (audio_variants(out, probe, 1) > 0) return true;
    }

    // --- the shared layer ---
    snprintf(out, sz, MY_DIR "name/%s", id);
    if (audio_variants(out, probe, 1) > 0) return true;

    // THE ACTIVE PACK'S OWN BANK FIRST, then everyone else's in voice order.
    //
    // This used to walk every installed pack in INSTALL order, which read as
    // "pack-scoped" and was not. With one voice it could not matter. With two
    // it is the bug this whole tier exists to prevent: Walter is pack 1 and
    // ships `joe`, so a Caretaker theme asking for a name would find WALTER's
    // recording of it and stop - his framing, Walter's voice, two speakers
    // inside one sentence, exactly what the comment above forbids. Silently,
    // and only findable by listening.
    //
    // Ordering alone does not fix it. The voice order is a household-wide
    // preference; "whoever is speaking right now" is not the same question, and
    // in June an order of [walt, caretaker] would still hand the Caretaker's
    // Halloween sentence a Walter name. So the ACTIVE pack is asked first, by
    // number lifted from s_setdir at the top of this function, and
    // the order is only the fallback for a name it does not have.
    if (active > 0) {
        snprintf(out, sz, "/spiffs/pak/%d/name/%s", active, id);
        if (audio_variants(out, probe, 1) > 0) return true;
    }

    // MASKING, the same rule as everywhere else: whichever bank answers for
    // names owns them. If the speaking pack ships a name/ directory AT ALL, it
    // is expected to have the household in it, and we do not borrow - so a
    // Caretaker sentence never gets a Walter name in the middle of it.
    //
    // A pack shipping NO name bank borrows freely, which is what makes a new
    // voice usable on the day it arrives rather than only after a full
    // recording session. The moment it ships one name it is expected to ship
    // them all, `somebody` included - that clip is the anonymous fallback the
    // personal closers rest on (see put_whose_poss), and a pack with names but
    // no `somebody` loses the fallback as well as the borrow.
    if (active > 0 && pack_has_names(active)) {
        out[0] = '\0';
        return false;
    }

    for (int i = 0; ; i++) {
        int num = media_pack_num_pref(i);
        if (num < 0) break;                 // past the end of the order
        if (num == active) continue;        // already asked, and it said no
        snprintf(out, sz, "/spiffs/pak/%d/name/%s", num, id);
        if (audio_variants(out, probe, 1) > 0) return true;
    }

    out[0] = '\0';
    return false;
}


// There is no unpooled `put()`. Every id is a pool, and the bare file is
// variant 0 of it: `today.wav` alone, `today-1.wav` alone, and `today.wav` +
// `today-2.wav` are all valid spellings of the same id. put_random() is the
// only way in, so that stays true everywhere.
//
// The version this replaced wrote the bare "<name>.wav" and let it resolve at
// play time, which silently disagreed with have(): have() enumerates the
// directory and says yes to a pool spelled only "mile-final-1.wav", and then
// the bare path resolved to nothing and the clip just didn't play.

// Last clip used from the pools worth not repeating, as a variant NUMBER;
// CD_NO_LAST = none yet. Not 0 for "none": 0 is a real variant (the bare name),
// and although no countdown pool has one today, "lead.mp3 exists" should not
// quietly become "never avoid a repeat of lead.mp3".
// Lead and tail are carried in the band's record (see cd_rec_t.idx) because the
// record is already written whenever the countdown speaks, so remembering costs
// nothing. Cheeky is RAM-only on purpose: it fires on consecutive taps of one
// band, which never span a reboot, so there is nothing to persist.
#define SLOT_LEAD   0
#define SLOT_TAIL   1
#define SLOT_CHEEKY 2
#define SLOT_NONE  (-1)
#define CD_NO_LAST 0xFF
static uint8_t s_last[3] = { CD_NO_LAST, CD_NO_LAST, CD_NO_LAST };

// Append a random member of a pool. Returns false if the pool is empty.
//
// With a slot, the clip used last time is excluded. Drawing from the reduced
// set rather than re-rolling matters twice over: re-rolling can spin on a pool
// of two, and simply stepping past a collision would make the clip after the
// last one twice as likely. This stays uniform over what is allowed.
static bool put_random_slot(char paths[][CD_PATH_MAX], int *n, int max,
                            const char *pool, int slot)
{
    if (*n >= max) return false;

    // audio_pick_variant does the drawing, the no-repeat step, and the
    // enumeration - by reading the directory, so a retired clip in the middle
    // of a pool no longer hides everything after it.
    char logical[CD_PATH_MAX];
    if (!cd_logical(pool, logical, sizeof(logical))) return false;

    uint8_t avoid = (slot >= 0) ? s_last[slot] : CD_NO_LAST;
    char path[CD_PATH_MAX];
    int chosen = audio_pick_variant(logical, avoid, path, sizeof(path));
    if (chosen < 0) return false;

    // Store the variant NUMBER, not a position in the list - it has to keep
    // meaning the same clip after a pack adds or retires others.
    if (slot >= 0) s_last[slot] = (uint8_t)chosen;

    snprintf(paths[(*n)++], CD_PATH_MAX, "%s", path);
    return true;
}

// Pools where an immediate repeat would not be noticed - they play rarely, or
// only ever one at a time.
static bool put_random(char paths[][CD_PATH_MAX], int *n, int max, const char *pool)
{
    return put_random_slot(paths, n, max, pool, SLOT_NONE);
}

// Append a name clip. `suffix` is "" for the vocative ("Joe!") or "-poss" for
// the possessive ("Joe's") - two clips per person, total, forever, and one
// recording of each serves the birthday, the trip, Christmas and everything
// added later.
//
// Pools like everything else, so joe-1 and joe-2 are alternate readings of one
// id. variant_of() reads a NON-numeric suffix as a different id, which is what
// keeps `joe-poss` from being taken as take 'poss' of `joe` - and is why these
// ids must never be spelled `joe-2p`: one character from `joe-2`, and a bug
// nobody would work out at eleven at night.
//
// No slot, so no no-repeat tracking. A person has one name; drawing "Joe!"
// twice running is not a repeat anybody notices, and the slots are a scarce
// two.
static bool put_name(char paths[][CD_PATH_MAX], int *n, int max,
                     const char *person, const char *suffix)
{
    if (*n >= max || !person || !person[0]) return false;

    // What this voice calls them, chosen by weight and preferring whatever it
    // did not say last time. Falls through to <person><suffix> when the
    // household has recorded no addresses, which is the state every device
    // starts in - so a reader with nothing set up behaves exactly as it did
    // before addresses existed.
    //
    // The suffix decides the FORM rather than the filename now: "-poss" is the
    // possessive, anything else is the vocative. An address carries its own
    // clip id, so "Bud" can be `bud` without the file having to be called
    // `joe-bud` to be findable.
    uint8_t form = (suffix && strcmp(suffix, "-poss") == 0)
                 ? ADDR_POSSESSIVE : ADDR_VOCATIVE;

    char id[PERSON_ID_LEN + 8];
    if (!addr_pick(person, s_set, form, id, sizeof(id)))
        snprintf(id, sizeof(id), "%s%s", person, suffix);

    char logical[CD_PATH_MAX];
    // An address may name a clip that is not installed - the household can
    // write down a nickname before the recording arrives. Fall back to the
    // plain name rather than saying nothing, because a silent vocative turns
    // "Joe! Three days!" into "Three days!" with no way to tell why.
    if (!cd_name(id, logical, sizeof(logical))) {
        snprintf(id, sizeof(id), "%s%s", person, suffix);
        if (!cd_name(id, logical, sizeof(logical))) return false;
    }

    char path[CD_PATH_MAX];
    if (audio_pick_variant(logical, CD_NO_LAST, path, sizeof(path)) < 0) return false;

    snprintf(paths[(*n)++], CD_PATH_MAX, "%s", path);
    return true;
}

// Pack/unpack the two persisted slots into the record's one int16_t: lead in
// the low byte, tail in the high byte. Variant numbers cap at
// AUDIO_VARIANT_MAX, so a byte each is ample.
//
// The two sentinels line up exactly: a fresh record's idx is -1, which is
// 0xFFFF, which unpacks to CD_NO_LAST in both slots - and packing two
// CD_NO_LASTs gives -1 back. "Nothing remembered" means the same thing in the
// record and in RAM, with no special case at either end.
static void seen_load(int16_t packed)
{
    s_last[SLOT_LEAD] = (uint8_t)( (uint16_t)packed       & 0xFF);
    s_last[SLOT_TAIL] = (uint8_t)(((uint16_t)packed >> 8) & 0xFF);
}

static int16_t seen_store(void)
{
    return (int16_t)(((uint16_t)s_last[SLOT_TAIL] << 8) | s_last[SLOT_LEAD]);
}

static bool chance(int percent)
{
    return (int)(esp_random() % 100) < percent;
}

// --- date math --------------------------------------------------------------
// The calendar arithmetic lives in occasions.c now, because the window check
// and the spoken phrase have to agree about what a day is.
static bool date_math(int occ, long *today, int *days)
{
    struct tm now;
    if (!ntp_localtime(&now)) return false;
    int d = occ_days_remaining(occ);
    if (d == INT_MIN) return false;
    *today = occ_days_from_civil(now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
    *days  = d;
    return true;
}

int countdown_days_remaining(void)
{
    // Fall back to the trip when nothing is in its window, so this keeps
    // answering the question it always answered - the CLI and the web page ask
    // it to display a number, not to decide whether to speak.
    int occ = occ_active();
    if (occ < 0) occ = OCC_TRIP;
    return occ_days_remaining(occ);
}

const char *countdown_tier_name(int days, int span)
{
    // The span first, or this reports "after" for a day that is squarely
    // DURING - which is what it did, and it is a diagnostic, so it was wrong in
    // exactly the place somebody would go to find out whether spans work.
    // countdown_build() has always got this right (see the `days >= -span`
    // branch); only the label was reading a shorter question than the code.
    if (span > 0 && days < 0 && days >= -span) return "during";
    if (days <  0) return "after";
    if (days == 0) return "today";
    if (days == 1) return "tomorrow";
    if (days <= CD_DAYS_MAX)  return "days";
    if (days <= CD_WEEKS_MAX) return "weeks";
    return "months";
}

// --- phrase assembly --------------------------------------------------------
// How many of `unit` this many days works out to, or 0 if that unit is too
// coarse to describe the distance at all (three days is not "one week").
static int count_in(int tier, int days)
{
    int v = (tier == CD_TIER_DAYS)   ? days
          : (tier == CD_TIER_WEEKS)  ? (days + 3) / 7
          : (tier == CD_TIER_MONTHS) ? (int)((days / DAYS_PER_MONTH) + 0.5f)
          :                            (int)((days / DAYS_PER_YEAR)  + 0.5f);
    if (v < 1)  return 0;

    // A tier that would have to count past what a bank can say returns 0, so
    // put_count() steps to the coarser one. That is how "seventeen months"
    // becomes "one year" without a second rule.
    if (tier == CD_TIER_MONTHS && v > CD_MONTHS_MAX) return 0;
    if (tier == CD_TIER_YEARS  && v > CD_YEARS_MAX)  return 0;
    if (v > 31) v = 31;                      // no bank speaks past thirty-one
    return v;
}

// Is this distance past what any bank can honestly name?
//
// count_in() cannot answer this, and that is the whole point of the function
// existing. It returns 0 for TWO different reasons - "too near to count in this
// tier" and "too far for anyone to say" - and countdown_build() read the years
// tier's 0 as the second when three days out produces the first.
//
// The effect was that every countdown inside about six months said "that's a
// long time yet". Three days before the trip, the reader would have shrugged.
// Found on the first boot on real hardware; it had been true since the years
// tier was added, and no test caught it because nothing ran countdown_build()
// against a real distance.
static bool beyond_saying(int days)
{
    return days > (int)(CD_YEARS_MAX * DAYS_PER_YEAR + 0.5f);
}

// Append the count to the phrase.
//
// Two bank shapes are supported. A *baked* bank has one clip per count with the
// unit already in it - "d4" is "four days", "w2" is "2 weeks" - which is what a
// generated voice wants, because a number and a unit recorded separately never
// quite join. A *split* bank has "4" and "days" as separate clips, which is what
// the original human recordings are. Baked wins where both exist.
//
// The bank also decides the resolution. We start at the tier that suits the
// distance, then step to a coarser unit if that clip is missing - so a bank
// holding d1..d13 says "two weeks" at seventeen days out, while one holding
// d1..d31 says "seventeen days", with no constant to keep in sync. Stepping only
// ever goes coarser, and count_in() returns 0 rather than let three days round
// down into "one week".

// "Joe and Sam's" - the conjoined possessive.
//
// English inflects only the LAST name in a conjoined possessive, so this is the
// plain form of the first, the `and` that compound counting already uses, and
// the possessive of the last. Not "Joe's and Sam's", and certainly not
// "Joe's Sam's".
//
// It costs no new recordings, which is the reason the two-owner case is worth
// having at all: every pack that can say two names and count to fourteen can
// already say this.
//
// THE CEILING IS GRAMMAR, NOT STORAGE. Three or more needs commas and an
// intonation a splice cannot fake, so it either uses a group name or says
// nothing here and lets the caller fall through to the neutral tail. Same
// capability rule as everywhere: say less rather than say it wrongly.
//
// All-or-nothing. A half-emitted list is "three days until Joe and" - worse
// than never naming anybody.
static bool put_owners_poss(char paths[][CD_PATH_MAX], int *n, int max)
{
    // A group name REPLACES the list rather than decorating it: somebody who
    // said "the gang" wants that said, however many people are behind it.
    if (s_group[0]) return put_name(paths, n, max, s_group, "-poss");

    occasion_t who = {0};
    snprintf(who.owners, sizeof(who.owners), "%s", s_owners);
    int count = occ_owner_count(&who);

    if (count <= 1)
        return s_owner[0] && put_name(paths, n, max, s_owner, "-poss");

    if (count == 2 && have("and")) {
        char a[PERSON_ID_LEN], b[PERSON_ID_LEN];
        if (!occ_owner_at(&who, 0, a, sizeof(a))) return false;
        if (!occ_owner_at(&who, 1, b, sizeof(b))) return false;
        int before = *n;
        if (put_name(paths, n, max, a, "") &&
            put_random(paths, n, max, "and") &&
            put_name(paths, n, max, b, "-poss"))
            return true;
        *n = before;
    }
    return false;
}

// Whose day it is, possessive, with an anonymous last resort.
//
// put_owners_poss() answers only for people the occasion actually names, and it
// fails in two situations that are not the same thing: nobody owns this, and
// somebody owns it whose name was never recorded - which is the state of every
// person added through the web page until a recording session catches up. Both
// leave the sentence with a hole where a name should be.
//
// `somebody` is a person record with nobody behind it: two clips, vocative and
// possessive, exactly like a real person, resolved by the same lookup. Nothing
// here is special-cased - put_name() already falls back to <person><suffix>
// when the household has recorded no addresses. The id is RESERVED so that no
// household member can shadow the fallback. See ROADMAP #80.
static bool put_whose_poss(char paths[][CD_PATH_MAX], int *n, int max)
{
    if (put_owners_poss(paths, n, max)) return true;
    return put_name(paths, n, max, "somebody", "-poss");
}

// The big-day line - and the only place its grammatical person can be chosen.
//
// `today`/`tomorrow` are complete announcements that take no closer, so
// whatever person is baked into the clip is what everybody hears. That is
// right for the trip, whose lines are genuinely neutral ("Today's the day!
// We're going to Disney!"), and wrong for a birthday: an unowned band taps on
// the morning of Joe's birthday and hears "it's YOUR birthday". Wrong person,
// on the one day that matters most. See ROADMAP #80.
//
// The ladder mirrors the counted closer below it deliberately, so this file
// has one pattern rather than two:
//
//   2nd  [<id>-you]                            one breath, preferred
//   2nd  [<id>-open] [your]  [tail-poss]       constructed
//   3rd  [<id>-open] [whose] [tail-poss]       constructed
//        [<id>]                                neutral - unchanged behaviour
//
// A one-breath clip wins where it exists for the same reason it does in the
// closer: a line recorded whole joins better than the same words spliced from
// three, and the seams are the entire risk.
//
// EVERY RUNG FALLS THROUGH TO THE BARE POOL, so a set that has recorded none
// of the new clips behaves exactly as it did before this existed - the same
// property the `during` -> `today` fallback relies on. All-or-nothing per
// rung: rewind rather than emit half a sentence, because a day-zero
// announcement that stops after "today's the day, it's" is worse than one that
// never tried to say whose it was.
static bool put_bigday(char paths[][CD_PATH_MAX], int *n, int max,
                       const char *id, bool second)
{
    char pool[32];

    if (second) {
        snprintf(pool, sizeof(pool), "%s-you", id);
        if (put_random(paths, n, max, pool)) return true;
    }

    snprintf(pool, sizeof(pool), "%s-open", id);
    int before = *n;
    if (put_random(paths, n, max, pool) &&
        (second ? put_random(paths, n, max, "your")
                : put_whose_poss(paths, n, max)) &&
        put_random(paths, n, max, "tail-poss"))
        return true;
    *n = before;

    return put_random(paths, n, max, id);
}

static bool put_count(char paths[][CD_PATH_MAX], int *n, int max, int days)
{
    // Compound, in the fortnight where a single unit is worst (#21). "Sixteen
    // days" is a number nobody holds in their head and "two weeks" throws away
    // the two days that make it feel close; "two weeks and two days" is how a
    // person actually answers.
    //
    // Only 14..27: past four weeks the remainder stops mattering, and below two
    // weeks plain days are already the natural answer. An exact multiple falls
    // through to the ordinary path rather than saying "and zero days".
    //
    // Needs `and` plus both parts, and emits nothing unless all three resolve -
    // half a compound phrase is worse than the simple one it replaced.
    if (days >= 14 && days <= 27 && (days % 7) != 0 && have("and")) {
        int weeks = days / 7, rest = days % 7;
        char wk[8], dy[8];
        snprintf(wk, sizeof(wk), "w%d", weeks);
        snprintf(dy, sizeof(dy), "d%d", rest);
        if (have(wk) && have(dy) && *n + 3 <= max) {
            put_random(paths, n, max, wk);
            put_random(paths, n, max, "and");
            put_random(paths, n, max, dy);
            return true;
        }
    }

    int start = (days <= CD_DAYS_MAX)  ? CD_TIER_DAYS
              : (days <= CD_WEEKS_MAX) ? CD_TIER_WEEKS
              :                          CD_TIER_MONTHS;

    for (int tier = start; tier <= CD_TIER_YEARS; tier++) {
        int value = count_in(tier, days);
        if (value == 0) continue;            // too coarse, or past what it says
        char baked[8];
        snprintf(baked, sizeof(baked), "%c%d", "dwmy"[tier], value);
        // A POOL, like every other id (#56). "d3" is d3.mp3, or d3-1..d3-N, and
        // extra takes are additive: a file, no code, no config. Numbers were the
        // last place that wasn't true, and they are the most-repeated clips in a
        // set - one "three days" heard every time the count lands there, forever,
        // while everything around it varies.
        //
        // Uniform random, deliberately without a no-repeat slot: `s_last` has
        // three and the band record packs two into an int16_t, which is worth
        // spending on lead and tail (in EVERY countdown) rather than on a clip
        // heard once a day.
        if (put_random(paths, n, max, baked)) return true;
    }

    // Split bank: "<number>" + "<unit>", the unit word switching to singular at
    // one. Only the starting tier is tried - a split bank is the complete
    // original one, so a miss here means the clip genuinely isn't there.
    int value = count_in(start, days);
    if (value == 0) return false;
    const char *unit = (start == CD_TIER_DAYS)  ? (value == 1 ? "day"   : "days")
                     : (start == CD_TIER_WEEKS) ? (value == 1 ? "week"  : "weeks")
                     :                            (value == 1 ? "month" : "months");
    char num[8];
    snprintf(num, sizeof(num), "%d", value);
    if (!have(num) || !have(unit)) return false;   // check both before emitting
    // Pools here too, so a split bank can hold two readings of "seventeen".
    put_random(paths, n, max, num);
    put_random(paths, n, max, unit);
    return true;
}

// --- day rules --------------------------------------------------------------
// What a set says on a NAMED day, declared in `<set>/script.json` instead of
// derived from a filename. docs/script-format.md is the authoring reference;
// this is the machine that reads it.
//
// The convention was growing faster than anyone could hold it - `mile-week`,
// `mile-final`, `today-open`, `tail-you` and a dozen more, whose meaning lived
// only in this file's comments and in a hand-maintained transcription of them.
// That arrangement is what let a 5% rule sit in the docs for months without
// ever being implemented, and let `preamble-full.mp3` ship 246 KB to every
// device referenced by nothing.
//
//     "days":   { "13": ["preamble", "{count}", "day/lucky13"] },
//     "during": { "1+": [...] },
//     "after":  { "1":  [...] }
//
// ONE DOCUMENT, TWO READERS. The device speaks from it; the build validates
// against it. They cannot drift, because they are the same file.
//
// A set that ships no script.json behaves exactly as it did before this
// existed. Everything here is additive, and every failure path falls back to
// the built-in line rather than to silence.

// THE THREE TIERS a countdown can be in - the same three countdown_build()
// already branches on and countdown_tier_name() already prints, so the file and
// the CLI speak one vocabulary.
//
// Sections rather than signed keys. Every number in the file stays positive, so
// "N-M" goes on meaning exactly one thing and nobody has to read "-3--1". Each
// counts from its OWN zero, and zero belongs to `days`:
//
//   days     days remaining        0 = the day itself
//   during   days since it began   1 = the second morning
//   after    days since it ended   1 = the day after  (the existing `since`)
//
// Both `during` and `after` numbers already exist in countdown_build() as
// computed values - no new arithmetic, no off-by-one to invent.
#define CD_SEC_DAYS    0
#define CD_SEC_DURING  1
#define CD_SEC_AFTER   2
#define CD_SEC_COUNT   3
static const char *const CD_SEC_NAME[CD_SEC_COUNT] = { "days", "during", "after" };

// The grammar this build understands. A file declaring anything else is IGNORED
// WHOLE, never half-parsed: rules we only partly understand would produce
// sentences the author never wrote, which is worse than not speaking them. With
// stable and beta both live, a pack built for a newer format reaching an older
// device is a real scenario rather than a hypothetical.
#define CD_SCRIPT_VER  1

// An open range: "7+" is every day from seven out. `-` separates, `+` extends.
// It needs no `default` keyword beside it, because NARROWER WINS already makes
// the widest rule the fallback - a catch-all is "0+", and every other rule
// beats it by construction rather than by a precedence list somebody maintains.
#define CD_DAY_OPEN 9999

// Bounds. Static, not heap: held for as long as a set is active, and a device
// with PSRAM off would rather pay ~7 KB visible at link time than fragment the
// heap on every set change.
#define CD_DAY_RULES_MAX  24
#define CD_DAY_ALTS_MAX   96
#define CD_DAY_ALTS_RULE  32    // per rule; the untried mask below is a uint32_t
#define CD_DAY_ELS_MAX   320
#define CD_DAY_ARENA    4096

// The longest a day clip's path can get, asserted for the same reason
// CD_WORST_PATH is: a truncated path does not error, it resolves to nothing,
// and the tap falls back to a cue and sounds fine.
#define CD_WORST_DAY (MEDIA_WORST_DIR + sizeof("/day/") - 1 + 24 + \
                      sizeof(".wav") - 1)
_Static_assert(CD_WORST_DAY <= CD_PATH_MAX - 7,
               "a day-rule clip path no longer fits CD_PATH_MAX");

// SLOTS - elements that emit a clip the firmware chooses, rather than one the
// author named. Parsed to an index here and never stored as text, which is why
// their spelling costs the device nothing: only real clip ids reach the arena,
// because only they are used to build a path at emit time.
enum {
    EL_COUNT = 0, EL_LISTENER, EL_LISTENER_POSS, EL_OWNER, EL_OWNER_POSS,
    EL_ORDINARY, EL_SLOT_MAX,
    EL_CLIP = 0xFF          // not a slot: an id at `off` in the arena
};
static const char *const CD_SLOT_NAME[EL_SLOT_MAX] = {
    "{count}", "{listener}", "{listener-poss}", "{owner}", "{owner-poss}",
    "{ordinary}"
};

// CONDITIONS - on the whole alternative, not on a position in it. A condition
// has no place in a sentence and makes no sound, so it does not belong in an
// ordered list of things that do.
#define CD_WHEN_ALWAYS    0
#define CD_WHEN_TO_OWNER  1
static const char *const CD_WHEN_NAME[] = { "", "to-owner" };
#define CD_WHEN_MAX  (sizeof(CD_WHEN_NAME) / sizeof(CD_WHEN_NAME[0]))

typedef struct {
    uint16_t off;      // arena offset, when slot == EL_CLIP
    uint8_t  slot;     // EL_CLIP, or one of the slot indices
    uint8_t  opt;      // a leading '?': skipped rather than fatal
} day_el_t;

typedef struct {
    uint8_t  w;        // 0 = no weight given, i.e. an ordered rung
    uint8_t  when;
    uint16_t first_el;
    uint8_t  n_els;
} day_alt_t;

typedef struct {
    int16_t  lo, hi;
    uint8_t  sec;
    uint16_t first_alt;
    uint8_t  n_alts;
    uint8_t  spark;    // the set's `sparkle` map named this exact key
} day_rule_t;

// A rule's identity, for the heard marker in special.c. The KEY and nothing
// else: a pack republished with a different key is a different special and is
// owed again, and nothing tries to decide whether two keys "mean the same
// line". Section in the top two bits, then lo, then hi - both are 0..9999
// (CD_DAY_OPEN), so fifteen bits each is room to spare. Never zero for a real
// rule, because `days` is section 0 only when lo or hi is non-zero... which
// "0" in the days section is not: bit 31 is set unconditionally so that a
// marker of zero can go on meaning "nothing recorded".
#define CD_RULE_LIVE 0x80000000u
static inline uint32_t rule_id_of(const day_rule_t *r)
{
    return CD_RULE_LIVE | ((uint32_t)(r->sec & 3) << 28)
         | (((uint32_t)r->lo & 0x3FFF) << 14) | ((uint32_t)r->hi & 0x3FFF);
}

static day_rule_t s_rule[CD_DAY_RULES_MAX];
static day_alt_t  s_alt[CD_DAY_ALTS_MAX];
static day_el_t   s_el[CD_DAY_ELS_MAX];
static char       s_arena[CD_DAY_ARENA];
static uint8_t    s_rules, s_alts;
static uint16_t   s_els, s_arena_used;
// Which directory the table was parsed FROM, so a set change resolving back to
// the same clips does not re-read the filesystem. set_audio_set_ex() already
// returns early in that case; this module is also reachable from the CLI, and a
// second guard costs one strcmp.
static char       s_script_dir[MEDIA_DIR_MAX] = "";
static bool       s_script_seen;      // a script.json was found and parsed

// --- the "show" block: the distance ladder a SET can state -----------------
// docs/animation-cues.md 3b. Same file, same three sections, same N/N-M/N+
// keys, same narrower-wins as the day rules above - script.json's own
// vocabulary, asked the same question for a different answer. A rule here
// carries no alternatives, no pool, no `when`: one animation and one optional
// colour, because "the LED show is chosen by the DISTANCE, never by the
// words" (script-format.md) rules out anything that could vary by draw.
#define CD_SHOW_RULES_MAX  24
typedef struct {
    int16_t   lo, hi;
    uint8_t   sec;
    anim_id_t anim;
    uint32_t  rgb;      // 0 = the routine's own default colour
} show_rule_t;

static show_rule_t s_show[CD_SHOW_RULES_MAX];
static uint8_t     s_show_n;

// Which day rule actually SPOKE on the last day_rule_emit(), or -1. A rule can
// win its section and still hand the day back - {ordinary} drawn, or none of
// its alternatives resolving - and "the rule that owns today" is therefore a
// different question from "the rule that was heard". The special marker is
// written from the second one (docs/sparkle-rules-plain.md rule 3).
static int s_rule_fired = -1;

// The last show decision, for `countdown why` and the CLI preview - a rule
// that never fires because it lost to a narrower one, or was never parsed at
// all, looks identical from outside unless something says which happened.
typedef enum { SHOW_SRC_LADDER = 0, SHOW_SRC_SHOW } show_src_t;
static show_src_t s_show_src  = SHOW_SRC_LADDER;
static anim_id_t  s_show_anim = ANIM_CELEBRATE;
static uint32_t   s_show_rgb  = 0;

static void day_rules_clear(void)
{
    s_rules = s_alts = 0;
    s_els = s_arena_used = 0;
    s_show_n = 0;
    s_script_seen = false;
}

static uint16_t arena_put(const char *s)
{
    size_t len = strlen(s) + 1;
    if (s_arena_used + len > CD_DAY_ARENA) return 0xFFFF;
    uint16_t off = s_arena_used;
    memcpy(&s_arena[off], s, len);
    s_arena_used += (uint16_t)len;
    return off;
}

// "13", "1-12" or "7+". Nothing else - "0-3" says what "<=3" would have said,
// so there is one syntax to learn rather than two that overlap. Days are days
// REMAINING within their section and never negative: each section counts from
// its own zero, so a "-3" key would read as a range with an empty low end.
static bool day_key_parse(const char *k, int16_t *lo, int16_t *hi)
{
    char *end;
    long a = strtol(k, &end, 10);
    if (end == k || a < 0 || a > CD_DAY_OPEN) return false;
    if (*end == '\0')                { *lo = *hi = (int16_t)a; return true; }
    if (*end == '+' && end[1] == '\0') { *lo = (int16_t)a; *hi = CD_DAY_OPEN; return true; }
    if (*end != '-') return false;
    const char *p = end + 1;
    long b = strtol(p, &end, 10);
    if (end == p || *end != '\0' || b < a || b > CD_DAY_OPEN) return false;
    *lo = (int16_t)a; *hi = (int16_t)b;
    return true;
}

// Take one alternative into the table, or leave nothing behind. All or nothing:
// half a sentence is worse than the built-in line it was going to replace, and
// a partial alternative would sit in the pool looking playable.
static void day_alt_add(day_rule_t *r, cJSON *say, int w, int when)
{
    if (r->n_alts >= CD_DAY_ALTS_RULE || s_alts >= CD_DAY_ALTS_MAX) return;
    if (!cJSON_IsArray(say) || cJSON_GetArraySize(say) < 1) return;

    day_alt_t a = { .w = (uint8_t)w, .when = (uint8_t)when,
                    .first_el = s_els, .n_els = 0 };
    bool ok = true, solid = false;
    cJSON *el;
    cJSON_ArrayForEach(el, say) {
        if (s_els >= CD_DAY_ELS_MAX || a.n_els >= CD_MAX_CLIPS) { ok = false; break; }
        if (!cJSON_IsString(el) || !el->valuestring[0])         { ok = false; break; }

        const char *t = el->valuestring;
        day_el_t e = { .off = 0, .slot = EL_CLIP, .opt = 0 };
        if (*t == '?') { e.opt = 1; t++; }          // the '?' prefixes the ELEMENT
        if (!*t) { ok = false; break; }

        for (int i = 0; i < EL_SLOT_MAX; i++)
            if (strcmp(t, CD_SLOT_NAME[i]) == 0) { e.slot = (uint8_t)i; break; }

        if (e.slot == EL_CLIP) {
            uint16_t off = arena_put(t);
            if (off == 0xFFFF) { ok = false; break; }
            e.off = off;
        }
        if (!e.opt) solid = true;
        s_el[s_els++] = e;
        a.n_els++;
    }

    // An alternative of nothing but optional elements can "succeed" while
    // emitting no audio, and the tap would go silent - which is the one
    // invariant everything here protects. The build refuses it; this is the
    // belt to that brace.
    if (!ok || !solid) { s_els = a.first_el; return; }

    s_alt[s_alts++] = a;
    r->n_alts++;
}

// The `sparkle` map: which of this set's rules are worth waiting for.
//
// A SIBLING of the three sections rather than a field inside a day entry,
// because every build that predates this drops a day entry that is not an
// array - so a flag written inside one would take the special line itself
// silent on exactly the devices least able to say why. The build script writes
// it straight after "v" and checks the fragment ends inside the first 2048
// bytes, so a future cheap scan can find it without a full parse; this build
// reads the whole file anyway and takes it wherever it sits.
//
// EXACT KEYS ONLY. "sparkle" means "on a day THIS rule owns", so a key that is
// not spelled exactly as a rule in its own section flags nothing. The build
// refuses one; this says so out loud rather than guessing which rule was meant,
// because the guess would be a line the author never marked.
static void sparkle_parse(cJSON *root, const char *path)
{
    cJSON *spk = cJSON_GetObjectItem(root, "sparkle");
    if (!cJSON_IsObject(spk)) return;

    int flagged = 0;
    for (int sec = 0; sec < CD_SEC_COUNT; sec++) {
        cJSON *list = cJSON_GetObjectItem(spk, CD_SEC_NAME[sec]), *k;
        cJSON_ArrayForEach(k, list) {
            if (!cJSON_IsString(k) || !k->valuestring[0]) continue;
            int16_t lo, hi;
            if (!day_key_parse(k->valuestring, &lo, &hi)) {
                ESP_LOGW(TAG, "%s: sparkle %s '%s' is not a day or a range - ignoring",
                         path, CD_SEC_NAME[sec], k->valuestring);
                continue;
            }
            bool hit = false;
            for (int i = 0; i < s_rules; i++) {
                if (s_rule[i].sec != sec || s_rule[i].lo != lo || s_rule[i].hi != hi) continue;
                s_rule[i].spark = 1;
                hit = true;
                flagged++;
            }
            if (!hit)
                ESP_LOGW(TAG, "%s: sparkle %s '%s' names no rule here - nothing is special for it",
                         path, CD_SEC_NAME[sec], k->valuestring);
        }
    }
    if (flagged) ESP_LOGI(TAG, "%s: %d special rule(s)", path, flagged);
}

// The "show" block within the same document - script.json's own vocabulary,
// asked for an animation instead of a sentence. Parsed alongside the day
// rules because it is the same file and the same read: a second fopen() on
// every set change to serve one more object would be a second thing that
// could disagree with the first about whether a script.json exists at all.
static void show_rules_parse(cJSON *root, const char *path)
{
    cJSON *show = cJSON_GetObjectItem(root, "show");
    if (!show) return;

    for (int sec = 0; sec < CD_SEC_COUNT; sec++) {
        cJSON *tbl = cJSON_GetObjectItem(show, CD_SEC_NAME[sec]), *entry;
        cJSON_ArrayForEach(entry, tbl) {
            if (s_show_n >= CD_SHOW_RULES_MAX) {
                ESP_LOGW(TAG, "%s: more than %d show rules - the rest are ignored",
                         path, CD_SHOW_RULES_MAX);
                break;
            }
            int16_t lo, hi;
            if (!entry->string || !day_key_parse(entry->string, &lo, &hi)) {
                ESP_LOGW(TAG, "%s: show.%s '%s' is not a day or a range - ignoring",
                         path, CD_SEC_NAME[sec], entry->string ? entry->string : "?");
                continue;
            }

            cJSON *a = cJSON_GetObjectItem(entry, "anim");
            int anim = cJSON_IsString(a) ? anim_from_name(a->valuestring) : -1;
            if (anim < 0) {
                // Unknown name (or none at all) - never fatal, and never half
                // a rule either: with no animation there is nothing the show
                // block can say for this span, so it is dropped whole and the
                // ladder speaks for it, the same as if it had never been
                // written.
                ESP_LOGW(TAG, "%s: show.%s '%s' names no known animation - ignoring",
                         path, CD_SEC_NAME[sec], entry->string);
                continue;
            }

            uint32_t rgb = 0;
            cJSON *c = cJSON_GetObjectItem(entry, "color");
            if (cJSON_IsString(c) && !leds_parse_color(c->valuestring, &rgb)) {
                ESP_LOGW(TAG, "%s: show.%s '%s' has a bad colour '%s' - ignoring",
                         path, CD_SEC_NAME[sec], entry->string, c->valuestring);
                rgb = 0;              // the animation still stands; only the
                                      // colour is dropped
            }

            s_show[s_show_n++] = (show_rule_t){
                .lo = lo, .hi = hi, .sec = (uint8_t)sec,
                .anim = (anim_id_t)anim, .rgb = rgb };
        }
    }
    if (s_show_n) ESP_LOGI(TAG, "%s: %u show rule(s)", path, (unsigned)s_show_n);
}

// The parse, split out from the file read so `selftest` can drive it with an
// in-memory string - script.json lives under an installed pack's set, which
// selftest has neither.
static void day_rules_parse(const char *buf, const char *path)
{
    cJSON *root = cJSON_Parse(buf);
    if (!root) { ESP_LOGE(TAG, "%s is not valid JSON - ignoring", path); return; }

    // IGNORED WHOLE on a version we do not know. Half-understanding a newer
    // grammar would speak sentences nobody wrote; declining leaves the built-in
    // line, which is always correct if less interesting.
    cJSON *v = cJSON_GetObjectItem(root, "v");
    if (!cJSON_IsNumber(v) || v->valueint != CD_SCRIPT_VER) {
        ESP_LOGW(TAG, "%s is format v%s, this build speaks v%d - ignoring the file",
                 path, cJSON_IsNumber(v) ? "?" : "(none)", CD_SCRIPT_VER);
        cJSON_Delete(root);
        return;
    }
    s_script_seen = true;

    for (int sec = 0; sec < CD_SEC_COUNT; sec++) {
        cJSON *tbl = cJSON_GetObjectItem(root, CD_SEC_NAME[sec]), *entry;
        cJSON_ArrayForEach(entry, tbl) {
            if (s_rules >= CD_DAY_RULES_MAX) {
                ESP_LOGW(TAG, "%s: more than %d rules - the rest are ignored",
                         path, CD_DAY_RULES_MAX);
                break;
            }
            int16_t lo, hi;
            if (!entry->string || !day_key_parse(entry->string, &lo, &hi)) {
                ESP_LOGW(TAG, "%s: %s '%s' is not a day or a range - ignoring",
                         path, CD_SEC_NAME[sec], entry->string ? entry->string : "?");
                continue;
            }
            if (!cJSON_IsArray(entry)) continue;

            day_rule_t r = { .lo = lo, .hi = hi, .sec = (uint8_t)sec,
                             .first_alt = s_alts, .n_alts = 0 };

            // TWO SPELLINGS, told apart by what is IN the list.
            //
            //   ["lead", "{count}", "tail"]          one line
            //   [{"w":3,"say":[...]}, {"say":[...]}] alternatives
            //
            // The object wrapper only earns itself when there is a weight or a
            // condition to carry, so the common case does not pay for it.
            // Strings versus objects is not a rule anybody has to remember - it
            // is what the two shapes already look like.
            if (cJSON_IsString(entry->child)) {
                day_alt_add(&r, entry, 0, CD_WHEN_ALWAYS);
            } else {
                cJSON *alt;
                cJSON_ArrayForEach(alt, entry) {
                    cJSON *w  = cJSON_GetObjectItem(alt, "w");
                    cJSON *wh = cJSON_GetObjectItem(alt, "when");
                    int when = CD_WHEN_ALWAYS;
                    if (cJSON_IsString(wh)) {
                        when = -1;
                        for (unsigned i = 1; i < CD_WHEN_MAX; i++)
                            if (strcmp(wh->valuestring, CD_WHEN_NAME[i]) == 0) { when = (int)i; break; }
                        if (when < 0) {
                            ESP_LOGW(TAG, "%s: unknown when '%s' - skipping that line",
                                     path, wh->valuestring);
                            continue;
                        }
                    }
                    // w absent -> 0 -> an ordered rung. Present -> a weighted
                    // pool member. The presence of the field is the switch.
                    day_alt_add(&r, cJSON_GetObjectItem(alt, "say"),
                                (cJSON_IsNumber(w) && w->valueint > 0 && w->valueint < 256)
                                    ? w->valueint : (cJSON_IsNumber(w) ? 1 : 0),
                                when);
                }
            }
            if (r.n_alts) s_rule[s_rules++] = r;
        }
    }

    // After the rules, because it flags them BY KEY and there is nothing to
    // flag until they exist.
    sparkle_parse(root, path);
    show_rules_parse(root, path);
    cJSON_Delete(root);

    if (s_rules) ESP_LOGI(TAG, "%s: %u rule(s)", path, (unsigned)s_rules);
}

// Read <setdir>/script.json into the table. Called only when the resolved set
// directory changes, never on the tap path - cJSON on every tap would be a real
// regression on a path that today only enumerates a directory.
static void day_rules_load(void)
{
    day_rules_clear();
    if (!s_setdir[0]) return;

    char path[CD_PATH_MAX];
    snprintf(path, sizeof(path), "%s/script.json", s_setdir);

    FILE *f = fopen(path, "rb");
    if (!f) return;                 // no script is the normal case, not a fault
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    // Bigger than pack.json's 4096 because this is read on a set change rather
    // than at boot for every pack, and bounded because the parsed form has to
    // fit the static table above.
    if (len <= 0 || len > 16384) {
        fclose(f);
        ESP_LOGW(TAG, "%s is %ld bytes - ignoring", path, len);
        return;
    }
    char *buf = malloc((size_t)len + 1);
    if (!buf) { fclose(f); ESP_LOGE(TAG, "out of memory reading %s", path); return; }
    size_t got = fread(buf, 1, (size_t)len, f);
    fclose(f);
    buf[got] = '\0';

    day_rules_parse(buf, path);
    free(buf);
}

// Keep the table in step with the active set. Separate from day_rules_load() so
// the load stays a pure "read this directory" and the caching rule lives in one
// place.
static void day_rules_sync(void)
{
    if (strcmp(s_script_dir, s_setdir) == 0) return;
    snprintf(s_script_dir, sizeof(s_script_dir), "%s", s_setdir);
    day_rules_load();
}

// Which rule speaks for this day, in this section. NARROWER WINS - an exact day
// beats a range, and a tighter range beats a looser one, so "1-12" can lay down
// the twelve days of Christmas and "3" can still say something else on the
// third. Ties go to file order, and the build rejects an exact tie so one
// cannot arrive here.
static int day_rule_for(int sec, int days)
{
    int best = -1, best_span = INT_MAX;
    for (int i = 0; i < s_rules; i++) {
        if (s_rule[i].sec != sec) continue;
        if (days < s_rule[i].lo || days > s_rule[i].hi) continue;
        int span = s_rule[i].hi - s_rule[i].lo;
        if (span < best_span) { best = i; best_span = span; }
    }
    return best;
}

// Expand "<day>" in an id. A substitution and never a slot:
// "day/xmas-<day>-open" on day five is the id `day/xmas-5-open`, whose trailing
// `-open` is what keeps variant_of() from reading the 5 as take five of
// `day/xmas`. A bare "<day>" would expand to an id ending in digits and be
// silently swallowed by the variant scheme, which is why the build refuses one.
static void day_expand(const char *src, int days, char *out, size_t sz)
{
    size_t o = 0;
    for (const char *p = src; *p && o + 1 < sz; ) {
        if (strncmp(p, "<day>", 5) == 0) {
            o += (size_t)snprintf(out + o, sz - o, "%d", days);
            if (o >= sz) { o = sz - 1; break; }
            p += 5;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = '\0';
}

// One element. Returns false only when the alternative should be abandoned - an
// optional element that does not resolve is skipped, not fatal.
static bool day_el_emit(const day_el_t *e, int days, bool second,
                        char paths[][CD_PATH_MAX], int *n, int max)
{
    bool ok;
    switch (e->slot) {
    case EL_COUNT:          ok = put_count(paths, n, max, days); break;
    case EL_LISTENER:       ok = put_name(paths, n, max, s_tapper, "");       break;
    case EL_LISTENER_POSS:  ok = put_name(paths, n, max, s_tapper, "-poss");  break;
    case EL_OWNER:          ok = put_name(paths, n, max, s_owner, "");        break;
    // Agrees by itself: "your" to the owner, the possessive to anyone else -
    // with conjoining, the group name and `somebody` behind it. One template
    // covers both grammatical persons, so the author does not write the pair.
    case EL_OWNER_POSS:     ok = second ? put_random(paths, n, max, "your")
                                        : put_whose_poss(paths, n, max);      break;
    case EL_ORDINARY:       ok = false; break;      // handled by the caller
    default: {
        char id[CD_PATH_MAX];
        day_expand(&s_arena[e->off], days, id, sizeof(id));
        // No slot. A day clip is heard once a year, and the two persisted
        // no-repeat slots belong to lead and tail, heard on every countdown.
        ok = put_random(paths, n, max, id);
        break;
    }
    }
    return ok || e->opt;
}

// Emit one alternative, or nothing at all. Rewind rather than leave a fragment:
// a rule that stops after "on the fifth day of Christmas" is worse than the
// ordinary countdown it displaced.
static bool day_alt_emit(const day_alt_t *a, int days, bool second,
                         char paths[][CD_PATH_MAX], int *n, int max)
{
    if (a->when == CD_WHEN_TO_OWNER && !second) return false;

    int before = *n;
    for (int i = 0; i < a->n_els; i++) {
        if (!day_el_emit(&s_el[a->first_el + i], days, second, paths, n, max)) {
            *n = before;
            return false;
        }
    }
    // Every element was optional and none resolved. The build refuses this
    // shape, but a hand-edited script.json on a device would go silent.
    if (*n == before) return false;
    return true;
}

// Is this alternative nothing but {ordinary}? Then drawing it means the rule
// declines - it hands back the WHOLE day, not the next rung.
static bool day_alt_is_ordinary(const day_alt_t *a)
{
    return a->n_els == 1 && s_el[a->first_el].slot == EL_ORDINARY;
}

// Say whatever this set declares for `days` in this section, if it declares
// anything and the clips for it are installed.
//
// POOL, then LADDER. Alternatives carrying a `w` are a weighted pool, drawn
// with strike-off-and-redraw so a half-recorded set degrades one line at a time.
// Alternatives without one are ordered rungs, tried in list order after the
// pool is exhausted - which is how "the whole-recorded line, else the
// construction, else the neutral one" is written down.
//
// Returns false when nothing here can be spoken, and the caller falls through
// to the built-in line. That keeps the invariant everything else keeps: a tap
// always makes a sound.
static bool day_rule_emit(int sec, int days, char paths[][CD_PATH_MAX],
                          int *n, int max)
{
    s_rule_fired = -1;
    if (days < 0) return false;
    day_rules_sync();

    int r = day_rule_for(sec, days);
    if (r < 0) return false;

    const bool second = tapper_is_owner();
    const int  base   = s_rule[r].first_alt;
    const int  cnt    = s_rule[r].n_alts;

    // --- the weighted pool ---
    uint32_t untried = 0;
    for (int i = 0; i < cnt; i++)
        if (s_alt[base + i].w > 0) untried |= (1u << i);

    while (untried) {
        int total = 0;
        for (int i = 0; i < cnt; i++)
            if (untried & (1u << i)) total += s_alt[base + i].w;
        if (total <= 0) break;

        int roll = (int)(esp_random() % (uint32_t)total), pick = -1;
        for (int i = 0; i < cnt; i++) {
            if (!(untried & (1u << i))) continue;
            roll -= s_alt[base + i].w;
            if (roll < 0) { pick = i; break; }
        }
        if (pick < 0) break;

        // {ordinary} drawn: decline the whole rule rather than trying the rest.
        if (day_alt_is_ordinary(&s_alt[base + pick])) {
            if (s_alt[base + pick].when != CD_WHEN_TO_OWNER || second) return false;
        } else if (day_alt_emit(&s_alt[base + pick], days, second, paths, n, max)) {
            s_rule_fired = r;
            return true;
        }
        untried &= ~(1u << pick);
    }

    // --- the ordered ladder ---
    for (int i = 0; i < cnt; i++) {
        const day_alt_t *a = &s_alt[base + i];
        if (a->w > 0) continue;
        if (day_alt_is_ordinary(a)) {
            if (a->when != CD_WHEN_TO_OWNER || second) return false;
            continue;
        }
        if (day_alt_emit(a, days, second, paths, n, max)) { s_rule_fired = r; return true; }
    }
    return false;
}

// The LED show is chosen by the DISTANCE, never by the words - so a day rule
// replaces what is said without costing the escalation as the date approaches.
// This is the ladder countdown_build() has always used, factored out so the two
// paths cannot drift.
static uint8_t anim_for_days(int days)
{
    if (beyond_saying(days)) return ANIM_WELCOME;
    return (days <= 7)  ? ANIM_FIREWORKS
         : (days <= 14) ? ANIM_RAINBOW
         : (days <= 30) ? ANIM_BEOURGUEST
                        : ANIM_WELCOME;
}

// Which show rule speaks for this day, in this section - NARROWER WINS, the
// identical rule day_rule_for() applies to the words. Ties cannot arrive here
// for the same reason: the build would have to write two keys covering the
// same span, and day_key_parse()/this file's own discipline (see script-
// format.md) treats that as the day rules' problem to reject, not this one's
// to break a tie on.
static int show_rule_for(int sec, int days)
{
    int best = -1, best_span = INT_MAX;
    for (int i = 0; i < s_show_n; i++) {
        if (s_show[i].sec != sec) continue;
        if (days < s_show[i].lo || days > s_show[i].hi) continue;
        int span = s_show[i].hi - s_show[i].lo;
        if (span < best_span) { best = i; best_span = span; }
    }
    return best;
}

// The one place that decides an animation for a (section, day) pair -
// REPLACES anim_for_days() and the inline ladder countdown_build() used to
// duplicate (countdown.c, ex-1782-1785), and replaces the fixed ENCHANTED
// `during`/`after` used to hand back unconditionally. Falls through to
// exactly that built-in behaviour when the active set's script.json declares
// no `show` rule narrow enough to match - which is what "absent means today's
// behaviour" requires here as much as it does for the words.
//
// The rule this whole design exists not to break stays true BY CONSTRUCTION:
// the input is still `days` (or the during/after equivalent) and nothing
// else - no caller here can pass in which WORDS were chosen, so a show block
// is one more way to state the axis, never a way to leave it.
//
// Records the decision for `countdown why` / the CLI preview, which is the
// only reason this returns void rather than the anim directly - every caller
// wants both the anim and (usually) the colour, and recording once here means
// the two cannot read back a different decision than the one that was made.
static anim_id_t resolve_show(int sec, int days, uint32_t *rgb_out)
{
    day_rules_sync();

    int r = show_rule_for(sec, days);
    anim_id_t anim;
    uint32_t  rgb;
    if (r >= 0) {
        anim = s_show[r].anim;
        rgb  = s_show[r].rgb;
        s_show_src = SHOW_SRC_SHOW;
    } else {
        anim = (sec == CD_SEC_DAYS) ? (anim_id_t)anim_for_days(days) : ANIM_ENCHANTED;
        rgb  = 0;
        s_show_src = SHOW_SRC_LADDER;
    }
    s_show_anim = anim;
    s_show_rgb  = rgb;
    if (rgb_out) *rgb_out = rgb;
    return anim;
}

// For `countdown why` and the CLI preview: which source chose the last
// animation, and the colour that came with it. uint8_t to match anim_out
// everywhere else in this header's API, rather than pulling leds.h's
// anim_id_t into countdown.h for one more accessor.
const char *countdown_show_source(void) { return s_show_src == SHOW_SRC_SHOW ? "show" : "ladder"; }
uint8_t     countdown_show_anim(void)   { return (uint8_t)s_show_anim; }
uint32_t    countdown_show_rgb(void)    { return s_show_rgb; }

// The show-block parse and its precedence over the built-in ladder, against
// in-memory script.json strings rather than a real installed set - the same
// reason season_pack_at()'s and day_key_parse()'s own tests take strings.
void countdown_show_selftest(int *pass, int *total)
{
    #define CHK(label, cond) do { (*total)++; bool _ok = (cond); \
        printf("  show   %-32s -> %s\n", (label), _ok ? "ok" : "FAIL"); \
        if (_ok) (*pass)++; } while (0)

    // resolve_show() calls day_rules_sync(), which reloads from the ACTIVE
    // set's real script.json the moment it sees s_script_dir disagree with
    // s_setdir - true the instant a real device has ever resolved a set, which
    // a bench unit running this selftest always has. Freezing the cache key to
    // match after each parse is what lets a synthetic document stick around
    // long enough for resolve_show() to read it back, instead of being
    // silently replaced by the real one on the very next call.
    #define PARSE(json, tag) do { \
        day_rules_clear(); day_rules_parse((json), (tag)); \
        snprintf(s_script_dir, sizeof(s_script_dir), "%s", s_setdir); \
    } while (0)

    uint32_t rgb;

    // Exact beats range.
    PARSE("{\"v\":1,\"show\":{\"days\":{"
          "\"3\":{\"anim\":\"pulse\"},"
          "\"1-12\":{\"anim\":\"welcome\"}"
          "}}}", "test:exact-vs-range");
    CHK("exact day 3 beats the 1-12 range",
        resolve_show(CD_SEC_DAYS, 3, &rgb) == ANIM_PULSE &&
        strcmp(countdown_show_source(), "show") == 0);
    CHK("day 5 falls to the range",
        resolve_show(CD_SEC_DAYS, 5, &rgb) == ANIM_WELCOME);

    // "0" vs "0+" - one character apart, very different reach.
    PARSE("{\"v\":1,\"show\":{\"days\":{"
          "\"0\":{\"anim\":\"fireworks\",\"color\":\"#FFB000\"},"
          "\"0+\":{\"anim\":\"welcome\"}"
          "}}}", "test:0-vs-0plus");
    CHK("day 0 matches the exact rule, not 0+",
        resolve_show(CD_SEC_DAYS, 0, &rgb) == ANIM_FIREWORKS && rgb == 0xFFB000);
    CHK("day 5 matches 0+",
        resolve_show(CD_SEC_DAYS, 5, &rgb) == ANIM_WELCOME && rgb == 0);

    // No match at all -> the built-in ladder, and the source says so.
    PARSE("{\"v\":1,\"show\":{\"days\":{\"1-7\":{\"anim\":\"rainbow\"}}}}",
          "test:no-match");
    CHK("day 20 (outside 1-7) falls to the ladder",
        resolve_show(CD_SEC_DAYS, 20, &rgb) == ANIM_BEOURGUEST &&
        strcmp(countdown_show_source(), "ladder") == 0 && rgb == 0);
    CHK("no show block at all still runs the ladder",
        anim_for_days(20) == ANIM_BEOURGUEST);   // the ladder itself, unaffected

    // during/after override the fixed ENCHANTED.
    PARSE("{\"v\":1,\"show\":{"
          "\"during\":{\"0+\":{\"anim\":\"celebrate\"}},"
          "\"after\":{\"0+\":{\"anim\":\"beourguest\",\"color\":\"#1B3A6B\"}}"
          "}}", "test:during-after");
    CHK("during overrides ENCHANTED",
        resolve_show(CD_SEC_DURING, 3, &rgb) == ANIM_CELEBRATE &&
        strcmp(countdown_show_source(), "show") == 0);
    CHK("after overrides ENCHANTED, with colour",
        resolve_show(CD_SEC_AFTER, 10, &rgb) == ANIM_BEOURGUEST && rgb == 0x1B3A6B);

    PARSE("{\"v\":1}", "test:no-show-block");   // no show block: ENCHANTED stands
    CHK("during with no show block is ENCHANTED",
        resolve_show(CD_SEC_DURING, 3, &rgb) == ANIM_ENCHANTED &&
        strcmp(countdown_show_source(), "ladder") == 0);
    CHK("after with no show block is ENCHANTED",
        resolve_show(CD_SEC_AFTER, 10, &rgb) == ANIM_ENCHANTED);

    // Unknown anim name: the whole RULE is dropped (a show rule with no
    // animation says nothing), but a valid colour alongside it is a separate
    // field and is not swept away with it - same as anim.json's own
    // independence between the two (sounds_anim_selftest's "bad colour ignored,
    // anim still applied" is the mirror image of this).
    PARSE("{\"v\":1,\"show\":{\"days\":{\"5\":{\"anim\":\"lightsaber\",\"color\":\"#112233\"}}}}",
          "test:unknown-anim");
    CHK("unknown anim name drops the rule -> ladder",
        resolve_show(CD_SEC_DAYS, 5, &rgb) == ANIM_FIREWORKS &&
        strcmp(countdown_show_source(), "ladder") == 0 && rgb == 0);

    // Bad colour: the animation still applies, the colour does not.
    PARSE("{\"v\":1,\"show\":{\"days\":{\"5\":{\"anim\":\"welcome\",\"color\":\"notacolor\"}}}}",
          "test:bad-color");
    CHK("bad colour ignored, anim still wins",
        resolve_show(CD_SEC_DAYS, 5, &rgb) == ANIM_WELCOME &&
        strcmp(countdown_show_source(), "show") == 0 && rgb == 0);

    // Malformed whole document: an unrecognised version drops EVERYTHING in
    // the file, including the show block - the same whole-file gate the day
    // rules above already go through, since both live in one document.
    PARSE("{\"v\":2,\"show\":{\"days\":{\"5\":{\"anim\":\"pulse\"}}}}",
          "test:bad-version");
    CHK("unrecognised script.json version drops the show block too",
        resolve_show(CD_SEC_DAYS, 5, &rgb) == ANIM_FIREWORKS &&
        strcmp(countdown_show_source(), "ladder") == 0);

    // Leave the table empty and the cache invalidated, so the next real tap
    // re-reads the active set's actual script.json instead of trusting
    // whatever this test last parsed.
    day_rules_clear();
    s_script_dir[0] = '\0';

    #undef PARSE
    #undef CHK
}

// What the active set declares, for `countdown script`. Printed rather than
// returned: choosing probabilistically already made "it didn't play"
// unfalsifiable, and a rule that was never parsed looks exactly like a rule
// whose clips are missing unless something says which.
// The body of the dump, against whatever set is currently loaded.
static void script_dump_loaded(const char *dir)
{
    if (!dir || !dir[0]) { printf("no set resolved - floor only, no script\n"); return; }
    printf("script     : %s/script.json%s\n", dir,
           s_script_seen ? "" : "  (absent, or a version this build cannot read)");
    if (!s_rules) { printf("rules      : none\n"); return; }
    printf("arena      : %u/%u bytes, %u element(s)\n",
           (unsigned)s_arena_used, (unsigned)CD_DAY_ARENA, (unsigned)s_els);

    for (int sec = 0; sec < CD_SEC_COUNT; sec++) {
        bool any = false;
        for (int i = 0; i < s_rules; i++) {
            if (s_rule[i].sec != sec) continue;
            if (!any) { printf("%s:\n", CD_SEC_NAME[sec]); any = true; }

            char key[16];
            if (s_rule[i].hi >= CD_DAY_OPEN)      snprintf(key, sizeof(key), "%d+", s_rule[i].lo);
            else if (s_rule[i].lo == s_rule[i].hi) snprintf(key, sizeof(key), "%d", s_rule[i].lo);
            else snprintf(key, sizeof(key), "%d-%d", s_rule[i].lo, s_rule[i].hi);
            printf("  %-9s\n", key);

            for (int j = 0; j < s_rule[i].n_alts; j++) {
                const day_alt_t *a = &s_alt[s_rule[i].first_alt + j];
                printf("    %-6s %-9s",
                       a->w ? "pool" : "rung",
                       a->when ? CD_WHEN_NAME[a->when] : "-");
                for (int k = 0; k < a->n_els; k++) {
                    const day_el_t *e = &s_el[a->first_el + k];
                    printf(" %s%s", e->opt ? "?" : "",
                           e->slot == EL_CLIP ? &s_arena[e->off] : CD_SLOT_NAME[e->slot]);
                }
                if (a->w) printf("   w=%u", a->w);
                printf("\n");
            }
        }
    }
}

// `countdown script` with no argument: the set the ACTIVE configuration
// resolves to, ignoring nothing, because nothing has been asked of it.
void countdown_script_dump(void)
{
    day_rules_sync();
    script_dump_loaded(s_setdir);
}

// The same, for a set the caller has already resolved - which is how the CLI
// asks "what would a tap TODAY actually read?".
//
// WHY THIS EXISTS. The dump used to report s_setdir and only s_setdir, which is
// the configured theme resolved with no preference at all: no voice order, no
// season rule. With the Caretaker installed in October it printed pack 1 and
// "rules: none" while a real tap was reading pack 3 - the diagnostic disagreeing
// with the device, silently, in the month it was most needed. Authoring a
// seasonal set against that readout would mean debugging the wrong file.
//
// The live rules are put back before this returns, so a bench command cannot
// leave the next tap reading somebody else's script.
void countdown_script_dump_dir(const char *dir)
{
    if (!dir || !dir[0] || strcmp(dir, s_script_dir) == 0) {
        countdown_script_dump();
        return;
    }
    snprintf(s_script_dir, sizeof(s_script_dir), "%s", dir);
    day_rules_load();
    script_dump_loaded(dir);

    s_script_dir[0] = '\0';      // force the live set back on the next sync
    day_rules_sync();
}

// Which pack the season rules promote TODAY, "" if none. Follows the dev date,
// exactly as a tap does - so a rehearsal of October answers as October.
void countdown_season_pack(char *out, size_t sz)
{
    season_pack(out, sz);
}

int countdown_cheeky(char paths[][CD_PATH_MAX], int max)
{
    int n = 0;
    return put_random_slot(paths, &n, max, "cheeky", SLOT_CHEEKY) ? n : 0;
}

// Which section a day falls in, and what that section counts. Lifted out of
// countdown_build() so the sweep below asks the question in EXACTLY the same
// words the tap does - a sparkle computed one way and spent another is the
// failure this whole feature would be judged by.
static void cd_section_of(int days, int span, int *sec, int *idx)
{
    if      (days >= 0)     { *sec = CD_SEC_DAYS;   *idx = days; }
    else if (days >= -span) { *sec = CD_SEC_DURING; *idx = -days; }
    else                    { *sec = CD_SEC_AFTER;  *idx = -days - span; }
}

int countdown_build(int days, int span, char paths[][CD_PATH_MAX], int max,
                    uint8_t *anim_out, uint32_t *rgb_out)
{
    int n = 0;
    uint8_t anim = ANIM_CELEBRATE;

    // --- what this set DECLARES for this day, before any built-in tier -----
    //
    // AHEAD OF THE PREAMBLE, not after it. A day rule names every clip it wants
    // including its own opener, which is the whole point of making the preamble
    // an ordinary element - and if the built-in emitted one first, a script that
    // also asks for one gets it twice. (It did, on the bench: "preamble +
    // preamble + xmas-5-open".) So nothing is down when a rule runs, and
    // `{ordinary}` hands back a clean slate.
    //
    // Ahead of `today` and `tomorrow` deliberately, too. An author who named day
    // one has said something about it that "tomorrow" cannot, and the twelve
    // days of Christmas overlap both by design - a rule that lost to the
    // built-in line could never reach the day it was written for.
    //
    // Which section, and what it counts, is decided once here: each counts from
    // its OWN zero (see the day-rule block), and those two numbers already exist
    // below as `-days` and `since`.
    {
        int sec, idx;
        cd_section_of(days, span, &sec, &idx);

        int n2 = 0;
        if (day_rule_emit(sec, idx, paths, &n2, max)) {
            // The LED show follows the distance, never the words, so a
            // declared line keeps the escalation the day would have had -
            // resolve_show() is that escalation, whether a set's own `show`
            // block states it or the built-in ladder does.
            uint32_t rgb;
            anim_id_t a = resolve_show(sec, idx, &rgb);
            if (anim_out) *anim_out = (uint8_t)a;
            if (rgb_out)  *rgb_out  = rgb;
            return n2;
        }
    }

    // A short warm-up before the count, so the daily moment announces itself
    // instead of starting cold. Only here - the cheeky lines stay instant,
    // which is the joke. The last two days get a more excited cut if it exists.
    const char *pre = (days >= 0 && days <= 1 && have("preamble-dayof"))
                        ? "preamble-dayof" : "preamble";
    if (have(pre)) put_random(paths, &n, max, pre);
    else           put_random(paths, &n, max, "preamble");   // preamble-N pool

    // --- who is being spoken to, and about whom --------------------------
    // Second person when the tapper IS the owner: "Joe! Three days until YOUR
    // birthday!". Third person otherwise: "Three days until JOE'S birthday!".
    //
    // Owner does NOT gate who hears it. Everyone in the house should hear that
    // Joe's birthday is in three days - that is most of the fun. All it changes
    // is grammatical person.
    //
    // The vocative goes to the second person only. "Sam! Three days until
    // Joe's birthday!" is a sentence that names two people and confuses which
    // one it is about, and the confusion lands on the one word that was
    // supposed to make this feel personal.
    const bool second = tapper_is_owner();
    if (second) put_name(paths, &n, max, s_tapper, "");


    if (days < 0 && days >= -span) {
        // --- DURING ---------------------------------------------------------
        // They are there. `days` is negative and the branch below would read
        // that as "one day since our trip" - on the second morning of a trip
        // that has eight mornings left. Counting up from a thing that has not
        // finished is the failure this whole span field exists to prevent.
        //
        // With no `during` clips recorded, fall back to `today`. Every set
        // already ships one, it is written as a complete announcement, and on
        // day six of a trip "today's the day" is at worst a slightly wrong
        // tense - where silence for ten days straight reads as a dead device.
        // The fallback also costs nothing later: record `during` and the set
        // starts using it, with no firmware change.
        int n2 = n;
        if (!put_random(paths, &n2, max, "during") &&
            !put_random(paths, &n2, max, "today")) return 0;
        n = n2;

        // ENCHANTED (or a set's own `show.during` rule) even when the words
        // came from the `today` pool, because the PHASE picks the show and
        // the pool only picks the words. Day one gets fireworks through the
        // days == 0 branch below; running that same fanfare every morning of
        // a ten-day trip would spend it.
        uint32_t rgb;
        anim_id_t a = resolve_show(CD_SEC_DURING, -days, &rgb);
        if (anim_out) *anim_out = (uint8_t)a;
        if (rgb_out)  *rgb_out  = rgb;
        return n;
    }

    if (days < 0) {
        // --- after the trip -------------------------------------------------
        // Past the span now, so `since` counts from the END rather than the
        // start - "one day since our trip" means one day since it finished.
        int since = -days - span;
        uint32_t after_rgb;
        anim = (uint8_t)resolve_show(CD_SEC_AFTER, -days - span, &after_rgb);

        // A declared `after` rule (handled at the top) bypasses the
        // CD_SINCE_MAX cap below, which is intended: the cap exists because a
        // GROWING NUMBER gets sadder every morning, and a line somebody wrote
        // for day thirty is a choice rather than an accident.
        // For a couple of months, count up ("twelve days since our trip").
        // After that a growing number just gets sad, so taper to the warm lines.
        bool counted = false;
        if (since <= CD_SINCE_MAX && chance(70)) {
            int before = n;
            if (put_count(paths, &n, max, since) &&
                put_random(paths, &n, max, "tail-since")) {
                counted = true;
            } else {
                n = before;                   // bank incomplete - fall through
            }
        }
        if (!counted) {
            // Occasionally remind them the countdown can be restarted.
            if (have("after-howto") && chance(25)) put_random(paths, &n, max, "after-howto");
            else if (!put_random(paths, &n, max, "after")) return 0;
        }
        if (anim_out) *anim_out = anim;
        if (rgb_out)  *rgb_out  = after_rgb;
        return n;
    }

    // --- before / on the trip ----------------------------------------------
    // `today` and `tomorrow` are treated as complete announcements ("Today's
    // the day! We're going to Disney!"), so they take no closer.
    //
    // This used to try to tell a pool from a bare word, and give the bare word
    // a `mile-final` closer to prop it up. It can't: the bare file IS variant 0
    // of the pool, so "today.wav" and "today-1.wav" are the same id spelled two
    // ways, and no filename test can separate them. A bank whose today/tomorrow
    // are single bare words gets a lone "Today!" after the fanfare, which is
    // the trade for pools working everywhere. Record them as sentences.
    //
    // ONE call, ahead of every branch below: the show is a function of `days`
    // alone (docs/animation-cues.md 4), and days==0/1/beyond-saying/the plain
    // ladder all feed it the SAME number regardless of which words get chosen
    // - so there is exactly one decision to make here, not four. This is also
    // what retires anim_for_days() and the ladder that used to be duplicated
    // inline in the `else` branch below (see resolve_show()'s own comment).
    uint32_t days_rgb;
    anim = (uint8_t)resolve_show(CD_SEC_DAYS, days, &days_rgb);

    bool full_line = false;
    bool had_lead  = false;     // did a lead-in go before the count?
    if (days == 0) {
        if (!put_bigday(paths, &n, max, "today", second)) return 0;
        full_line = true;
    } else if (days == 1) {
        if (!put_bigday(paths, &n, max, "tomorrow", second)) return 0;
        full_line = true;
    } else if (beyond_saying(days)) {
        // Past two years there is no honest number - "thirty-seven months" is
        // not an answer a person would give.
        //
        // This used to ask count_in(CD_TIER_YEARS, days) == 0, meaning to ask
        // the coarsest tier whether it could say this at all. It cannot answer
        // that question: 0 also means "too near for years", which is true of
        // every distance under six months. See beyond_saying().
        //
        // `distant` is a whole sentence
        // ("that's a long time yet"), so like today/tomorrow it takes NO lead
        // and NO tail: "There's only a long time to go" is not English, and it
        // is the same trap that once produced "Today to go!".
        if (put_random(paths, &n, max, "distant")) full_line = true;
        else return 0;              // no clip for it: say nothing, the cue plays
    } else {
        // A lead-in only sometimes, so it doesn't get predictable.
        int before_lead = n;
        if (chance(35)) put_random_slot(paths, &n, max, "lead", SLOT_LEAD);
        had_lead = (n > before_lead);
        int before = n;
        if (!put_count(paths, &n, max, days)) {
            // The distance is sayable in principle but this bank hasn't got the
            // clip - a set holding only m1..m3, asked about four months. Rather
            // than go silent, shrug: "that's a long time yet" is true, in
            // character, and better than a countdown that mysteriously stops
            // working past the last number somebody recorded.
            //
            // Rewind past the LEAD, not just the count: `distant` is a whole
            // sentence and "There's only a long time" is not English.
            n = before_lead;
            if (put_random(paths, &n, max, "distant")) full_line = true;
            else { n = before; return 0; }    // nothing to say; the cue plays alone
        }
    }

    // Closer. The normal trailers grammatically follow a COUNT ("twelve days to
    // go", "six weeks until the castle"), so they can't be used after
    // today/tomorrow - that produced "Today to go!". Those two days take a
    // standalone closer only.
    if (days <= 1) {
        // Nothing follows a full-sentence announcement.
    } else if (full_line) {
        // `distant` is a whole sentence too, and it lands here because it is
        // more than a day out. Same rule: nothing follows it.
    } else {
        const char *mile = NULL;
        if      (days == 7)              mile = "mile-week";
        else if (days == 30)             mile = "mile-month";
        else if (days <= 3)              mile = "mile-final";

        // The personal closer, when there is an owner and the set can say it.
        //
        //   2nd  <count> [tail-you]                    one breath, preferred
        //   2nd  <count> [until] [your] [tail-poss]    constructed fallback
        //   3rd  <count> [until] [joe-poss] [tail-poss]
        //
        // `until` is its own clip for a reason that is easy to miss: today's
        // `tail` works because the connector is baked into it ("...left to
        // go"). Put a possessive in between and there is nothing left to say
        // "until" - "three days" / "Joe's" / "birthday!" has a hole in it.
        //
        // A one-breath tail-you wins where it exists, because a line recorded
        // whole joins better than the same words spliced from three, and the
        // seams are the entire risk. The constructed form is what means nobody
        // HAS to record it.
        //
        // Every branch is all-or-nothing: rewind rather than emit half a
        // sentence. A countdown that stops after "three days until" is worse
        // than one that never mentioned whose birthday it is.
        bool personal = false;
        if (s_owner[0] && !(mile && chance(50))) {
            int before = n;
            if (second && put_random(paths, &n, max, "tail-you")) {
                personal = true;
            } else if (put_random(paths, &n, max, "until") &&
                       (second ? put_random(paths, &n, max, "your")
                               : put_whose_poss(paths, &n, max)) &&
                       put_random(paths, &n, max, "tail-poss")) {
                personal = true;
            } else {
                n = before;
            }
        }

        if (personal)                         { /* said whose it is; nothing follows */ }
        else if (mile && have(mile) && chance(80)) put_random(paths, &n, max, mile);
        // Never a bare number (Ben, 3 Dec): a count needs a lead-in before it
        // or a closer after it. The opener alone does not count - "[sting]
        // two months." is what a tap said one time in seven. So the closer is
        // a coin toss only when a lead-in already framed the count.
        else if (!had_lead || chance(85))     put_random_slot(paths, &n, max, "tail", SLOT_TAIL);
    }

    if (anim_out) *anim_out = anim;
    if (rgb_out)  *rgb_out  = days_rgb;
    return n;
}

// --- pressure ---------------------------------------------------------------
// Nothing is ever off the table. A candidate that DOESN'T play gets more likely
// on the next tap; when it fires it drops back to its base and climbs again.
//
// This replaced three separate gates - a daily mark, a taper, and a cheeky
// streak - after the countdown turned out to be undemonstrable 167 days out:
// is_speaking_day() fell through to a fortnightly branch, 167 % 14 = 13, and
// the next speaking day was thirteen away. A hard gate has no middle setting;
// silent was silent all day and no amount of tapping could coax it.
//
// Reset-then-climb, deliberately NOT decay. If the countdown became less likely
// after playing, somebody who wanted to hear it again would have no way to get
// it - which is the frustration this exists to remove. See
// docs/audio-selection.md.
// CD_STEP (20 a tap) and CD_CAP (85) live in cdpress.h now, with the rule
// that dates more than 90 days out climb by 5 and stop at 30 (Ben, 8 Dec
// 2026) - cd_step() and cd_chance(), tested on the host in test_cdpress.c.
#define CD_FIRST_TODAY  25      // this BAND hasn't heard it today
#define CD_ALWAYS_BOOST 30      // the band's mode is "always"
#define CHEEKY_STEP     25      // per consecutive tap of the SAME band
#define CHEEKY_CAP      80

// Countdown pressure is GLOBAL across bands, but PER OCCASION.
//
// Global across bands because the countdown is about the day, not about which
// card is in your hand - and passing cards round a room changes the band on
// every tap, so per-band pressure could never accumulate at all. That is the
// demo failing the same way twice.
//
// Per occasion because sharing one counter meant a Halloween countdown firing
// drained the TRIP's pressure: October was the month the trip went quiet, and
// nothing in the logs said why. Each occasion now builds its own case for being
// heard.
//
// RAM only, per data-model 2. Losing it to a reboot costs one repeated sound.
static int32_t s_cd_pressure[OCC_SLOT_MAX];
static long    s_pressure_day = -1;      // midnight resets them all

// Cheeky pressure IS per band: "you keep tapping THIS card" has no meaning once
// you pick up a different one. Cleared in countdown_due when the band changes.
static int32_t s_cheeky_pressure = 0;

// Last decision, for `countdown why` - a probabilistic chooser that can't be
// interrogated turns "it didn't play" into an unfalsifiable claim. One row per
// occasion that was considered, because with per-occasion pressure "why didn't
// the trip speak" now has an answer that isn't visible from the winner alone.
typedef struct {
    int  slot, days, base, bonus, pressure, chance, roll;
    bool forced, hit, off, in_window;
    // Excluded by OCC_F_OWNERS_ONLY: in window, enabled, and simply not this
    // card's business. Recorded rather than skipped silently like the other
    // exclusions above it, because this is the only one that depends on WHO IS
    // HOLDING THE CARD - so it is the only one where the same device, on the
    // same day, legitimately answers two people differently. That is
    // indistinguishable from a fault unless something can say so.
    bool not_theirs;
    // No label: `countdown why` looks it up by slot when it prints. Keeping a
    // copy of every considered occasion's name cost 64 x 32 bytes on every boot
    // for a command typed after a tap (RAM audit, 15 Sep 2026).
} why_row_t;

// Rows for the DISPLAY. Sixteen occasions in window at once is more than any
// household has; past that, `countdown why` says how many it is not showing.
// Pressure does not come from these rows (see countdown_due), so capping them
// changes what is printed and nothing about what speaks.
#define WHY_ROWS 16

static struct {
    why_row_t row[WHY_ROWS];
    int       n;
    int       more;          // considered, but past WHY_ROWS
    int       winner;        // slot that spoke, or -1
    bool      off;           // the BAND was off; no occasion was even considered
} s_why;

_Static_assert(OCC_SLOT_MAX <= 64, "pressure_mask in countdown_due is a uint64_t over the slots");

// The name `countdown why` prints for a slot, looked up now.
static const char *why_label(int slot, char *buf, size_t sz)
{
    occasion_t oc;
    if (occ_effective_get(slot, &oc)) snprintf(buf, sz, "%s", oc.label[0] ? oc.label : oc.id);
    else                              snprintf(buf, sz, "(slot %d, gone)", slot);
    return buf;
}

// The taper's old job, without the cliff.
//
// THE FAR STEP exists because occasions became unbounded. Every occasion in its
// window rolls INDEPENDENTLY below, and the tap speaks if ANY of them hits, so
// each always-present occasion multiplies the chance of a tap speaking at all.
// While only the trip was unbounded that did not matter; since birthdays count
// all year (person.c), a household of four carries five.
//
// Measured on magic2, 19 Sep 2026, before this step existed: a first tap of the
// day went from speaking 40% of the time to 78% with two birthdays unbounded,
// and to 92% at four people; later taps 15% -> 39% -> 56%. Ben chose to taper
// rather than to change the contest, so a distant occasion is PRESENT and
// nearly silent: at 5%, three unbounded occasions speak on about 14% of later
// taps instead of 39%.
//
// Safe because the milestones do not come through here. cd_forced() makes days
// 30, 7, 1 and 0 certain on the first tap of the day, whatever this returns -
// which is the whole point of counting all year.
#define CD_FAR_WINDOW 90        // beyond three months, barely ever
static int cd_base(int days)
{
    if (days <  0) return 25;      // inside a trailing window, counting up
    if (days <= 7) return 90;
    if (days <= CD_DAILY_WINDOW)  return 60;
    if (days <= CD_WEEKLY_WINDOW) return 35;
    if (days <= CD_FAR_WINDOW)    return 15;
    return 5;
}

// Days that get exactly one chance to land, so they don't get one at all.
static bool cd_forced(int days, int lead_days)
{
    if (days == 0 || days == 1) return true;          // today / tomorrow
    if (days == 7 || days == 30) return true;         // the milestones
    if (lead_days > 0 && days == lead_days) return true;  // first day in window
    return false;
}

void countdown_why(void)
{
    printf("last tap:\n");
    if (s_why.off) {
        printf("  countdown OFF for that band - a stated choice is not a probability\n");
        return;
    }
    if (s_why.n == 0) {
        printf("  no occasion in window (or the clock isn't set)\n");
        return;
    }

    // One row per occasion that was considered. The point of showing the losers
    // is that "why didn't the trip speak" is not answerable from the winner.
    printf("  %-16s %6s %5s %6s %8s %6s %5s\n",
           "occasion", "days", "base", "bonus", "pressure", "chance", "roll");
    for (int i = 0; i < s_why.n; i++) {
        why_row_t *w = &s_why.row[i];
        char mark = (w->slot == s_why.winner) ? '*' : ' ';
        char label[OCC_LABEL_LEN + 16];
        why_label(w->slot, label, sizeof(label));
        if (w->not_theirs) {
            // No numbers, because none were rolled. Printing a 0% chance here
            // would read as "it was considered and lost", which is the wrong
            // answer to the question this row exists to answer.
            printf("%c %-16s %6d %5s %6s %8s %6s %5s  not their card\n",
                   mark, label, w->days, "-", "-", "-", "-", "-");
        } else if (w->forced) {
            printf("%c %-16s %6d %5s %6s %8d %6s %5s  FORCED%s\n",
                   mark, label, w->days, "-", "-", w->pressure, "100%", "-",
                   (w->slot == s_why.winner) ? "" : " (outranked)");
        } else {
            printf("%c %-16s %6d %5d %6d %8d %5d%% %5d%s\n",
                   mark, label, w->days, w->base, w->bonus, w->pressure,
                   w->chance, w->roll,
                   w->hit ? (w->slot == s_why.winner ? "  <- spoke" : "  hit, outranked")
                          : "");
        }
    }
    if (s_why.more > 0)
        printf("  ... and %d more occasion(s) in window, not shown\n", s_why.more);
    if (s_why.winner < 0) printf("  nothing hit - the cue played (or cheeky did)\n");
    else {
        // Which source chose the animation - the same distance-only rule
        // either way (docs/animation-cues.md 4), but only "show" means the
        // active set's own script.json said so.
        char colour[10] = "default";
        if (s_show_rgb) snprintf(colour, sizeof(colour), "#%06lX", (unsigned long)s_show_rgb);
        printf("  show: %-6s -> %-10s  colour %s\n",
               countdown_show_source(), anim_name((anim_id_t)s_show_anim), colour);
    }

    printf("now:\n");
    for (int i = 0; i < s_why.n; i++) {
        int slot = s_why.row[i].slot;
        char label[OCC_LABEL_LEN + 16];
        printf("  pressure %-16s %d\n", why_label(slot, label, sizeof(label)), (int)s_cd_pressure[slot]);
    }
    printf("  cheeky (this band)       %d\n", (int)s_cheeky_pressure);
    printf("  pressures are per occasion, shared across bands, cleared at midnight\n");
}

// --- per-band state ---------------------------------------------------------
// {day we last greeted this band, which variant, mode}. Same 8-byte footprint
// as the original {day,idx} thanks to padding, so older records read cleanly.
// How often a band speaks the countdown. Declared here rather than further
// down because rec_load() below validates against them.
#define CD_DAILY  0
#define CD_ALWAYS 1
#define CD_OFF    2

// APPEND ONLY, for the reasons spelled out in store.c. This one is less
// dangerous than an enrolment - the worst case is a band forgetting it was
// greeted today, or reverting to the default speaking mode - but "less
// dangerous" is not a reason to lose a setting somebody chose.
// `day` stayed exactly where it was and still means occasion 0, the trip. The
// per-occasion marks were APPENDED after it rather than folded into an array
// starting at zero, because every record already in the field is the original
// eight bytes and rec_load copies only as far as the overlap - so an existing
// band keeps its trip mark, and gains seven zeroed ones meaning "not yet
// spoken", which is true.
//
// Separate marks per occasion, not one shared mark, is the whole point: a tap
// that spent today's greeting on Christmas must not also silence the trip. It's
// what lets repeat taps DRAIN the queue instead of the occasions competing for
// one slot. (#36 builds on this.)
typedef struct {
    int32_t day;                    // occasion 0 (the trip)
    int16_t idx;
    uint8_t mode;
    uint8_t _pad;                   // was implicit padding; named so the offsets
                                    // below are the compiler's business, not luck
    // Sized for the FULL slot space (OCC_SLOT_MAX), which is 64: 8 + 4*63 =
    // 260 bytes per band.
    //
    // Grown now, deliberately, while it is still nearly free: existing records
    // read short and the new marks come back zero, which correctly means "not
    // yet spoken". Doing it once a household has a year of accumulated records
    // is the same append with something to lose.
    //
    // THIS ARRAY is why the slot count is not free to raise. It is per BAND, so
    // 64 slots costs 260 bytes x every enrolled card, in a 64 KB NVS partition
    // shared with enrolments, people, feeds and Wi-Fi. Keying the ledger on the
    // occasion ID rather than the slot removes the linear cost entirely -
    // data-model-v2.md 4.1 - and is the change that makes this number stop
    // mattering. It is a real debt, and it is not this change.
    int32_t day_n[OCC_SLOT_MAX - 1];   // occasions 1..OCC_SLOT_MAX-1
} cd_rec_t;

static int32_t rec_day(const cd_rec_t *r, int occ)
{
    if (occ <= 0 || occ >= OCC_SLOT_MAX) return r->day;
    return r->day_n[occ - 1];
}

static void rec_set_day(cd_rec_t *r, int occ, int32_t v)
{
    if (occ <= 0 || occ >= OCC_SLOT_MAX) r->day = v;
    else                                 r->day_n[occ - 1] = v;
}

// Length-tolerant read, matching store.c's entry_load(). Returns false if there
// is no record at all; a record of an unexpected SIZE is read as far as the
// overlap goes rather than discarded, so growing this struct later - or an OTA
// rollback after a build that already grew it - doesn't reset what the owner
// picked.
// It used to read into a fixed CD_READ_MAX stack buffer, sized "generously
// larger than cd_rec_t". That was fine at 132 bytes and stops being fine at
// 260: the buffer has to track the struct upward, rec_load runs on the tap path
// AND on the HTTP task, and a stack buffer that grows whenever somebody raises
// a #define is an overflow waiting for a reason. A 1 KB buffer on the HTTP task
// already took this device down once with a LoadProhibited.
//
// So ASK how big the record is first. The common case then reads straight into
// the caller's struct with no second buffer at all, and the only case that
// needs one - a record written by a LATER build, or read after an OTA rollback
// - is unbounded by definition and belongs on the heap.

static bool rec_load(nvs_handle_t h, const char *uid_hex, cd_rec_t *out)
{
    memset(out, 0, sizeof(*out));
    out->idx  = -1;                    // defaults, for a record that predates a field
    out->mode = CD_DAILY;

    size_t stored = 0;
    if (nvs_get_blob(h, uid_hex, NULL, &stored) != ESP_OK || stored == 0) return false;

    if (stored <= sizeof(*out)) {
        // Every record an older build wrote lands here. `out` is already zeroed,
        // so the marks a short record does not carry read back as 0 - which
        // means "not yet spoken", and is true.
        size_t cap = sizeof(*out);
        if (nvs_get_blob(h, uid_hex, out, &cap) != ESP_OK) return false;
    } else {
        uint8_t *buf = malloc(stored);
        if (!buf) return false;                  // keep the defaults; retry later
        esp_err_t rc = nvs_get_blob(h, uid_hex, buf, &stored);
        if (rc == ESP_OK) memcpy(out, buf, sizeof(*out));
        free(buf);
        if (rc != ESP_OK) return false;
    }

    if (out->mode > CD_OFF) out->mode = CD_DAILY;   // stored value is input, not a promise
    return true;
}

// The same encoder store.c keys on, so a band's countdown record and its
// enrollment live under the identical string. They used to agree only because
// both hard-coded four bytes; with 7-byte cards reading correctly, two
// independent copies of "how to spell a UID" would silently split a card's
// record in half - the enrollment under fourteen characters, the countdown
// under the first eight.
static void band_key(const uint8_t *uid, uint8_t len, char key[UID_HEX_MAX])
{
    uid_hex(uid, len, key, UID_HEX_MAX);     // handles the button's "btn" too
}

int countdown_get_mode(const char *uid_hex)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return CD_DAILY;
    cd_rec_t rec;
    int mode = rec_load(h, uid_hex, &rec) ? rec.mode : CD_DAILY;
    nvs_close(h);
    return mode;
}

void countdown_set_mode(const char *uid_hex, int mode)
{
    if (mode < CD_DAILY || mode > CD_OFF) mode = CD_DAILY;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    cd_rec_t rec;
    rec_load(h, uid_hex, &rec);        // best effort: defaults if absent
    rec.mode = (uint8_t)mode;
    nvs_set_blob(h, uid_hex, &rec, sizeof(rec));
    nvs_commit(h);
    nvs_close(h);
}

// Clear "already greeted today" for EVERY band, keeping their modes. Called when
// the trip date changes: otherwise the daily gate hides the new count until
// tomorrow, which looks exactly like the date not having saved.
void countdown_reset_all(void)
{
    // Every caller of this is a date changing, which is exactly when what is
    // owed changes too.
    countdown_sparkle_dirty();

    nvs_iterator_t it = NULL;
    esp_err_t r = nvs_entry_find("nvs", NS, NVS_TYPE_BLOB, &it);
    int cleared = 0;
    while (r == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        nvs_handle_t h;
        if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
            cd_rec_t rec;
            if (rec_load(h, info.key, &rec)) {
                // Every occasion's mark, not just the trip's. Clearing one and
                // leaving the rest would mean changing the date re-armed the
                // countdown for some bands and silently not for others.
                rec.day = 0;                    // keep idx + mode
                memset(rec.day_n, 0, sizeof(rec.day_n));
                nvs_set_blob(h, info.key, &rec, sizeof(rec));
                nvs_commit(h);
                cleared++;
            }
            nvs_close(h);
        }
        r = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    if (cleared) ESP_LOGI(TAG, "trip date changed - re-armed %d band(s)", cleared);
}

void countdown_reset_today(const char *uid_hex)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    cd_rec_t rec;
    // Read to keep the band's mode and last-clip index, but write either way.
    // Conditioning the write on a successful read means a band with no record
    // yet silently keeps its greeted-today mark, and the button on the page
    // appears to do nothing at all. (rec_load also no longer throws away a
    // record whose size doesn't match this build - see its comment.)
    rec_load(h, uid_hex, &rec);                  // best effort
    rec.day = CD_FORCE;                          // not just "unmarked" - forced
    esp_err_t rc = nvs_set_blob(h, uid_hex, &rec, sizeof(rec));
    if (rc == ESP_OK) nvs_commit(h);
    else ESP_LOGW(TAG, "reset-today %s failed: %s", uid_hex, esp_err_to_name(rc));
    nvs_close(h);
}

// ---------------------------------------------------------------------------
// SPECIALS - a line worth waiting for, and a ring that says so.
//
// docs/sparkle-rules-plain.md is the decided behaviour in plain English. The
// short of it: a set marks some rules special, the ring sparkles while one is
// owed and unheard, and the first tap that plays it stops the sparkle.
//
// Two halves meet here. WHAT IS SPECIAL is the pack's, read from the script
// table above. WHAT HAS BEEN HEARD is the device's, in special.c. This file
// owns the question they answer together, because it is the only one that
// knows which rule a day belongs to.
// ---------------------------------------------------------------------------

// Could this rule be spoken at all, with what is installed?
//
// "A special whose recordings cannot be resolved is not a special" (rule 10):
// a sparkle nobody can ever spend is worse than silence. Checked on the CLIPS
// an alternative names, not on a dry run of the draw - the draw is random and
// the answer must not be. A slot ({count}, {listener}...) counts as resolvable
// here: whether a name is recorded depends on who taps, and an alternative
// that fails on one falls through to the next rung at emit time anyway.
//
// Optional elements ('?') are ignored for the same reason they are optional.
static bool day_rule_can_speak(int r, int days)
{
    const day_rule_t *rule = &s_rule[r];
    for (int i = 0; i < rule->n_alts; i++) {
        const day_alt_t *a = &s_alt[rule->first_alt + i];
        if (day_alt_is_ordinary(a)) continue;      // drawing it means "decline"
        bool all = true;
        for (int e = 0; e < a->n_els && all; e++) {
            const day_el_t *el = &s_el[a->first_el + e];
            if (el->slot != EL_CLIP || el->opt) continue;
            char id[CD_PATH_MAX];
            day_expand(&s_arena[el->off], days, id, sizeof(id));
            if (!have(id)) all = false;
        }
        if (all) return true;
    }
    return false;
}

// Is a special owed for this (section, day), and which one is it? The script
// table must already be loaded for the set that would speak.
//
// Returns the rule id, or 0 for "nothing special here" - which covers three
// different states on purpose: no rule owns today, the rule that owns it is
// not flagged, or it is flagged and cannot be spoken.
static uint32_t special_rule_here(int days, int span)
{
    int sec, idx;
    cd_section_of(days, span, &sec, &idx);
    if (idx < 0) return 0;
    int r = day_rule_for(sec, idx);
    if (r < 0 || !s_rule[r].spark) return 0;
    if (!day_rule_can_speak(r, idx))  return 0;
    return rule_id_of(&s_rule[r]);
}

// --- the sweep -------------------------------------------------------------
// The answer is CACHED rather than computed on demand, and that is deliberate.
// Working it out means pointing the script table at each occasion's own set in
// turn, and the table is what the tap path reads: doing that from the web
// server's task while somebody taps would be two tasks holding one table. The
// sweep runs where the tap runs, and the page and the ring read what it left.
static uint8_t  s_spark[OCC_SLOT_MAX];      // 0 none, 1 owed, 2 heard
static long     s_spark_day   = LONG_MIN;   // the day the sweep was for
static volatile bool s_spark_dirty = true;  // something changed; sweep again

void countdown_sparkle_dirty(void) { s_spark_dirty = true; }

int countdown_special_state(int slot)
{
    if (slot < 0 || slot >= OCC_SLOT_MAX) return 0;
    return s_spark[slot];
}

// Walk every occasion in its window and ask ITS OWN set whether today is
// special. Borrows the set directory the way countdown_due_preview() borrows
// the voice - resolved without committing to it, and put back before anything
// else looks.
static void sparkle_sweep(long today)
{
    // STATIC, not automatic. This runs in the main task, which composes
    // phrases and parses script.json with cJSON on the same stack - and the
    // occasion record alone is a few hundred bytes. Only ever entered from
    // that one task, so there is nothing for a second caller to trample.
    static uint8_t    state[OCC_SLOT_MAX];
    static occasion_t oc;
    static char       dir_was[MEDIA_DIR_MAX], dir[MEDIA_DIR_MAX];
    static char       pref[MEDIA_VOICE_ORDER_LEN];

    memset(state, 0, sizeof(state));
    snprintf(dir_was, sizeof(dir_was), "%s", s_setdir);

    // One pass over the calendar, as the tap does (occ_snapshot). This sweep
    // runs on the main task after a special is heard, so the per-slot reads
    // it used to make also delayed the next tap.
    occ_snap_t *snap = calloc(OCC_SLOT_MAX, sizeof(*snap));
    if (!snap) return;               // try again on the next tick; s_spark_dirty stays set
    occ_snapshot(snap);

    int owed = 0, heard = 0;
    for (int i = 0; i < OCC_SLOT_MAX; i++) {
        if (!snap[i].live)                 continue;
        oc = snap[i].o;
        if (!(oc.flags & OCC_F_ENABLED))   continue;
        if (oc.flags & OCC_F_USER_OFF)     continue;
        if (!snap[i].in_window)            continue;
        int d = snap[i].days;
        if (d == INT_MIN) continue;

        // An owners-only occasion still sparkles: the ring shows for everyone,
        // because the device cannot know whose occasion it is until somebody
        // taps (rule 9). It is spendable - by an owner's card - which is all
        // rule 10 asks.
        const char *theme = occ_theme(&oc);
        pref[0] = 0;
        if (!(oc.flags & OCC_F_VOICE_PINNED)) season_pack(pref, sizeof(pref));
        dir[0] = 0;
        if (!media_set_dir_pref(pref, (theme && theme[0]) ? theme : "trip",
                                dir, sizeof(dir))) continue;

        snprintf(s_setdir, sizeof(s_setdir), "%s", dir);
        day_rules_sync();
        uint32_t rule = special_rule_here(d, (int)oc.span_days);
        if (!rule) continue;

        int32_t span = (int32_t)(today + d);
        if (special_is_heard(i, span, rule)) { state[i] = 2; heard++; }
        else                                 { state[i] = 1; owed++;  }
    }
    free(snap);

    // Put the table back where the tap path expects it. s_script_dir is cleared
    // rather than restored: the table now holds somebody else's set, and the
    // next sync has to notice that even when the active set never changed.
    snprintf(s_setdir, sizeof(s_setdir), "%s", dir_was);
    s_script_dir[0] = '\0';
    day_rules_clear();

    memcpy(s_spark, state, sizeof(s_spark));
    s_spark_day   = today;
    s_spark_dirty = false;

    // The sparkle is one of the pending reasons, so a device asking for help
    // and holding a special looks like one device with news rather than two.
    if (owed) pending_set(PENDING_MILESTONE);
    else      pending_clear(PENDING_MILESTONE);
    ESP_LOGI(TAG, "specials: %d owed, %d already heard (stack %u free)", owed, heard,
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

// Called from the main loop. Cheap on every frame and a real sweep only when
// the day turns over or something says it changed - a pack sync, an occasion
// edited, a special heard.
void countdown_sparkle_tick(void)
{
    // Called on every idle frame, which is forty times a second. The day does
    // not turn over that often, so the clock is only read every few seconds -
    // and the moment something says it changed, at once.
    static int64_t next_us = 0, resweep_us = 0;
    int64_t us = esp_timer_get_time();
    if (!s_spark_dirty && us < next_us) return;
    next_us = us + 5 * 1000 * 1000;

    // Ten minutes, whatever anybody remembered to say. The flag above catches
    // the changes this code knows about - a pack synced, a date moved, a
    // special heard - and this catches the ones it does not, at the cost of a
    // few script reads on an idle device and no flash writes at all. A ring
    // sparkling for something that stopped being true is the failure worth
    // spending that on.
    if (us >= resweep_us) { s_spark_dirty = true; resweep_us = us + 600LL * 1000 * 1000; }

    struct tm now;
    if (!ntp_localtime(&now)) {
        // No clock, no dates, nothing to be owed. Clearing rather than holding
        // the last answer: a device that has lost the date is in no position to
        // claim today is special.
        if (s_spark_day != LONG_MIN) {
            memset(s_spark, 0, sizeof(s_spark));
            s_spark_day = LONG_MIN;
            pending_clear(PENDING_MILESTONE);
        }
        return;
    }
    long today = occ_days_from_civil(now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
    if (!s_spark_dirty && today == s_spark_day) return;
    sparkle_sweep(today);
}

// --- the tap ---------------------------------------------------------------
// ARMED here, SPENT after the clips play. A tap whose audio could not start
// leaves the special owed, which is the same rule quiet hours follows: if
// nobody heard it, nobody heard it.
static struct { int slot; int32_t span; uint32_t rule; } s_armed;

static void special_arm(int slot, int32_t span, uint32_t rule)
{
    s_armed.slot = slot; s_armed.span = span; s_armed.rule = rule;
}

void countdown_special_heard(void)
{
    if (!s_armed.rule) return;
    special_mark_heard(s_armed.slot, s_armed.span, s_armed.rule);
    s_armed.rule = 0;
    s_spark_dirty = true;         // the ring stops at the next tick
}

bool countdown_special_armed(void) { return s_armed.rule != 0; }

// ---------------------------------------------------------------------------
// The sparkle decision, asserted against in-memory script.json documents - the
// same trick countdown_show_selftest() uses, and for the same reason: a real
// one lives under an installed set, and what is worth pinning here is not
// whether this device has a pack but which rule the arithmetic picks.
//
// The cases that matter are the ones where a flagged rule does NOT mean a
// special: a narrower plain rule owning the day, and a flagged rule whose
// clips are not installed. Both are silent failures in the direction of a ring
// sparkling for something nobody can ever spend.
// ---------------------------------------------------------------------------
void countdown_sparkle_selftest(int *pass, int *total)
{
    #define CHK(label, cond) do { (*total)++; bool _ok = (cond); \
        printf("  spark  %-32s -> %s\n", (label), _ok ? "ok" : "FAIL"); \
        if (_ok) (*pass)++; } while (0)
    #define SKIP(label) do { \
        printf("  spark  %-32s -> SKIP (no pack installed)\n", (label)); } while (0)
    #define PARSE(json, tag) do { \
        day_rules_clear(); day_rules_parse((json), (tag)); \
        snprintf(s_script_dir, sizeof(s_script_dir), "%s", s_setdir); \
    } while (0)

    // Every case below needs ONE clip that really resolves, or "can it be
    // spoken" is false for reasons that have nothing to do with the test.
    // `today` is in every set this device could be running; a device with no
    // pack at all skips rather than failing, the way the migration test does.
    const bool have_today = have("today");

    if (!have_today) {
        SKIP("a flagged rule is owed");
        SKIP("a plain rule is not");
        SKIP("a narrower plain rule wins");
        SKIP("during and after are their own");
    } else {
        PARSE("{\"v\":1,\"sparkle\":{\"days\":[\"3\"]},"
              "\"days\":{\"3\":[\"today\"],\"5\":[\"today\"]}}", "test:flagged");
        uint32_t r3 = special_rule_here(3, 0);
        CHK("a flagged rule is owed",  r3 != 0);
        CHK("a plain rule is not",     special_rule_here(5, 0) == 0);
        CHK("a day nobody claims",     special_rule_here(9, 0) == 0);

        // THE case. "1-12" is flagged, "7" is not, and day seven belongs to
        // "7" - so nothing special is owed on it. A sparkle here would be one
        // no tap could ever spend, because the flagged rule never speaks.
        PARSE("{\"v\":1,\"sparkle\":{\"days\":[\"1-12\"]},"
              "\"days\":{\"1-12\":[\"today\"],\"7\":[\"today\"]}}", "test:narrower");
        CHK("a narrower plain rule wins",  special_rule_here(7, 0) == 0);
        CHK("the range still owns day 4",  special_rule_here(4, 0) != 0);

        // Each section counts from its own zero, and a day belongs to exactly
        // one of them - which is what makes one marker per occasion enough.
        PARSE("{\"v\":1,\"sparkle\":{\"during\":[\"2\"],\"after\":[\"1\"]},"
              "\"during\":{\"2\":[\"today\"]},\"after\":{\"1\":[\"today\"]},"
              "\"days\":{\"0\":[\"today\"]}}", "test:sections");
        CHK("during day two is owed",   special_rule_here(-2, 5) != 0);
        CHK("after day one is owed",    special_rule_here(-6, 5) != 0);
        CHK("day zero is not during",   special_rule_here(0, 5) == 0);

        // A republished rule is a different special. Same clips, same day, a
        // key one character apart: the id has to change or next year's line
        // would read as already heard.
        PARSE("{\"v\":1,\"sparkle\":{\"days\":[\"3\"]},\"days\":{\"3\":[\"today\"]}}",
              "test:id-a");
        uint32_t a = special_rule_here(3, 0);
        PARSE("{\"v\":1,\"sparkle\":{\"days\":[\"3-4\"]},\"days\":{\"3-4\":[\"today\"]}}",
              "test:id-b");
        uint32_t b = special_rule_here(3, 0);
        CHK("a different key is a different id", a && b && a != b);
    }

    // Rule 10, and it does not need a pack: nothing anywhere answers to this
    // id, so the rule cannot be spoken and today is not special.
    PARSE("{\"v\":1,\"sparkle\":{\"days\":[\"3\"]},"
          "\"days\":{\"3\":[\"day/there-is-no-such-clip\"]}}", "test:unplayable");
    CHK("a rule with no clips is not special", special_rule_here(3, 0) == 0);

    // A sparkle key that names no rule flags nothing - the build refuses one,
    // and a hand-edited script.json on a device must not invent a special.
    PARSE("{\"v\":1,\"sparkle\":{\"days\":[\"9\"]},\"days\":{\"3\":[\"today\"]}}",
          "test:orphan-key");
    CHK("a key naming no rule flags none", special_rule_here(3, 0) == 0);

    // A set with no sparkle map at all is every set shipped so far.
    PARSE("{\"v\":1,\"days\":{\"3\":[\"today\"]}}", "test:no-map");
    CHK("no sparkle map, no specials", special_rule_here(3, 0) == 0);

    // Put the live set back, exactly as the show selftest does.
    s_script_dir[0] = '\0';
    day_rules_clear();

    #undef PARSE
    #undef SKIP
    #undef CHK
}

// --- the same decision, asked rather than taken -----------------------------
// countdown_due() below with every write removed and the roll replaced by the
// chance - see countdown.h. The contest is copied rather than shared because
// threading a "dry" flag through the tap path would put a branch before every
// write in the one function that must never skip one by mistake. If the two
// drift, this is the copy that is wrong.
//
// What it still touches, and puts back: the active set and its directory
// (needed to assemble the sentence in the winner's voice) and the people the
// grammar reads. A tap landing in that window would hear the preview's voice -
// acceptable on a bench, and the reason this is not called from anything on a
// timer. The show
// source/animation/colour are restored too, so `countdown why` keeps describing
// the last real tap. Variant choice inside countdown_build() is random, so the
// sentence is one of the phrasings a tap could produce, not a prediction of
// which.
// --- who receives this tap's first-of-day nudge -----------------------------
// ONCE PER TAP, to the nearest occasion this card may speak for, or -1.
// Ben, 20 September 2026.
//
// CD_FIRST_TODAY used to be added to EVERY in-window occasion, because `first`
// is per band per occasion and on the first tap of a day every one of them is
// unheard. Each therefore took +25 on top of its base, and since every
// occasion rolls independently and the tap speaks if ANY of them hits, the
// result multiplied with the size of the household: one more person is one
// more always-in-window birthday is another independent roll.
//
// Modelled over 2026 against the bench calendars: the first tap of EVERY day
// of the year came out above 80%, mean 92%. CD_FAR_WINDOW had lowered the base
// for a distant occasion to 5 and never touched the bonus sitting on top of
// it, so the 19 September taper fixed the later taps and left the first tap of
// the day where it was. Per tap, the same sweep gives a mean of 70% and days
// over 80% fall from 365 to 151 - the morning moment survives and the year has
// a shape again.
//
// NEAREST, not highest chance, and that is not a preference. The bonus is an
// INPUT to the chance, so awarding it to the highest chance would be circular.
// Distance does not depend on it, does not move within a tap, and is already
// what occ_active() means by the occasion this device is currently about.
//
// The filters are the contest's, deliberately - including OWNERS_ONLY, so a
// guest's tap nudges an occasion their card can actually speak for rather than
// spending the day's nudge on one it will never be offered.
//
// `first` itself does NOT move and must not: the same flag gates forced_i,
// which is what makes days 30, 7, 1 and 0 certain exactly once per band per
// day. Only the bonus is awarded here; the caller still asks `first`, so a
// nudge is spent only on an occasion this band has not heard today. Passing it
// down to the next unheard occasion instead would put the household scaling
// straight back, one tap later.
static int bonus_slot_for(const occ_snap_t *snap, uint8_t ckind, const char *cid, const char *tapper)
{
    int best = -1, best_rank = INT_MAX;

    for (int i = 0; i < OCC_SLOT_MAX; i++) {
        if (!snap[i].live) continue;
        const occasion_t *op = &snap[i].o;
        if (!(op->flags & OCC_F_ENABLED)) continue;
        if (op->flags & OCC_F_USER_OFF)   continue;
        if (!snap[i].in_window) continue;
        if (ckind == CARD_EVENT && cid && cid[0] && strcmp(op->id, cid) != 0) continue;
        if ((op->flags & OCC_F_OWNERS_ONLY) && !occ_is_owner(op, tapper)) continue;

        int d = snap[i].days;
        if (d == INT_MIN) continue;

        // Absolute distance, the same rank the contest and occ_active() use: a
        // date two days past is nearer than one ten days ahead.
        int rank = (d < 0) ? -d : d;
        if (rank < best_rank) { best_rank = rank; best = i; }
    }
    return best;
}

void countdown_due_preview(const uint8_t *uid, uint8_t uid_len, cd_due_preview_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->winner = -1;

    struct tm now;
    if (!ntp_localtime(&now)) { out->reason = "the clock is not set"; return; }
    long today = occ_days_from_civil(now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);

    char key[UID_HEX_MAX];
    band_key(uid, uid_len, key);

    // Read-only. A band with no record, or no namespace yet, gets the same
    // defaults rec_load() would give it.
    cd_rec_t rec;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        rec_load(h, key, &rec);
        nvs_close(h);
    } else {
        memset(&rec, 0, sizeof(rec));
        rec.idx  = -1;
        rec.mode = CD_DAILY;
    }

    int mode = rec.mode;
    if (mode == CD_OFF) { out->reason = "the countdown is Off for this band"; return; }

    int nearest = occ_active();
    if (nearest < 0) { out->reason = "no occasion is inside its window today"; return; }

    uint8_t ckind = CARD_INFER;
    char    cid[CARD_ID_LEN] = "";
    char    tapper[PERSON_ID_LEN] = "";
    if (uid && uid_len >= 4) {
        store_lookup(uid, uid_len, &ckind, cid, sizeof(cid), NULL);
        store_get_person(uid, uid_len, tapper, sizeof(tapper));
    }
    bool theme_card = (ckind == CARD_THEME && cid[0]);

    // From the same helper the tap uses, so the preview cannot drift from what
    // a card would actually do - the reason `countdown script` reads the
    // winner from here rather than working it out again.
    // The whole calendar in one pass (occ_snapshot). Asking per slot re-read
    // it for every question, which is what made a tap take ~3 s (9 Dec 2026).
    occ_snap_t *snap = calloc(OCC_SLOT_MAX, sizeof(*snap));
    if (!snap) { out->reason = "out of memory"; return; }
    occ_snapshot(snap);
    int bonus_slot = bonus_slot_for(snap, ckind, cid, tapper);

    // Pressures belong to the day they built up on. Asking about another day -
    // which is what a dev date is for - sees them as the midnight reset would.
    bool same_day = (today == s_pressure_day);

    int  win = -1, win_chance = -1, win_rank = INT_MAX;
    bool win_forced = false;

    for (int i = 0; i < OCC_SLOT_MAX && out->n < CD_DUE_ROWS; i++) {
        if (!snap[i].live) continue;
        const occasion_t oc = snap[i].o;
        if (!(oc.flags & OCC_F_ENABLED)) continue;
        if (oc.flags & OCC_F_USER_OFF)   continue;
        if (!snap[i].in_window) continue;
        if (ckind == CARD_EVENT && cid[0] && strcmp(oc.id, cid) != 0) continue;

        int d = snap[i].days;
        if (d == INT_MIN) continue;

        cd_due_row_t *r = &out->row[out->n];
        r->slot = i;
        r->days = d;
        r->span = (int)oc.span_days;
        snprintf(r->id, sizeof(r->id), "%s", oc.id);
        snprintf(r->label, sizeof(r->label), "%s", oc.label[0] ? oc.label : oc.id);

        // The voice, resolved exactly as the tap resolves it: a theme card pins
        // it before the contest, otherwise the winner's theme with the season
        // allowed unless the occasion is pinned. Empty means "trip", as in
        // set_audio_set_ex().
        const char *theme = theme_card ? cid : occ_theme(&oc);
        snprintf(r->theme, sizeof(r->theme), "%.*s", (int)sizeof(r->theme) - 1, (theme && theme[0]) ? theme : "trip");
        char pref[MEDIA_VOICE_ORDER_LEN] = "";
        if (theme_card || !(oc.flags & OCC_F_VOICE_PINNED)) season_pack(pref, sizeof(pref));
        if (media_set_dir_pref(pref, r->theme, r->dir, sizeof(r->dir))) {
            int num = media_dir_pack_num(r->dir);
            if (num > 0) media_pack_slug(num, r->pack, sizeof(r->pack));
        }

        if ((oc.flags & OCC_F_OWNERS_ONLY) && !occ_is_owner(&oc, tapper)) {
            r->not_theirs = true;
            out->n++;
            continue;
        }

        bool first  = (rec_day(&rec, i) != (int32_t)today);
        bool forced = (rec.day == CD_FORCE && i == nearest)
                   || (first && (cd_forced(d, (int)oc.lead_days) || mode == CD_ALWAYS));
        int p = cd_chance(cd_base(d),
                          ((first && i == bonus_slot) ? CD_FIRST_TODAY : 0)
                          + (mode == CD_ALWAYS ? CD_ALWAYS_BOOST : 0),
                          same_day ? (int)s_cd_pressure[i] : 0, d);

        r->forced = forced;
        r->chance = forced ? 100 : p;

        // The tap's own ranking, assuming the roll hits.
        int rank = (d < 0) ? -d : d;
        bool better = (win < 0)
                   || (forced && !win_forced)
                   || (forced == win_forced && p > win_chance)
                   || (forced == win_forced && p == win_chance && rank < win_rank);
        if (better) { win = out->n; win_chance = p; win_rank = rank; win_forced = forced; }
        out->n++;
    }
    free(snap);
    snap = NULL;

    if (win < 0) {
        out->reason = out->n ? "every occasion in its window is owners-only, and this is not an owner's card"
                             : "no occasion is inside its window today";
        return;
    }
    out->winner = win;
    const cd_due_row_t *w = &out->row[win];
    out->tier = countdown_tier_name(w->days, w->span);

    // Assemble the sentence in the winner's voice, then put back what the tap
    // path owns.
    char set_was[THEME_ID_LEN], tap_was[PERSON_ID_LEN], own_was[OCC_OWNERS_LEN], grp_was[PERSON_ID_LEN];
    snprintf(set_was, sizeof(set_was), "%s", s_set);
    snprintf(tap_was, sizeof(tap_was), "%s", s_tapper);
    snprintf(own_was, sizeof(own_was), "%s", s_owners);
    snprintf(grp_was, sizeof(grp_was), "%s", s_group);
    show_src_t src_was  = s_show_src;
    anim_id_t  anim_was = s_show_anim;
    uint32_t   rgb_was  = s_show_rgb;

    occasion_t won = {0};
    occ_effective_get(w->slot, &won);

    // The winner's voice is set DIRECTLY, not through set_audio_set_ex(). That
    // also rebuilds the cue table (sounds_init), a filesystem scan that
    // overflowed the web server's stack - and did it twice, switching and
    // restoring. The cue table plays no part in building a sentence, and the
    // row already holds the directory, resolved by the same rule the tap uses.
    char dir_was[MEDIA_DIR_MAX];
    snprintf(dir_was, sizeof(dir_was), "%s", s_setdir);
    snprintf(s_set, sizeof(s_set), "%s", w->theme);
    snprintf(s_setdir, sizeof(s_setdir), "%s", w->dir);
    countdown_set_people(tapper, won.owners[0] ? won.owners : won.owner, won.group);

    int n = countdown_build(w->days, w->span, out->paths, CD_MAX_CLIPS, NULL, NULL);
    out->clips = (n > 0) ? n : 0;
    if (n <= 0) out->reason = "the winning voice is missing clips for this day - the cue plays alone";

    // Through the setters, so derived state (s_owner, the cue table) follows.
    // set_audio_set_ex() compares the resolved directory and does nothing when
    // it already matches, so the common case costs no rescan.
    countdown_set_people(tap_was, own_was, grp_was);
    snprintf(s_set, sizeof(s_set), "%s", set_was);
    snprintf(s_setdir, sizeof(s_setdir), "%s", dir_was);
    s_show_src  = src_was;
    s_show_anim = anim_was;
    s_show_rgb  = rgb_was;
}

// --- the per-tap decision ---------------------------------------------------
int countdown_due(const uint8_t *uid, uint8_t uid_len,
                  char paths[][CD_PATH_MAX], int max, uint8_t *anim_out, uint32_t *rgb_out)
{
    char key[UID_HEX_MAX];
    band_key(uid, uid_len, key);

    // Nothing is owed from the LAST tap. An arm that was never spent - the tap
    // built a phrase and something else interrupted it before the clips played
    // - must not be spent by this one, which may be a different card on a
    // different occasion.
    s_armed.rule = 0;

    // Consecutive taps of the same band (RAM only - a reboot forgetting this is
    // fine, and arguably kinder). Tapping a different band resets the streak.
    // A different band wipes the cheeky pressure - the joke is about THIS card,
    // and a new one in your hand means its premise is gone. The countdown's
    // pressure deliberately survives; see its declaration.
    static char s_last_key[UID_HEX_MAX] = { 0 };
    if (strcmp(key, s_last_key) != 0) {
        strncpy(s_last_key, key, sizeof(s_last_key) - 1);
        s_cheeky_pressure = 0;
    }

    // Which occasion speaks is DERIVED from the calendar, every tap. Nothing
    // stores "it's Christmas now", so nothing can be wrong about it in March.
    // occ_active() is no longer the gate - every in-window occasion gets to
    // make its case below, and this is only the tiebreak when two of them do
    // equally well.
    int nearest = occ_active();
    if (nearest < 0) return 0;                     // nothing planned, or nothing
                                                   // inside its window today

    // Only for `today`, the day number every mark is compared against. Each
    // occasion's own distance is read inside the loop below.
    long today; int ignored;
    if (!date_math(nearest, &today, &ignored)) return 0;   // clock not set -> skip

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return 0;
    cd_rec_t rec;
    rec_load(h, key, &rec);                      // defaults if absent or short

    int mode = rec.mode;                         // rec_load already validated it

    // "Again today" on the web page sets this. It means play it on the next tap,
    // full stop - so it skips the once-a-day mark, the taper, and even an Off
    // mode. Clearing only the day mark wasn't enough: months from the trip the
    // taper speaks just occasionally, so the button let the tap past one gate
    // and the next one stopped it, and from the page it looked like the button
    // did nothing.
    // "Again today" is deliberately checked on the TRIP's mark whichever
    // occasion is speaking: the button means "say something on the next tap",
    // and making the owner guess which occasion the device considers current
    // would defeat the point of the occasion being derived in the first place.
    // Midnight clears the accumulated pressure, so a night's worth of "didn't
    // play" doesn't make the first tap of the morning a certainty. All slots
    // at once: the day turning over is not an occasion-specific event.
    if (today != s_pressure_day) {
        s_pressure_day = today;
        memset(s_cd_pressure, 0, sizeof(s_cd_pressure));
    }

    // --- every in-window occasion makes its case ----------------------------
    // Each one carries its own pressure and its own distance, and the best
    // result speaks. This replaces "occ_active() picks, then that one rolls",
    // where an occasion that lost the pick contributed nothing and learned
    // nothing - so a nearer Halloween didn't just win, it stopped the trip
    // from ever building a case at all.
    //
    // Only ONE thing is ever returned (decision 1.4). This is about which one,
    // and about the losers being told they lost.
    memset(&s_why, 0, sizeof(s_why));
    s_why.winner = -1;
    s_why.off    = (mode == CD_OFF);

    int  win = -1, win_chance = -1, win_days = 0, win_rank = INT_MAX;
    // Every occasion that made its case this tap, by slot - what pressure is
    // paid from. Not the why-rows: those are capped for display.
    uint64_t pressure_mask = 0;
    int8_t   step_of[OCC_SLOT_MAX];     // what each one gains if it loses: cd_step(d)
    bool win_forced = false;

    // What this card is FOR, read at tap time rather than at enrollment -
    // same reason as the person below: a card can be re-pointed long after
    // it was enrolled, and the tap is the only moment that needs the answer.
    //
    //   CARD_EVENT  this card counts down ONE occasion, and the contest is
    //               narrowed to it. "The trip card" says the trip even when
    //               Christmas is nearer.
    //   CARD_THEME  this card pins the VOICE, not the date - whatever is
    //               nearest, spoken by the theme the card names.
    uint8_t ckind = CARD_INFER;
    char    cid[CARD_ID_LEN] = "";
    if (uid && uid_len >= 4) store_lookup(uid, uid_len, &ckind, cid, sizeof(cid), NULL);

    // WHO is holding it, needed BEFORE the contest and not only after it.
    //
    // It was read further down, once a winner existed, because until now the
    // only thing it decided was grammatical person - "your anniversary" versus
    // "Joe's". OCC_F_OWNERS_ONLY makes it decide whether an occasion is in the
    // running at all, which is a question the contest has to be able to ask.
    //
    // Empty is a real answer and the common one: a card that names nobody is a
    // perfectly good card. It just cannot speak for an owners-only occasion,
    // which is exactly what the flag says.
    char tapper[PERSON_ID_LEN] = "";
    if (uid && uid_len >= 4) store_get_person(uid, uid_len, tapper, sizeof(tapper));

    // A theme card's voice is applied HERE, before the contest, and not after
    // it - because the countdown is not the only thing that speaks. The
    // cheeky one-liner returns from a branch further down that never reaches
    // the winner, so setting the voice there left a birthday card making its
    // aside in the trip's voice: right for three taps, wrong on the fourth,
    // and nothing on screen to say why.
    if (ckind == CARD_THEME && cid[0]) countdown_set_audio_set(cid);

    // This tap's first-of-day nudge, resolved once before the contest rather
    // than per candidate inside it. See bonus_slot_for().
    // The whole calendar in one pass (occ_snapshot), freed right after the
    // contest. The loops below asked occ_effective_get(), occ_in_window() and
    // occ_days_remaining() per slot, and each of those re-reads the calendar
    // (the shadow rule scans all 64 slots): about 9,000 NVS reads a tap on a
    // full calendar and ~2.6 s on the bench's ten occasions (Ben, 9 Dec 2026:
    // "when I tap, it takes 3 seconds for the device to respond").
    occ_snap_t *snap = calloc(OCC_SLOT_MAX, sizeof(*snap));
    if (!snap) { nvs_close(h); return 0; }
    occ_snapshot(snap);
    int bonus_slot = bonus_slot_for(snap, ckind, cid, tapper);

    // The FULL slot space, through occ_effective_get(), which is what makes a
    // generated birthday - and eventually a subscribed calendar - able to speak
    // at all. It ran to OCC_MAX and called occ_get(), so the subscription
    // range was written and read and listed and never once considered on a tap.
    //
    // Safe because `cd_rec_t.day_n` was already sized for OCC_SLOT_MAX, and
    // effective_get applies the shadow rule - so a household that typed in a
    // birthday AND has one generated hears one countdown, not two.
    for (int i = 0; i < OCC_SLOT_MAX && mode != CD_OFF; i++) {
        if (!snap[i].live) continue;
        const occasion_t oc = snap[i].o;
        if (!(oc.flags & OCC_F_ENABLED)) continue;
        if (oc.flags & OCC_F_USER_OFF)   continue;
        if (!snap[i].in_window) continue;
        // A bound card sits out every occasion but its own. Note it skips
        // BEFORE the why-row is recorded, so `countdown why` shows the one
        // occasion this card can speak rather than a field of losers it was
        // never in the running for.
        if (ckind == CARD_EVENT && cid[0] && strcmp(oc.id, cid) != 0) continue;

        int d = snap[i].days;
        if (d == INT_MIN) continue;

        why_row_t *w = (s_why.n < WHY_ROWS) ? &s_why.row[s_why.n++] : NULL;
        if (!w) s_why.more++;

        // "Only their own cards." SKIPS the occasion rather than silencing the
        // tap, which is the whole of the decision and easy to get backwards: an
        // owners-only anniversary that merely went quiet would take the birthday
        // three weeks out down with it, because nothing else would get to make
        // its case. Dropping out of the contest lets the next occasion win, so
        // a guest's card still counts down the trip.
        //
        // occ_is_owner() is false for an empty person, so a card that names
        // nobody is excluded too - the header's "a card belonging to nobody, or
        // to somebody who is not an owner, skips the record entirely".
        //
        // The row is recorded first, then marked: `countdown why` has to be able
        // to answer "why is the anniversary silent on MY card", and that
        // question only exists because of this flag.
        if ((oc.flags & OCC_F_OWNERS_ONLY) && !occ_is_owner(&oc, tapper)) {
            if (w) {
                w->slot = i; w->days = d; w->in_window = true; w->not_theirs = true;
            }
            continue;
        }

        // Per band, per occasion, and persisted - so one person hearing the
        // trip at breakfast doesn't spend somebody else's first-tap nudge.
        bool first = (rec_day(&rec, i) != (int32_t)today);

        // Forced means CERTAIN, and it is spent on the first tap of the day -
        // not held open all day. cd_forced() is a property of the DATE, so
        // without `first` every tap on day 7 played the countdown, from every
        // card, until somebody stopped tapping. Each person reliably gets the
        // moment once; the ordinary roll will play it again a few taps later.
        //
        // "Again today" from the page applies to the NEAREST occasion: the
        // button means "say something on the next tap", and making the owner
        // guess which occasion the device considers current would defeat the
        // point of deriving it in the first place.
        bool forced_i = (rec.day == CD_FORCE && i == nearest)
                     || (first && (cd_forced(d, (int)oc.lead_days) || mode == CD_ALWAYS));

        int base  = cd_base(d);
        // The nudge is ONE PER TAP, to the nearest occasion this card may speak
        // for (bonus_slot_for). `first` still gates it, so it is only ever
        // spent on something this band has not heard today - and `first`
        // itself is untouched, because forced_i above depends on it.
        int bonus = ((first && i == bonus_slot) ? CD_FIRST_TODAY : 0)
                  + (mode == CD_ALWAYS ? CD_ALWAYS_BOOST : 0);
        int p     = cd_chance(base, bonus, (int)s_cd_pressure[i], d);

        int  roll = (int)(esp_random() % 100);
        bool hit  = forced_i || (roll < p);
        pressure_mask |= (1ULL << i);
        step_of[i] = (int8_t)cd_step(d);

        if (w) {
            w->slot = i; w->days = d; w->base = base; w->bonus = bonus;
            w->pressure = (int)s_cd_pressure[i];
            w->chance = forced_i ? 100 : p;
            w->roll = roll; w->forced = forced_i; w->hit = hit;
            w->in_window = true;
        }

        if (!hit) continue;

        // Among the occasions that hit, the strongest case wins; ties go to the
        // nearest date, which is occ_active()'s old job reduced to a tiebreak.
        // Forced beats unforced outright - a milestone gets one chance to land
        // and must not lose it to a high roll somewhere else.
        int rank = (d < 0) ? -d : d;
        bool better = (win < 0)
                   || (forced_i && !win_forced)
                   || (forced_i == win_forced && p > win_chance)
                   || (forced_i == win_forced && p == win_chance && rank < win_rank);
        if (better) {
            win = i; win_chance = p; win_days = d; win_rank = rank; win_forced = forced_i;
        }
    }

    free(snap);
    snap = NULL;

    bool play_cd = (win >= 0);
    s_why.winner = win;

    // Everything that didn't speak gets likelier next time - including the
    // occasions that hit but were beaten, since from their point of view the
    // outcome is the same silence.
    //
    // EXCEPT an occasion this card was never allowed to speak. It did not lose;
    // it was not asked. Paying it pressure would mean every guest's tap loading
    // the spring for the owner - on a device where one person has a card and
    // nobody else does, an owners-only anniversary would reach the cap between
    // taps and then fire on every single one of the owner's, which is "always"
    // wearing the costume of "occasionally".
    for (int i = 0; i < OCC_SLOT_MAX; i++)
        if (((pressure_mask >> i) & 1u) && i != win)
            s_cd_pressure[i] += step_of[i];

    int occ = win;
    int days_win = win_days;
    bool forced = win_forced;

    if (!play_cd) {
        // Pressure was already handed out above, to every occasion that lost.
        // Now give cheeky its turn: it is second in priority precisely because
        // the countdown is the thing somebody is usually after.
        int pc = (int)s_cheeky_pressure;
        if (pc > CHEEKY_CAP) pc = CHEEKY_CAP;
        if (pc > 0 && (int)(esp_random() % 100) < pc) {
            int n = 0;
            if (put_random_slot(paths, &n, max, "cheeky", SLOT_CHEEKY)) {
                // A pulse that follows the voice, not a choreographed show -
                // these are one-liners, and a full celebration oversells them.
                // No show rule applies to a joke: the colour is the routine's
                // own amber, same as any other undecorated PULSE.
                if (anim_out) *anim_out = ANIM_PULSE;
                if (rgb_out)  *rgb_out  = 0;
                ESP_LOGI(TAG, "band %s: cheeky at %d%% - %s", key, pc, paths[0]);
                s_cheeky_pressure = 0;
                nvs_close(h);
                return n;
            }
        }
        s_cheeky_pressure += CHEEKY_STEP;
        nvs_close(h);
        return 0;                     // the cue plays alone - a fine outcome
    }

    // Seed the "don't repeat" slots from this band's own record, so the phrase
    // built below avoids whatever it used last time. Per band, not global: two
    // bands should not steer each other's variety.
    seen_load(rec.idx);

    // The winning occasion names its own audio set, which is what makes it
    // sound like itself - and it is set HERE, after the contest, because
    // switching sets rescans the filesystem. Doing it per candidate would cost
    // a scan for every occasion in window, on the tap path.
    // Zeroed, because occ_get() can fail and `span_win` is read either way. An
    // uninitialised span is a stack value reinterpreted as "this occasion lasts
    // N days", which would be a different wrong answer on every boot.
    occasion_t won = {0};
    char person[PERSON_ID_LEN] = "";
    if (occ_effective_get(occ, &won)) {
        // The occasion names its own voice - unless the CARD already pinned
        // one above, in which case that stands. Same date, same words,
        // different character saying them, chosen by which card was tapped.
        //
        // OCC_F_VOICE_PINNED is read HERE and nowhere else. Clear - which every
        // record written before the flag existed reads back as - lets the
        // seasonal rule promote its pack; set suppresses it, so the walk starts
        // from the household's voice order and a birthday inside a spooky
        // October keeps the voice it has the rest of the year.
        if (!(ckind == CARD_THEME && cid[0]))
            set_audio_set_ex(occ_theme(&won), !(won.flags & OCC_F_VOICE_PINNED));

        // Who is holding this card, and whose occasion won. Both may be empty,
        // and empty is exactly the behaviour this device had before names
        // existed - so a household that configures nobody notices nothing.
        //
        // `tapper` was read above, before the contest, because OCC_F_OWNERS_ONLY
        // needs it to decide who is even in the running. Reused rather than read
        // again: two reads of the same NVS key in one tap could in principle
        // disagree, and the one the contest was decided on is the one the
        // grammar has to agree with.
        snprintf(person, sizeof(person), "%s", tapper);
        countdown_set_people(person,
                             won.owners[0] ? won.owners : won.owner,
                             won.group);
    } else {
        countdown_set_people("", "", "");
    }

    // The winning occasion's span, so a tap during it does not get counted
    // up at. Read from `won`, which is the record that actually won - not
    // from the nearest, which may be a different occasion entirely.
    int span_win = (int)won.span_days;
    int n = countdown_build(days_win, span_win, paths, max, anim_out, rgb_out);
    if (n <= 0) { nvs_close(h); return 0; }         // bank missing pieces

    // Was this a special? Asked of the rule that actually SPOKE, not of the one
    // that owns today: a rule can win its section and still hand the day back
    // ({ordinary} drawn, or nothing of it installed), and what the household
    // heard in that case is the ordinary line. s_rule_fired is set by
    // day_rule_emit() a few frames ago, against this winner's own set.
    //
    // ARMED, not spent. main.c writes the marker once the clips have played.
    if (s_rule_fired >= 0 && s_rule[s_rule_fired].spark)
        special_arm(occ, (int32_t)(today + days_win), rule_id_of(&s_rule[s_rule_fired]));

    if (forced) rec.day = 0;     // consume the force, or every tap from here on
                                 // is forced and the daily gate never returns
    rec_set_day(&rec, occ, (int32_t)today);
    rec.idx = seen_store();      // rides along on a write that was happening anyway
    s_cd_pressure[occ] = 0;      // it fired: back to base, and climb again from
                                 // there. Only this occasion's - the others are
                                 // still waiting their turn.
    nvs_set_blob(h, key, &rec, sizeof(rec));
    nvs_commit(h);
    nvs_close(h);

    ESP_LOGI(TAG, "band %s: occ %d, %d day(s) -> %d clip(s), first %s (stack %u free)",
             key, occ, days_win, n, paths[0], (unsigned)uxTaskGetStackHighWaterMark(NULL));
    return n;
}
