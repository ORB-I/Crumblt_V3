# Publish a Crumblt release to GitHub Releases, write latest.json atomically,
# sync the website mirror and validate the deployed web assets.
# Usage (from repo root, after gh auth login):
#   powershell -ExecutionPolicy Bypass -File package_release.ps1
#   powershell -ExecutionPolicy Bypass -File package_selfhost.ps1    # optional
#   powershell -ExecutionPolicy Bypass -File publish_release.ps1
# Version is derived from web/public/latest.json unless -Version is passed,
# validated as semver and checked against CMakeLists.txt project VERSION.
# Notes come from -Notes or public-releases/v<Version>-release-notes.md /
# docs/releases/v<Version>.md.
# Creates/updates release v<Version> on ORB-I/Crumblt_V3 with the client,
# studio, launcher setup (stable name), optional selfhost bundle and
# SHA256SUMS.txt. latest.json is written and uploaded last, only after all
# other assets uploaded successfully; it is then mirrored byte-identically to
# web/public/latest.json and the launcher zip copied to web/public/downloads,
# and scripts/check_web_assets.mjs --require-launcher is run before upload.
param(
  [string]$Version = '',
  [string]$Repo = 'ORB-I/Crumblt_V3',
  [string]$Notes = '',
  [string]$LauncherCompilerBin = 'C:\mingw64\bin',
  [switch]$ValidateOnly
)
$ErrorActionPreference = 'Stop'
$root = (Get-Location).Path

function Read-ManifestVersion {
  $p = Join-Path $root 'web\public\latest.json'
  if (-not (Test-Path -LiteralPath $p)) { throw "missing $p - pass -Version or restore the manifest" }
  try { $m = ([IO.File]::ReadAllText($p).TrimStart([char]0xFEFF)) | ConvertFrom-Json } catch { throw "web/public/latest.json is not valid JSON" }
  if (-not $m.version) { throw 'web/public/latest.json has no version field' }
  return [string]$m.version
}

function Get-Checksums([string]$path) {
  $map = @{}
  foreach ($line in (Get-Content -LiteralPath $path)) {
    if ($line -match '^\s*([0-9a-fA-F]{64})\s+\*?(.+?)\s*$') {
      $map[$Matches[2]] = $Matches[1].ToLowerInvariant()
    }
  }
  return $map
}

function Assert-Checksum($map, [string]$file) {
  $name = Split-Path $file -Leaf
  if (-not $map.ContainsKey($name)) { throw "SHA256SUMS.txt has no entry for $name - rerun package_release.ps1/package_selfhost.ps1" }
  $actual = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant()
  if ($actual -ne $map[$name]) { throw "checksum mismatch for $name (SHA256SUMS.txt $($map[$name]), file $actual)" }
  return $actual
}

function Write-AtomicText([string]$dest, [string]$text) {
  $dir = Split-Path -Parent $dest
  if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
  $tmp = $dest + '.tmp-' + [guid]::NewGuid().ToString('N')
  [IO.File]::WriteAllText($tmp, $text, (New-Object System.Text.UTF8Encoding($true)))
  Move-Item -LiteralPath $tmp -Destination $dest -Force
}

function Copy-AtomicFile([string]$source, [string]$dest) {
  $dir = Split-Path -Parent $dest
  if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
  $tmp = $dest + '.tmp-' + [guid]::NewGuid().ToString('N')
  Copy-Item -LiteralPath $source -Destination $tmp -Force
  Move-Item -LiteralPath $tmp -Destination $dest -Force
}

if ([string]::IsNullOrWhiteSpace($Version)) { $Version = Read-ManifestVersion }
if ($Version -notmatch '^\d+\.\d+\.\d+(?:[-+][0-9A-Za-z.-]+)?$') { throw "invalid version '$Version' (expected semver x.y.z)" }
$cmake = [IO.File]::ReadAllText((Join-Path $root 'CMakeLists.txt'))
if ($cmake -notmatch '(?ms)project\s*\(\s*Crumblt\b.*?\bVERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') { throw 'cannot read project VERSION from CMakeLists.txt' }
if ($Matches[1] -ne $Version) { throw "CMakeLists.txt project VERSION $($Matches[1]) does not match release version $Version" }

if ([string]::IsNullOrWhiteSpace($Notes)) {
  $candidates = @(
    (Join-Path $root "public-releases\v$Version-release-notes.md"),
    (Join-Path $root "docs\releases\v$Version.md")
  )
  $noteFile = $candidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
  if (-not $noteFile) { throw "pass -Notes or provide $($candidates[0]) / $($candidates[1])" }
  $Notes = ([IO.File]::ReadAllText($noteFile)).Trim()
  if ([string]::IsNullOrWhiteSpace($Notes)) { throw "release notes file $noteFile is empty" }
}

$relDir = Join-Path $root 'public-releases'
$clientZip = Join-Path $relDir "crumblt-client-v$Version-win64.zip"
$studioZip = Join-Path $relDir "crumblt-studio-v$Version-win64.zip"
$setupZip  = Join-Path $relDir 'crumblt-launcher-setup.zip'
$shaFile   = Join-Path $relDir 'SHA256SUMS.txt'
$manifest  = Join-Path $relDir 'latest.json'
$selfhostZip = Join-Path $relDir "crumblt-selfhost-v$Version-win64.zip"
foreach ($f in @($clientZip, $studioZip, $setupZip, $shaFile)) {
  if (-not (Test-Path -LiteralPath $f)) { throw "missing $f - package it first (see package_release.ps1)" }
}
$checksums = Get-Checksums $shaFile
$ch = Assert-Checksum $checksums $clientZip
$sh = Assert-Checksum $checksums $studioZip
$null = Assert-Checksum $checksums $setupZip
$assets = @($clientZip, $studioZip, $setupZip, $shaFile)
if (Test-Path -LiteralPath $selfhostZip) {
  $null = Assert-Checksum $checksums $selfhostZip
  $assets += $selfhostZip
} else {
  echo "note: $selfhostZip not found - packaging selfhost bundle is optional (see package_selfhost.ps1)"
}

if ($ValidateOnly) {
  $base = "https://github.com/$Repo/releases/download/v$Version"
  $obj = [ordered]@{
    version = $Version
    client = @{ url = "$base/crumblt-client-v$Version-win64.zip"; sha256 = $ch }
    studio = @{ url = "$base/crumblt-studio-v$Version-win64.zip"; sha256 = $sh }
    notes = $Notes
  }
  $json = ($obj | ConvertTo-Json -Depth 5) + "`n"
  Write-AtomicText $manifest $json
  Write-AtomicText (Join-Path $root 'web\public\latest.json') $json
  Copy-AtomicFile $setupZip (Join-Path $root 'web\public\downloads\crumblt-launcher-setup.zip')
  Push-Location $root
  try {
    & node scripts/check_web_assets.mjs --require-launcher
    if ($LASTEXITCODE -ne 0) { throw "web asset check failed (exit $LASTEXITCODE)" }
  } finally { Pop-Location }
  echo 'ValidateOnly: manifest generated and web assets verified; nothing uploaded.'
  exit 0
}

gh auth status | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'gh is not logged in - run: gh auth login' }
$prevEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
gh release view "v$Version" --repo $Repo 2>$null | Out-Null
$releaseExists = ($LASTEXITCODE -eq 0)
$ErrorActionPreference = $prevEap

# Upload every non-manifest asset first so a failure cannot point the website
# at a release that is still missing files.
if ($releaseExists) {
  echo "Release v$Version exists - uploading assets (clobber)"
  gh release upload "v$Version" @assets --repo $Repo --clobber
  if ($LASTEXITCODE -ne 0) { throw "gh release upload failed (exit $LASTEXITCODE)" }
} else {
  echo "Creating release v$Version"
  # Pass notes via a UTF-8 file: PowerShell 5.1 breaks native argument quoting
  # for multi-line notes containing embedded double quotes or backticks.
  $notesFile = Join-Path ([IO.Path]::GetTempPath()) "crumblt-release-notes-$Version.md"
  [IO.File]::WriteAllText($notesFile, $Notes, (New-Object System.Text.UTF8Encoding($false)))
  try {
    gh release create "v$Version" @assets --repo $Repo --title "Crumblt v$Version" --notes-file $notesFile
    if ($LASTEXITCODE -ne 0) { throw "gh release create failed (exit $LASTEXITCODE)" }
  } finally {
    Remove-Item -LiteralPath $notesFile -ErrorAction SilentlyContinue
  }
}

# Build + write the manifest atomically only after all assets uploaded.
$base = "https://github.com/$Repo/releases/download/v$Version"
$obj = [ordered]@{
  version = $Version
  client = @{ url = "$base/crumblt-client-v$Version-win64.zip"; sha256 = $ch }
  studio = @{ url = "$base/crumblt-studio-v$Version-win64.zip"; sha256 = $sh }
  notes = $Notes
}
$json = ($obj | ConvertTo-Json -Depth 5) + "`n"
Write-AtomicText $manifest $json
Write-AtomicText (Join-Path $root 'web\public\latest.json') $json

# Sync the stable launcher download and validate all web assets before
# publishing the manifest to the release.
Copy-AtomicFile $setupZip (Join-Path $root 'web\public\downloads\crumblt-launcher-setup.zip')
Push-Location $root
try {
  & node scripts/check_web_assets.mjs --require-launcher
  if ($LASTEXITCODE -ne 0) { throw "web asset check failed (exit $LASTEXITCODE)" }
} finally { Pop-Location }

echo "Uploading latest.json (last)"
gh release upload "v$Version" $manifest --repo $Repo --clobber
if ($LASTEXITCODE -ne 0) { throw "gh release upload of latest.json failed (exit $LASTEXITCODE)" }
echo "Done. Verify: https://github.com/$Repo/releases/tag/v$Version"
echo "Website mirror already updated: web/public/latest.json and web/public/downloads/crumblt-launcher-setup.zip"
