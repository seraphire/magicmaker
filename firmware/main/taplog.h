// ---------------------------------------------------------------------------
// taplog.h - every tap, kept on the device and nowhere else.
//
// The counterpart to telemetry.c, and the two are deliberately different
// SHAPES rather than the same data at two resolutions:
//
//   telemetry  aggregate, leaves the device, Catalogue ids and counts only
//   taplog     per tap, NEVER leaves, and names the card and the person
//
// That split is the whole design. The question "is it still being used" is
// answered by counts, which carry nothing personal - so it can be sent. The
// question "what happened on Tuesday" needs the card and the name, which is
// Household data by §1 of docs/data-model-v2.md - so it stays where it was
// made, readable by the household on their own device.
//
// It is not in the export either, and that is not an oversight: an export is a
// settings backup that travels by email and lives in a downloads folder, and a
// month of somebody's family taps has no business riding along with it.
// ---------------------------------------------------------------------------
#pragma once
#include "config.h"      // UID_LEN_MAX, PERSON_ID_LEN, THEME_ID_LEN
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

// About three days of a busy household. Sized for what somebody would actually
// scroll back through, not for retention - this is "what did it just do", not a
// dataset.
#define TAPLOG_MAX 128

typedef struct {
    int32_t  day;                    // days since the epoch; 0 = clock unset
    uint16_t minute;                 // minute of the local day, 0-1439
    uint8_t  uid[UID_LEN_MAX];
    uint8_t  uid_len;                // 0 = the button, which is a real tap
    char     person[PERSON_ID_LEN];  // "" = a card that names nobody
    char     theme[THEME_ID_LEN];    // what it would have spoken in
    uint8_t  spoke;                  // did the countdown actually say something
    uint8_t  _pad[3];
} taplog_rec_t;

void taplog_init(void);

// Record one tap. Written to my/taplog.bin at once - one record and the header,
// in place - so a reboot never loses a tap. Only the newest few are also kept
// in RAM; the file is the log.
void taplog_note(const uint8_t *uid, uint8_t len,
                 const char *person, const char *theme, bool spoke);

// Retry a tap write that failed, once the device has been quiet. Called from
// the idle loop.
void taplog_tick(void);
void taplog_flush(void);

// Newest first: index 0 is the most recent tap. Returns false past the end.
// Recent taps come from RAM; older ones are read from the file.
bool taplog_get(int i, taplog_rec_t *out);
int  taplog_count(void);

// Forget everything. The household's own log is theirs to erase, and a device
// changing hands should not carry the last owner's taps with it.
void taplog_clear(void);
