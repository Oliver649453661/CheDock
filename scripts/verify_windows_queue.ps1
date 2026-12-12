<#
  Exercise Winspool -> Windows Standard TCP/IP Port -> CheDock -> USB sink.
  Only a PJL status query is submitted. It contains no page or form feed.
#>
param([string]$QueueName = 'CheDock - HP M226dw', [string]$BridgeIp = '172.31.247.1',
      [string]$HostBindIp = '172.31.247.2', [int]$SinkPort = 19102)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'bridge_http.ps1')
$queue = Get-Printer -Name $QueueName
$port = Get-PrinterPort -Name $queue.PortName
if ($queue.JobCount -ne 0 -or $port.PrinterHostAddress -ne $BridgeIp -or
    [string]$port.Protocol -notin @('RAW','1') -or $port.PortNumber -ne 9100 -or
    $HostBindIp -notmatch '^172\.31\.247\.(?:[2-9]|10)$') {
    throw 'Check that the selected queue is idle, uses CheDock RAW 9100 and the sink is on the USB network.'
}
if (!('CheDockQueueTest' -as [type])) {
    Add-Type -TypeDefinition @"
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
public static class CheDockQueueTest {
    [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)]
    struct Doc { public string name, output, type; }
    [DllImport("winspool.drv", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern bool OpenPrinter(string name, out IntPtr handle, IntPtr options);
    [DllImport("winspool.drv", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern int StartDocPrinter(IntPtr handle, int level, ref Doc doc);
    [DllImport("winspool.drv", SetLastError=true)]
    static extern bool WritePrinter(IntPtr handle, byte[] data, int length, out int written);
    [DllImport("winspool.drv", SetLastError=true)] static extern bool EndDocPrinter(IntPtr handle);
    [DllImport("winspool.drv")] static extern bool AbortPrinter(IntPtr handle);
    [DllImport("winspool.drv")] static extern bool ClosePrinter(IntPtr handle);
    public static int Send(string name, byte[] data) {
        IntPtr handle;
        if(!OpenPrinter(name, out handle, IntPtr.Zero)) throw new Win32Exception();
        try {
            Doc doc = new Doc { name="CheDock USB status only", type="RAW" };
            int id=StartDocPrinter(handle,1,ref doc);
            if(id==0) throw new Win32Exception();
            int written;
            if(!WritePrinter(handle,data,data.Length,out written) || written!=data.Length || !EndDocPrinter(handle)) {
                var error = new Win32Exception();
                AbortPrinter(handle);
                throw error;
            }
            return id;
        } finally { ClosePrinter(handle); }
    }
}
"@
}
$defaultBefore = Get-CimInstance Win32_Printer -Filter 'Default = TRUE'
$pre = Get-CheDockStatus $BridgeIp
Assert-CheDockIdle $pre
if ($pre.usb_ip -ne $BridgeIp -or $pre.printer_method -eq 'override') { throw 'Unexpected target' }
$body = [Text.Encoding]::ASCII.GetBytes(([string][char]27 + '%-12345X@PJL INFO STATUS' + [char]13 + [char]10 + [char]27 + '%-12345X'))
$listener = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Parse($HostBindIp),$SinkPort)
$client = $null
$selected = $false
$id = 0
try {
    $listener.Start()
    $null = Invoke-CheDockHttp $BridgeIp '/api/printer' POST @{ip=$HostBindIp; port=$SinkPort; persist=$false}
    $selected = $true
    Assert-CheDockSink (Get-CheDockStatus $BridgeIp) $HostBindIp $SinkPort
    $id = [CheDockQueueTest]::Send($QueueName,$body)
    if (!$listener.Server.Poll(15000000,[Net.Sockets.SelectMode]::SelectRead)) { throw 'No job arrived on the USB sink' }
    $client = $listener.AcceptTcpClient()
    if ($client.Client.RemoteEndPoint.Address.ToString() -ne $BridgeIp) { throw 'Unexpected sender' }
    $client.ReceiveTimeout = 5000
    $stream = $client.GetStream()
    foreach ($b in $body) { if ($stream.ReadByte() -ne $b) { throw 'PJL payload mismatch' } }
    if ($stream.ReadByte() -ne -1) { throw 'Trailing data after expected PJL query' }
    $client.Dispose()
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        Start-Sleep -Milliseconds 200
        $st = Get-CheDockStatus $BridgeIp
        $job = Get-PrintJob -PrinterName $QueueName -ID $id -ErrorAction SilentlyContinue
    } while (($job -or $st.printing) -and $timer.Elapsed.TotalSeconds -lt 8)
    Assert-CheDockIdle $st
    if ($job -or $st.jobs -ne $pre.jobs+1 -or $st.job_errors -ne $pre.job_errors) {
        throw 'Windows spooler or bridge completion not confirmed'
    }
    Write-Host "Received exactly $($body.Length) bytes from '$QueueName' via USB. Windows job $id complete."
} finally {
    if ($client) { $client.Dispose() }
    $listener.Stop()
    try {
        if ($id) {
            $job = Get-PrintJob -PrinterName $QueueName -ID $id -ErrorAction SilentlyContinue
            if ($job -and $job.DocumentName -eq 'CheDock USB status only') { Remove-PrintJob -InputObject $job }
        }
    } finally {
        try {
            if ($selected) {
                $ms = Restore-CheDockTarget $BridgeIp $HostBindIp $SinkPort $pre
                Write-Host "Original printer restored in $ms ms."
            }
        } finally { Restore-CheDockDefaultPrinter $defaultBefore $QueueName }
    }
}
