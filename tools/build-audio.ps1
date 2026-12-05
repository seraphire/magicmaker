<#
  build-audio.ps1 - encode the pack sources into a publishable tree and a
  flashable image.

  SOURCE      magicmaker-audio-tools\data\packs\<pack>\   authored, the only
              tree anybody edits. Masters, alternates, transcripts.
  PUBLISHED   workshop\build\packs\<pack>\                device-format mp3,
              names spelled out. What make-pack.ps1 turns into a manifest.
  DEPLOYED    workshop\firmware\spiffs\                   what gets flashed.

  Any folder whose name starts '_' is SOURCE-SIDE ONLY and is never built,
  published or deployed. Put the master a clip was cut from in `_source/`
  beside the clip itself, rather than exiling it from the pack and losing
  the record of what it is the origin of. See ROADMAP #81.

  Published and deployed differ by SELECTION, source differs from both by
  FIDELITY - see docs\media-layout.md. This script is the only place the three
  are allowed to disagree, and $MAP below is where it says how.

  Usage:
    tools\build-audio.ps1               # build what's changed
    tools\build-audio.ps1 -WhatIf       # show what would happen, touch nothing
    tools\build-audio.ps1 -Force        # rebuild everything
    tools\build-audio.ps1 -NoNormalize  # leave levels exactly as recorded

  Only audio is managed here. www\ is real source and is never touched.
#>
param(
  [string]$Source = "",
  [string]$Build  = "",
  [string]$Dest   = "",
  [switch]$Force,
  [switch]$WhatIf,
  [switch]$NoNormalize,
  [string]$FFmpeg = "",

  # Sample-rate CEILING for the clips that aren't pinned (#58). A number, or
  # "source" to keep every file exactly as recorded.
  #
  # A ceiling, not a rate: a 16 kHz prompt stays 16 kHz under -Rate 22050.
  # Upsampling would grow the file and add nothing, since the bandwidth that
  # was never recorded cannot be restored - so this only ever takes away what
  # the speaker cannot reproduce anyway.
  #
  # The 'count' profile ignores this entirely and stays pinned; see $profiles.
  [string]$Rate = "22050"
)

$ErrorActionPreference = "Stop"

# Paths are written with '\' below, the way this script was born on Windows.
# NP() turns them into THIS machine's separator, so the same script runs under
# pwsh on Linux (Tavern) - where a backslash is an ordinary filename character
# and Join-Path leaves it alone. The separator must be the native one, not '/'
# everywhere: Prune compares these strings against FullName, which is native.
$SEP = [string][IO.Path]::DirectorySeparatorChar
function NP([string]$s) { $s -replace '[\\/]', $SEP }
$root = Split-Path $PSScriptRoot -Parent
if (-not $Source) { $Source = Join-Path (Split-Path $root -Parent) (NP "magicmaker-audio-tools\data\packs") }
if (-not $Build)  { $Build  = Join-Path $root (NP "build\packs") }
if (-not $Dest)   { $Dest   = Join-Path $root (NP "firmware\spiffs") }

$PARTITION = 0x9E0000     # storage partition from partitions.csv (10,354,688 B)

# --- the map ----------------------------------------------------------------
# One row per source folder. Everything about where a clip goes is here, so
# moving the layout is an edit to data rather than to logic - which matters,
# because the layout IS moving: docs\media-layout.md's numbered pak/<n> is the
# destination and this is not it yet.
#
# Dep = $null means "build it, publish it, do NOT put it on the device". No row
# uses it today - the name bank did until countdown.c learned to resolve names
# (task #17) - but the column stays, because "recorded, publishable, and not
# yet playable" is a state this project keeps arriving at.
#
# names/ sits at the root as a peer of sets/, not under sys/. It is pack
# content, not the floor: a household that installs no voice pack has no names,
# and that is a coherent device rather than a broken one.
#
# Deployed paths are what the FIRMWARE READS TODAY, which is not what the doc
# describes. countdown.c resolves, in order:
#     sets/<set>/cd/<name>   cd/sets/<set>/<name>   cd/<name>   cd/num/<name>
# plus sys/ once task #19 lands. Numbered pak/<n> needs the reconciler and is
# not attempted here.
#
# Pub keeps the plural, spelled-out names; Dep takes the singular. That is not
# inconsistency - only the device is under a 96-byte path budget, and only the
# device pays for brevity.
# Pack numbers are DEVICE-LOCAL and allocated monotonically. The image ships
# the first allocation and sys/packs.json to read it back; the reconciler
# continues from the highest number it finds, and never reuses a freed one -
# hand 3 to the next pack installed and every surviving reference points at a
# different character, silently, in someone else's house.
#
# $PACKNUM is that initial allocation. Adding a pack here means appending, not
# renumbering.
$PACKNUM = [ordered]@{ 'walt-imagineering' = 1; 'disney-cues' = 2; 'halloween-caretaker' = 3;
                       'halloween-sounds' = 4; 'disney-halloween' = 5; 'santa' = 6 }
$SETNUM  = @{
  'walt-imagineering'   = [ordered]@{ 'trip' = 1; 'birthday' = 2 }
  # Per-pack numbering, so starting again at 1 here is correct rather than a
  # clash: the number only ever appears under this pack's own directory.
  'halloween-caretaker' = [ordered]@{ 'birthday' = 1; 'halloween' = 2 }
  'santa'               = [ordered]@{ 'christmas' = 1 }
}

$MAP = @(
  @{ Pack = 'system';            From = 'prompts';  Pub = 'prompts';  Dep = 'sys/prompt'; Profile = 'speech' }
  @{ Pack = 'system';            From = 'cues';     Pub = 'cues';     Dep = 'sys/cue';    Profile = 'cue'    }
  @{ Pack = 'system';            From = 'shared';   Pub = 'shared';   Dep = 'sys/num';    Profile = 'count'  }

  @{ Pack = 'walt-imagineering'; From = 'names';    Pub = 'names';    Dep = 'pak/#/name';       Profile = 'count' }
  @{ Pack = 'walt-imagineering'; From = 'themes/*'; Pub = 'themes/*'; Dep = 'pak/#/set/@';      Profile = 'count' }
  # The day-specific clips a set's script.json names. Their own directory so
  # the set root stays the ~30 framing clips it has always been however many
  # dated lines get recorded, and so a name like `xmas-5-open` can never be
  # mistaken for a take of a framing pool.
  @{ Pack = 'walt-imagineering'; From = 'themes/*/day'; Pub = 'themes/*/day'; Dep = 'pak/#/set/@/day'; Profile = 'count' }
  @{ Pack = 'walt-imagineering'; From = 'themes/*/sfx'; Pub = 'themes/*/sfx'; Dep = 'pak/#/set/@/sfx'; Profile = 'cue' }

  @{ Pack = 'disney-cues';       From = 'cues';     Pub = 'cues';     Dep = 'pak/#/cue';        Profile = 'cue'   }

  # OCCASION cue packs (pack.json occasion_only: true). Same layout as
  # disney-cues, but firmware 1.6.19.1+ only layers them inside the window of a
  # calendar occasion whose "cues" names them: a filename matching a known cue
  # replaces it, anything else joins the random pool. Older v2 firmware layers
  # every pak cue all year, so a manifest carrying these must set requires_fw
  # 1.6.19.1 or later.
  @{ Pack = 'halloween-sounds';  From = 'cues';     Pub = 'cues';     Dep = 'pak/#/cue';        Profile = 'cue'   }
  @{ Pack = 'disney-halloween';  From = 'cues';     Pub = 'cues';     Dep = 'pak/#/cue';        Profile = 'cue'   }

  # A second VOICE, which is what the pack-level `name/` bank and the voice
  # order in media.c exist for.
  #
  # THE `common` ROW IS LIVE AS OF #84. It was deliberately absent while
  # pak/<n>/common/ was a proposal, because publishing it would have shipped
  # clips no code path could reach (audio-rules.md gap class U1). cd_logical()
  # now searches it as tier 1, between the set's own directory and the floor,
  # so these ship reachable. The Caretaker's sets carry no numbers of their own
  # - d1-d13, w2-w4 and m1-m4 all live here - which is why without this row he
  # counted in the floor's voice in the middle of his own sentence.
  #
  # STILL NO `names` ROW, and now for a sharper reason than "not recorded yet".
  # The readings exist (ben, sam, joe, robin), but cd_name()'s pack tier
  # MASKS: a pack shipping ANY name/ file owns names and stops borrowing. This
  # bank has `somebody-poss` and no `somebody`, and `ben` with no `ben-poss` -
  # so shipping it would mask the floor and leave the generic closer resolving
  # to nothing. Record those two before adding the row.
  @{ Pack = 'halloween-caretaker'; From = 'common';   Pub = 'common';   Dep = 'pak/#/common'; Profile = 'count' }
  @{ Pack = 'halloween-caretaker'; From = 'themes/*'; Pub = 'themes/*'; Dep = 'pak/#/set/@'; Profile = 'count' }
  @{ Pack = 'halloween-caretaker'; From = 'themes/*/day'; Pub = 'themes/*/day'; Dep = 'pak/#/set/@/day'; Profile = 'count' }
  @{ Pack = 'halloween-caretaker'; From = 'themes/*/sfx'; Pub = 'themes/*/sfx'; Dep = 'pak/#/set/@/sfx'; Profile = 'cue' }

  # Santa: the Caretaker's shape - his own counting and joining words in
  # common/, one set. NO `names` row, by choice (Ben, 4 Dec 2026): his lines do
  # not say anybody's name, so the bank would spend space on audio nothing
  # plays - and, per the Caretaker note above, a pack shipping ANY name/ file
  # masks the floor's names for every line that does reach for one.
  @{ Pack = 'santa'; From = 'common';       Pub = 'common';       Dep = 'pak/#/common';    Profile = 'count' }
  @{ Pack = 'santa'; From = 'themes/*';     Pub = 'themes/*';     Dep = 'pak/#/set/@';     Profile = 'count' }
  @{ Pack = 'santa'; From = 'themes/*/day'; Pub = 'themes/*/day'; Dep = 'pak/#/set/@/day'; Profile = 'count' }
  @{ Pack = 'santa'; From = 'themes/*/sfx'; Pub = 'themes/*/sfx'; Dep = 'pak/#/set/@/sfx'; Profile = 'cue' }
)

# -Rate as a number: 0 means "keep the source rate". Validated here rather than
# at the point of use, so a typo fails before anything is encoded instead of
# halfway through a 200-file rebuild.
if ($Rate -eq 'source') {
  $rateCeiling = 0
} elseif ($Rate -match '^\d+$' -and [int]$Rate -ge 8000 -and [int]$Rate -le 48000) {
  $rateCeiling = [int]$Rate
} else {
  throw "-Rate must be 'source' or 8000..48000, got '$Rate'"
}

# What the last build used, so a changed -Rate re-encodes rather than being
# quietly ignored by the timestamp check. Deliberately NOT under $Dest or
# $Build: both are generated trees, and a build artefact has no business being
# published or flashed.
$rateStampPath = Join-Path $root (NP "build\.audio-rate")
New-Item -ItemType Directory -Force -Path (Split-Path $rateStampPath) | Out-Null
$rateWas       = if (Test-Path $rateStampPath) { (Get-Content $rateStampPath -Raw).Trim() } else { "" }
$rateCeilWas   = ($rateWas -split '\|')[0]
$rateChanged   = ($rateCeilWas -ne "$rateCeiling")

# --- loudness ---------------------------------------------------------------
# Clips are matched to a common loudness (EBU R128) rather than a common peak.
# Peak-matching doesn't work: a dense clip and a transient one can share a peak
# and still be several dB apart to the ear. Measured across the prompts before
# this existed, the spread was 7.6 LUFS - "try again" at -13.7 against "wifi
# setup" at -21.2 - which is plainly audible when the device speaks.
#
# It matters most in the counting bank, where clips are played back-to-back to
# build one sentence. Recordings from four different sessions have to sound
# like one voice, and no amount of care with the mic gets you there for free.
#
# TP=-3 also solves clipping. A lossy round trip overshoots the original peaks
# by 2-3 dB on transient speech, so a source at 0 dBFS decodes past full scale.
# Measured on try-again.wav, a clean recording (37 near-full-scale samples,
# longest flat run 2):
#     0 dB in -> 728 clipped samples out
#    -1 dB    -> 450
#    -3 dB    ->   1
#    -6 dB    ->   0
# -1, the usual advice, is nowhere near enough.
#
# Two-pass with linear=true applies one constant gain per file, so nothing is
# compressed or pumped - the performance is untouched, only its level moves.
$LOUD_I   = -16.0    # integrated target, LUFS
$LOUD_TP  = -3.0     # true-peak ceiling, dBTP
$LOUD_LRA = 11.0     # loudness range target

# --- encoding profiles ------------------------------------------------------
#   count   anything concatenated to compose a sentence: the counting bank, a
#           theme's framing, and the name readings. Rate is PINNED, because
#           retuning the I2S clock mid-sentence is audible as a tick, so every
#           clip that can land in one phrase must agree.
#   speech  the reader's own prompts. Always standalone.
#   cue     tap sounds - music and effects, not voice. Standalone.
#
# 22050 for 'count' because that is what every master already is. The point of
# pinning is that the clips AGREE, not that they are small; forcing 16000 would
# throw away half the bandwidth of the whole bank for nothing.
#
# Rate = 0 means "keep whatever the source is, under the -Rate ceiling".
#
# BITRATE is per profile, and voice is not music. 'cue' stays at 64k because
# those are music and effects, where the difference is real.
#
# 'speech' moved 32k -> 24k on 17 Sep 2026, and it moved on a LISTENING TEST
# rather than an argument: Ben heard the same 27.9 s line at 32k, 24k and 16k
# and called 24k fine and 16k "a little muffled, but that's on my headphones,
# not the cheap $1 speaker". The note that used to sit here said 24k was
# "audibly thinner on voice" - that was an assertion nobody had checked, and it
# was wrong. 25% off every prompt for nothing audible.
#
# 16k is NOT ruled out; it is untested on the real speaker. If sys/ ever needs
# to be smaller, that is the next rung and it wants the same test, not another
# assertion. See docs/audio-compression-todo.md for what was measured: size
# follows bitrate ALONE (22050 and 16000 differ by 0.1% at equal bitrate), and
# play-time RAM is a flat ~42.9 KB per clip whatever the file is, so a lower
# rate buys quality at a given bitrate and nothing else.
#
# 'count' stays at 32k. It is the bank whose clips are played back-to-back to
# build one sentence, the test above was a standalone prompt, and a bank that
# has to sound like one voice across four recording sessions is the wrong place
# to spend a margin nobody has listened to.
#
# It is not only about disk. Every clip in this tree has to travel to a device
# in someone else's house over one HTTPS request each, so halving the voice
# bank halves the exposure of the sync that carries it.
$profiles = @{
  'count'  = @{ Rate = 22050; Bitrate = '32k'; What = 'composed speech (pinned rate)' }
  'speech' = @{ Rate = 0;     Bitrate = '24k'; What = 'spoken prompts (source rate)'  }
  'cue'    = @{ Rate = 0;     Bitrate = '64k'; What = 'tap sounds (source rate)'      }
}

# A changed BITRATE has the same problem a changed -Rate had: the sources have
# not moved, every output looks current, and the new setting silently does
# nothing until somebody passes -Force. So the stamp carries the bitrates too,
# per profile, and a profile whose bitrate moved is stale on its own - 'count'
# included, which the rate test could never affect because its rate is pinned.
#
# Stamp: "<ceiling>|count=32k,cue=64k,speech=24k". A stamp with no '|' is from
# before this existed, when every profile was at the bitrate named here.
$encStamp = "$rateCeiling|" + (($profiles.Keys | Sort-Object |
  ForEach-Object { "$_=$($profiles[$_].Bitrate)" }) -join ',')
$LEGACY_BITRATE = @{ count = '32k'; speech = '32k'; cue = '64k' }
$wasBitrate = @{}
if ($rateWas -match '\|') {
  foreach ($kv in ($rateWas -split '\|')[1] -split ',') {
    $bits = $kv -split '='
    if ($bits.Count -eq 2) { $wasBitrate[$bits[0]] = $bits[1] }
  }
} elseif ($rateWas -ne "") {
  $wasBitrate = $LEGACY_BITRATE
}
$profStale = @{}
foreach ($k in $profiles.Keys) {
  $bitrateMoved = ($wasBitrate.Count -gt 0) -and ($wasBitrate[$k] -ne $profiles[$k].Bitrate)
  $profStale[$k] = $bitrateMoved -or ($rateChanged -and -not $profiles[$k].Rate)
}

# --- locate ffmpeg ----------------------------------------------------------
if (-not $FFmpeg) {
  $c = Get-Command ffmpeg -ErrorAction SilentlyContinue
  if ($c) { $FFmpeg = $c.Source }
  else {
    # winget installs it outside the PATH this shell inherited.
    $g = Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Recurse -Filter ffmpeg.exe -ErrorAction SilentlyContinue |
         Select-Object -First 1
    if ($g) { $FFmpeg = $g.FullName }
  }
}
if (-not $FFmpeg -or -not (Test-Path $FFmpeg)) {
  throw "ffmpeg not found. Install it (winget install Gyan.FFmpeg) or pass -FFmpeg <path>."
}
if (-not (Test-Path $Source)) { throw "pack source not found: $Source" }

$FFprobe = Join-Path (Split-Path $FFmpeg -Parent) "ffprobe.exe"
if (-not (Test-Path $FFprobe)) { $FFprobe = Join-Path (Split-Path $FFmpeg -Parent) "ffprobe" }

function SourceRate($path) {
  if (Test-Path $FFprobe) {
    $r = & $FFprobe -v error -select_streams a -show_entries stream=sample_rate -of csv=p=0 $path 2>$null
    if ($r -match '^\d+$') { return [int]$r }
  }
  return 22050
}

# Pass 1: measure. loudnorm reports what it found so pass 2 can apply a single
# constant gain instead of riding the level dynamically.
function MeasureLoudness($path) {
  $filt = "loudnorm=I=$LOUD_I`:TP=$LOUD_TP`:LRA=$LOUD_LRA`:print_format=json"
  $out  = & $FFmpeg -hide_banner -i $path -af $filt -f null - 2>&1 | Out-String
  $m = [regex]::Match($out, '\{[^{}]*"input_i"[\s\S]*?\}')
  if (-not $m.Success) { return $null }
  try { $j = $m.Value | ConvertFrom-Json } catch { return $null }
  # A clip shorter than R128's 400 ms gating block has no block that passes the
  # gate, so integrated loudness comes back -inf. Feeding that to pass 2 makes
  # ffmpeg refuse the file outright ("Result too large") and the build dies on a
  # word like "and". Report the failure instead and let the caller fall back.
  if ([double]::TryParse($j.input_i, [ref]$null) -eq $false) { return $null }
  return $j
}

# Fallback for clips R128 cannot measure: match plain RMS instead. Coarser than
# loudness matching, but these are single words spliced between clips from the
# same session, so they start out close and only need nudging. Target is where
# loudnorm actually lands this material (measured: -16.4 to -17.6 dB).
$RMS_TARGET = -16.5
function MeasureRms($path) {
  $out = & $FFmpeg -hide_banner -i $path -af volumedetect -f null - 2>&1 | Out-String
  $m = [regex]::Match($out, 'mean_volume:\s*(-?[\d.]+) dB')
  if (-not $m.Success) { return $null }
  return [double]$m.Groups[1].Value
}

# Pass 2 filter string. linear=true means one gain for the whole file - no
# compression, no pumping. ffmpeg falls back to dynamic on its own if the
# needed gain would breach the true-peak ceiling, which is the right call.
function LoudnormFilter($meas) {
  "loudnorm=I=$LOUD_I`:TP=$LOUD_TP`:LRA=$LOUD_LRA" +
  ":measured_I=$($meas.input_i):measured_TP=$($meas.input_tp)" +
  ":measured_LRA=$($meas.input_lra):measured_thresh=$($meas.input_thresh)" +
  ":offset=$($meas.target_offset):linear=true"
}

# --- resolve the map into a work list ---------------------------------------
# A row whose From ends in /* fans out over the folders that match, and the
# same wildcard in Pub/Dep takes the folder's own name. That is how one row
# covers every theme a pack ships without naming any of them.
# '#' in a Dep is the pack's number, '@' the set's. They are substituted here
# and nowhere else, so the numbering lives in exactly one place. A set that has
# no number is an error rather than a guess: silently inventing one would put
# clips somewhere the map does not describe, and the device would go quiet in
# the way that is hardest to see.
function DepPath($dep, $pack, $set) {
  if ($null -eq $dep) { return $null }
  if ($dep -like '*#*') {
    if (-not $PACKNUM.Contains($pack)) { throw "no number allocated for pack '$pack' - add it to `$PACKNUM" }
    $dep = $dep -replace '#', $PACKNUM[$pack]
  }
  if ($dep -like '*@*') {
    if (-not ($SETNUM.ContainsKey($pack) -and $SETNUM[$pack].Contains($set))) {
      throw "no number allocated for set '$set' in pack '$pack' - add it to `$SETNUM"
    }
    $dep = $dep -replace '@', $SETNUM[$pack][$set]
  }
  return $dep
}

function ExpandRow($row) {
  # The '*' may sit anywhere in From, not only at the end. 'themes/*' fans out
  # over the sets; 'themes/*/day' fans out over the same sets and then digs one
  # level further. Splitting on the starred SEGMENT rather than taking
  # Split-Path's parent is what lets the second form exist - the version this
  # replaced read 'themes/*/day' as parent 'themes/*', globbed a literal star,
  # and found nothing without saying so.
  $segs = @($row.From -split '/')
  $star = [Array]::IndexOf($segs, '*')
  if ($star -lt 0) {
    return @(@{ Pack = $row.Pack; From = $row.From; Pub = $row.Pub; Profile = $row.Profile
                Dep  = DepPath $row.Dep $row.Pack $null })
  }
  $parent = if ($star -eq 0) { '' } else { ($segs[0..($star - 1)]) -join '/' }
  $rest   = if ($star -ge $segs.Count - 1) { '' } else { ($segs[($star + 1)..($segs.Count - 1)]) -join '/' }
  $base   = if ($parent) { Join-Path (Join-Path $Source $row.Pack) ($parent -replace '/',$SEP) }
            else         { Join-Path $Source $row.Pack }
  if (-not (Test-Path $base)) { return @() }
  # Folders starting '_' are source-side only - masters, alternates, the
  # original a clip was cut from. They live beside the clip they explain
  # (see ROADMAP #81) and must never become a set: without this filter
  # ExpandRow turns EVERY directory under themes/ into a map row, so
  # themes/_source would be built, given a pak/#/set/@ destination, and
  # looked up in $SETNUM, which knows only trip and birthday.
  Get-ChildItem $base -Directory | Where-Object { $_.Name -notlike '_*' } | ForEach-Object {
    $n    = $_.Name
    $from = (@($parent, $n, $rest) | Where-Object { $_ }) -join '/'
    # A DEEPER row is optional per set. Most sets ship no day/ folder, and
    # warning once per set for a directory nobody was ever required to create
    # would bury the warnings that mean something.
    if ($rest -and -not (Test-Path (Join-Path (Join-Path $Source $row.Pack) ($from -replace '/',$SEP)))) { return }
    @{ Pack = $row.Pack; From = $from; Profile = $row.Profile
       Pub  = $row.Pub -replace '\*', $n
       Dep  = DepPath $row.Dep $row.Pack $n }
  }
}

# One logical clip may exist as both .wav and .mp3 - a master and an older
# encode of it. The master wins. Choosing here rather than encoding both is
# what stops the build from racing itself to write the same output twice, and
# means an id that is mp3-only (never re-mastered) still ships.
function PickSources($dir) {
  $files = Get-ChildItem $dir -File -Include *.wav,*.mp3 -ErrorAction SilentlyContinue
  if (-not $files) { $files = Get-ChildItem (Join-Path $dir '*') -File -Include *.wav,*.mp3 -ErrorAction SilentlyContinue }
  $byStem = @{}
  foreach ($f in $files) {
    $stem = [IO.Path]::GetFileNameWithoutExtension($f.Name)
    if (-not $byStem.ContainsKey($stem) -or $f.Extension -eq '.wav') { $byStem[$stem] = $f }
  }
  return $byStem.Values
}

# --- per-pack build settings: pack.json "build" -------------------------------
# A pack ships on its own, so what it ships is decided per pack, in the pack's
# own committed manifest - a build is then reproducible from the source tree
# alone. Keys are the clip's path inside the pack without extension, forward
# slashes, exactly as the source tree spells it:
#
#   "build": {
#     "exclude": ["themes/christmas/today-2"],          // not built, not shipped
#     "clips":   { "themes/christmas/xmas-1-line": { "bitrate": "24k" } }
#   }
#
# An excluded clip is pruned from the output like a retired one. A bitrate is
# per clip and overrides the profile's; the RATE never is, because 'count'
# is pinned for a reason (see $profiles).
$packCfg = @{}
function PackCfg($pack) {
  if ($packCfg.ContainsKey($pack)) { return $packCfg[$pack] }
  $cfg = @{ Exclude = @{}; Bitrate = @{} }
  $pj = Join-Path (Join-Path $Source $pack) 'pack.json'
  if (Test-Path $pj) {
    $b = (Get-Content $pj -Raw | ConvertFrom-Json).build
    if ($b) {
      foreach ($x in @($b.exclude)) { if ($x) { $cfg.Exclude[[string]$x] = $true } }
      if ($b.clips) {
        foreach ($pr in $b.clips.PSObject.Properties) {
          $br = [string]$pr.Value.bitrate
          if (-not $br) { continue }
          if ($br -notmatch '^\d{2,3}k$') { throw "${pack}: build.clips.$($pr.Name).bitrate '$br' is not like 24k" }
          $cfg.Bitrate[$pr.Name] = $br
        }
      }
    }
  }
  $packCfg[$pack] = $cfg
  return $cfg
}

# The bitrate each published clip was last encoded at, so a changed override
# re-encodes (the timestamp test cannot see it). Beside the published tree,
# never inside a shipped folder.
$clipStampPath = Join-Path $Build '.clip-bitrates.json'
$clipStamp = @{}
if (Test-Path $clipStampPath) {
  (Get-Content $clipStampPath -Raw | ConvertFrom-Json).PSObject.Properties |
    ForEach-Object { $clipStamp[$_.Name] = [string]$_.Value }
}
$excluded = @()

$work = @()
foreach ($row in $MAP) {
  foreach ($r in ExpandRow $row) {
    $dir = Join-Path (Join-Path $Source $r.Pack) ($r.From -replace '/',$SEP)
    if (-not (Test-Path $dir)) { Write-Warning "map row has no source folder: $($r.Pack)/$($r.From)"; continue }
    $cfg = PackCfg $r.Pack
    foreach ($f in PickSources $dir) {
      $stem = [IO.Path]::GetFileNameWithoutExtension($f.Name)
      $key  = "$($r.From)/$stem"
      if ($cfg.Exclude.ContainsKey($key)) { $excluded += "$($r.Pack)/$key"; continue }
      $name = $stem + '.mp3'
      $work += @{
        Src     = $f
        Profile = $r.Profile
        Bitrate = $cfg.Bitrate[$key]
        PubRel  = (Join-Path (Join-Path $r.Pack ($r.Pub -replace '/',$SEP)) $name)
        DepRel  = if ($null -eq $r.Dep) { $null }
                  elseif ($r.Dep -eq '') { $name }
                  else { (Join-Path ($r.Dep -replace '/',$SEP) $name) }
      }
    }
  }
}
if (-not $work) { throw "no audio found under $Source" }

# --- build ------------------------------------------------------------------
$enc = 0; $skipped = 0; $srcBytes = 0; $outBytes = 0
$expectPub = New-Object System.Collections.Generic.HashSet[string]
$expectDep = New-Object System.Collections.Generic.HashSet[string]
$newStamp  = [ordered]@{}

foreach ($w in $work) {
  $f = $w.Src
  $p = $profiles[$w.Profile]
  $pubPath = Join-Path $Build $w.PubRel
  [void]$expectPub.Add($w.PubRel)
  if ($w.DepRel) { [void]$expectDep.Add($w.DepRel) }
  $srcBytes += $f.Length

  foreach ($d in @((Split-Path $pubPath -Parent))) {
    if (-not (Test-Path $d)) {
      if ($WhatIf) { Write-Host "  mkdir $d" } else { New-Item -ItemType Directory -Force -Path $d | Out-Null }
    }
  }

  # Up to date? Compare write times; -Force overrides.
  # Freshness is by timestamp, so a changed -Rate would silently do nothing:
  # the sources haven't moved, and every output looks current. $rateChanged
  # makes the setting part of the test for the profiles it can affect.
  $br = if ($w.Bitrate) { $w.Bitrate } else { $p.Bitrate }
  $brWas = $clipStamp[$w.PubRel]
  $brMoved = if ($brWas) { $brWas -ne $br } else { [bool]$w.Bitrate }
  $fresh = (Test-Path $pubPath) -and -not $Force -and
           -not $profStale[$w.Profile] -and -not $brMoved -and
           ((Get-Item $pubPath).LastWriteTimeUtc -ge $f.LastWriteTimeUtc)
  $newStamp[$w.PubRel] = $br

  if ($p.Rate) {
    $rate    = [int]$p.Rate
    $rateTxt = "$rate Hz pinned"
  } elseif ($rateCeiling -eq 0) {
    $rate    = SourceRate $f.FullName
    $rateTxt = "source rate"
  } else {
    $src     = SourceRate $f.FullName
    $rate    = [Math]::Min($src, $rateCeiling)
    $rateTxt = if ($rate -lt $src) { "$rate Hz (from $src)" } else { "$rate Hz" }
  }

  if ($WhatIf) {
    $to = if ($w.DepRel) { "$($w.PubRel)  +  $($w.DepRel)" } else { "$($w.PubRel)  (published only)" }
    Write-Host ("  {0} {1}  ->  {2}  ({3} {4})" -f $(if ($fresh) {'skip  '} else {'encode'}), $f.Name, $to, $rateTxt, $p.Bitrate)
    if (-not $fresh) { $enc++ } else { $skipped++ }
    continue
  }

  if (-not $fresh) {
    # --- pass 1: measure ----------------------------------------------------
    $filter = $null; $lufsBefore = $null
    if (-not $NoNormalize) {
      $meas = MeasureLoudness $f.FullName
      if ($meas) { $filter = LoudnormFilter $meas; $lufsBefore = $meas.input_i }
      else {
        # Too short for R128 (a one-word clip), or genuinely unmeasurable. Match
        # RMS rather than give up - a fragment left at its raw level stands out
        # badly precisely because it sits mid-sentence between normalised clips.
        $rms = MeasureRms $f.FullName
        if ($null -ne $rms) {
          $gain  = [math]::Round($RMS_TARGET - $rms, 2)
          $filter = "volume=$($gain)dB,alimiter=limit=$([math]::Pow(10, $LOUD_TP / 20.0))"
          Write-Host ("  {0}: too short to gauge loudness; RMS {1} dB -> {2} ({3:+0.0;-0.0} dB)" -f `
                      $f.Name, $rms, $RMS_TARGET, $gain) -ForegroundColor DarkGray
        } else {
          Write-Warning "$($f.Name) : loudness measurement failed; level left as recorded"
        }
      }
    }

    # --- pass 2: apply and encode -------------------------------------------
    # NB: not $args - that's a PowerShell automatic variable, and assigning to it
    # silently fails to splat. It quietly dropped the filter once already.
    $ffArgs = @("-hide_banner","-loglevel","error","-y","-i",$f.FullName,"-ac","1")
    if ($filter) { $ffArgs += @("-af",$filter) }
    # loudnorm resamples to 192 kHz internally, so state the output rate rather
    # than inheriting whatever the filter graph leaves behind.
    $ffArgs += @("-ar","$rate")
    # -map_metadata -1 drops tags: the decoder skips ID3 anyway, and on a
    # 9.9 MB partition a few hundred wasted bytes per clip is real.
    # -write_xing 1 keeps the gapless header the decoder reads to trim encoder
    # delay and frame padding - without it, composed phrases stutter.
    $ffArgs += @("-b:a",$br,"-map_metadata","-1","-write_xing","1")
    $ffArgs += $pubPath
    & $FFmpeg @ffArgs 2>&1 | Where-Object { $_ } | ForEach-Object { Write-Warning "$($f.Name) : $_" }
    if (-not (Test-Path $pubPath)) { throw "ffmpeg produced nothing for $($f.FullName)" }

    if ($null -ne $lufsBefore) {
      $shift = [math]::Round($LOUD_I - [double]$lufsBefore, 1)
      if ([math]::Abs($shift) -ge 1.0) {
        Write-Host ("  {0}: {1,6} LUFS -> {2} ({3:+0.0;-0.0} dB)" -f $f.Name, $lufsBefore, $LOUD_I, $shift) -ForegroundColor DarkGray
      }
    }
    $enc++
  } else {
    $skipped++
  }
  $outBytes += (Get-Item $pubPath).Length

  # --- copy down ----------------------------------------------------------
  # The device gets a COPY of the published byte, never its own encode. Two
  # encodes of the same master differ, and a pack whose files don't match the
  # image is a pack that re-downloads everything it already has.
  if ($w.DepRel) {
    $depPath = Join-Path $Dest $w.DepRel
    $dd = Split-Path $depPath -Parent
    if (-not (Test-Path $dd)) { New-Item -ItemType Directory -Force -Path $dd | Out-Null }
    if (-not (Test-Path $depPath) -or
        (Get-Item $depPath).LastWriteTimeUtc -lt (Get-Item $pubPath).LastWriteTimeUtc) {
      Copy-Item $pubPath $depPath -Force
    }
  }
}

# --- prune orphans ----------------------------------------------------------
# Audio with no matching source is a retired clip. Only audio extensions, and
# in $Dest only the folders this map actually writes - so www\, and anything a
# device recorded into my\, is never in scope.
$depRoots = @($MAP | ForEach-Object {
  if ($null -eq $_.Dep) { return }
  if ($_.Dep -eq '') { '' } else { ($_.Dep -split '[\\/]')[0] }
} | Select-Object -Unique)

function Prune($rootDir, $expected, $limitToRoots) {
  $gone = @()
  if (-not (Test-Path $rootDir)) { return $gone }
  foreach ($d in Get-ChildItem $rootDir -Recurse -File -Include *.wav,*.mp3) {
    $rel = $d.FullName.Substring($rootDir.Length).TrimStart('\','/')
    if ($null -ne $limitToRoots) {
      $top = if (Split-Path $rel -Parent) { ((Split-Path $rel -Parent) -split '[\\/]')[0] } else { '' }
      if ($limitToRoots -notcontains $top) { continue }      # not ours to manage
    }
    if (-not $expected.Contains($rel)) { $gone += $d }
  }
  foreach ($s in $gone) {
    $rel = $s.FullName.Substring($rootDir.Length).TrimStart('\','/')
    if ($WhatIf) { Write-Host "  remove $rel  (no longer in source)" }
    else { Remove-Item $s.FullName -Force; Write-Host "  removed $rel" -ForegroundColor DarkYellow }
  }
  return $gone
}
$stale  = @(Prune $Build $expectPub $null)
$stale += @(Prune $Dest  $expectDep $depRoots)

# --- the map, and the folders a device writes into ---------------------------
# sys/packs.json is what turns pak/1 back into "walt-imagineering". It is part
# of the floor because a device that cannot read it cannot resolve a single
# clip - and it is written WHOLE, never patched, for the same reason.
#
# The numbers must never leave the device. A manifest addresses packs by id,
# because two readers will number the same pack differently depending on the
# order they installed things; anything stored - band.bind, occasion.theme -
# keeps the slug and translates here.
if (-not $WhatIf) {
  # EACH PACK CARRIES ITS OWN IDENTITY, in pak/<n>/pack.json. Installing a pack
  # is then one directory write: the pack cannot drift from the filesystem
  # because it IS the filesystem. A central id->number map would be a second
  # source of truth about the same fact, and installing would be "write the
  # files, then rewrite a shared file" - with a power cut in between leaving
  # either a pack that exists and is invisible, or an entry pointing at nothing.
  #
  # This is the SAME DOCUMENT as the source and published pack.json, trimmed.
  #
  # THE LINE IS NOT "what resolves a path". That was the first cut and it was
  # wrong: it kept label and icon only because they happened to be copied into
  # the set rows, and dropped voice, summary and blurb - which are the same KIND
  # of thing - by accident of where they sit in the JSON.
  #
  # The line is: ANYTHING A SCREEN SHOWS STAYS. Anything only an author or a
  # publisher needs goes. The device serves its own web UI and may not be able
  # to reach the source, so a Themes page with only the slugs would show
  # "birthday" where the pack says "Birthday, counting down to somebody's day",
  # in Walt the Imagineer's voice.
  #
  # What still goes, and why:
  #   notes       2 KB of authoring rationale, for people editing the pack
  #   visibility  a publishing property; meaningless once installed
  #   names       the catalogue. Data for CHOOSING, queried on the source while
  #               somebody types, and it has no business on a partition shared
  #               with audio. This one is load-bearing, not a size saving.
  #
  # The whole display set costs about 210 bytes a pack against a 9.9 MB
  # partition, on a file that is still 90% smaller than its source.
  foreach ($p in $PACKNUM.Keys) {
    $srcMeta = Join-Path (Join-Path $Source $p) 'pack.json'
    $meta    = if (Test-Path $srcMeta) { Get-Content $srcMeta -Raw | ConvertFrom-Json } else { $null }

    $sets = @()
    if ($SETNUM.ContainsKey($p)) {
      foreach ($s in $SETNUM[$p].Keys) {
        $t = if ($meta -and $meta.themes) { $meta.themes | Where-Object { $_.id -eq $s } | Select-Object -First 1 } else { $null }
        $row = [ordered]@{ id = $s; n = $SETNUM[$p][$s] }
        if ($t) {
          $row.label = $t.label
          if ($t.icon)  { $row.icon  = $t.icon }
          if ($t.blurb) { $row.blurb = $t.blurb }
        }
        $sets += $row
      }
    }
    $deployed = [ordered]@{
      id    = $p
      n     = $PACKNUM[$p]
      label = if ($meta) { $meta.label } else { $p }
    }
    # kind tells a screen whether this is a voice or a cue pack, which is the
    # difference between "who speaks" and "what a tap sounds like" - two of the
    # roles a pack can fill, and a reader should be able to say which it has.
    if ($meta.kind)    { $deployed.kind    = $meta.kind }
    if ($meta.voice)   { $deployed.voice   = $meta.voice }
    if ($meta.summary) { $deployed.summary = $meta.summary }
    # occasion_only: the pack's cue/ plays only inside the window of a calendar
    # occasion that names it ("cues"), never as an always-on cue layer. The
    # device reads it here; the pack.json schedule is NOT a device switch.
    if ($meta.occasion_only -eq $true) { $deployed.occasion_only = $true }
    $deployed.sets = $sets
    $mp = Join-Path $Dest (NP "pak\$($PACKNUM[$p])\pack.json")
    New-Item -ItemType Directory -Force -Path (Split-Path $mp) | Out-Null
    Set-Content $mp ($deployed | ConvertTo-Json -Depth 6) -Encoding UTF8

    # --- anim.json: a straight copy, at the pack root beside pack.json --------
    # docs/animation-cues.md 3a. Unlike pack.json this is not trimmed - it is
    # already nothing but device-facing content (cue id -> anim + colour), so
    # there is no author-only field to strip. Optional: most packs will have
    # none, and that is today's behaviour exactly.
    #
    # No semantic validation here (an unknown cue id, an unknown animation
    # name, a bad colour) - the device already treats every one of those as
    # "ignore this line", never fatal, on purpose (an older build meeting a
    # pack authored for a newer vocabulary has to degrade, not refuse the
    # whole document). A build-time check would only catch what the device
    # already shrugs off. What IS worth catching here, cheaply, is a file that
    # will not even parse - the same reason script.jsonc's parse below is
    # wrapped in try/catch - because that is the one failure a build can see
    # and a running device cannot report back from.
    $srcAnim = Join-Path (Join-Path $Source $p) 'anim.json'
    if (Test-Path $srcAnim) {
      try { Get-Content $srcAnim -Raw | ConvertFrom-Json | Out-Null }
      catch { throw "${p}: anim.json will not parse - $($_.Exception.Message)" }
      $ap = Join-Path $Dest (NP "pak\$($PACKNUM[$p])\anim.json")
      Copy-Item $srcAnim $ap -Force
      Write-Host "  anim.json  $p -> pak\$($PACKNUM[$p])\anim.json"
    }
  }

  # --- the day rules: script.jsonc -> script.json ----------------------------
  # WHAT A SET SAYS ON A NAMED DAY, declared instead of derived from a filename.
  # docs/script-format.md is the authoring reference; this is what enforces it.
  #
  # The source is JSONC - comments and trailing commas - because a person edits
  # it a few clips at a time, and WHY a rule exists is exactly what a filename
  # could never carry. There is no stripper: ConvertFrom-Json already accepts
  # both, so this is a parse and a re-serialise, and the device goes on getting
  # the strict JSON that is all cJSON can read.
  #
  # -Depth IS MANDATORY. ConvertTo-Json defaults to 2 and this structure is five
  # deep; without it the file is written as
  #     {"days":{"13":["@{w=2; say=System.Object[]}"]}}
  # with a warning on stdout and an exit code of zero. It would ship.
  #
  # VALIDATION HAPPENS HERE, NOT ON THE DEVICE, because a device that cannot
  # speak a rule falls through to the ordinary countdown - which sounds correct.
  # A Halloween set whose one dated clip was misnamed is indistinguishable from
  # one that works, until the eighteenth of October.

  $SCRIPT_VER  = 1
  $SLOTS = @('{count}','{listener}','{listener-poss}','{owner}','{owner-poss}','{ordinary}')
  $WHENS = @('to-owner')

  # cd_logical()'s search path, in the published tree, in the device's own
  # order: the set's own folder, then THE SPEAKING PACK'S OWN common bank
  # (cd_tier_path() tier 1, the row added for #84), then the shared counting
  # bank. Every id is a POOL, so the bare file and any -N take both answer for
  # it (audio.c, audio_variants).
  #
  # The middle entry was missing until 19 Sep 2026, and only the build was
  # wrong: a rule naming the Caretaker's own `lead` or `tail`, which live in
  # halloween-caretaker/common, plays correctly on the device and still failed
  # the build with "names '<id>', which is not in the built set". Found by the
  # pack website session while authoring Halloween.
  function ClipBuilt($pack, $set, $id) {
    $segs = @($id -split '/')
    $leaf = $segs[-1]
    $sub  = if ($segs.Count -gt 1) { ($segs[0..($segs.Count - 2)]) -join $SEP } else { '' }
    foreach ($d in @((Join-Path $Build (NP "$pack\themes\$set")), (Join-Path $Build (NP "$pack\common")), (Join-Path $Build (NP 'system\shared')))) {
      $dd = if ($sub) { Join-Path $d $sub } else { $d }
      if (-not (Test-Path $dd)) { continue }
      if (Test-Path (Join-Path $dd "$leaf.mp3")) { return $true }
      $rx = '^' + [regex]::Escape($leaf) + '-\d+$'
      if (@(Get-ChildItem (Join-Path $dd '*') -File -Include *.mp3 -ErrorAction SilentlyContinue |
            Where-Object { $_.BaseName -match $rx }).Count) { return $true }
    }
    return $false
  }

  # Which <key> values exist on disk for one pattern - "open<key>" finds open1,
  # open2, ... The take suffix is stripped first, because open1-2.mp3 is take two
  # of open1 and not a key of its own.
  function KeysFor($pack, $set, $pattern) {
    $segs = @($pattern -split '/')
    $leaf = $segs[-1]
    $sub  = if ($segs.Count -gt 1) { ($segs[0..($segs.Count - 2)]) -join $SEP } else { '' }
    $rx   = '^' + ([regex]::Escape($leaf) -replace '<key>', '(\d+)') + '$'
    $found = @()
    foreach ($d in @((Join-Path $Build (NP "$pack\themes\$set")), (Join-Path $Build (NP "$pack\common")), (Join-Path $Build (NP 'system\shared')))) {
      $dd = if ($sub) { Join-Path $d $sub } else { $d }
      if (-not (Test-Path $dd)) { continue }
      foreach ($f in @(Get-ChildItem (Join-Path $dd '*') -File -Include *.mp3 -ErrorAction SilentlyContinue)) {
        $stem = $f.BaseName -replace '-\d+$',''
        if ($stem -match $rx) { $found += [int]$Matches[1] }
      }
    }
    return @($found | Sort-Object -Unique)
  }

  $scriptErr   = @()
  $scriptWrite = @()

  foreach ($p in $SETNUM.Keys) {
    foreach ($set in $SETNUM[$p].Keys) {
      $srcScript = Join-Path $Source (NP "$p\themes\$set\script.jsonc")
      if (-not (Test-Path $srcScript)) { continue }
      $who = "$p/$set"

      try { $doc = Get-Content $srcScript -Raw | ConvertFrom-Json }
      catch { $scriptErr += "${who}: script.jsonc will not parse - $($_.Exception.Message)"; continue }

      $named = New-Object System.Collections.Generic.HashSet[string]
      $out   = [ordered]@{ v = $SCRIPT_VER }

      foreach ($sec in @('days','during','after')) {
        $tbl = $doc.PSObject.Properties[$sec]
        if (-not $tbl) { continue }
        $spans   = @{}
        $secOut  = [ordered]@{}

        foreach ($k in @($tbl.Value.PSObject.Properties.Name)) {
          # "13", "1-12" or "7+". `-` separates, `+` extends.
          $m = [regex]::Match($k, '^(\d{1,4})(?:\+|-(\d{1,4}))?$')
          if (-not $m.Success) { $scriptErr += "${who}: $sec key '$k' is not N, N-M or N+"; continue }
          $lo = [int]$m.Groups[1].Value
          $hi = if ($m.Groups[2].Success) { [int]$m.Groups[2].Value }
                elseif ($k.EndsWith('+'))  { 9999 } else { $lo }
          if ($hi -lt $lo) { $scriptErr += "${who}: $sec key '$k' counts backwards"; continue }

          # An exact tie has NO tie-break the firmware could apply: narrower
          # wins, and these are the same width. Refused here rather than settled
          # by whichever key cJSON happened to hand back first.
          if ($spans.ContainsKey("$lo..$hi")) {
            $scriptErr += "${who}: $sec '$k' and '$($spans["$lo..$hi"])' cover exactly the same span"
            continue
          }
          $spans["$lo..$hi"] = $k

          $raw = @($tbl.Value.PSObject.Properties[$k].Value)
          if (-not $raw.Count) { $scriptErr += "${who}: $sec '$k' is empty"; continue }

          # TWO SPELLINGS: a list of strings is one line; a list of objects is a
          # set of alternatives. The object wrapper only earns itself when there
          # is a weight or a condition to carry.
          $alts = if ($raw[0] -is [string]) { @(@{ say = $raw }) }
                  else { @($raw | ForEach-Object {
                    $h = @{ say = @($_.say) }
                    if ($null -ne $_.w)    { $h.w    = $_.w }
                    if ($null -ne $_.when) { $h.when = $_.when }
                    $h }) }

          $emit = @()
          foreach ($a in $alts) {
            $say = @($a.say)
            if (-not $say.Count) { $scriptErr += "${who}: $sec '$k' has an alternative with no 'say'"; continue }
            if ($say.Count -gt 16) {
              $scriptErr += "${who}: $sec '$k' says $($say.Count) clips - CD_MAX_CLIPS is 16"
            }
            if ($null -ne $a.w -and ([int]$a.w -lt 1 -or [int]$a.w -gt 255)) {
              $scriptErr += "${who}: $sec '$k' has w=$($a.w); weights are 1..255"
            }
            if ($null -ne $a.when -and $WHENS -notcontains $a.when) {
              $scriptErr += "${who}: $sec '$k' has when='$($a.when)'; known conditions are: $($WHENS -join ', ')"
            }

            # --- element checks, and the {ordinary} / optional rules ---------
            $solid = $false; $hasKey = $false; $bad = $false
            foreach ($el in $say) {
              $opt  = $el.StartsWith('?')
              $body = if ($opt) { $el.Substring(1) } else { $el }
              if (-not $opt) { $solid = $true }

              if ($body -eq '{ordinary}') {
                # It can never fail, so optionality is meaningless on it, and it
                # hands back the WHOLE day - there is no half-declining.
                if ($opt)          { $scriptErr += "${who}: $sec '$k' marks {ordinary} optional; it can never fail" }
                if ($say.Count -gt 1) { $scriptErr += "${who}: $sec '$k' puts {ordinary} in a list with other elements - it must be alone" }
                continue
              }
              if ($SLOTS -contains $body) { continue }
              if ($body -match '^\{|\}$') {
                $scriptErr += "${who}: $sec '$k' has unknown slot '$body'; known slots are: $($SLOTS -join ', ')"
                $bad = $true; continue
              }
              if ($body -eq '<day>') {
                $scriptErr += "${who}: $sec '$k' has a bare '<day>' - it substitutes into a clip id; to SPEAK the number use '{count}'"
                $bad = $true; continue
              }
              if ($body -match '<key>') {
                $hasKey = $true
                if ($body -match '<day>') {
                  $scriptErr += "${who}: $sec '$k' combines <day> and <key> in '$body' - use one or the other"
                  $bad = $true
                }
                if ($body -match '-<key>') {
                  $scriptErr += "${who}: $sec '$k' spells '$body'; '-1' would read as take 1 of the pool before it - drop the hyphen (open<key>)"
                  $bad = $true
                }
              }
            }
            # An alternative of nothing but optional elements can "succeed"
            # while emitting no audio, and the tap would go silent - the one
            # invariant everything else here protects.
            if (-not $solid) {
              $scriptErr += "${who}: $sec '$k' has an alternative with no non-optional element - it could emit nothing"
              $bad = $true
            }
            if ($bad) { continue }

            # --- <key>: expand at BUILD time so the shipped file is explicit --
            if ($hasKey) {
              if ($null -eq $a.w) {
                $scriptErr += "${who}: $sec '$k' uses <key> without a 'w' - an expansion is a pool of variants, not an ordered rung"
                continue
              }
              $keys = $null
              foreach ($el in $say) {
                $body = if ($el.StartsWith('?')) { $el.Substring(1) } else { $el }
                if ($body -notmatch '<key>') { continue }
                $k2 = KeysFor $p $set $body
                # THE INTERSECTION, so open5 with no close5 makes no broken
                # alternative - and gets reported, because a half-recorded joke
                # is a state worth naming.
                $keys = if ($null -eq $keys) { $k2 } else { @($keys | Where-Object { $k2 -contains $_ }) }
              }
              $keys = @($keys)
              if (-not $keys.Count) {
                $scriptErr += "${who}: $sec '$k' uses <key> but no complete set of clips matches it"
                continue
              }
              foreach ($el in $say) {
                $body = if ($el.StartsWith('?')) { $el.Substring(1) } else { $el }
                if ($body -notmatch '<key>') { continue }
                $mine = KeysFor $p $set $body
                foreach ($miss in @($mine | Where-Object { $keys -notcontains $_ })) {
                  Write-Warning "${who}: $sec '$k' - $($body -replace '<key>', $miss) exists but its pair does not; key $miss dropped"
                }
              }
              foreach ($key in $keys) {
                $e2 = @($say | ForEach-Object { $_ -replace '<key>', $key })
                foreach ($el in $e2) {
                  $b = if ($el.StartsWith('?')) { $el.Substring(1) } else { $el }
                  if ($SLOTS -contains $b) { continue }
                  [void]$named.Add($b)
                  if (-not (ClipBuilt $p $set $b)) { $scriptErr += "${who}: $sec '$k' names '$b', which is not in the built set" }
                }
                $h = @{ w = [int]$a.w; say = $e2 }
                if ($null -ne $a.when) { $h.when = $a.when }
                $emit += $h
              }
              # The siblings are rebalanced below, once every alternative for
              # this day is known - see the scaling block after this loop.
              continue
            }

            # --- ordinary elements: resolve for every day in the range --------
            foreach ($el in $say) {
              $body = if ($el.StartsWith('?')) { $el.Substring(1) } else { $el }
              if ($SLOTS -contains $body) { continue }
              for ($d = $lo; $d -le [Math]::Min($hi, $lo + 400); $d++) {
                $id = $body -replace '<day>', $d
                # An id ending in digits is eaten by the variant scheme:
                # variant_of() (audio.c) reads 'xmas-5' as take five of 'xmas',
                # so the clip is never found and nothing says why. A '<day>'
                # makes this very easy to write without ever seeing the digit.
                if ($id -match '-(\d+)$') {
                  $scriptErr += "${who}: $sec '$k' names '$id', which reads as take $($Matches[1]) of '$($id -replace '-\d+$','')' - put a word after the number, e.g. xmas-<day>-open"
                  break
                }
                [void]$named.Add($id)
                if (-not (ClipBuilt $p $set $id)) {
                  # An OPTIONAL element that is absent is the point of the '?'.
                  if (-not $el.StartsWith('?')) {
                    $scriptErr += "${who}: $sec '$k' names '$id' (day $d), which is not in the built set"
                  }
                }
                if ($body -notmatch '<day>') { break }    # same id every day
              }
            }
            $h = @{ say = $say }
            if ($null -ne $a.w)    { $h.w    = [int]$a.w }
            if ($null -ne $a.when) { $h.when = $a.when }
            $emit += $h
          }

          # Scale the pool so an expansion does not shift the balance: every
          # weighted member ends up measured against the same total.
          $expanded = @($emit | Where-Object { $_.ContainsKey('w') })
          if ($expanded.Count) {
            $groups = @{}
            foreach ($e in $expanded) { $sig = ($e.say -join '|') -replace '\d+','#'; $groups[$sig] = 1 + [int]$groups[$sig] }
            $maxN = ($groups.Values | Measure-Object -Maximum).Maximum
            foreach ($e in $expanded) {
              $sig = ($e.say -join '|') -replace '\d+','#'
              $e.w = [Math]::Min(255, [int]$e.w * [int]($maxN / $groups[$sig]))
            }
          }

          if ($emit.Count) {
            # A single unweighted, unconditioned line writes back in the short
            # spelling it was authored in.
            # The @( ) around the whole `if` is load-bearing. Assigning the
            # result of an if-block UNROLLS it, so a rule with exactly one
            # element came out as the bare string "mile-week" instead of
            # ["mile-week"] - and countdown.c drops any day entry that is not
            # an array (day_rules_parse: `if (!cJSON_IsArray(entry)) continue`).
            # The rule then existed in the file, passed every check here, and
            # was silently ignored by every device. Found on the bench, 20 Sep
            # 2026, by a one-clip rule that would not fire.
            $secOut[$k] = @(if ($emit.Count -eq 1 -and -not $emit[0].ContainsKey('w') -and -not $emit[0].ContainsKey('when')) {
                            @($emit[0].say)
                          } else {
                            @($emit | ForEach-Object {
                              $o = [ordered]@{}
                              if ($_.ContainsKey('when')) { $o.when = $_.when }
                              if ($_.ContainsKey('w'))    { $o.w    = $_.w }
                              $o.say = @($_.say)
                              $o })
                          })
          }
        }
        if ($secOut.Count) { $out[$sec] = $secOut }
      }

      # --- sparkle: which rules light the "something is waiting" spark --------
      # Firmware contract (feature: sparkle until tapped). A SIBLING map of exact
      # rule keys per section, never a field inside a day entry: current firmware
      # drops any day entry that is not an array, so the special line itself
      # would go silent on every device that predates this. The device reads only
      # the first 2048 bytes of script.json looking for it, so it is written
      # immediately after "v" and the size is checked at write time below.
      $spk = [ordered]@{}
      $spkProp = $doc.PSObject.Properties['sparkle']
      if ($spkProp) {
        if ($spkProp.Value -isnot [System.Management.Automation.PSCustomObject]) {
          $scriptErr += "${who}: sparkle must be an object of section -> list of rule keys"
        } else {
          foreach ($sp in @($spkProp.Value.PSObject.Properties)) {
            if (@('days','during','after') -notcontains $sp.Name) {
              $scriptErr += "${who}: sparkle has unknown section '$($sp.Name)' - days, during or after"
              continue
            }
            $keys = @($sp.Value | Where-Object { $null -ne $_ } | ForEach-Object { [string]$_ })
            foreach ($sk in $keys) {
              # Exact key only: sparkle means "on a day THIS rule owns", so a key
              # that is not spelled exactly as a rule in its own section flags
              # nothing, silently, on every device.
              if (-not $out.Contains($sp.Name) -or -not $out[$sp.Name].Contains($sk)) {
                $scriptErr += "${who}: sparkle $($sp.Name) '$sk' is not a rule key in $($sp.Name) - spell it exactly as the rule (e.g. '13', '1-12', '7+')"
              } elseif (-not @($out[$sp.Name][$sk]).Count) {
                $scriptErr += "${who}: sparkle $($sp.Name) '$sk' flags a rule with nothing to say"
              }
            }
            if ($keys.Count) { $spk[$sp.Name] = @($keys) }
          }
        }
      }

      # --- show: the set's own light ladder, carried through as authored --------
      # countdown.c reads it from script.json; the device validates animation
      # names itself and ignores what it does not know.
      $showProp = $doc.PSObject.Properties['show']

      # v, then sparkle (inside the device's 2048-byte read), then the rest.
      $ordered = [ordered]@{ v = $out.v }
      if ($spk.Count) { $ordered.sparkle = $spk }
      if ($showProp) { $ordered.show = $showProp.Value }
      foreach ($sec in @('days','during','after')) { if ($out.Contains($sec)) { $ordered[$sec] = $out[$sec] } }
      $out = $ordered
      if ($spk.Count) {
        # Checked HERE, with the other day-rule problems, so an oversized
        # fragment refuses the build before any set's script.json is written.
        $pre = ([ordered]@{ v = $out.v; sparkle = $spk } | ConvertTo-Json -Depth 12)
        $preBytes = [System.Text.Encoding]::UTF8.GetByteCount($pre) + 3
        if ($preBytes -gt 2048) {
          $scriptErr += "${who}: the sparkle fragment ends at byte $preBytes, past the 2048 bytes the device reads - flag fewer rules"
        }
      }

      # Anything filed under day/ or sfx/ that no rule names is shipped and
      # unreachable - the class of waste that let preamble-full.mp3 sit on every
      # device for weeks, 246 KB, referenced by nothing. A warning and not an
      # error: a clip recorded ahead of the rule that will use it is a
      # legitimate state to be in for an afternoon.
      foreach ($sub in @('day','sfx')) {
        $dir = Join-Path $Source (NP "$p\themes\$set\$sub")
        if (-not (Test-Path $dir)) { continue }
        foreach ($f in @(Get-ChildItem (Join-Path $dir '*') -File -Include *.wav,*.mp3 -ErrorAction SilentlyContinue)) {
          $stem = $f.BaseName -replace '-\d+$',''      # a take belongs to its pool
          if (-not $named.Contains("$sub/$stem")) {
            Write-Warning "${who}: $sub/$($f.Name) is named by no rule - it will ship and can never play"
          }
        }
      }

      $scriptWrite += @{ Doc = $out; Pack = $p; Set = $set }
    }
  }

  # Nothing is written until everything validates. A tree half-updated by a
  # throw is the state that makes "just run it again" stop being safe.
  if ($scriptErr.Count) {
    $scriptErr | ForEach-Object { Write-Host "  $_" -ForegroundColor Red }
    throw "$($scriptErr.Count) problem(s) in day rules - nothing was written"
  }

  foreach ($w in $scriptWrite) {
    $json = $w.Doc | ConvertTo-Json -Depth 12
    if ($w.Doc.Contains('sparkle')) {
      # The device finds "sparkle" by reading only the first 2048 bytes, so the
      # whole fragment must end inside them - measured on the bytes as written.
      $pre = ([ordered]@{ v = $w.Doc.v; sparkle = $w.Doc.sparkle } | ConvertTo-Json -Depth 12)
      $preBytes = [System.Text.Encoding]::UTF8.GetByteCount($pre) + 3     # the UTF-8 BOM Set-Content writes
      $at = $json.IndexOf('"sparkle"')
      if ($at -lt 0 -or $at -gt $json.IndexOf('"v"') + 40) {
        throw "script.json for $($w.Pack)/$($w.Set): 'sparkle' was not written straight after 'v' - the device would not find it"
      }
      $nSpk = 0; foreach ($sv in $w.Doc.sparkle.Values) { $nSpk += @($sv).Count }
      Write-Host "  sparkle $($w.Pack)/$($w.Set): $nSpk key(s) ($(($w.Doc.sparkle.Keys | ForEach-Object { "$_ " + (@($w.Doc.sparkle[$_]) -join ',') }) -join '; ')), fragment $preBytes of 2048 bytes"
    }
    # The deployed copy AND the published one: an over-the-air install takes the
    # published tree (make-pack.ps1 enumerates every file, not only audio), so a
    # script written to only one of them gives a flashed device its dated lines
    # and an updated device silence.
    $outs = @(
      (Join-Path $Build (NP "$($w.Pack)\themes\$($w.Set)\script.json")),
      (Join-Path $Dest  (NP "pak\$($PACKNUM[$w.Pack])\set\$($SETNUM[$w.Pack][$w.Set])\script.json"))
    )
    foreach ($o in $outs) {
      New-Item -ItemType Directory -Force -Path (Split-Path $o) | Out-Null
      Set-Content $o $json -Encoding UTF8
    }
    # Read back rather than trust the writer. A -Depth truncation still produces
    # valid JSON that still parses - it just says "System.Object[]" where the
    # sentence was, and would only surface as a silence in December.
    if ((Get-Content $outs[1] -Raw) -match 'System\.Object\[\]|@\{') {
      throw "script.json for $($w.Pack)/$($w.Set) was truncated by ConvertTo-Json - raise -Depth"
    }
    Write-Host "  script $($w.Pack)/$($w.Set) -> pak\$($PACKNUM[$w.Pack])\set\$($SETNUM[$w.Pack][$w.Set])\script.json (v$SCRIPT_VER)"
  }

  # All that stays central is the allocation counter, and only because it is the
  # one fact a scan CANNOT recover. Numbers are never reused: remove pak/3 and
  # the highest on disk is 2, so a scan would hand 3 to the next pack installed
  # and every reference that survived the removal would point at a different
  # character. The counter has to outlive the directory.
  $nextPath = Join-Path $Dest (NP 'sys\next-pack')
  New-Item -ItemType Directory -Force -Path (Split-Path $nextPath) | Out-Null
  $next = [int](([int[]]$PACKNUM.Values | Measure-Object -Maximum).Maximum) + 1
  Set-Content $nextPath "$next" -Encoding ASCII -NoNewline

  # my/ is authored at the DEPLOYED end - recorded in a browser, by the person
  # holding the reader, of their own family. Those clips exist nowhere else and
  # must never be published. Created empty here so the device never has to make
  # a directory before it can save the first one, and so the layout is legible
  # in an image somebody is inspecting.
  foreach ($d in 'my\name', 'my\cue', 'my\set') {
    New-Item -ItemType Directory -Force -Path (Join-Path $Dest (NP $d)) | Out-Null
  }
}

# --- report -----------------------------------------------------------------
Write-Host ""
Write-Host "profiles:" -ForegroundColor Cyan
foreach ($k in $profiles.Keys | Sort-Object) {
  $p = $profiles[$k]
  $unpinned = if ($rateCeiling) { "<=$rateCeiling Hz" } else { "source rate" }
  $how = if ($p.Rate) { "mp3 $($p.Rate) Hz $($p.Bitrate)" } else { "mp3 $unpinned $($p.Bitrate)" }
  Write-Host ("{0,-8} {1,-24} {2}" -f $k, $how, $p.What)
}
Write-Host ""
$norm = if ($NoNormalize) { "levels left as recorded" } else { "matched to $LOUD_I LUFS / $LOUD_TP dBTP" }
Write-Host "encoded $enc, up-to-date $skipped, removed $($stale.Count)  ($norm)"
$ceilTxt = if ($rateCeiling) { "$rateCeiling Hz ceiling" } else { "source rate kept" }
Write-Host "rate    : $ceilTxt ('count' pinned at $($profiles['count'].Rate) Hz regardless)"
if ($rateChanged -and $rateWas -ne "") { Write-Host "          changed from '$rateCeilWas' - unpinned clips re-encoded" -ForegroundColor DarkYellow }
$moved = @($profiles.Keys | Sort-Object | Where-Object { $wasBitrate.Count -gt 0 -and $wasBitrate[$_] -ne $profiles[$_].Bitrate })
if ($moved) { Write-Host ("bitrate : " + (($moved | ForEach-Object { "$_ $($wasBitrate[$_]) -> $($profiles[$_].Bitrate)" }) -join ', ') + " - those clips re-encoded") -ForegroundColor DarkYellow }
if (-not $WhatIf) {
  Set-Content $rateStampPath $encStamp -Encoding ASCII -NoNewline
  Set-Content $clipStampPath ($newStamp | ConvertTo-Json -Depth 2) -Encoding UTF8
}
if ($excluded.Count) {
  Write-Host ""
  Write-Host ("excluded by pack.json build.exclude: {0} clip(s)" -f $excluded.Count) -ForegroundColor DarkYellow
  $excluded | ForEach-Object { Write-Host "  $_" -ForegroundColor DarkGray }
}
$overridden = @($work | Where-Object { $_.Bitrate })
if ($overridden.Count) {
  Write-Host ("per-clip bitrate from pack.json build.clips: {0} clip(s)" -f $overridden.Count) -ForegroundColor DarkGray
}

$held = @($work | Where-Object { -not $_.DepRel })
if ($held.Count) {
  Write-Host ""
  Write-Host ("published but NOT deployed: {0} clips" -f $held.Count) -ForegroundColor DarkYellow
  Write-Host "  the name bank. countdown.c has no name resolution yet (task #17), so" -ForegroundColor DarkGray
  Write-Host "  flashing these would spend the partition on audio nothing can play." -ForegroundColor DarkGray
}

if (-not $WhatIf) {
  $total = (Get-ChildItem $Dest -Recurse -File | Measure-Object -Property Length -Sum).Sum
  $pct   = [math]::Round(100 * $total / $PARTITION, 1)
  Write-Host ""
  Write-Host ("source   : {0,8:N0} KB" -f ($srcBytes/1KB))
  Write-Host ("published: {0,8:N0} KB  ({1:N1}x smaller)" -f ($outBytes/1KB), $(if ($outBytes) { $srcBytes/$outBytes } else { 0 }))
  Write-Host ("on disk  : {0,8:N0} KB of {1:N0} KB partition  ({2}% used)" -f ($total/1KB), ($PARTITION/1KB), $pct)
  if ($pct -gt 75) {
    Write-Warning "Over 75% full. The asset OTA writes <name>.new before renaming, so it needs room for a second copy of the largest file it replaces."
  }
  Write-Host ""
  Write-Host "next: idf.py -C firmware build   (the LittleFS image is built from firmware\spiffs)" -ForegroundColor Cyan
}
