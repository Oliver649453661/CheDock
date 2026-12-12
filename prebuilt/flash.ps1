# Flash the prebuilt ESP32-S3 firmware in one command.
#
#   .\flash.ps1 -Port COM4
#
# Writes bootloader, partition table, application and the animation pack in a
# single esptool transaction. Requires Python + esptool:
#   python -m pip install esptool
param(
    [string]$Port = 'COM4',
    [string]$Baud = '921600'
)
$ErrorActionPreference = 'Stop'

$here = $PSScriptRoot
$targets = [ordered]@{
    '0x0'      = Join-Path $here 'bootloader.bin'
    '0x8000'   = Join-Path $here 'partitions.bin'
    '0xe000'   = Join-Path $here 'boot_app0.bin'
    '0x10000'  = Join-Path $here 'firmware.bin'
    '0x190000' = Join-Path (Join-Path $here '..\generated') 'pet-assets.bin'
}

foreach ($entry in $targets.GetEnumerator()) {
    if (!(Test-Path -LiteralPath $entry.Value)) {
        throw "Missing file for offset $($entry.Key): $($entry.Value)"
    }
}

$esptool = Get-Command esptool -ErrorAction SilentlyContinue
if ($esptool) {
    $exe = $esptool.Source
    $prefix = @()
}
else {
    $python = Get-Command python -ErrorAction SilentlyContinue
    if (!$python) {
        throw 'esptool not found. Install Python, then run: python -m pip install esptool'
    }
    $exe = $python.Source
    $prefix = @('-m', 'esptool')
}

# esptool and python write progress to stderr; keep that from terminating the script.
$ErrorActionPreference = 'Continue'

$versionText = (& $exe @prefix version 2>&1 | Out-String)
if ($LASTEXITCODE -ne 0) {
    $ErrorActionPreference = 'Stop'
    throw "esptool is not installed for '$exe'. Install it with: python -m pip install esptool"
}

# esptool 5.x renamed write_flash to write-flash (the old name only warns).
$writeVerb = 'write_flash'
if ($versionText -match 'v(\d+)\.' -and [int]$Matches[1] -ge 5) { $writeVerb = 'write-flash' }

$arguments = @()
$arguments += $prefix
$arguments += @('--chip', 'esp32s3', '--port', $Port, '--baud', $Baud, $writeVerb)
foreach ($entry in $targets.GetEnumerator()) {
    $arguments += $entry.Key
    $arguments += $entry.Value
}

Write-Host "Flashing prebuilt CheDock v1.0.1 to $Port (16MB flash layout, $writeVerb)..." -ForegroundColor Cyan
& $exe @arguments
if ($LASTEXITCODE -ne 0) {
    $ErrorActionPreference = 'Stop'
    throw "esptool failed with exit code $LASTEXITCODE. If connecting fails, retry with -Baud 115200."
}

$ErrorActionPreference = 'Stop'
Write-Host 'Done. The device reboots into CheDock v1.0.1 (Desktop Pet + USB-NCM Print Bridge).' -ForegroundColor Green
Write-Host 'Wi-Fi printer forwarding and DeepSeek balance stay off until you build with your own secrets.h.' -ForegroundColor Yellow
