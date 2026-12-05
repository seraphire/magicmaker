// ---------------------------------------------------------------------------
// voicerule.h - is a voice season rule, or a voice order, one the device reads
// the way its author meant?
//
// The parsers that USE these (season_pack_at in countdown.c, rebuild_order in
// media.c) skip anything they cannot read, silently, by design: a device in
// somebody's house must never stop speaking over a typo. The price is that a
// typo is invisible - "10-01..10-31=haloween-caretaker" simply never promotes
// anything, and nobody is told. So a WRITE is checked here, strictly, before it
// is stored, and refused with the rule that failed. Pure C, no ESP-IDF, so the
// host tests walk every case.
//
//   season  "MM-DD..MM-DD=slug", ';' between rules, spaces allowed before a
//           rule. Months 1-12, days valid for the month (29 February is fine -
//           the rule recurs). A window may wrap the year (12-15..01-05). ""
//           means no seasonal rule.
//   order   pack slugs separated by ',', spaces around a slug allowed. ""
//           means no preference.
//   slug    a-z 0-9 and '-', 1..31 characters.
//
// Whether a slug names an INSTALLED pack is not this file's question: a rule
// may name a pack before it is installed, and the caller warns rather than
// refuses (voice_slugs lists them).
// ---------------------------------------------------------------------------
#pragma once
#include <stdbool.h>
#include <stddef.h>

#define VOICE_RULE_TEXT_MAX 128    // == VOICE_SEASON_LEN == MEDIA_VOICE_ORDER_LEN
#define VOICE_RULE_SLUG_MAX 32     // == MEDIA_SLUG_MAX

// True if `rules` is a valid season. Otherwise false, and `why` names the
// failing rule in words fit for an HTTP error body.
bool voice_season_ok(const char *rules, char *why, size_t why_sz);

// True if `csv` is a valid voice order. Otherwise false, with `why`.
bool voice_order_ok(const char *csv, char *why, size_t why_sz);

// Every slug a VALID season (season=true) or order names, in order, to `cb`.
// Returns the count. Call only on text the matching _ok() accepted.
int voice_slugs(const char *text, bool season,
                void (*cb)(const char *slug, void *arg), void *arg);
