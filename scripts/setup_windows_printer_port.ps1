<#
.SYNOPSIS
  Configure a Windows Standard TCP/IP Raw-9100 printer port targeting the ESP32-S3 USB-NCM Print Bridge (172.31.247.1:9100).
  Leaves campus Wi-Fi, system DNS, FlClash, and Tailscale routing completely untouched.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\setup_windows_printer_port.ps1 -CheckOnly
.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\setup_windows_printer_port.ps1 -PrinterName "NPIA9DF0F (HP LaserJet Pro MFP M226dw)"
#>
param(
    [string]$BridgeIp = '172.31.247.1',
    [int]$BridgePort = 9100,
    [string]$PortName = 'ESP32_USB_NCM_9100',
    [string]$PrinterName = '',
    [switch]$CheckOnly
)
$ErrorActionPreference = 'Stop'

Write-Host "=== CheDock USB-NCM Print Bridge Windows Port Helper ==="

# 1. Verify the bridge HTTP status endpoint is reachable over USB-NCM.
try {
    $status = Invoke-RestMethod -Uri "http://$BridgeIp/api/status" -TimeoutSec 3
    Write-Host ("[OK] Bridge online: usb_ip={0} wifi={1} ({2}) printer={3}:{4} ({5}) spool={6} KB" -f `
        $status.usb_ip, $status.wifi_connected, $status.wifi_ssid, `
        $status.printer_ip, $status.printer_port, $status.printer_method, `
        [math]::Round($status.spool_cap / 1024))
} catch {
    Write-Warning "Could not reach http://$BridgeIp/api/status ($($_.Exception.Message)). Ensure ESP32-S3 USB-NCM adapter is Up."
}

# 2. Locate target printer (auto-detect HP M226dw / NPIA9DF0F if not explicitly supplied).
$printers = Get-Printer -ErrorAction SilentlyContinue
if (!$PrinterName) {
    $auto = $printers | Where-Object { $_.Name -match 'NPIA9DF0F|M226|M225' } | Select-Object -First 1
    if ($auto) { $PrinterName = $auto.Name }
}
if ($PrinterName) {
    $target = $printers | Where-Object { $_.Name -eq $PrinterName } | Select-Object -First 1
    if (!$target) { throw "Printer '$PrinterName' not found. Installed printers: $(($printers.Name) -join ', ')" }
    Write-Host "[INFO] Target printer: $($target.Name) (current port: $($target.PortName))"
} else {
    Write-Warning "No HP M226dw/NPIA9DF0F printer auto-detected. Pass -PrinterName to bind a specific printer."
}

$existingPort = Get-PrinterPort -Name $PortName -ErrorAction SilentlyContinue
if ($existingPort) {
    Write-Host "[INFO] Port '$PortName' already exists (Host=$($existingPort.PrinterHostAddress), Port=$($existingPort.PortNumber), SNMP=$($existingPort.SNMPEnabled))"
} else {
    Write-Host "[INFO] Port '$PortName' does not exist yet (would create Raw TCP ${BridgeIp}:${BridgePort}, SNMP=off)."
}

if ($CheckOnly) {
    Write-Host "[CheckOnly] No Windows configuration changes were made."
    exit 0
}

# Creating/updating printer ports requires elevated privileges on Windows.
$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "Modifying Windows printer ports requires an Administrator PowerShell prompt. Re-run elevated, or pass -CheckOnly."
}

if (!$existingPort) {
    Add-PrinterPort -Name $PortName -PrinterHostAddress $BridgeIp -PortNumber $BridgePort -SNMP 0
    Write-Host "[OK] Created Standard TCP/IP Raw port '$PortName' -> ${BridgeIp}:${BridgePort} (SNMP disabled)."
}

if ($PrinterName) {
    Set-Printer -Name $PrinterName -PortName $PortName
    Write-Host "[OK] Switched printer '$PrinterName' to port '$PortName' (${BridgeIp}:${BridgePort})."
    Write-Host "[NOTE] Windows DNS, hosts file, Wi-Fi routing, and proxy settings were not modified."
}
