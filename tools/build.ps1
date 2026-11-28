# Test + build the color organ firmware. Run from anywhere:
#     pwsh tools\build.ps1            # host tests, then compile
#     pwsh tools\build.ps1 -SkipTests # compile only
#
# Output: build\v2\color_organ.ino.bin  (upload this one at http://<device>/update)
# The script fails if the image would not fit the OTA partition already on the
# device (the partition table cannot be changed over the air).
param([switch]$SkipTests)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$fqbn = 'esp32:esp32:esp32c3'            # ESP32C3 Dev Module, default 4MB partition scheme
$otaPartitionBytes = 1310720             # app0/app1 size in the "default" scheme
$minHeadroomBytes = 32768

if (-not $SkipTests) {
    Write-Host '== host tests (WSL, g++ with ASan/UBSan) ==' -ForegroundColor Cyan
    # C:\a\b -> /mnt/c/a/b
    $wslRoot = '/mnt/' + $root.Substring(0, 1).ToLower() + ($root.Substring(2) -replace '\\', '/')
    # Output goes through a file: the sanitized test binary hangs when its
    # stdout is a Windows pipe.
    wsl -e sh -c "cd '$wslRoot' && sh tests/run_host_tests.sh > /tmp/color_organ_tests.log 2>&1; rc=`$?; cat /tmp/color_organ_tests.log; exit `$rc"
    if ($LASTEXITCODE -ne 0) { throw 'Host tests failed - not building.' }
}

$cli = (Get-Command arduino-cli -ErrorAction SilentlyContinue).Source
if (-not $cli) { $cli = "$env:LOCALAPPDATA\Programs\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe" }
if (-not (Test-Path $cli)) { throw 'arduino-cli not found (install the Arduino IDE 2.x or arduino-cli).' }

Write-Host '== firmware build ==' -ForegroundColor Cyan
$out = Join-Path $root 'build\v2'
New-Item -ItemType Directory -Force $out | Out-Null
$log = & $cli compile --fqbn $fqbn --warnings all --build-path $out $root 2>&1
if ($LASTEXITCODE -ne 0) { $log | Select-Object -Last 40; throw 'Compile failed.' }

# Warnings in our own files are treated as errors; library/core noise is ignored.
$ours = $log | Where-Object { "$_" -match 'warning:' -and "$_" -match [regex]::Escape($root) }
if ($ours) { $ours; throw 'Compiler warnings in sketch files - fix them.' }

$bin = Join-Path $out 'color_organ.ino.bin'
$size = (Get-Item $bin).Length
$free = $otaPartitionBytes - $size
"{0}  {1:N0} bytes  ({2:P0} of OTA partition, {3:N0} bytes free)" -f $bin, $size, ($size / $otaPartitionBytes), $free
if ($free -lt $minHeadroomBytes) { throw "Only $free bytes of OTA headroom left - trim the firmware before shipping." }
Write-Host 'OK' -ForegroundColor Green
