<#
.SYNOPSIS
  Build tools/latency/flash-test (Sunshine01 input-to-photon test program) with MSYS2 UCRT64.

.DESCRIPTION
  Uses the same MSYS2 g++ that builds Sunshine01 (package mingw-w64-ucrt-x86_64-gcc).
  Links statically, so flash-test.exe runs without MSYS2 DLLs. Every step goes to
  <OutDir>\build.log.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File .\tools\latency\flash-test\build-flash-test.ps1

.EXAMPLE
  .\build-flash-test.ps1 -OutDir "D:\testes\flash-test"
#>
[CmdletBinding()]
param(
  [string]$Msys = "C:\msys64",
  [string]$OutDir = "C:\AI Environment\Sunshine01\flash-test"
)

$ErrorActionPreference = "Stop"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$logFile = Join-Path $OutDir "build.log"

function Write-Step([string]$message, [string]$level = "INFO") {
  $line = "{0} [{1}] {2}" -f (Get-Date -Format "HH:mm:ss.fff"), $level, $message
  $color = switch ($level) { "ERROR" { "Red" } "WARN" { "Yellow" } "OK" { "Green" } default { "Gray" } }
  Write-Host $line -ForegroundColor $color
  Add-Content -Path $logFile -Value $line
}

$source = Join-Path $PSScriptRoot "flash_test.cpp"
$gpp = Join-Path $Msys "ucrt64\bin\g++.exe"
$exe = Join-Path $OutDir "flash-test.exe"

Write-Step "Source: $source"
Write-Step "Compiler: $gpp"
if (-not (Test-Path $source)) { Write-Step "flash_test.cpp not found next to this script." "ERROR"; exit 1 }
if (-not (Test-Path $gpp)) {
  Write-Step "MSYS2 UCRT64 g++ not found. In an MSYS2 UCRT64 terminal run: pacman -S --needed mingw-w64-ucrt-x86_64-gcc" "ERROR"
  exit 1
}

$env:PATH = (Join-Path $Msys "ucrt64\bin") + ";" + $env:PATH
$arguments = @(
  "-std=c++17", "-O2", "-Wall", "-Wextra", "-municode", "-mwindows", "-static",
  "-o", $exe, $source,
  "-ld3d11", "-lxinput1_4", "-lshell32", "-luuid"
)
Write-Step ("g++ " + ($arguments -join " "))
$output = & $gpp @arguments 2>&1
$code = $LASTEXITCODE
foreach ($line in $output) { Write-Step ("  " + $line) }
if ($code -ne 0 -or -not (Test-Path $exe)) {
  Write-Step "Build failed (exit $code). Details above and in $logFile" "ERROR"
  exit 1
}
Write-Step "Built $exe" "OK"
Write-Step "Logs of each run go to $(Join-Path $OutDir 'logs')\flash_<date-time>\" "OK"
Write-Step "Add it to Sunshine (web UI > Applications > Add new): name 'Flash test', command `"$exe`"." "OK"
