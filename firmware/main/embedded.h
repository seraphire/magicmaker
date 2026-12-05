// ---------------------------------------------------------------------------
// embedded.h - the few clips compiled into the firmware itself.
//
// The storage partition is never written by an OTA, so firmware can run on a
// tree that lacks its clips. These are the must-haves for a device to get
// itself back online and updated, plus the chime every tap can fall back on.
// Kept deliberately small (~140 KB); everything else falls back to the chime.
// ---------------------------------------------------------------------------
#pragma once
#include <stddef.h>
#include <stdint.h>

// Look up a built-in clip by the base name of `logical` ("/spiffs/sys/prompt/
// wifi-setup.wav" and "wifi-setup" both match wifi-setup). Returns its name and
// sets *data/*len, or NULL when it is not one of the built-in set.
const char *embedded_find(const char *logical, const uint8_t **data, size_t *len);

// The last-resort "I need help" prompt's logical path. Not on any flash tree;
// it resolves only through the built-in set.
#define EMBEDDED_NEED_HELP "/spiffs/sys/prompt/need-help.wav"
