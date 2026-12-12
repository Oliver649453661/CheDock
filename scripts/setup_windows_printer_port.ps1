<#
.SYNOPSIS
  Check CheDock, create a separate RAW queue, or explicitly rebind one queue.
.EXAMPLE
  .\scripts\setup_windows_printer_port.ps1 -CheckOnly
.EXAMPLE
  .\scripts\setup_windows_printer_port.ps1 -PrinterName "NPIA9DF0F (HP LaserJet Pro MFP M226dw)" -NewQueueName "CheDock - HP M226dw"
#>
param(
    [string]$BridgeIp = '172.31.247.1',
    [ValidateRange(1,65535)][int]$BridgePort = 9100,
    [string]$PortName = 'ESP32_USB_NCM_9100',
    [string]$PrinterName = '',
    [string]$NewQueueName = '',
    [switch]$CheckOnly
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'bridge_http.ps1')

function Confirm-BridgePort($Port) {
    if ($Port.PrinterHostAddress -ne $BridgeIp -or $Port.PortNumber -ne $BridgePort -or
        [string]$Port.Protocol -notin @('RAW','1') -or $Port.SNMPEnabled) {
        throw "Port '$PortName' already exists with incompatible settings. It will not be changed."
    }
}

$st = Get-CheDockStatus $BridgeIp
if (!$st.usb_up -or $st.usb_ip -ne $BridgeIp) { throw 'Not connected to the expected CheDock USB adapter.' }
Write-Host "CheDock $($st.firmware) on $BridgeIp, printer $($st.printer_ip):$($st.printer_port) ($($st.printer_method)), online=$($st.printer_online)"
$printers = @(Get-Printer)
$explicitSource = [bool]$PrinterName
if (!$PrinterName) {
    $matchesFound = @($printers | Where-Object { $_.Name -match 'NPIA9DF0F|M226|M225' -and $_.PortName -ne $PortName })
    if ($matchesFound.Count -eq 1) { $PrinterName = $matchesFound[0].Name }
}
$source = $printers | Where-Object Name -eq $PrinterName
if (!$source) { throw 'Specify exactly one installed source queue with -PrinterName.' }
Write-Host "Source: $($source.Name) / $($source.DriverName) / $($source.PortName)"
$existing = Get-PrinterPort -Name $PortName -ErrorAction SilentlyContinue
if ($existing) { Confirm-BridgePort $existing }
Write-Host "RAW port $PortName -> $($BridgeIp):$BridgePort, present=$([bool]$existing)"
$dest = $printers | Where-Object Name -eq $NewQueueName
if ($NewQueueName) {
    if ($NewQueueName -eq $PrinterName) { throw 'Choose a distinct name for the new queue.' }
    if ($dest -and ($dest.DriverName -ne $source.DriverName -or $dest.PortName -ne $PortName)) {
        throw 'An unrelated queue already uses that name. No changes made.'
    }
    Write-Host "Separate queue: $NewQueueName, present=$([bool]$dest)"
}
if ($CheckOnly) { return }
if (!$NewQueueName -and !$explicitSource) { throw 'Use -NewQueueName to create a queue, or specify -PrinterName explicitly to rebind one.' }
Assert-CheDockIdle $st
if (!$st.printer_found -or !$st.printer_online -or $st.printer_method -eq 'override') {
    throw 'CheDock must point to an online printer, not a temporary test sink.'
}
if (!$NewQueueName -and $source.JobCount -gt 0) { throw 'The source queue is busy.' }
$defaultBefore = Get-CimInstance Win32_Printer -Filter 'Default = TRUE'
if (!$existing) {
    Add-PrinterPort -Name $PortName -PrinterHostAddress $BridgeIp -PortNumber $BridgePort
    Confirm-BridgePort (Get-PrinterPort -Name $PortName)
}
if ($NewQueueName) {
    if (!$dest) {
        Add-Printer -Name $NewQueueName -PortName $PortName -DriverName $source.DriverName -PrintProcessor $source.PrintProcessor -Datatype RAW
    }
    $created = Get-Printer -Name $NewQueueName
    if ($created.DriverName -ne $source.DriverName -or $created.PortName -ne $PortName -or $created.Shared) {
        throw 'New printer queue settings failed verification.'
    }
    if ((Get-Printer -Name $PrinterName).PortName -ne $source.PortName) { throw 'Source queue changed during setup.' }
    Restore-CheDockDefaultPrinter $defaultBefore $NewQueueName
    Write-Host "Verified separate queue: $NewQueueName. Source and default preserved."
} else {
    Set-Printer -Name $PrinterName -PortName $PortName
    if ((Get-Printer -Name $PrinterName).PortName -ne $PortName) { throw 'Port change failed verification.' }
    Write-Host "Switched $PrinterName to $PortName."
}
