# Package client+studio zips (and stable launcher setup zip) for a release.
# Usage: powershell -ExecutionPolicy Bypass -File package_release.ps1 -Version 1.5.0
# IMPORTANT: version is just a label for the zip names + latest.json.
# It does NOT rebuild anything - the zips bundle whatever exes already
# exist in build/ (or build/qt/). Rebuild only when code actually changed, then run
# this to re-zip. Same-version re-publish is fine for content fixes:
# the launcher re-downloads when latest.json's sha256 differs.
#
# Studio: when build\qt\src\studio\crumblt-studio.exe exists (the Qt UI build),
# the Studio zip bundles that build instead of the legacy one:
#   crumblt-studio.exe        - Qt 6 Widgets shell (editor UI + viewport)
#   crumblt-studio-legacy.exe - ImGui editor; owns --headless/--capture-quality/--capture-rt
#                               and is launched by crumblt-studio.exe to forward those flags
#   Qt 6 runtime + plugins    - staged with windeployqt from the Qt kit
#   LGPLv3 / GPLv3 texts + QT-NOTICE.txt
# Pass -LegacyStudio to keep bundling build\src\studio (pre-Qt editor).
#
# Client: when build\qt\src\client\crumblt-client.exe exists (the Qt UI build),
# the Client zip bundles that build instead of the legacy one:
#   crumblt-client.exe        - Qt 6 Widgets shell (login/rooms/handshake/world)
#   crumblt-client-legacy.exe - ImGui/SDL client; owns --headless/--capture-quality/
#                               --capture-rt/--self-test-gravity/--play-local and is
#                               launched by crumblt-client.exe to forward those flags
#   Qt 6 runtime + plugins    - staged with windeployqt from the Qt kit
#   LGPLv3 / GPLv3 texts + QT-NOTICE.txt
# Pass -LegacyClient to keep bundling build\src\client (pre-Qt client).
#
# Avatar rig (M4): both zips include assets\models\avatar\avatar_animated_v3.glb
# plus its NOTICE file; the SHA-256 is verified before staging.
#
# Launcher setup zip: both launcher exes plus the MinGW runtime DLLs they
# import (libgcc_s_seh-1, libstdc++-6, libwinpthread-1) from
# -LauncherCompilerBin (default C:\mingw64\bin, the compiler for build\).
# Without those DLLs the launcher fails to start on machines without MinGW.
param(
  [string]$Version = '1.5.0',
  [switch]$LegacyStudio,
  [switch]$LegacyClient,
  [string]$QtBin = 'C:\Qt\6.12.1\mingw_64\bin',
  [string]$QtCompilerBin = 'C:\Qt\Tools\mingw1510_64\bin',
  [string]$LauncherCompilerBin = 'C:\mingw64\bin',
  [string]$OutDir = 'public-releases'
)
$ErrorActionPreference='Stop'
$root=(Get-Location).Path
$outRoot = if ([IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $root $OutDir }
if (-not (Test-Path $outRoot)) { New-Item -ItemType Directory -Path $outRoot | Out-Null }
Add-Type -AssemblyName System.IO.Compression.FileSystem
function Zip-Stage($srcDir,$zipPath,$exeSrc){
  $stage=Join-Path $env:TEMP ('crumblt-stage-'+[guid]::NewGuid().ToString('N'))
  New-Item -ItemType Directory -Path $stage | Out-Null
  if (Test-Path $srcDir) {
    Get-ChildItem $srcDir -Force | Where-Object { $_.Name -ne 'imgui.ini' } | ForEach-Object {
      Copy-Item $_.FullName (Join-Path $stage $_.Name) -Recurse -Force
    }
  }
  if ($exeSrc) { Copy-Item $exeSrc (Join-Path $stage (Split-Path $exeSrc -Leaf)) -Force }
  Remove-Item (Join-Path $stage 'imgui.ini') -ErrorAction SilentlyContinue
  if (Test-Path $zipPath) { Remove-Item $zipPath }
  [IO.Compression.ZipFile]::CreateFromDirectory($stage,$zipPath)
  Remove-Item $stage -Recurse
}
$clientStage=Join-Path $outRoot 'crumblt-client'
$studioStage=Join-Path $outRoot 'crumblt-studio'

# ---- Studio: pick the Qt build when present -------------------------------
$qtStudioDir = Join-Path $root 'build\qt\src\studio'
$qtStudioExe = Join-Path $qtStudioDir 'crumblt-studio.exe'
$useQtStudio = (-not $LegacyStudio) -and (Test-Path $qtStudioExe)
if ($useQtStudio) {
  if (-not (Test-Path $studioStage)) { New-Item -ItemType Directory -Path $studioStage | Out-Null }
  $wd = Join-Path $QtBin 'windeployqt.exe'
  if (-not (Test-Path $wd)) { throw "windeployqt.exe not found at $wd (pass -QtBin <dir>, or -LegacyStudio)" }
  foreach ($f in @('crumblt-studio.exe','crumblt-studio-legacy.exe','wasmtime.dll','SDL3.dll')) {
    $src = Join-Path $qtStudioDir $f
    if (-not (Test-Path $src)) { throw "missing $src - build the Qt studio first (cmake --build build/qt)" }
    Copy-Item $src (Join-Path $studioStage $f) -Force
  }
  # Drop old Qt plugin folders so windeployqt stages a clean set.
  foreach ($d in @('platforms','styles','imageformats','tls','networkinformation','generic','iconengines','platforminputcontexts')) {
    $dst = Join-Path $studioStage $d
    if (Test-Path $dst) { Remove-Item $dst -Recurse -Force }
  }
  # The staging folder persists between runs; Studio writes project scripts
  # (scripts*.luau) next to its exe when launched from the staged folder.
  # Those are user project data, not part of the editor install.
  if (Test-Path (Join-Path $studioStage 'scripts')) { Remove-Item (Join-Path $studioStage 'scripts') -Recurse -Force }
  # Account login config next to the exe (URL + publishable anon key).
  $supa = Join-Path $root 'supabase.json'
  if (Test-Path $supa) { Copy-Item $supa (Join-Path $studioStage 'supabase.json') -Force }
  & $wd --release --no-translations --no-system-d3d-compiler --no-opengl-sw --dir $studioStage (Join-Path $studioStage 'crumblt-studio.exe') | Out-Null
  if ($LASTEXITCODE -ne 0) { throw "windeployqt failed (exit $LASTEXITCODE)" }
  foreach ($f in @('libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll')) {
    Copy-Item (Join-Path $QtCompilerBin $f) (Join-Path $studioStage $f) -Force
  }
  $licDir = Join-Path $root 'third_party\licenses'
  Copy-Item (Join-Path $licDir 'lgpl-3.0.txt') (Join-Path $studioStage 'LICENSE.Qt-LGPLv3.txt') -Force
  Copy-Item (Join-Path $licDir 'gpl-3.0.txt') (Join-Path $studioStage 'LICENSE.Qt-GPLv3.txt') -Force
  Copy-Item (Join-Path $licDir 'Qt-NOTICE.txt') (Join-Path $studioStage 'QT-NOTICE.txt') -Force
  Set-Content (Join-Path $studioStage 'README.txt') ("Crumblt Studio (Qt UI)`r`nRun crumblt-studio.exe.`r`n`r`nThe editor UI is built with Qt 6 (LGPLv3, dynamically linked; see QT-NOTICE.txt).`r`ncrumblt-studio-legacy.exe is the previous ImGui editor. It is kept beside the Qt exe for`r`nheadless/automation flags (--headless, --capture-quality, --capture-rt), which`r`ncrumblt-studio.exe forwards to it automatically.`r`n")
  $studioExeSrc = Join-Path $studioStage 'crumblt-studio.exe'
} else {
  $studioExeSrc = Join-Path $root 'build\src\studio\crumblt-studio.exe'
}

# ---- Client: pick the Qt build when present -------------------------------
$qtClientDir = Join-Path $root 'build\qt\src\client'
$qtClientExe = Join-Path $qtClientDir 'crumblt-client.exe'
$useQtClient = (-not $LegacyClient) -and (Test-Path $qtClientExe)
if ($useQtClient) {
  if (-not (Test-Path $clientStage)) { New-Item -ItemType Directory -Path $clientStage | Out-Null }
  $wd = Join-Path $QtBin 'windeployqt.exe'
  if (-not (Test-Path $wd)) { throw "windeployqt.exe not found at $wd (pass -QtBin <dir>, or -LegacyClient)" }
  foreach ($f in @('crumblt-client.exe','crumblt-client-legacy.exe','wasmtime.dll','SDL3.dll')) {
    $src = Join-Path $qtClientDir $f
    if (-not (Test-Path $src)) { throw "missing $src - build the Qt client first (cmake --build build/qt)" }
    Copy-Item $src (Join-Path $clientStage $f) -Force
  }
  # Drop old Qt plugin folders so windeployqt stages a clean set.
  foreach ($d in @('platforms','styles','imageformats','tls','networkinformation','generic','iconengines','platforminputcontexts')) {
    $dst = Join-Path $clientStage $d
    if (Test-Path $dst) { Remove-Item $dst -Recurse -Force }
  }
  # Account login config next to the exe (URL + publishable anon key).
  $supa = Join-Path $root 'supabase.json'
  if (Test-Path $supa) { Copy-Item $supa (Join-Path $clientStage 'supabase.json') -Force }
  & $wd --release --no-translations --no-system-d3d-compiler --no-opengl-sw --dir $clientStage (Join-Path $clientStage 'crumblt-client.exe') | Out-Null
  if ($LASTEXITCODE -ne 0) { throw "windeployqt failed (exit $LASTEXITCODE)" }
  foreach ($f in @('libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll')) {
    Copy-Item (Join-Path $QtCompilerBin $f) (Join-Path $clientStage $f) -Force
  }
  $licDir = Join-Path $root 'third_party\licenses'
  Copy-Item (Join-Path $licDir 'lgpl-3.0.txt') (Join-Path $clientStage 'LICENSE.Qt-LGPLv3.txt') -Force
  Copy-Item (Join-Path $licDir 'gpl-3.0.txt') (Join-Path $clientStage 'LICENSE.Qt-GPLv3.txt') -Force
  Copy-Item (Join-Path $licDir 'Qt-NOTICE.txt') (Join-Path $clientStage 'QT-NOTICE.txt') -Force
  Set-Content (Join-Path $clientStage 'README.txt') ("Crumblt Client (Qt UI)`r`nRun crumblt-client.exe.`r`n`r`nThe game client UI is built with Qt 6 (LGPLv3, dynamically linked; see QT-NOTICE.txt).`r`ncrumblt-client-legacy.exe is the previous ImGui/SDL client. It is kept beside the Qt exe for`r`nheadless/automation flags (--headless, --capture-quality, --capture-rt, --self-test-gravity,`r`n--play-local, --latency-probe, --simulate-wasd, --duration, --max-packets, --drop-rate),`r`nwhich crumblt-client.exe forwards to it automatically.`r`n")
  $clientExeSrc = Join-Path $clientStage 'crumblt-client.exe'
} else {
  $clientExeSrc = Join-Path $root 'build\src\client\crumblt-client.exe'
}

# ---- Avatar rig assets (M4) ---------------------------------------------
# Client/Studio packages ship the animated avatar rig + notice under
# assets\models\avatar next to the exes so the runtime resolves
# "assets/models/avatar/..." from the package root without the repo or
# third_party/. The hash check keeps a stale/modified rig out of releases.
$avatarSrc = Join-Path $root 'assets\models\avatar'
$avatarFiles = @('avatar_animated_v3.glb','avatar_animated_v3.NOTICE.txt')
foreach ($f in $avatarFiles) {
  if (-not (Test-Path (Join-Path $avatarSrc $f))) { throw "missing avatar asset assets\models\avatar\$f" }
}
$expectedAvatarHash = '5EF075108BE3E425ABA0EBE6DCBAD3239CA37912C5343605D701DDBDC3E68E9F'
$actualAvatarHash = (Get-FileHash (Join-Path $avatarSrc 'avatar_animated_v3.glb') -Algorithm SHA256).Hash
if ($actualAvatarHash -ne $expectedAvatarHash) { throw "avatar rig hash mismatch: expected $expectedAvatarHash got $actualAvatarHash" }
foreach ($stageDir in @($clientStage, $studioStage)) {
  $dst = Join-Path $stageDir 'assets\models\avatar'
  if (-not (Test-Path $dst)) { New-Item -ItemType Directory -Path $dst -Force | Out-Null }
  foreach ($f in $avatarFiles) { Copy-Item (Join-Path $avatarSrc $f) (Join-Path $dst $f) -Force }
}

Zip-Stage $clientStage (Join-Path $outRoot "crumblt-client-v$Version-win64.zip") $clientExeSrc
Zip-Stage $studioStage (Join-Path $outRoot "crumblt-studio-v$Version-win64.zip") $studioExeSrc

# Stable launcher setup zip (never versioned - website links here forever)
$setupZip=Join-Path $outRoot 'crumblt-launcher-setup.zip'
$stage=Join-Path $env:TEMP ('crumblt-setup-'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $stage | Out-Null
$lc=Join-Path $root 'build\src\launcher\crumblt-launcher-client.exe'
$ls=Join-Path $root 'build\src\launcher\crumblt-launcher-studio.exe'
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
foreach($z in @("crumblt-client-v$Version-win64.zip","crumblt-studio-v$Version-win64.zip","crumblt-launcher-setup.zip")){
  $i=Get-Item (Join-Path $outRoot $z); echo "$z $($i.Length) bytes"
}
echo 'Now run publish_release.ps1 to upload to GitHub Releases + write latest.json'
