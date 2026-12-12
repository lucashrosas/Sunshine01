<#
.SYNOPSIS
  Run a development build of Sunshine01 with the same settings, login and paired
  devices as the installed Sunshine, so no new web login or PIN pairing is needed.

.DESCRIPTION
  Sunshine on Windows keeps its state in "<folder of sunshine.exe>\config"
  (sunshine.conf, sunshine_state.json with the web login and paired clients,
  credentials\ with the host certificate, apps.json, sunshine.log).

  This script:
    1. Backs up the installed config folder (once per run) to the backup folder.
    2. Points "<build folder>\config" at the installed config folder with a
       directory junction, so the dev build reads and writes the same files.
    3. Stops the Sunshine service so the ports are free.
    4. Runs the dev sunshine.exe in this window and copies its output to a log.
    5. When you close it (Ctrl+C), starts the Sunshine service again.

  Nothing here changes Sunshine's security: the same login and certificates are
  used, nothing is hard-coded and nothing is turned off.

  Run it from an elevated PowerShell (Run as administrator).

.EXAMPLE
  .\tools\dev\sunshine-dev.ps1 -BuildDir "C:\AI Environment\Sunshine01\build"

.EXAMPLE
  .\tools\dev\sunshine-dev.ps1 -Restore   # remove the junction and leave the build folder clean
#>
[CmdletBinding()]
param(
  [string]$BuildDir = "C:\AI Environment\Sunshine01\build",
  [string]$InstalledConfig = "C:\Program Files\Sunshine\config",
  [string]$ServiceName = "SunshineService",
  [string]$WorkDir = "C:\AI Environment\Sunshine01",
  [switch]$NoServiceRestart,
  [switch]$Restore
)

$ErrorActionPreference = "Stop"
$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$logDir = Join-Path $WorkDir "dev-logs"
New-Item -ItemType Directory -Force -Path $logDir | Out-Null
$logFile = Join-Path $logDir "sunshine-dev_$stamp.log"

function Write-Step([string]$message, [string]$level = "INFO") {
  $line = "{0} [{1}] {2}" -f (Get-Date -Format "HH:mm:ss.fff"), $level, $message
  $color = switch ($level) { "ERROR" { "Red" } "WARN" { "Yellow" } "OK" { "Green" } default { "Gray" } }
  Write-Host $line -ForegroundColor $color
  Add-Content -Path $logFile -Value $line
}

function Fail([string]$message) {
  Write-Step $message "ERROR"
  Write-Step "Log: $logFile" "ERROR"
  exit 1
}

$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
  Fail "Run this script from an elevated PowerShell (right click > Run as administrator)."
}

$devConfig = Join-Path $BuildDir "config"

if ($Restore) {
  $item = Get-Item -LiteralPath $devConfig -Force -ErrorAction SilentlyContinue
  if ($item -and $item.LinkType -eq "Junction") {
    # Removing a junction removes only the link, never the files it points to.
    [System.IO.Directory]::Delete($devConfig)
    Write-Step "Removed the junction $devConfig (the installed config was not touched)." "OK"
  } else {
    Write-Step "No junction at $devConfig, nothing to do."
  }
  exit 0
}

Write-Step "Sunshine01 dev run, log: $logFile"
Write-Step "Build folder: $BuildDir"
Write-Step "Installed config: $InstalledConfig"

$exe = Join-Path $BuildDir "sunshine.exe"
if (-not (Test-Path -LiteralPath $exe)) {
  Fail "sunshine.exe not found in $BuildDir. Build first (see docs/building.md) or pass -BuildDir."
}
if (-not (Test-Path -LiteralPath (Join-Path $InstalledConfig "sunshine_state.json"))) {
  Fail "No sunshine_state.json in $InstalledConfig. Open the installed Sunshine once, set the login and pair the phone, then run this again."
}

# 1. Backup of the installed config (small text files and the certificate).
$backupDir = Join-Path $WorkDir "backups\config_$stamp"
Write-Step "Backing up the installed config to $backupDir"
New-Item -ItemType Directory -Force -Path $backupDir | Out-Null
Get-ChildItem -LiteralPath $InstalledConfig -Force | Where-Object { $_.Name -notin @("latency_logs", "covers") -and $_.Extension -ne ".log" } |
  Copy-Item -Destination $backupDir -Recurse -Force
Write-Step "Backup done." "OK"

# 2. Junction build\config -> installed config.
$existing = Get-Item -LiteralPath $devConfig -Force -ErrorAction SilentlyContinue
if ($existing) {
  if ($existing.LinkType -eq "Junction") {
    $target = @($existing.Target)[0]
    if ($target -and ((Resolve-Path -LiteralPath $target).Path.TrimEnd('\') -ieq (Resolve-Path -LiteralPath $InstalledConfig).Path.TrimEnd('\'))) {
      Write-Step "Junction already in place: $devConfig -> $InstalledConfig"
    } else {
      Fail "$devConfig is a junction to '$target', not to $InstalledConfig. Run with -Restore and try again."
    }
  } else {
    $moved = "$devConfig.before-dev_$stamp"
    Write-Step "$devConfig is a real folder; moving it to $moved so nothing is lost." "WARN"
    Move-Item -LiteralPath $devConfig -Destination $moved
    $existing = $null
  }
}
if (-not $existing) {
  New-Item -ItemType Junction -Path $devConfig -Target $InstalledConfig | Out-Null
  Write-Step "Created junction $devConfig -> $InstalledConfig" "OK"
}

# 3. Stop the service so the dev build can use the ports.
$service = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
$serviceWasRunning = $false
if ($service) {
  if ($service.Status -eq "Running") {
    $serviceWasRunning = $true
    Write-Step "Stopping $ServiceName"
    Stop-Service -Name $ServiceName -Force
    $service.WaitForStatus("Stopped", [TimeSpan]::FromSeconds(20))
  }
  Get-Process -Name sunshine -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path -ne $exe } | ForEach-Object {
    Write-Step "Closing the installed sunshine.exe (pid $($_.Id))" "WARN"
    Stop-Process -Id $_.Id -Force
  }
  Write-Step "$ServiceName is stopped." "OK"
} else {
  Write-Step "Service $ServiceName not found; carrying on." "WARN"
}

# 4. Run the dev build.
$latencyDir = Join-Path $InstalledConfig "latency_logs"
Write-Step "Starting $exe. Web UI: https://localhost:47990 (same login as before)."
Write-Step "Latency logs: $latencyDir"
Write-Step "Press Ctrl+C to stop; the service is started again afterwards."
$exitCode = 0
try {
  Push-Location $BuildDir
  & $exe 2>&1 | Tee-Object -FilePath $logFile -Append
  $exitCode = $LASTEXITCODE
} finally {
  Pop-Location
  Write-Step "Dev sunshine.exe ended (exit code $exitCode)."
  # 5. Give the service back.
  if ($serviceWasRunning -and -not $NoServiceRestart) {
    Write-Step "Starting $ServiceName again"
    Start-Service -Name $ServiceName
    Write-Step "$ServiceName is running." "OK"
  }
  Write-Step "Log saved to $logFile"
}
