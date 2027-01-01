# Package the self-hosted server bundle (supervisor + room server + runtime).
# Usage: powershell -ExecutionPolicy Bypass -File package_selfhost.ps1 -Version 2.0.0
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
param(
  [string]$Version = '2.0.0',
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
$outRoot = Resolve-PathFromRoot $OutDir
if (-not (Test-Path $outRoot)) { New-Item -ItemType Directory -Path $outRoot | Out-Null }
foreach ($f in @($ServerExe, $SupervisorExe, $WasmtimeDll)) {
  $resolved = Resolve-PathFromRoot $f
  if (-not (Test-Path $resolved)) { throw "missing $resolved - build the server/supervisor first" }
}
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
  [regex]::Replace((Get-Content $readme -Raw), 'v\d+\.\d+\.\d+', "v$Version") | Set-Content (Join-Path $stage 'README.txt') -Encoding ASCII
  Copy-Item (Join-Path $root 'LICENSE') (Join-Path $stage 'LICENSE') -Force
  Copy-Item (Join-Path $root 'docs\self-hosting-third-party.txt') (Join-Path $stage 'THIRD_PARTY_NOTICES.txt') -Force
  Copy-Item (Join-Path $root 'third_party\luau\LICENSE.txt') (Join-Path $stage 'LICENSE.Luau.txt') -Force
  Copy-Item (Join-Path $root 'third_party\luau\lua_LICENSE.txt') (Join-Path $stage 'LICENSE.Lua.txt') -Force
  Copy-Item (Join-Path $root 'third_party\licenses\gpl-3.0.txt') (Join-Path $stage 'LICENSE.GPLv3.txt') -Force
  $zipPath = Join-Path $outRoot "crumblt-selfhost-v$Version-win64.zip"
  if (Test-Path $zipPath) { Remove-Item $zipPath }
  Add-Type -AssemblyName System.IO.Compression.FileSystem
  [IO.Compression.ZipFile]::CreateFromDirectory($stage, $zipPath)
  $item = Get-Item $zipPath
  Write-Output ("crumblt-selfhost-v$Version-win64.zip {0} bytes" -f $item.Length)
  Add-Type -AssemblyName System.IO.Compression
  $z = [IO.Compression.ZipFile]::OpenRead($zipPath)
  try { $z.Entries | ForEach-Object { Write-Output ("  {0} ({1} bytes)" -f $_.FullName, $_.Length) } } finally { $z.Dispose() }
} finally {
  if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
}
