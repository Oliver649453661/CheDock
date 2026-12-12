<#
  Paper-free USB-only regression checks. Requires inbound TCP on the USB NIC
  for the test process (631 and the RAW sink port). No firewall settings change.
#>
param(
    [string]$BridgeIp = '172.31.247.1',
    [string]$HostBindIp = '172.31.247.2',
    [int]$SinkPort = 19101,
    [string]$OutJson = ''
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'bridge_http.ps1')

function Open-BridgeStream([int]$Port) {
    Assert-CheDockSink (Get-CheDockStatus $BridgeIp) $HostBindIp $SinkPort
    $c = [Net.Sockets.TcpClient]::new($BridgeIp, $Port)
    $c.ReceiveTimeout = $c.SendTimeout = 5000
    $c.NoDelay = $true
    $c | Add-Member -MemberType NoteProperty -Name Wire -Value ($c.GetStream())
    $sockets.Add($c)
    return $c
}

function Accept-BridgeStream($Listener) {
    if (!$Listener.Server.Poll(5000000, [Net.Sockets.SelectMode]::SelectRead)) {
        throw 'Local sink did not get a connection from CheDock.'
    }
    $c = $Listener.AcceptTcpClient()
    $sockets.Add($c)
    if ($c.Client.RemoteEndPoint.Address.ToString() -ne $BridgeIp) { throw 'Unexpected sink peer' }
    $c.ReceiveTimeout = $c.SendTimeout = 5000
    $c.NoDelay = $true
    $c | Add-Member -MemberType NoteProperty -Name Wire -Value ($c.GetStream())
    return $c
}

function Assert-StreamData($Client, [byte[]]$Data, [string]$Label) {
    $stream = $Client.Wire
    $got = [byte[]]::new($Data.Length)
    $n = 0
    try {
        while ($n -lt $Data.Length) {
            $count = $stream.Read($got, $n, $Data.Length - $n)
            if ($count -eq 0) { break }
            $n += $count
        }
    } catch {
        throw ('{0} read failed at {1}/{2} bytes. {3}' -f $Label, $n, $Data.Length, $_.Exception.Message)
    }
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        if ($n -ne $Data.Length -or
            [Convert]::ToBase64String($sha.ComputeHash($got)) -ne [Convert]::ToBase64String($sha.ComputeHash($Data))) {
            throw ('{0} short or corrupt stream, {1}/{2} bytes' -f $Label, $n, $Data.Length)
        }
    } finally { $sha.Dispose() }
}

function Assert-StreamEof($Client) {
    if ($Client.Wire.ReadByte() -ne -1) { throw 'Unexpected bytes after end of stream' }
}

function Wait-Idle {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        $st = Get-CheDockStatus $BridgeIp
        if (!$st.printing -and !$st.ipp_active -and !$st.raw_connected -and !$st.spool_queued_jobs) { return $st }
        Start-Sleep -Milliseconds 100
    } while ($timer.ElapsedMilliseconds -lt 5500)
    throw 'Bridge did not become idle'
}

function Invoke-StreamCase([string]$Name, [scriptblock]$Test) {
    $sockets = [Collections.Generic.List[Net.Sockets.TcpClient]]::new()
    $failure = ''
    try {
        $null = Wait-Idle
        & $Test
    } catch { $failure = $_.Exception.Message }
    finally {
        foreach ($c in $sockets) { $c.Dispose() }
    }
    $report.cases[$Name] = if ($failure) { $failure } else { 'PASS' }
    Write-Host "$Name -> $($report.cases[$Name])"
    if ($failure) {
        $failures.Add($Name)
        $st = Get-CheDockStatus $BridgeIp
        Assert-CheDockSink $st $HostBindIp $SinkPort
        if ($st.printing -or $st.ipp_active -or $st.raw_connected) {
            $null = Invoke-CheDockHttp $BridgeIp '/api/cancel' POST
        }
    }
}

function Test-IppStream([bool]$HalfClose) {
    $pc = Open-BridgeStream 631
    # Send immediately, before accept, to cover the printer SYN / early payload path.
    $write = $pc.Wire.WriteAsync($request, 0, $request.Length)
    $dst = Accept-BridgeStream $ipp
    Start-Sleep -Milliseconds 300
    Assert-StreamData $dst $request 'IPP request'
    $write.GetAwaiter().GetResult() | Out-Null
    if ($HalfClose) {
        $pc.Client.Shutdown([Net.Sockets.SocketShutdown]::Send)
        Assert-StreamEof $dst
    }
    $write = $dst.Wire.WriteAsync($reply, 0, $reply.Length)
    Start-Sleep -Milliseconds 200
    Assert-StreamData $pc $reply 'IPP response'
    $write.GetAwaiter().GetResult() | Out-Null
    $dst.Client.Shutdown([Net.Sockets.SocketShutdown]::Send)
    Assert-StreamEof $pc
}

$report = [ordered]@{ result='FAIL'; cases=[ordered]@{}; restored=$false }
$failures = [Collections.Generic.List[string]]::new()
$pre = Get-CheDockStatus $BridgeIp
Assert-CheDockIdle $pre
$report.firmware = $pre.firmware
$report.build_id = $pre.build_id
if ($pre.usb_ip -ne $BridgeIp -or $HostBindIp -notmatch '^172\.31\.247\.(?:[2-9]|10)$' -or
    $SinkPort -lt 1024 -or $SinkPort -gt 65535 -or $pre.printer_ip -eq $HostBindIp) {
    throw 'Check bridge and sink addresses before proceeding'
}
$raw = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Parse($HostBindIp), $SinkPort)
$ipp = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Parse($HostBindIp), 631)
$random = [Random]::new(8191)
$request = [byte[]]::new(262181)
$reply = [byte[]]::new(131113)
$random.NextBytes($request)
$random.NextBytes($reply)
$small = [Text.Encoding]::ASCII.GetBytes("PJL query for a simulated printer")
$selected = $false
try {
    $raw.Start()
    $ipp.Start()
    $null = Invoke-CheDockHttp $BridgeIp '/api/printer' POST @{ip=$HostBindIp;port=$SinkPort;persist=$false}
    $selected = $true
    Assert-CheDockSink (Get-CheDockStatus $BridgeIp) $HostBindIp $SinkPort
    Invoke-StreamCase 'raw_empty_probe' {
        $pc = Open-BridgeStream 9100
        $pc.Client.Shutdown([Net.Sockets.SocketShutdown]::Send)
        Assert-StreamEof $pc
        Start-Sleep -Milliseconds 300
        if ($raw.Pending()) {
            $unused = Accept-BridgeStream $raw
            $unused.Dispose()
            throw 'An empty probe opened a printer connection'
        }
        $after = Wait-Idle
        if ($after.jobs -ne $pre.jobs -or $after.job_errors -ne $pre.job_errors) { throw 'Empty probe counted as job' }
    }
    Invoke-StreamCase 'ipp_bidirectional' { Test-IppStream $false }
    Invoke-StreamCase 'ipp_half_close' { Test-IppStream $true }
    Invoke-StreamCase 'ipp_busy_cancel' {
        $pc = Open-BridgeStream 631
        $dst = Accept-BridgeStream $ipp
        $active = Get-CheDockStatus $BridgeIp
        if (!$active.ipp_active -or !$active.printing) { throw 'IPP session not marked busy' }
        $code = 200
        try {
            $null = Invoke-CheDockHttp $BridgeIp '/api/printer' POST @{ip=$HostBindIp;port=$SinkPort;persist=$false}
        } catch {
            $ex = $_.Exception.GetBaseException()
            $code = [int]$ex.Response.StatusCode
            if ($ex.Response) { $ex.Response.Dispose() }
        }
        if ($code -ne 409) { throw "Expected HTTP 409 on a busy target change, got $code" }
        $null = Invoke-CheDockHttp $BridgeIp '/api/cancel' POST
        Assert-CheDockIdle (Get-CheDockStatus $BridgeIp)
    }
    Invoke-StreamCase 'raw_large_reply' {
        $pc = Open-BridgeStream 9100
        $pc.Wire.Write($small, 0, $small.Length)
        $dst = Accept-BridgeStream $raw
        Assert-StreamData $dst $small 'RAW request'
        $write = $dst.Wire.WriteAsync($reply, 0, $reply.Length)
        Start-Sleep -Milliseconds 200
        Assert-StreamData $pc $reply 'RAW response'
        $write.GetAwaiter().GetResult() | Out-Null
        $pc.Client.Shutdown([Net.Sockets.SocketShutdown]::Send)
        Assert-StreamEof $dst
        $dst.Client.Shutdown([Net.Sockets.SocketShutdown]::Send)
        Assert-StreamEof $pc
    }
    Invoke-StreamCase 'raw_queued_reply' {
        $a = Open-BridgeStream 9100
        $a.Wire.Write($request, 0, $request.Length)
        $first = Accept-BridgeStream $raw
        $a.Client.Shutdown([Net.Sockets.SocketShutdown]::Send)
        Assert-StreamEof $a
        $status = Get-CheDockStatus $BridgeIp
        if (!$status.draining -or $status.progress_pct -lt 0 -or $status.progress_pct -gt 99) {
            throw 'Missing byte progress while the first job is draining'
        }
        $b = Open-BridgeStream 9100
        $b.Wire.Write($small, 0, $small.Length)
        $late = [Text.Encoding]::ASCII.GetBytes('previous job')
        $first.Wire.Write($late, 0, $late.Length)
        Start-Sleep -Milliseconds 120
        $b.Client.Shutdown([Net.Sockets.SocketShutdown]::Send)
        Assert-StreamData $first $request 'Queued job A'
        Assert-StreamEof $first
        $first.Dispose()
        $second = Accept-BridgeStream $raw
        Assert-StreamData $second $small 'Queued job B'
        $second.Wire.Write($small, 0, $small.Length)
        Assert-StreamData $b $small 'Queued job B response'
        Assert-StreamEof $second
        $second.Client.Shutdown([Net.Sockets.SocketShutdown]::Send)
        Assert-StreamEof $b
    }
    $after = Wait-Idle
    $report.ipp_request_bytes = $request.Length
    $report.ipp_response_bytes = $reply.Length
    $report.rx_drops = $after.ncm_rx_drops - $pre.ncm_rx_drops
    $report.tx_drops = $after.ncm_tx_drops - $pre.ncm_tx_drops
    $report.job_errors = $after.job_errors - $pre.job_errors
    $report.ncm_transfer_errors = ($after.ncm_in_fail - $pre.ncm_in_fail) + ($after.ncm_out_fail - $pre.ncm_out_fail)
    $report.ncm_recoveries = [long]$after.ncm_recoveries - [long]$pre.ncm_recoveries
    if ($report.rx_drops -or $report.tx_drops -or $report.job_errors -or $report.ncm_transfer_errors -or
        $report.ncm_recoveries -or $after.uptime_s -lt $pre.uptime_s) { $failures.Add('device_counters') }
} finally {
    try {
        if ($selected) {
            $report.restore_ms = Restore-CheDockTarget $BridgeIp $HostBindIp $SinkPort $pre
            $report.restored = $true
        }
    } finally { $raw.Stop(); $ipp.Stop() }
}
if (!$failures.Count -and $report.restored) { $report.result='PASS' }
if ($OutJson) {
    [IO.File]::WriteAllText($OutJson, ($report | ConvertTo-Json -Depth 4), [Text.UTF8Encoding]::new($false))
}
if ($failures.Count) { throw "Failed cases: $($failures -join ', ')" }
Write-Host 'PASS. USB stream checks complete. Original printer restored.'
