// ---------------------------------------------------------------------------
// netdiag.h - the Wi-Fi failure report that survives a reboot.
//
// The problem this exists for: a device that cannot join is a device nobody can
// reach. No .local name, no LAN page, no console - the owner is holding a
// reader that will not talk to them, in a house on another coast. Every piece
// of evidence the driver produced went to a serial log that no one was
// attached to, and was gone by the time anyone could ask.
//
// The only route back in is setup mode: hold the button through power-on, join
// the reader's own access point, open its page. But that is a REBOOT - the RAM
// holding the diagnosis dies on the way. So the report is written to the data
// filesystem at the moment the join gives up, and read back in setup mode,
// where it is finally in front of somebody.
//
// Written as finished plain text, not as fields to be rendered later. It is
// going to leave this device as an email typed by a person who cannot be asked
// to run anything, and text is the only shape that survives that trip intact.
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>

// Build the report for the CURRENT boot from live state. Returns the length
// written (excluding the terminator).
int netdiag_render(char *out, size_t sz);

// Persist that report. Called once, where the boot join gives up - not on every
// retry: the background retry loop runs forever on an offline device, and a
// write per attempt would be a flash-wear bug wearing a diagnostics costume.
// Skips the write when the text is unchanged, so a device that fails the same
// way every morning writes once.
void netdiag_save(void);

// The saved report from a PREVIOUS boot, if there is one.
bool netdiag_load(char *out, size_t sz);

// What the page should show: this boot's report if a join was attempted, the
// saved one otherwise. Setup mode never attempts a join, which is exactly the
// case the file exists for. Always writes something printable.
int netdiag_report(char *out, size_t sz);

// True if there is anything to show at all - so the page can leave the whole
// section out rather than render an empty box on a device that has never
// failed.
bool netdiag_have(void);
