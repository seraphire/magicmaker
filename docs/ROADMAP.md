# Roadmap

Grouped by what things are *for*, because a flat list hides the shape. Numbers
are stable — don't renumber, just strike through.

> Where this came from: it lived in Claude Code's task list, which is keyed by
> **session**, so it would have evaporated at the end of the conversation that
> produced it. Backlogs belong in the repo.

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
