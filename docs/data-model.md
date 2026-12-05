# The data model

## What we should use to design this

**A Mermaid ER diagram, in this file, in the repo.** Reasons, in order of how
much they matter:

- **It is text, so it diffs.** A review is a pull request, not two people
  squinting at two exported PNGs. When the model changes, the change is legible.
- **It renders as a picture** in GitHub, in VS Code's preview, and in a
  published artifact. You get the graphical version without the model living
  somewhere the code can't see.
- **It speaks SQL's vocabulary.** Entities, attributes, keys, crow's feet,
  `PK`/`FK`. Everything you already know about normalization transfers directly,
  even though not one of these stores is a database.
- **We can both edit it.** You type in it; I type in it; neither of us has to
  drive the other's mouse.

The alternative worth naming is **dbdiagram.io** (DBML). It is more graphical —
you drag boxes and it remembers the layout. The cost is that the model then
lives outside the repo and the copy in the docs is an export that goes stale the
first busy week. If you want drag-and-drop layout, take it; otherwise this is
better.

## The thing an ERD of this system has to carry

A normal ERD assumes one database. **MagicMaker has four stores with four
different lifetimes**, and a model that flattens them will lie to us:

| Store | What it is | Survives | Written by |
|---|---|---|---|
| **image** | compiled into the firmware binary | reflash | the build |
| **flash** | LittleFS at `/spiffs` | reflash of the app only | `release.ps1 -Assets`, OTA |
| **nvs** | key/value partition | everything but factory reset | the device |
| **portal** | JSON on the laptop | git | the prototype only |

So every entity below is tagged with where it lives. That tag is the interesting
column — most of the questions at the bottom are really questions about it.

## The model as built

```mermaid
erDiagram
    DEVICE ||--o{ OCCASION : "has 16 user slots"
    DEVICE ||--o{ CARD : "enrolls"
    DEVICE ||--o{ PACK : "installs"

    PACK ||--o{ SET : contains
    PACK ||--o{ CLIP : contains
    SET  ||--o{ CLIP : "voices"

    CARD }o..o| PERSON : "is for"
    OCCASION }o..o| PERSON : "is owned by"
    OCCASION }o..o| SET : "speaks in"
    CARD }o..o| CLIP : "plays (resolved at tap)"
    PERSON }o..o| CLIP : "is said by"

    DEVICE {
        string name "nvs · mDNS + AP name"
        date trip_ymd "nvs · IS occasion slot 0"
        string tz "nvs"
        int volume "nvs"
        int next_pack "flash · sys/next-pack"
    }

    PACK {
        int n PK "flash · the DIRECTORY is the number"
        string id "flash · walt-imagineering"
        string label "flash"
        string kind "flash · voice | cue"
        string voice "flash · display only"
    }

    SET {
        int n PK "flash · pak/N/set/M"
        string id "flash · trip, birthday"
        string label "flash"
        string icon "flash"
        string blurb "flash"
    }

    CLIP {
        string path PK "flash · pak/1/name/joe-2.mp3"
        string layer "flash · name | set | cue | num | prompt"
        string clip_id "flash · joe"
        int variant "flash · the -2 suffix; another take"
    }

    PERSON {
        string id PK "NOWHERE · a string, agreed on by three parties"
        string label "portal only"
        int born_month "portal only"
        int born_day "portal only"
    }

    CARD {
        string uid PK "nvs · 4 bytes, 8 hex"
        string sound_id FK "nvs · an ID, not a path"
        int anim "nvs"
        string person FK "nvs · separate key, see store.h"
    }

    OCCASION {
        int slot PK "nvs · 0..15 user, 16..31 subscription"
        string id "nvs · also the default set id"
        string label "nvs"
        int year_month_day "nvs"
        int lead_days "nvs · 0 = unbounded"
        int trail_days "nvs"
        string theme FK "nvs · empty means use id"
        string owner FK "nvs · grammatical person, not audience"
        int flags "nvs · ENABLED ANNUAL MANAGED USER_OFF OWNERS_ONLY"
    }
```

Dotted crow's feet (`}o..o|`) are the relationships **with no referential
integrity** — a string on one side, a hope on the other. There are five of them,
and they are the whole reason this document exists.

## What the picture makes obvious

### 1. PERSON has no home

A card stores `"joe"`. An occasion stores `"joe"`. A file is named `joe-2.mp3`.
**Nothing on the device records that Joe exists.** There is no table, no list,
no `person_add`. A person is an emergent agreement between three unrelated
stores, and the only way to enumerate people is to walk `pak/*/name/` and infer.

That is why `person` is CLI-only, why the name search has nothing to search, and
why `people.json` and `household.json` can disagree about birthdays without
anything noticing. **This is the missing entity**, and I think it is what you
were circling in the shower.

The fix is small: one NVS blob, `person[]`, with id, label, and birth m/d — and
then a birthday is *derived from a person*, not a separate hand-typed occasion
that happens to mention one.

### 2. `OCCASION.theme` is an ambiguous foreign key

It names a set `id` (`"birthday"`), but set ids are only unique **within a
pack**. `media_set_dir()` breaks ties by taking the first pack in number order.
Install a second pack with a `birthday` set and an existing occasion silently
changes voice. The honest key is `(pack_n, set_n)` or a namespaced id.

### 3. Slot 0 is polymorphic on purpose

`OCCASION[0]` is not a stored record — it is a view over the trip date in
appcfg, synthesized on every read, and `occ_set(0)` is refused. That is a good
decision (one writer for the trip) but it is invisible in any model that draws
occasions as a uniform table, and it is the kind of thing a new reader breaks.

### 4. The portal holds facts the device does not

`people.json`, `cues.json` (origin/attribution), `themes.json`. Some of this
*should* stay off-device — attribution is a publishing concern. But birthdays
and labels are device facts sitting in a laptop file, which is why they drift.

### 5. What's already right, and worth not breaking

- **A card stores a sound *id*, never a path.** Resolved at tap time against the
  active set, so a band follows the season instead of being nailed to a file.
- **The active occasion is derived, never stored.** "The device insists it's
  still Christmas in March" is a state that cannot be represented.
- **Pack number is the directory.** No central index to fall out of sync with
  what's on disk.

## Open questions for the review

1. Does PERSON become a real record on the device? (I think yes.)
2. If it does, is a birthday an *occasion with an owner*, or a *property of a
   person* that generates an occasion? The second is fewer facts and no drift.
3. Do set ids get namespaced by pack, or do we accept first-pack-wins and
   document it?
4. Which portal-only fields are device facts that should come home?
