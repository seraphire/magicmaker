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

- **#94 Before any public release: a chime we may publish, and one real run of
  the release checks.** `claude/upgrade-safety` compiles a few must-have clips
  into the firmware (`firmware/main/embedded/`) so a device with missing audio
  still speaks. One of them is `chime.mp3`, which is the Adafruit-sourced chime
  SHIPPING.md classes as *sampled* - and the firmware binary is a PUBLIC GitHub
  release asset. Replace it with a chime of our own (Made, not Sampled) before
  cutting a release from that branch. Same pass: check the ElevenLabs prompts
  embedded beside it were generated on the paid plan. Also run `tools/release.ps1`
  once for real (on the Windows box, `-WhatIf` or a bench target): its new
  safety checks (test hook, PSRAM/rollback, 1.5.0 manifest limits) were written
  where no PowerShell exists and have never executed.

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
  [audio-selection.md](audio-selection.md).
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
  [audio-selection.md](audio-selection.md).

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

- **#71 Say their name.** A vocative clip spliced in after the preamble —
  `[preamble] [name] [lead] <count> [tail]`. One recording per person that
  composes with every phrase ever written, where a name *inside* a sentence
  needs that sentence re-recorded per child.

  **The person is a separate vector from the card label.** A label says what
  the card is ("Joe's MagicBand", "utility card"); a person says who it is for.
  Many cards map to one person, plenty of cards map to none, and the vocabulary
  isn't only names — "big guy", "bro", "sis", "mom". An earlier draft of this
  item proposed slugging the label, which conflates the two and mangles
  anything with an apostrophe.

  Storage costs nothing: [bands.h](../firmware/main/bands.h) already keeps
  friendly names in their own NVS namespace outside `entry_t`, so the person is
  a second key there and `entry_t`'s 15 bytes of headroom stay unspent.

  **Layout: `cd/names/joe`**, shared across every occasion, with
  `cd/sets/<set>/names/joe` available as an override. This needs no resolution
  change — `cd_logical()` builds `sets/%s/%s`, so a name containing a slash
  already works, and `split_logical()` pools `names/joe-1` correctly.

  The directory earns its place for a reason that isn't tidiness. **A pack can
  ship a catalogue of hundreds of names and the device should pull only the ones
  registered on it.** That's the one genuinely new mechanism here: manifest
  entries fetched *on demand* rather than synced wholesale — the same machinery
  a future "download the Christmas set in December" wants. Note that
  `assets.c:353` only deletes what an explicit `remove` list names, so a
  catalogue makes it possible to accumulate orphans; on-demand fetch wants a
  matching sweep.

  Full design, including the recording economics:
  [personalization.md](personalization.md).

- **#73 A personal layer for sounds you recorded yourself.** Not "attach a
  personal cue to a theme" — that puts your recording inside a bundle a pack
  update can replace, and inside something that might later be shared.

  Instead, one more layer above the theme, which `sounds_init()` is already
  shaped for:

  ```
  mine/sets/<theme>/cues/<id>   yours, only while that theme is active
  mine/cues/<id>                yours, always
  sets/<theme>/cues/<id>        the pack's rendition
  cues/<id>                     core
  ```

  **Two personal levels, because there are two different wishes.** *"My chime,
  always"* is `mine/cues/`. *"I like this Christmas pack but not its chime"* is
  `mine/sets/xmas/cues/` — and without the second, the only way to get it is to
  edit somebody else's pack.

  Keep `sets/` in the path rather than `mine/xmas/cues/`. It makes the personal
  tree **structurally identical to a pack tree**, so `make-pack.ps1`, the
  splitter and every path helper work on it unchanged — a personal layer is just
  a pack you happen to host in a folder instead of on a URL. Dropping `sets/`
  saves five characters and buys a second layout to support forever.

  ### And that means it holds recordings, not just cues

  A pack tree has `cd/` as well as `cues/`, so the personal layer does too — and
  that turns out to be where anything you record yourself belongs:

  ```
  mine/cd/names/gran.mp3            a name nobody pre-generated
  mine/sets/xmas/cd/tail-1.mp3      your own closer for somebody's pack
  mine/cd/names/joe-poss.mp3        a better take than the one you shipped
  ```

  This is the other half of #71. The catalogue covers common names cheaply and
  on demand; `mine/cd/names/` covers **the ones nobody will ever pre-generate** —
  an unusual spelling, a nickname, a grandmother. Neither alone is enough: a
  catalogue cannot anticipate every household, and recording every name by hand
  is the thing the catalogue exists to avoid.

  So `cd_logical()` gains the same two entries at the top of its search path
  that `sounds_init()` does:

  ```
  mine/sets/<theme>/cd/<name>
  mine/cd/<name>
  sets/<theme>/cd/<name>          } today's path, unchanged
  cd/<name>                       }
  ```

  Four lines in one function, and every family — names, tails, numbers, the
  lot — becomes something an owner can override without touching anybody's
  pack.

  Three things fall out at no extra cost. Your recording overrides **any**
  theme without editing that theme. A pack update cannot clobber it, because
  nothing in a pack writes there. And it is structurally unpublishable — it
  belongs to no bundle, so no `-Source` tree sweeps it up.

  It also answers something the current model cannot: *I like this Christmas
  pack but not one of its sounds.* Today that requires editing the pack.

  **Not needed for the base state** — the shipped cues cover a device out of
  the box, and a brand-new sound with its own id needs none of this; it is just
  a cue. This is only for re-dressing an id somebody else supplied.

  Distinct from the *personal audio* provenance class in SHIPPING, which is
  about what may be published. This is about resolution order. They meet at the
  fact that neither ever ships.

  > **Correction to the claim above:** "a pack cannot clobber it" is only true
  > if the device enforces it. Nothing stops a manifest listing `mine/...`, and
  > a pack that did would silently overwrite somebody's own recordings — the
  > worst possible thing to lose, because they cannot be re-downloaded from
  > anywhere. **`mine/` must be writable only by a source the owner marked as
  > theirs**, and refused from every other. Same shape as `assets.c`'s existing
  > refusal to remove anything under `sys/`: a narrow, stated exception in the
  > one place a network-supplied path could do real damage.
  >
  > **Second correction, 21 Aug:** the line above used to cite that refusal as
  > covering `chime` *and `Program/`*. `is_protected()` covers `sys/` and `my/`
  > only — `Program/` was never in it. And the shape this entry wants to borrow
  > is only half built: `is_protected()` is consulted on the **remove** path
  > (`assets.c:535`) and in `audit` (`:839`), and **nowhere on the write path**,
  > so a manifest listing `my/name/joe.mp3` in `files[]` still overwrites a
  > household recording today. That is exactly the hazard this entry names, and
  > it remains open. See `docs/upgrade-staging.md` §3.6.

- **#87 Two places discard a `put_random` return where the comment beside them promises all-or-nothing.**
  Found 22 Aug by an independent port of `docs/audio-rules.md` §4–5 — the
  implementer asked whether `put_count()` gates on `have()` or on the draw, and
  reading the source to answer it turned up that **the two branches of the same
  function disagree**. Latent today, silent when it fires.

  ```c
  // baked tier loop - gated on the DRAW. Correct.
  if (put_random(paths, n, max, baked)) return true;      // fails => step coarser

  // compound branch - gated on have(), ALL THREE RETURNS DISCARDED
  if (have(wk) && have(dy) && *n + 3 <= max) {
      put_random(paths, n, max, wk);
      put_random(paths, n, max, "and");
      put_random(paths, n, max, dy);
      return true;                                        // true regardless
  }
  ```

  The comment directly above the compound branch states the intended rule:
  *"Needs `and` plus both parts, and emits nothing unless all three resolve —
  half a compound phrase is worse than the simple one it replaced."* **The code
  is best-effort; the comment describes all-or-nothing.**

  **Second instance, same class** (`countdown.c:744`):

  ```c
  if (have("after-howto") && chance(25)) put_random(paths, &n, max, "after-howto");
  else if (!put_random(paths, &n, max, "after")) return 0;
  ```

  `have()` true, the 25% lands, the draw fails silently, and `after` is never
  reached — so the reader emits **a preamble and nothing else**, one time in
  four. This appears to be the only reachable route to the A10 abandon case.

  **What makes it fire: `have()` is presence, the draw is playability, and they
  are not the same test.** `have()` succeeds when `audio_variants()` enumerates
  at least one member. The draw additionally has to resolve the canonical
  filename and find it non-empty. Two documented ways to satisfy the first and
  fail the second, both in `audio-rules.md` §1.3 and §8:

  - a **zero-padded** variant — `d16-007.mp3` enumerates as variant 7, and the
    draw reconstructs `d16-7.mp3` with `%u`, which does not exist
  - a **zero-byte** file — counted by the enumerator, treated as absent by the
    player (`audio.c:553`)

  **Not reachable in today's tree** — the U-family fires nowhere against
  `data/`, so no pool is currently present-but-unplayable. That is what makes
  this latent rather than live, and it is also why it has never been heard.

  **Consequences when it does fire, both silent:**

  | where | what the reader says |
  |---|---|
  | compound, `wk` or `dy` unplayable | *"…and two days"* — half a phrase, and no coarser tier is tried |
  | `after-howto` unplayable | a preamble alone, 25% of taps |

  **Fix:** honour the returns. The compound branch should rewind and fall
  through to the tier loop rather than return true; `after-howto` should fall
  through to `after` rather than consume the branch. Both are the shape already
  used correctly elsewhere in the same file — `put_owners_poss()` and the
  personal closer both capture `int before = *n` and rewind.

  > **The general lesson, worth more than the two fixes.** This file is unusually
  > well commented, and that is exactly what hid it: the comment asserted the
  > invariant so clearly that nobody checked the lines beneath it. **A port
  > written from the comments would be right and the firmware wrong.** Model the
  > code, not the prose — and where a comment states an invariant, that is a
  > place to go and verify rather than a reason not to.

- **#86 Split the feed into two documents: one that publishes a theme, one that administers the device.**
  Proposed 22 Aug, while asking whether "management feed" and "media feed" were
  two things. They are — but not the two the current schema describes. **v3
  shape; nothing here is v2 work.**

  **Today there is one document and two `kind`s.** A `public` feed and a
  `manage` feed share a schema; the device simply ignores `people[]` on a
  public one. The trust boundary is therefore *honoured*, not *structural* —
  which is the same weakness #78 exists to complain about: a rule written in a
  document instead of enforced by the thing that reads it.

  **The proposal:**

  | | Thematic document | Management document |
  |---|---|---|
  | carries | the pack: sounds, themes, cue and asset URLs, and the names the voice **can pronounce** | `people[]`, dates, events, and which theme each event uses |
  | published | at an unguessable URL, not broadcast | private, maintained by the household |
  | author | whoever made the voice — possibly a stranger | the household |
  | occasions | allowed, but **never with celebrants** | with celebrants |

  **One URL on the device.** The management document is the only thing seeded;
  everything else is discovered from it. Today a device carries `assets_url`
  per channel *and* a feed subscription list. This collapses both to one thing
  to type, to seed, and to get right — which matters most for a device that
  ships to a house nobody can visit.

  > **The invariant that makes the split safe: a thematic document may carry
  > occasions but MUST NOT carry celebrants.** Halloween belongs to nobody.
  > This is schema-enforceable, and it is what lets the split survive the
  > argument the spec already makes against splitting.

  **That argument, and why this cuts elsewhere.** `feed-format.md:364` says
  `people[]` and `occasions[]` are *"one document because they are one act of
  administration, and splitting them would let a device hold celebrants naming
  people from a roster it had not fetched yet."* That is correct and it kills
  "people here, occasions there". **This seam is publishing vs administration**,
  and celebrants stay with the roster on the management side, so the objection
  does not apply. `feed-format.md:364` should cross-reference this entry, or the
  next reader will think it was already settled.

  **The pack is a pronunciation bank, not a roster.** `joe-1.mp3` publishes
  "this voice can say the name Joe" — not "Joe lives here". The private fact is
  the association, and that is on the management side. So a pack should ship
  names **generously**: more names means more households it serves, and
  `somebody-poss` (#80) catches the rest. No audio has to move for this split.

  **A new check falls out of it, and it is worth having.** The roster and the
  pack's name capability are two different lists, and the join between them
  decides whether the device says "Joe's birthday" or "somebody's birthday".
  Today that is discoverable only by listening. With the pack advertising what
  it can pronounce, an authoring tool can report it before anything ships — and
  report it correctly, as a **join with two valid answers** (record the name, or
  accept the anonymous form), rather than as a defect in either document.

  **Names are fetched selectively, and that is forced by a real ceiling — not
  chosen.** A pack's name space is a *pronunciation bank* and may hold hundreds
  of recordings; a household uses a handful. It cannot simply all be synced:
  `installed.json` is capped at `INSTALLED_MAX` 24,576 bytes and costs ~92.5
  bytes per entry (measured 20 Aug: 15,448 bytes for 167 files), so a device
  can track roughly **265 files in total**. The pack published on 22 Aug is
  already 172 of them — 65% of the ceiling, about 27 files below the warn line.
  **One hundred names in two forms is 200 files and would exceed it on its
  own.**

  This is why the names belong in their own document that the device draws
  from rather than mirrors. It works because `installed.json` records *"path →
  sha256 we currently have"* — what is on disk, not what a manifest offers — so
  a pack may advertise five hundred names and a device that needs eight tracks
  eight.

  > The failure mode is survivable but not free, and worth knowing before
  > designing against the ceiling. Since 20 Aug an oversize record degrades to
  > keeping the pack version and dropping the per-file entries, so a sync costs
  > a full hash pass rather than losing track of what was applied. Before that
  > fix, one byte over read back as "nothing is installed" — silently, and
  > self-perpetuating, because the empty record meant the short-circuit never
  > fired and the whole bank was re-hashed and rewritten every six hours.

  **What it changes:** `assets_url` stops being device configuration and becomes
  something the management document supplies. That is `packs[]` promoted from a
  section to a document, so it lands on **#61** (post-v2, multi-source packs)
  and on **E7**, the declarative feed. It also supersedes the "third feed kind"
  question closed on 22 Aug: a third kind was wanted because one document does
  two jobs, and this removes the reason rather than adding the kind.

- **#85 The gift is owed a retirement it cannot receive until it is on v2.**
  Opened 22 Aug, at the moment the additive pack was published. This is a
  TRACKING entry: no work to do on it, a dependency to remember.

  Pack **`2e00e85eee3f`** went live that evening — additive, `requires_fw 1.3.0`,
  **no `remove[]`**. It carries the trimmed sung day-of bed and the whole tree at
  32k, and a 1.5.0 device takes it happily because replacing a file at the same
  path retires nothing.

  What it does **not** carry is the retirement of
  `pak/1/set/2/preamble-full.mp3` — 246,848 bytes that no code path can reach
  (see #79). It is still resident on the gift and will stay there.

  **Why it could not go in this pack.** `make-pack.ps1` refuses a retiring pack
  at `RequiresFw 1.3.0`, and it is right to. Raising the floor to 1.6.0 to allow
  the removal would make the gift **defer the entire pack** — leaving it to pull
  2.4 MB over the air in someone else's house, which is the exact failure the
  staging plan exists to prevent. Content now beat 246 KB later.

  **The dependency, stated plainly:**

  > **The gift must reach v2 before `preamble-full` can be retired**, because
  > only firmware that can be told to let go will let go. When that release
  > lands, publish with `-Remove pak/1/set/2/preamble-full.mp3` and keep the
  > entry listed until every device has synced at least once.

  Nothing breaks while this is outstanding. The file is inert — three
  independent reasons it can never play are recorded in #79 — so the whole cost
  is 246,848 bytes of flash on one device. It is on this list so that the v2
  release does not ship without somebody remembering it was waiting.

- **#84 A generic line has to be re-recorded for every theme, because a pack has nowhere to keep a shared one.**
  **DONE 4 Sep 2026** — `cd_logical()` searches three tiers, the middle one
  being the speaking pack's `common/`, and `$MAP` deploys it. Ten selftest
  checks assert the order; `selftest` 107/107 on magic2. The clips that were
  unreachable are reachable: the Caretaker counts in his own voice.

  **What shipped is the masking form, not the weighted union.** The theme's
  pool still wins outright when it has the id; `common/` answers only when the
  theme has nothing. That fixes every case on the critical path, because the
  case that hurt had an EMPTY theme pool — his sets carry no numbers at all, so
  union and masking are indistinguishable there. Mixing the two pools 3:1 is
  now **#90**, along with the two changes it needs and this one did not.

  > **Also specified as `docs/audio-rules.md` §9**, whose §9.2 is now built and
  > whose §9.3 is not. Same proposal, two documents. Change both or neither.

  Found 21–22 Aug, while writing the session-5 recording script and noticing
  that its group D was five clips of work to make *one* theme behave the way
  another already does. Verified against `countdown.c`, `build-audio.ps1` and
  the built pack.

  **The symptom first.** `themes/birthday/` has **no `tail-N` at all**;
  `themes/trip/` has thirteen. So an unowned birthday says the number and then
  stops. The personal closer is gated on there being an owner —

  ```c
  bool personal = false;
  if (s_owner[0] && !(mile && chance(50))) {      // countdown.c:845
  ```

  — and with no owner the whole block is skipped, so it falls through to
  `countdown.c:861`, which draws from a `tail` pool that set/2 does not have.
  Nothing lands after the count.

  **And it is worse than one missing pool.** `docs/v2-completion-plan.md` §5
  records that the `anniv` set has **no clips in any pack**. A new theme cannot
  exist today without a full recording session — most of it spent re-reading
  words that are not specific to the occasion at all. *"to go!"*, *"left to
  go!"*, *"and counting!"* are the same sentence in a trip, a birthday and an
  anniversary, and there is nowhere to say so.

  **Half the mechanism already exists.** `cd_logical()` (`countdown.c:144`)
  searches `<setdir>/<name>` and then `/spiffs/sys/num/<name>` for **every**
  pool id, not just numbers — so a shared clip in the floor would already
  resolve for a theme that lacks its own. The open question is not *whether*
  a shared tier works. It is *where the shared bank lives.*

  **Not in `sys/`, and `cd_name()` already argues why:**

  > *"a Cake Fairy birthday that borrows one word from a different speaker
  > mixes two people inside one sentence. You find that by listening, which is
  > the worst way to find anything. A missing character rendition should fall
  > back to the shared bank, not to a different speaker."*
  > — `countdown.c`, the header comment above `cd_name()` at `:222`

  `sys/` is the **floor**: shared across every pack, and shipped in the
  LittleFS **image** — `countdown.c:22` says it outright, *"the counting bank,
  shipped in the image"*. Put one pack's generic tails there and two things
  break at once. Every *other* pack's themes start borrowing Walter's voice
  mid-sentence, which is exactly the crossing the comment above forbids; and
  adding a tail becomes a firmware image update instead of an ordinary pack
  update.

  **The right home is pack-level — and the pattern is already committed to.**
  `cd_name()` resolves a name through four tiers and ends at
  `pak/<n>/name/<id>`: a **pack-scoped bank, shared across that pack's themes,
  in that pack's own voice.** `common/` is that same shape applied to framing
  clips instead of to people. It ships in an ordinary pack.

  | tier | holds | example |
  |---|---|---|
  | `<setdir>/<name>` | this theme's own reading | `pak/1/set/2/tail-you-1` |
  | `pak/<n>/common/<name>` | **new** — this pack, every theme, one voice | `pak/1/common/tail-3` |
  | `sys/num/<name>` | the floor, every pack | `sys/num/until-1` |

  Resolution order: `<setdir>/<name>` → `pak/<n>/common/<name>` →
  `sys/num/<name>`. Specificity first, which is the rule `cd_logical()` already
  states at its own header — *only specificity earns precedence*, and being in
  the image makes `sys/` the most **reliable** source rather than the most
  specific one.

  **Mix, don't mask.** `cd_logical()` is first-hit-wins, so a theme holding a
  single clip of its own would make the whole shared bank invisible to it. The
  goal is the opposite: **favour the theme's reading, but still mix the shared
  ones in**, so variety grows for every theme without anybody re-recording. A
  weighted tier pick, in the idiom this file already speaks — sketch, not a
  patch:

  ```c
  // the theme's own reading most of the time, the pack's shared bank the rest
  bool use_common = have_common && (!have_theme || !chance(70));
  ```

  `countdown.c` already spends `chance(35)` on the lead (`:793`) and
  `chance(85)` on the tail (`:861`), so a percentage is the house unit here and
  the change needs no new vocabulary.

  > **The wrinkle that must be designed around rather than discovered.**
  > `put_random_slot()` (`countdown.c:286`) stores the chosen variant
  > **number** in `s_last[slot]` for no-repeat — *"the variant NUMBER, not a
  > position in the list"* — and that number is **persisted**, packed with the
  > other slot into one `int16_t` by `seen_load()`/`seen_store()`
  > (`countdown.c:378–386`). Union two directories and "variant 2" stops being
  > an answer: the theme's take 2, or `common/`'s? The device would then
  > silently avoid the wrong clip, and the only symptom is one clip that never
  > plays — **findable by listening**, which is precisely the failure mode the
  > `cd_name()` comment above exists to prevent.
  >
  > **Fix:** tag the tier in the top bit — `0x80 | n` means `common/`. Seven
  > bits leaves 127 variants per pool against an `AUDIO_VARIANT_MAX` of 32
  > (`audio.h:55`), and the **stored format does not change size**, so there is
  > no record migration and no v2 upgrade step. Decide it now; it is invisible
  > until it is wrong.

  **The `$MAP` row is trivial**, `common/` being a peer of `names/` rather than
  a theme — which is the load-bearing detail, because a directory under
  `themes/` is expanded by `ExpandRow` into a set and looked up in `$SETNUM`,
  which knows only `trip` and `birthday` (see **#81**):

  ```powershell
  @{ Pack = 'walt-imagineering'; From = 'common'; Pub = 'common'; Dep = 'pak/#/common'; Profile = 'count' }
  ```

  `build-audio.ps1` already explains the precedent in its own header: *"names/
  sits at the root as a peer of sets/, not under sys/. It is pack content, not
  the floor."* `common/` is pack content for the same reason and belongs beside
  it.

  **The payoff.** Group D of the session-5 script stops being *"five birthday
  tails"* and becomes *"five Walter tails"*, serving trip, birthday and
  anniversary at once. And `anniv` becomes viable for the first time: a new
  theme then needs only the lines that are genuinely distinctive to it, with
  the framing already recorded. Every theme after the first gets cheaper — the
  same trade the guaranteed floor (#57) bought for packs, one layer down.

- **#83 The web page cannot assign a person to a card at the moment you add it.**
  Found 21 Aug, by trying to do exactly that. `www/index.html`.

  The **"New band scanned"** box offers three fields — Name, Sound, Countdown —
  and calls `save(uid, name, sound, cdmode)`. There is no person field. Every
  *existing* band in the grid below renders `For: <person dropdown>` and posts
  `/api/band {uid, person}` on change, so the capability is there; it is simply
  absent from the one moment somebody knows whose band it is, because they are
  holding it. The workaround is to save the band first and then set the person
  from its card, which is not discoverable.

  **Fix:** add `'<label>For</label>'+persSel('')` to the new-band box, read
  `.psel` in the `.go` handler, and give `save()` an optional fifth argument.
  `persSel()` already exists and builds the dropdown from `window.MM_PEOPLE`.

  > **The subtlety that makes this more than a five-line change:** `save()` is
  > shared. `person` must go into the payload only when actually supplied —
  > posting `person: undefined` from another caller would read as an explicit
  > clear, and **absent must mean leave alone**. That rule has been broken four
  > times in this project already. Optional-and-omitted, not defaulted.

  Only lands on a reflash, or on an OTA release cut with
  `-Assets www/index.html` — which plan §6 warns must not be forgotten anyway.

- **#82 The player logs the wrong bitrate for 32k files — NOT A BUG. Closed.**
  Recorded so nobody investigates it twice. Found 21 Aug; it cost an hour.

  Every 32 kbps file reports as **56 kbps**; 64 kbps files report correctly.
  Reproduced across three profiles (`count`, `speech`, and a `sys/prompt`), so
  it tracks the rate rather than the folder.

  It is not the decoder and it is not the files. `audio.c:487` prints
  `fi.bitrate` from `MP3GetLastFrameInfo()`, which truthfully describes **the
  frame it just decoded** — and the first frame of an ffmpeg MP3 is the
  `Info`/Xing CBR tag, not audio:

  ```
  today-1.mp3       offset 45   56 kbps  182 bytes  Info   <- header frame
                    offset 227  32 kbps  104 bytes  audio
  be-our-guest.mp3  offset 45   64 kbps  208 bytes  Info
                    offset 253  64 kbps  208 bytes  audio
  ```

  The tag needs roughly 150 bytes. A 32 kbps LSF frame at 22050 Hz is 104
  bytes — too small — so the encoder raises the header frame to 56 kbps to fit
  it. At 64 kbps the frame is already 208 bytes, so nothing is raised and the
  discrepancy never appears. Frame bodies are uniformly 104/105 bytes, which is
  exactly 32 kbps CBR; the audio is what it claims to be.

  > **Two wrong theories were entertained before the frames were read**, both
  > plausible and both dead: that Helix indexed the MPEG-1 bitrate table with an
  > MPEG-2 index (predicts 56 for 32k — correct — but 112 for 64k, which does
  > not happen), and that the build was emitting VBR. `mp3tabs.c` carries the
  > right table, and the frame sizes are uniform. **Reading four bytes of header
  > settled in one step what two hours of inference could not**, and the header
  > has to be found *after* the ID3v2 tag or the scan lands on a false sync —
  > which is what produced the third wrong answer.

  Worth fixing only cosmetically, if ever: report from a later frame, or derive
  the rate from size and duration. The log is not lying; it is answering a
  narrower question than the reader assumes.

- **#81 The pack tree has nowhere to say "this is source, not delivery".**
  Found 21 Aug, immediately after #80, while deciding where the full-length
  original of a trimmed bed should live. Verified against `build-audio.ps1`.

  Tonight `preamble-full` had to be **moved out of the pack entirely** — to
  `raw/projects/music/birthday-preamble-full.mp3` — to stop it shipping. That
  works and it is wrong: the file is the origin of `themes/birthday/preamble.mp3`
  (correlation **0.980**), and nothing at either location now records that.
  Exile is not the same as provenance.

  **The build is already a whitelist, so the fix is a convention, not code.**
  `build-audio.ps1` iterates `$MAP` rows and reads only the folders they name;
  it never walks the pack looking for content. A folder no row matches is
  invisible today.

  ```
  walt-imagineering/_source/     safe - no From row matches
  themes/birthday/_source/       safe - PickSources is -File, NOT -Recurse
  themes/_source/                SHIPS - see below
  ```

  **`themes/_source/` is a live footgun and it is the obvious place to reach
  for.** `ExpandRow` turns *every* directory under `themes/` into a map row —
  `Get-ChildItem $base -Directory` with no filter — so it would be built as a
  set, given a `pak/#/set/@` destination, and looked up in `$SETNUM`, which
  knows only `trip = 1` and `birthday = 2`.

  **Fix:** adopt `_source/` in the **leaf** folder, beside the clip it is the
  origin of. Then make the safety declared rather than incidental, because today
  it rests on two undocumented implementation details — the whitelist, and
  `PickSources` happening not to recurse. Add `-Recurse` some day for an
  unrelated reason and every `_source/` silently starts shipping:

  ```powershell
  Get-ChildItem $base -Directory | Where-Object { $_.Name -notlike '_*' } | ForEach-Object {
  ```

  plus a line in the header block next to `SOURCE / PUBLISHED / DEPLOYED`, which
  is where somebody looks.

  **Then narrow `raw/`.** It is 52 MB against `data/`'s 14 MB, it is in git (so
  its job as a safety snapshot is already done, with history), and
  `raw/default/cd/names/` is **byte-identical** to
  `data/packs/walt-imagineering/names/` — all 26 files — and `raw/` is the
  *newer* copy (Aug 15 against Aug 12), so it was snapshotted from the pack
  rather than feeding it.

  > **This duplication has already cost something.** On 21 Aug it contributed to
  > handing over `Morning_of_the_Ascent.mp3` as "the original behind set/2's
  > day-of bed". It is not the original of anything. Two trees presenting copies
  > with equal authority is what made that plausible.

  The rule that makes each file decidable:

  > **`_source/` holds the origin of a specific delivered clip. `raw/` holds
  > material that is not the origin of anything yet.**

  | File | Belongs | Evidence |
  |---|---|---|
  | `birthday-preamble-full.mp3` | `themes/birthday/_source/` | origin of `preamble.mp3`, 0.980 |
  | `First_Light_Departure.mp3` | `themes/trip/_source/` | origin of trip `preamble`, 0.989 |
  | `Morning_of_the_Ascent.mp3` | stays in `raw/` | matches no shipped clip, at any offset |
  | `source.aup3`, `sampled-originals/` | stays in `raw/` | genuine raw material |
  | `raw/default/cd/names/`, `raw/default/cd/sets/` | delete | identical mirrors; git holds the history |

  Deleting those mirrors removes 26 name clips and every set copy, so it wants
  saying out loud rather than inferring — but it is the step that closes the
  trap rather than merely labelling it.

- **#80 On the day itself, the countdown cannot choose its grammatical person.**
  Found 21 Aug on hardware, by tapping an unowned band at a birthday that was
  HAPPENING NOW. Verified against `countdown.c` and the recorded banks.

  On day 0 and day 1 the sentence is a single clip and nothing can adjust it:

  ```c
  if (days == 0) {
      anim = ANIM_FIREWORKS;
      if (!put_random(paths, &n, max, "today")) return 0;
      full_line = true;
  }
  ```

  `today`/`tomorrow` are *complete announcements* and deliberately take no
  closer — the rule that stopped "Today to go!". The only thing that varies by
  person is the vocative at `countdown.c:628`, under `if (second)`. After that
  the recorded sentence plays as-is.

  **So whatever person is baked into the clip is what everyone hears.** The trip
  set is safe because its lines are genuinely neutral — *"Today's the day! We're
  going to Disney!"* is right for anybody (`audio-script.md:373`). A birthday is
  not: set/2's `today-1/2` are second person, so on the morning of Joe's
  birthday **Sam taps her band and hears "today's the day, it's *your*
  birthday"**. Wrong person, on the one day that matters most, in someone else's
  house — and it is the feature v2 exists for.

  **The ladder to mirror is already in this file**, documented for the counted
  case at `countdown.c:754`:

  ```
  2nd  <count> [tail-you]                    one breath, preferred
  2nd  <count> [until] [your] [tail-poss]    constructed fallback
  3rd  <count> [until] [joe-poss] [tail-poss]
  ```

  Applied to day 0/1, every rung falling through to `[today]` — so **a set that
  records nothing new behaves exactly as it does now**, the same property the
  `during` to `today` fallback already relies on:

  | Case | Chain |
  |---|---|
  | 2nd, celebrant taps | `[today-you]` |
  | 2nd, constructed | `[today-open] [your] [tail-poss]` |
  | 3rd, named owner | `[today-open] [owners-poss] [tail-poss]` |
  | no owner | `[today-open] [somebody-poss] [tail-poss]` |
  | last resort | `[today]` |

  Use `put_owners_poss()` (`countdown.c:504`) for the third-person name, not a
  single clip: it already handles the group name and the conjoined *"Joe and
  Sam's"*, where English inflects only the last name. The connectors exist
  and are shared — `sys/num/until-{1,2}`, `sys/num/your-{1,2}`, `sys/num/and` —
  and `variant_of()` rejects non-digit suffixes, so `today-you` and `today-open`
  are clean families that cannot be mistaken for takes of `today`.

  **`somebody-poss` earns more than the no-owner case.** If an occasion *has* an
  owner but that person has no recorded name, `put_name()` fails and the whole
  personal closer collapses — and that is the default for anyone added through
  the web page. It was true of `ben` on 21 Aug: *"Ben has no recorded names."*
  With the fallback, a freshly added person yields *"today's the day, it's
  somebody's birthday"* instead of nothing. It belongs in `names/` — same
  lookup, same voice, two clips like every real person. **Reserve `somebody` as
  a person id** so nobody can shadow it.

  > **The anonymous vocative is not reachable.** The vocative fires only under
  > `if (second)`, and `second` is `tapper_is_owner()`, which cannot be true when
  > there is no owner. Record it for symmetry if convenient, but nothing calls
  > it — and an unreachable clip that ships is exactly #79.

  **To record:** `today-open`, `tomorrow-open` (*"Today's the day — it's…"*) and
  `somebody-poss`. Re-file set/2's `today-{1,2}` / `tomorrow-{1,2}` as `-you`
  variants; they are already the second-person sentences. The trip set needs
  nothing.

- **#79 The birthday set ships its music beds untrimmed, and one of them is dead.**
  Found 21 Aug while asking why the pack was 4.2 MB. Verified against the source
  material, the manifests and `countdown.c`.

  ```
  set/1/preamble.mp3         3.9 s      set/2/preamble.mp3        5.0 s
  set/1/preamble-dayof.mp3   4.4 s      set/2/preamble-dayof.mp3 28.8 s
                                        set/2/preamble-full.mp3  30.8 s
  ```

  **`set/2/preamble-dayof` is not a music bed.** Its last ten seconds are a sung
  line — *"Happy birthday to you, hurray!"* — a custom Gemini-generated vocal.
  The 28.8 s file is roughly eighteen seconds of instrumental lead-in with the
  song at the end, which is why trimming it was never a pure size question.
  Spectrally the tail is distinct from the opening (less low end, more 1–3 kHz,
  where a voice lives) and matches the shipped short cut to three decimals.

  `set/2/preamble.mp3` **is** the first five seconds of `set/2/preamble-full.mp3`
  (correlation 0.980), and `set/1/preamble.mp3` **is** the head of
  `First_Light_Departure.mp3` (0.989). Both trims were made and published beside
  their sources.

  > **Correction, 21 Aug — this entry originally named the wrong sources, and
  > acting on it wasted real time.** It claimed both birthday beds were trims of
  > the two tracks in `raw/projects/music/`, and that `dayof.wav` was an
  > "intended trim" sitting beside them. Measured by lag-tolerant correlation,
  > sample-aligned (the method verifies at 0.999 on a known re-encode):
  >
  > | Claim | Result |
  > |---|---|
  > | `preamble-full` is `First_Light_Departure` | **0.022 — no** |
  > | `preamble-dayof` is `Morning_of_the_Ascent` | **−0.021 — no** |
  > | `dayof.wav` is a trim of either track | **no match at any offset**, best 0.195 |
  >
  > `preamble-full` and `First_Light_Departure` are **30.772 s each and 744,608
  > vs 744,610 bytes** — two apart — and share no audio. That near-collision is
  > what made the wrong answer credible; it is the signature of one generator
  > asked twice for the same length. **Neither track in `raw/projects/music/` is
  > the source of any birthday bed.** `Morning_of_the_Ascent.mp3` is the source
  > of nothing that ships.
  >
  > `dayof.wav` was also never a mastered "intended trim" — it was a working cut,
  > per the person who made it. Treating it as a reference to reverse-engineer
  > produced three candidate trims of the wrong track before anyone checked.

  **`preamble-full` cannot be played by any code path.** `countdown.c:610-613`
  knows exactly two ids, `preamble` and `preamble-dayof`; `audio.c:597` rejects a
  non-numeric variant suffix, so `-full` cannot even join the `preamble` pool.
  Repo-wide there are zero references. Yet `sets/1-2.json` lists it, so every
  device downloads and stores **246,848 bytes it will never play** — the gift
  included.

  **The real cost is not the bytes.** On the day before and the day of any
  birthday, `preamble-dayof` fires — so the reader plays **28.8 seconds of
  music** before it says anything, then the name and the line. A ~37-second
  announcement, against the 4.4 s the trip set proves was intended.

  **Not a ship blocker, and that is worth stating precisely:** the gift is on
  1.5.0, which has no person records and no stored occasions, so nothing
  generates a birthday there yet. This bites the first birthday after v2 lands —
  which is the feature v2 exists for. It is fully fixable over the air
  afterwards.

  **Fix:** delete `preamble-full` (a `remove` list entry, zero risk — nothing can
  reference it), and trim `set/2/preamble-dayof` to 4.40 s. Frees 442,244 bytes,
  10.5% of the tree, and costs no quality argument at all. Requires regenerating
  `pack.json`, `sets/1-1.json` and `sets/1-2.json`, which carry per-file `sha256`
  and `bytes`.

  **Separately, and bigger: speech is encoded at 64 kbps and does not use it.**
  Measured 99% spectral rolloff is unchanged from 64k to 32k on every clip
  sampled (2584 Hz stays 2584; 1852 stays 1852) — this material carries almost
  no energy above ~2.6 kHz, so the bitrate is paying for bandwidth that is not
  there. Re-encoding the 151 speech files at 32k saves **1,544,767 bytes (49.5%
  of the speech, 36.8% of the tree)**. Median SNR against the current master is
  23.2 dB. **Hold the five music preambles at 64k** — they are the four worst
  performers at 32k (15.4-19.6 dB), because music is what degrades.

  > **The one thing nobody has checked, and it cannot be checked from a
  > spreadsheet:** whether 32k is *audible* through the reader’s small mono
  > speaker. 23 dB SNR is very likely inaudible there and that sentence is
  > inference, not measurement. One human A/B on real hardware before it ships.
  > 40 kbps is the fallback: 32.9% saved and ~2 dB better.
  >
  > **The SNR figures were cross-validated by accident, and it is worth keeping.**
  > Two independent time-alignment implementations - brute-force correlation over
  > the full signal, and FFT cross-correlation with a bounded lag window - were
  > run over all 151 speech files and agreed to two decimal places on every
  > statistic (15.43 / 20.49 / 23.17 / 25.69 / 27.92 dB), with identical worst-six
  > and best-three lists. Alignment was the one step in this measurement with a
  > known history of being wrong; it is now the one step that has been checked
  > twice by different means.

  Trim only: 4.20 —> 3.75 MB. Trim + speech at 32k: 4.20 —> **2.50 MB**.

  **Licensing, surfaced not resolved:** `MagicMaker/docs/audio-roadmap.md` records
  the preamble music beds as Gemini paid-account output whose provenance is *"not
  documented anywhere in the repo"*, and `audio-script.md` calls that worth
  settling separately if the project is ever redistributed. Not blocking —
  nothing is being redistributed — but it belongs with the `origin` publish gate.

  ### RESOLVED on the bench, 21 Aug — not yet published

  Fixed and verified end to end on hardware with a working reader and a real
  speaker, which no unit had managed before (magic2 has neither).

  - **The day-of bed is now 10.698 s**, cut by hand from the master to keep the
    sung line and drop the instrumental lead-in. Verified as a clean tail
    excerpt: offset 18.1411 s, running to 28.8392 s, which is the master's exact
    end to four decimals. **The announcement went 33.9 s → 15.8 s.**
  - **`preamble-full` is out of the pack.** Kept as an asset at
    `raw/projects/music/birthday-preamble-full.mp3` — it is genuinely its own
    track, not a duplicate of anything — and removed from published and deployed
    trees. See **#81**: exile is not provenance, and it belongs in a `_source/`
    folder beside the clip it is the origin of.
  - **The whole tree is at 32k**, after the listening test this entry demanded.
    Published tree **4.20 MB → 2,414 KB**; storage partition 53% → 27% used.

  **The A/B that settled 32k, run on the real cube with the case closed.** The
  sung clip measured **15.44 dB at 32k against 23.43 dB at 64k** — and 15.44 is
  the worst case in the entire tree, exactly as this entry predicted. Back to
  back in a quiet room the 64k was identifiably "a little cleaner". Under
  ordinary household noise, on the harder orchestral material (`be-our-guest`,
  17.46 vs 27.50 dB), the difference was **undetectable**. Since a birthday
  plays once, with no reference to compare against, the deployed condition is
  strictly easier than either test. Called for 32k.

  > **Still owed: the retirement.** A changed file at the same path reaches
  > devices on its own — `assets.c` compares sha256 and re-downloads — but a
  > file merely dropped from the manifest does **not**. `preamble-full` needs an
  > explicit `-Remove pak/1/set/2/preamble-full.mp3` at publish time or it sits
  > on the gift forever. Keep it listed until every device has synced once.
  >
  > **And the publish is blocked on a real question, not on effort.**
  > `make-pack.ps1` refuses a retiring pack at `RequiresFw 1.3.0`, correctly:
  > the gift is on 1.5.0. Raising the floor to 1.6.0 makes the gift defer the
  > *whole* pack, leaving it to pull 2.4 MB over the air in someone else's house
  > — the exact failure the staging plan exists to prevent. The answer is two
  > publishes: an **additive** one now at 1.3.0 carrying the content (replacing
  > a file at the same path retires nothing, so this stays honest), and the
  > `-Remove` later, once the gift is on v2 and can be told to let go.

- **#78 Make a breaking upgrade something the device refuses to get wrong.**
  Full design in **`docs/upgrade-staging.md`**; this is the tracking entry.

  Two events produced it. The audio floor moved in v2 and *every* old-layout
  fallback was deleted, so a 1.5.0 device taking a 1.6.x app without the new tree
  already on flash has no floor at all — silent, in someone else's house, with
  no serial port. And the web page moved out of the firmware image into the OTA
  manifest's `assets` block, so a release cut without `-Assets www/index.html`
  ships v2 firmware behind the v1 page.

  **Both are one shape:** the app and the data it needs are updated by two
  independent mechanisms, and the dependency can be expressed in only one
  direction. A pack says *"I need firmware >= X"* (`requires_fw`) and the device
  defers. Firmware cannot say *"I need this data before you run me."*

  So the safety rule became prose — *"do not swap firmware until a sync reports
  `0 failed`"* — and a rule a human has to remember is a rule that gets
  forgotten once.

  **The mechanism already exists and is pointed at half the data.** `ota.c`
  already prints *"assets incomplete — deferring firmware"*: the image will not
  land until its own manifest's assets are in place. What has no equivalent is the
  third category v1—>v2 invented — audio the new app cannot run without,
  delivered down the pack channel, which by design does not gate (correctly: a
  pack is the household's own audio and must not block a security fix).

  **Six parts. REVISED 21 Aug after an adversarial review** — verdict *"diagnosis
  right, not buildable as written"*. The diagnosis above stands unchanged; four of
  the parts below did not, and the corrections are kept in place in
  `upgrade-staging.md` rather than folded in.

  1. **A readiness signal — and it is NOT a witness path.** Derived, never
     stored, still right; the witnesses were not. The proposed layout-2 witness
     `sys/cue/chime.*` sits in the migration pack's **top-level** manifest by
     deliberate design, so it is present in exactly the half-finished-sync case it
     had to catch — and on any v2 device it ships inside the flashed image, so it
     is a constant rather than a probe. Readiness is now the **`_pack` receipt**
     (`assets.c:757`, written only on a clean run, includes and all), with the pack
     declaring `"layout": 2`. Only the *old* tree is a `stat()`, and both witnesses
     are files, not bare directories. Demonstrated on magic2: floor applied,
     sub-pack failed, witness present, receipt correctly withheld.
  2. **`requires_layout` in the firmware manifest.** Mirror of `requires_fw`:
     defers, never fails, absent means no constraint. **But it cannot gate v1→v2** —
     the check has to run in the app deciding whether to accept an image, and that
     app is 1.5.0, published and on the gift. It protects v2→v3 onward. For the
     migration actually in front of us the rule stays prose, and part 5 is the
     mitigation.
  3. **An app must read the layout it replaces, for one cycle.** Unchanged. The
     policy item, and the record layer has had this discipline all along while the
     *tree* has never had it.
  4. **Data migrations run after `ota_mark_valid()` — and this fixes something
     LIVE, not something future.** The design claimed no upgrade rewrites data
     today. False: `main.c:616` `store_init()` → `store.c:365` `migrate_one()`
     rewrites v1's hex-keyed card records as `c<num>` and then `nvs_erase_key`s the
     originals (`store.c:318-319`), 75 lines before the confirmation at
     `main.c:691`. v1 keys cards on 8 hex chars and nowhere else
     (`MagicMaker/.../store.c:106-114`), **so a v2 image that panics in that window
     rolls back to a v1 app with zero enrolled cards** — ten bands, on the
     gift. `tlm_init()` (`:617`) and `taplog_init()` (`:644`) also write first.
     Splitting `store_init()` into an index pass and a post-confirmation migrate
     pass is the only item here that is a change to shipping code, and it wants to
     be in the v2 release that reaches the gift.
  5. **Visibility, under the telemetry umbrella** (Ben's call, 20 Aug): `layouts`
     as a bitmask and the applied `pack` version, plus a `help` reason. **Promoted
     to first, not last.** Since part 2 cannot reach v1→v2, observation *is* the
     mitigation for the gift: the same question — *did the pre-load finish, and is
     that unit ready for what I am about to publish?* — answered from here rather
     than over a cable, before the image goes out.
  6. **`my/` and rollback safety — NEW, and it carried a real hazard.** **v1 has
     no `is_protected()` at all**; its remove loop checks only `path_ok()`. So a
     `remove` naming `my/name/*` is refused by v2 and **honoured** by any device
     still on 1.5.0 or rolled back to it — irreplaceable recordings, deleted over
     the air. And the documented step 4 (retire `Program/` and `cd/`) leaves a
     rolled-back v1 with no prompts and no help pool at all: mute, unrecoverable.
     Three places in this tree claimed a `Program/` guard in `assets.c` that **does
     not exist**; all three are corrected. It should not exist — it would make step
     4 unexpressible — because what makes retirement safe is *timing*, which
     `requires_fw` already expresses.

     **Fixed and exercised:** `tools/make-pack.ps1` now refuses `-Remove` under
     `my/` or `sys/`, and refuses a `Program/`/`cd/` retirement below the v2 floor,
     warning loudly when it is allowed. The firmware that needs guarding is
     published and cannot change, so the tool is the only place the rule reaches
     every device at once. Six cases exercised; a no-`-Remove` build still
     reproduces the published pack version `9f2031d055c1` exactly.

     **Still open:** `is_protected()` is consulted on the remove path and in
     `audit`, and **nowhere on the write path** — so a manifest listing
     `my/name/joe.mp3` in `files[]` overwrites a household recording today. That is
     #74's own correction, and it is not closed.

  **Adoption has no chicken-and-egg** — the probe reads today's device unchanged,
  `requires_layout` is opt-in per release, and shipping the probe plus the
  telemetry fields *first* makes readiness visible before it is enforced. **With
  one honest exception:** none of that reaches the v1→v2 upgrade itself, for the
  reason in part 2.

- **#77 Preview audio in the browser, not in the other room.** Every Play and
  Preview control on the config page queues the sound **on the device**:
  `/api/band/play` and `/api/countdown/replay` both hand a moment to the reader
  and return. The page has no browser-side audio at all — no `<audio>`, no
  `new Audio()`, no `AudioContext` — and there is no HTTP route that serves
  audio bytes in the first place. The whole surface is the page, two images,
  `/save`, `/forget`, `/factory` and the JSON API.

  **The case that names the problem** (Ben, 20 Aug): a parent configuring the
  reader from their phone, in their bedroom, while the MagicMaker sits in the
  kids' room. Today every preview rings the device they are deliberately not
  standing next to — repeatedly, at bedtime. The feature is not "nice to have
  audio in the page"; it is that **the only way to hear what you are editing is
  to be in the room with it**, and configuring is exactly when you are not.

  It bites a second way, on the bench: with no speaker attached to magic2 every
  Play button is a no-op that cannot be verified. You are configuring audio
  blind, and nothing on screen says so.

  **Two pieces.** A route that serves a clip's bytes, and an `<audio>` element to
  play them. The clips are already MP3 (22050 Hz mono, 64 kbps), which every
  browser decodes natively, so no transcoding and no new format.

  **Preview the SENTENCE, not a file.** The device already composes the phrase —
  `countdown_build()` returns the ordered clip list, which is how
  `countdown <days> <span>` prints it on the console. Handing the page that list
  and playing it back to back previews the real assembled line, including the
  name and the possessive. A single-file preview would be a worse feature and
  about the same work.

  **The one thing that must not be got wrong: resolve by ID, never by path.** A
  route that takes a caller-supplied path is a route that reads any file on the
  device — Wi-Fi credentials included. It has to go through the same resolver
  every tap uses, and take a clip id or an occasion slot, so the set of things it
  can return is the set of things the device would already have played out loud.
  Same shape as the argument at #74 above: the narrow, stated exception in the
  one place a network-supplied path could do real damage.

  **Measure the heap before believing this is free.** Serving a file while the
  audio task may also be reading LittleFS is a contention question, and this
  device has been seen at **3,452 bytes** free during an OTA. The page already
  streams 73 KB, so the mechanism exists; what is unmeasured is doing it
  concurrently with playback.

  Adjacent to **E4 `/api/fs`** in the completion plan, and deliberately narrower:
  E4 is general file access for seeds and diagnostics, this is a read-only,
  id-resolved preview. If E4 lands first this becomes a thin layer on it — but
  it must not become "E4 with a different query string", because E4's blast
  radius is the whole filesystem and this one's is the clip bank.

  **Not pressing** (Ben, 20 Aug): recorded rather than built. Nothing on the
  critical path needs it, and the gift ships with somebody standing next to it.

- **#76 Tell the household which names the voice cannot say.** A person can be
  added at any time — Joe's parents, Sam's side, a new grandchild — and the
  device will happily count down to their birthday while being unable to say
  whose it is. Today nothing surfaces that: the sentence quietly degrades to the
  neutral line (correct, by the capability rule) and nobody learns that a
  recording would fix it.

  **The obvious version of this is illegal, and that is the interesting part.**
  Reporting the missing names by telemetry would carry a name somebody typed
  across the boundary — and `telemetry.h` forbids exactly that: *"person ids,
  card labels, occasion labels somebody typed — never."* A name already in the
  catalogue is a Catalogue id and may travel; a name that is missing is, by
  definition, not in the catalogue. The feature wants to send the one class of
  thing the plane rule exists to stop.

  **So split it by who carries it:**

  | | carries | plane | legal |
  |---|---|---|---|
  | **Telemetry** | a *count* — "3 owners have no recorded name" | Device | yes, by construction |
  | **The device's own page** | *which* names are missing | Household | never leaves |
  | **The household** | tells whoever records | — | consent, not collection |

  The count is enough to prompt the question; the answer is a conversation.
  That is also the honest shape — "somebody should record some names" is a
  useful signal, and *whose* names is the household's to give.

  Note the distinction #73 already draws: **greeting** is addressing somebody
  on a tap of their own card; **mention** is saying whose an occasion is, in
  someone else's line. A relative with no card is never greeted, so a mention
  is the *only* sentence their name exists for — which makes a missing mention
  name the more valuable of the two to know about, not the lesser.

- **#75 The export has to be able to carry `mine/`.** Everything else on a
  device is replaceable: settings can be re-typed, a pack re-synced, a sampled
  cue re-downloaded. The personal layer (#73) cannot. A recording of somebody's
  grandmother saying a name exists there and nowhere else, and today's export is
  JSON — it would restore a device perfectly and silently lose the only
  irreplaceable thing on it.

  **Two exports, not one.** They have different sizes and different rhythms:

  | | carries | size | when |
  |---|---|---|---|
  | **Settings** | cards, people, occasions, preferences | a few KB | often, casually |
  | **Everything** | the above **+ `mine/`** | up to megabytes | before an update, rarely |

  Collapsing them into one would make the frequent case slow and the rare case
  easy to skip. The page should offer both, with the size of the second stated —
  a download whose size is a surprise is a download people cancel.

  **Format: a store-only ZIP.** No compression library (audio is already
  compressed, so deflate buys nothing), CRC32 is twenty lines, and it streams —
  which matters, because the device cannot hold megabytes in RAM to build a
  file. Every desktop opens it without tooling, which tar on Windows still
  cannot quite claim.

  **Restore is the harder half, and it is #74's mechanism pointed inwards.**
  Writing files back is the same multipart-and-filesystem-write work as
  uploading them; build one and the other is nearly free. Worth doing together
  rather than shipping an export nobody can restore.

  > The failure this prevents is quiet and total: an owner exports settings
  > before a firmware update, restores afterwards, and everything looks right —
  > every card enrolled, every occasion intact — while the reader has stopped
  > saying their child's name and nobody can say when it stopped.

- **#74 Getting personal recordings onto a device.** Publishing is solved and
  irrelevant here — these must reach one household and no one else. Three
  routes, in the order they become worth building:

  1. **A private pack, which already works.** Each device has its own
     `assets_url`; an unlisted manifest on the owner's own host is the existing
     private channel, and the reason the pack layer exists at all (SHIPPING:
     the firmware manifest is public, so a personal bank cannot live in it).
     Costs nothing new — it needs documenting, not building.
  2. **Upload from the page.** The obvious path for one device and the one an
     owner will expect. `portal.c` already locks uploads in LAN mode with an
     unlock by button press (#25), so the shape exists; what is missing is
     multipart handling and a LittleFS write. Bounded, and it removes hosting
     from the story entirely — nothing leaves the house.
  3. **Push from the workbench.** `magicmaker-audio-tools` already holds the
     files, already trims and levels them, and is already on the same network.
     Given (2)'s endpoint it is a button there, not a feature.

  Whichever lands, the files go to the personal layer (#73), so they outrank
  every theme and no pack update touches them.

- **#72 Occasions can belong to someone.** A birthday belongs to a person; the
  trip belongs to the household; Christmas belongs to nobody. An optional
  `owner` on `occasion_t` — which appends safely, as `icon` already proved.

  **Owner does not gate who hears it.** Everyone should hear that Joe's
  birthday is in three days; that is most of the fun. What it changes is
  grammatical person: the tapper who *is* the owner hears "Joe! Three days
  until your birthday", and everyone else hears "Three days until Joe's
  birthday".

  The cost is recordings rather than code, so it stages:

  - **Now** — owner in the data, used only for second-person emphasis. Tapper
    matches owner → vocative plus the lines that already exist. Tapper doesn't
    match → today's neutral lines, unchanged. **Zero extra recordings.**
  - **Later** — a possessive clip per person (`names/joe-poss`) and one extra
    tail family per set. Two clips per person, two per set, nothing per
    person *per* set. See [personalization.md](personalization.md).

  **Which occasion speaks is decided, and needs no new tuning:** an occasion is
  eligible for a tapper if the device can actually *phrase* it for them, and
  today's nearest-wins loop then runs unchanged over what survives. One extra
  `continue` in `occ_active()`; no priority number, no bonus to balance. An
  unowned occasion is eligible for everyone; an owned one is eligible for its
  owner (second person needs only the vocative) and for everyone else only once
  a third-person closer exists.

  Capability decides rather than configuration — the same principle as the
  counting ladder — so it is self-correcting: the day a possessive and a
  third-person tail are recorded, Joe's birthday becomes visible to the whole
  house with no setting to flip.

  **Interim gap, and its one-clip fix.** Until any third-person clip exists,
  Sam taps during Joe's birthday week and hears the trip, or nothing
  occasion-shaped at all — losing the shared anticipation that is arguably the
  best part of the device. `tail-anyone` ("…until the big day!") names
  nobody, costs one clip per set, and closes the gap while the possessives wait.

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

- **#70 The countdown grammar is English, structurally** — v3, but worth
  recording before anyone builds on the assumption.

  A countdown is assembled by concatenation: `lead` + count + `tail`, and
  `w2` + `and` + `d3` for a compound. That order is a property of **English**,
  not of counting, and it is currently baked into `put_count()` and
  `countdown_due()` — i.e. into the firmware, where a translator cannot reach
  it.

  The saving grace is already in the design: **every clip is a whole phrase**,
  so most grammar lives in the recording rather than the code. `d3` is "three
  days" — the plural, the noun, the agreement, all pre-composed by whoever
  spoke it. A German set records German phrases and needs no code change for
  any of that.

  What genuinely breaks is **order and joining**:

  - a language that puts the unit before the number, or the framing after
  - languages where a trailing "to go" has no grammatical place
  - compound counting, where "and" is positioned differently or absent
  - counts that change form by case or gender, which no fixed clip list covers

  The shape of the fix, when it matters: **the phrase template belongs to the
  set, not the firmware.** Something like
  `"phrase": ["lead", "count", "tail"]` in `set.json`, with the compound form
  declared alongside. The firmware then fills slots in a declared order rather
  than an assumed one — which is the same move as #61's calendar: take the
  thing that varies by author out of the code and put it in the document.

  Not v2. Recording it because "just concatenate lead, count, tail" is easy to
  harden into an assumption, and the cost of unpicking it grows with every
  place that assumes it.

  **It is not only a translation problem** — which is worth adding, because it
  arrives from a second direction and that makes the case twice. A character
  might want a different order in English for its own voice: "Joe, did you know
  Bob graduates in two years?" reorders the same pieces, and it also changes
  which FORM of a name is needed — Bob as a subject rather than "Bob's" as a
  possessive. So the template has to name the form it wants at each slot, not
  only the order of the slots. A set that declares `["vocative", "framing",
  "subject", "verb", "count"]` needs a plain "Bob", where today's closer needs
  "Bob's", and nothing in the current model can express the difference.

  Which also settles where the capability check goes: a template is usable when
  every slot it names resolves, so "say less rather than saying it wrongly"
  becomes "fall back to a simpler template", and the ladder is between templates
  instead of inside one hard-coded sentence.

- **#88 A reader that cannot get online cannot be given files — only firmware.**
  Design not started. Options, trade-offs and the questions to settle are
  written up in `docs/offline-asset-delivery.md`; this is the pointer, not the
  content.

  The short version: `/update` replaces the **app partition only**. The page,
  the prompts and the packs live in the LittleFS `storage` partition, and the
  only way to change anything there is the asset manifest — fetched over the
  network. So the one state in which a device most needs new files is the one
  state in which it cannot receive them.

  Found the hard way building the 1.5.1 diagnostic image for the gift: it could
  not be given a page, so the whole Wi-Fi report section — markup, styling,
  behaviour — had to be compiled into a C string and injected into a `{{WIFI}}`
  placeholder its existing page already happened to have. That works, and it is
  the right call for that build, but it is a workaround for a missing
  capability and it will be a workaround every time.

  First instinct was a zip bundle. Probably wrong: IDF 5.5.2 ships no inflate
  (no zlib, no miniz, none in the S3 ROM), the payload is mp3 that will not
  compress, and zip's central directory sits at the END of the file, which
  fights the streaming upload we already have. Uncompressed tar, or a single-
  file endpoint, do the same job for a fraction of it. See the doc.

  Carries a second problem worth deciding separately: the page and the firmware
  that fills it are versioned and delivered independently but coupled by the
  `{{TOKEN}}` contract, and **nothing checks they agree**. Both halves of that
  have now failed in the field — a token the page lacked, and a page too large
  for the firmware to read — and the device said nothing either time.

- **#89 A set cannot say something once, or say the next thing. Story mode.** V3.
  Raised 4 Sep 2026 while naming the parts of `script.json`, and split out
  because it turned out to be a second meaning of a word already in use.

  Two shapes, both wanted, both the same mechanism:

  - **A sequence that advances.** Tap and get step one; tap tomorrow and get
    step two. The twelve days of Christmas is exactly this shape, and so is a
    joke that builds across a week rather than landing in one tap.
  - **A line that plays once.** An introduction the reader gives the first time
    it is tapped and never again.

  **The word matters, which is why this is written down before anything is
  built.** `script.json` already has an ordered list — the alternatives without
  a `w`, tried in order until one resolves. That list is a **fallback chain**:
  *the whole-recorded line, else the construction, else the neutral one*
  (`countdown.c`, `day_rule_emit`). Its order encodes **preference among things
  that are all valid**, and it is resolved entirely **within one tap**.

  Story order is a different question — **which step is next, across taps** —
  and collapsing the two loses the fallback. Put the birthday day-of ladder
  under story semantics and tap one gets the construction, tap two the neutral
  line, tap three starts over: a set that says its flattest line a third of the
  time instead of only when a name clip is missing. And a validity check cannot
  recover it, because nothing there is invalid.

  > **So the authoring format must NOT spend the word `ordered` on its fallback
  > list.** Call that one `fallback`, which is what it does, and keep `ordered`
  > free for this. The same argument says story alternatives cannot simply run
  > *before* the weighted pool in the existing structure: the mixed shape that
  > already makes sense is `choose` plus a `fallback` holding `{ordinary}`, and
  > running that first would make every such rule decline before the pool was
  > ever drawn.

  **The cost is state, not notation, and that is the whole of the design.** A
  position — or for play-once, a consumed flag — has to live somewhere and
  survive:

  | | |
  |---|---|
  | across taps | RAM is enough |
  | across a set change | tap Halloween then a birthday: does the story keep its place? |
  | across a reboot | a story that restarts every power cycle is not a story, so this is NVS - keyed how, and reset by what? |

  Then it meets rules that already exist. **One spoken thing per tap** (#36) and
  the per-occasion *spoken today* gate both mean a tap can produce nothing —
  and **whether a silent tap still advances the story has no obvious answer.**
  That question is the reason this is an item rather than a notation change.

  Bounded at 32 steps per rule by `CD_DAY_ALTS_RULE` and the `uint32_t` untried
  mask. Twelve days fits; a year of advent does not, without a different
  structure.

- **#90 A theme with its own take never hears the pack's other twelve.** V3.
  Split from #84 on 4 Sep 2026, when the tier shipped in its masking form.

  `pak/<n>/common/` now answers when a theme has nothing to say for an id. It
  does **not** mix: a `birthday` set with two `tail` takes beside a common bank
  of thirteen plays only its own two, forever. `audio-rules.md` §9.3 proposes
  unioning the two pools with the theme weighted roughly **3:1**, so the set
  keeps its identity while the bank supplies variety.

  Deliberately not built with #84, for three reasons worth keeping:

  - **It changes nothing on the critical path.** Union and masking are the same
    answer whenever the theme pool is empty, and that is every case #84 was
    raised for.
  - **It is a variety question, not a correctness one.** Nothing sounds *wrong*
    today; some sets are just narrower than the recordings allow.
  - **It carries the change §9.4 calls underestimated.** The no-repeat slots key
    on a variant number alone, which works because one directory owns the pool.
    Unioning means keying on (directory, variant), and `cd_rec_t.idx` packs two
    variant numbers into an `int16_t` on a record written on every countdown.
    Masking avoids that entirely.

  It also needs the theme-neutrality question answered, which §9.3 leaves open:
  `tail` is not safe to share across themes in one voice ("until we meet the
  mouse" in a birthday countdown), while `until`, `your` and `and` are. The
  preferred answer there is that the directory IS the declaration — anything in
  `common/` is theme-neutral by definition, and a Disney tail filed there is an
  author error the same way one in `sys/num` would be.

- **#91 A name is masked or it is not; nobody gets to say which they would rather hear.** V3.
  Ben's, 4 Sep 2026, raised against the gap that stopped the Caretaker's
  `name/` bank shipping with #84.

  Today `cd_name()`'s pack tier **masks**: `pack_has_names()` asks whether the
  directory holds *any* file, so a pack that ships one name owns names and stops
  borrowing. That is deliberate — the comment says a pack missing one "has a gap
  to fix, not a neighbour to borrow from", and the reason is two speakers inside
  one sentence.

  The proposal is a **per-person setting with a global default**, choosing how
  far down the ladder that person's name may go:

  | preference | means |
  |---|---|
  | the character's own reading | tiers 2 and 4 — this voice, or nothing below |
  | the best recording anywhere | tier 5 — cross voices to get the real name |
  | the generic | stop at `somebody` rather than cross a voice at all |

  It fits because the ladder already has those rungs; what is missing is anyone's
  ability to choose between them. And it is genuinely per-person: one name may be
  well recorded by one voice and badly by another, and whether you would rather
  hear *"Robin"* in the wrong voice or *"somebody"* in the right one is a taste
  question that does not generalise.

  **It reverses a decision rather than filling a hole, and that is the thing to
  hold on to.** Per-clip fallback for names is exactly what masking was built to
  prevent. Building this means accepting mid-sentence voice changes as a
  configurable outcome — fine, but it should be written down as a reversal so
  nobody later reads it as a regression and "fixes" it back.

  > **It does not fix the gap it came from.** `halloween-caretaker/names/` is
  > missing `somebody` and `ben-poss`, and a preference cannot resolve a clip
  > that does not exist. Two recordings unblock the `$MAP` row; this feature
  > unblocks nothing.

- **#92 The generic name lives inside a pack, and every other "always answers" tier is in the image.**
  Found while answering #91. `sys/` holds `cue/`, `num/`, `prompt/` and
  `next-pack` — **there is no `sys/name/`**. The generic `somebody` that the
  personal closer falls back to is `pak/1/name/somebody-*.mp3`, which is
  Walter's.

  So the floor for names is a pack asset. Remove Walter, or let another pack
  mask names, and the generic that exists to cover "nobody recorded this person"
  goes with it — leaving the closer resolving to nothing, which is silence in
  the middle of a sentence rather than a wrong voice.

  Every other tier that must always answer is shipped in the LittleFS image for
  exactly this reason (`countdown.c:22`, and the argument in #84 for why the
  floor is a place and not a list). `somebody` and `somebody-poss` belong in
  `sys/name/`, with the packs free to offer their own renditions above it.

  Small: a `$MAP` row, two clips re-filed, and one tier added at the bottom of
  `cd_name()`. Worth doing before #91, because #91's "prefer the generic" option
  is only safe if the generic is somewhere it cannot be taken away.

- **#93 A pack can deliver a sound and cannot deliver its animation.**
  Raised 5 Sep 2026. Design in `docs/animation-cues.md`; this is the pointer.

  **Measured, not asserted:** `disney-cues` ships **13 cues** and `sounds.c`'s
  compiled-in `KNOWN[]` table covers **five**. The other eight — `pirates`,
  `tikiroom`, `soarin`, `smallworld`, `tower-of-terror`, `country-bear`,
  `carousel-progress`, `mrtom-morrow` — all play `ANIM_CELEBRATE`. Tower of
  Terror and It's a Small World get the same show, and nobody chose that.

  **This is the one axis where this page's own rule does not hold.** *"It must be
  safe for content to arrive that the firmware has never seen"* is the test
  applied to everything else here. Audio arrives fine; its animation cannot
  arrive at all.

  Three separable questions, and they are usually said in one breath:

  | | cost |
  |---|---|
  | **binding** — how a cue or line names its animation | small: a lookup replacing a table |
  | **precedence** — who wins when two sources disagree | small, but where the bugs live |
  | **tuning** — colour, intensity, speed | large: seven hand-written routines each growing a parameter |

  **Binding is cheap and fixes the number above. Tuning is not cheap and fixes
  nothing that is currently wrong.** If one of the three gets built, build that.

  The shape: an optional `pak/<n>/anim.json` decorating ids rather than declaring
  them, so the filesystem stays the authority on which cues exist. Absent id =
  today's behaviour; unknown animation name = ignored, never fatal.

  > **One collision to settle first.** `anim_for_days()` says outright that *"the
  > LED show is chosen by the DISTANCE, never by the words"* — the escalation as
  > the date nears is deliberate and independent of which line was drawn. A
  > line-level animation must therefore be an **opt-in override, not a default**,
  > or every Halloween line pins its own show and thirteen-days-out looks
  > identical to the day itself. `countdown why` has to say when an override
  > fired, or the escalation looks broken on exactly one day a year with nothing
  > to explain it.

  Not on the Halloween path. Nothing here is a blocker for `pak/3`.
