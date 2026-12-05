# ---------------------------------------------------------------------------
# publish-pack.ps1 - build the audio pack and push it live, in one step.
#
# Wraps make-pack.ps1 + `wrangler deploy`. Use this rather than running them by
# hand: doing it in two steps invites the failure where the manifest is
# regenerated but never deployed, or deployed from the wrong folder, and the
# device then fetches a manifest whose files aren't there yet.
#
#   .\publish-pack.ps1                 # build + deploy, using saved settings
#   .\publish-pack.ps1 -WhatIf         # build only, show what WOULD deploy
#   .\publish-pack.ps1 -Remove old.mp3 # also retire a file from every device
#   .\publish-pack.ps1 -Beta           # the beta pack, on its own secret path
#   .\publish-pack.ps1 -Bench [-Beta]  # the LAN server; nothing leaves the house
#
# THREE PACKS now, matching the firmware (#40): live, beta, bench. The device
# chooses with the SAME `channel` setting that chooses its firmware, so a beta
# build and the audio it expects arrive together. Without that, a beta unit ran
# against the shipped pack - a combination nobody published or tested.
#
# Only the bare form below reaches the gift.
#
# THIS PUSHES TO THE PUBLIC INTERNET. Everything under firmware/spiffs becomes
# fetchable by anyone holding the URL. That is the licence line for the voice
# bank (personal use, not published) - an unguessable URL nobody has been given
# is one thing, a link that circulates is another.
#
# It also reaches devices in the field WITHOUT a version bump or any go-live
# step: they take new audio within 6 hours. Unlike firmware, there is no second
# switch to throw. Deploying is the change.
#
# --- settings ---------------------------------------------------------------
# The host and secret path are per-owner and MUST NOT live in this repo (this
# file is mirrored publicly; the URL is the only access control). They come
# from a settings file outside the repo:
#
#   <deploy dir>\pack.settings.json
#   { "worker": "<worker name>", "secret": "<random path segment>",
#     "host": "<worker>.<account>.workers.dev" }
#
# See docs/deployment-live.md (private) for the real values.
# ---------------------------------------------------------------------------
[CmdletBinding()]
param(
    # Where the deploy tree and pack.settings.json live. Outside the repo, so a
    # megabyte and a half of audio can never wander into a commit.
    [string] $Deploy = "C:\DEV\magicmaker-host",

    # What becomes the pack. Defaults to exactly what the device runs.
    [string] $Source = "",

    # Minimum firmware. A device below this defers the pack rather than applying
    # a bank whose clips its code never asks for.
    [string] $RequiresFw = "1.3.0",

    # Files to retire from every device, e.g. -Remove chime-1.mp3
    [string[]] $Remove = @(),

    # Publish the new-layout tree to devices still on older firmware, so the
    # layout is already on flash before their firmware moves. See the long note
    # on the same switch in make-pack.ps1: it is only safe because the pack adds
    # and never retires, and make-pack refuses it outright alongside -Remove.
    [switch] $AdditiveForOlderFw,

    # Build and report, but don't deploy. With -Bench: run every check and
    # write nothing to the bench directory.
    [switch] $WhatIf,

    # Build into the BENCH tree instead, served on the LAN by bench-serve.mjs.
    # Nothing touches Cloudflare and nothing reaches the gift.
    #
    # This is the pack's missing channel. Firmware has stable/beta/bench; there
    # is exactly ONE live pack, and (see the header above) deploying it IS the
    # change - no version bump, no go-live step, every device within six hours.
    # So iterating on audio against Cloudflare means iterating against the gift.
    #
    # requires_fw is a real guard and not a substitute: it stops a device
    # applying a pack built for firmware it does not have, but it is a floor,
    # one number, moving one way, for every device at once. It cannot express
    # "this pack is for the unit on my desk".
    [switch] $Bench,
    [string] $BenchDir = "C:\DEV\magicmaker-bench",
    [string] $BenchHost = "",    # default: this machine's LAN address

    # Publish the BETA pack rather than the live one (#40). The device picks
    # between them with the same `channel` that picks its firmware, so a beta
    # build and the audio it expects move together - a beta running against the
    # shipped pack is a pairing nobody published and nobody tested.
    #
    # On Cloudflare this is a SECOND secret path, not a suffix on the first:
    # knowing where the gift's audio lives must not hand you the beta's, exactly
    # as the telemetry worker keeps its ingest and view secrets apart. Add
    # "beta_secret" to pack.settings.json.
    #
    # On the bench it is simply pack-beta/ alongside pack/, so one server can
    # hold both and the switch itself can be tested.
    [switch] $Beta
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
if (-not $Source) { $Source = Join-Path $root "firmware\spiffs" }

if ($Bench) {
    if (-not $BenchHost) {
        $BenchHost = (Get-NetIPAddress -AddressFamily IPv4 |
                      Where-Object { $_.IPAddress -notlike '127.*' -and $_.PrefixOrigin -eq 'Dhcp' } |
                      Select-Object -First 1).IPAddress
        if (-not $BenchHost) { throw "Could not work out this machine's LAN address - pass -BenchHost" }
    }

    $leaf    = if ($Beta) { "pack-beta" } else { "pack" }
    $packDir = Join-Path $BenchDir $leaf
    $baseUrl = "http://${BenchHost}:8123/$leaf/assets/"

    Write-Host "BENCH pack - nothing goes to Cloudflare, nothing reaches the gift" -ForegroundColor Yellow
    Write-Host "building pack from $Source" -ForegroundColor Cyan
    # -WhatIf used to be checked only on the Cloudflare branch below, so
    # `-Bench -WhatIf` built and wrote into the bench directory anyway. It is
    # passed through now, and make-pack writes nothing at all.
    & (Join-Path $PSScriptRoot "make-pack.ps1") `
        -Source $Source -Out $packDir -BaseUrl $baseUrl -RequiresFw $RequiresFw -Remove $Remove -AdditiveForOlderFw:$AdditiveForOlderFw -WhatIf:$WhatIf

    if ($WhatIf) {
        Write-Host ""
        Write-Host "BENCH WhatIf - nothing was written to $packDir" -ForegroundColor Yellow
        return
    }

    $pack = Get-Content (Join-Path $packDir "pack.json") -Raw | ConvertFrom-Json

    # Verified against the DISK, not against an edge. There is no deploy step
    # here - the server reads these files directly - so the failure this guards
    # is a manifest listing a file make-pack did not copy, which is the same
    # class of bug and the only one still possible. Every INCLUDED document is
    # checked too: most of a pack's files live in sets/ and parts/.
    $docsToCheck = @($pack) + @(@($pack.include) | Where-Object { $_ } | ForEach-Object {
        Get-Content (Join-Path $packDir ($_ -replace '/', '\')) -Raw | ConvertFrom-Json
    })
    $missing = @()
    $total = 0
    foreach ($d in $docsToCheck) {
        foreach ($f in @($d.assets.files)) {
            if (-not $f) { continue }
            $total++
            $p = Join-Path $packDir ("assets\" + ($f.path -replace '/', '\'))
            if (-not (Test-Path $p)) { $missing += $f.path }
        }
    }
    if ($missing.Count) {
        throw "the manifests list $($missing.Count) file(s) that were not written: $($missing -join ', ')"
    }

    Write-Host ""
    Write-Host "BENCH pack $($pack.version) - $total file(s) in $($docsToCheck.Count) document(s), requires fw $($pack.requires_fw)" -ForegroundColor Green
    Write-Host "  $packDir"
    Write-Host ""
    Write-Host "Serve it:  node tools\bench-serve.mjs --root $BenchDir" -ForegroundColor Cyan
    Write-Host "On the device (serial):" -ForegroundColor Cyan
    if ($Beta) {
        Write-Host "  assets-url beta http://${BenchHost}:8123/$leaf/pack.json"
        Write-Host "  channel beta        # the same switch picks the firmware"
    } else {
        Write-Host "  assets-url http://${BenchHost}:8123/$leaf/pack.json"
    }
    Write-Host "  sync-media"
    return
}

$settingsPath = Join-Path $Deploy "pack.settings.json"
if (-not (Test-Path $settingsPath)) {
    throw @"
No settings at $settingsPath

Create it with:
  { "worker": "<worker name>", "secret": "<random path segment>",
    "host": "<worker>.<account>.workers.dev" }

The real values are in docs/deployment-live.md, which is NOT mirrored publicly.
"@
}
$s = Get-Content $settingsPath -Raw | ConvertFrom-Json
foreach ($k in 'worker','secret','host') {
    if (-not $s.$k) { throw "pack.settings.json is missing '$k'" }
}

# Which secret path this publish writes to. Beta gets its OWN, because the whole
# point of the split is that the gift and the desk are reachable independently -
# a suffix on the live secret would mean anyone holding the gift's URL could
# guess the beta's, and a beta pack is by definition the half-finished one.
$segment = $s.secret
if ($Beta) {
    if (-not $s.beta_secret) {
        throw @"
-Beta needs a "beta_secret" in $settingsPath

Add a second random path segment alongside the live one:
  { "worker": ..., "host": ..., "secret": "<live>", "beta_secret": "<different>" }

Make it independent of the live secret, not a suffix on it. Record it in
docs/deployment-live.md, which is NOT mirrored publicly.
"@
    }
    $segment = $s.beta_secret
    if ($segment -eq $s.secret) { throw "beta_secret must differ from secret" }
}

$packDir = Join-Path $Deploy "public\$segment"
$baseUrl = "https://$($s.host)/$segment/assets/"

if ($Beta) {
    Write-Host "BETA pack - only units on 'channel beta' will take this" -ForegroundColor Yellow
} else {
    Write-Host "LIVE pack - every device on stable takes this within 6 hours" -ForegroundColor Yellow
}

Write-Host "building pack from $Source" -ForegroundColor Cyan
& (Join-Path $PSScriptRoot "make-pack.ps1") `
    -Source $Source -Out $packDir -BaseUrl $baseUrl -RequiresFw $RequiresFw -Remove $Remove -AdditiveForOlderFw:$AdditiveForOlderFw

# robots.txt at the DEPLOY ROOT, not inside the secret segment - a crawler that
# somehow learns the host should be told to go away before it learns the path.
Set-Content (Join-Path $Deploy "public\robots.txt") "User-agent: *`nDisallow: /" -Encoding UTF8

$pack = Get-Content (Join-Path $packDir "pack.json") -Raw | ConvertFrom-Json

if ($WhatIf) {
    Write-Host ""
    Write-Host "-WhatIf: nothing deployed." -ForegroundColor Yellow
    Write-Host "  would publish pack $($pack.version) to https://$($s.host)/$segment/pack.json"
    return
}

Write-Host ""
Write-Host "deploying to $($s.host) ..." -ForegroundColor Cyan
Push-Location $Deploy
try {
    # Wrangler writes progress to stderr; don't let that read as failure.
    $prev = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
    try { npx wrangler deploy 2>&1 | ForEach-Object { "  $_" } } finally { $ErrorActionPreference = $prev }
    if ($LASTEXITCODE -ne 0) { throw "wrangler deploy failed (exit $LASTEXITCODE)" }
} finally { Pop-Location }

# Verify from outside rather than trusting the deploy's own word: fetch the
# manifest back and confirm it's the one just built. A deploy that reported
# success while serving a stale pack is the failure this catches.
$url = "https://$($s.host)/$segment/pack.json"

# Poll rather than check once. Cloudflare's edge takes a few seconds to serve a
# new deploy, and a single immediate check reports "deploy did not take" on a
# deploy that took fine - which trains you to ignore the one time it means it.
#
# Deliberately NOT cache-busted with a query string: the point is to observe
# what a DEVICE would fetch, and a device won't cache-bust either. When this
# finally matches, the pack is genuinely reachable.
$live = $null
$deadline = (Get-Date).AddSeconds(45)
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Seconds 3
    try {
        $live = (Invoke-WebRequest $url -UseBasicParsing -TimeoutSec 20).Content | ConvertFrom-Json
        if ($live.version -eq $pack.version) { break }
    } catch { $live = $null }
    Write-Host "  waiting for the edge to serve the new pack..." -ForegroundColor DarkGray
}
if (-not $live) { throw "deployed, but $url did not fetch back" }

Write-Host ""
if ($live.version -eq $pack.version) {
    Write-Host "LIVE  pack $($live.version) - $($live.assets.files.Count) file(s), requires fw $($live.requires_fw)" -ForegroundColor Green
    if ($Remove.Count) { Write-Host "      retiring: $($Remove -join ', ')" -ForegroundColor Yellow }
    Write-Host ""
    Write-Host "Devices pick this up within 6 hours. To take it now, on the device:" -ForegroundColor Cyan
    Write-Host "  sync-media"
} else {
    throw "after 45s the edge still serves version $($live.version), expected $($pack.version)"
}

# Sub-manifests have to be reachable AND current. Reachable isn't enough: the
# edge can serve a fresh pack.json alongside a stale sets/*.json, and the two
# disagree in the worst possible way - the parent retires a clip, the stale
# child still lists it, and because children are applied after the parent the
# child wins. The removal reports success and silently undoes itself.
#
# Observed exactly that. So compare each served include against the bytes just
# written, and keep waiting until they match.
foreach ($inc in @($live.include)) {
    if (-not $inc) { continue }
    $iu    = "https://$($s.host)/$segment/$inc"
    $local = (Get-Content (Join-Path $packDir ($inc -replace '/', '\')) -Raw).Trim()
    $ok    = $false
    $wait  = (Get-Date).AddSeconds(45)
    while ((Get-Date) -lt $wait) {
        try {
            $served = (Invoke-WebRequest $iu -UseBasicParsing -TimeoutSec 20).Content.Trim()
            if ($served -eq $local) { $ok = $true; break }
            Write-Host "      include $inc is stale at the edge, waiting..." -ForegroundColor DarkGray
        } catch { }
        Start-Sleep -Seconds 3
    }
    if (-not $ok) { throw "include '$inc' is stale or unreachable at $iu - devices would apply an old set" }
    Write-Host "      include $inc  ok and current" -ForegroundColor DarkGray
}
