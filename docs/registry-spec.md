# Registry spec — themes, calendars, and who decides what

Draft. The model agreed in conversation, written out from both ends: what a
**producer** authors, and what a **consumer** (a device) does with it.

Tracked as **#61**. Nothing here is built. See [ROADMAP.md](ROADMAP.md) for
the reasoning behind each decision; this file is the shape, not the argument.

---

## The objects

| | is | authored by | on the device |
|---|---|---|---|
| **theme** | a bundle of audio | someone who makes audio | installed, possibly evicted |
| **calendar** | dates, each naming a theme | someone who knows the dates | one subscribed (cache) + one local (data) |
| **collection** | one publisher's ongoing series | a publisher | subscribed to, by URL |

**There is no registry object, and no operator** — see *Trust*, below. A
"registry" here means whatever list someone chooses to follow: a URL a friend
sent, or a shared calendar. Curation is a calendar, not an institution.

A **publisher** is a signing key, which establishes that successive packs come
from the same author — not who that author is. Nobody vouches for the name.

---

## Cues are not separate. Activation is.

The question that keeps recurring: *are cues part of a theme, or their own
thing?* Both, and the confusion comes from conflating the artifact with how
it's switched on.

A theme is one bundle. It has **two halves, activated differently:**

| half | activated by | so |
|---|---|---|
| `cd/` — countdown clips | **the calendar** | in-window occasion → its chosen theme speaks |
| `cues/` — tap sounds | **selection** | the owner picks a source; default is "follow the calendar" |

Consequences:

- A theme with only `cues/` is a **cue pack** — no dates, nothing to schedule.
- A theme with only `cd/` is a **voice** — counts, but doesn't change taps.
- Most have both, and adopting one half must not force the other. "I want
  their Halloween countdown but my own tap sounds all year" is normal.

`set.json` already carries `"countdown": false` for the cue-only case, stated
explicitly rather than inferred from an empty `cd/`, because *doesn't count*
and *not recorded yet* must not look alike.

---

## Three feeds, and what each may touch

A reader gets content from feeds, and they differ by **who maintains them** —
which decides what each is allowed to do. This is the whole trust model, and it
is short on purpose.

| feed | maintained by | may supply | may never |
|---|---|---|---|
| **public** | the project | themes, names, cues — everything cleared for release | touch the calendar, touch `mine/` |
| **private** | somebody who set the reader up | themes, names, cues **and a calendar** | touch `mine/` |
| **personal** — `mine/` | the household, on the device | anything | be written by any feed, ever |

The public feed does not exist yet, and that is fine. Nothing depends on it.

### The private feed is the interesting one

It is how a reader arrives already knowing things. Somebody sets it up — adds
the trip, the birthdays, the family's names, the cues recorded for them — and
publishes it to an unlisted URL that one household points at. From then on:

- adding an occasion to the feed makes it appear on their reader
- adding a name makes the reader able to say it
- **nobody in that household ever has to open the configuration page**

That last point is the requirement. A device given as a gift should work, and
keep working, without its recipient learning what a `set.json` is.

### What a feed may write, exactly

Two switches per feed, both off unless the owner said otherwise:

| switch | allows | default |
|---|---|---|
| **may replace sounds** | re-dressing an id something else already supplies | off |
| **provides a calendar** | writing the subscription occasion table | off |

And two absolutes, which are not switches because there is no answer but no:

- **A feed may never write `mine/`.** Not with permission, not with a flag. It
  is the one category that cannot be re-downloaded from anywhere, and a
  manifest listing `mine/...` is either a mistake or an attack — both handled
  the same way, by refusing.
- **A feed may never write the owner's own occasions.** The subscription
  calendar is a separate NVS namespace (`occs`, slots 16–31; see the v2 plan
  §P2.4) precisely so that a push is *structurally* unable to reach what
  somebody typed in. "The sync code is careful" is a promise; a different
  namespace is not.

### And what a push may never undo

`OCC_F_USER_OFF`. If somebody turned Halloween off, the next refresh must not
turn it back on — they would turn it off again, and eventually stop trusting
the switch. A managed record may be replaced or deleted by its feed; that one
bit survives regardless.

### What feeds deliberately do not carry

**Card enrolments.** Which sound a particular card plays is local, physical and
personal — the card is in that house, and its owner chose. A feed that could
reassign it would be reaching across the room. Feeds supply *what is available*;
the household decides *what is where*.

---

## Producer

### What you author

```
<theme>/                        (v2: one source, so no publisher segment)
├── set.json          identity + behaviour
├── cues/             tap sounds. Override core ids, or add new ones.
├── Program/          the device's own voice. `operational` only.
└── cd/               countdown: numbers, framing, today/tomorrow, milestones
```

Every id is a **pool**: `lead.mp3` is one take, `lead-1.mp3 … lead-3.mp3` is
three, and the device draws at random avoiding an immediate repeat. This
applies to every id — extra takes are additive, needing no code and no config.

See [recording-brief](../audio-tools/docs/recording-brief.md)
for what a complete set contains (26 clips for a strict countdown theme).

### `set.json`

```json
{
  "schema": 1,
  "id": "nightmare",
  "label": "Nightmare Before Christmas",
  "icon": "🎃",
  "strict": true,
  "countdown": true,
  "default": "chime",
  "hide": ["be-our-guest"],
  "anim": { "chime": "ENCHANTED" },

  "voice": "Jack Skellington",
  "blurb": "Sepulchral, delighted, and never quite sure which holiday it is.",
  "sample": "today-1"
}
```

### `set.json` v1 — frozen

The authoritative key list. **Everything else is v2's problem**, and adding a
key later costs nothing (below).

| key | type | meaning |
|---|---|---|
| `schema` | int | `1` |
| `id` | string | flat, `/`-free, <16 bytes. The folder name. |
| `label` | string | shown in the UI |
| `icon` | string | one emoji, UTF-8 |
| `strict` | bool | refuse the shared **countdown** bank (never cues) |
| `countdown` | bool | does this theme count at all |
| `default` | string | cue id this theme falls back to |
| `hide` | string[] | core cue ids this character refuses |
| `anim` | object | cue id -> animation name |
| `suggests` | object | *hint only*: prefill a calendar entry. Never read at runtime. |
| `voice` | string | who is speaking, for a person choosing between themes |
| `blurb` | string | one line of character, ~80 chars. Shown under the label. |
| `sample` | string | clip id to preview. Absent → the UI picks one it can find. |

**`voice`, `blurb` and `sample` exist because a theme is not a folder name.**
Choosing between `xmas` and `nightmare` from a bare dropdown asks somebody to
remember what they recorded six months ago; choosing between *"Walt the
Imagineer — warm, nostalgic, delighted you asked"* and *"Jack Skellington —
sepulchral and never quite sure which holiday it is"*, each with a play button,
does not.

All three are optional and degrade in the usual direction. No `blurb` shows the
label alone. No `sample` means the UI plays the first clip it can find in the
set — `today-1`, then `preamble`, then anything — so the preview works before
anybody records a purpose-made one.

**The schema is OPEN.** A device ignores keys it does not recognise, so a
future `publisher`, `roles`, `provides` or weighted-pool key is additive and
never forces `schema: 2`. An older device meets a newer set and simply uses the
parts it understands.

**The authoring tool warns about keys it does not know.** That is what a closed
schema was really buying — catching a typo'd key that would otherwise sit
silently inert. Keep the known-key list in one file and have the validator read
it, so the two cannot disagree.

*(Tool action outstanding: the workbench validates a closed `SET_KEYS` and
rejects unknowns. It should warn instead.)*

`id` is **flat and `/`-free**, and that is a decision rather than an omission.
Two publishers will both ship `halloween`, so uniqueness eventually needs a
`publisher` key beside the id — but **not inside it**: an id ends up in NVS
keys, URL construction, `safeJoin` arguments and band records, and a separator
inside an identifier has to be escaped or validated at every one of those.

v2 ships **no publisher concept at all** (single source), so the constraint is
all that applies today: keep ids flat now, and adding `publisher` later is
additive rather than a migration of the one thing that is expensive to change.

> An **id** and a **reference** are different things. The id inside `set.json`
> stays flat. A *reference from another document* — a calendar entry naming a
> theme, a collection listing one — may be written `publisher/theme` once
> publishers exist, because that is a lookup key rather than a stored
> identifier. Sections below that show `spookyco/nightmare` are describing that
> post-v2 world.

`strict` refuses fallback to the shared **countdown** bank, so a partial
character set sounds sparse but consistently *him* rather than borrowing the
narrator's "and counting" mid-sentence.

**It does not govern `cues/`.** A theme shipping two cues still answers every
tap by falling back to core sounds; refusing an individual core cue is what
`hide` is for. The floor (`chime`) is unconditional, and a strict that reached
cues would have to break it or carve an exception into it.

> ### A theme has no dates, on purpose
>
> **It declares what it is; the calendar decides when it is used.** There are
> no date fields here and there should never be: no month, no recurrence, no
> timezone. An audio author should not have to think about any of that, and a
> theme tied to October could not be used for a birthday or adopted year-round
> as a cue pack.
>
> Even the date-*shaped* content — `after-*` and `tail-since`, which only make
> sense with a trailing window — is a **capability** (`provides.trail`) that a
> calendar may or may not exercise. The author's job is recording and naming.

Optional, and a hint only:

```json
"suggests": { "occasion": "halloween", "lead_days": 30, "trail_days": 1 }
```

What the author had in mind, so the UI can **prefill** a calendar entry rather
than making someone guess sensible dates for a theme they just installed. It
binds nothing: the owner edits or ignores it, and the device never reads it at
runtime. Kept as a separate key precisely so it cannot be mistaken for
scheduling — a suggestion that silently became a schedule would be the exact
coupling this separation exists to avoid.

### What a collection manifest should carry

So someone can decide **without downloading** — on a phone, over a slow link,
before spending a megabyte of a 9.9 MB partition:

```json
{ "id": "spookyco/nightmare", "version": "2.1.0",
  "provides": { "cues": 4, "countdown": true, "trail": true },
  "size": 412000, "requires_fw": "2.0.0", "rating": "all-ages" }
```

- **`size`** — the partition is 9.9 MB. "Install this" can fail for boring
  reasons and should say so before it tries.
- **`requires_fw`** — already honoured; a device below it defers the whole
  pack rather than half-applying, and says so out loud.
- **`rating`** — **self-declared.** It filters honest content and stops
  nothing that is trying not to be stopped. Present it as *"this pack says
  it is for all ages"*, never as *"this device is safe"*. The boundary that
  holds is the source: a device fetches only from publishers its owner added.

### Rules

- **Clip length is validated at build/install, never at playback.**
  `CD_MAX_CLIPS` caps a sequence at 6, but nothing caps a single clip's
  *duration* — a pack could ship a ten-minute `chime`. The cost is low (a tap
  interrupts it since #51, and `app_moment_busy` makes a sync wait rather than
  fail), so it only matters once packs come from strangers. Fix it where
  refusal is honest: the app warns, the manifest carries duration, the device
  declines absurd clips on install. Truncating at playback would cut a line
  mid-word — a worse bug than the one it fixes.
- **Never ship someone else's content.** Recording a clip yourself makes the
  *file* yours and leaves the *content* sampled. See [SHIPPING](SHIPPING.md).
- **A new take is a new version, not a new id.** Ids are what bands store;
  renaming one un-assigns every card pointing at it.
- **Retiring a clip does not remove it from devices that pinned it.** By
  design — see *pinning*, below.

---

## Consumer (the device)

### Resolving the calendar

```
effective calendar = user calendar  OVER  subscription calendar(s)
```

Computed at read time, never merged into storage. The subscription calendar is
**cache** — replaced wholesale on each fetch. The user calendar is **data** —
sync never touches it. A bad push costs a re-download, not years of choices.

- same **date**, different entries → *not* a conflict; independent pressure,
  highest speaks first
- same **occasion id** → the user entry shadows the subscription's
- a user entry may **suppress** — "I don't want their Halloween"

Show shadowed entries in the UI. Silent shadowing is how someone concludes a
subscription is broken.

### A calendar entry

```json
{ "id": "halloween", "label": "Halloween", "icon": "🎃",
  "month": 10, "day": 31, "annual": true,
  "lead_days": 30, "trail_days": 1,
  "theme": "spookyco/nightmare" }
```

`theme` is the mapping that makes mixing publishers possible: Halloween from
one, Christmas from another. Change it next year without touching the date —
**swap the character, keep the occasion.**

### Resolving a tap

```
1. band bound to a RECORDING  -> that exact clip (publisher/theme:cue)
2. band bound to an ID        -> resolve the id through the cue chain
3. band unbound               -> random from the active cue source
```

The **cue chain**, first hit wins:

```
1. the owner's selected cue pack, if set
2. the calendar-active theme's cues       (default on; the seasonal magic)
3. the default pack
4. chime                                   the floor, always present
```

A recording binding is immune to all of it — that is what it's for. An id
binding is *re-costumed* by the season, which is the other thing people want.
Both are legitimate; it is a per-band choice.

### Installing and evicting

- A calendar entry naming an uninstalled theme **drives the install**, ahead
  of its window. That is the subscription loop; it falls out of the model.
- A seasonal theme need not be resident in June. Install ahead, remove after.
- **Pinned content is never removed** — not by eviction, and not by a
  publisher retiring it from a manifest. Protected =
  every recording a band is bound to, the `cues/` of every theme a band is
  bound to, the active cue pack, and the floor.
- A pinned theme keeps its **`cues/`, not its `cd/`** — the countdown bank is
  26+ clips and the cue set is a handful, so a theme stays usable all year for
  almost nothing.
- All deletion goes through **one function** that consults the pin set. Two
  modes: sync **refuses** to delete a pin; the owner **may**, and is told what
  it breaks. A pin protects the owner's choice from everyone else, not from
  the owner.
- Everything pinned and no room is a real state and must fail **visibly** —
  the install doesn't happen, and the page says which pins hold the space.

---

## The rule underneath all of it

Three separate parts of this design independently landed on the same thing:

> **Local intent is precious and irreplaceable; remote content is cheap and
> re-fetchable. Never let a remote push reach local intent.**

- the fallback is a play-time decision, never a stored one
- pins beat the manifest
- the subscription calendar is cache; the user calendar is data

Anything added here should be checked against it.

---

## Trust: the owner adds a URL, and that is the whole story

"Curated or open" was posed as one question. It's two, and separating them
un-blocks the whole thing: **vouching for identity is cheap and checkable;
vouching for content is unbounded work and unbounded liability.** They get
conflated because both are called curation.

### Step 1 — URL subscriptions, no registry

A publisher hosts `pack.json` at their own URL; an owner pastes it into the
config page. **This is already the open model with the trust decision made by
hand, and the mechanism exists today** — `assets-url` plus `include` is how
this device is fed right now.

Real, useful, and zero policy: the trust boundary is *an adult typed this in*.
Ship subscriptions here and answer nothing.

### There is no step 2, and that is the decision

**No registry operator. Not us, not anyone.** This isn't heading for a
storefront with a review queue — it's a thing people build and manage for
their own children. So the design stops at "the owner added this URL," and
every mechanism that presumed an operator is dropped:

- ~~a signed identity index~~ — needs someone to sign it, forever
- ~~a verified subset~~ — needs a review queue, forever
- ~~central revocation~~ — needs an authority to revoke *from*

**Accept the consequence honestly:** there is no way to un-trust a publisher
across devices. That is survivable here precisely *because* nothing endorses
anybody — no badge, no listing, no implied blessing. The trust story is one
sentence and it is true: **you added this.** The failure mode of a curated
registry is worse — people trust the badge, and then the badge is wrong.

So compensate where it costs nothing:

- **Attribute everything in the UI.** Every theme shows which publisher
  supplied it. A source that misbehaves should be obvious and one click to
  remove.
- **Unsubscribing removes future content, never pins.** Bindings survive; see
  *pinning*.
- **The local age ceiling is the only automatic filter**, and it is enough
  precisely because nothing else is pretending to be one.

### Curation is a calendar, not a registry

The good part: **community curation already exists in this model.** A parent
who has assembled themes they trust publishes a **calendar** — dates plus
theme references pointing at other people's URLs. They host no audio, sign
nothing, vouch for nothing. Someone else subscribes to their taste.

That is the "build your own groups" case, made of objects already specified.
A shared calendar is a recommendation, and a recommendation is exactly the
weight it should carry.

### GitHub as the documented pattern

A repo is a natural home: free, versioned, publicly readable *before* you
subscribe, and tags give immutable references — the same shape the firmware
OTA already uses (`raw.githubusercontent…/<tag>/…`).

**Document it as a convention; don't hardcode it.** Any HTTPS URL serving a
valid `pack.json` works, and coupling the device to one host would be a
mistake the day that host changes its terms. What GitHub buys is *legibility*:
you can read a theme's contents and history before trusting it, which is a
better safety property than a badge.

### Holds under all three

**The device's age ceiling is set locally and no pack can raise it.** Not
blocked on any of the above, so decide it now and build it whenever.

Also unchanged by the model: a rating is metadata an author writes about their
own pack. It filters honest content. Present it as *"this pack says it is for
all ages"*, never *"this device is safe"* — and remember the boundary that
actually holds is that a device fetches only from publishers its owner added.

## Data and hosting — what actually has to exist

**Everything published is a static file fetched over HTTPS.** No API, no
server code, no database. A publisher needs a place that serves JSON and audio
with correct content types — GitHub raw, Pages, S3, a Worker, a NAS. That is
the whole hosting requirement, and it is what keeps this free to run and
free to leave.

> **Not Google Calendar, not CalDAV.** Deliberate. OAuth, token refresh and a
> live API are enormous overhead for a device that needs to know one thing per
> day. A polled static document is the RSS model, and RSS is the right size
> for this problem: cacheable, inspectable before you subscribe, and it works
> when the author is asleep.

### The four published documents

| file | published by | contains |
|---|---|---|
| `pack.json` | theme author | **exists today** — version, `requires_fw`, `assets{base_url, files[]}`, `include[]` |
| `set.json` | theme author | **exists today** — inside the pack: id, label, icon, `strict`, `countdown`, `default`, `hide`, `anim` |
| `collection.json` | publisher | **new** — a publisher's themes, with browse metadata |
| `calendar.json` | anyone | **new** — dates, each naming a theme |

Only two are new, and both are small.

#### `calendar.json`

```json
{ "schema": 1,
  "id": "example/family-holidays",
  "label": "Holidays, with themes",
  "updated": "2026-08-10",
  "entries": [
    { "id": "halloween", "label": "Halloween", "icon": "🎃",
      "month": 10, "day": 31, "annual": true,
      "lead_days": 30, "trail_days": 1,
      "theme": "spookyco/nightmare" },

    { "id": "trip", "label": "The trip", "icon": "🏰",
      "date": "2027-01-20", "lead_days": 0, "trail_days": 7,
      "theme": "example/walt" }
  ] }
```

`annual` + `month`/`day` for recurring; `date` for one-offs. `theme` is what
makes mixing publishers work.

> **A published calendar must not carry personal data.** Birthdays and names
> live in the **user** calendar, on the device, and travel only through
> #44's export. A subscribable file is a public file; the wizard asking for
> the family's birthdays (#66) must write them locally and never into
> something with a URL.

#### `collection.json`

```json
{ "schema": 1,
  "publisher": "spookyco",
  "label": "Spooky Co.",
  "key": "<base64 public key>",
  "themes": [
    { "id": "spookyco/nightmare", "version": "2.1.0",
      "url": "https://…/nightmare/pack.json",
      "provides": { "cues": 4, "countdown": true, "trail": true },
      "size": 412000, "max_clip_ms": 9000,
      "requires_fw": "2.0.0", "rating": "all-ages" }
  ] }
```

Everything needed to *decide* without downloading: size against a 9.9 MB
partition, `requires_fw`, the self-declared rating, and what it even provides.
Adding next year's theme is one entry.

### The shape this is actually for: "a publisher's year"

A prolific author publishes **both** documents — a collection of their themes,
and a calendar that puts them on dates. Subscribers get a curated year:
Halloween arrives as Halloween, Christmas as Christmas, without anyone
choosing anything.

They stay separate documents because all three combinations are real:

| subscribe to | you get |
|---|---|
| collection + calendar | their whole year, curated |
| collection only | their themes, your dates |
| calendar only | their taste, pointing at anyone's themes |

**Updating is just editing a file.** Next October the author points the
Halloween entry at `nightmare-2` and every subscriber is re-costumed on the
next poll — the same occasion, a new performance, nobody touching a device.
That is the loop the whole thing exists for: content arrives without anyone
doing anything.

And the escape hatch is already specified: a subscriber who preferred last
year's theme **overrides that one entry** in their user calendar. They keep
the old theme (pinned, so it survives eviction and even the author retiring
it) while still following everything else. Overriding one entry is not
unsubscribing.

**Audience is per theme, declared by its author, filtered locally.** An author
whose work is not for children says so on each theme; the device's age ceiling
— set by an adult, not raisable by a pack — skips those entries rather than
refusing the whole calendar. So a mixed publisher does not force subscribers
to choose all-or-nothing, and a child's device silently declines what it
should.

### Fetching

- **Poll on the existing schedule** — the 6-hour asset check. Nothing is
  pushed; nothing needs to be.
- **`ETag` / `If-None-Match`**, so an unchanged calendar costs a 304. Any
  static host does this for free.
- **Signed**: a detached signature over the canonical bytes, same shape as the
  firmware manifest, verified against the publisher key the owner trusted on
  subscribe.
- **Bounded**: cap entries and document size. These are parsed by cJSON on a
  heap shared with an audio decoder — a 2 MB calendar must be refused, not
  attempted.

### What the device stores (NVS)

Only the irreplaceable half. Everything else is cache and can be re-fetched.

| | why it can't be re-fetched |
|---|---|
| user calendar | authored here; the birthdays are only here |
| subscription URLs + trusted keys | the list *is* the trust decision |
| band bindings | which card is which |
| timezone (POSIX string) + clock source | #62 |
| cue-pack selection, age ceiling, chattiness | stated preferences |

All of it belongs in the export (#44) — that is the definition of what the
export is for.

### Device endpoints to add

Local HTTP, on the device, consumed by its own page.

| | |
|---|---|
| `POST /api/time` | epoch + POSIX TZ from the browser (#62) |
| `GET/POST /api/sources` | list, add, remove subscriptions; shows trusted key |
| `GET/PUT /api/calendar` | the user calendar; `GET` also returns the **effective** merge, with shadowed entries marked |
| `GET /api/themes` | installed, sizes, pinned-by, what is holding space |
| `POST /api/themes/install` <br> `POST /api/themes/remove` | by id; remove reports what it breaks |
| `POST /api/bands/<uid>` | binding: recording, id, or none (#59) |

Existing and unchanged: `/api/scan` (the wizard's card-enrolment hook),
`/api/export`, `/api/import`.

### What a publisher does, end to end

1. Record a theme; lay it out as `set.json` + `cues/` + `cd/` + `Program/`
2. Run the pack builder → `pack.json` with hashes
3. Sign it
4. Put the folder anywhere HTTPS reaches; add an entry to `collection.json`
5. Share the URL

No account, no submission, no review. Which is the point.

## Open
- **Ordering among several subscriptions** — subscribe order, or explicit
  priority?
- **Version pinning per entry** — track latest, or pin and prompt?
- **Unbinding shouldn't evict immediately** — grace period, or only under
  space pressure?
- **`OCC_ID_LEN` is 16 and doubles as the theme id**; `CD_PATH_MAX` is **96**,
  not 64 — raised when the deep-path budget was worked out
  (`firmware/main/countdown.h`). The reasoning below was written against 64 and
  the headroom is therefore better than it says. Namespaced ids still need the
  id raised and the layout moved to carry a publisher; the deployed shape is
  `pak/<n>/set/<m>/`, not `sets/<publisher>/<theme>/`, and `MEDIA_WORST_DIR` in
  `media.h` is what any such change has to be re-budgeted against. Stored-data
  adjacent, so it wants doing while export/import can carry people across.
