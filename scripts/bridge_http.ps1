# Direct HTTP for the USB NIC. Do not send local control requests through a system proxy.
function Invoke-CheDockHttp {
    param([string]$BridgeIp, [string]$Path, [string]$Method = 'GET',
          [object]$Body = $null, [int]$TimeoutSec = 5)
    $ErrorActionPreference = 'Stop'
    $request = [System.Net.HttpWebRequest]::Create("http://$BridgeIp$Path")
    $request.Proxy = $null
    $request.KeepAlive = $false
    $request.AllowAutoRedirect = $false
    $request.Accept = 'application/json'
    $request.Method = $Method
    $request.Timeout = $request.ReadWriteTimeout = $TimeoutSec * 1000
    if ($Method -eq 'POST') {
        $request.ServicePoint.Expect100Continue = $false
        $request.ContentLength = 0
        if ($null -ne $Body) {
            $payload = [Text.Encoding]::UTF8.GetBytes(($Body | ConvertTo-Json -Compress))
            $request.ContentType = 'application/json'
            $request.ContentLength = $payload.Length
            $stream = $request.GetRequestStream()
            try { $stream.Write($payload, 0, $payload.Length) } finally { $stream.Dispose() }
        }
    }
    $response = $request.GetResponse()
    try {
        if ([int]$response.StatusCode -ne 200) { throw "HTTP $([int]$response.StatusCode) on $Path" }
        $reader = [IO.StreamReader]::new($response.GetResponseStream(), [Text.Encoding]::UTF8)
        try { return $reader.ReadToEnd() } finally { $reader.Dispose() }
    } finally { $response.Dispose() }
}

function Get-CheDockStatus {
    param([string]$BridgeIp)
    Invoke-CheDockHttp $BridgeIp '/api/status' | ConvertFrom-Json
}

# Windows can change the default to the last queue used even without Set-Printer.
function Restore-CheDockDefaultPrinter {
    param($Before, [string]$QueueName)
    if (!$Before -or $Before.Name -eq $QueueName) { return }
    $now = Get-CimInstance Win32_Printer -Filter 'Default = TRUE'
    if ($now.Name -eq $Before.Name) { return }
    if ($now -and $now.Name -ne $QueueName) {
        throw 'Another default printer was selected during the test. Leaving it untouched.'
    }
    $result = Invoke-CimMethod -InputObject $Before -MethodName SetDefaultPrinter
    if ($result.ReturnValue -ne 0 -or (Get-CimInstance Win32_Printer -Filter 'Default = TRUE').Name -ne $Before.Name) {
        throw 'Could not restore the previous default printer.'
    }
    Write-Host "Restored previous Windows default: $($Before.Name)"
}

function Assert-CheDockIdle {
    param($Status)
    if (-not $Status.usb_up -or $Status.printing -or $Status.draining -or $Status.ipp_active -or
        $Status.spool_used -or $Status.spool_queued_jobs -or $Status.raw_connected) {
        throw 'CheDock is busy or disconnected. No test or configuration change was started.'
    }
}

function Assert-CheDockSink {
    param($Status, [string]$HostBindIp, [int]$SinkPort)
    if ($Status.printer_method -ne 'override' -or $Status.printer_ip -ne $HostBindIp -or
        $Status.printer_port -ne $SinkPort) {
        throw 'The paper-free sink is not selected. Aborting before sending any more test data.'
    }
}

function Restore-CheDockTarget {
    param([string]$BridgeIp, [string]$HostBindIp, [int]$SinkPort, $Previous)
    $current = Get-CheDockStatus $BridgeIp
    Assert-CheDockSink $current $HostBindIp $SinkPort
    if ($current.printing -or $current.ipp_active -or $current.raw_connected -or $current.spool_queued_jobs) {
        $null = Invoke-CheDockHttp $BridgeIp '/api/cancel' POST
        Assert-CheDockIdle (Get-CheDockStatus $BridgeIp)
    }
    $timer = [Diagnostics.Stopwatch]::StartNew()
    if ($Previous.printer_method -eq 'override') {
        $null = Invoke-CheDockHttp $BridgeIp '/api/printer' POST @{
            ip=$Previous.printer_ip; port=$Previous.printer_port; persist=$false
        }
    } else {
        $null = Invoke-CheDockHttp $BridgeIp '/api/rescan' POST
    }
    do {
        $now = Get-CheDockStatus $BridgeIp
        if ($now.printer_found -and $now.printer_ip -eq $Previous.printer_ip -and
            $now.printer_port -eq $Previous.printer_port -and
            ($Previous.printer_method -eq 'override' -or $now.printer_method -ne 'override')) {
            return $timer.ElapsedMilliseconds
        }
        if (-not $Previous.printer_found -and $now.printer_method -ne 'override') {
            return $timer.ElapsedMilliseconds
        }
        Start-Sleep -Milliseconds 200
    } while ($timer.ElapsedMilliseconds -lt 15000)
    throw 'Could not confirm restoration of the original printer. Check /api/status.'
}
