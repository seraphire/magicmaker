# SHIPPING — how to get a change onto a device

Read this before publishing anything. It exists because the two halves of this
system behave **oppositely**, and getting them the wrong way round is the
mistake that's easy to make six months from now.

---

## The one thing to remember

> ### Firmware needs a go-live switch. Audio does not.
>
> Pushing firmware source does **nothing** until you publish the manifest.
> Deploying audio **is** the change — devices take it within 6 hours, with no
> version bump and no second step.
>
> Once a reader is in someone else's house, `publish-pack.ps1` edits a live
> object sitting on their counter. `-WhatIf` exists for exactly that.

---

## What did you change?

| You changed | Run | Reaches devices |
|---|---|---|
| **Audio** (a clip, the countdown bank) | `tools\publish-pack.ps1` | within 6 h, automatically |
| **Firmware** (any `.c` / `.h`) | `tools\release.ps1` + 3 publish steps | within 6 h, **after** step 3 |
| **The config page** (`spiffs/www/`) | ship it as a firmware release asset | with the release |
| **Nothing yet — just testing** | flash over USB | that device only |

---

## A. Audio only

The common case. New clip, re-recorded line, retiring a sound.

```powershell
# 1. put masters in assets\audio-src\   (never edit firmware\spiffs by hand)
.\tools\build-audio.ps1          # normalise + encode -> firmware\spiffs\

# 2. hear it before anyone else does
.\tools\publish-pack.ps1 -WhatIf # builds, deploys nothing

# 3. go
.\tools\publish-pack.ps1
```

To retire a file from every device: `-Remove old-clip.mp3`. Keep it listed until
every reader has synced once — removals are explicit, so a device that misses
the window keeps the file forever.

**No version to bump.** The pack version is derived from the content, including
the removal list. Change anything and it changes.

**Where the work happens:** `assets\audio-src\` in this repo. `magicmaker-host\`
is generated output and is overwritten on every publish — there's a README there
saying so.

---

## B. Firmware

Four steps, and **the order matters**. Steps 1 and 2 are inert; step 3 is the
switch.

```powershell
# 0. bump FW_VERSION in firmware\main\config.h  (release.ps1 will do it for you)
#    ...and bump FW_FEATURE_LEVEL beside it ONLY if this release adds something a
#    household would notice on the page. Devices then say "what's new" once
#    (update-new.mp3). A bug-fix release leaves it alone and stays quiet.

# 1. source to the public repo's main
#    (mirror from workshop first - see "Two repos" below)

# 2. build + stage the manifest
.\tools\release.ps1 -Version X.Y.Z -Repo seraphire/magicmaker `
                    -Assets www/index.html -ManifestOut ..\MagicMaker-ota

# 3. the binary — this ALSO creates the vX.Y.Z tag the manifest points at
gh release create vX.Y.Z release\firmware.bin --title "vX.Y.Z"

# 4. LAST — the go-live switch
git -C ..\MagicMaker-ota add manifest.json
git -C ..\MagicMaker-ota commit -m "publish vX.Y.Z"
git -C ..\MagicMaker-ota push
```

Before step 4, verify the things a device is about to trust:

```powershell
# both should be 200, and the hashes must match the manifest
curl.exe -sL -o fw.bin https://github.com/<repo>/releases/download/vX.Y.Z/firmware.bin
(Get-FileHash fw.bin -Algorithm SHA256).Hash.ToLower()
```

A hash mismatch means every device refuses the update. Cheaper to find here.

---

## C. A change that MOVES media (the layout migration)

Firmware and audio ship by different paths and arrive independently. That is
fine until a release changes *where* clips live — then the two halves have to
agree, and the obvious order is the wrong one.

**Pack first is the wrong order.** Old firmware looks for `chime.mp3` at the
root; the new pack puts it at `cues/chime.mp3`.

*Corrected: an earlier draft of this section said sync deletes whatever the
manifest omits, so a pack-first move would silence every device instantly.*
It does not — `assets.c:353` acts on an explicit `remove` list, precisely so
"a partial/wrong manifest must never be able to wipe the device's audio". A
pack-first move alone would leave the old files in place and old firmware
would keep working.

The order still matters, for two concrete reasons:

- **The migration pack will want to `remove` the old copies** — otherwise
  every clip is stored twice on a 9.9 MB partition. The moment it does, old
  firmware has nothing to find.
- **Partition space.** Carrying both layouts is the only safe interim state,
  and it has to fit.

The order, and none of it is optional:

1. **Firmware first, reading BOTH layouts.** New path, then old, for every
   lookup. This release must work perfectly against the *old* pack, because
   for a while that is all it has.
2. **Then the pack, with `requires_fw` set to that version.** A device still
   on older firmware defers the pack rather than half-applying it
   (`assets.c`), and says so out loud (#49) instead of failing into a log.
3. **Drop the fallback a release or two later**, once the field has moved.
   Not in the same release — that is just the pack-first failure with extra
   steps.

**Bands are unaffected**, and that is not luck: they store cue *ids*, never
paths (#17). The migration moves files, not enrollments, so nobody re-taps
twelve cards.

Verify before step 2: flash the new firmware, then run `sync-media` against
the **old** pack and tap every enrolled band. Silence there is the whole bug,
found on the bench instead of in a living room.

## The web page is part of the firmware, not content

**The page is built into the firmware image** (`EMBED_FILES` in
`firmware/main/CMakeLists.txt`: `index.html`, `favicon.ico`, `logo.png` from
`firmware/spiffs/www/`), and the built-in copy is the one that answers. Changed
1 Dec 2026; before that the page lived only on storage and arrived through the
OTA manifest's assets block.

Why it moved: **the page and the firmware's API have to agree.** A page that
posts to `/api/time` against firmware without that endpoint simply fails, and
the page's `{{TOKEN}}`s are positional against `keys[]`/`vals[]` in `portal.c`.
Pinning the stored page to the release tag made that hold only when both
deliveries landed. A `.bin` installed by hand from the setup page carries no
page, so a 1.5.0 device taking a v2 app kept serving the 1.5.0 page. An
embedded page cannot be missing, and cannot be from another version.

Rules that follow.

**Changing the page means building firmware.** It is not content.

**The page may only use endpoints that exist in its own build.** Now true by
construction.

**The audio pack must NEVER carry `www/`.** A stored page is ignored on a
shipped device anyway, but a pack listing it would still put a second,
unversioned copy on storage for `www-local` to pick up on the bench.

**`-Assets www/index.html` on a release is no longer needed for the page to
reach a device.** It is harmless while it stays: the device downloads the file
to storage and serves the built-in copy regardless.

### Testing a page change: `www-local`

Rebuilding firmware for every page edit is slow, so the device carries a
development override: while `www-local` is on, the page, favicon and logo are
served **from `/spiffs/www/` when present** (built-in otherwise), and asset sync
**skips `www/*`** so a hand-copied page is not downloaded back over. RAM only,
off at every boot, and reported in `status` so it can never be a silent
explanation for an unexpected page.

Loop becomes: copy the page to storage → `www-local on` → reload. Build
firmware when it is right.

## Audio: two corpora, and only one may be published

The device carries two kinds of audio and they have different origins. Nothing
in the tooling separates them today — the split lives in your head and in this
section, which is why it's written down.

| | what it is | may it be published? |
|---|---|---|
| **Made** | ElevenLabs output on a paid plan — the Walt/Imagineer voice, the caretaker, Santa. Countdown bank, `Program/` prompts. | **Yes**, subject to plan terms |
| **Sampled** | Disney attraction audio. The cue set *and* the six inherited from the Adafruit project. | **No** |
| **Personal** | Recorded *for a named person* — Joe's and Sam's own cues, for the trip and for everyday use. | **No** |

> **The axis is where the *content* came from, not who pressed record.** Some of
> the cues were captured personally — played back and re-recorded through
> analogue, so they are new files that nobody else has. That makes them *ours
> as recordings* and leaves them **sampled**: re-performing or re-capturing
> someone else's work produces a derivative, not a clearance. A fresh waveform
> is not a fresh provenance.
>
> Worth stating plainly because the honest instinct — "but I made this file
> myself" — points the wrong way, and it will be the first thing anyone
> revisiting this thinks.

Personal use is not the question and never has been. This applies at the word
**public**: a release pack, the public mirror, anything with a URL somebody
else could find.

### Personal is a third category, and it has no licence question

Sampled audio is blocked by *rights*. Personal audio is blocked by something
simpler: it was made for somebody. Joe's and Sam's cues — the everyday ones
on their cards and the trip-specific ones — are theirs. There is no permission
that would make publishing them right, and no expiry after which it becomes
fine.

It needs its own label because the two are easy to conflate and the mitigations
differ. A sampled clip can be replaced by a cleared recording of the same thing;
a personal clip cannot be replaced at all, because the point of it *is* whose
it is.

**Practically:** a published pack is built from an explicit list, never by
sweeping a folder. `make-pack.ps1` takes a `-Source` tree, so the personal clips
must not live inside a tree anybody would point it at by accident — or the
listing must be reviewed before every publish. The portal prototype now
labels every cue with its origin for exactly this reason: "which of these can
ship" should not be a question answered from memory, months later, under time
pressure.

### The Adafruit six are not a safe harbour

`chime`, `excellent`, `foolish`, `hello`, `operational`, `startours` came from
the Adafruit Magic Band Reader guide, and it is tempting to treat them as
cleared because Adafruit is a real company. Checked, 2026-08:

- `code.py` carries `SPDX-License-Identifier: MIT` — **that governs the Python
  file.** There is no LICENSE covering `sounds/`.
- The guide page states nothing about where the audio came from or under what
  terms.
- Adafruit's own Learning System publishes at least one audio asset "all rights
  reserved", so media in their guides is not uniformly MIT by default.
- The clips are identifiable attraction audio — `foolish` is the Haunted
  Mansion line, `startours` is Star Tours.

**Good faith downstream inherits the same gap.** Adafruit acting in good faith
does not transfer rights they don't hold. Treat the six as *sampled*, exactly
like the twelve.

### What this means for the floor

`chime` is the fallback for every unresolvable cue (#57), so it **must** live
in whatever pack is public. Today's `chime.wav` is inherited from that same
Adafruit folder — so the floor is currently borrowed, which is the one place
it can't be.

**Done, 2026-08-12.** `chime` is now
[musical-attention-chime-123107](https://pixabay.com/sound-effects/musical-attention-chime-123107/)
from Pixabay, under the [Pixabay Content License](https://pixabay.com/service/license-summary/)
— free for commercial use, no attribution required. Provenance is kept beside
the master in `assets/audio-src/chime.txt`, and the Adafruit chime it replaced
is gone from the tree.

It ships **in the firmware image**, not as a synced asset, which matters twice
over: a floor a download can take away is not a floor, and the Pixabay licence
restricts redistributing the sound *as a standalone file*. Baked into an image
is ordinary use; publishing bare mp3s over HTTP is closer to the thing the
licence has an opinion about. If `chime` ever moves into a public pack, re-read
that clause first.

`assets.c` refuses to honour a `remove` for anything under `sys/`, so a manifest
cannot retire the floor — `chime` included, and by **place** rather than by name,
so a system sound added later is covered without editing the check
(`firmware/main/assets.c:106-120`).

> **Correction, 21 Aug.** This paragraph used to say the refusal also covered
> `Program/`. **It does not, and never did.** `is_protected()` matches `sys/`
> and `my/`; `Program/` is not in it. That is the right behaviour — retiring the
> v1 tree is step 4 of the documented migration, and a by-name guard would make
> the only tidy-up step in the plan unexpressible — but the claim was written as
> a safety property and read by two other documents as one. What makes a
> `Program/` retirement safe is **timing**, not the path: v1's entire prompt
> vocabulary and its only help pool live there
> (`MagicMaker/firmware/main/config.h:156-186`, `needhelp.c:9`), and v1 has no
> `is_protected()` at all, so it honours whatever it is sent. The floor check now
> lives in `tools/make-pack.ps1`, which refuses a `Program/` retirement below the
> v2 firmware floor. See `docs/upgrade-staging.md` §3.6.

The rest of what a clean public default needs: a clean chime, `operational` in the
Walt voice, and the countdown bank — a complete, working, entirely-ours
MagicMaker — which is what a public default should be.

### Point at the source; don't carry it

The public story for sampled audio is a **link, not a file**. The Adafruit
Magic Band Reader guide is the natural example to send people to — it's where
this project started, its `code.py` is MIT, and anyone can fetch its sounds
themselves on the same footing we did. A pointer isn't redistribution.

So the public README says *"the original project's sounds are here, and you
add your own"*, and the default pack ships none of them. That also forces the
device to be genuinely usable with zero sampled audio, which is the floor
question again and the right pressure to be under.

**Assert it, don't remember it.** The mirror currently tracks no audio at all
(verified), but mirroring is a copy and `reference/` is full of `.wav`. One
line, run with the privacy scan:

```powershell
# from C:\DEV\Disney-Magic-Band — must print 0
(git -C MagicMaker ls-files | Select-String -Pattern '\.(wav|mp3|ogg|flac)$').Count
```

Non-zero means audio crossed. Stop and look at what, before pushing.

### Also check before publishing generated voice

Plan terms cover output, but two things don't follow from the plan alone:
**attribution** requirements, and whether distributing a *custom or cloned
voice* is allowed as distinct from distributing its output.

## Two repos, and what must never cross

| Repo | What it is |
|---|---|
| `workshop\` | **Private.** Source of truth. Real names, SSID, live URLs. |
| `MagicMaker\` | **Public mirror.** What the world sees. Audio is gitignored. |
| `MagicMaker-ota\` | Public, orphan `ota` branch. Holds only `manifest.json`. |

Mirroring is a **copy, not a push** — the two have different history. Copy the
changed files, then scan **every staged file**, not just the ones you expect to
be risky:

```powershell
# from C:\DEV\Disney-Magic-Band — audits every TRACKED file, not just a diff
$pat = Get-Content workshop\docs\private-patterns.txt | Where-Object {$_}
$hits = foreach ($f in (git -C MagicMaker ls-files)) {
  $p = Join-Path 'MagicMaker' $f
  if (Test-Path $p) {
    $h = Select-String -Path $p -Pattern $pat -List -ErrorAction SilentlyContinue
    if ($h) { "LEAK  $f : $($h.Line.Trim())" }
  }
}
if ($hits) { $hits } else { "CLEAN" }
```

**`git ls-files`, not `Get-ChildItem`.** Walking the filesystem drags in
`firmware\build\`, which is gitignored and full of local toolchain paths with a
username in them — eight confident LEAK lines that publish nothing, every single
run. A check that cries wolf trains you to skim past the one time it matters,
which is exactly the failure this check exists to prevent. Only tracked files
can leak, so only tracked files are worth scanning.

Scanning the whole repo rather than the staged diff costs nothing and catches
what a diff can't: something that leaked in an earlier session and has been
sitting there since.

The pattern list is in `private-patterns.txt`, which is **never mirrored** — a
denylist of names, SSIDs and secret URLs publishes every one of them the moment
it goes public.

The list holds only strings that genuinely identify a person or a secret. `COM8`
was in it briefly and came out: it identifies nothing, it's been public for
months, and a check that fires on something harmless trains you to skim past the
one time it matters.

**Never copy these two:**

- `docs\roadmap-wifi-ota.md` — the public copy is deliberately sanitised of the
  SSID and real names. Overwriting it leaks both.
- `docs\deployment-live.md` — the pack host and secret path. That URL **is** the
  access control.
- `docs\private-patterns.txt` — the denylist itself. Publishing it publishes
  everything on it.
- `docs\gift-upgrade-runbook.md` — names the household and the deployment steps.

---

## Traps we already fell into

**`idf.py flash` wipes the audio.** It rewrites the storage partition. The files
come back from `firmware\spiffs`, but `installed.json` doesn't — the device then
re-verifies against flash and adopts what's there (~5 s). Use `app-flash` when
you want to keep the filesystem as-is.

**Assets are served from the tag, not `main`.** A manifest pins each file by
sha256; branches move, tags don't. If you ever hand-edit a manifest, don't
"helpfully" point it at `main`.

**Don't touch DTR/RTS on the serial port.** They're the ESP32-S3's bootloader
straps. Asserting them drops the chip into the ROM bootloader and it goes dark.

**A sync during a moment cuts the audio off mid-word.** Handled now — the CLI
waits — but it's why a sync fired seconds after boot used to truncate the
greeting.

**Flashing an edited `www\index.html` looks like it does nothing.** The manifest
publishes the page as an *asset* (`www/index.html`, served from the release
tag), so on the next sync the device downloads the published copy straight back
over the one you just flashed. Every diagnostic points the wrong way: the image
is right, `verify_flash` passes, the file extracts from the image at the new
size — and the device still serves the old page, because it re-fetched it
seconds after boot.

The tell is `stat()` reporting the *published* byte count rather than your
file's. There is no local-override mode: **to see a page change on a device
with a manifest URL set, you have to publish it.** Verify the markup by
syntax-checking the script offline first —

```bash
node --check page.js
```

— because the first real look you get is after it has shipped.

**Publishing reaches your bench device too.** Its manifest URL is the real one,
so it will install and reboot on its own. "Publish" and "test on the bench" are
no longer separable.

---

## Checking what a device actually has

Over serial (USB cable in the socket):

```
assets-url            # which pack it points at, and the applied version
sync-media            # full verify against flash; restores anything missing
update-check          # is newer firmware published?
status                # version, Wi-Fi, time, free heap
```

`sync-media` with no argument uses the configured pack. It **forces** a full
verify rather than trusting the recorded version, so it's the right thing to run
when a sound has gone missing.

---

## Setting up a new device

1. Hold the button while powering on → setup mode (its own Wi-Fi network)
2. Join it, set the home Wi-Fi, save — it reboots onto the network
3. Point it at its audio, over serial:
   ```
   assets-url https://<host>/<secret>/pack.json
   sync-media
   ```
4. **Decide about firmware updates.** `manifest_url` defaults to a placeholder,
   which means the device never self-updates firmware. Leave it dormant and you
   must be physically present to change firmware, ever. Set it (setup mode only)
   and they get fixes automatically. Audio syncs either way.
5. Enrol the real bands, and remove any test enrolments.

Real values for step 3 are in `deployment-live.md` — private, never mirrored.
