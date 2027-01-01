#Requires -Version 5.1
<#
.SYNOPSIS
  Manage the local Crumblt supervisor as a Task Scheduler background service.

.DESCRIPTION
  Registers a hidden, at-startup scheduled task (SYSTEM) that runs the
  supervisor from an admin-protected install directory (default
  %ProgramFiles%\Crumblt\Supervisor, copied by -Action install) and asks
  Task Scheduler to restart it if it exits. The public Supabase URL/key are
  read from supabase.json; the owner allowlist and admin API secret are read
  from the ignored host-local supervisor.local.json and passed to the
  supervisor via environment variables (never argv, logs, or repo defaults).
  install/uninstall/start/stop/restart require an elevated PowerShell.

  The supervisor listens on 127.0.0.1:8080 by default and stores its rooms and
  supervisor.log under build\src\supervisor\rooms.

.EXAMPLES
  powershell -ExecutionPolicy Bypass -File supervisor_service.ps1 -Action install
  powershell -ExecutionPolicy Bypass -File supervisor_service.ps1 -Action start
  powershell -ExecutionPolicy Bypass -File supervisor_service.ps1 -Action restart
  powershell -ExecutionPolicy Bypass -File supervisor_service.ps1 -Action status
  powershell -ExecutionPolicy Bypass -File supervisor_service.ps1 -Action uninstall
#>
[CmdletBinding()]
param(
  [ValidateSet('install', 'uninstall', 'start', 'stop', 'restart', 'status', 'run')]
  [string]$Action = 'status',
  [string]$TaskName = 'CrumbltSupervisor',
  [string]$TaskPath = '\Crumblt\',
  [string]$Root = '',
  [string]$InstallDir = (Join-Path $env:ProgramFiles 'Crumblt\Supervisor'),
  [int]$Port = 8080,
  [int]$RestartDelaySeconds = 5,
  [string]$CompilerBin = 'C:\mingw64\bin'
)

$ErrorActionPreference = 'Stop'
$scriptPath = $MyInvocation.MyCommand.Path
if ([string]::IsNullOrWhiteSpace($Root)) {
  $Root = Split-Path -Parent $scriptPath
}
$Root = (Resolve-Path -LiteralPath $Root).Path
$supervisorExe = Join-Path $Root 'build\src\supervisor\crumblt-supervisor.exe'
$serverExe = Join-Path $Root 'build\src\server\crumblt-server.exe'
$roomsDir = Join-Path $Root 'build\src\supervisor\rooms'
$supabaseJson = Join-Path $Root 'supabase.json'
$serviceLog = Join-Path $roomsDir 'supervisor-service.log'
$stopFlag = Join-Path $roomsDir 'supervisor-service.stop'

function Get-SupervisorConfig {
  if (-not (Test-Path -LiteralPath $supabaseJson)) { throw "missing $supabaseJson" }
  $cfg = Get-Content -LiteralPath $supabaseJson -Raw | ConvertFrom-Json
  $urlField = [string]$cfg.url
  $keyField = if ($cfg.anon_key) { [string]$cfg.anon_key } elseif ($cfg.anonKey) { [string]$cfg.anonKey } else { '' }
  if ([string]::IsNullOrWhiteSpace($urlField) -or [string]::IsNullOrWhiteSpace($keyField)) {
    throw 'supabase.json missing url/anon_key'
  }
  if ($urlField -notmatch '^https?://[^/\s]+') { throw 'supabase.json url must be an http(s) URL' }
  # Bare project origin only (the supervisor appends /auth/v1, /rest/v1).
  foreach ($suffix in @('/rest/v1', '/auth/v1')) {
    if ($urlField.EndsWith($suffix)) {
      $urlField = $urlField.Substring(0, $urlField.Length - $suffix.Length)
    }
  }
  $urlField = $urlField.TrimEnd('/')
  return @{ Url = [string]$urlField; Key = [string]$keyField }
}

function Get-LocalSupervisorConfig {
  $localPath = Join-Path $Root 'supervisor.local.json'
  if (-not (Test-Path -LiteralPath $localPath)) {
    throw "missing $localPath (create owner_allowlist and admin_secret; see supervisor.local.example.json)"
  }
  $lc = Get-Content -LiteralPath $localPath -Raw | ConvertFrom-Json
  $items = @($lc.owner_allowlist) | ForEach-Object { ([string]$_).Trim() } | Where-Object { $_ }
  $secret = ([string]$lc.admin_secret).Trim()
  $receipt = ([string]$lc.publish_receipt_secret).Trim()
  if ($items.Count -eq 0) { throw "supervisor.local.json has no owner_allowlist entries" }
  if ([string]::IsNullOrWhiteSpace($secret)) { throw "supervisor.local.json has no admin_secret" }
  if ($receipt -and $receipt -notmatch '^[0-9a-f]{64}$') { throw "supervisor.local.json publish_receipt_secret must be 64 lowercase hex characters" }
  return @{ OwnerAllowlist = ($items -join ','); AdminSecret = $secret; ReceiptSecret = $receipt }
}

function Assert-Administrator {
  $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
  $principal = New-Object Security.Principal.WindowsPrincipal($identity)
  if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'this action requires an elevated (Administrator) PowerShell'
  }
}

function Protect-SecretFile {
  param([string]$Path)
  if (-not (Test-Path -LiteralPath $Path)) { throw "missing $Path" }
  & icacls.exe $Path /inheritance:r /grant:r '*S-1-5-18:(F)' '*S-1-5-32-544:(F)' | Out-Null
  if ($LASTEXITCODE -ne 0) { throw "failed to restrict permissions on $Path" }
}

function Write-ServiceLog {
  param([string]$Message)
  if (-not (Test-Path -LiteralPath $roomsDir)) {
    New-Item -ItemType Directory -Path $roomsDir -Force | Out-Null
  }
  $line = '[{0}] {1}' -f (Get-Date).ToString('yyyy-MM-ddTHH:mm:ssK'), $Message
  Add-Content -LiteralPath $serviceLog -Value $line -Encoding UTF8
}

function Get-Health {
  try {
    $resp = Invoke-WebRequest -UseBasicParsing -Uri ("http://127.0.0.1:{0}/health" -f $Port) -TimeoutSec 2
    if ($resp.StatusCode -eq 200) { return [string]$resp.Content }
  } catch {
  }
  return $null
}

function Wait-Health {
  param([int]$TimeoutSeconds = 20)
  $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
  do {
    $health = Get-Health
    if ($null -ne $health) { return $health }
    Start-Sleep -Milliseconds 250
  } while ((Get-Date) -lt $deadline)
  return $null
}

function Get-ManagedTask {
  try {
    return Get-ScheduledTask -TaskName $TaskName -TaskPath $TaskPath -ErrorAction Stop
  } catch {
    return $null
  }
}

function Get-ManagedSupervisorProcesses {
  $roomsPattern = [regex]::Escape($roomsDir)
  $portPattern = '--port\s+' + $Port + '(\s|$)'
  return @(Get-CimInstance Win32_Process -Filter "Name='crumblt-supervisor.exe'" -ErrorAction SilentlyContinue |
    Where-Object {
      $cmd = [string]$_.CommandLine
      $_.ExecutablePath -and
      [string]::Equals([string]$_.ExecutablePath, $supervisorExe, [StringComparison]::OrdinalIgnoreCase) -and
      $cmd -and
      ($cmd -match ('--rooms-dir\s+"?' + $roomsPattern + '"?\s+(--|$)')) -and
      ($cmd -match $portPattern)
    })
}

function Get-ManagedWrapperProcesses {
  $scriptPattern = [regex]::Escape($scriptPath)
  $rootPattern = [regex]::Escape($Root)
  return @(Get-CimInstance Win32_Process -Filter "Name='powershell.exe'" -ErrorAction SilentlyContinue |
    Where-Object {
      $cmd = [string]$_.CommandLine
      if (-not $cmd) { return $false }
      ($cmd -match ('-File\s+"?' + $scriptPattern + '"?\s')) -and
      ($cmd -match '-Action\s+run\b') -and
      ($cmd -match ('-Root\s+"?' + $rootPattern + '"?\s')) -and
      ($cmd -match ('-Port\s+' + $Port + '(\s|$)'))
    })
}

function Invoke-Run {
  if (-not (Test-Path -LiteralPath $supervisorExe)) { throw "missing supervisor executable: $supervisorExe" }
  if (-not (Test-Path -LiteralPath $serverExe)) { throw "missing room server executable: $serverExe" }
  $cfg = Get-SupervisorConfig
  $local = Get-LocalSupervisorConfig
  if (-not (Test-Path -LiteralPath $roomsDir)) {
    New-Item -ItemType Directory -Path $roomsDir -Force | Out-Null
  }
  # Secrets travel in the child environment only, never in argv or logs.
  $env:CRUMBLT_OWNER_ALLOWLIST = $local.OwnerAllowlist
  $env:CRUMBLT_ADMIN_API_SECRET = $local.AdminSecret
  if ($local.ReceiptSecret) { $env:CRUMBLT_PUBLISH_RECEIPT_SECRET = $local.ReceiptSecret } else { Remove-Item Env:CRUMBLT_PUBLISH_RECEIPT_SECRET -ErrorAction SilentlyContinue }
  $supArgs = @(
    '--port', "$Port",
    '--bind', '127.0.0.1',
    '--rooms-dir', $roomsDir,
    '--supabase-url', $cfg.Url,
    '--supabase-anon-key', $cfg.Key
  )
  Write-ServiceLog ("wrapper started (pid={0}) on 127.0.0.1:{1}" -f $PID, $Port)
  while ($true) {
    if (Test-Path -LiteralPath $stopFlag) {
      Write-ServiceLog 'stop requested before launch; wrapper exiting'
      exit 0
    }
    if ((Test-Path -LiteralPath $serviceLog) -and ((Get-Item -LiteralPath $serviceLog).Length -gt 5MB)) {
      Move-Item -LiteralPath $serviceLog -Destination ($serviceLog + '.old') -Force
    }
    Write-ServiceLog ("starting supervisor (wrapper pid={0})" -f $PID)
    $code = 1
    try {
      & $supervisorExe @supArgs
      if ($null -ne $LASTEXITCODE) { $code = [int]$LASTEXITCODE }
    } catch {
      Write-ServiceLog ('supervisor launch failed: ' + $_.Exception.Message)
      $code = 1
    }
    Write-ServiceLog ("supervisor exited code={0}" -f $code)
    if (Test-Path -LiteralPath $stopFlag) {
      Write-ServiceLog 'stop requested; wrapper exiting'
      exit 0
    }
    Write-ServiceLog ("restarting supervisor in {0}s" -f $RestartDelaySeconds)
    $resume = (Get-Date).AddSeconds($RestartDelaySeconds)
    while ((Get-Date) -lt $resume) {
      if (Test-Path -LiteralPath $stopFlag) {
        Write-ServiceLog 'stop requested during restart delay; wrapper exiting'
        exit 0
      }
      Start-Sleep -Milliseconds 250
    }
  }
}

function Invoke-Install {
  Assert-Administrator
  if (-not (Test-Path -LiteralPath $supervisorExe)) { throw "missing supervisor executable: $supervisorExe" }
  if (-not (Test-Path -LiteralPath $serverExe)) { throw "missing room server executable: $serverExe" }
  $null = Get-SupervisorConfig
  $null = Get-LocalSupervisorConfig
  $install = [IO.Path]::GetFullPath($InstallDir)
  New-Item -ItemType Directory -Path $install -Force | Out-Null
  $dstSupervisorDir = Join-Path $install 'build\src\supervisor'
  $dstServerDir = Join-Path $install 'build\src\server'
  New-Item -ItemType Directory -Path $dstSupervisorDir -Force | Out-Null
  New-Item -ItemType Directory -Path $dstServerDir -Force | Out-Null
  Copy-Item -LiteralPath $scriptPath -Destination (Join-Path $install 'supervisor_service.ps1') -Force
  Copy-Item -LiteralPath $supervisorExe -Destination (Join-Path $dstSupervisorDir 'crumblt-supervisor.exe') -Force
  Copy-Item -LiteralPath $serverExe -Destination (Join-Path $dstServerDir 'crumblt-server.exe') -Force
  foreach ($dll in @('wasmtime.dll','SDL3.dll','libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll')) {
    foreach ($srcDir in @((Join-Path $Root 'build\src\server'), (Join-Path $Root 'build\src\supervisor'), $CompilerBin)) {
      $srcDll = Join-Path $srcDir $dll
      if (Test-Path -LiteralPath $srcDll) {
        Copy-Item -LiteralPath $srcDll -Destination (Join-Path $dstServerDir $dll) -Force
        Copy-Item -LiteralPath $srcDll -Destination (Join-Path $dstSupervisorDir $dll) -Force
        break
      }
    }
  }
  # The supervisor and room server are MinGW builds: without these runtime
  # DLLs the SYSTEM service exits immediately with 0xC0000135 (DLL not found).
  foreach ($dll in @('libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll')) {
    foreach ($dst in @($dstSupervisorDir, $dstServerDir)) {
      if (-not (Test-Path -LiteralPath (Join-Path $dst $dll))) {
        throw ("missing {0} for the installed binaries; put the MinGW runtime DLLs in {1} or pass -CompilerBin" -f $dll, $CompilerBin)
      }
    }
  }
  Copy-Item -LiteralPath $supabaseJson -Destination (Join-Path $install 'supabase.json') -Force
  Copy-Item -LiteralPath (Join-Path $Root 'supervisor.local.json') -Destination (Join-Path $install 'supervisor.local.json') -Force
  Protect-SecretFile (Join-Path $install 'supabase.json')
  Protect-SecretFile (Join-Path $install 'supervisor.local.json')
  $installedScript = Join-Path $install 'supervisor_service.ps1'
  $psExe = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
  $arguments = '-NoProfile -NonInteractive -ExecutionPolicy RemoteSigned -WindowStyle Hidden -File "{0}" -Action run -Root "{1}" -Port {2}' -f $installedScript, $install, $Port
  $action = New-ScheduledTaskAction -Execute $psExe -Argument $arguments -WorkingDirectory $install
  $trigger = New-ScheduledTaskTrigger -AtStartup
  $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew -RestartCount 999 -RestartInterval (New-TimeSpan -Minutes 1)
  $principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
  $desc = 'Runs the local Crumblt supervisor in the background on 127.0.0.1:' + $Port + ' and restarts it if it exits.'
  Register-ScheduledTask -TaskName $TaskName -TaskPath $TaskPath -Action $action -Trigger $trigger -Settings $settings -Principal $principal -Description $desc -Force | Out-Null
  Write-Output ("Installed managed task {0}{1} (admin-protected install: {2}, at startup as SYSTEM, restart on failure, hidden window)." -f $TaskPath, $TaskName, $install)
}

function Invoke-Stop {
  Assert-Administrator
  if (-not (Test-Path -LiteralPath $roomsDir)) {
    New-Item -ItemType Directory -Path $roomsDir -Force | Out-Null
  }
  # Ask the wrapper loop to exit instead of relaunching, then stop the task
  # and any leftover processes.
  Set-Content -LiteralPath $stopFlag -Value 'stop' -Encoding ASCII
  try {
    $task = Get-ManagedTask
    $stoppedTask = $false
    if ($null -ne $task -and [string]$task.State -eq 'Running') {
      Stop-ScheduledTask -TaskName $TaskName -TaskPath $TaskPath
      $stoppedTask = $true
      Start-Sleep -Milliseconds 300
    }
    $wrappers = @(Get-ManagedWrapperProcesses)
    foreach ($proc in $wrappers) {
      Stop-Process -Id ([int]$proc.ProcessId) -Force -ErrorAction SilentlyContinue
    }
    $procs = @(Get-ManagedSupervisorProcesses)
    foreach ($proc in $procs) {
      Stop-Process -Id ([int]$proc.ProcessId) -Force -ErrorAction SilentlyContinue
    }
    if ($procs.Count -gt 0) {
      $deadline = (Get-Date).AddSeconds(10)
      do {
        Start-Sleep -Milliseconds 200
        $left = @(Get-ManagedSupervisorProcesses)
      } while ($left.Count -gt 0 -and (Get-Date) -lt $deadline)
      if ($left.Count -gt 0) {
        throw ('could not stop supervisor pid(s): ' + (($left | ForEach-Object { $_.ProcessId }) -join ','))
      }
    }
    $deadline = (Get-Date).AddSeconds(5)
    while ((Get-Date) -lt $deadline) {
      if ($null -eq (Get-Health)) { break }
      Start-Sleep -Milliseconds 200
    }
    if ($procs.Count -gt 0) {
      Write-Output ("Stopped supervisor (killed pid(s): {0})." -f (($procs | ForEach-Object { $_.ProcessId }) -join ','))
    } elseif ($stoppedTask -or $wrappers.Count -gt 0) {
      Write-Output 'Stopped supervisor (managed task stopped).'
    } else {
      Write-Output 'Supervisor was not running.'
    }
  } finally {
    Remove-Item -LiteralPath $stopFlag -Force -ErrorAction SilentlyContinue
  }
}

function Invoke-Start {
  Assert-Administrator
  $task = Get-ManagedTask
  if ($null -eq $task) {
    throw ("scheduled task '{0}{1}' is not installed; run this script with -Action install first" -f $TaskPath, $TaskName)
  }
  Remove-Item -LiteralPath $stopFlag -Force -ErrorAction SilentlyContinue
  $existing = @(Get-ManagedSupervisorProcesses) + @(Get-ManagedWrapperProcesses)
  if ($existing.Count -eq 0) {
    Start-ScheduledTask -TaskName $TaskName -TaskPath $TaskPath
  }
  $health = Wait-Health -TimeoutSeconds 20
  if ($null -eq $health) {
    $info = Get-ScheduledTaskInfo -TaskName $TaskName -TaskPath $TaskPath
    $state = (Get-ManagedTask).State
    throw ("supervisor did not become healthy on 127.0.0.1:{0} within 20s (task state={1}, last result={2}); see {3}" -f $Port, $state, $info.LastTaskResult, $serviceLog)
  }
  $procs = @(Get-ManagedSupervisorProcesses)
  Write-Output ("Started {0}{1} (pid={2})." -f $TaskPath, $TaskName, (($procs | ForEach-Object { $_.ProcessId }) -join ','))
  Write-Output ("HEALTH:" + $health)
}

function Invoke-Restart {
  Invoke-Stop
  Invoke-Start
}

function Invoke-Uninstall {
  Assert-Administrator
  Invoke-Stop
  $task = Get-ManagedTask
  if ($null -ne $task) {
    Unregister-ScheduledTask -TaskName $TaskName -TaskPath $TaskPath -Confirm:$false
    Write-Output ("Uninstalled managed task {0}{1}." -f $TaskPath, $TaskName)
  } else {
    Write-Output ("Managed task {0}{1} was not installed." -f $TaskPath, $TaskName)
  }
}

function Invoke-Status {
  $task = Get-ManagedTask
  if ($null -eq $task) {
    Write-Output ("Task {0}{1}: not installed" -f $TaskPath, $TaskName)
  } else {
    $info = Get-ScheduledTaskInfo -TaskName $TaskName -TaskPath $TaskPath
    Write-Output ("Task {0}{1}: state={2} lastResult={3} lastRun={4}" -f $TaskPath, $TaskName, $task.State, $info.LastTaskResult, $info.LastRunTime)
  }
  $wrappers = @(Get-ManagedWrapperProcesses)
  if ($wrappers.Count -eq 0) {
    Write-Output 'Supervisor wrapper: not running'
  } else {
    foreach ($proc in $wrappers) {
      Write-Output ("Supervisor wrapper: pid={0} started={1}" -f $proc.ProcessId, $proc.CreationDate)
    }
  }
  $procs = @(Get-ManagedSupervisorProcesses)
  if ($procs.Count -eq 0) {
    Write-Output 'Supervisor process: not running'
  } else {
    foreach ($proc in $procs) {
      Write-Output ("Supervisor process: pid={0} started={1}" -f $proc.ProcessId, $proc.CreationDate)
    }
  }
  $health = Get-Health
  if ($null -eq $health) {
    Write-Output ("Health http://127.0.0.1:{0}/health: unavailable" -f $Port)
  } else {
    Write-Output ("HEALTH:" + $health)
  }
}

switch ($Action) {
  'install'   { Invoke-Install }
  'uninstall' { Invoke-Uninstall }
  'start'     { Invoke-Start }
  'stop'      { Invoke-Stop }
  'restart'   { Invoke-Restart }
  'status'    { Invoke-Status }
  'run'       { Invoke-Run }
}
