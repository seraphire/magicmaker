<#
  release.ps1 - cut an OTA release for the MagicMaker.

  Hosting model (no duplication, no firmware changes):
    * firmware.bin -> uploaded as a GitHub *release asset* (build output, not in
      the repo)
    * audio/web assets -> served straight out of the repo via
      raw.githubusercontent.com, because firmware/spiffs is already committed
    * manifest.json -> committed to the ORPHAN `ota` branch and fetched by the
      device via raw

  Why the manifest lives on its own branch: it is a deployment artifact, not
  source. Devices poll it, so committing it to `main` means any routine code
  push is one bad merge away from telling every unit in the field to install
  something. Keeping it on a branch that holds nothing else makes publishing a
  deliberate act. Three refs, three jobs:
    -Branch         where source + assets are PUSHED  (main)
    -AssetRef       where assets are SERVED from      (the v<Version> tag)
    -ManifestBranch where the MANIFEST is published   (ota, or beta with -Beta;
                                                      each holds only itself)

  Assets are served from the tag rather than the branch because the manifest
  pins them by sha256, and a branch moves out from under that. See the comment
  by $rawBase.

  TWO CHANNELS, one repo. -Beta publishes to a SECOND orphan branch (`beta`)
  and cuts the GitHub release as a prerelease. Same host, same signing key, same
  tooling - the only difference is which branch the manifest lands on and which
  devices are looking at it. See the $manifestRef block below.

  Usage:
    tools\release.ps1 -Version 1.0.2 -Repo yourname/magicmaker
    tools\release.ps1 -Version 1.6.0.1 -Repo yourname/magicmaker -Beta
    tools\release.ps1 -Version 1.0.2 -Repo yourname/magicmaker -Assets cd/cheeky-13.wav
    tools\release.ps1 -Version 1.0.2 -Repo yourname/magicmaker -AllAssets

  -Assets paths are relative to firmware/spiffs (e.g. "cd/cheeky-13.wav").
  List only what CHANGED; the device keeps everything else it already has.
  Unlisted files are never touched - use -Remove to retire one.
#>
param(
  [Parameter(Mandatory=$true)][string]$Version,
  [string]$Repo = "",                 # "user/repo" - required unless -Bench

  # Publish to the BETA channel instead: the `beta` orphan branch, and a GitHub
  # PRERELEASE rather than a release. Stable devices never look at either.
  [switch]$Beta,

  # Publish to the BENCH: the LAN static server, no git, no tag, no release.
  # Still SIGNED - the device refuses an unsigned manifest whoever is serving
  # it, and a bench target that skipped signing would be exercising a different
  # code path from the one that matters.
  [switch]$Bench,
  [string]$BenchDir = "C:\DEV\magicmaker-bench",
  [string]$BenchHost = "",
  [int]$BenchPort = 8123,

  [string]$Branch = "main",           # branch the source+assets are PUSHED to
  [string]$AssetRef = "",             # git ref assets are SERVED from; default: the v<Version> tag
  [string]$ManifestBranch = "",       # branch the manifest is published to; default: ota, or beta with -Beta
  [string[]]$Assets = @(),
  [switch]$AllAssets,
  [string[]]$Remove = @(),
  [string]$ManifestUrl = "",     # set to relocate devices to a new manifest home
  [string]$IdfPath = "C:\esp\v5.5.2\esp-idf",
  # Outside every repo, deliberately. See the signing block below.
  [string]$KeyPath = "C:\DEV\magicmaker-host\signing\magicmaker-ota-key.pem",
  [string]$ManifestOut = "",     # also drop manifest.json here (e.g. the public repo)
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"

# Write UTF-8 with NO byte-order mark, whichever PowerShell is running.
#
# `Set-Content -Encoding UTF8` is BOM-less under pwsh 7 and BOM'd under Windows
# PowerShell 5.1, so the same script emitted different bytes depending on which
# shell was open. That matters more here than anywhere: this file is the OTA
# manifest - the thing that tells every unit in the field what to install - and
# it is read by tooling and CI as well as by the device. A strict JSON parser
# rejects a BOM outright.
function Write-JsonUtf8 {
    param([string] $Path, [string] $Text, [switch] $NoNewline)
    if (-not $NoNewline) { $Text = $Text + "`n" }
    $full = if ([System.IO.Path]::IsPathRooted($Path)) { $Path }
            else { Join-Path (Get-Location).Path $Path }
    [System.IO.File]::WriteAllText($full, $Text, (New-Object System.Text.UTF8Encoding $false))
}
$root   = Split-Path $PSScriptRoot -Parent
$fw     = Join-Path $root "firmware"
$spiffs = Join-Path $fw "spiffs"
$out    = Join-Path $root "release"

# Assets are read from the release TAG, not from $Branch.
#
# A manifest pins each asset by sha256, so the URL it names has to keep serving
# those exact bytes - and a branch does not. Push a changed index.html to main
# and every published manifest still claims the old hash while the URL now
# returns the new file. Nothing breaks the same day, because a device that
# already has the file never re-fetches it; but a device that DOES need it
# again - after a reflash wipes installed.json, say - downloads the new bytes,
# fails verification, and defers the firmware update along with it. A stale
# manifest would quietly poison a fresh unit.
#
# Tags don't move. `gh release create v$Version` makes one, and that happens
# before the manifest is published (see the ordering at the end), so the tag
# always exists by the time any device looks.
$assetRef = if ($AssetRef) { $AssetRef } else { "v$Version" }

# --- the two channels ------------------------------------------------------
#
# ONE HOST, TWO BRANCHES. Stable publishes to `ota`, beta to `beta`, and that is
# the entire difference: same repo, same signing key, same release assets, same
# script. A separate host for beta would mean a second thing to keep alive and a
# second way to be misconfigured, in exchange for nothing - the channels do not
# need to be isolated from each other, they need to be *distinguishable by the
# device*, and a different URL already does that.
#
# The firmware picks between them by NAME (`channel stable` / `channel beta`),
# not by editing a URL, so a beta manifest can never relocate the stable
# pointer. That is the property worth protecting: the shipped unit's update
# address must not be reachable from anything a bench unit fetches.
#
# On GitHub the beta build is a PRERELEASE. It still creates the tag the assets
# are served from, but it never becomes "Latest", so the repo's front page keeps
# advertising the build that is actually meant for people.
# The bench defaults to `beta` too: a bench unit is on the beta channel, and a
# folder called `ota` sitting on the bench alongside the real one is an invitation
# to confuse the two.
$manifestRef = if ($ManifestBranch) { $ManifestBranch }
               elseif ($Beta -or $Bench) { "beta" }
               else { "ota" }

if ($Bench) {
  # The third target, and the one that is not a channel: a static server on the
  # LAN. No git, no tag, no release - you are replacing this build in four
  # minutes and none of that ceremony would survive contact with that.
  #
  # It IS signed, though, and that is the point of doing it here rather than by
  # hand: the device refuses an unsigned manifest no matter who serves it, so a
  # bench that skipped signing would be exercising a different path from the one
  # that has to work in the field.
  #
  # AUDIO does not go in this manifest - the bench pack is its own thing
  # (publish-pack.ps1 -Bench), for the same reason it is on Cloudflare: two
  # mechanisms listing the same files is how they come to disagree.
  #
  # -Assets DOES work here, though, and dropping it was a mistake worth naming.
  # The config page is not audio: `www/*` is excluded from every pack on purpose
  # (it comes from the firmware build, not from an audio folder), so with assets
  # disabled the page had NO way to reach a bench device at all - only a storage
  # reflash over USB, which is exactly the cable a bench OTA exists to avoid.
  # Found by shipping a new field and watching the page come back without it.
  #
  #   .\tools\release.ps1 -Version 1.6.4 -Bench -Assets www/index.html
  if (-not $BenchHost) {
    $BenchHost = (Get-NetIPAddress -AddressFamily IPv4 |
                  Where-Object { $_.IPAddress -notlike '127.*' -and $_.PrefixOrigin -eq 'Dhcp' } |
                  Select-Object -First 1).IPAddress
    if (-not $BenchHost) { throw "Could not work out this machine's LAN address - pass -BenchHost" }
  }
  $benchBase = "http://${BenchHost}:${BenchPort}/$manifestRef"
  $rawBase   = "$benchBase/assets/"
  $relBase   = $benchBase
  $selfUrl   = "$benchBase/manifest.json"
  if ($AllAssets) {
    Write-Warning "-AllAssets on the bench would re-serve the whole audio tree; use publish-pack.ps1 -Bench for that."
    $AllAssets = $false
  }
} else {
  if (-not $Repo) { throw "-Repo is required unless you pass -Bench" }
  $rawBase  = "https://raw.githubusercontent.com/$Repo/$assetRef/firmware/spiffs/"
  $relBase  = "https://github.com/$Repo/releases/download/v$Version"
  $selfUrl  = "https://raw.githubusercontent.com/$Repo/$manifestRef/manifest.json"
}

# A beta version must sort ABOVE the stable it is based on, or devices on beta
# will not take it. version_cmp reads numbers and skips everything else, so
# "1.6.0-beta1" is compared as 1.6.0.1 - which works, and has a sharp edge worth
# naming out loud:
#
#   A DEVICE ON BETA CANNOT SIMPLY BE MOVED BACK TO STABLE. Having installed
#   1.6.0.1, it will read stable's 1.6.0 as OLDER and decline it, and sit on the
#   beta build forever with no error anywhere. Switching a unit back is a
#   deliberate act - hand-upload through setup mode, or `ota-url` once - not a
#   channel flip. See task #37.
# Keyed on the CHANNEL, not the host. The bench can serve either channel - and
# serving a stable one is how you test what a stable device would do - so
# demanding a beta-shaped version just because the target is the bench would
# block the exact experiment this rule exists to describe.
if ($manifestRef -eq 'beta' -and $Version -notmatch '^\d+(\.\d+){2,}([-.].*)?$') {
  # On the bench this is a warning, not a refusal. The convention exists so a
  # beta sorts above the stable it is BASED ON - but a bench build is often
  # simply ahead of stable outright, and a unit on the desk can always be
  # rescued over USB. Refusing there is friction with no safety behind it.
  # Publishing to the real beta branch reaches somebody else's device, so that
  # one stays an error.
  if ($Bench) {
    Write-Warning "Bench beta '$Version' has no fourth component - fine if it already sorts above stable."
  } else {
  throw @"
Beta version '$Version' has no fourth component.

A beta must sort above the stable it is based on or devices on the beta channel
will never take it. Use a fourth number or a -betaN suffix:
  1.6.0.1        (beta 1 of the work heading for 1.6.0)
  1.6.0-beta1    (same thing to version_cmp, which reads 1.6.0.1)
"@
  }
}

# By default the manifest points at itself. A device told to check this URL once
# (CLI: update-now <url>) then adopts it permanently, so you never have to enter
# setup mode just to set the update address.
if (-not $ManifestUrl) { $ManifestUrl = $selfUrl }

# --- 1. stamp the version into config.h -----------------------------------
$cfgPath = Join-Path $fw "main/config.h"
$cfg = Get-Content $cfgPath -Raw
if ($cfg -notmatch '#define\s+FW_VERSION\s+"([^"]+)"') { throw "FW_VERSION not found in config.h" }
$old = $Matches[1]
if ($old -ne $Version) {
  # -SkipBuild here would publish a manifest that says $Version over a binary
  # still reporting $old, and that is not a cosmetic mismatch - it is an
  # UPDATE LOOP. The device compares the manifest against what it is running,
  # installs, reboots, still reports $old, and installs again on the next check,
  # forever, reporting success every time.
  if ($SkipBuild) {
    throw @"
-SkipBuild with a version change ($old -> $Version).

The binary in build/ was compiled as $old, so a manifest claiming $Version would
put the device in a permanent update loop: install, reboot, still $old, install
again - succeeding every time and never arriving.

Drop -SkipBuild, or pass -Version $old.
"@
  }
  Write-Host "FW_VERSION $old -> $Version"
  ($cfg -replace '(#define\s+FW_VERSION\s+")[^"]+(")', "`${1}$Version`${2}") | Set-Content $cfgPath -NoNewline
} else { Write-Host "FW_VERSION already $Version" }

# --- 2. build --------------------------------------------------------------
if (-not $SkipBuild) {
  Write-Host "building..."
  # ESP-IDF's export.ps1 (and idf.py) write progress to stderr. With
  # $ErrorActionPreference = "Stop" that becomes a terminating NativeCommandError,
  # so drop to Continue for the duration of the toolchain calls.
  $prevEAP = $ErrorActionPreference
  $ErrorActionPreference = "Continue"
  try {
    if (-not (Get-Command idf.py -ErrorAction SilentlyContinue)) {
      $export = Join-Path $IdfPath "export.ps1"
      if (-not (Test-Path $export)) { throw "ESP-IDF not found at $IdfPath (pass -IdfPath)" }
      & $export 2>&1 | Out-Null
    }
    $log = & idf.py -C $fw build 2>&1
    $log | Select-String -Pattern 'error:|Project build complete' | ForEach-Object { "  $_" }
    if (-not ($log | Select-String -Quiet 'Project build complete')) {
      $log | Select-Object -Last 15 | ForEach-Object { "  $_" }
      throw "build failed"
    }
  } finally { $ErrorActionPreference = $prevEAP }
}
$bin = Join-Path $fw "build/magic_band_reader.bin"
if (-not (Test-Path $bin)) { throw "firmware binary missing - build failed?" }

# --- 2b. what was actually built ------------------------------------------
# firmware\sdkconfig is gitignored, and sdkconfig.defaults only fills keys that
# are MISSING - so the image is whatever this checkout's local sdkconfig says,
# not what the repo says. Check the properties a field unit depends on, in the
# built config and in the bytes, before anything is signed.
$sdk = Join-Path $fw "sdkconfig"
if (-not (Test-Path $sdk)) { throw "no $sdk - cannot verify the build configuration" }
$sdkText = Get-Content $sdk -Raw
$mustHave = @(
  'CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y',   # without it a bad image is kept, never reverted
  'CONFIG_SPIRAM=y',                           # TLS + clip buffers live there since 1.6
  'CONFIG_SPIRAM_IGNORE_NOTFOUND=y'            # ...but a board without it must still boot
)
foreach ($k in $mustHave) {
  if ($sdkText -notmatch [regex]::Escape($k)) { throw "build config is missing $k - refusing to publish (delete the key from firmware\sdkconfig and rebuild)" }
}
# The rollback-rehearsal hook aborts EVERY freshly-installed image before it is
# confirmed. Published, it would roll every unit back - and 1.5.0, which has no
# memory of a failed image, would download it again forever.
if ($sdkText -match 'CONFIG_MM_TEST_ABORT_BEFORE_VALID=y') {
  throw "MM_TEST_ABORT_BEFORE_VALID is ON in firmware\sdkconfig - this is a rollback-test build. Refusing to publish."
}
$binBytes = [System.IO.File]::ReadAllBytes($bin)
$binText  = [System.Text.Encoding]::ASCII.GetString($binBytes)
if ($binText.Contains('TEST HOOK: aborting')) {
  throw "the binary contains the rollback test hook - refusing to publish"
}
$slot = 0x300000                               # ota_0 / ota_1 in partitions.csv
if ($binBytes.Length -gt $slot) { throw "image is $($binBytes.Length) bytes; the OTA slot is $slot" }
# esp_app_desc_t.version (PROJECT_VER == FW_VERSION) at image+0x30: the version
# a later build's rollback guard compares against. It must be the one we claim.
$descVer = [System.Text.Encoding]::ASCII.GetString($binBytes, 0x30, 32).Split([char]0)[0]
if ($descVer -ne $Version) { throw "image says it is '$descVer' but this release is '$Version' - stale build?" }

# --- 3. stage --------------------------------------------------------------
if (Test-Path $out) { Get-ChildItem $out -File | ForEach-Object { [System.IO.File]::Delete($_.FullName) } }
New-Item -ItemType Directory -Force -Path $out | Out-Null
Copy-Item $bin (Join-Path $out "firmware.bin") -Force

function Sha($p) { (Get-FileHash $p -Algorithm SHA256).Hash.ToLower() }
$fwSha = Sha (Join-Path $out "firmware.bin")
$fwLen = (Get-Item (Join-Path $out "firmware.bin")).Length

# --- sign the image hash ---------------------------------------------------
# The device refuses an unsigned OTA outright, so this is not optional. Signing
# the HASH rather than the manifest keeps the manifest editable - retitle a
# release, add an asset, relocate the host - without re-signing. What's signed
# is the only thing that must not change: which bytes are the firmware.
#
# The key is NOT in this repo and must never be. History is permanent and the
# mirror to the public repo is a hand-run file copy; a key that lands in a
# commit can only be rotated, never withdrawn. Canonical copy in BitWarden.
if (-not (Test-Path $KeyPath)) {
  throw @"
No signing key at $KeyPath

The device refuses unsigned firmware over the air. Restore the key from
BitWarden, or pass -KeyPath. If it is genuinely lost, the recovery path is a
hand-flash: hold the button at power-on, join the setup AP, and upload a build
carrying a new public key - that path is deliberately not signature-checked.
"@
}
$ec = [System.Security.Cryptography.ECDsa]::Create()
$ec.ImportFromPem((Get-Content $KeyPath -Raw))
$digest = [byte[]]::new(32)
for ($i = 0; $i -lt 32; $i++) { $digest[$i] = [Convert]::ToByte($fwSha.Substring($i*2, 2), 16) }
# DER, not the raw r||s .NET defaults to - mbedtls_pk_verify expects a DER
# ECDSA-Sig-Value. Getting this wrong fails only on the device, silently.
$fwSig = [Convert]::ToBase64String(
  $ec.SignHash($digest, [System.Security.Cryptography.DSASignatureFormat]::Rfc3279DerSequence))
if (-not $ec.VerifyHash($digest,
      [Convert]::FromBase64String($fwSig),
      [System.Security.Cryptography.DSASignatureFormat]::Rfc3279DerSequence)) {
  throw "signature did not verify against its own key - refusing to publish"
}

# --- 4. assets (hashed in place; served from the repo) ---------------------
if ($AllAssets) {
  $Assets = Get-ChildItem $spiffs -Recurse -File |
            ForEach-Object { $_.FullName.Substring($spiffs.Length+1).Replace('\','/') }
}
$entries = @()
foreach ($rel in $Assets) {
  $src = Join-Path $spiffs $rel
  if (-not (Test-Path $src)) { Write-Warning "missing asset: $rel"; continue }
  $entries += [pscustomobject]@{ path=$rel; sha=(Sha $src); bytes=(Get-Item $src).Length }
}

# --- 5. manifest -----------------------------------------------------------
$sb = New-Object System.Text.StringBuilder
[void]$sb.AppendLine("{")
if ($ManifestUrl) { [void]$sb.AppendLine("  `"manifest_url`": `"$ManifestUrl`",") }
[void]$sb.AppendLine("  `"firmware`": {")
[void]$sb.AppendLine("    `"version`": `"$Version`",")
[void]$sb.AppendLine("    `"url`": `"$relBase/firmware.bin`",")
[void]$sb.AppendLine("    `"sha256`": `"$fwSha`",")
[void]$sb.AppendLine("    `"sig`": `"$fwSig`"")
[void]$sb.Append("  }")
if ($entries.Count -or $Remove.Count) {
  [void]$sb.AppendLine(",")
  [void]$sb.AppendLine("  `"assets`": {")
  [void]$sb.AppendLine("    `"base_url`": `"$rawBase`",")
  [void]$sb.AppendLine("    `"files`": [")
  for ($i=0; $i -lt $entries.Count; $i++) {
    $e = $entries[$i]
    $comma = if ($i -lt $entries.Count-1) { "," } else { "" }
    [void]$sb.AppendLine("      { `"path`": `"$($e.path)`", `"sha256`": `"$($e.sha)`", `"bytes`": $($e.bytes) }$comma")
  }
  [void]$sb.Append("    ]")
  if ($Remove.Count) {
    [void]$sb.AppendLine(",")
    [void]$sb.AppendLine("    `"remove`": [ " + (($Remove | ForEach-Object { "`"$_`"" }) -join ", ") + " ]")
  } else { [void]$sb.AppendLine() }
  [void]$sb.Append("  }")
}
[void]$sb.AppendLine()
[void]$sb.AppendLine("}")
$manifest = $sb.ToString()

# --- 5b. limits of the OLDEST firmware that will read this ------------------
# 1.5.0 (the gift) reads the manifest into an 8 KB buffer and truncates
# SILENTLY - a manifest one byte too long is invalid JSON to it, forever, and it
# never updates again. Same story for its other fixed fields. Checked here
# because 1.5.0 will never be changed to complain.
$v1Limits = @(
  @{ what = 'manifest bytes';        have = [System.Text.Encoding]::UTF8.GetByteCount($manifest); max = 8191 },
  @{ what = 'asset entries';         have = $entries.Count;                                      max = 128  },
  @{ what = 'firmware url chars';    have = "$relBase/firmware.bin".Length;                      max = 255  },
  @{ what = 'signature b64 chars';   have = $fwSig.Length;                                       max = 159  },
  @{ what = 'version chars';         have = $Version.Length;                                     max = 23   }
)
if ($ManifestUrl) { $v1Limits += @{ what = 'manifest_url chars'; have = $ManifestUrl.Length; max = 128 } }
foreach ($l in $v1Limits) {
  if ($l.have -gt $l.max) { throw "$($l.what) = $($l.have), but 1.5.0 can only hold $($l.max) - it would never update" }
}
Write-JsonUtf8 (Join-Path $root "manifest.json") $manifest -NoNewline
Write-JsonUtf8 (Join-Path $out  "manifest.json") $manifest -NoNewline
# The device fetches the manifest from the PUBLIC repo's ota branch, which isn't
# where the build happens - drop a copy straight in so a release isn't a
# copy-paste job. Point -ManifestOut at the matching worktree - `ota` for stable,
# `beta` for -Beta (see docs/ota-setup.md). Pointing it at the WRONG one is the
# way a beta build reaches a shipped unit, so it is worth reading twice.
if ($ManifestOut) {
  if (-not (Test-Path $ManifestOut)) { throw "-ManifestOut path not found: $ManifestOut" }
  Write-JsonUtf8 (Join-Path $ManifestOut "manifest.json") $manifest -NoNewline
  Write-Host "manifest also written to $ManifestOut" -ForegroundColor Cyan
}

# --- 6. report -------------------------------------------------------------
Write-Host ""
Write-Host "firmware $Version  ($([math]::Round($fwLen/1KB)) KB)  sha $($fwSha.Substring(0,16))..." -ForegroundColor Green
Write-Host "signed with $KeyPath" -ForegroundColor Green
if ($entries.Count) { Write-Host "$($entries.Count) asset(s) listed (served from the repo, not re-uploaded)" }
if ($Remove.Count)  { Write-Host "$($Remove.Count) file(s) marked for removal" }
Write-Host ""
Write-Host "manifest.json written to the repo root" -ForegroundColor Cyan
Write-Host ""

if ($Bench) {
  $benchOut = Join-Path $BenchDir $manifestRef
  New-Item -ItemType Directory -Force -Path $benchOut | Out-Null
  Copy-Item (Join-Path $out "firmware.bin")  (Join-Path $benchOut "firmware.bin")  -Force
  Write-JsonUtf8 (Join-Path $benchOut "manifest.json") $manifest -NoNewline

  # Stage anything the manifest lists, so the URLs it names actually serve. On
  # GitHub these come from the repo at the release tag; the bench has no repo to
  # serve from, so they are copied.
  foreach ($e in $entries) {
    $src = Join-Path $spiffs $e.path
    $dst = Join-Path $benchOut ("assets/" + $e.path)
    New-Item -ItemType Directory -Force -Path (Split-Path $dst) | Out-Null
    Copy-Item $src $dst -Force
  }
  if ($entries.Count) { Write-Host "staged $($entries.Count) asset(s) under $manifestRef/assets/" -ForegroundColor Green }

  # Anything else in here is a leftover from a hand-written manifest, and a
  # binary nobody is serving under a name nobody generates is exactly the kind
  # of thing that gets fetched by accident later.
  Get-ChildItem $benchOut -File |
    Where-Object { $_.Name -notin @('firmware.bin', 'manifest.json') } |
    ForEach-Object { Write-Warning "leftover in $manifestRef/: $($_.Name)" }

  Write-Host "channel: BENCH  ->  $benchOut" -ForegroundColor Yellow
  Write-Host ""
  Write-Host "Live as soon as the bench server is up - there is no publish step:" -ForegroundColor Yellow
  Write-Host "  node tools\bench-serve.mjs --root `"$BenchDir`""
  Write-Host ""
  Write-Host "On the device (serial):" -ForegroundColor Cyan
  Write-Host "  channel beta-url $selfUrl"
  Write-Host "  channel beta"
  Write-Host "  update-now"
  return
}

$chan    = if ($Beta) { "BETA" } else { "STABLE" }
$relFlag = if ($Beta) { " --prerelease" } else { "" }
$who     = if ($Beta) { "every bench unit on the beta channel" } else { "every device in the field" }

Write-Host "channel: $chan  ->  $manifestRef branch" -ForegroundColor $(if ($Beta) { "Yellow" } else { "Cyan" })
Write-Host ""
Write-Host "next - publish in this order:" -ForegroundColor Cyan
Write-Host "  1. source + assets to $Branch (devices read assets from here)"
Write-Host "       git add -A; git commit -m `"release v$Version`"; git push"
Write-Host "  2. the binary as a release asset - this also creates the v$Version TAG,"
Write-Host "     which is where the manifest points for assets. Must exist before step 3."
if ($Beta) {
  Write-Host "     --prerelease keeps it off `"Latest`", so the repo front page still"
  Write-Host "     advertises the build meant for people."
}
Write-Host "       gh release create v$Version release\firmware.bin --title `"v$Version`"$relFlag"
Write-Host "  3. LAST - the manifest to $manifestRef. This is the go-live switch:" -ForegroundColor Yellow
Write-Host "       $who acts on it within 6 hours." -ForegroundColor Yellow
Write-Host "       git -C <ota-worktree> add manifest.json"
Write-Host "       git -C <ota-worktree> commit -m `"publish v$Version`"; git -C <ota-worktree> push"
Write-Host ""
Write-Host "device manifest URL:" -ForegroundColor Cyan
Write-Host "  $selfUrl"
