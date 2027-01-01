# Package the self-hosted server bundle (supervisor + room server + runtime).
# Usage: powershell -ExecutionPolicy Bypass -File package_selfhost.ps1
# Version is derived from web/public/latest.json unless -Version is passed,
# validated as semver and checked against CMakeLists.txt project VERSION.
# Produces public-releases\crumblt-selfhost-v<Version>-win64.zip with:
#   crumblt-supervisor.exe, crumblt-server.exe, wasmtime.dll,
#   MinGW runtime DLLs, README.txt, LICENSE, THIRD_PARTY_NOTICES.txt,
#   and Luau/Lua/GPLv3 license texts.
# The supervisor auto-discovers crumblt-server.exe next to itself, so both
# exes must be in the same folder (as they are in the zip).
# Rebuild crumblt-server/crumblt-supervisor first when code changed.
# Avatar rigs are NOT bundled here: animated avatar assets are client/studio
# side (and inside room packages written by Studio "room package"); the
# self-host zip stays supervisor + room server + runtime only.
# After zipping, validates the exact file set and updates SHA256SUMS.txt.
param(
  [string]$Version = '',
  [string]$ServerExe = 'build\src\server\crumblt-server.exe',
  [string]$SupervisorExe = 'build\src\supervisor\crumblt-supervisor.exe',
  [string]$WasmtimeDll = 'build\src\server\wasmtime.dll',
  [string]$CompilerBin = 'C:\mingw64\bin',
  [string]$OutDir = 'public-releases'
)
$ErrorActionPreference = 'Stop'
$root = (Get-Location).Path
function Resolve-PathFromRoot([string]$p) {
  if ([IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $root $p }
}
if ([string]::IsNullOrWhiteSpace($Version)) {
  $manifestSrc = Join-Path $root 'web\public\latest.json'
  if (-not (Test-Path -LiteralPath $manifestSrc)) { throw 'pass -Version x.y.z or ensure web\public\latest.json exists' }
  try { $manifestCfg = ([IO.File]::ReadAllText($manifestSrc).TrimStart([char]0xFEFF)) | ConvertFrom-Json } catch { throw 'web/public/latest.json is not valid JSON' }
  $Version = [string]$manifestCfg.version
}
if ($Version -notmatch '^\d+\.\d+\.\d+(?:[-+][0-9A-Za-z.-]+)?$') { throw "invalid release version '$Version' (expected semver x.y.z)" }
$cmakeSrc = [IO.File]::ReadAllText((Join-Path $root 'CMakeLists.txt'))
if ($cmakeSrc -notmatch '(?ms)project\s*\(\s*Crumblt\b.*?\bVERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') { throw 'cannot read project VERSION from CMakeLists.txt' }
if ($Matches[1] -ne $Version) { throw "CMakeLists.txt project VERSION $($Matches[1]) does not match release version $Version" }

$outRoot = Resolve-PathFromRoot $OutDir
if (-not (Test-Path $outRoot)) { New-Item -ItemType Directory -Path $outRoot | Out-Null }
foreach ($f in @($ServerExe, $SupervisorExe, $WasmtimeDll)) {
  $resolved = Resolve-PathFromRoot $f
  if (-not (Test-Path $resolved)) { throw "missing $resolved - build the server/supervisor first" }
}
$expectedEntries = @(
  'crumblt-supervisor.exe', 'crumblt-server.exe', 'wasmtime.dll',
  'libgcc_s_seh-1.dll', 'libstdc++-6.dll', 'libwinpthread-1.dll',
  'README.txt', 'LICENSE', 'THIRD_PARTY_NOTICES.txt',
  'LICENSE.Luau.txt', 'LICENSE.Lua.txt', 'LICENSE.GPLv3.txt'
)
$stage = Join-Path $env:TEMP ('crumblt-selfhost-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $stage | Out-Null
try {
  Copy-Item (Resolve-PathFromRoot $ServerExe) (Join-Path $stage 'crumblt-server.exe') -Force
  Copy-Item (Resolve-PathFromRoot $SupervisorExe) (Join-Path $stage 'crumblt-supervisor.exe') -Force
  Copy-Item (Resolve-PathFromRoot $WasmtimeDll) (Join-Path $stage 'wasmtime.dll') -Force
  foreach ($dll in @('libgcc_s_seh-1.dll', 'libstdc++-6.dll', 'libwinpthread-1.dll')) {
    $src = Join-Path $CompilerBin $dll
    if (-not (Test-Path $src)) { throw "missing $src - pass -CompilerBin <dir>" }
    Copy-Item $src (Join-Path $stage $dll) -Force
  }
  $readme = Join-Path $root 'docs\self-hosting.md'
  if (-not (Test-Path $readme)) { throw "missing $readme" }
  $readmeText = [regex]::Replace((Get-Content $readme -Raw), 'v\d+\.\d+\.\d+', "v$Version")
  [IO.File]::WriteAllText((Join-Path $stage 'README.txt'), $readmeText, [Text.Encoding]::ASCII)
  Copy-Item (Join-Path $root 'LICENSE') (Join-Path $stage 'LICENSE') -Force
  Copy-Item (Join-Path $root 'docs\self-hosting-third-party.txt') (Join-Path $stage 'THIRD_PARTY_NOTICES.txt') -Force
  foreach ($lic in @(@('third_party\luau\LICENSE.txt','LICENSE.Luau.txt'), @('third_party\luau\lua_LICENSE.txt','LICENSE.Lua.txt'), @('third_party\licenses\gpl-3.0.txt','LICENSE.GPLv3.txt'))) {
    $srcLic = Join-Path $root $lic[0]
    if (-not (Test-Path -LiteralPath $srcLic)) { throw "missing $srcLic" }
    Copy-Item -LiteralPath $srcLic (Join-Path $stage $lic[1]) -Force
  }
  $zipName = "crumblt-selfhost-v$Version-win64.zip"
  $zipPath = Join-Path $outRoot $zipName
  if (Test-Path $zipPath) { Remove-Item $zipPath }
  Add-Type -AssemblyName System.IO.Compression.FileSystem
  [IO.Compression.ZipFile]::CreateFromDirectory($stage, $zipPath)
  $item = Get-Item $zipPath
  if ($item.Length -le 0) { throw "packaged selfhost archive is empty: $zipPath" }
  # Validate the exact file set and non-empty sizes.
  $z = [IO.Compression.ZipFile]::OpenRead($zipPath)
  try {
    $seen = @{}
    foreach ($e in $z.Entries) {
      $rel = $e.FullName.Replace('\','/')
      $seen[$rel] = $e.Length
    }
    foreach ($need in $expectedEntries) {
      if (-not $seen.ContainsKey($need)) { throw "selfhost package missing required file '$need'" }
      if ($seen[$need] -le 0) { throw "selfhost package has empty required file '$need'" }
    }
    foreach ($rel in $seen.Keys) {
      if ($expectedEntries -notcontains $rel) { throw "unexpected file '$rel' in selfhost package" }
    }
  } finally { $z.Dispose() }
  $hash = (Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
  $sumFile = Join-Path $outRoot 'SHA256SUMS.txt'
  $lines = @()
  if (Test-Path -LiteralPath $sumFile) {
    $lines = @(Get-Content -LiteralPath $sumFile | Where-Object { -not [string]::IsNullOrWhiteSpace($_) -and ($_ -notmatch ('\s+\*?' + [regex]::Escape($zipName) + '$')) })
  }
  $lines += "$hash  $zipName"
  [IO.File]::WriteAllText($sumFile, ([string]::Join([Environment]::NewLine, $lines) + [Environment]::NewLine), (New-Object System.Text.UTF8Encoding($false)))
  Write-Output ("$zipName {0} bytes sha256 $hash" -f $item.Length)
  Write-Output ("  $sumFile updated")
  Write-Output ("  entries: {0}" -f ($expectedEntries -join ', '))
} finally {
  if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
}
