<#
  Windows, CheDock native USB CDC + NCM. Back up the actual app0 before
  writing only that partition. The backup contains private credentials.
#>
param(
    [string]$Port = 'COM6',
    [string]$EspTool = '',
    [string]$Image = '',
    [string]$BridgeIp = '172.31.247.1',
    [switch]$CheckOnly
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'bridge_http.ps1')
if (!$Image) { $Image = Join-Path $root '.build\CheDock.ino.bin' }
$Image = (Resolve-Path -LiteralPath $Image).Path
$table = Join-Path $root '.build\CheDock.ino.partitions.bin'
# The checked-in table also permits rollback after local build outputs are removed.
if (!(Test-Path -LiteralPath $table -PathType Leaf)) { $table = Join-Path $root 'prebuilt\partitions.bin' }
$assets = Join-Path $root 'generated\pet-assets.bin'
if (!$EspTool) {
    $cli = Get-Command esptool.exe -ErrorAction SilentlyContinue
    if ($cli) { $EspTool = $cli.Source }
    else {
        $EspTool = Get-Item -Path 'D:\Arduino15\packages\esp32\tools\esptool_py\*\esptool.exe',
            "$env:LOCALAPPDATA\Arduino15\packages\esp32\tools\esptool_py\*\esptool.exe" -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1 -ExpandProperty FullName
    }
}
if (!$EspTool -or !(Test-Path -LiteralPath $EspTool -PathType Leaf)) { throw 'Pass -EspTool with the path to esptool.exe.' }
$helpText = (& $EspTool --help | Out-String)
if ($LASTEXITCODE -ne 0) { throw 'Cannot run esptool' }
$modern = $helpText -match 'read-flash'
$noReset = if ($modern) { 'no-reset' } else { 'no_reset' }
$keepStub = if ($modern) { 'no-reset-stub' } else { 'no_reset_stub' }
$reset = if ($modern) { 'hard-reset' } else { 'hard_reset' }
$verify = if ($modern) { 'verify-flash' } else { 'verify_flash' }
$read = if ($modern) { 'read-flash' } else { 'read_flash' }
$write = if ($modern) { 'write-flash' } else { 'write_flash' }

function Test-CheDockImage([string]$Path) {
    $bytes = [IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -gt 0x180000 -or $bytes.Length -lt 512 -or $bytes[0] -ne 0xE9 -or
        $bytes[1] -lt 1 -or $bytes[1] -gt 16 -or [BitConverter]::ToUInt16($bytes, 12) -ne 9 -or
        $bytes[23] -ne 1 -or [BitConverter]::ToUInt32($bytes, 32) -ne 0xABCD5432L) {
        throw 'Expected a hashed ESP32-S3 app image fitting app0.'
    }
    $offset = 24
    for ($i = 0; $i -lt $bytes[1]; $i++) {
        $offset += 8 + [BitConverter]::ToUInt32($bytes, ($offset + 4))
        if ($offset -ge $bytes.Length) { throw 'Truncated ESP32 segment' }
    }
    $hashAt = ($offset + 16) -band (-16)
    if ($hashAt + 32 -gt $bytes.Length) { throw 'Missing ESP32 app digest' }
    $sha = [Security.Cryptography.SHA256]::Create()
    try { $hash = $sha.ComputeHash($bytes, 0, $hashAt) } finally { $sha.Dispose() }
    for ($i=0; $i -lt 32; $i++) {
        if ($hash[$i] -ne $bytes[$hashAt + $i]) { throw 'App validation hash mismatch' }
    }
    Write-Host ("Verified ESP32-S3 application digest ({0} bytes)." -f ($hashAt + 32))
}

function Get-CheDockLocation($Device) {
    $loc = Get-PnpDeviceProperty -InstanceId $Device.PNPDeviceID -KeyName 'DEVPKEY_Device_LocationPaths'
    if (!$loc.Data) { throw 'Could not verify USB location' }
    return ($loc.Data[0] -replace '#USBMI\(\d+\)$','')
}

function Invoke-CheDockFlashTool([string]$After, [string[]]$Arguments) {
    & $EspTool --chip esp32s3 --port $romPort --baud 460800 --before $noReset --after $After @Arguments |
        Where-Object { $_ -and $_.Trim() -and $_ -notmatch 'MAC:|[0-9]+(\.[0-9]+)?\s*%' }
    if ($LASTEXITCODE -ne 0) { throw "esptool $($Arguments[0]) failed ($LASTEXITCODE) on $romPort." }
}

Test-CheDockImage $Image
$pt = [IO.File]::ReadAllBytes($table)
if ($pt.Length -ne 3072 -or $pt[66] -ne 0 -or $pt[67] -ne 0x10 -or
    [BitConverter]::ToUInt32($pt,68) -ne 0x10000 -or [BitConverter]::ToUInt32($pt,72) -ne 0x180000 -or
    [BitConverter]::ToUInt32($pt,100) -ne 0x190000 -or [BitConverter]::ToUInt32($pt,104) -ne 0xE60000) {
    throw 'Unexpected CheDock partition layout. Aborting before reset.'
}
$assetRecord = Get-Content -LiteralPath (Join-Path $root 'generated\asset-report.json') -Raw -Encoding UTF8 | ConvertFrom-Json
if ((Get-FileHash -LiteralPath $assets -Algorithm SHA256).Hash -ne $assetRecord.pack_sha256) {
    throw 'Local asset pack does not match asset-report.json'
}
$serial = @(Get-CimInstance Win32_SerialPort | Where-Object { $_.PNPDeviceID -match 'VID_303A&PID_4006&MI_00' })
if ($serial.Count -ne 1 -or $serial[0].DeviceID -ne $Port) { throw "Expected a single CheDock CDC device on $Port" }
$location = Get-CheDockLocation $serial[0]
$adapter = @(Get-CimInstance Win32_NetworkAdapter | Where-Object { $_.PNPDeviceID -match 'VID_303A&PID_4006&MI_02' })
if ($adapter.Count -ne 1 -or (Get-CheDockLocation $adapter[0]) -ne $location -or
    !(Get-NetIPAddress -InterfaceIndex $adapter[0].InterfaceIndex -AddressFamily IPv4 | Where-Object { $_.IPAddress -like '172.31.247.*' })) {
    throw 'CheDock CDC and NCM are not on the same USB port'
}
$st = Get-CheDockStatus $BridgeIp
Assert-CheDockIdle $st
if ($st.usb_ip -ne '172.31.247.1' -or $st.usb_ip -ne $BridgeIp -or $st.printer_method -eq 'override') {
    throw 'Unexpected bridge or an active temporary override. Aborting before reset.'
}
$ports = @(Get-PrinterPort | Where-Object PrinterHostAddress -eq $BridgeIp | Select-Object -ExpandProperty Name)
if (Get-Printer | Where-Object { $_.PortName -in $ports -and $_.JobCount -gt 0 }) {
    throw 'Windows still has pending CheDock print jobs.'
}
if ($CheckOnly) {
    Write-Host "Preflight passed on $Port. No reset or write."
    return
}
$backupDir = Join-Path $root ('.build-backups\' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
$null = New-Item -ItemType Directory -Path $backupDir
$backup = Join-Path $backupDir 'app0.bin'
Write-Host "Restarting idle CheDock on $Port in download mode..."
$reply = Invoke-CheDockHttp $BridgeIp '/api/reboot?mode=bootloader' POST | ConvertFrom-Json
if (!$reply.ok -or $reply.mode -ne 'bootloader') { throw 'Bootloader request rejected' }
$romPort = ''
$timer = [Diagnostics.Stopwatch]::StartNew()
while (!$romPort -and $timer.Elapsed.TotalSeconds -lt 20) {
    Start-Sleep -Milliseconds 400
    foreach ($p in (Get-CimInstance Win32_SerialPort | Where-Object { $_.PNPDeviceID -match 'VID_303A&PID_(0002|1001)' })) {
        if ((Get-CheDockLocation $p) -eq $location) { $romPort = $p.DeviceID; break }
    }
}
if (!$romPort) { throw 'Matching USB bootloader not found. Nothing written. Reset the board and check its COM port.' }
Write-Host "Matched ROM on $romPort. Checking the partition table and asset pack."
$writeStarted = $false
try {
    Invoke-CheDockFlashTool $keepStub @($verify,'0x8000',$table,'0x190000',$assets)
    $readArgs = @($read)
    if ($modern) { $readArgs += '--no-progress' }
    $readArgs += @('0x10000','0x180000',$backup)
    for ($attempt=1; $attempt -le 3; $attempt++) {
        try {
            Invoke-CheDockFlashTool $keepStub $readArgs
            break
        } catch {
            if ($attempt -eq 3) { throw }
            Write-Warning "App read interrupted. Retrying the read only ($attempt/2)."
            Start-Sleep -Milliseconds 700
        }
    }
    if ((Get-Item -LiteralPath $backup).Length -ne 0x180000) { throw 'Incomplete backup' }
    Test-CheDockImage $backup
    Invoke-CheDockFlashTool $keepStub @($verify,'0x10000',$backup)
    Write-Host "Backup verified. Keep private: $backup"
    $writeStarted = $true
    Invoke-CheDockFlashTool $keepStub @($write,'0x10000',$Image)
    Invoke-CheDockFlashTool $reset @($verify,'0x10000',$Image,'0x8000',$table,'0x190000',$assets)
} catch {
    if ($writeStarted) {
        Write-Warning 'App update failed. Restoring the verified original app0.'
        Invoke-CheDockFlashTool $reset @($write,'0x10000',$backup)
    } else {
        Write-Warning 'Preflight failed. No flash write was attempted.'
        Invoke-CheDockFlashTool $reset @($verify,'0x8000',$table)
    }
    throw
}
$timer.Restart()
do {
    Start-Sleep -Milliseconds 600
    try { $st = Get-CheDockStatus $BridgeIp } catch { continue }
    if ($st.usb_up -and $st.usb_ip -eq $BridgeIp -and $st.uptime_s -lt 60) {
        Write-Host "CheDock back online. Firmware $($st.firmware)."
        return
    }
} while ($timer.Elapsed.TotalSeconds -lt 45)
throw "Flash verified, but USB status did not return in time. Backup: $backup"
