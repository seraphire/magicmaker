// ---------------------------------------------------------------------------
// ssidmatch.h - which network did they mean? A typed Wi-Fi name against the
// names the pre-join scan saw on air.
//
// Pure, dependency-free (no ESP-IDF) so it can be unit-tested off-target.
// ---------------------------------------------------------------------------
#pragma once

// typed   the name as a person entered it
// seen    the names the scan found (hidden networks show as "")
// n       how many
//
// Returns the on-air spelling to join: the exact name if it is on air, else
// the ONE on-air name that matches ignoring case and surrounding spaces.
// NULL when nothing matches, or when two on-air names fit equally well -
// then the caller joins what was typed, exactly as before.
const char *ssid_pick(const char *typed, const char *const *seen, int n);
