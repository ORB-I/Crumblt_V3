$ErrorActionPreference = 'Stop'
$root = (Get-Location).Path
$cfg = Get-Content (Join-Path $root 'supabase.json') -Raw | ConvertFrom-Json
$urlField = [string]$cfg.url
$keyField = if ($cfg.anon_key) { [string]$cfg.anon_key } elseif ($cfg.anonKey) { [string]$cfg.anonKey } else { '' }
if ([string]::IsNullOrWhiteSpace($urlField) -or [string]::IsNullOrWhiteSpace($keyField)) { throw 'supabase.json missing url/anon_key' }
if ($urlField -notmatch '^https?://[^/\s]+') { throw 'supabase.json url must be an http(s) URL' }
# Bare project origin only (client appends /auth/v1, /rest/v1)
foreach ($suffix in @('/rest/v1','/auth/v1')) {
  if ($urlField.EndsWith($suffix)) { $urlField = $urlField.Substring(0, $urlField.Length - $suffix.Length) }
}
$urlField = $urlField.TrimEnd('/')
$localPath = Join-Path $root 'supervisor.local.json'
if (-not (Test-Path -LiteralPath $localPath)) {
  throw 'missing supervisor.local.json (create owner_allowlist and admin_secret; see supervisor.local.example.json)'
}
$local = Get-Content -LiteralPath $localPath -Raw | ConvertFrom-Json
$allowItems = @($local.owner_allowlist) | ForEach-Object { ([string]$_).Trim() } | Where-Object { $_ }
$adminSecret = ([string]$local.admin_secret).Trim()
$receiptSecret = ([string]$local.publish_receipt_secret).Trim()
if ($allowItems.Count -eq 0) { throw 'supervisor.local.json has no owner_allowlist entries' }
if ([string]::IsNullOrWhiteSpace($adminSecret)) { throw 'supervisor.local.json has no admin_secret' }
if ($receiptSecret -and $receiptSecret -notmatch '^[0-9a-f]{64}$') { throw 'supervisor.local.json publish_receipt_secret must be 64 lowercase hex characters' }
# Secrets travel in the child environment only, never in argv or echoed output.
$env:CRUMBLT_OWNER_ALLOWLIST = ($allowItems -join ',')
$env:CRUMBLT_ADMIN_API_SECRET = $adminSecret
if ($receiptSecret) { $env:CRUMBLT_PUBLISH_RECEIPT_SECRET = $receiptSecret } else { Remove-Item Env:CRUMBLT_PUBLISH_RECEIPT_SECRET -ErrorAction SilentlyContinue }
$exe = Join-Path $root 'build\src\supervisor\crumblt-supervisor.exe'
$args = @('--port','8080','--bind','127.0.0.1','--rooms-dir',(Join-Path $root 'build\src\supervisor\rooms'),'--supabase-url',$urlField,'--supabase-anon-key',$keyField)
$receiptNote = if ($receiptSecret) { 'yes' } else { 'no' }
echo "Starting supervisor on 127.0.0.1:8080 (owner allowlist configured: yes; admin secret configured: yes; supabase configured: yes; publish receipts configured: $receiptNote)"
$p = Start-Process -FilePath $exe -ArgumentList $args -WorkingDirectory $root -PassThru -WindowStyle Hidden
echo "PID:$($p.Id)"
Start-Sleep -Seconds 3
$health = curl.exe -s http://127.0.0.1:8080/health
echo "HEALTH:$health"
curl.exe -s -o NUL -w "auth-account-probe:%{http_code}`n" -X POST -H "Content-Type: application/json" -d "{}" http://127.0.0.1:8080/api/v1/auth/account
echo "(401 above = endpoint live, rejecting empty token as expected; 501 would mean flags/config missing)"
