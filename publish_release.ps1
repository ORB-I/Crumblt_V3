# Publish a Crumblt release to GitHub Releases and generate latest.json.
# Usage (from repo root, after gh auth login):
#   powershell -ExecutionPolicy Bypass -File publish_release.ps1 -Version 2.0.0
# Creates/updates release v<Version> on ORB-I/Crumblt_V3 with:
#   crumblt-client-v<Version>-win64.zip, crumblt-studio-v<Version>-win64.zip,
#   crumblt-launcher-setup.zip (stable name), latest.json
# The launcher prefers https://crumblt.com/latest.json and falls back to
# https://github.com/ORB-I/Crumblt_V3/releases/latest/download/latest.json
param(
  [string]$Version = '2.0.0',
  [string]$Repo = 'ORB-I/Crumblt_V3',
  [string]$Notes = 'Major release: full Luau scripting API with typed RemoteEvent/RemoteFunction calls, DataStore and world-space GUI; a visual GUI editor, Help window, Scripting IDE and Studio plugins; animated avatars with a new blocky default player model and third-person Studio Play camera; and Studio and Client are now Qt 6 only.',
  [string]$LauncherCompilerBin = 'C:\mingw64\bin'
)
$ErrorActionPreference = 'Stop'
$root = (Get-Location).Path
$relDir = Join-Path $root 'public-releases'
$clientZip = Join-Path $relDir "crumblt-client-v$Version-win64.zip"
$studioZip = Join-Path $relDir "crumblt-studio-v$Version-win64.zip"
$setupZip  = Join-Path $relDir 'crumblt-launcher-setup.zip'
$manifest  = Join-Path $relDir 'latest.json'
$selfhostZip = Join-Path $relDir "crumblt-selfhost-v$Version-win64.zip"
foreach ($f in @($clientZip,$studioZip)) { if (-not (Test-Path $f)) { throw "missing $f - package it first (see package_release.ps1)" } }
if (-not (Test-Path $setupZip)) {
  # Build the stable setup zip from the two launcher exes if present.
  Add-Type -AssemblyName System.IO.Compression.FileSystem
  $stage = Join-Path $env:TEMP ('crumblt-setup-' + [guid]::NewGuid().ToString('N'))
  New-Item -ItemType Directory -Path $stage | Out-Null
  $lc = Join-Path $root 'build\src\launcher\crumblt-launcher-client.exe'
  $ls = Join-Path $root 'build\src\launcher\crumblt-launcher-studio.exe'
  if (-not (Test-Path $lc) -or -not (Test-Path $ls)) { throw 'launcher exes not built - build crumblt-launcher-client/crumblt-launcher-studio first' }
  Copy-Item $lc (Join-Path $stage 'crumblt-launcher-client.exe')
  Copy-Item $ls (Join-Path $stage 'crumblt-launcher-studio.exe')
  foreach ($f in @('libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll')) {
    $src = Join-Path $LauncherCompilerBin $f
    if (-not (Test-Path $src)) { throw "missing $src - pass -LauncherCompilerBin <dir>" }
    Copy-Item $src (Join-Path $stage $f) -Force
  }
  Set-Content (Join-Path $stage 'README.txt') "Crumblt Launcher`r`nRun crumblt-launcher-client.exe (game) or crumblt-launcher-studio.exe (editor).`r`nKeep the bundled DLL files next to the exes (libgcc_s_seh-1.dll, libstdc++-6.dll, libwinpthread-1.dll).`r`nThey check crumblt.com/latest.json, download updates to %LOCALAPPDATA%\Crumblt, and register in Add/Remove Programs.`r`n"
  [IO.Compression.ZipFile]::CreateFromDirectory($stage, $setupZip)
  Remove-Item $stage -Recurse
}
$ch = (Get-FileHash $clientZip -Algorithm SHA256).Hash.ToLower()
$sh = (Get-FileHash $studioZip -Algorithm SHA256).Hash.ToLower()
$base = "https://github.com/$Repo/releases/download/v$Version"
$obj = [ordered]@{
  version = $Version
  client = @{ url = "$base/crumblt-client-v$Version-win64.zip"; sha256 = $ch }
  studio = @{ url = "$base/crumblt-studio-v$Version-win64.zip"; sha256 = $sh }
  notes = $Notes
}
$obj | ConvertTo-Json -Depth 5 | Set-Content $manifest -Encoding UTF8
echo "latest.json written:"
Get-Content $manifest
gh auth status | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'gh is not logged in - run: gh auth login' }
$prevEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
gh release view "v$Version" --repo $Repo 2>$null | Out-Null
$releaseExists = ($LASTEXITCODE -eq 0)
$ErrorActionPreference = $prevEap
$assets = @($clientZip, $studioZip, $setupZip, $manifest)
if (Test-Path $selfhostZip) { $assets += $selfhostZip } else { echo "note: $selfhostZip not found - packaging selfhost bundle is optional (see package_selfhost.ps1)" }
if ($releaseExists) {
  echo "Release v$Version exists - uploading assets (clobber)"
  gh release upload "v$Version" @assets --repo $Repo --clobber
} else {
  echo "Creating release v$Version"
  gh release create "v$Version" @assets --repo $Repo --title "Crumblt v$Version" --notes $Notes
}
echo "Done. Verify: https://github.com/$Repo/releases/tag/v$Version"
echo "Then copy latest.json to the website (crumblt.com/latest.json) so the launcher finds it without a rebuild:"
echo "  copy public-releases\latest.json web\public\latest.json  (then publish the site)"