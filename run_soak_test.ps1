# run_soak_test.ps1 v2
# Phase 1: 24-Hour Soak Test Script for Crumblt Engine & Server
# Fixes: error resilience, CPU sampling, server liveness check, child process cleanup

param (
    [int]$TotalIterations = 288,
    [int]$CycleDurationSeconds = 300,
    [int]$ClientActiveSeconds = 10,
    [int]$ClientCount = 8,               # bumped to 8 per spec
    [string]$LogPath = "soak_test.log",
    [string]$ServerBinary = ".\build\src\server\crumblt-server.exe",
    [string]$ClientBinary = "",           # auto-detects build\src\client then build\qt\src\client
    [string]$RoomPath = "",               # optional scripted room (active scripts/GUI avatar soak)
    [string]$ManifestPath = "",           # optional capability manifest for that room
    [double]$MaxCpuPercent = 95.0,        # fail if sampled server CPU exceeds this (% of one core)
    [int]$MaxHandleGrowth = 500,          # fail if server handle count grows more than this from the first sample
    [double]$MaxMemoryDeltaPercent = 10.0,# fail if RSS delta exceeds this percentage
    [int]$ClientStartupGraceSeconds = 2   # time clients must stay alive after launch
)

$ErrorActionPreference = "Continue"   # don't die on transient errors

if ($MaxCpuPercent -le 0 -or $MaxHandleGrowth -lt 0 -or $MaxMemoryDeltaPercent -le 0) {
    Write-Error "invalid threshold parameters (MaxCpuPercent/MaxHandleGrowth/MaxMemoryDeltaPercent)"; exit 1
}
if ([string]::IsNullOrWhiteSpace($ClientBinary)) {
    foreach ($cand in @(".\build\src\client\crumblt-client.exe", ".\build\qt\src\client\crumblt-client.exe")) {
        if (Test-Path -LiteralPath $cand) { $ClientBinary = $cand; break }
    }
}
if (-not (Test-Path -LiteralPath $ServerBinary)) { Write-Error "Server binary not found at $ServerBinary"; exit 1 }
if ([string]::IsNullOrWhiteSpace($ClientBinary) -or -not (Test-Path -LiteralPath $ClientBinary)) {
    Write-Error "Client binary not found (looked in build\src\client and build\qt\src\client; pass -ClientBinary)"
    exit 1
}

$startTime = Get-Date
$header = "========================================================================`n" +
          " CRUMBLT 24-HOUR SOAK TEST RUNNER v2`n" +
          " Start Time: $($startTime.ToString("yyyy-MM-dd HH:mm:ss"))`n" +
          " Target Iterations: $TotalIterations`n" +
          " Cycle Duration: $CycleDurationSeconds s`n" +
          " Client Active Duration: $ClientActiveSeconds s`n" +
          " Client Count per Cycle: $ClientCount (Headless)`n" +
          " Room Path: $(if ($RoomPath) { $RoomPath } else { '(default sample room)' })`n" +
          " Manifest: $(if ($ManifestPath) { $ManifestPath } else { '(default manifest lookup)' })`n" +
          "========================================================================"

Write-Host $header
Set-Content -Path $LogPath -Value $header

Write-Host "[SoakTest] Launching crumblt-server in background..."
# Optional scripted room: scripts, room GUI and avatar animation stay active
# for the whole soak when a fixture room + manifest are supplied.
$serverArgs = "--skip-spike-a"
if ($RoomPath) { $serverArgs += " --room `"$RoomPath`"" }
if ($ManifestPath) { $serverArgs += " --manifest `"$ManifestPath`"" }
$serverProc = Start-Process -FilePath $ServerBinary -ArgumentList $serverArgs -PassThru -NoNewWindow `
    -RedirectStandardOutput "$env:TEMP\crumblt_server_soak.log" `
    -RedirectStandardError  "$env:TEMP\crumblt_server_err.log"
Start-Sleep -Seconds 2

if ($serverProc.HasExited) { Write-Error "[SoakTest] crumblt-server failed to start!"; exit 1 }
Write-Host "[SoakTest] crumblt-server running (PID: $($serverProc.Id))."

$initialRss = 0
$peakRss    = 0
$samples    = @()
$rssBytes   = 0
$lastCpu    = $serverProc.TotalProcessorTime
$initialHandles = 0
$maxHandles = 0
$peakCpuPct = 0.0
$cpuViolations = 0
$handleViolations = 0
$failedIters = 0
$fatalError = $null
$exitCode = 1

try {
    for ($iter = 1; $iter -le $TotalIterations; $iter++) {
        $cycleStart = Get-Date

        # Liveness check — bail if server died
        $serverProc.Refresh()
        if ($serverProc.HasExited) {
            $msg = "[FATAL] Server exited at iteration $iter (exit code $($serverProc.ExitCode)). Aborting."
            $fatalError = $msg
            $failedIters++
            Write-Host $msg
            Add-Content -Path $LogPath -Value $msg
            break
        }

        Write-Host "`n--- Iteration $iter of $TotalIterations [$($cycleStart.ToString("HH:mm:ss"))] ---"

        $clients = @()
        $iterFailed = $false
        try {
            for ($c = 1; $c -le $ClientCount; $c++) {
                $clientName = "SoakAvatar_$c"
                $chatMsg = "Soak test from $clientName (Iter $iter)"
                $cargs = "--headless --name $clientName --chat `"$chatMsg`""
                $proc = Start-Process -FilePath $ClientBinary -ArgumentList $cargs -PassThru -NoNewWindow `
                    -RedirectStandardOutput "$env:TEMP\crumblt_client_$c.log" `
                    -RedirectStandardError  "$env:TEMP\crumblt_client_err_$c.log"
                $clients += $proc
            }

            Write-Host "[SoakTest] $ClientCount clients starting; checking startup for $ClientStartupGraceSeconds s..."
            Start-Sleep -Seconds $ClientStartupGraceSeconds
            foreach ($cl in $clients) {
                try {
                    $cl.Refresh()
                    if ($cl.HasExited) {
                        $iterFailed = $true
                        $msg = "[WARN] Iter $iter client PID $($cl.Id) exited during startup with code $($cl.ExitCode)."
                        Write-Host $msg
                        Add-Content -Path $LogPath -Value $msg
                    }
                } catch {}
            }
            $remainingActive = $ClientActiveSeconds - $ClientStartupGraceSeconds
            if ($remainingActive -gt 0) { Start-Sleep -Seconds $remainingActive }
        } catch {
            $iterFailed = $true
            $msg = "[WARN] Iter $iter client spawn failed: $_"
            Write-Host $msg
            Add-Content -Path $LogPath -Value $msg
        }

        # A client that crashed or exited nonzero before cleanup fails the iteration.
        foreach ($cl in $clients) {
            try {
                $cl.Refresh()
                if ($cl.HasExited) {
                    $iterFailed = $true
                    $msg = "[WARN] Iter $iter client PID $($cl.Id) exited early with code $($cl.ExitCode)."
                    Write-Host $msg
                    Add-Content -Path $LogPath -Value $msg
                }
            } catch {}
        }
        if ($iterFailed) { $failedIters++ }

        # Kill clients (including children)
        foreach ($cl in $clients) {
            try {
                $cl.Refresh()
                if (-not $cl.HasExited) {
                    & taskkill /PID $cl.Id /T /F 2>$null | Out-Null
                }
            } catch {}
        }
        Start-Sleep -Seconds 1

        # Sample server
        $serverProc.Refresh()
        if ($serverProc.HasExited) {
            $msg = "[FATAL] Server exited during iteration $iter cleanup (exit code $($serverProc.ExitCode)). Aborting."
            $fatalError = $msg
            $failedIters++
            Write-Host $msg
            Add-Content -Path $LogPath -Value $msg
            break
        }

        $rssBytes  = $serverProc.WorkingSet64
        $rssMB     = [math]::Round($rssBytes / 1MB, 2)
        $rssKB     = [math]::Round($rssBytes / 1KB, 2)
        $handles   = $serverProc.HandleCount
        $threads   = $serverProc.Threads.Count

        # CPU % of one core across this iteration
        $nowCpu = $serverProc.TotalProcessorTime
        $cpuDelta = ($nowCpu - $lastCpu).TotalMilliseconds
        $wallDelta = ((Get-Date) - $cycleStart).TotalMilliseconds
        $cpuPct = if ($wallDelta -gt 0) { [math]::Round(($cpuDelta / $wallDelta) * 100.0, 2) } else { 0 }
        $lastCpu = $nowCpu

        if ($initialHandles -eq 0) { $initialHandles = $handles }
        if ($handles -gt $maxHandles) { $maxHandles = $handles }
        if ($cpuPct -gt $peakCpuPct) { $peakCpuPct = $cpuPct }
        if ($cpuPct -gt $MaxCpuPercent) {
            $cpuViolations++
            $msg = "[WARN] Iter $iter server CPU $cpuPct% exceeded threshold $MaxCpuPercent%."
            Write-Host $msg
            Add-Content -Path $LogPath -Value $msg
        }
        $handleGrowth = $handles - $initialHandles
        if ($handleGrowth -gt $MaxHandleGrowth) {
            $handleViolations++
            $msg = "[WARN] Iter $iter server handle growth $handleGrowth exceeded threshold $MaxHandleGrowth (initial $initialHandles, now $handles)."
            Write-Host $msg
            Add-Content -Path $LogPath -Value $msg
        }

        if ($initialRss -eq 0) { $initialRss = $rssBytes }
        if ($rssBytes -gt $peakRss) { $peakRss = $rssBytes }
        $samples += $rssBytes

        $deltaBytes = $rssBytes - $initialRss
        $deltaPct   = [math]::Round(($deltaBytes / [math]::Max($initialRss,1)) * 100.0, 2)
        $deltaStr   = if ($deltaPct -ge 0) { "+$deltaPct%" } else { "$deltaPct%" }

        $timestamp = (Get-Date).ToString("yyyy-MM-dd HH:mm:ss")
        $logLine = "[$timestamp] Iter $iter/$TotalIterations | PID $($serverProc.Id) | RSS $rssMB MB ($rssKB KB) | Delta $deltaStr | CPU $cpuPct% | Handles $handles | Threads $threads"
        Write-Host $logLine
        Add-Content -Path $LogPath -Value $logLine

        $elapsedSeconds = [int]((Get-Date) - $cycleStart).TotalSeconds
        $remainingSleep = $CycleDurationSeconds - $elapsedSeconds
        if ($remainingSleep -gt 0 -and $iter -lt $TotalIterations) {
            Write-Host "[SoakTest] Sleeping $remainingSleep s until next cycle..."
            Start-Sleep -Seconds $remainingSleep
        }
    }

    $summaryTime = Get-Date
    $initialMB = [math]::Round($initialRss / 1MB, 2)
    $finalMB   = [math]::Round($rssBytes / 1MB, 2)
    $peakMB    = [math]::Round($peakRss / 1MB, 2)
    $totalDeltaPct = if ($initialRss -gt 0) { [math]::Round((($rssBytes - $initialRss) / $initialRss) * 100.0, 2) } else { 0 }
    $memoryPass = ($samples.Count -gt 0) -and ($initialRss -gt 0) -and ([math]::Abs($totalDeltaPct) -le $MaxMemoryDeltaPercent)
    $iterationsPass = ($samples.Count -eq $TotalIterations) -and ($failedIters -eq 0) -and (-not $fatalError)
    $cpuPass = ($samples.Count -gt 0) -and ($cpuViolations -eq 0)
    $handlePass = ($samples.Count -gt 0) -and ($handleViolations -eq 0)
    $allPass = $memoryPass -and $iterationsPass -and $cpuPass -and $handlePass
    $passStr = if ($memoryPass) { "STABLE (PASS)" } else { "EXCEEDED LIMIT (FAIL)" }
    $cpuStr = if ($cpuPass) { "STABLE (PASS)" } else { "EXCEEDED LIMIT (FAIL)" }
    $handleStr = if ($handlePass) { "STABLE (PASS)" } else { "EXCEEDED LIMIT (FAIL)" }
    $resultStr = if ($allPass) { "PASSED" } else { "FAILED" }
    $exitCode = if ($allPass) { 0 } else { 1 }
    $fatalStr = if ($fatalError) { $fatalError } else { '(none)' }
    $maxHandleGrowthSeen = [math]::Max(0, $maxHandles - $initialHandles)

    $summary = "`n========================================================================`n" +
               " SOAK TEST RESULT: $resultStr`n" +
               " Completion Time: $($summaryTime.ToString("yyyy-MM-dd HH:mm:ss"))`n" +
               " Total Iterations Executed: $($samples.Count) / $TotalIterations`n" +
               " Failed Iterations: $failedIters`n" +
               " Fatal Error: $fatalStr`n" +
               " Client Count: $ClientCount`n" +
               " Initial RSS: $initialMB MB`n" +
               " Final RSS:   $finalMB MB`n" +
               " Peak RSS:    $peakMB MB`n" +
               " Total Delta: $totalDeltaPct% (Target: <= $MaxMemoryDeltaPercent%)`n" +
               " Memory Status: $passStr`n" +
               " Peak CPU: $peakCpuPct% (Target: <= $MaxCpuPercent%)`n" +
               " CPU Violations: $cpuViolations | CPU Status: $cpuStr`n" +
               " Handles: initial $initialHandles, peak $maxHandles, max growth $maxHandleGrowthSeen (Target: <= $MaxHandleGrowth)`n" +
               " Handle Violations: $handleViolations | Handle Status: $handleStr`n" +
               " Overall Result: $resultStr`n" +
               "========================================================================"

    Write-Host $summary
    Add-Content -Path $LogPath -Value $summary

} finally {
    Write-Host "`n[SoakTest] Cleaning up processes..."
    if ($serverProc -and -not $serverProc.HasExited) {
        & taskkill /PID $serverProc.Id /T /F 2>$null | Out-Null
        Write-Host "[SoakTest] crumblt-server stopped."
    }
}
exit $exitCode