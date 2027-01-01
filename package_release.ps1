# Package client+studio zips (and stable launcher setup zip) for a release.
# Usage: powershell -ExecutionPolicy Bypass -File package_release.ps1 -Version 2.0.1
# IMPORTANT: version is just a label for the zip names + latest.json.
# It does NOT rebuild anything - the zips bundle whatever exes already
# exist in build/ (or build/qt/). Rebuild only when code actually changed, then run
# this to re-zip. Same-version re-publish is fine for content fixes:
# the launcher re-downloads when latest.json's sha256 differs.
#
# Studio: bundles the Qt 6 Widgets build from build\qt\src\studio\crumblt-studio.exe:
#   crumblt-studio.exe        - Qt 6 Widgets shell (editor UI + viewport) and the native
#                               --headless/--capture-quality/--capture-rt entry points
#   Qt 6 runtime + plugins    - staged with windeployqt from the Qt kit
#   LGPLv3 / GPLv3 texts + QT-NOTICE.txt
#
# Client: bundles the Qt 6 Widgets build from build\qt\src\client\crumblt-client.exe:
#   crumblt-client.exe        - Qt 6 Widgets shell (login/rooms/handshake/world) and the
#                               native --headless/--capture-quality/--capture-rt/
#                               --self-test-gravity/--play-local entry points
#   Qt 6 runtime + plugins    - staged with windeployqt from the Qt kit
#   LGPLv3 / GPLv3 texts + QT-NOTICE.txt
## Avatar rigs (M4): both zips include the default blocky player model plus the
# legacy animated rig (for older rooms) and both NOTICE files; SHA-256 values
# are verified before staging.
#
# Launcher setup zip: both launcher exes plus the MinGW runtime DLLs they
# import (libgcc_s_seh-1, libstdc++-6, libwinpthread-1) from
# -LauncherCompilerBin (default C:\mingw64\bin, the compiler for build\).
# Without those DLLs the launcher fails to start on machines without MinGW.
param(
  [string]$Version = '',
  [string]$QtBin = 'C:\Qt\6.12.1\mingw_64\bin',
  [string]$QtCompilerBin = 'C:\Qt\Tools\mingw1510_64\bin',
  [string]$LauncherCompilerBin = 'C:\mingw64\bin',
  [string]$ClientBuildDir = 'build\qt\src\client',
  [string]$StudioBuildDir = 'build\qt\src\studio',
  [string]$LauncherBuildDir = 'build\src\launcher',
  [string]$OutDir = 'public-releases'
)
$ErrorActionPreference='Stop'
$root=(Get-Location).Path
if ([string]::IsNullOrWhiteSpace($Version)) {
  $manifestSrc = Join-Path $root 'web\public\latest.json'
  if (-not (Test-Path -LiteralPath $manifestSrc)) { throw 'pass -Version x.y.z or ensure web\public\latest.json exists' }
  try { $manifestCfg = ([IO.File]::ReadAllText($manifestSrc).TrimStart([char]0xFEFF)) | ConvertFrom-Json } catch { throw 'web\public\latest.json is not valid JSON' }
  $Version = [string]$manifestCfg.version
}
if ($Version -notmatch '^\d+\.\d+\.\d+(?:[-+][0-9A-Za-z.-]+)?$') { throw "invalid release version '$Version' (expected semver x.y.z)" }
$cmakeSrc = [IO.File]::ReadAllText((Join-Path $root 'CMakeLists.txt'))
if ($cmakeSrc -notmatch '(?ms)project\s*\(\s*Crumblt\b.*?\bVERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') { throw 'cannot read project VERSION from CMakeLists.txt' }
if ($Matches[1] -ne $Version) { throw "CMakeLists.txt project VERSION $($Matches[1]) does not match release version $Version" }
$outRoot = if ([IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $root $OutDir }
function Resolve-BuildDir([string]$p) { if ([IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $root $p } }
$clientBuildPath = Resolve-BuildDir $ClientBuildDir
$studioBuildPath = Resolve-BuildDir $StudioBuildDir
$launcherBuildPath = Resolve-BuildDir $LauncherBuildDir
if (-not (Test-Path $outRoot)) { New-Item -ItemType Directory -Path $outRoot | Out-Null }
Add-Type -AssemblyName System.IO.Compression.FileSystem
function Zip-Stage($srcDir,$zipPath,$exeSrc){
  $stage=Join-Path $env:TEMP ('crumblt-stage-'+[guid]::NewGuid().ToString('N'))
  New-Item -ItemType Directory -Path $stage | Out-Null
  if (Test-Path $srcDir) {
    Get-ChildItem $srcDir -Force | ForEach-Object {
      Copy-Item $_.FullName (Join-Path $stage $_.Name) -Recurse -Force
    }
  }
  if ($exeSrc) { Copy-Item $exeSrc (Join-Path $stage (Split-Path $exeSrc -Leaf)) -Force }
  if (Test-Path $zipPath) { Remove-Item $zipPath }
  [IO.Compression.ZipFile]::CreateFromDirectory($stage,$zipPath)
  Remove-Item $stage -Recurse
}
function Write-PublicSupabaseConfig([string]$dest){
  $src=Join-Path $root 'supabase.json'
  if (-not (Test-Path $src)) { throw "missing $src" }
  try { $cfg=Get-Content $src -Raw | ConvertFrom-Json } catch { throw 'supabase.json is not valid JSON' }
  if ($null -eq $cfg) { throw 'supabase.json is empty' }
  $fields=@($cfg.PSObject.Properties | ForEach-Object { $_.Name })
  foreach ($f in $fields) {
    if ($f -notin @('url','anon_key')) { throw "supabase.json contains unexpected field '$f'; refusing to package" }
  }
  $url=[string]$cfg.url
  $anon=[string]$cfg.anon_key
  if ($url -notmatch '^https://[A-Za-z0-9.-]+/?$') { throw 'supabase.json url must be an https origin' }
  $isJwt = $anon -match '^[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+$'
  $isPublishable = $anon -match '^sb_publishable_[A-Za-z0-9_-]{16,}$'
  if (-not ($isJwt -or $isPublishable)) { throw 'supabase.json anon_key must be a Supabase anon JWT or sb_publishable key' }
  if ($isJwt) {
    $p=$anon.Split('.')[1].Replace('-','+').Replace('_','/')
    switch ($p.Length % 4) { 2 { $p+='==' } 3 { $p+='=' } 1 { throw 'supabase.json anon_key has invalid encoding' } }
    try { $payload=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($p)) | ConvertFrom-Json } catch { throw 'supabase.json anon_key payload is invalid' }
    if ($payload.role -ne 'anon') { throw 'supabase.json anon_key is not the public anon role' }
  }
  [ordered]@{ url=$url; anon_key=$anon } | ConvertTo-Json -Compress | Set-Content -Path $dest -Encoding ASCII
}
function Assert-ZipAllowlist([string]$zipPath,[string]$kind){
  $allowedExact=@{
    client=@('crumblt-client.exe','wasmtime.dll','SDL3.dll','libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll','LICENSE.Qt-LGPLv3.txt','LICENSE.Qt-GPLv3.txt','QT-NOTICE.txt','THIRD_PARTY_NOTICES.txt','LICENSE.Luau.txt','LICENSE.Lua.txt','README.txt','qt.conf','supabase.json','opengl32sw.dll','d3dcompiler_47.dll')
    studio=@('crumblt-studio.exe','wasmtime.dll','SDL3.dll','libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll','LICENSE.Qt-LGPLv3.txt','LICENSE.Qt-GPLv3.txt','QT-NOTICE.txt','THIRD_PARTY_NOTICES.txt','LICENSE.Luau.txt','LICENSE.Lua.txt','README.txt','qt.conf','supabase.json','opengl32sw.dll','d3dcompiler_47.dll')
    launcher=@('crumblt-launcher-client.exe','crumblt-launcher-studio.exe','libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll','README.txt')
  }
  $exact=$allowedExact[$kind]
  if (-not $exact) { throw "unknown package kind $kind" }
  $zip=[IO.Compression.ZipFile]::OpenRead($zipPath)
  try {
    foreach ($e in $zip.Entries) {
      if ($e.FullName.EndsWith('/') -or $e.FullName.EndsWith('\')) { continue }
      $rel=$e.FullName.Replace('\','/')
      if ($rel.StartsWith('/') -or $rel -match '(^|/)\.\.(/|$)' -or $rel.Contains(':')) { throw "unsafe zip entry '$rel' in $zipPath" }
      $ok=$false
      if ($rel -notmatch '/') {
        if ($exact -contains $rel) { $ok=$true }
        elseif ($kind -ne 'launcher' -and $rel -match '^Qt6[A-Za-z0-9_]*\.dll$') { $ok=$true }
      } elseif ($kind -ne 'launcher') {
        if ($rel -match '^assets/models/avatar/(avatar_animated_v3\.glb|avatar_animated_v3\.NOTICE\.txt|blocky_avatar\.glb|blocky_avatar\.NOTICE\.txt)$') { $ok=$true }
        elseif ($rel -match '^(platforms|styles|imageformats|tls|networkinformation|generic|iconengines|platforminputcontexts)/[A-Za-z0-9_.-]+\.dll$') { $ok=$true }
      }
      if (-not $ok) { throw "unexpected file '$rel' in $zipPath (package allowlist)" }
    }
  } finally { $zip.Dispose() }
}
function Assert-ZipRequired([string]$zipPath,[string]$kind){
  $common=@('wasmtime.dll','SDL3.dll','libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll','LICENSE.Qt-LGPLv3.txt','LICENSE.Qt-GPLv3.txt','QT-NOTICE.txt','THIRD_PARTY_NOTICES.txt','LICENSE.Luau.txt','LICENSE.Lua.txt','README.txt','supabase.json','assets/models/avatar/avatar_animated_v3.glb','assets/models/avatar/avatar_animated_v3.NOTICE.txt','assets/models/avatar/blocky_avatar.glb','assets/models/avatar/blocky_avatar.NOTICE.txt')
  $required=@{
    client=@('crumblt-client.exe') + $common
    studio=@('crumblt-studio.exe') + $common
    launcher=@('crumblt-launcher-client.exe','crumblt-launcher-studio.exe','libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll','README.txt')
  }
  if (-not $required.ContainsKey($kind)) { throw "unknown package kind $kind" }
  $zip=[IO.Compression.ZipFile]::OpenRead($zipPath)
  try {
    $found=@{}
    foreach ($e in $zip.Entries) {
      if ($e.FullName.EndsWith('/') -or $e.FullName.EndsWith('\')) { continue }
      $rel=$e.FullName.Replace('\','/')
      $found[$rel]=$e.Length
    }
    foreach ($need in $required[$kind]) {
      if (-not $found.ContainsKey($need)) { throw "package $zipPath is missing required file '$need'" }
      if ($found[$need] -le 0) { throw "package $zipPath has an empty required file '$need'" }
    }
    if ($kind -ne 'launcher') {
      foreach ($qt in @('Qt6Core.dll','Qt6Gui.dll','Qt6Widgets.dll','platforms/qwindows.dll')) {
        if (-not $found.ContainsKey($qt)) { throw "package $zipPath is missing required Qt file '$qt'" }
      }
    }
  } finally { $zip.Dispose() }
}
$stageRoot=Join-Path $env:TEMP ('crumblt-release-'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $stageRoot | Out-Null
$clientStage=Join-Path $stageRoot 'crumblt-client'
$studioStage=Join-Path $stageRoot 'crumblt-studio'
New-Item -ItemType Directory -Path $clientStage | Out-Null
New-Item -ItemType Directory -Path $studioStage | Out-Null

# ---- Studio (Qt 6 Widgets build, required) -------------------------------
$qtStudioDir = $studioBuildPath
$qtStudioExe = Join-Path $qtStudioDir 'crumblt-studio.exe'
if (-not (Test-Path $qtStudioExe)) { throw "missing $qtStudioExe - build the Qt Studio first (cmake --build build/qt --target crumblt-studio)" }
if (-not (Test-Path $studioStage)) { New-Item -ItemType Directory -Path $studioStage | Out-Null }
$wd = Join-Path $QtBin 'windeployqt.exe'
if (-not (Test-Path $wd)) { throw "windeployqt.exe not found at $wd (pass -QtBin <dir>)" }
foreach ($f in @('crumblt-studio.exe','wasmtime.dll','SDL3.dll')) {
  $src = Join-Path $qtStudioDir $f
  if (-not (Test-Path $src)) { throw "missing $src - build the Qt Studio first (cmake --build build/qt --target crumblt-studio)" }
  Copy-Item $src (Join-Path $studioStage $f) -Force
}
# Fresh per-run staging: only files created below are packaged.
# Account login config next to the exe (validated URL + public anon key only).
Write-PublicSupabaseConfig (Join-Path $studioStage 'supabase.json')
& $wd --release --no-translations --no-system-d3d-compiler --no-opengl-sw --dir $studioStage (Join-Path $studioStage 'crumblt-studio.exe') | Out-Null
if ($LASTEXITCODE -ne 0) { throw "windeployqt failed (exit $LASTEXITCODE)" }
foreach ($f in @('libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll')) {
  Copy-Item (Join-Path $QtCompilerBin $f) (Join-Path $studioStage $f) -Force
}
$licDir = Join-Path $root 'third_party\licenses'
Copy-Item (Join-Path $licDir 'lgpl-3.0.txt') (Join-Path $studioStage 'LICENSE.Qt-LGPLv3.txt') -Force
Copy-Item (Join-Path $licDir 'gpl-3.0.txt') (Join-Path $studioStage 'LICENSE.Qt-GPLv3.txt') -Force
Copy-Item (Join-Path $licDir 'Qt-NOTICE.txt') (Join-Path $studioStage 'QT-NOTICE.txt') -Force
Copy-Item (Join-Path $root 'docs\bundle-third-party.txt') (Join-Path $studioStage 'THIRD_PARTY_NOTICES.txt') -Force
Copy-Item (Join-Path $root 'third_party\luau\LICENSE.txt') (Join-Path $studioStage 'LICENSE.Luau.txt') -Force
Copy-Item (Join-Path $root 'third_party\luau\lua_LICENSE.txt') (Join-Path $studioStage 'LICENSE.Lua.txt') -Force
Set-Content (Join-Path $studioStage 'README.txt') ("Crumblt Studio`r`nRun crumblt-studio.exe.`r`n`r`nThe editor UI is built with Qt 6 (LGPLv3, dynamically linked; see QT-NOTICE.txt).`r`nAutomation flags (--headless, --capture-quality, --capture-rt) are handled by the same exe.`r`n")

# ---- Client (Qt 6 Widgets build, required) -------------------------------
$qtClientDir = $clientBuildPath
$qtClientExe = Join-Path $qtClientDir 'crumblt-client.exe'
if (-not (Test-Path $qtClientExe)) { throw "missing $qtClientExe - build the Qt Client first (cmake --build build/qt --target crumblt-client)" }
if (-not (Test-Path $clientStage)) { New-Item -ItemType Directory -Path $clientStage | Out-Null }
$wd = Join-Path $QtBin 'windeployqt.exe'
if (-not (Test-Path $wd)) { throw "windeployqt.exe not found at $wd (pass -QtBin <dir>)" }
foreach ($f in @('crumblt-client.exe','wasmtime.dll','SDL3.dll')) {
  $src = Join-Path $qtClientDir $f
  if (-not (Test-Path $src)) { throw "missing $src - build the Qt Client first (cmake --build build/qt --target crumblt-client)" }
  Copy-Item $src (Join-Path $clientStage $f) -Force
}
# Account login config next to the exe (validated URL + public anon key only).
Write-PublicSupabaseConfig (Join-Path $clientStage 'supabase.json')
& $wd --release --no-translations --no-system-d3d-compiler --no-opengl-sw --dir $clientStage (Join-Path $clientStage 'crumblt-client.exe') | Out-Null
if ($LASTEXITCODE -ne 0) { throw "windeployqt failed (exit $LASTEXITCODE)" }
foreach ($f in @('libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll')) {
  Copy-Item (Join-Path $QtCompilerBin $f) (Join-Path $clientStage $f) -Force
}
$licDir = Join-Path $root 'third_party\licenses'
Copy-Item (Join-Path $licDir 'lgpl-3.0.txt') (Join-Path $clientStage 'LICENSE.Qt-LGPLv3.txt') -Force
Copy-Item (Join-Path $licDir 'gpl-3.0.txt') (Join-Path $clientStage 'LICENSE.Qt-GPLv3.txt') -Force
Copy-Item (Join-Path $licDir 'Qt-NOTICE.txt') (Join-Path $clientStage 'QT-NOTICE.txt') -Force
Copy-Item (Join-Path $root 'docs\bundle-third-party.txt') (Join-Path $clientStage 'THIRD_PARTY_NOTICES.txt') -Force
Copy-Item (Join-Path $root 'third_party\luau\LICENSE.txt') (Join-Path $clientStage 'LICENSE.Luau.txt') -Force
Copy-Item (Join-Path $root 'third_party\luau\lua_LICENSE.txt') (Join-Path $clientStage 'LICENSE.Lua.txt') -Force
Set-Content (Join-Path $clientStage 'README.txt') ("Crumblt Client`r`nRun crumblt-client.exe.`r`n`r`nThe game client UI is built with Qt 6 (LGPLv3, dynamically linked; see QT-NOTICE.txt).`r`nAutomation flags (--headless, --capture-quality, --capture-rt, --self-test-gravity, --play-local,`r`n--latency-probe, --simulate-wasd, --duration, --max-packets, --drop-rate, --verbose-network)`r`nare handled by the same exe.`r`n")
# ---- Avatar rig assets (M4) ---------------------------------------------
# Client/Studio packages ship the animated avatar rig + notice under
# assets\models\avatar next to the exes so the runtime resolves
# "assets/models/avatar/..." from the package root without the repo or
# third_party/. The hash check keeps a stale/modified rig out of releases.
$avatarSrc = Join-Path $root 'assets\models\avatar'
$avatarFiles = @('avatar_animated_v3.glb','avatar_animated_v3.NOTICE.txt','blocky_avatar.glb','blocky_avatar.NOTICE.txt')
foreach ($f in $avatarFiles) {
  if (-not (Test-Path (Join-Path $avatarSrc $f))) { throw "missing avatar asset assets\models\avatar\$f" }
}
$avatarHashes = @{
  'avatar_animated_v3.glb' = '5EF075108BE3E425ABA0EBE6DCBAD3239CA37912C5343605D701DDBDC3E68E9F'
  'blocky_avatar.glb' = '9DDB4406135374B90974B3FBE7389D6BC1E570482FFB7E8B80128563C948E77E'
}
foreach ($h in $avatarHashes.GetEnumerator()) {
  $actualAvatarHash = (Get-FileHash (Join-Path $avatarSrc $h.Key) -Algorithm SHA256).Hash
  if ($actualAvatarHash -ne $h.Value) { throw "avatar rig hash mismatch for $($h.Key): expected $($h.Value) got $actualAvatarHash" }
}
foreach ($stageDir in @($clientStage, $studioStage)) {
  $dst = Join-Path $stageDir 'assets\models\avatar'
  if (-not (Test-Path $dst)) { New-Item -ItemType Directory -Path $dst -Force | Out-Null }
  foreach ($f in $avatarFiles) { Copy-Item (Join-Path $avatarSrc $f) (Join-Path $dst $f) -Force }
}

$clientZip=Join-Path $outRoot "crumblt-client-v$Version-win64.zip"
$studioZip=Join-Path $outRoot "crumblt-studio-v$Version-win64.zip"
Zip-Stage $clientStage $clientZip $null
Zip-Stage $studioStage $studioZip $null
Assert-ZipAllowlist $clientZip 'client'
Assert-ZipAllowlist $studioZip 'studio'
Assert-ZipRequired $clientZip 'client'
Assert-ZipRequired $studioZip 'studio'

# Stable launcher setup zip (never versioned - website links here forever)
$setupZip=Join-Path $outRoot 'crumblt-launcher-setup.zip'
$stage=Join-Path $env:TEMP ('crumblt-setup-'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $stage | Out-Null
$lc=Join-Path $launcherBuildPath 'crumblt-launcher-client.exe'
$ls=Join-Path $launcherBuildPath 'crumblt-launcher-studio.exe'
if(-not (Test-Path $lc) -or -not (Test-Path $ls)){ throw 'launcher exes not built' }
Copy-Item $lc (Join-Path $stage 'crumblt-launcher-client.exe')
Copy-Item $ls (Join-Path $stage 'crumblt-launcher-studio.exe')
foreach ($f in @('libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll')) {
  $src = Join-Path $LauncherCompilerBin $f
  if (-not (Test-Path $src)) { throw "missing $src - pass -LauncherCompilerBin <dir>" }
  Copy-Item $src (Join-Path $stage $f) -Force
}
Set-Content (Join-Path $stage 'README.txt') "Crumblt Launcher`r`nRun crumblt-launcher-client.exe (game) or crumblt-launcher-studio.exe (editor).`r`nKeep the bundled DLL files next to the exes (libgcc_s_seh-1.dll, libstdc++-6.dll, libwinpthread-1.dll).`r`nThey check crumblt.com/latest.json, download updates to %LOCALAPPDATA%\Crumblt, and register in Add/Remove Programs.`r`n"
if(Test-Path $setupZip){ Remove-Item $setupZip }
[IO.Compression.ZipFile]::CreateFromDirectory($stage,$setupZip)
Remove-Item $stage -Recurse
Assert-ZipAllowlist $setupZip 'launcher'
Assert-ZipRequired $setupZip 'launcher'
Remove-Item $stageRoot -Recurse -Force -ErrorAction SilentlyContinue
$sumLines = @()
foreach($z in @("crumblt-client-v$Version-win64.zip","crumblt-studio-v$Version-win64.zip","crumblt-launcher-setup.zip")){
  $i=Get-Item (Join-Path $outRoot $z)
  if ($i.Length -le 0) { throw "packaged archive is empty: $z" }
  echo "$z $($i.Length) bytes"
  $h=(Get-FileHash -LiteralPath $i.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
  $sumLines += "$h  $z"
}
$shaPath = Join-Path $outRoot 'SHA256SUMS.txt'
[IO.File]::WriteAllText($shaPath, ([string]::Join([Environment]::NewLine, $sumLines) + [Environment]::NewLine), (New-Object System.Text.UTF8Encoding($false)))
echo "$shaPath written"
echo 'Now run publish_release.ps1 to upload to GitHub Releases + write latest.json'
