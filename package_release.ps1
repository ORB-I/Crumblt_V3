# Package client+studio zips (and stable launcher setup zip) for a release.
# Usage: powershell -ExecutionPolicy Bypass -File package_release.ps1 -Version 1.4.7
# IMPORTANT: version is just a label for the zip names + latest.json.
# It does NOT rebuild anything - the zips bundle whatever exes already
# exist in build/. Rebuild only when code actually changed, then run
# this to re-zip. Same-version re-publish is fine for content fixes:
# the launcher re-downloads when latest.json's sha256 differs.
param([string]$Version = '1.4.7')
$ErrorActionPreference='Stop'
$root=(Get-Location).Path
Add-Type -AssemblyName System.IO.Compression.FileSystem
function Zip-Stage($srcDir,$zipPath,$exeSrc){
  $stage=Join-Path $env:TEMP ('crumblt-stage-'+[guid]::NewGuid().ToString('N'))
  New-Item -ItemType Directory -Path $stage | Out-Null
  Get-ChildItem $srcDir -File | ForEach-Object { Copy-Item $_.FullName (Join-Path $stage $_.Name) }
  if ($exeSrc) { Copy-Item $exeSrc (Join-Path $stage (Split-Path $exeSrc -Leaf)) -Force }
  Remove-Item (Join-Path $stage 'imgui.ini') -ErrorAction SilentlyContinue
  if (Test-Path $zipPath) { Remove-Item $zipPath }
  [IO.Compression.ZipFile]::CreateFromDirectory($stage,$zipPath)
  Remove-Item $stage -Recurse
}
$clientStage=Join-Path $root 'public-releases\crumblt-client'
$studioStage=Join-Path $root 'public-releases\crumblt-studio'
Zip-Stage $clientStage (Join-Path $root "public-releases\crumblt-client-v$Version-win64.zip") (Join-Path $root 'build\src\client\crumblt-client.exe')
Zip-Stage $studioStage (Join-Path $root "public-releases\crumblt-studio-v$Version-win64.zip") (Join-Path $root 'build\src\studio\crumblt-studio.exe')
# Stable launcher setup zip (never versioned - website links here forever)
$setupZip=Join-Path $root 'public-releases\crumblt-launcher-setup.zip'
$stage=Join-Path $env:TEMP ('crumblt-setup-'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $stage | Out-Null
$lc=Join-Path $root 'build\src\launcher\crumblt-launcher-client.exe'
$ls=Join-Path $root 'build\src\launcher\crumblt-launcher-studio.exe'
if(-not (Test-Path $lc) -or -not (Test-Path $ls)){ throw 'launcher exes not built' }
Copy-Item $lc (Join-Path $stage 'crumblt-launcher-client.exe')
Copy-Item $ls (Join-Path $stage 'crumblt-launcher-studio.exe')
Set-Content (Join-Path $stage 'README.txt') "Crumblt Launcher`r`nRun crumblt-launcher-client.exe (game) or crumblt-launcher-studio.exe (editor).`r`nThey check crumblt.com/latest.json, download updates to %LOCALAPPDATA%\Crumblt, and register in Add/Remove Programs.`r`n"
if(Test-Path $setupZip){ Remove-Item $setupZip }
[IO.Compression.ZipFile]::CreateFromDirectory($stage,$setupZip)
Remove-Item $stage -Recurse
foreach($z in @("public-releases\crumblt-client-v$Version-win64.zip","public-releases\crumblt-studio-v$Version-win64.zip","public-releases\crumblt-launcher-setup.zip")){
  $i=Get-Item (Join-Path $root $z); echo "$z $($i.Length) bytes"
}
echo 'Now run publish_release.ps1 to upload to GitHub Releases + write latest.json'
