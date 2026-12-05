# ---------------------------------------------------------------------------
# make-pack.ps1 - build an audio pack manifest from a folder of assets.
#
# A pack is what `assets_url` on a device points at: a manifest of its own,
# holding only assets, hosted wherever that device's owner wants. It exists
# because the firmware manifest is public - anything listed there is published,
# with no unlisted state - so a personal voice bank cannot live in it.
#
#   .\make-pack.ps1 -Source ..\firmware\spiffs -Out C:\host\joe -BaseUrl https://example/joe/assets/
#
# Then serve C:\host\joe and point the device at <base>/pack.json.
#
# The version is DERIVED from the content, never typed. A hand-bumped number is
# a number someone forgets, and a forgotten bump means the device silently skips
# a real update - the manifest says "nothing changed" while the files say
# otherwise. Here it cannot go stale: change any file and the version changes.
# ---------------------------------------------------------------------------
[CmdletBinding()]
param(
    # Folder whose contents become the pack. Every file under it is included,
    # at the same relative path it will occupy on the device's filesystem.
    [Parameter(Mandatory)] [string] $Source,

    # Where to write pack.json and the assets/ tree that goes with it.
    [Parameter(Mandatory)] [string] $Out,

    # Public URL of that assets/ folder. Must end in '/'.
    [Parameter(Mandatory)] [string] $BaseUrl,

    # Firmware floor. A device below this defers the pack rather than applying
    # a bank whose clips its code never asks for.
    [string] $RequiresFw = "1.1.0",

    # Files to retire from devices, relative paths, e.g. -Remove chime-1.mp3
    # Keep a retirement listed until every device has synced once.
    [string[]] $Remove = @(),

    # Allow a new-layout pack below the new-layout firmware floor.
    #
    # The guard below exists because a new-layout pack normally REPLACES a
    # device's audio, and older firmware would then ask for paths the pack does
    # not contain. That is not true of an ADDITIVE pack: `remove` is explicit,
    # never implicit, so an old device installing this keeps every cd/ and
    # Program/ file it already has, goes on resolving them, and simply carries
    # a sys/ + pak/ tree it will not read until its firmware catches up.
    #
    # That is the whole point - it pre-loads the new layout while the device is
    # still reachable, so the firmware update afterwards is an app swap onto a
    # filesystem that is already correct, instead of a device that has to
    # download its own voice while mute.
    #
    # Refused outright when -Remove is non-empty: a retirement is precisely
    # what makes the old firmware ask for something that is gone, so the two
    # together are the hazard the guard was written for.
    [switch] $AdditiveForOlderFw,

    # Skip files matching these wildcards. www/ is the config page, which comes
    # from the firmware build, not from someone's audio folder.
    #
    # sys/next-pack is DEVICE STATE that merely lives under sys/. It is the
    # monotonic pack counter: media_init() takes max(highest on disk + 1,
    # stored counter), and pack numbers are never reused because a recycled
    # number silently re-points every surviving reference at a different
    # character. Shipping a build machine's copy hands a device a counter that
    # may be BEHIND its own - a device that has removed a pack carries one
    # ahead of its disk, which is the normal state after any removal - and the
    # max() cannot save it, because the file it is comparing against is the one
    # we just overwrote. It is not floor content and must never travel.
    #
    # my/ is the HOUSEHOLD'S OWN RECORDINGS, and it is here for a different
    # reason from the other three. Those are wrong to ship; this one is unsafe
    # to ship. -Source defaults to firmware/spiffs, this script pushes to the
    # public internet, and the URL is the only access control - so the day a
    # household recording lands in my/, the ordinary publish command would make
    # somebody's voice fetchable by anyone holding the link. The firmware
    # already refuses to RETIRE anything under my/ (assets.c:112-116) because it
    # is the one category that cannot be re-downloaded from anywhere; refusing
    # to PUBLISH it is the same rule pointed the other way, and it was missing.
    # Empty today, which is why this is a latent hole rather than a live one.
    [string[]] $Exclude = @('www/*', 'installed.json', 'sys/next-pack', 'my/*'),

    # Run every check and report what would be published, and WRITE NOTHING -
    # not the assets, not a sub-manifest, not pack.json. The only safe way to
    # look at a pack before it lands in a directory a device is already reading.
    [switch] $WhatIf
)

$ErrorActionPreference = 'Stop'

# Write UTF-8 with NO byte-order mark, whichever PowerShell is running.
#
# `Set-Content -Encoding UTF8` is BOM-less under pwsh 7 and BOM'd under Windows
# PowerShell 5.1 - so the same script produced different bytes depending on the
# shell somebody happened to open, and a manifest published from 5.1 arrived
# with EF BB BF on the front. ESP-IDF's cJSON skips it (verified on hardware),
# but nothing else has to: strict JSON parsers reject a BOM outright, and a
# manifest is read by tooling as well as by the device.
#
# It also perturbs nothing about the content while changing the bytes, which is
# the worst kind of difference to debug later.
function Write-JsonUtf8 {
    param([string] $Path, [string] $Text, [switch] $NoNewline)
    if (-not $NoNewline) { $Text = $Text + "`n" }
    $full = if ([System.IO.Path]::IsPathRooted($Path)) { $Path }
            else { Join-Path (Get-Location).Path $Path }
    [System.IO.File]::WriteAllText($full, $Text, (New-Object System.Text.UTF8Encoding $false))
}

if (-not $BaseUrl.EndsWith('/')) { $BaseUrl += '/' }
$Source = (Resolve-Path $Source).Path
$assetsOut = Join-Path $Out 'assets'
# Not created here. Nothing under $Out is touched until every check has passed
# - see "write" at the bottom.

# The first firmware that reads the new layout (`pak/<n>/set/<id>/`, `sets/<id>/`,
# `cues/`, a flattened `cd/`). A pack built from that tree and applied by an older build
# installs files nothing ever asks for: the device goes quiet in the ways that
# are hardest to see - a missing tail, a countdown that shrugs - and looks
# updated the whole time. requires_fw is the only thing standing in front of
# that, and it defaults low for the old layout's sake, so it gets checked here.
$NEW_LAYOUT_FW = [version]"1.6.0"
$sawNewLayout  = $false

$entries = @()      # goes in the main manifest
$subs    = @{}      # set name -> entries, each written as its own sub-manifest
$parts   = @{}      # "<pack>-common|name|cue" -> entries, likewise
$srcOf   = @{}      # manifest path -> source file, copied only after the checks
$copied  = 0

Get-ChildItem $Source -Recurse -File | Sort-Object FullName | ForEach-Object {
    $rel = $_.FullName.Substring($Source.Length + 1) -replace '\\', '/'
    foreach ($pat in $Exclude) { if ($rel -like $pat) { return } }

    # Refused BEFORE the copy, not merely before the manifest.
    #
    # The assertion after this loop catches a my/ path that reached the
    # manifest - but by then this line has already written the file into
    # $Out\assets, and THAT is the tree `wrangler deploy` uploads. The host is
    # an assets-only Worker ("assets": { "directory": "./public" }): it serves
    # every file under that folder BY PATH and never reads pack.json. So a
    # recording staged here and orphaned by a later throw is still published -
    # by the next run that succeeds, because $Out is a persistent directory
    # (publish-pack.ps1 points it at <deploy>\public\<secret>) which this
    # script copies into and never clears. The manifest would be clean and
    # somebody's child would be fetchable at <base>/my/... regardless.
    #
    # A refusal that leaves the file on the server is not a refusal, so the
    # check has to run while the clip is still only on the source disk.
    #
    # Fires only when -Exclude was overridden past my/: the default list skips
    # these above and never reaches this line.
    if ($rel -like 'my/*') {
        throw "REFUSING TO PUBLISH: $rel is under my/ - the household's own recordings, " +
              "which exist nowhere else and cannot be re-downloaded. The pack URL is public, " +
              "and the deploy serves every staged file by path whether a manifest names it or not."
    }

    $hash = (Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLower()

    # NOT COPIED HERE. This loop used to copy each file into $Out\assets as it
    # hashed it, and every cap and floor check below ran afterwards - so a
    # refused pack (144 files against the 128 cap) had already overwritten
    # assets IN PLACE under a pack.json still listing the old sha256s, and a
    # device syncing from that directory saw hash mismatches. The same class of
    # bug as the my/ note above, for every file. Collected now; copied at the
    # bottom, once nothing is left that can refuse.
    $srcOf[$rel] = $_.FullName

    $e = [pscustomobject]@{ path = $rel; sha256 = $hash; bytes = $_.Length }

    # Each occasion becomes its own sub-manifest. Not for tidiness: the device
    # parses a whole document at once, so one flat list of ~270 files blows both
    # the 128-entry cap and the 16 KB buffer. Split, and peak memory is one
    # set's worth no matter how many sets exist. It also means editing a single
    # Christmas line republishes ~6 KB instead of re-listing everything.
    # THREE layouts, because a pack may be built from any of the trees this has
    # been through, and the packer being one migration behind the firmware is
    # exactly how the live pack came to be two weeks stale and unbuildable:
    #
    #   pak/<n>/set/<id>/...   current - packs are numbered, sets live inside one
    #   sets/<id>/...          the intermediate shape
    #   cd/sets/<id>/...       the original
    #
    # A pak-scoped set keys on BOTH numbers ("1-2"), because set 1 of pack 1 and
    # set 1 of pack 2 are different sets that happen to share an id. Keying on
    # the set id alone would fold two unrelated occasions into one sub-manifest
    # and, being a merge rather than an error, would look like it worked.
    #
    # The older two fold into the SAME sub-manifest when both are present, which
    # keeps a half-migrated set from being split across two documents and
    # blowing the 128-entry cap from the wrong direction.
    if ($rel -match '^(sets/|cues/|pak/)' -or $rel -match '^cd/[^/]+\.(wav|mp3)$') { $sawNewLayout = $true }

    if ($rel -match '^pak/([^/]+)/set/([^/]+)/name/') {
        # A character's own readings of names leave the set's document for a
        # name part of their own, beside the shared bank. A set's lines are
        # bounded; the names a voice has read are not (Ben, 3 Dec 2026: "there
        # could be hundreds"), and devices skip the ones nobody there is called
        # (firmware namekeep.c) - so they must never be what pushes a set past
        # the device's 128-entry cap.
        $part = "$($Matches[1])-set$($Matches[2])-name"
        if (-not $parts.ContainsKey($part)) { $parts[$part] = @() }
        $parts[$part] += $e
    } elseif ($rel -match '^pak/([^/]+)/set/([^/]+)/') {
        $set = "$($Matches[1])-$($Matches[2])"
        if (-not $subs.ContainsKey($set)) { $subs[$set] = @() }
        $subs[$set] += $e
    } elseif ($rel -match '^sets/([^/]+)/' -or $rel -match '^cd/sets/([^/]+)/') {
        $set = $Matches[1]
        if (-not $subs.ContainsKey($set)) { $subs[$set] = @() }
        $subs[$set] += $e
    } elseif ($rel -match '^pak/([^/]+)/(common|name|cue)/') {
        # A pack's shared clips, names and cues get a sub-manifest each, keyed
        # on the pack number like a set. The #84 common tier alone is 43 files
        # for the Caretaker, and with sys/num, a name bank and the cue pack the
        # main manifest reached 144 against the device's 128. include is
        # generic on the device (assets.c sync_include), so a part is read
        # exactly like a set.
        $part = "$($Matches[1])-$($Matches[2])"
        if (-not $parts.ContainsKey($part)) { $parts[$part] = @() }
        $parts[$part] += $e
    } else {
        $entries += $e
    }
}

# NOTHING FROM my/ MAY LEAVE, and this is checked here as well as excluded
# above. The exclusion is a wildcard in a list somebody can edit, pass past with
# -Exclude, or route around with a junction; this is the assertion that the
# finished manifest does not contain what the list was supposed to keep out. A
# denylist states an intention. Refusing to emit the document states a fact.
#
# It throws rather than dropping, because a my/ path reaching this line means
# the operator's mental model of what they are publishing is already wrong, and
# quietly publishing the other 165 files would confirm it.
$leaked = @($entries) + @($subs.Values | ForEach-Object { $_ }) + @($parts.Values | ForEach-Object { $_ }) |
          Where-Object { $_.path -like 'my/*' } | ForEach-Object { $_.path }
if ($leaked.Count -gt 0) {
    throw "REFUSING TO PUBLISH: $($leaked.Count) file(s) under my/ reached the manifest - " +
          "$($leaked -join ', '). These are the household's own recordings and the pack URL is public."
}

# And the STAGED TREE, which is what actually gets uploaded.
#
# The two checks above both reason about the manifest. The Worker does not: it
# is assets-only, so `wrangler deploy` ships the directory and every file in it
# answers to its own URL whether pack.json mentions it or not. $Out is reused
# for every publish and nothing here clears it, so a my/ file staged by a run
# that later threw is still sitting there - unnamed, unnoticed, and one
# successful publish away from being served.
#
# That is the gap a manifest-only guard leaves: the refusal that stopped the
# document did not take the file back off the disk it was about to be sent from.
$stray = @(Get-ChildItem (Join-Path $assetsOut 'my') -Recurse -File -ErrorAction SilentlyContinue)
if ($stray.Count -gt 0) {
    throw "REFUSING TO PUBLISH: $($stray.Count) file(s) under my/ are staged in $assetsOut, " +
          "left by an earlier run. No manifest names them, but the deploy serves the directory " +
          "rather than pack.json, so they would go out anyway. Delete $assetsOut\my first."
}

# AND NOTHING FROM my/ MAY BE RETIRED EITHER. The two guards above both reason
# about what this pack SENDS; `-Remove` is the other half of the document and
# went through completely unchecked, straight into $pack.assets.remove below.
#
# The asymmetry that makes this dangerous: v2 refuses a protected `remove`
# itself (assets.c:535 -> is_protected(), which covers sys/ and my/), but
# **v1 has no such check at all** - its remove loop tests only path_ok()
# (MagicMaker/firmware/main/assets.c:356-372). So one `-Remove my/name/joe.mp3`
# produces a manifest that a v2 device refuses and a 1.5.0 device HONOURS. Any
# device that has not upgraded yet, or that has rolled back, deletes the one
# category of file that exists nowhere else and cannot be re-downloaded.
#
# The firmware guard therefore cannot be the only guard, because the firmware
# that needs guarding is already published and will never change. The tool is
# the last place a my/ retirement can be stopped for every device at once.
#
# sys/ is here for the ordinary reason - it is the floor, and a floor a
# download can take away is not a floor - and it is cheap to state twice.
$badRemove = @($Remove | Where-Object { $_ -like 'my/*' -or $_ -like 'sys/*' })
if ($badRemove.Count -gt 0) {
    throw ("REFUSING TO PUBLISH: -Remove names protected path(s) - $($badRemove -join ', '). " +
           "my/ is the household's own recordings and exists nowhere else; sys/ is the floor. " +
           "v2 refuses these itself, but v1 does NOT - it checks only path_ok - so this " +
           "manifest would be honoured by any device still on 1.5.0 or rolled back to it.")
}

# `Program/` and `cd/` are deliberately NOT in that list, and the reason is
# worth stating because three places in the tree claim otherwise.
#
# Retiring the v1 tree is step 4 of the documented migration - the whole point
# of publishing an additive pack first is that a later pack cleans up. A guard
# that refused `Program/` by name would make the only tidy-up step in the plan
# unexpressible, which is why it does not exist in assets.c either despite
# SHIPPING.md, ROADMAP.md and make-migration-pack.py all saying it does.
#
# What actually makes a Program/ retirement safe is TIMING, not the path: it
# must not be published while any device could still roll back onto v1, because
# v1's only prompt vocabulary and its only help pool live there
# (MagicMaker/firmware/main/config.h:156-186, needhelp.c:9). `-RequiresFw`
# already expresses that - a retirement pack floored at the v2 version is
# deferred by a device still on v1 - so the guard below checks the floor rather
# than the name.
$retiresV1Tree = @($Remove | Where-Object { $_ -like 'Program/*' -or $_ -like 'cd/*' })
if ($retiresV1Tree.Count -gt 0) {
    $floor = $null
    if (-not [version]::TryParse($RequiresFw, [ref]$floor)) { throw "-RequiresFw '$RequiresFw' is not a version" }
    if ($floor -lt $NEW_LAYOUT_FW) {
        throw ("-Remove retires the v1 tree ($($retiresV1Tree -join ', ')) but -RequiresFw is " +
               "$RequiresFw. A device still running v1 would apply this and lose the only " +
               "prompts and help clips it has. Floor it at $NEW_LAYOUT_FW or higher, and only " +
               "publish it once no device may roll back to v1.")
    }
    Write-Host ("  RETIRING THE v1 TREE: $($retiresV1Tree -join ', '). Floored at $RequiresFw, so a " +
                "device still on v1 defers it. A device that applies this and then rolls back to " +
                "v1 is MUTE - publish only when rollback is off the table.") -ForegroundColor Yellow
}

# A remove-only pack is legitimate - "retire these, send nothing" - and the
# device supports it, so the tool must be able to express it.
$fileCount = $entries.Count +
             [int](@($subs.Values  | ForEach-Object { @($_).Count }) | Measure-Object -Sum).Sum +
             [int](@($parts.Values | ForEach-Object { @($_).Count }) | Measure-Object -Sum).Sum
if ($fileCount -eq 0 -and $Remove.Count -eq 0) { throw "No files found under $Source" }
if ($entries.Count -gt 128) { throw "$($entries.Count) files - the device caps a manifest at 128" }

if ($sawNewLayout) {
    $askedFor = $null
    if (-not [version]::TryParse($RequiresFw, [ref]$askedFor)) {
        throw "-RequiresFw '$RequiresFw' is not a version"
    }
    if ($askedFor -lt $NEW_LAYOUT_FW -and -not $AdditiveForOlderFw) {
        throw ("this pack uses the new layout (sets/, cues/, flat cd/) but -RequiresFw is " +
               "$RequiresFw. Older firmware would install it and then ask for paths it " +
               "does not contain. Pass -RequiresFw $NEW_LAYOUT_FW or higher, or " +
               "-AdditiveForOlderFw if this pack only ADDS the new tree and retires nothing.")
    }
    if ($askedFor -lt $NEW_LAYOUT_FW -and $AdditiveForOlderFw -and $Remove.Count -gt 0) {
        throw ("-AdditiveForOlderFw with -Remove is the hazard the layout guard exists for: " +
               "the retirement is what makes older firmware ask for something that is gone. " +
               "Publish the additive pack first, and retire in a later pack once every " +
               "device has taken the new firmware.")
    }
    if ($askedFor -lt $NEW_LAYOUT_FW -and $AdditiveForOlderFw) {
        Write-Host ("  additive: new layout offered to firmware $RequiresFw and up. " +
                    "Nothing is retired, so an older device keeps the tree it is using.")
    }
}

# Version = hash of (path, hash) pairs plus the retirement list, in sorted
# order. Same content, same version, on any machine; one byte different
# anywhere, different version.
#
# The removals are in the fingerprint deliberately. Leave them out and adding a
# retirement to an otherwise unchanged pack doesn't move the version - so the
# device short-circuits, and the file it was told to delete stays forever.
# Sub-manifest entries are in the fingerprint too: the top-level version is
# what the device short-circuits on, so a changed Christmas clip has to move it
# or the sub-pack would never be re-read.
$allEntries = @($entries) + @($subs.Keys | Sort-Object | ForEach-Object { $subs[$_] }) +
              @($parts.Keys | Sort-Object | ForEach-Object { $parts[$_] })
# Sorted by path, so the version depends on WHAT is published and not on which
# document a file happens to be listed in.
#
# ORDINAL, not Sort-Object. Sort-Object compares by culture, and Windows
# PowerShell 5.1 (.NET Framework) and pwsh 7 (ICU) order paths with '-' in them
# differently - so identical content got a different version per shell (3 Dec
# 2026: 39f401ad98ce from 5.1, 1dde2e2e4bdb from pwsh 7, same 184 files). A
# version that moves without the content moving makes every device re-check.
$fpLines = [string[]]@($allEntries | ForEach-Object { "$($_.path):$($_.sha256)" })
$rmLines = [string[]]@($Remove | ForEach-Object { "-$_" })
[Array]::Sort($fpLines, [StringComparer]::Ordinal)
[Array]::Sort($rmLines, [StringComparer]::Ordinal)
$fingerprint = (@($fpLines) + @($rmLines)) -join "`n"
$sha = [System.Security.Cryptography.SHA256]::Create()
$version = ([BitConverter]::ToString(
    $sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($fingerprint))
) -replace '-', '').ToLower().Substring(0, 12)

$pack = [ordered]@{
    version     = $version
    requires_fw = $RequiresFw
    assets      = [ordered]@{
        base_url = $BaseUrl
        files    = @($entries)   # @() so one file still serializes as an array
    }
}
if ($Remove.Count -gt 0) { $pack.assets.remove = @($Remove) }

# --- every document, built and checked BEFORE anything is written ----------
#
# Sub-manifests beside the main one: one per occasion (sets/) and one per
# pack for its shared clips, names and cues (parts/). On the device include is
# depth 1, resolved relative to pack.json, and every document is held to the
# same 128-entry cap and ~16 KB parse buffer - so each is sized against both
# here. `remove` stays in the top-level document only.
$docs     = [ordered]@{}    # relative path -> compact json
$docCount = @{}
$includes = @()
# NAME parts are split into numbered chunks (1-name-1, 1-name-2, ...) when one
# document would not fit. A name bank grows with every household a voice serves,
# and the device reads every chunk but fetches only the clips its own people
# need, so the manifests are the only cost of a big bank. Chunks are cut by
# sorted path, so a person's clips sit together. Everything else still throws
# at the cap: a set or a cue pack that big is a mistake, not growth.
$NAME_CHUNK = 100
foreach ($key in @($parts.Keys)) {
    if ($key -notmatch '-name$') { continue }
    $all = @($parts[$key] | Sort-Object { $_.path })
    $fits = $all.Count -le $NAME_CHUNK
    if ($fits) { $fits = (([ordered]@{ assets = [ordered]@{ base_url = $BaseUrl; files = $all } } |
                          ConvertTo-Json -Depth 6 -Compress).Length -le 15500) }
    if ($fits) { continue }
    $parts.Remove($key)
    $per = $NAME_CHUNK
    while ($true) {
        $chunks = @()
        for ($i = 0; $i -lt $all.Count; $i += $per) {
            $chunks += ,@($all[$i..([math]::Min($i + $per, $all.Count) - 1)])
        }
        $tooBig = $chunks | Where-Object {
            ([ordered]@{ assets = [ordered]@{ base_url = $BaseUrl; files = @($_) } } |
             ConvertTo-Json -Depth 6 -Compress).Length -gt 15500 }
        if (-not $tooBig) { break }
        $per = [math]::Floor($per * 3 / 4)
        if ($per -lt 1) { throw "name part '$key': a single entry does not fit a document" }
    }
    for ($c = 0; $c -lt $chunks.Count; $c++) { $parts["$key-$($c + 1)"] = @($chunks[$c]) }
}

foreach ($group in @(@{ dir = 'sets'; what = 'set'; map = $subs },
                     @{ dir = 'parts'; what = 'part'; map = $parts })) {
    foreach ($name in ($group.map.Keys | Sort-Object)) {
        $subEntries = @($group.map[$name])
        if ($subEntries.Count -gt 128) { throw "$($group.what) '$name' has $($subEntries.Count) files - the device caps a manifest at 128" }
        $subDoc = [ordered]@{
            assets = [ordered]@{ base_url = $BaseUrl; files = @($subEntries) }
        }
        $subJson = $subDoc | ConvertTo-Json -Depth 6 -Compress
        if ($subJson.Length -gt 15500) { throw "$($group.what) '$name' manifest is $($subJson.Length) bytes; the device buffer is 16 KB" }
        $ref = "$($group.dir)/$name.json"
        $docs[$ref] = $subJson
        $docCount[$ref] = $subEntries.Count
        $includes += $ref
    }
}
if ($includes.Count -gt 0) { $pack.include = @($includes) }

# Compressed, not pretty-printed: the device reads this into a fixed 16 KB
# buffer, and indentation on a hundred entries is kilobytes of nothing.
$json = $pack | ConvertTo-Json -Depth 6 -Compress
if ($json.Length -gt 15500) {
    throw "pack.json is $($json.Length) bytes - the device's buffer is 16 KB. Fewer files, or shorter paths."
}

$bytes = [int](($allEntries | Measure-Object bytes -Sum).Sum)
Write-Host "pack $version - $($allEntries.Count) file(s), $([math]::Round($bytes/1KB)) KB, requires fw $RequiresFw"
Write-Host "  main manifest : $($entries.Count) file(s), $($json.Length) bytes"
foreach ($ref in $docs.Keys) {
    Write-Host "  $($ref.PadRight(22)): $($docCount[$ref]) file(s), $($docs[$ref].Length) bytes"
}
if ($Remove.Count -gt 0) { Write-Host "  retiring: $($Remove -join ', ')" }

if ($WhatIf) {
    Write-Host "  WhatIf: every check passed and NOTHING was written to $Out" -ForegroundColor Yellow
    return
}

# --- write: assets, then sub-manifests, then pack.json LAST ------------------
#
# Nothing under $Out has been touched until this line, so every refusal above
# leaves a directory a device may be reading exactly as it was. pack.json is
# written last because it is the only document a device starts from: until it
# lands, the old pack.json and the old includes are what a sync reads. (Asset
# paths are not content-addressed, so a device syncing in the seconds while
# assets are being copied can still see a new file under an old hash; it
# refuses that file and retries on the next check. Refusals no longer cause
# that window - only a publish that is actually going ahead does.)
New-Item -ItemType Directory -Force -Path $assetsOut | Out-Null
foreach ($e in $allEntries) {
    $dst = Join-Path $assetsOut ($e.path -replace '/', '\')
    New-Item -ItemType Directory -Force -Path (Split-Path $dst) | Out-Null
    Copy-Item $srcOf[$e.path] $dst -Force
    $copied++
}
foreach ($ref in $docs.Keys) {
    $p = Join-Path $Out ($ref -replace '/', '\')
    New-Item -ItemType Directory -Force -Path (Split-Path $p) | Out-Null
    Write-JsonUtf8 $p $docs[$ref]
}
Write-JsonUtf8 (Join-Path $Out 'pack.json') $json
Write-Host "  wrote $(Join-Path $Out 'pack.json'), $($docs.Count) sub-manifest(s) and $copied file(s) to $assetsOut"
