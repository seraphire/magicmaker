# Roadmap

Grouped by what things are *for*, because a flat list hides the shape. Numbers
are stable — don't renumber, just strike through.

> Where this came from: it lived in Claude Code's task list, which is keyed by
> **session**, so it would have evaporated at the end of the conversation that
> produced it. Backlogs belong in the repo.

## What makes it magical: new content keeps arriving

A tap-point that plays eight fixed sounds is a toy you understand in a
minute. What makes this one hold up is that **it isn't finished** — it says
something different in October, counts down to something you told it about,
and occasionally surprises you with a line you'd forgotten.

Worth stating outright because it is the *why* behind decisions that were each
argued locally, and it is what a future reader would otherwise undo:

| decision | what it really bought |
|---|---|
| **Bands store ids, not paths** (#17) | content can change underneath a card without un-enrolling anyone |
| **Every id is a pool** (#56) | a second take is additive — no code, no config, just a file |
| **Pressure, not gates** (#50) | nothing is ever off the table, and tapping reveals more |
| **Rendition vs substitution** (#57) | the same card wears a new costume without losing what it is |
| **A guaranteed floor** (#57) | new content can arrive *incomplete* and still be safe to install |
| **Collections and subscriptions** (#61) | new content arrives without anyone doing anything |
| **The waiting sparkle** (#59) | the device can *say* there's something new, so it isn't missed |

Each of those is the same requirement: **it must be safe for content to arrive
that the firmware has never seen.** That is the test to apply to anything on
this page — a feature that makes the device better today but makes new content
riskier to add is the wrong trade, and a feature that makes arriving content
safer is worth more than it looks.

The corollary, which is why #61 spends so long on guardrails: the pipe that
delivers delight is the same pipe that delivers everything else.

---

## Before the gift leaves

Everything else on this page rides OTA. These don't.

- **#35 Occasions: several countdowns, each with its own window** — replaces the
  single trip date with up to 8 records. `lead_days` rather than a start date:
  Christmas with `lead_days: 24` wakes on 1 December *every year* with nobody
  touching it. The active theme is **derived** from the calendar, not stored, so
  there's nothing to fall out of sync. `flags` carries managed-vs-user, so a
  pushed schedule never stomps something the owner added.
  **Changes stored data — that's why it's here rather than later.**
  *Done in firmware (`occasions.c`, `occasion` CLI) as of 87ec94f. Still to
  do: the web page only edits the trip, so slots 1–7 are console-only.*
- **#36 Tap rhythm: one spoken thing per tap** — a tap is always the band's
  sound, then *at most one* spoken thing: the nearest occasion that hasn't
  spoken today, else a cheeky line on the third consecutive tap, else nothing.
  Keeping the "spoken today" gate **per occasion** makes repeat taps drain the
  queue instead of competing. Deliberately not a bands × occasions matrix — two
  optional per-band fields (`occasion`, `quiet`), both defaulting to sensible.
- **#31 Help band** — one clip, one enrollment, no firmware. Now that
  `magicmaker.local` is permanent the script can name it and stay true. Wants
  the `quiet` flag from #36 or it ends with "…and it's 42 days to go!"
- **#44 Export / import the settings as one JSON file** — `GET /export` serves
  everything the owner chose (config, enrollments, per-band countdown modes,
  occasions); `POST /import` puts it back. An **endpoint, not a scrape of the
  rendered page**: the page shows only what it happens to draw, and it breaks
  every time the HTML does. Carries a schema version so import can migrate
  rather than guess, and carries **no Wi-Fi at all** — not the password, and
  not the SSID: it could never be imported (a network name without its password
  takes the device offline, the one state the page can't undo), so carrying it
  bought nothing and put the name of somebody's home network in a file that
  travels. This is the escape hatch that lets a breaking stored-data
  change ship without un-enrolling anybody, which is exactly why it belongs
  *here* and not in the nice-to-haves.
  *Done and live in v1.4.0 — `GET /api/export`, `POST /api/import`, and the
  Backup section on the Advanced tab.*
- **#49 A blocked update should ask for help out loud** — an update the device
  cannot apply on its own (one needing a migration, or a `requires_fw` it can't
  reach) currently fails into the log, where nobody is looking. It should say
  so: a clip on the next tap, plus a notice on the config page carrying the
  release's own `help_url` from the manifest.
  **The spoken clip must never contain a URL.** It says "open magicmaker dot
  local" — a name the device already answers to and which cannot change — and
  the page carries the link. A clip that names a URL has to be re-recorded
  every time the URL moves, and a spoken URL is unusable anyway.
  Two things to get right: rate-limit it, or a device that can't update nags at
  every tap until it's unplugged; and render `help_url` as visible text that
  the owner clicks, never as an automatic redirect — it arrives from the
  network, and the manifest signature covers the firmware hash, not that field.
  Pairs with #44: the notice's actual advice is "export your settings first".
  *Done and live in v1.4.0.*

  **The clips** — recorded and installed as `Program/help-1..3.mp3`.
  `Program/`, not `cd/`: the countdown bank is split into shared numbers and
  per-occasion sets, and this belongs to neither — it isn't about an occasion
  and it would have had to squat in `cd/num/` to be found. `Program/` is
  already where the device's own voice lives, next to `update-failed` and
  `browse-magicmaker`.
  A pool of three for the same reason every other pool exists: this plays after
  *every* scan until it's dealt with, and one identical line repeated is
  nagging where three is a character asking for help.

  | | |
  |---|---|
  | 1 | "I could use a little help! Please have an adult visit Magic Maker dot local, so we can keep the magic alive." |
  | 2 | "Psst — could a grown-up visit Magic Maker dot local? I need a hand to keep the magic going." |
  | 3 | "I'm still working, but I need a grown-up at Magic Maker dot local before I can do something new." |

  Recorded as "Magic Maker dot local", spoken as two words — read as one it
  comes out "magicmakerdotlocal" and nobody can type it back.

  Note what these DON'T say: no version number, no what's-wrong, no URL beyond
  the device's own permanent name. All of that changes; the clip can't. It goes
  on the page, where it can be rewritten in a release instead of re-recorded.
- Physical: a power brick in the box; swap *test tag* / *Tomorrow Transit* for
  the real cards.

- **#45 Card and set artwork in the web UI** — storage is *not* the blocker:
  the partition holds 1.9 MB of 9.9 MB, so ~8 MB free is room for hundreds of
  thumbnails at ~20 KB each. The cost is plumbing — upload, a size ceiling
  enforced on the device, serving, and a resize step that has to happen off the
  device because an ESP32 will not scale a phone photo. Ships alongside the
  emoji (#46), which stays as the zero-cost default: an emoji is drawn by the
  viewer's phone, so it never needs uploading, caching or serving at all.
- **#47 Occasions beyond what the device can hold** — sixteen slots covers
  Christmas, Halloween, the trip and two birthdays with room to spare, but a
  fixed list on the device is the wrong long-term shape: the answer is a
  *pushed schedule* the device caches, holding only what's near-term and
  taking the rest from #38. `OCC_F_MANAGED` already exists as the hook, and
  #44's export/import is the offline half of the same need. Until then, raising
  a constant is the honest stopgap and should be called one.
- **#48 Slot 0 should stop being special** — it's synthesised from appcfg so
  nothing had to migrate, which was right for shipping and is wrong forever:
  the one occasion every device definitely has is the only one that can't be
  deleted, reordered, or given a lead window. Fold it into a real record once
  #44 can carry owners across the change. Its *label* and *emoji* are already
  settings (`trip label` / `trip icon`), so a reader that outlives this trip
  can at least count down to something else without a rebuild.

## The theme system

**Settled design — build this before recording into it.** Agreed in full; none
of it is built yet. Doing it while `hallow` holds one file is the whole point.

### Layout

```
/spiffs/
├── cues/               chime, foolish, startours …   core / fallback
├── Program/            the device's own voice
├── cd/                 THE SHARED BANK
│   ├── d1…d13  w1…w4  m1…m18  and
│   ├── lead-1…3        "There's only" · "Just" · "Only"
│   ├── tail-1…3        "and counting" · "to go" · "left"
│   └── today  tomorrow "Today's the day!"
└── sets/<id>/          THE THEME ROOT
    ├── set.json
    ├── cues/           masks core cues BY ID (merge, not replace)
    ├── Program/        themed prompts
    └── cd/             themed framing; masks the shared bank per family
```

- **`cues/`, not the partition root.** Short beats descriptive; a creaking door
  isn't an "attraction", so the generic word wins in a public firmware.
- **Safe to move because bands store ids, not paths** — what #17 bought.
  `BOOT_SOUND_OPERATIONAL` moves with the rest: `operational` is both the boot
  chime *and* an assignable cue, which is easy to miss.
- **Cues merge per id; countdown families mask wholesale.** Deliberately
  opposite rules. Cues are independent, so a small theme can override `chime`
  and still offer core `startours`; full replacement would mean re-recording
  eight clips before any theme worked. Countdown families are not independent —
  a birthday closing with a Disney line reads as a glitch.
- **The shared bank gains neutral framing.** Without it a themeless countdown
  emits only `"six days"` — a fragment — and worse, `today`/`tomorrow` resolve
  to nothing so it goes **completely silent on the day it must speak**. That's
  a bug, not polish.

### `set.json`

```json
{ "label": "Halloween", "icon": "🎃",
  "strict": true, "countdown": true,
  "hide": ["be-our-guest"],
  "anim": { "chime": "ENCHANTED" } }
```

- **`strict`** — never borrow framing from the shared bank (numbers excepted).
  Neutral shared framing is right for a themeless countdown, but it quietly
  re-introduces mixed voices: a caretaker with no `tail-*` would borrow the
  narrator's *"and counting"*. Strict makes a partial character set sound
  sparse but consistently **him**, which is the better failure. Default
  lenient — the casual case is "I made some music".
- **`countdown: false`** — a theme with no countdown at all: cues and
  animations only. An **occasion answers *when*; a set answers *what*,**
  including whether it counts. Explicit rather than inferred from a missing
  `cd/`, because "doesn't count" and "not recorded yet" must not look alike.
- **`hide`** — let a character refuse a core cue that breaks the spell.
- **`anim`** — the reason set.json exists at all: a themed chime otherwise
  falls through to `ANIM_CELEBRATE`, bright and cheerful and exactly wrong for
  a creaking door.

### Occasions need a trailing window

`occasion_t` gains **`trail_days`**: the window is `[date − lead, date + trail]`.
Christmas is `lead 24, trail 7` — 1 December to 1 January. Without it an annual
occasion rolls to next year the morning after, so **Santa vanishes on Boxing
Day**, which is exactly when you still want him.

Consequence worth writing down: *"annual occasions never need `after-*` or
`tail-since`"* was only true at `trail = 0`. Inside a trailing window the count
goes negative, and those families are precisely what handles it — Santa's
*"three days since Christmas"*. Christmas needs them; Halloween at `trail: 1`
barely does.

### Counting

| Days | Says | Why |
|---|---|---|
| 0 / 1 | full lines | today / tomorrow |
| 2–13 | exact days — *"ten days"* | nobody says "one week and three days" for ten |
| 14–27 | *"two weeks and three days"* | exactly where one unit lies; exact multiples drop the tail |
| 28–59 | weeks, rounded | the remainder stops being interesting |
| 60+ | months | |

Today 25 days says *"four weeks"* — 28, a three-day lie, repeated across 25, 26
and 27. **That, not the phrasing, is the bug.** Compound needs no new clips:
`w2` + `and` + `d3`, and `and` already exists. The 13→14 boundary reads
correctly counting down — yesterday *"two weeks"*, today *"thirteen days"*
feels like progress.

A caretaker/Santa bank is therefore **`d1`–`d13`, `w1`–`w4`, `and`** = 18 clips,
plus framing. Numbers are the one deliberate compromise: shared means the
character says *"Only…"* and the narrator says *"six days"*, so a character
theme should ship its own.

### Turning a published event off

`OCC_F_ENABLED` exists but is not enough. A pushed schedule that rewrites the
record erases the owner's choice, so it needs a **second bit, `OCC_F_USER_OFF`,
that a push may never clear.** Off wins. One boolean owned by two authorities
always loses the owner. If Joe doesn't want Halloween, that has to survive every
future sync or the switch isn't worth having.

- **#37 Let a theme own the card sounds** — unblocked now that bands store an id
  rather than a path. `sounds_init` scans the active set as well as core and
  masks by id. This is what makes a Halloween `chime` a creaking door.
- **#40 Per-theme `set.json`** — optional, overrides only, living at the **root
  of the theme** so one directory is the whole season. The label mostly solves
  itself (a card is assigned to a *slot*, and the slot is `chime` in every
  season); the **animation** does not — a theme's chime would fall through to
  `ANIM_CELEBRATE`, bright and cheerful and exactly wrong for a door.
- **#43 Disney becomes a theme set like any other** — today it's the bare root
  and everything else is a special case, which means the *default* is the one
  path that never gets exercised by the theme code. Make it `sets/disney/` and
  the seasons stop being exceptions. Root stays as the fallback so an
  Adafruit-sounds build with no themes at all still works.

## Managing it from afar

- **#38 Push the schedule, get a heartbeat back** — pull for config (the device
  already polls that document), push for state (new). Both device-initiated;
  never an inbound path. Report the *shape* of the device, never its contents —
  no band names, no SSID, no IP. Start with a Worker appending to KV; D1 earns
  its keep at "which of my devices is missing the Christmas pack?", which needs
  a second device to be a real question.
- **#24 Inventory API** — largely absorbed by #38.

## Animation

- **#29 Trim the chime animation to fit its audio** — drop the white chase from
  that cycle, single-colour sparkle. It outlasts the sound by a wide margin.
- **#30 Ring as a progress meter** — do it *with* #29, not after. A ring that
  means "this is how much is left" makes a long animation read as intentional
  rather than slow, which is a better fix than shortening.
- **#41 Palettes: the same animations, re-coloured** — most of the existing
  shows are the right *motion* for Halloween and wrong only in hue. Lift the
  hard-coded colours out of `leds.c` into a palette a theme can name, so
  `ANIM_CELEBRATE` in October is the identical choreography in orange and
  purple. Cheapest large win in the theme system: no new animation code, and
  a season gets a look from a few lines of `set.json`.
- **#42 Custom scenes, and a way to describe the face** — the blocker under
  #41's ceiling. Some looks aren't a re-colour of anything: Halloween's Mickey
  with an orange face and *green ears*, Christmas's green ring with red
  "berries" scattered round it and a sparkling face. Static is fine to start —
  the hard part isn't animating it, it's that the firmware has no vocabulary
  for *regions* of the strip beyond "ring" and "face". Needs a layout
  description (ears as their own segments, ring positions addressable) before
  any of it can be authored as data. **No settled design yet — think before
  building.** Note it also touches `leds_set_layout`, which is per-device.
- **#9 "Working" beat** — animation first, audio a moment later. In the real device, this looks like a white trailing dot racing around the ring until the device replies. Would be worthwhile to create this chasing animation code with a variable color.

## Countdown behaviour

- **#21 Compound: "two weeks and three days"** — better phrasing *and* it
  retires `d8`–`d13`. The phrasing is the reason; the six files are a rounding
  error.
- **#50 Pressure, not gates** — replaces the daily mark, the taper and the
  cheeky streak with one mechanism: anything that *didn't* play gets more
  likely on the next tap, and resets when it fires. Written up in full in
  [sound-selection.md](sound-selection.md).
  The bug that forced it: at 167 days out `is_speaking_day` falls to
  fortnightly, `167 % 14 = 13`, so the countdown could not be demonstrated at
  all — invisible thirteen days in fourteen, and most invisible when the trip
  is furthest away. A hard gate has no middle setting.
  **Absorbs #14 and #16**, which become a `base` and a per-band cue chance.
  Ships with `countdown why`, without which a quiet device and a broken one
  are indistinguishable.
- ~~**#51 Let the same card interrupt its own moment**~~ and
  ~~**#52 A resting card re-fires when the moment ends**~~ — **both DONE**, and
  they turned out to be one bug. Kept in full because the failures are the
  useful part.

  Two attempts failed and were reverted (`e054008`), both reasoning about the
  chip instead of measuring it:

  - *"A failed read means the card left."* A resting card produces failed
    reads, so it interrupted itself, repeatedly.
  - *"Then measure the gap instead"* — a 500 ms threshold. A resting card
    stopped interrupting mid-clip but **re-fired once the audio ended**, and
    lifting the card **no longer interrupted at all**. Wrong in both directions
    at once.

  The third attempt started with instrumentation: `reader test` in the CLI
  (`trigger_watch_*`, and `rc522_probe()` reporting *how far* a poll got rather
  than a bool). Measured on this hardware, with a test card and a MagicBand,
  both giving the same answer:

  | | worst quiet run | |
  |---|---|---|
  | resting in the field | **one poll (~40 ms)** | 160 reads / 159 misses over 12 s, perfect alternation, **not one double-miss** |
  | lifted away | **5360 ms and counting** | |

  The alternation is the mechanism: a successful anticollision leaves the card
  in READY, so it ignores the next REQA — and that ignored REQA is what returns
  it to IDLE, so the poll after succeeds. Forever. WUPA (`0x52`) is identical;
  a card in READY ignores that too, so the one-byte fix is dead and measured
  dead rather than left as a maybe.

  Two orders of magnitude of separation, so presence *is* recoverable from
  reads — just not from a single one. `trigger.c` now runs a state machine:
  PRESENT until **four consecutive misses** (~150 ms), and a tap is the
  ABSENT → PRESENT edge, or a different UID arriving without a gap.

  What that deleted, all of it a proxy for presence:
  - `NFC_RETRIGGER_MS`, the 1500 ms cooldown — the direct cause of #52, since
    `trigger_flush()` restarted it instead of requiring the card to leave.
  - `trigger_flush()`'s body. It's a no-op hook now.
  - the same-UID guard in `moment_interrupted()`, which stood in for "resting
    band" and would have blocked the interrupt this enables.

  The instrumentation stays in the firmware. It cost one flash and it is the
  only reason the third attempt was not a third guess.

  *Also worth keeping: two of my own display bugs corrupted the first trace.
  The timeline array filled at 96 runs and later samples that matched the last
  row kept folding into it, welding alternating runs into one fake 7700 ms run;
  and the span was read off that truncated array. Max-run length and span are
  now tracked independently of the display. A measurement harness needs its own
  correctness argument — otherwise it just launders a guess into a number.*
- **#53 Cheeky is tuned too low to be seen** — measured over nine consecutive
  taps of one card at 166 days: three countdowns, **one** cheeky, five
  chime-only. And that one only landed because the pressure had reached its
  80% cap by tap 7.
  Two things suppress it, and they compound:
  1. **It resets on a band change** — correct, since "you keep tapping *this*
     card" dies the moment you pick up another. But at a demo you cycle cards,
     so it resets on nearly every tap and is effectively invisible.
  2. **A tap where the countdown fires returns early and doesn't build cheeky
     pressure** — right by the priority rules, but it means every countdown
     costs cheeky a turn. Three of the nine taps above were silent for cheeky
     for that reason alone.
  Levers, cheapest first: give cheeky a **non-zero base** (~10–15) so even a
  first tap can occasionally be cheeky; raise **`CHEEKY_STEP`** from 25 to ~35;
  or let cheeky pressure build on countdown taps too, which is the biggest of
  the three and the only one that changes the priority semantics.
  The character is the point — a joke nobody hears isn't in the product.

  **Held, deliberately.** A later six-tap run on a different card produced
  cheeky *before* the countdown, which at 166 days out reads about right. One
  discouraging trace isn't a tuning problem. Leave it until it disappoints
  again, and don't change it in the same pass as anything else that affects
  what you hear — two changes at once and the next trace explains nothing.
- **#54 "Which cue" deserves the same treatment the rest of the ladder got** —
  everything else the reader picks now runs through one mechanism. The cue
  doesn't: it's a single assigned sound, plus a hardcoded 5% chance of a random
  one, which is a special case wearing a percentage.

  The obvious first step is a **per-band chance** — "Chimes 50% of the time,
  random the other 50%". That makes `always` mean `100%`, turns the 5% into a
  default rather than a rule, and closes the last inconsistency in
  [sound-selection.md](sound-selection.md).

  But that's the narrow version, and it's worth designing for the wider one
  before building the narrow one, because they want different storage:

  - **A weighted pool, set by the theme designer.** Christmas is 80%
    sleigh-bells, 20% ho-ho-ho. The weights belong to the *set*, not to the
    band — the person recording the theme is the one who knows the mix, and it
    should arrive with the pack rather than be dialled in per card. Fits
    naturally in `set.json`; needs nothing stored per band.
  - **An ordered series.** A ghost story told across taps, in sequence. This is
    the one with teeth: it needs *progress* — which is per-what? Per band is
    wrong (the story shouldn't restart because someone else took a turn); per
    set is probably right, and it has to survive a reboot, which means NVS.
  - **Taps that don't advance.** Within a series, some taps are interruptions —
    a creak, a distant laugh — that play *without* moving the story on. So a
    cue needs to declare whether it advances, and the pool of interruptions is
    a weighted pool again. The two shapes compose rather than compete.

  Sequencing is the part to design first even though the per-band percentage is
  what ships first: a chance is stateless, a series is not, and retrofitting
  persistent per-set progress onto a stateless design is the more expensive
  order to do it in.

  **Absorbs #14 and #16.**
## v2 — the work list

Everything from #54 to #59 is one project wearing six numbers. This is the
order to do it in and why; the entries themselves stay below.

**The gate that sets the pace:** the theming app is being written *now*,
against decisions not yet frozen. Anything it writes to disk — `set.json`,
folder layout, whether an id is a pool — is rework the day it changes. So the
format decisions come first even though the interesting features are later.

**The safety net:** #44's export/import already exists, so a change to stored
data no longer means un-enrolling anybody. That is what makes it safe to do any
of this after the gift is handed over.

### Wave 0 — freeze the formats (small, unblocks the app)

- **#56 numbers become pools** — the last place "every id is a pool" isn't
  true. One line. Do it before the app special-cases numbers and unlearns it.
- **`chime` to core, with a default animation** — and on a never-remove list,
  or a pack can delete the floor (#57). Small, and everything else assumes it.
- **A "no sounds installed" prompt** — core-only, says what to do.
- **Freeze `set.json` v1** — `id`, `label`, `icon`, `strict`, `countdown`,
  `default`, `hide`, `anim`. Publish it as the schema the app writes. Adding
  keys later is free; changing the meaning of one is not.

### Wave 1 — the layout move

- **`cues/`, `sets/<id>/`, flattened shared `cd/`, `packs/classic/`** — paths
  change on disk *and* in packs, so it wants doing in one pass while nothing
  else is in flight. Bands are unaffected: they store ids, not paths (#17).
- **#58 the sample-rate knob** — do it here, while the tooling is already open.

### Wave 2 — occasions grow up

- **`trail_days`** — Christmas has to survive to New Year, and the count going
  negative is what `after-*` / `tail-since` are for.
- **`OCC_F_USER_OFF`** — turn a pushed event off and have it stay off.
- **#35 remainder** — the occasions web UI; slots 1–15 are console-only today.
- **#62 timezone as a setting** — every day boundary in the product depends on
  it, and it is a compile-time constant today.
- **#63 survive losing the clock** — see below; a silent countdown with no
  explanation is the failure this design exists to prevent.
- **Per-occasion pressure (#59)** — `s_cd_pressure` is one global int. Needed
  before two countdowns can be live at once, and it fixes a bug nobody has hit
  yet: today a Halloween countdown firing would drain the *trip's* pressure,
  making October the month the trip goes quiet.

### Wave 3 — the theme system proper

- **Three-state band binding (#59)** — recording / id / nothing.
- **The cue-id registry (#57)** — settle the vocabulary once the caretaker
  exists and the overlap can be read off two real packs instead of guessed
  from one.
- **#54 pools, weights, series** — per-band chance, theme-weighted pools, and
  ordered series with non-advancing interruptions. The last one needs
  persistent progress, so design it before the stateless version ships.

### Wave 4 — the part people will actually notice

- **The waiting-magic sparkle (#59)** — deliberately last. It's the payoff, it
  depends on the forced list being right across several occasions, and it is
  the one item that breaks nothing by being late.

### Gaps found by asking "what else is missing?"

- **#66 A setup wizard for the first connection.** The device already forces a
  browser to the config page before it can join a network, so the ordering is
  free — that page is the one moment every owner is guaranteed to visit.
  Sequence: **timezone** (read from the browser, #62 — do it before the clock
  matters, not after), **Wi-Fi**, then the content questions the device can't
  guess: who lives here, when are their birthdays, which packs to start with.
  Birthdays are the case that justifies it — a list of names and dates is
  tedious in a settings page and natural in a wizard, and it turns an empty
  calendar into a device that already knows something about the family on day
  one.
  **Enrol the cards in the wizard too.** Someone unboxing this has the cards
  in their hand and the page open — the one moment when "tap a card, pick its
  sound, next" is easy. Today enrolment means holding a button on the device
  to enter program mode, which is a thing you have to be *told*, and the
  telling is a card in a box that gets lost.
  The hook exists: `bands_note_scan()` already records taps for the web page,
  and `/api/scan` already reports them. So the page can say *"tap a card
  now"*, watch for a UID it hasn't seen, and offer the cue list — a guided
  loop over as many cards as they have. It is also the natural place to
  explain what a card even is, and later where the three-state binding (#59)
  gets chosen without anyone reading a manual.
  Worth deciding for the gift: enrol the cards **before** wrapping, or leave
  them blank so they do it themselves? Blank plus a good wizard is more fun
  and more fragile; pre-assigned works out of the box and skips the moment.
  Probably: pre-assign a few, leave the rest blank.

  Depends on #61 for "pull down a list of possible packs"; the local half
  (timezone, Wi-Fi, names, dates, cards) needs none of that and is worth doing
  first.

- **#67 Demo use and household use pull the pressure model in opposite
  directions.** Observed at 163 days out: the countdown fired on nearly every
  tap while demonstrating, when what was wanted was the *cues*.
  Not a bug, and the arithmetic explains it exactly. Two things compound under
  demo conditions:
  1. **The first-of-day bonus is per band**, so cycling twelve cards makes
     every tap a first tap — `base 15 + 25 = 40%` as the floor rather than 15%.
  2. **Countdown pressure is global and survives a band change** — correct, so
     passing cards round a room still accumulates, but it means fast cycling
     climbs to the 85% cap without ever resetting.
  A household tapping a few times a day sees something completely different.
  **Don't expose `base`/`step`/`cap`.** Three interacting numbers per
  candidate are hard to reason about even for us, and a knob nobody can
  predict is worse than no knob. Two better shapes:
  - **a chattiness setting** — *quiet / normal / chatty*, mapping to preset
    triples. One control, obvious direction.
  - **a temporary suppress** — "quiet the countdown for an hour", from the page
    or the console. Smaller, and it is the actual problem: sometimes you want
    to demonstrate the sounds. Also what a household wants on the day they
    have heard it enough.
  The second is the one to build; the first is the general answer if it is
  still wanted afterwards.

  *Parked: a proper **demo mode** — something that makes the device show off
  deliberately rather than statistically, so a demonstration isn't at the
  mercy of a dice roll in either direction. Left vague on purpose; the hourly
  suppress may turn out to be enough, and if it isn't, what "demo mode" should
  actually do will be obvious after using the suppress a few times.*

- **#63 The clock can be lost, and nothing says so.** The ESP32 has no
  battery-backed RTC, so time comes from NTP at every boot. Pull the plug and
  move it to a room with no Wi-Fi — or let the household change its router
  password — and the device **never learns the date again**.
  `countdown_due()` opens with `if (!ntp_localtime(&now)) return false;`, so
  the countdown simply stops. No error, no clip, no notice: taps still play
  cues, so it looks *fine*. The one feature the gift is built around quietly
  disappears, and the symptom points nowhere.
  Three parts, cheapest first: **persist the last known time to NVS**
  periodically so a reboot starts from a plausible date rather than 1970;
  **say so out loud** — `needhelp` already exists for exactly this shape of
  problem, and "I've lost track of what day it is" is a sentence a person can
  act on; and **show it on the page**. A device that can't count should be
  loud about why, not silent.
  Note the honest limit: a resumed clock is an *estimate* — the device knows
  how long it ran, not how long it was unplugged. Fine for "how many days to
  the trip"; not fine for pretending it is authoritative. It should re-sync at
  the first opportunity and prefer NTP whenever it can get it.

- **#64 No quiet hours.** A tap-point in a child's bedroom will get tapped at
  3am, and it answers at full volume. Wants a nightly window where a tap
  either stays silent or drops to a whisper — and, since we now know every
  boundary is a day boundary, it depends on **#62** being right first.
  Worth deciding whether quiet means *silent* or *quieter*. Silent violates
  "a tap always makes a sound"; a dim glow and no audio is probably the honest
  version, since the light still answers.

- **#65 The day after the trip.** The gift counts down to 20 January 2027 and
  then they *come home*. `trail_days` gives the mechanism and `after-*` /
  `tail-since` give the words, but nothing decides what slot 0 *becomes* once
  its date has passed. Left alone it is a countdown to a date in the past —
  which is worse than nothing, because it reads as broken rather than
  finished.
  Options worth weighing: it rolls to "days since", it goes quiet and the
  device becomes a cue player, or the page invites them to set the next trip.
  **This one is about the gift, not about v2**, and it arrives on a known
  date — which makes it the rare deadline that can be prepared for calmly.

- **#69 Import should ask, not guess.** `/api/import` (`portal.c:869`) resolves
  each band's sound id and, when it doesn't resolve, **stores empty — which
  means RANDOM, permanently.** The common case is restoring a backup *before*
  the pack has synced, which is precisely what the feature exists for: restore
  onto a fresh device and every enrolled card silently becomes random.

  Deliberate when written, and left alone in v1.5.0 by decision — the fallback
  is acceptable and nothing is lost by waiting, because **the import file is in
  hand at import time**, so resolution can happen while the JSON is still
  there.

  v2 behaviour: list the ids that didn't resolve and let the owner choose —
  keep as-is (pending the pack landing), map to a cue that exists, or random.
  Default to **keep as-is**, since play-time resolution already falls back
  safely, which also brings this in line with *"the fallback is a play-time
  decision, never a stored one"*.

- **#68 A pack download makes the device sluggish, at the worst moment.**
  Observed after a reboot that triggered a 16-file pull: animations dragged and
  responses were slow for the duration. It kept working correctly throughout —
  this is about feel, not correctness.

  **The interlock already exists and is only half-wired.** `app_moment_busy()`
  is honoured by `cli.c:455` — *"don't start TLS mid-show"*, and it waits — but
  the housekeeping path in `main.c` that runs the startup and periodic sync
  never checks it. So a sync runs straight through a tap.

  Two plausible causes for the drag, and **worth measuring rather than
  guessing** (see #51 for why that lesson was expensive):
  - the network task outranks the animation loop, which runs at priority 1 —
    already noted in a comment in `main.c`
  - LittleFS writes trigger SPI flash operations that briefly disable the
    instruction cache, stalling code executing from flash. That matches the
    symptom — everything slightly weird, nothing broken.

  **The fix is timing, not speed.** A slow download does not matter; landing in
  the first thirty seconds after someone plugs the device in does, because that
  is exactly when they are showing it to somebody. Both changes reuse patterns
  that already exist:
  - make the sync respect `app_moment_busy()` the way the CLI does
  - delay the startup sync, or hold it until after the first moment completes

  Low priority: it is rare (only when there is something to download) and
  self-resolving. But it is *first-impression* rare, which is the expensive
  kind.

### Prerequisite: the device must know its timezone

**#62 Timezone is a compile-time constant.** `config.h` has
`NTP_TZ "EST5EDT,M3.2.0,M11.1.0"` — US Eastern, baked into the binary. Correct
for this device and wrong for every other one, and unchangeable without a
rebuild.

**NTP carries no timezone.** It serves UTC and nothing else, by design, so the
device cannot learn its zone from the time. It has to be told.

This matters more here than on most devices, because **every day boundary
drives the product**: pressure resets at midnight, the first-of-day bonus, the
forced *today* / *tomorrow* clips, and the sparkle appearing at midnight (#59).
Being wrong by five hours means *"Today's the day!"* fires the evening before,
or on the actual day never fires at all — the one moment a countdown exists to
get right.

**The browser can supply the time as well as the zone**, and that turns out to
matter more than the timezone did. `Date.now()` is UTC epoch; the phone is
already posting to the device; it is the same trip.

What it buys, beyond convenience:

- **The device works with no internet, ever.** A house with no Wi-Fi, or a
  device kept off the network on purpose, still counts down correctly as long
  as somebody opens the page occasionally. NTP stops being a requirement and
  becomes an optimisation.
- **AP-only demonstrations work.** Device as its own access point, a phone
  connected to it, no upstream — which is the maker-group case and today has
  no clock at all.
- **It covers half of #63.** A device that has lost its clock can be handed one
  by anybody who opens the page.

Rules, because this is a client asserting a fact:

- **Record the source.** `browser` vs `ntp`, shown on the page. "Clock set from
  your phone" and "synced" are different confidences and the owner should see
  which they have.
- **NTP wins when available.** Browser time fills a *missing* clock or answers
  an explicit "set the time from this device" button. It never silently
  overwrites a synced clock.
- **Sanity-bound it** — reject anything outside a plausible window (say
  2025–2100). A wrong-by-decades clock is worse than none, because the
  countdown then confidently says something absurd.
- **Watch the day boundary.** Moving the clock backwards could re-arm
  first-of-day bonuses and forced clips. Harmless on your own device, worth
  not being surprised by.

**Ask the browser for the zone too.** `Intl.DateTimeFormat().resolvedOptions().timeZone`
gives the IANA name.
The page maps it to a POSIX TZ string from a small built-in table and posts
that. No geolocation service, no third party, no privacy cost — the device
learns nothing except what it needs. Plus a manual dropdown, because someone
setting it up remotely for a relative is a real case.

**Store the rules, not an offset.** A POSIX TZ string
(`EST5EDT,M3.2.0,M11.1.0`) encodes the DST transitions, so the device stays
right forever with no network. An offset would be correct until the first DST
change and then silently wrong for months — worse than being wrong now,
because nothing announces it. `localtime_r` consults the rules on every call,
so a transition needs no wake-up and no special handling.

Also: it belongs in the **export** (#44) — it is owner intent, not cached
content. And the POSIX rules can go stale if a country changes its DST law, so
it stays an editable setting rather than a derived value.

**Not a blocker for the gift** — this device is in the right zone by accident
of the constant. It is a hard blocker for the *second* device, which makes it a
prerequisite for anything public.

### Serving dev JSON to a real device, over real HTTPS

Everything a device fetches is a static file over HTTPS, so local development
needs a static server — but the *HTTPS* part is the awkward bit. The device
validates against the bundled `esp-x509-crt-bundle`, so a self-signed cert
means either compiling a private CA into the firmware or adding a
plain-HTTP escape hatch, and **an escape hatch that disables certificate
checking is exactly the kind of thing that ships by accident.**

**Available and much better: a publicly-trusted cert for a bench hostname.**
`acme.sh` is already running here, so a dedicated subdomain on our own domain
can carry a real certificate, with the key kept on the file server and never
in any repo (both `.gitignore`s already refuse `*.pem`, `*.key`, `signing/`).

Why it is worth the ten minutes: **no firmware change at all.** A
publicly-trusted chain just works against the bundle the device already ships,
so the dev loop tests the *same* code path production uses — rather than a
weakened one that has to be remembered and removed.

Notes for whoever sets it up: DNS-01 issuance avoids exposing the box for a
LAN-only host; certs renew on ~90 days, so the dev server needs to pick up a
renewed cert without being rebuilt; and the hostname belongs in
`deployment-live.md` (private) rather than here, alongside the other real URLs.

### Prerequisite: a bench target

**#60 A bare-board build — ESP32, a speaker and a button.** Once the gift is
delivered, the only unit with the real hardware is in somebody else's house.
Everything in v2 touches sound selection, and validating it by OTA-ing the
gift is not a plan.

Mostly free already: `TRIGGER_USE_RC522 0` falls back to the debounced button
path (the original stopgap, still maintained), `rc522_init` failure already
logs and carries on, and LED output to a pin with nothing attached is
harmless. So the work is confirming that rather than building it, then writing
down the wiring and the flash command.

Worth having as its own profile rather than an edit-config.h-and-remember:

- a named sdkconfig / `BOARD_BENCH` block, so the bench build can't drift
- the button standing in for a tap — one press, one "scan", which is enough
  for pressure, displacement, countdowns and the sparkle
- **the same OTA path as a real device**, so the release mechanism gets
  rehearsed on hardware that doesn't matter before it runs on hardware that
  does

The migration in Wave 1 is the case in point: "firmware reads both layouts,
then the pack moves" (see SHIPPING **C**) needs a device you can point at an
*old* pack on purpose. That is not a thing to try on the gift.

### Beyond v2

- **#61 Two pack sources, then a registry** — the eventual shape: a public
  source anyone can pull from, and a private one for personal content, with
  packs published by other people.

  **Two URLs is the near-term piece.** The device holds one `assets-url`
  today. Two sources means each must own a *namespace* and manage only its own
  files.

  *Corrected: an earlier draft said sync removes anything a manifest omits, so
  two sources would delete each other's audio alternately forever. That is not
  how it works* — removal is an explicit `remove` list (`assets.c:353`), so
  omission is harmless and the doomsday loop does not exist. The requirement
  survives in weaker form: **a source's `remove` list may only name files in
  its own namespace**, or one publisher can retire another's clips.

  Also worth settling then: which source wins when both offer the same cue id,
  and whether a private pack may re-render a public theme's clips (it should —
  that's #57's rendition rule with a different owner).

  **A registry — "Docker Hub for theme packs".** Signing is the part that
  already half-exists: manifests are ECDSA-signed, but against *one* key that
  is ours. Multiple publishers means either a curated index we sign, or
  per-publisher keys with trust-on-first-use. The curated version is far less
  work and far more defensible for a children's product; the open version is
  the one that makes the registry interesting. That tension is the actual
  design question, and it should be answered before any of it is built.

  Practical: the index needs **size** per pack (the partition is 9.9 MB, so
  "install this" can fail for boring reasons) and `requires_fw`, which already
  exists and already defers gracefully.

  ### Age rating, honestly

  Worth having, and worth being precise about what it is: **a rating is
  metadata the pack author supplies about their own pack.** It filters honest
  content. It stops nothing that is trying not to be stopped, and a design
  that treats it as a safety boundary is worse than no design, because it
  invites trusting it.

  The real boundary is **the source**. A device only fetches from URLs its
  owner added, and adding one needs local access to `magicmaker.local` — an
  adult, in the house, on purpose. That is the control that actually holds, so
  the rating should be presented as *"this pack says it is for all ages"*,
  never as *"this device is safe"*.

  Which implies, if a registry ever exists:

  - **Curated by default.** For a device aimed at children, an index whose
    contents we vet is the honest product; an open one needs moderation, and
    moderation is a commitment, not a feature.
  - **A device-level ceiling** an adult sets once, that a pack cannot raise —
    the setting lives on the device, not in the pack.
  - **Nothing installs itself.** New *versions* of installed packs arrive
    automatically; new *packs* never do. The gap between those two is where
    every unpleasant surprise lives.

  ### The model: three nouns

  | | what it is | installed? |
  |---|---|---|
  | **theme** | one character's worth of content — `cd/`, `cues/`, `Program/`, `set.json`. May have no countdown, may have no cues. | yes, individually |
  | **collection** | one publisher's ongoing series. A manifest of themes; adding next year's Halloween is one line. | subscribed to |
  | **registry** | an index of both, from many publishers | browsed |

  A theme is the unit that installs. A collection is a *subscription* to
  future themes. The registry is where you find either. Nothing forces a theme
  to arrive via a collection — "I want that one Halloween theme and nothing
  else from them" has to work.

  ### The calendar is a first-class object, and it is shareable

  Countdowns are **device-wide**, not per band, so "when is Halloween and who
  plays it" is one document rather than a property of anything else. Naming it
  matters, because it splits the work by skill:

  | | answers | authored by |
  |---|---|---|
  | **theme** | what it sounds like | someone who makes audio |
  | **calendar** | when it applies, and **which theme serves it** | someone who knows the dates |
  | **binding** | what this card does regardless | the owner |

  A creator making a caretaker voice should not have to know your dates. A
  calendar author should not have to record anything. Today those are the same
  object, and that is what makes "Bob Smith's Halloween 2 this year, John
  Barrel's Christmas 17" impossible to express.

  A calendar entry is therefore: **a date rule** (fixed or annual, `lead_days`,
  `trail_days`) **plus a theme reference** (`publisher/theme`, pinned to a
  version or tracking latest). Subscribing to a vendor's calendar means they
  choose both; the owner may override any entry without unsubscribing.

  > **The device already has this shape.** `occasion_t` is the calendar, and
  > `OCC_F_MANAGED` already exists so a pushed schedule cannot stomp what the
  > owner added — with `OCC_F_USER_OFF` planned for turning a pushed entry off
  > and having it stay off. A published calendar is that mechanism pointed at
  > a document instead of a hypothetical. The delta is: **a theme reference
  > per entry**, plus the id-length work above.
  >
  > Which also means the calendar is what #44's export carries, and the reason
  > it must: a calendar is the part that is genuinely *yours*, assembled from
  > other people's content.

  ### Two calendars, merged at read time

  Not one table with a managed flag — **two documents**:

  | | what it is | on a bad push |
  |---|---|---|
  | **subscription calendar** | cache. Fetched, replaced **wholesale**, never merged in place. | re-download |
  | **user calendar** | data. Local, never touched by sync. Years of accumulated choices. | *nothing* — sync cannot reach it |

  The **effective** calendar is computed when needed, user winning. This is the
  third time the project has landed on the same rule — alongside "the fallback
  is a play-time decision, never a stored one" and "pins beat the manifest":
  **a remote push must never be able to corrupt local data**, and the way to
  guarantee that is to never let the two share a table. An in-place merge is
  one bug away from eating entries somebody spent years assembling; wholesale
  replacement of a cache cannot.

  *(This supersedes an earlier "one calendar with flags" note here. Its whole
  justification was avoiding merge conflicts in stored data — which stops
  existing once the merge happens at read time.)*

  **What actually conflicts is narrower than it looks:**

  - **Same date, different entries — not a conflict.** Two countdowns due on
    one day is already solved: independent pressure, highest speaks first
    (#59). A vendor's Halloween and your own anniversary can share a week.
  - **Same occasion id — an override.** The user entry shadows the
    subscription's, which is how "their Halloween, my theme choice" works
    without unsubscribing.
  - **"I don't want theirs at all"** — a user entry that *suppresses*. That is
    `OCC_F_USER_OFF` (task #1) relocated: a suppression is a user-calendar
    entry, so it survives every push by construction rather than by a flag
    surviving a merge.

  Several subscriptions become tractable too, since read-only inputs don't
  fight: user beats all, and among vendors pick a deterministic order
  (subscribe order, or explicit priority). Worth showing shadowed entries on
  the page — *"Bob's calendar also has Halloween; yours wins"* — because
  silent shadowing is how someone concludes a subscription is broken.

  A calendar entry naming an uninstalled theme is what *drives* installation:
  the device fetches it ahead of the window (non-resident seasonal packs,
  below), subject to the age ceiling and the storage budget. That is the whole
  subscription loop, and it falls out of the model rather than being bolted on.

  ### Mixing publishers is the case that shapes everything

  Nightmare Before Christmas from one publisher, SpongeBob from another,
  Pee-wee from a third — all installed at once, on one device. Two
  consequences:

  **1. Theme ids must be namespaced.** Two publishers will both ship
  `halloween`. Docker's `publisher/name` is the right shape, and identity has
  to key off the **publishing key**, not the name or the URL (#61 above) — the
  name is a label, the key is who.

  > **This is blocked by two constants today.** `OCC_ID_LEN` is **16** and its
  > comment says it is *"also the audio-set directory name"*, so a theme id
  > cannot exceed 16 characters and `spookyco/nightmare` is 18. `CD_PATH_MAX`
  > is **64**, and `/spiffs/sets/spookyco/nightmare/cd/tail-3.mp3` is 45 —
  > fine, but the headroom is smaller than it looks once publisher and theme
  > names are user-chosen. Both need raising, and the on-disk layout wants
  > `sets/<publisher>/<theme>/` before any of this is real.

  **2. Occasion → theme must become a mapping the owner sets, not a name
  match.** Today the active theme is derived from the occasion id
  (`countdown_set_audio_set(o.id)`), so occasion `hallow` implies theme
  `hallow`. With three publishers shipping a Halloween theme, that stops
  meaning anything: the owner has to say *which* theme serves Halloween this
  year, and be able to change it next year without touching the occasion.

  This is the structural change the registry actually requires, and it is
  worth doing early because it is small now and invasive later. It also gives
  something people will want anyway: **swap the character, keep the date.**
  The same Halloween occasion, a different voice each year.

  ### What may collide, and what mustn't

  - **Cue ids may collide, and should** — that is the whole point of the
    registry (#57). Two publishers both offering `greet` is interchange
    working, not a conflict.
  - **Theme ids must not** — hence the namespace.
  - **A band bound to a recording needs the qualified form**
    (`publisher/theme:cue`), because "that exact clip" is meaningless
    otherwise. A band bound to an *id* stays unqualified — it is asking for
    whatever the active theme calls `greet`, which is the point of that
    binding (#59).

  Trust stays per publisher: installing from one grants nothing to another,
  and a subscription is to *one* key.

  ### Collections: subscribing to a pack maker

  The registry should hold **both** a single theme and a *collection* — one
  publisher's ongoing series, so a pack maker can ship next year's Halloween
  and subscribers get it.

  **The mechanism already exists.** `pack.json` carries an `include` list and
  `assets.c` already fetches sub-packs (the live pack includes
  `sets/trip.json`). A collection is a manifest whose includes are member
  themes; publishing a new seasonal theme is **one line in the vendor's
  manifest**. The subscription is the URL. Nothing new is needed to make it
  work — which means the design effort goes entirely into the guardrails.

  **It knowingly breaks "new packs never install themselves."** A subscription
  *is* consent-in-advance to future content from one publisher. That is a fine
  thing to offer and a bad thing to arrive at by accident, so:

  - **Subscribing is the consent**, and it is a deliberate local act by an
    adult — the same boundary as adding any source. What it grants must be
    stated plainly at that moment: *"this publisher can add new themes to this
    device."*
  - **Publisher identity has to be cryptographic**, not a URL. Subscribing
    means trusting future content that does not exist yet, so it must be the
    same signing key, or the subscription means nothing the day the domain
    changes hands.
  - **The device-level age ceiling still applies**, and a subscription cannot
    raise it. A collection that adds something above the ceiling gets that
    member skipped, not the subscription cancelled.
  - **`include` growth is unbounded** — a vendor with six years of seasons is
    a manifest a device can't hold.

  ### Seasonal packs shouldn't be resident

  Which is the neat part: a seasonal theme has a *window* (#59), so it does not
  need to be on the device in June. Install ahead of the window, remove after
  it. That makes a subscription genuinely useful on a 9.9 MB partition — the
  device stays small and is always timely, rather than accumulating until it
  is full.

  Needs a storage budget, an eviction policy, and a lead time long enough that
  a device offline for a fortnight still has Halloween by Halloween.

  ### Pinning: the binding is the pin

  Eviction must never break a card. The protected set is **derived from what
  is bound**, not from a separate "keep this" setting — a second source of
  truth can disagree with the first, and then someone has to understand
  eviction to be safe from it.

  Protected = the union of:

  - every **recording** a band is bound to (#59) — one clip, pinned
  - the **`cues/`** of every theme a band is bound to
  - the **active cue pack** — the "we're Nightmare Before Christmas people"
    case, kept without any band needing to point at it
  - the core floor — `chime` and `Program/`, never evictable anyway (#57)

  **A pinned theme keeps its cues, not its countdown bank.** That is the whole
  trick: `cd/` is 26+ clips and `cues/` is a handful, so out of season you keep
  the small half a card can ask for and drop the large half nothing will. A
  theme can stay usable all year for almost no space, while its countdown
  sleeps until its window opens.

  > **Pinned content is exempt from publisher-driven removal.** A pinned clip
  > stays until the *owner* unbinds it, whatever the publisher does afterwards.
  >
  > *Corrected: an earlier draft claimed sync deletes whatever the manifest
  > stops listing. It does not.* `assets.c:353` acts on an **explicit `remove`
  > list**, with a comment saying why — *"a partial/wrong manifest must never
  > be able to wipe the device's audio."* That decision was already made, and
  > it is the same principle this section arrives at from the other end.
  >
  > The hazard is therefore **narrower but still real**: a publisher who names
  > a retired clip in `remove` breaks a card bound to it. Omission is harmless;
  > an explicit `remove` is not. Pinning must override `remove`.
  >
  > This is the same lesson as "the fallback is a play-time decision, never a
  > stored one" (#57), arriving from the other end: **the device must never
  > destroy something the owner chose, on someone else's say-so.**

  **Don't copy pins into a `pinned/` folder.** Considered and rejected: it
  duplicates bytes on a 9.9 MB partition, creates two copies that can drift,
  and buys nothing — the file is already local. (A folder of *links* would be
  ideal, but LittleFS has no hard links, so it is a real copy or nothing.)

  Its one real virtue is worth keeping though: it made eviction trivially
  safe. "Delete nothing outside `pinned/`" is hard to get wrong, whereas
  check-at-removal is only as good as every removal path remembering to check
  — and removal happens in more places than it looks: manifest sync (the
  retired-vendor case), seasonal eviction, switching packs, factory reset.
  Miss it in one and a pin dies quietly, months later, on someone else's
  device.

  So: **one chokepoint.** Every media deletion goes through a single function
  that consults the pin set, and nothing else calls `unlink` on media. Same
  guarantee as the folder, no duplication.

  Surveyed: nine destructive fs calls today, and **only two are media
  deletion.** Five are unlinking a temp file we just wrote (never pinned,
  never media — gating those is noise), two are `rename(tmp,dst)`, an atomic
  *replace* rather than a removal. The chokepoint is:

  - **`assets.c:366`** — manifest-driven removal, the retired-vendor path
  - **`portal.c:1121`** — the owner deleting from the web page

  And they must behave **differently**, which is the pin rule in code:

  ```c
  media_delete(path, MEDIA_DEL_SYNC)    // refuses pinned - the publisher doesn't get to
  media_delete(path, MEDIA_DEL_OWNER)   // allowed, but reports what it breaks
  ```

  **A pin is not a lock against its own owner**, only against everyone else.
  Deleting a cue two bands are assigned to should say so, then do it.

  Keep reads and temp files direct. A wrapper covering everything is one
  people route around; a wrapper covering exactly the dangerous thing is one
  they keep. Two cheap guarantees inside it: refuse any path outside the media
  roots, and make `unlink(` outside the module a review grep — that is what
  stops the invariant eroding when a tenth call site is added by someone who
  never read this page.

  Two more to settle when building it:

  - **Unbinding shouldn't evict immediately.** Re-assigning cards would churn
    downloads. A grace period, or eviction only when space is actually needed.
  - **Everything pinned and no room left is a real state**, and it must fail
    *visibly* — the new season doesn't install, the page says why, and it says
    which pins are holding the space. Silently evicting a pin, or silently
    skipping the install, are both worse than saying so.

### Not in v2

Card artwork (#45), pushed schedules (#47), slot 0 becoming a real record
(#48). All fine where they are.

---

- **#59 v2: several themes at once, and a light that promises something** —
  the shape the theme system is heading for, agreed in conversation. Builds on
  #57; nothing here is built.

  ### A band binds to one of three things

  #57 settled the seasonal-override tension with a rule — renditions automatic,
  substitutions by consent. Better as a **per-band choice**, because both
  behaviours are wanted by different people on the same device:

  | binding | in October | |
  |---|---|---|
  | **a recording** | unchanged, that exact clip forever | "my card is Be Our Guest, always" |
  | **an id** | re-costumed — same cue, spooky rendition | the interesting middle |
  | **nothing** | random from whatever's active | "surprise me" |

  Today's enrollment is only the middle case. A recording binding is just a
  pack-qualified id, so the work is small — and it decides whether "the device
  changed my sound" reads as magic or as a bug, which depends entirely on which
  person you ask.

  ### Season and countdown are independent

  |  | counts | doesn't |
  |---|---|---|
  | **always on** | Disney — the base theme | a cue pack, pure taste |
  | **seasonal** | Halloween, birthdays | a decorative overlay |

  All four cells are real and already expressible: `countdown: false` exists,
  and a theme with no occasion window is simply always active. "Disney counts
  but has no season" is the top-left cell **and** #57's default pack — the same
  thing reached from two directions.

  **Voice follows the occasion; cues follow the season.** Already true —
  `countdown_set_audio_set(o.id)` takes the voice from the occasion. So in
  October the Halloween countdown speaks as the caretaker while the trip
  countdown still speaks as Walt, on alternating taps, with nothing special
  written. Worth not breaking.

  ### Every countdown is its own pressure entry

  Computed independently; when two are due on the same tap, **highest pressure
  speaks first.** That self-balances with no scheduler: the loser keeps
  climbing and takes the next one, so nothing starves. Halloween dominates late
  October because its base is high, and the trip resurfaces the moment
  Halloween's pressure resets.

  The actual work: `s_cd_pressure` is a **single global int** today, with one
  active occasion at a time. `cd_rec_t` already carries per-occasion day marks
  and the first-of-day bonus is already per occasion, so the storage shape
  exists — it's the pressure that has to become per-occasion.

  ### The sparkle: a light that means "there is magic waiting"

  Overlay the sparkle (the one used while joining Wi-Fi) onto the idle breathe
  when something is pending. Tap, hear it, and if more is pending it keeps
  sparkling; when nothing is left, back to plain breathe.

  October 31st: sparkles from midnight. Tap → spooky *today*. Still sparkling.
  Tap → the trip countdown. Nothing pending → plain breathe.

  > **Drive it from the FORCED list, not from pressure.** Pressure is never
  > zero — that is the entire model — so "sparkle when pressure > 0" sparkles
  > permanently, and a light that is always on says nothing. It would be the
  > countdown-invisible-13-days-in-14 failure inverted: technically accurate,
  > practically useless.
  >
  > Forced items are certainties, so the sparkle becomes a promise the device
  > can always keep: *something is here, and tapping gets it.* An ordinary
  > Tuesday breathes plainly, which is what makes the 31st feel like something.

  Details to get right: the day rolls at midnight and the device must notice
  without a tap; forced state survives a reboot (the day marks are in NVS), so
  the sparkle resumes after a power cut; and it must **overlay** the breathe
  rather than replace it, or the device looks like it's still joining Wi-Fi.
- **#58 A sample-rate knob when building a pack** — the root profile keeps each
  cue at its *source* rate, so the pack currently ships eight cues at 44100 and
  the rest at 22050. Not a fault: the player calls
  `i2s_channel_reconfig_std_clock` per file and 44100 has been in production
  since 1.4.0. It's **waste** — roughly double the bytes for material that is
  mono, 64 kbps, and played through a small speaker.

  Add `-Rate` to `make-pack.ps1` / `build-audio.ps1`: default 22050, `source`
  to keep as-is, or any value. Two things to keep right:

  - **`cd/` stays pinned regardless.** Countdown clips splice together, and a
    mixed bank is the one place a rate change is audible.
  - **Downsample at encode, from the master** — never re-encode the shipped
    mp3. `assets\audio-src\` is the source of truth precisely so quality
    decisions can be remade rather than compounded.

  Storage isn't pressing (2.6 MB of a 9.9 MB partition), so this is about the
  download every device does, not the flash it sits in.
- **#57 Cue identity vs cue rendition — how a theme crosses a season** — the
  root `cues/` isn't a default, it's *a pack that happens to be unpacked at the
  root and given no name*. That's why "keep the caretaker's sounds all year"
  can't be expressed: the Disney cues aren't a layer, they're the floor.

  **Two axes are collapsed into one.** A set answers both "what does the
  countdown sound like" (bound to the **calendar** — a caretaker counting to
  Christmas is wrong) and "what do taps sound like" (bound to **taste**). Only
  the first is seasonal. Split them: an *occasion voice* (`cd/`, `Program/`)
  chosen by date, and a *cue pack* (`cues/`) chosen by the owner. A set may
  ship both; adopting one must not require the other. Root Disney becomes
  `packs/classic/` — a named pack that merely happens to be the default, which
  is what turns the Disney-ness from structural into a selection.

  ### The distinction that resolves the override tension

  - **Substitution** — your cue is replaced by a *different* sound. Overrides a
    choice.
  - **Rendition** — the *same id*, differently performed. Honours the choice
    and changes the costume.

  > **A seasonal pack may re-render any id you already chose. It may not
  > change which id plays.**

  Renditions can be automatic; substitutions need consent. Seasonal magic with
  nothing to configure, and no contradiction with "a stated preference is not a
  probability." `hide` remains the deliberate exception — a character refusing
  a cue outright — and a hidden cue falls to `chime`.

  **This needs no new mechanism.** Cues already merge per id, and bands store
  ids rather than paths (#17), so `sets/hallow/cues/be-our-guest.mp3` already
  makes a pinned band play *its own* cue in a Halloween costume every October,
  with no re-enrollment, ever. What's missing is only that nobody can see which
  ids exist to make renditions of.

  ### `chime` becomes the guaranteed floor

  Core space, a default animation, never hidden, never absent. Every
  unresolvable cue lands there. **This is what makes sparse packs safe** — a
  two-clip pack is legal because everything it doesn't answer has somewhere to
  go. Today `chime` is one of eight Disney-adjacent cues with no special
  status, and the silent-tap bug was a symptom of having no floor at all.

  ### A "nothing installed" prompt

  Core-only, like `welcome-magic` — a device with no packs is precisely the
  device with no theme to speak in. Say what to *do*, not what's wrong:
  *"I don't have any sounds yet. Visit magicmaker dot local to add some."*
  Same reasoning as `needhelp`: the device's only channel to a person is its
  voice.

  ### A registry of cue ids

  The genuinely new piece. A canonical list of what an id *means*, separate
  from what a pack fills it with:

  | id | role |
  |---|---|
  | `chime` | acknowledgment — **required**, the fallback for everything |
  | `greet` | arrival |
  | `farewell` | departure |
  | `flourish` | something bigger |

  Right now the vocabulary *is* the Disney filenames, so `be-our-guest` is at
  once an id, a piece of content, and a licence question. A registry lets a
  pack offer its `greet` without inheriting a Disney vocabulary, and gives the
  theming app the list to present: *here are the cues in use — make a
  Halloween rendition of any of them.* User-added ids stay first-class; they're
  simply not in the registry, and a pack can still re-render them by name.

  Watch: `operational` is both the boot prompt and an assignable cue, so it
  belongs in both lists or it vanishes from one.

  ### Resolution, and the rule underneath it

  > **The fallback is a play-time decision, never a stored one.**

  A band whose cue has gone missing keeps pointing at the missing id. Rewrite
  the record to the fallback and removing a theme **permanently destroys the
  enrollment** — reinstall Halloween in October and the band doesn't come back,
  because the device forgot what it was for. Resolve-at-play-time is how it
  works today and has to stay that way; it also makes the loss self-healing,
  with no re-tapping twelve cards.

  The test is **installed**, not *in season*:

  ```
  1. the band's pinned id, if the file exists   <- play it, even in July
  2. the active theme's declared default        (set.json "default")
  3. chime - the theme's rendition if it has one, else CORE
  4. any installed cue                           (with a warning)
  5. error - genuinely nothing installed
  ```

  **A theme declares its own fallback**, so a set that's mid-recording lands
  somewhere in character rather than somewhere neutral. Steps 2 and 3 are
  usually the same clip; the declaration exists so a theme can point elsewhere
  without renaming. Step 3 needs no special-casing — `chime` merges per id like
  any cue, so the theme's rendition is found automatically.

  **Declared, not random** — an earlier draft drew randomly from the active
  theme's cues. Deterministic is better: *a random fallback disguises the
  fault, a deterministic one makes it legible.* Twelve broken bands each
  playing something different looks like variety; twelve all playing the creak
  is noticed in three taps. Fallback is a fault path, and unpredictability
  there costs more than it buys.

  > **The floor must survive a pack.** `assets_sync_pack` removes files absent
  > from the manifest, so a core `chime` shipped as a synced asset can be
  > *deleted by a pack* — quietly, leaving a device that is fine until the day
  > something first falls back. Core chime belongs in the firmware image, or on
  > an explicit never-remove list. A floor that a download can take away is not
  > a floor.

  **Step 1 in July is deliberate.** An assigned creaking door is a stated
  preference and the season must not silently overrule it — the countdown-Off
  principle again. Seasonality governs the default, not what an explicit choice
  may do. It is also the only version of "let me keep the caretaker all year"
  that needs no new mechanism.

  **Step 2 replaces today's behaviour**, which draws randomly across everything
  installed and so can answer a missing Halloween cue with Star Tours in
  mid-October. Scoping the draw to the active theme keeps the moment in one
  world.

  Consequence to accept: a band in fallback is unpredictable and never says
  why. That's the price of "wrong sound beats no sound", and the fix belongs in
  the **web page** — show the band as *"assigned to `creak`, not installed"* —
  not in the audio, where it would be announced on every tap.

  ### Naming: reserve `chime`, defer the rest

  A vocabulary exists to let packs interchange, and there is currently **one
  pack**. Any role list written today would be derived from the Disney clips,
  so it would fit Disney and pinch everything else — `be-our-guest` is content,
  not a role, and the mapping exercise needs a second real pack to map against.
  The caretaker is that pack and is nearly here.

  Deferring is cheap because the retrofit is additive — a pack adopts roles
  with a block in `set.json`:

  ```json
  "roles": { "greet": "be-our-guest", "chime": "chime" }
  ```

  No files renamed, no band re-enrolled: a role is an **alias to** an id, not a
  replacement for one, so one clip serves both its content name and its role.
  Deciding later costs a JSON block; deciding now and being wrong costs
  renaming content that people have already assigned to cards.

  So: reserve **`chime`** now — the fallback chain depends on it and it is
  unambiguously a role — and settle the rest once the caretaker exists and the
  overlap can be read off two real lists instead of guessed from one.
- **#56 Number clips can't have takes; everything else can** — `put_count()`
  appends one fixed filename per number, so `d1-2.mp3` is silently ignored,
  while `lead`, `tail`, `cheeky`, `today`, `preamble` and every cue already
  draw from a pool via `audio_pick_variant()`.

  That makes numbers the one exception to an otherwise uniform rule — **every
  id is a pool; one file is a pool of one** — and it's the wrong exception to
  have. Numbers are the most-repeated clips in the set: a single `d3` is heard
  every time the count lands on three days, forever, while the framing around
  it varies.

  The change is small: `put_count` calls `put_random_slot` instead of `put`.
  Worth deciding whether numbers get a no-repeat slot like `lead`/`tail` — I'd
  say no. `s_last` has three slots and the record packs two into an `int16_t`;
  spending that on a clip you hear once a day, versus lead/tail which appear in
  every single countdown, is a poor trade. Uniform random is fine here.

  Do it **before** the theming app ships, so the app can assume pools
  everywhere rather than special-casing numbers and then unlearning it.
- **#55 A local page for cutting a take into a set** — runs in a browser on the
  workbench, never on the device. Successor to
  [assets/countdown-split/split.html](../assets/countdown-split/split.html),
  which already does the decode-and-split part.

  The workflow it should replace: record one take of the caretaker reading
  *one, two, three … thirteen*, and end up with `d1.mp3` … `d13.mp3` named to
  the layout, without hand-cutting thirteen files.

  1. **Drop a file in.** Web Audio decodes it, silence detection proposes cuts,
     the waveform shows where they landed.
  2. **Fix the cuts by hand — this is the part that has to be good.** Silence
     detection is reliably *almost* right: it splits inside a held word, or
     runs two short ones together. So **join two adjacent clips** and **split
     one clip at a point you pick** are not polish, they're the feature. Every
     take will need a few.
  3. **Drag pills into slots.** The set's required clips are the slots —
     `d1`–`d13`, `w1`–`w4`, `and`, plus framing — read from `set.json`, so the
     page knows what a complete set is and shows what's still missing. Dropping
     a pill in a slot *is* the naming step. Recording a theme means 18 clips
     and the failure mode is finding the gap in December.
  4. **Save** straight into the set folder via the File System Access API — no
     server, no upload.

  Decide early: browsers **decode** MP3 but don't **encode** it. Either the
  page writes WAV and something else converts, or it carries an encoder as
  WASM. That choice decides whether this stays one file you double-click or
  becomes a small project with a build, and the first is worth a lot here.

  Not on the gift's critical path — it's a tool for making the packs, and the
  packs can be made without it, just slowly.
- **#15 Cheeky as a parenthetical** — play the band's own sound after it

## Interface and odds and ends

- **#18** Make it obvious which card was tapped last; let any card be forced
- **#26** Show variant count; let a band play its variants in order
- **#11** Separate idle and animation brightness
- **#25** Unlock setup actions over the LAN with a button press, no AP mode
- **#23** Publish the generation scripts as the shareable artifact, not the audio
- **#20** Investigate NFC push to a phone tapped on the reader

---

## Done, and worth remembering why

- **#39 Signed OTA at the manifest layer** — not the image, because IDF's
  built-in signing hooks `esp_ota_end()` and would have caught the AP upload
  too, destroying the recovery rail. Signing the *hash* keeps the manifest
  editable. Unsigned is refused, not warned about: a check you can skip by
  omitting a field is not a check.
- **#17 Stored-data compatibility** — `nvs_get_blob` returns `INVALID_LENGTH` on
  any size mismatch, and the caller turned that into "not enrolled". One added
  field would have un-enrolled every band in the house, silently.
- **#33 / #34 Split bank, `include` sub-packs** — whichever directory answers
  for a name owns the *whole family*, or a birthday countdown would occasionally
  close with a Disney line at random.
- **#6 / #22 Filesystem-discovered sounds**, **#32 three mDNS names**,
  **#27 no-repeat countdown**, **#13 fade-out**, **#8 gapless MP3**,
  **#28 (resolved) audio ripple was Wi-Fi TX on a weak supply — use a real PSU**
