param(
    [string]$BridgeIp = '172.31.247.1',
    [string]$HostBindIp = '',
    [int]$SinkPort = 19100,
    [int]$FastBytesMB = 2,
    [int]$BackpressureBytesMB = 6,
    [int]$SlowSinkRateKBps = 220,
    [double]$MinIngestKBps = 650.0,
    [int]$MaxSpoolReleaseMs = 3500,
    [int]$MaxHttpP95Ms = 50,
    [int]$MaxConcurrentPetRenderMs = 15,
    [int]$MaxHeapDriftBytes = 2048,
    [switch]$SkipCancelTest,
    [ValidateRange(0,1000)][int]$SoakJobs = 0,
    [string]$OutJson = ''
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'bridge_http.ps1')

$repoRoot = Split-Path -Parent $PSScriptRoot
$logDir = Join-Path $repoRoot '.build'
New-Item -ItemType Directory -Path $logDir -Force | Out-Null
if (-not $OutJson) {
    $OutJson = Join-Path $logDir 'bridge-benchmark-v9_0.json'
}

if (-not $HostBindIp) {
    $nicIp = Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue |
        Where-Object { $_.IPAddress -like '172.31.247.*' -and $_.IPAddress -ne $BridgeIp } |
        Select-Object -First 1 -ExpandProperty IPAddress
    if ($nicIp) { $HostBindIp = $nicIp } else { $HostBindIp = '172.31.247.2' }
}

if (-not ('Esp32BridgeBench' -as [type])) {
    $cs = @'
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

public sealed class BenchSinkSessionResult
{
    public bool Accepted;
    public bool Completed;
    public long BytesReceived;
    public string Sha256;
    public long DrainMs;
    public double DrainKBps;
    public long TotalMs;
    public bool PjlSent;
    public string Error;
}

public sealed class BenchSendResult
{
    public bool Connected;
    public bool Completed;
    public long BytesSent;
    public string Sha256;
    public long SendMs;
    public long ReleaseMs;
    public double IngestKBps;
    public byte[] ReplyBytes;
    public string ReplyText;
    public string Error;
}

public sealed class Esp32BridgeBench : IDisposable
{
    private readonly TcpListener _listener;
    private readonly int _port;
    private volatile bool _disposed;

    public Esp32BridgeBench(string bindIp, int port)
    {
        _port = port;
        _listener = new TcpListener(IPAddress.Parse(bindIp), port);
        _listener.Server.SetSocketOption(SocketOptionLevel.Socket, SocketOptionName.ReuseAddress, true);
        _listener.Start(4);
    }

    public int Port { get { return _port; } }

    public static byte[] GeneratePayload(int totalBytes, uint seed, byte[] trailingBytes)
    {
        byte[] data = new byte[totalBytes];
        uint x = seed == 0 ? 0x243F6A88u : seed;
        int i = 0;
        while (i + 4 <= totalBytes)
        {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            data[i] = (byte)(x & 0xFF);
            data[i + 1] = (byte)((x >> 8) & 0xFF);
            data[i + 2] = (byte)((x >> 16) & 0xFF);
            data[i + 3] = (byte)((x >> 24) & 0xFF);
            i += 4;
        }
        while (i < totalBytes)
        {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            data[i++] = (byte)(x & 0xFF);
        }
        if (trailingBytes != null && trailingBytes.Length > 0 && trailingBytes.Length <= totalBytes)
        {
            Buffer.BlockCopy(trailingBytes, 0, data, totalBytes - trailingBytes.Length, trailingBytes.Length);
        }
        return data;
    }

    public static string ComputeSha256Hex(byte[] data)
    {
        using (SHA256 sha = SHA256.Create())
        {
            return BytesToHex(sha.ComputeHash(data));
        }
    }

    private static string BytesToHex(byte[] hash)
    {
        StringBuilder sb = new StringBuilder(hash.Length * 2);
        for (int i = 0; i < hash.Length; i++)
        {
            sb.Append(hash[i].ToString("x2"));
        }
        return sb.ToString();
    }

    public Task<BenchSinkSessionResult> StartSinkSessionAsync(
        ManualResetEventSlim releaseDrain,
        int throttleKBps,
        int recvBufBytes,
        int timeoutMs,
        byte[] pjlReply,
        int pjlReplyAfterBytes,
        CancellationToken cancelToken)
    {
        return Task.Run(() =>
        {
            BenchSinkSessionResult res = new BenchSinkSessionResult();
            Stopwatch totalSw = Stopwatch.StartNew();
            TcpClient client = null;
            try
            {
                Task<TcpClient> acceptTask = _listener.AcceptTcpClientAsync();
                if (!acceptTask.Wait(timeoutMs, cancelToken))
                {
                    res.Error = "Timed out waiting for ESP32 bridge to connect to local sink";
                    return res;
                }
                client = acceptTask.Result;
                res.Accepted = true;
                client.NoDelay = true;
                if (recvBufBytes > 0)
                {
                    client.ReceiveBufferSize = recvBufBytes;
                }
                client.ReceiveTimeout = timeoutMs;
                client.SendTimeout = 5000;

                if (releaseDrain != null)
                {
                    if (!releaseDrain.Wait(timeoutMs, cancelToken))
                    {
                        res.Error = "Timed out waiting for releaseDrain signal";
                        return res;
                    }
                }

                NetworkStream stream = client.GetStream();
                byte[] buf = new byte[16384];
                Stopwatch drainSw = Stopwatch.StartNew();
                long total = 0;
                bool pjlSent = false;

                using (SHA256 sha = SHA256.Create())
                {
                    while (!cancelToken.IsCancellationRequested)
                    {
                        if (totalSw.ElapsedMilliseconds > timeoutMs)
                        {
                            res.Error = "Sink read timeout";
                            break;
                        }
                        int n = stream.Read(buf, 0, buf.Length);
                        if (n <= 0)
                        {
                            res.Completed = true;
                            break;
                        }
                        sha.TransformBlock(buf, 0, n, null, 0);
                        total += n;

                        if (!pjlSent && pjlReply != null && pjlReply.Length > 0 && total >= pjlReplyAfterBytes)
                        {
                            stream.Write(pjlReply, 0, pjlReply.Length);
                            stream.Flush();
                            pjlSent = true;
                            res.PjlSent = true;
                        }

                        if (throttleKBps > 0)
                        {
                            double expectedMs = (total / 1024.0) * 1000.0 / throttleKBps;
                            int sleepMs = (int)(expectedMs - drainSw.ElapsedMilliseconds);
                            if (sleepMs > 0)
                            {
                                if (sleepMs > 250) sleepMs = 250;
                                Thread.Sleep(sleepMs);
                            }
                        }
                    }
                    sha.TransformFinalBlock(new byte[0], 0, 0);
                    res.Sha256 = BytesToHex(sha.Hash);
                }

                drainSw.Stop();
                res.BytesReceived = total;
                res.DrainMs = drainSw.ElapsedMilliseconds;
                res.DrainKBps = drainSw.Elapsed.TotalSeconds > 0
                    ? Math.Round((total / 1024.0) / drainSw.Elapsed.TotalSeconds, 2)
                    : 0.0;
            }
            catch (OperationCanceledException)
            {
                res.Error = "Cancelled";
            }
            catch (Exception ex)
            {
                res.Error = ex.Message;
            }
            finally
            {
                totalSw.Stop();
                res.TotalMs = totalSw.ElapsedMilliseconds;
                if (client != null)
                {
                    try { client.Close(); } catch { }
                }
            }
            return res;
        });
    }

    public static Task<BenchSendResult> StartSendAsync(
        string bridgeIp,
        int bridgePort,
        byte[] payload,
        int chunkSize,
        int waitReplyMinBytes,
        int replyTimeoutMs,
        int releaseTimeoutMs)
    {
        return Task.Run(() =>
        {
            BenchSendResult res = new BenchSendResult();
            res.Sha256 = ComputeSha256Hex(payload);
            Stopwatch sw = Stopwatch.StartNew();
            using (TcpClient client = new TcpClient())
            {
                try
                {
                    client.NoDelay = true;
                    client.SendBufferSize = 65536;
                    client.ReceiveBufferSize = 16384;
                    client.SendTimeout = 30000;
                    client.ReceiveTimeout = releaseTimeoutMs;

                    IAsyncResult ar = client.BeginConnect(bridgeIp, bridgePort, null, null);
                    if (!ar.AsyncWaitHandle.WaitOne(5000))
                    {
                        res.Error = "TCP connect timeout to " + bridgeIp + ":" + bridgePort;
                        return res;
                    }
                    client.EndConnect(ar);
                    res.Connected = true;

                    NetworkStream stream = client.GetStream();
                    int off = 0;
                    int step = chunkSize > 0 ? chunkSize : 32768;
                    while (off < payload.Length)
                    {
                        int n = Math.Min(step, payload.Length - off);
                        stream.Write(payload, off, n);
                        off += n;
                    }
                    stream.Flush();
                    res.BytesSent = off;
                    res.SendMs = sw.ElapsedMilliseconds;
                    res.IngestKBps = sw.Elapsed.TotalSeconds > 0
                        ? Math.Round((off / 1024.0) / sw.Elapsed.TotalSeconds, 2)
                        : 0.0;

                    List<byte> reply = new List<byte>();
                    if (waitReplyMinBytes > 0)
                    {
                        byte[] rbuf = new byte[1024];
                        client.ReceiveTimeout = replyTimeoutMs;
                        Stopwatch rsw = Stopwatch.StartNew();
                        while (reply.Count < waitReplyMinBytes && rsw.ElapsedMilliseconds < replyTimeoutMs)
                        {
                            try
                            {
                                int rn = stream.Read(rbuf, 0, rbuf.Length);
                                if (rn <= 0) break;
                                for (int k = 0; k < rn; k++) reply.Add(rbuf[k]);
                            }
                            catch (IOException)
                            {
                                break;
                            }
                        }
                    }

                    client.Client.Shutdown(SocketShutdown.Send);

                    // Wait for ESP32 bridge to close PC socket (FIN) or drain remaining PJL reply.
                    byte[] drainBuf = new byte[1024];
                    client.ReceiveTimeout = releaseTimeoutMs;
                    try
                    {
                        while (true)
                        {
                            int rn = stream.Read(drainBuf, 0, drainBuf.Length);
                            if (rn <= 0) break;
                            for (int k = 0; k < rn; k++) reply.Add(drainBuf[k]);
                        }
                    }
                    catch (IOException ex)
                    {
                        res.Error = "No clean peer FIN: " + ex.Message;
                        return res;
                    }

                    res.ReleaseMs = sw.ElapsedMilliseconds;
                    res.ReplyBytes = reply.ToArray();
                    res.ReplyText = Encoding.ASCII.GetString(res.ReplyBytes);
                    res.Completed = true;
                }
                catch (Exception ex)
                {
                    res.Error = ex.Message;
                }
            }
            return res;
        });
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        try { _listener.Stop(); } catch { }
    }
}
'@
    Add-Type -TypeDefinition $cs -Language CSharp
}

function Invoke-BridgeJson {
    param(
        [string]$Path,
        [string]$Method = 'GET',
        [object]$Body = $null,
        [int]$TimeoutSec = 5
    )
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $payload = Invoke-CheDockHttp $BridgeIp $Path $Method $Body $TimeoutSec
    $sw.Stop()
    return [PSCustomObject]@{
        StatusCode = 200
        ElapsedMs = [math]::Round($sw.Elapsed.TotalMilliseconds, 2)
        Data = ($payload | ConvertFrom-Json)
        Raw = $payload
    }
}

function Test-MethodNotAllowed {
    param([string]$Path)
    $code = 200
    try { $null = Invoke-CheDockHttp $BridgeIp $Path }
    catch {
        $errorObj = $_.Exception
        while ($errorObj.InnerException) { $errorObj = $errorObj.InnerException }
        $code = [int]$errorObj.Response.StatusCode
        if ($errorObj.Response) { $errorObj.Response.Dispose() }
    }
    return [PSCustomObject]@{ path=$Path; status=$code; pass=($code -eq 405) }
}

function Get-Percentile {
    param([double[]]$Values, [double]$Pct)
    if (-not $Values -or $Values.Count -eq 0) { return 0.0 }
    $sorted = $Values | Sort-Object
    $idx = [int][math]::Ceiling(($Pct / 100.0) * $sorted.Count) - 1
    if ($idx -lt 0) { $idx = 0 }
    if ($idx -ge $sorted.Count) { $idx = $sorted.Count - 1 }
    return [math]::Round([double]$sorted[$idx], 2)
}

function Wait-BridgeIdle {
    param([int]$TimeoutMs = 5000)
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $TimeoutMs) {
        $st = (Invoke-BridgeJson -Path '/api/status').Data
        if (-not $st.printing -and -not $st.draining -and [long]$st.spool_used -eq 0) {
            return [PSCustomObject]@{ idle = $true; elapsed_ms = $sw.ElapsedMilliseconds; status = $st }
        }
        Start-Sleep -Milliseconds 100
    }
    $last = (Invoke-BridgeJson -Path '/api/status').Data
    return [PSCustomObject]@{ idle = $false; elapsed_ms = $sw.ElapsedMilliseconds; status = $last }
}

$bench = $null
$overrideApplied = $false
$failures = [System.Collections.Generic.List[string]]::new()
$report = [ordered]@{
    timestamp = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')
    bridge_ip = $BridgeIp
    host_bind_ip = $HostBindIp
    sink_port = $SinkPort
    result = 'FAIL'
    nic_check = $null
    preflight = $null
    http_verb_safety = @()
    smoke_test = $null
    test1_fast_ingest = $null
    test2_backpressure_concurrent = $null
    test3_multijob_pjl = $null
    test4_cancel_recovery = $null
    postflight = $null
    failures = @()
}

try {
    Write-Output "=== Phase 0: Pre-flight NIC & Bridge Status Check ==="
    $nicIpObj = Get-NetIPAddress -AddressFamily IPv4 -IPAddress $HostBindIp -ErrorAction SilentlyContinue | Select-Object -First 1
    $nicAlias = if ($nicIpObj) { $nicIpObj.InterfaceAlias } else { 'unknown' }
    $nicCfg = if ($nicIpObj) { Get-NetIPConfiguration -InterfaceIndex $nicIpObj.InterfaceIndex -ErrorAction SilentlyContinue } else { $null }
    $nicProfile = if ($nicIpObj) { Get-NetConnectionProfile -InterfaceIndex $nicIpObj.InterfaceIndex -ErrorAction SilentlyContinue } else { $null }
    $hasGw = [bool]($nicCfg -and $nicCfg.IPv4DefaultGateway)
    $defaultRoutes = @(Get-NetRoute -AddressFamily IPv4 -DestinationPrefix '0.0.0.0/0' -ErrorAction SilentlyContinue)
    $ncmOwnsDefaultRoute = [bool]($nicIpObj -and ($defaultRoutes | Where-Object { $_.InterfaceIndex -eq $nicIpObj.InterfaceIndex }))
    $nonNcmDefaultRoutes = @($defaultRoutes | Where-Object { -not $nicIpObj -or $_.InterfaceIndex -ne $nicIpObj.InterfaceIndex } |
        ForEach-Object { "$($_.InterfaceAlias):$($_.NextHop)(metric=$($_.RouteMetric))" })
    $ipv4Dns = @()
    if ($nicCfg -and $nicCfg.DNSServer) {
        $ipv4Dns = @($nicCfg.DNSServer | Where-Object { $_.AddressFamily -eq 2 } | ForEach-Object { $_.ServerAddresses })
    }
    $unexpectedDns = @($ipv4Dns | Where-Object { $_ -ne $BridgeIp })
    $dnsNote = if ($ipv4Dns.Count -gt 0 -and $unexpectedDns.Count -eq 0) {
        'ESP-IDF 5.4 dhcpserver.c unconditionally emits Option 6 (server_ip) when OFFER_DNS=0; host default route remains isolated.'
    } else {
        ''
    }
    $report.nic_check = [ordered]@{
        interface_alias = $nicAlias
        host_ip = $HostBindIp
        network_category = if ($nicProfile) { [string]$nicProfile.NetworkCategory } else { 'unknown' }
        has_ipv4_gateway = $hasGw
        ncm_owns_default_route = $ncmOwnsDefaultRoute
        non_ncm_default_routes = $nonNcmDefaultRoutes
        ipv4_dns_servers = $ipv4Dns
        dns_note = $dnsNote
        routing_isolated = (-not $hasGw -and -not $ncmOwnsDefaultRoute -and $unexpectedDns.Count -eq 0)
    }
    if ($hasGw -or $ncmOwnsDefaultRoute) {
        $failures.Add("USB-NCM adapter '$nicAlias' unexpectedly owns an IPv4 default gateway/route")
    }
    if ($unexpectedDns.Count -gt 0) {
        $failures.Add("USB-NCM adapter '$nicAlias' unexpectedly received non-bridge IPv4 DNS servers: $($unexpectedDns -join ',')")
    }

    $preCall = Invoke-BridgeJson -Path '/api/status'
    $pre = $preCall.Data
    Assert-CheDockIdle $pre
    $initialHeap = [long]$pre.free_heap_internal
    # A background TLS handshake can hold ~50 KiB. Measure a settled baseline,
    # retaining the first sample so that the transient allocation stays visible.
    $guard = [Diagnostics.Stopwatch]::StartNew()
    while ($pre.balance_state -eq 'polling' -and $guard.Elapsed.TotalSeconds -lt 12) {
        Start-Sleep -Milliseconds 250
        $preCall = Invoke-BridgeJson -Path '/api/status'
        $pre = $preCall.Data
        Assert-CheDockIdle $pre
    }
    if (!$nicIpObj -or $pre.usb_ip -ne $BridgeIp -or $HostBindIp -notmatch '^172\.31\.247\.(?:[2-9]|10)$' -or
        $pre.printer_ip -eq $HostBindIp -or $SinkPort -lt 1024 -or $SinkPort -gt 65535) {
        throw 'Verify the USB-only sink address and port first.'
    }
    $report.preflight = [ordered]@{
        http_ms = $preCall.ElapsedMs
        initial_heap_internal = $initialHeap
        balance_state = $pre.balance_state
        usb_ip = $pre.usb_ip
        wifi_connected = $pre.wifi_connected
        firmware = $pre.firmware
        build_id = $pre.build_id
        printer_found = $pre.printer_found
        printer_ip = $pre.printer_ip
        printer_port = $pre.printer_port
        printer_method = $pre.printer_method
        spool_cap = [long]$pre.spool_cap
        free_heap_internal = [long]$pre.free_heap_internal
        free_psram = [long]$pre.free_psram
        ncm_rx_drops = [long]$pre.ncm_rx_drops
        ncm_tx_drops = [long]$pre.ncm_tx_drops
        pet_decode_errors = [long]$pre.pet_decode_errors
        pet_max_render_ms = [long]$pre.pet_max_render_ms
    }
    Write-Output ("Pre-flight: spool_cap={0} B, internal_heap={1} B, psram={2} B, printer={3}:{4} ({5})" -f `
        $pre.spool_cap, $pre.free_heap_internal, $pre.free_psram, $pre.printer_ip, $pre.printer_port, $pre.printer_method)

    if ([long]$pre.spool_cap -lt 1048576) {
        $failures.Add("Expected >=1MB PSRAM print spooler, got spool_cap=$($pre.spool_cap)")
    }
    if ([long]$pre.free_psram -le 0) {
        $failures.Add("PSRAM not detected on bridge (free_psram=$($pre.free_psram))")
    }
    if ([long]$pre.free_heap_internal -lt 70000) {
        $failures.Add("Low internal SRAM before benchmark: $($pre.free_heap_internal) B")
    }

    Write-Output "=== Phase 0b: HTTP Mutating Verb Guard (405 on GET) ==="
    $verbChecks = @(
        (Test-MethodNotAllowed -Path '/api/cancel'),
        (Test-MethodNotAllowed -Path '/api/printer'),
        (Test-MethodNotAllowed -Path '/api/pet'),
        (Test-MethodNotAllowed -Path '/api/reboot')
    )
    $report.http_verb_safety = $verbChecks
    foreach ($vc in $verbChecks) {
        if (-not $vc.pass) {
            $failures.Add("Expected HTTP 405 for GET $($vc.path), got $($vc.status)")
        }
    }

    Write-Output "=== Phase 0c: Bind Paper-Free Local TCP Sink ($HostBindIp`:$SinkPort) & Smoke Probe ==="
    $bench = [Esp32BridgeBench]::new($HostBindIp, $SinkPort)
    $overrideResp = Invoke-BridgeJson -Path '/api/printer' -Method 'POST' -Body @{
        ip      = $HostBindIp
        port    = $SinkPort
        persist = $false
    }
    $overrideApplied = $true
    Assert-CheDockSink (Get-CheDockStatus $BridgeIp) $HostBindIp $SinkPort
    if (-not $overrideResp.Data.ok) {
        throw "POST /api/printer failed: $($overrideResp.Raw)"
    }

    $smokePayload = [Esp32BridgeBench]::GeneratePayload(4096, 0x1001, $null)
    $smokeCts = [System.Threading.CancellationTokenSource]::new()
    $smokeSinkTask = $bench.StartSinkSessionAsync($null, 0, 16384, 5000, $null, 0, $smokeCts.Token)
    $smokeSendTask = [Esp32BridgeBench]::StartSendAsync($BridgeIp, 9100, $smokePayload, 4096, 0, 2000, 4000)
    [void][System.Threading.Tasks.Task]::WaitAll(@($smokeSinkTask, $smokeSendTask), 8000)
    $smokeSink = $smokeSinkTask.Result
    $smokeSend = $smokeSendTask.Result
    $smokeCts.Dispose()

    $smokePass = ($smokeSend.Completed -and $smokeSink.Accepted -and $smokeSink.Completed -and $smokeSink.BytesReceived -eq $smokePayload.Length -and $smokeSink.Sha256 -eq $smokeSend.Sha256)
    $report.smoke_test = [ordered]@{
        pass = $smokePass
        accepted = $smokeSink.Accepted
        bytes = $smokeSink.BytesReceived
        sha256_match = ($smokeSink.Sha256 -eq $smokeSend.Sha256)
        sink_error = $smokeSink.Error
        send_error = $smokeSend.Error
    }
    if (-not $smokePass) {
        $fwHint = ''
        if ($nicProfile -and $nicProfile.NetworkCategory -eq 'Public') {
            $fwHint = " Hint: '$nicAlias' is on Windows Public firewall profile; allow TCP $SinkPort inbound (e.g. New-NetFirewallRule -DisplayName 'ESP32 Bench Sink' -Direction Inbound -Protocol TCP -LocalPort $SinkPort -Action Allow) or switch '$nicAlias' to Private."
        }
        throw "Paper-free local sink smoke test failed (accepted=$($smokeSink.Accepted), sink_err=$($smokeSink.Error), send_err=$($smokeSend.Error)).$fwHint"
    }
    Write-Output "Smoke probe PASS (4096 B, SHA-256 exact)."
    [void](Wait-BridgeIdle -TimeoutMs 3000)

    Write-Output "=== Test 1: Pure ${FastBytesMB}MB USB-NCM Ingest + Instant Spooler Release (Stalled Printer -> Background Drain) ==="
    $t1Pre = (Invoke-BridgeJson -Path '/api/status').Data
    Assert-CheDockSink $t1Pre $HostBindIp $SinkPort
    $t1Bytes = $FastBytesMB * 1024 * 1024
    $t1Payload = [Esp32BridgeBench]::GeneratePayload($t1Bytes, 0x2001, $null)
    $t1Release = [System.Threading.ManualResetEventSlim]::new($false)
    $t1Cts = [System.Threading.CancellationTokenSource]::new()

    # Keep sink ReceiveBufferSize small (8KB) and hold off reads until PC finishes sending + FIN,
    # isolating pure unidirectional PC->ESP32 USB-NCM ingest and proving Windows Spooler releases immediately.
    $t1SinkTask = $bench.StartSinkSessionAsync($t1Release, 0, 8192, 30000, $null, 0, $t1Cts.Token)
    $t1SendTask = [Esp32BridgeBench]::StartSendAsync($BridgeIp, 9100, $t1Payload, 32768, 0, 2000, 8000)
    if (-not $t1SendTask.Wait(20000)) {
        $t1Release.Set()
        throw "Test 1 sender timed out"
    }
    $t1Send = $t1SendTask.Result
    $t1Mid = (Invoke-BridgeJson -Path '/api/status').Data
    $t1Release.Set()
    if (-not $t1SinkTask.Wait(30000)) {
        $t1Cts.Cancel()
        throw "Test 1 sink drain timed out"
    }
    $t1Sink = $t1SinkTask.Result
    $t1Release.Dispose()
    $t1Cts.Dispose()
    [void](Wait-BridgeIdle -TimeoutMs 5000)
    $t1Post = (Invoke-BridgeJson -Path '/api/status').Data

    $t1RxDrops = [long]$t1Post.ncm_rx_drops - [long]$t1Pre.ncm_rx_drops
    $t1TxDrops = [long]$t1Post.ncm_tx_drops - [long]$t1Pre.ncm_tx_drops
    $t1ShaOk = ($t1Sink.Completed -and $t1Sink.BytesReceived -eq $t1Bytes -and $t1Sink.Sha256 -eq $t1Send.Sha256)
    # A local socket write can finish long before the ESP has received the
    # payload. Keep both readings and require the board to meet the same gate.
    $handoffRate = [math]::Round(($t1Bytes / 1024.0) * 1000.0 / [math]::Max(1L, $t1Send.ReleaseMs), 2)
    $t1Pass = ($t1Send.Completed -and $t1ShaOk -and $t1Send.IngestKBps -ge $MinIngestKBps -and
        $t1Post.last_ingest_kbps -ge $MinIngestKBps -and $t1Send.ReleaseMs -le $MaxSpoolReleaseMs -and
        $t1RxDrops -eq 0 -and $t1TxDrops -eq 0)
    $report.test1_fast_ingest = [ordered]@{
        pass = $t1Pass
        bytes = $t1Bytes
        send_ms = $t1Send.SendMs
        pc_release_ms = $t1Send.ReleaseMs
        ingest_kbps = $t1Send.IngestKBps
        handoff_kib_per_sec = $handoffRate
        minimum_kib_per_sec = $MinIngestKBps
        maximum_release_ms = $MaxSpoolReleaseMs
        esp_last_ingest_kbps = [double]$t1Post.last_ingest_kbps
        mid_spool_used = [long]$t1Mid.spool_used
        drain_ms = $t1Sink.DrainMs
        drain_kbps = $t1Sink.DrainKBps
        bytes_received = $t1Sink.BytesReceived
        sha256_match = $t1ShaOk
        ncm_rx_drops_delta = $t1RxDrops
        ncm_tx_drops_delta = $t1TxDrops
        send_error = $t1Send.Error
        sink_error = $t1Sink.Error
    }
    Write-Output ("Test 1: ingest={0} KB/s, pc_release={1} ms, mid_spool={2} B, drain={3} KB/s, sha={4}, drops=({5},{6})" -f `
        $t1Send.IngestKBps, $t1Send.ReleaseMs, $t1Mid.spool_used, $t1Sink.DrainKBps, $t1ShaOk, $t1RxDrops, $t1TxDrops)
    Write-Output "Board received $($t1Post.last_ingest_kbps) KiB/s. Through FIN: $handoffRate KiB/s."
    if (-not $t1Pass) {
        $failures.Add("Test 1 failed: host=$($t1Send.IngestKBps) board=$($t1Post.last_ingest_kbps) KiB/s (min $MinIngestKBps), release=$($t1Send.ReleaseMs) ms (max $MaxSpoolReleaseMs), sha=$t1ShaOk, drops=($t1RxDrops,$t1TxDrops)")
    }

    Write-Output "=== Test 2: ${BackpressureBytesMB}MB (>4MB Ring) Slow-Sink Backpressure + 5Hz HTTP & Concurrent Pet Torture ==="
    $t2Pre = (Invoke-BridgeJson -Path '/api/status').Data
    Assert-CheDockSink $t2Pre $HostBindIp $SinkPort
    $t2Bytes = $BackpressureBytesMB * 1024 * 1024
    $t2Payload = [Esp32BridgeBench]::GeneratePayload($t2Bytes, 0x3001, $null)
    $t2Cts = [System.Threading.CancellationTokenSource]::new()

    $t2SinkTask = $bench.StartSinkSessionAsync($null, $SlowSinkRateKBps, 16384, 120000, $null, 0, $t2Cts.Token)
    $t2SendTask = [Esp32BridgeBench]::StartSendAsync($BridgeIp, 9100, $t2Payload, 32768, 0, 2000, 90000)

    $httpLatencies = [System.Collections.Generic.List[double]]::new()
    $httpErrors = 0
    $peakSpool = 0L
    $maxPetRender = 0L
    $maxPetErrors = 0L
    $petFrameSamples = [System.Collections.Generic.HashSet[string]]::new()

    $pollSw = [System.Diagnostics.Stopwatch]::StartNew()
    while ((-not $t2SendTask.IsCompleted -or -not $t2SinkTask.IsCompleted) -and $pollSw.Elapsed.TotalSeconds -lt 125) {
        try {
            $call = Invoke-BridgeJson -Path '/api/status' -TimeoutSec 3
            $httpLatencies.Add($call.ElapsedMs)
            $d = $call.Data
            if ([long]$d.spool_used -gt $peakSpool) { $peakSpool = [long]$d.spool_used }
            if ([long]$d.pet_max_render_ms -gt $maxPetRender) { $maxPetRender = [long]$d.pet_max_render_ms }
            if ([long]$d.pet_decode_errors -gt $maxPetErrors) { $maxPetErrors = [long]$d.pet_decode_errors }
            [void]$petFrameSamples.Add("$($d.pet_action):$($d.pet_frame)")
        } catch {
            $httpErrors++
        }
        Start-Sleep -Milliseconds 180
    }

    if (-not ($t2SendTask.IsCompleted -and $t2SinkTask.IsCompleted)) {
        $t2Cts.Cancel()
        throw "Test 2 timed out before 6MB backpressure transfer finished"
    }
    $t2Send = $t2SendTask.Result
    $t2Sink = $t2SinkTask.Result
    $t2Cts.Dispose()
    [void](Wait-BridgeIdle -TimeoutMs 5000)
    $t2Post = (Invoke-BridgeJson -Path '/api/status').Data

    $t2RxDrops = [long]$t2Post.ncm_rx_drops - [long]$t2Pre.ncm_rx_drops
    $t2TxDrops = [long]$t2Post.ncm_tx_drops - [long]$t2Pre.ncm_tx_drops
    $httpArr = $httpLatencies.ToArray()
    $httpAvg = if ($httpArr.Count -gt 0) { [math]::Round(($httpArr | Measure-Object -Average).Average, 2) } else { 0.0 }
    $httpP95 = Get-Percentile -Values $httpArr -Pct 95
    $httpMax = if ($httpArr.Count -gt 0) { [math]::Round(($httpArr | Measure-Object -Maximum).Maximum, 2) } else { 0.0 }
    $t2ShaOk = ($t2Sink.Completed -and $t2Sink.BytesReceived -eq $t2Bytes -and $t2Sink.Sha256 -eq $t2Send.Sha256)
    $petAdvanced = ($petFrameSamples.Count -ge 5)
    $t2Pass = (
        $t2Send.Completed -and $t2ShaOk -and
        $t2RxDrops -eq 0 -and $t2TxDrops -eq 0 -and
        $httpErrors -eq 0 -and $httpP95 -le $MaxHttpP95Ms -and
        $maxPetErrors -eq 0 -and $maxPetRender -le $MaxConcurrentPetRenderMs -and
        $petAdvanced
    )
    $report.test2_backpressure_concurrent = [ordered]@{
        pass = $t2Pass
        bytes = $t2Bytes
        slow_sink_rate_kbps = $SlowSinkRateKBps
        send_ms = $t2Send.SendMs
        pc_release_ms = $t2Send.ReleaseMs
        drain_ms = $t2Sink.DrainMs
        drain_kbps = $t2Sink.DrainKBps
        bytes_received = $t2Sink.BytesReceived
        sha256_match = $t2ShaOk
        spool_peak_observed = $peakSpool
        high_water_observed = ($peakSpool -ge ($t2Post.spool_cap - 204800))
        spool_peak_reported = [long]$t2Post.spool_peak
        ncm_rx_drops_delta = $t2RxDrops
        ncm_tx_drops_delta = $t2TxDrops
        ncm_rx_pauses_delta = ([long]$t2Post.ncm_rx_pauses - [long]$t2Pre.ncm_rx_pauses)
        http_polls = $httpArr.Count
        http_errors = $httpErrors
        http_avg_ms = $httpAvg
        http_p95_ms = $httpP95
        http_max_ms = $httpMax
        pet_distinct_frames = $petFrameSamples.Count
        pet_max_render_ms = $maxPetRender
        pet_decode_errors = $maxPetErrors
        send_error = $t2Send.Error
        sink_error = $t2Sink.Error
    }
    Write-Output ("Test 2: sha={0}, spool_peak={1} B, http_p95={2} ms ({3} polls, {4} err), pet_frames={5}, pet_max_render={6} ms, drops=({7},{8})" -f `
        $t2ShaOk, $peakSpool, $httpP95, $httpArr.Count, $httpErrors, $petFrameSamples.Count, $maxPetRender, $t2RxDrops, $t2TxDrops)
    if (-not $t2Pass) {
        $failures.Add("Test 2 failed: sha=$t2ShaOk, drops=($t2RxDrops,$t2TxDrops), http_err=$httpErrors, http_p95=$httpP95 ms, pet_err=$maxPetErrors, pet_max_render=$maxPetRender ms, pet_frames=$($petFrameSamples.Count)")
    }

    Write-Output "=== Test 3: Back-to-Back Multi-Job Boundary + Bidirectional PJL Echo ==="
    $t3Pre = (Invoke-BridgeJson -Path '/api/status').Data
    Assert-CheDockSink $t3Pre $HostBindIp $SinkPort
    $pjlQuery = [System.Text.Encoding]::ASCII.GetBytes("`e%-12345X@PJL INFO STATUS`r`n`e%-12345X")
    $pjlExpected = "@PJL INFO STATUS`r`nCODE=10001`r`nONLINE=TRUE`r`n`f"
    $pjlReplyBytes = [System.Text.Encoding]::ASCII.GetBytes($pjlExpected)

    $jobAPayload = [Esp32BridgeBench]::GeneratePayload(262144, 0x4001, $pjlQuery)
    $jobBPayload = [Esp32BridgeBench]::GeneratePayload(524288, 0x4002, $null)
    $t3Cts = [System.Threading.CancellationTokenSource]::new()

    $sinkATask = $bench.StartSinkSessionAsync($null, 0, 16384, 15000, $pjlReplyBytes, 1024, $t3Cts.Token)
    $sendATask = [Esp32BridgeBench]::StartSendAsync($BridgeIp, 9100, $jobAPayload, 16384, $pjlReplyBytes.Length, 5000, 6000)
    if (-not [System.Threading.Tasks.Task]::WaitAll(@($sinkATask, $sendATask), 15000)) {
        $t3Cts.Cancel()
        throw "Test 3 Job A timed out"
    }
    $sinkA = $sinkATask.Result
    $sendA = $sendATask.Result

    # Immediately dispatch Job B back-to-back with 0 ms delay to verify clean per-job EOF boundary.
    $sinkBTask = $bench.StartSinkSessionAsync($null, 0, 16384, 15000, $null, 0, $t3Cts.Token)
    Assert-CheDockSink (Get-CheDockStatus $BridgeIp) $HostBindIp $SinkPort
    $sendBTask = [Esp32BridgeBench]::StartSendAsync($BridgeIp, 9100, $jobBPayload, 32768, 0, 2000, 6000)
    if (-not [System.Threading.Tasks.Task]::WaitAll(@($sinkBTask, $sendBTask), 15000)) {
        $t3Cts.Cancel()
        throw "Test 3 Job B timed out"
    }
    $sinkB = $sinkBTask.Result
    $sendB = $sendBTask.Result
    $t3Cts.Dispose()
    [void](Wait-BridgeIdle -TimeoutMs 5000)
    $t3Post = (Invoke-BridgeJson -Path '/api/status').Data

    $jobAShaOk = ($sinkA.Completed -and $sinkA.BytesReceived -eq $jobAPayload.Length -and $sinkA.Sha256 -eq $sendA.Sha256)
    $jobBShaOk = ($sinkB.Completed -and $sinkB.BytesReceived -eq $jobBPayload.Length -and $sinkB.Sha256 -eq $sendB.Sha256)
    $pjlEchoOk = ($sendA.ReplyText -eq $pjlExpected)
    $rxBytesDelta = [long]$t3Post.rx_bytes - [long]$t3Pre.rx_bytes
    $t3Pass = ($sendA.Completed -and $sendB.Completed -and ($t3Post.jobs - $t3Pre.jobs) -eq 2 -and $jobAShaOk -and $jobBShaOk -and $pjlEchoOk -and $rxBytesDelta -ge $pjlReplyBytes.Length)
    $report.test3_multijob_pjl = [ordered]@{
        pass = $t3Pass
        job_a_bytes = $sinkA.BytesReceived
        job_a_sha256_match = $jobAShaOk
        pjl_echo_match = $pjlEchoOk
        pjl_reply_len = if ($sendA.ReplyBytes) { $sendA.ReplyBytes.Length } else { 0 }
        esp_rx_bytes_delta = $rxBytesDelta
        job_b_bytes = $sinkB.BytesReceived
        job_b_sha256_match = $jobBShaOk
        jobs_delta = ([long]$t3Post.jobs - [long]$t3Pre.jobs)
    }
    Write-Output ("Test 3: jobA_sha={0}, jobB_sha={1}, pjl_echo={2} (rx_delta={3} B)" -f $jobAShaOk, $jobBShaOk, $pjlEchoOk, $rxBytesDelta)
    if (-not $t3Pass) {
        $failures.Add("Test 3 failed: jobA_sha=$jobAShaOk, jobB_sha=$jobBShaOk, pjl_echo=$pjlEchoOk, rx_delta=$rxBytesDelta")
    }

    if (-not $SkipCancelTest) {
        Write-Output "=== Test 4: Mid-Job Cancel (POST /api/cancel) & Post-Cancel Recovery ==="
        $cancelPayload = [Esp32BridgeBench]::GeneratePayload(1048576, 0x5001, $null)
        $cancelRelease = [System.Threading.ManualResetEventSlim]::new($false)
        $cancelCts = [System.Threading.CancellationTokenSource]::new()

        $cancelSinkTask = $bench.StartSinkSessionAsync($cancelRelease, 0, 8192, 15000, $null, 0, $cancelCts.Token)
        Assert-CheDockSink (Get-CheDockStatus $BridgeIp) $HostBindIp $SinkPort
        $cancelSendTask = [Esp32BridgeBench]::StartSendAsync($BridgeIp, 9100, $cancelPayload, 32768, 0, 2000, 6000)
        [void]$cancelSendTask.Wait(10000)
        $preCancel = (Invoke-BridgeJson -Path '/api/status').Data
        $wasActive = ($preCancel.printing -or $preCancel.draining -or [long]$preCancel.spool_used -gt 0)

        $cancelResp = Invoke-BridgeJson -Path '/api/cancel' -Method 'POST'
        $idleRes = Wait-BridgeIdle -TimeoutMs 4000
        $cancelRelease.Set()
        $cancelCts.Cancel()
        try { [void]$cancelSinkTask.Wait(3000) } catch { }
        $cancelRelease.Dispose()
        $cancelCts.Dispose()

        # Verify clean post-cancel recovery with a 128KB sanity job.
        $recPayload = [Esp32BridgeBench]::GeneratePayload(131072, 0x5002, $null)
        $recCts = [System.Threading.CancellationTokenSource]::new()
        $recSinkTask = $bench.StartSinkSessionAsync($null, 0, 16384, 10000, $null, 0, $recCts.Token)
        Assert-CheDockSink (Get-CheDockStatus $BridgeIp) $HostBindIp $SinkPort
        $recSendTask = [Esp32BridgeBench]::StartSendAsync($BridgeIp, 9100, $recPayload, 16384, 0, 2000, 5000)
        [void][System.Threading.Tasks.Task]::WaitAll(@($recSinkTask, $recSendTask), 12000)
        $recSink = $recSinkTask.Result
        $recSend = $recSendTask.Result
        $recCts.Dispose()
        [void](Wait-BridgeIdle -TimeoutMs 4000)

        $recOk = ($recSend.Completed -and $recSink.Completed -and $recSink.BytesReceived -eq $recPayload.Length -and $recSink.Sha256 -eq $recSend.Sha256)
        $t4Pass = ($wasActive -and $cancelResp.StatusCode -eq 200 -and $idleRes.idle -and $recOk)
        $report.test4_cancel_recovery = [ordered]@{
            pass = $t4Pass
            was_active_before_cancel = $wasActive
            spool_before_cancel = [long]$preCancel.spool_used
            cancel_clear_ms = $idleRes.elapsed_ms
            cleared_to_idle = $idleRes.idle
            post_cancel_sanity_sha256_match = $recOk
            post_cancel_sanity_bytes = $recSink.BytesReceived
        }
        Write-Output ("Test 4: pre_spool={0} B, cleared={1} ({2} ms), post_cancel_sha={3}" -f `
            $preCancel.spool_used, $idleRes.idle, $idleRes.elapsed_ms, $recOk)
        if (-not $t4Pass) {
            $failures.Add("Test 4 failed: was_active=$wasActive, cleared=$($idleRes.idle), recovery_sha=$recOk")
        }
    }

    if ($SoakJobs -gt 0) {
        Write-Output "=== Endurance: $SoakJobs x 2 MiB, concurrent telemetry, per-job SHA-256 ==="
        $start = (Invoke-BridgeJson -Path '/api/status').Data
        $watch = [Diagnostics.Stopwatch]::StartNew()
        $samples = 0
        $bytes = 0L
        $peakRender = 0
        $peakSpool = 0L
        $httpFailed = 0
        $completed = 0
        for ($i=0; $i -lt $SoakJobs; $i++) {
            $idle = Wait-BridgeIdle -TimeoutMs 5000
            if (!$idle.idle) { throw "Previous job still active before endurance job $i" }
            Assert-CheDockSink $idle.status $HostBindIp $SinkPort
            $cts = [Threading.CancellationTokenSource]::new()
            try {
                $data = [Esp32BridgeBench]::GeneratePayload(2097152, (0x7100 + $i), $null)
                $sinkTask = $bench.StartSinkSessionAsync($null, 0, 16384, 30000, $null, 0, $cts.Token)
                $sender = [Esp32BridgeBench]::StartSendAsync($BridgeIp, 9100, $data, 32768, 0, 2000, 15000)
                $jobTimer = [Diagnostics.Stopwatch]::StartNew()
                while (!$sinkTask.IsCompleted -or !$sender.IsCompleted) {
                    if ($jobTimer.Elapsed.TotalSeconds -gt 35) { throw "Endurance job $i timed out" }
                    try { $st = (Invoke-BridgeJson -Path '/api/status' -TimeoutSec 2).Data }
                    catch { $httpFailed++; continue }
                    Assert-CheDockSink $st $HostBindIp $SinkPort
                    $samples++
                    $peakRender = [math]::Max([int]$st.pet_max_render_ms, [int]$peakRender)
                    $peakSpool = [math]::Max([long]$st.spool_used, [long]$peakSpool)
                    Start-Sleep -Milliseconds 180
                }
                $sent = $sender.Result
                $got = $sinkTask.Result
                if (!$got.Completed -or !$sent.Completed -or $got.BytesReceived -ne $data.Length -or $sent.Sha256 -ne $got.Sha256) {
                    throw "Endurance job $i failed. Received $($got.BytesReceived) bytes. $($got.Error) $($sent.Error)"
                }
                $bytes += $got.BytesReceived
                $completed++
                if (($completed % 4) -eq 0 -or $completed -eq $SoakJobs) {
                    Write-Output "Endurance $completed/$SoakJobs, $($bytes / 1MB) MiB verified, $samples status replies, $httpFailed errors."
                }
            } finally { $cts.Cancel(); $cts.Dispose() }
        }
        $end = Wait-BridgeIdle -TimeoutMs 5000
        $count = $end.status.jobs - $start.jobs
        $pass = ($end.idle -and $count -eq $SoakJobs -and $httpFailed -eq 0 -and
            $end.status.job_errors -eq $start.job_errors -and $end.status.ncm_recoveries -eq $start.ncm_recoveries -and
            $end.status.ncm_rx_drops -eq $start.ncm_rx_drops -and $end.status.ncm_tx_drops -eq $start.ncm_tx_drops -and
            $end.status.dma_windows -gt $start.dma_windows -and !$end.status.display_errors)
        $report.endurance = [ordered]@{
            pass=$pass; jobs=$count; verified_jobs=$completed; bytes_checked=$bytes; elapsed_ms=$watch.ElapsedMilliseconds
            http_samples=$samples; http_errors=$httpFailed; max_render_ms=$peakRender; peak_spool=$peakSpool
            recoveries=($end.status.ncm_recoveries - $start.ncm_recoveries)
            tx_timeouts=($end.status.ncm_tx_timeouts - $start.ncm_tx_timeouts)
        }
        if (!$pass) { $failures.Add('Endurance: job boundary, HTTP or device telemetry failure') }
    }

    Write-Output "=== Phase 5: Post-Flight Heap & Drop Audit ==="
    Start-Sleep -Seconds 3
    $post = (Invoke-BridgeJson -Path '/api/status').Data
    $heapAtThreeSeconds = [long]$post.free_heap_internal
    $settleSeconds = 3
    # Preserve the fixed 3s sample, then check whether a TLS poll or pending
    # socket release settled before treating it as retained memory.
    while ($settleSeconds -lt 15 -and ([long]$pre.free_heap_internal - [long]$post.free_heap_internal) -gt $MaxHeapDriftBytes) {
        Start-Sleep -Seconds 1
        $settleSeconds++
        $post = (Invoke-BridgeJson -Path '/api/status').Data
    }
    $totalRxDrops = [long]$post.ncm_rx_drops - [long]$pre.ncm_rx_drops
    $totalTxDrops = [long]$post.ncm_tx_drops - [long]$pre.ncm_tx_drops
    $heapDrift = [long]$pre.free_heap_internal - [long]$post.free_heap_internal
    $report.postflight = [ordered]@{
        free_heap_internal_before = [long]$pre.free_heap_internal
        free_heap_internal_at_3s = $heapAtThreeSeconds
        settle_seconds = $settleSeconds
        free_heap_internal_after = [long]$post.free_heap_internal
        heap_drift_bytes = $heapDrift
        free_psram_after = [long]$post.free_psram
        total_ncm_rx_drops_delta = $totalRxDrops
        total_ncm_tx_drops_delta = $totalTxDrops
        pet_decode_errors = [long]$post.pet_decode_errors
        pet_max_render_ms = [long]$post.pet_max_render_ms
        jobs_completed_delta = ([long]$post.jobs - [long]$pre.jobs)
        job_errors_delta = ([long]$post.job_errors - [long]$pre.job_errors)
        display_errors = [long]$post.display_errors
        ncm_in_fail_delta = [long]$post.ncm_in_fail - [long]$pre.ncm_in_fail
        ncm_out_fail_delta = [long]$post.ncm_out_fail - [long]$pre.ncm_out_fail
        ncm_recoveries_delta = [long]$post.ncm_recoveries - [long]$pre.ncm_recoveries
    }
    Write-Output ("Post-flight: heap_before={0} B, heap_after={1} B (drift={2} B), total_drops=({3},{4}), pet_err={5}" -f `
        $pre.free_heap_internal, $post.free_heap_internal, $heapDrift, $totalRxDrops, $totalTxDrops, $post.pet_decode_errors)
    if ($totalRxDrops -ne 0 -or $totalTxDrops -ne 0) {
        $failures.Add("Non-zero NCM drops during benchmark: rx=$totalRxDrops, tx=$totalTxDrops")
    }
    if ($report.postflight.display_errors -or $report.postflight.job_errors_delta -or
        $report.postflight.ncm_in_fail_delta -or $report.postflight.ncm_out_fail_delta -or
        $report.postflight.ncm_recoveries_delta -or $post.uptime_s -lt $pre.uptime_s) {
        $failures.Add("A job, SPI or NCM transfer failed or the device restarted")
    }
    if ([long]$post.pet_decode_errors -ne 0) {
        $failures.Add("Pet decode errors during benchmark: $($post.pet_decode_errors)")
    }
    if ($heapDrift -gt $MaxHeapDriftBytes) {
        # TIME_WAIT TCP PCBs (~228 B each) clear after 2MSL; warn/fail only if drift exceeds threshold after short settle.
        $failures.Add("Internal heap drift ${heapDrift} B exceeded ${MaxHeapDriftBytes} B (note: check if lwIP TIME_WAIT PCBs clear after 2MSL)")
    }

    if ($failures.Count -eq 0) {
        $report.result = 'PASS'
    }
} finally {
    if ($overrideApplied) {
        try {
            $report.restore_ms = Restore-CheDockTarget $BridgeIp $HostBindIp $SinkPort $pre
            Write-Output "Original printer restored in $($report.restore_ms) ms."
        } catch {
            $report.result = 'FAIL'
            $failures.Add("Could not confirm restoration of live printer: $($_.Exception.Message)")
        }
    }
    if ($null -ne $bench) {
        $bench.Dispose()
    }
    $report.failures = $failures.ToArray()
    $jsonOut = $report | ConvertTo-Json -Depth 6
    [System.IO.File]::WriteAllText($OutJson, $jsonOut, [System.Text.UTF8Encoding]::new($false))
    Write-Output "Benchmark report written to $OutJson"
}

if ($failures.Count -gt 0) {
    throw ("Bridge benchmark FAILED:`n - " + ($failures -join "`n - "))
}
Write-Output 'PASS: All Print Bridge v9.0 paper-free benchmarks, SHA-256 checks, and concurrent Pet telemetry gates passed.'
