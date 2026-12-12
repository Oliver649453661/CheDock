param(
    [string]$Port = '',
    [int]$TimeoutSeconds = 380,
    [switch]$AllowOfflineBalance,
    [int]$ExpectedTransitionSteps = 12,
    [int]$MinTransitionElapsedMs = 150,
    [int]$MaxTransitionElapsedMs = 320,
    [int]$MaxTransitionStepMs = 8,
    [int]$MaxRenderMs = 20,
    [switch]$ForceDtrRts,
    [switch]$NoDtrRts
)

$ErrorActionPreference = 'Stop'

function Resolve-DeviceSerialPort {
    param([string]$RequestedPort)
    $serialPorts = @(Get-CimInstance Win32_SerialPort -ErrorAction SilentlyContinue)
    if (-not $serialPorts) {
        $serialPorts = @(Get-WmiObject Win32_SerialPort -ErrorAction SilentlyContinue)
    }
    if ($RequestedPort) {
        $hit = $serialPorts | Where-Object { $_.DeviceID -ieq $RequestedPort } | Select-Object -First 1
        $isUsbCdc = [bool]($hit -and $hit.PNPDeviceID -match 'VID_303A')
        return [PSCustomObject]@{ Port = $RequestedPort; IsUsbCdc = $isUsbCdc; PnpId = if ($hit) { $hit.PNPDeviceID } else { '' } }
    }
    $cdc = $serialPorts | Where-Object { $_.PNPDeviceID -match 'VID_303A&PID_4006' } | Select-Object -First 1
    if ($cdc) {
        return [PSCustomObject]@{ Port = $cdc.DeviceID; IsUsbCdc = $true; PnpId = $cdc.PNPDeviceID }
    }
    $uart = $serialPorts | Where-Object { $_.PNPDeviceID -match 'VID_1A86|VID_10C4|VID_0403' } | Select-Object -First 1
    if ($uart) {
        return [PSCustomObject]@{ Port = $uart.DeviceID; IsUsbCdc = $false; PnpId = $uart.PNPDeviceID }
    }
    return [PSCustomObject]@{ Port = 'COM4'; IsUsbCdc = $false; PnpId = '' }
}

function Parse-StatusLine {
    param([string]$Line)
    $m = [regex]::Match($Line, '^\[status\]\s+id=(\S+)\s+frame=(\d+)/(\d+)\s+balance=(\S+)\s+wifi=(-?\d+)\s+ip=(\S+)\s+prn=([^\s(]+)\(([^)]*)\)\s+jobs=(\d+)\s+ncm_rx=(\d+)/(\d+)\s+ncm_tx=(\d+)/(\d+)\s+heap=(\d+)(?:\s+psram=(\d+))?(?:\s+max_render=(\d+))?\s+errors=(\d+)')
    if (-not $m.Success) { return $null }
    return [ordered]@{
        id = $m.Groups[1].Value
        frame = [int]$m.Groups[2].Value
        total_frames = [int]$m.Groups[3].Value
        balance = $m.Groups[4].Value
        wifi = [int]$m.Groups[5].Value
        ip = $m.Groups[6].Value
        printer_ip = $m.Groups[7].Value
        printer_method = $m.Groups[8].Value
        jobs = [long]$m.Groups[9].Value
        ncm_rx_pkts = [long]$m.Groups[10].Value
        ncm_rx_drops = [long]$m.Groups[11].Value
        ncm_tx_pkts = [long]$m.Groups[12].Value
        ncm_tx_drops = [long]$m.Groups[13].Value
        heap_internal = [long]$m.Groups[14].Value
        psram_free = if ($m.Groups[15].Success) { [long]$m.Groups[15].Value } else { -1L }
        max_render_ms = if ($m.Groups[16].Success) { [int]$m.Groups[16].Value } else { -1 }
        errors = [long]$m.Groups[17].Value
    }
}

function Parse-PerfLine {
    param([string]$Line)
    if ($Line -notmatch '^\[perf\]\s+') { return $null }
    $obj = [ordered]@{}
    foreach ($m in [regex]::Matches($Line, '([a-zA-Z0-9_]+)=(-?\d+)')) {
        $obj[$m.Groups[1].Value] = [long]$m.Groups[2].Value
    }
    if ($obj.Count -eq 0) { return $null }
    return $obj
}

. (Join-Path $PSScriptRoot 'bridge_http.ps1')
$repoRoot = Split-Path -Parent $PSScriptRoot
$logDir = Join-Path $repoRoot '.build'
New-Item -ItemType Directory -Path $logDir -Force | Out-Null
$expected = Get-Content -LiteralPath (Join-Path $repoRoot 'generated\asset-report.json') -Raw -Encoding UTF8 | ConvertFrom-Json

$resolved = Resolve-DeviceSerialPort -RequestedPort $Port
$Port = $resolved.Port
$useDtrRts = $resolved.IsUsbCdc
if ($ForceDtrRts) { $useDtrRts = $true }
if ($NoDtrRts) { $useDtrRts = $false }

Write-Output ("Connecting to {0} (usb_cdc={1}, dtr_rts={2}, allow_offline_balance={3})" -f $Port, $resolved.IsUsbCdc, $useDtrRts, [bool]$AllowOfflineBalance)

$lines = [System.Collections.Generic.List[string]]::new()
$cycles = [System.Collections.Generic.List[object]]::new()
$transitions = [System.Collections.Generic.List[object]]::new()
$testStarted = $false
$done = $false
$balanceSeen = $false
$balanceState = 'unknown'
$preStatus = $null
$postStatus = $null
$prePerf = $null
$postPerf = $null

$buildId = $null
if ($resolved.IsUsbCdc) {
    try { $buildId = (Get-CheDockStatus '172.31.247.1').build_id }
    catch { Write-Warning 'USB status is unavailable. Recording serial-only validation.' }
}
$devicePort = [System.IO.Ports.SerialPort]::new($Port, 115200)
$devicePort.DtrEnable = $useDtrRts
$devicePort.RtsEnable = $useDtrRts
$devicePort.ReadTimeout = 250
$devicePort.NewLine = "`n"
$timer = [System.Diagnostics.Stopwatch]::StartNew()

try {
    $devicePort.Open()
    # Allow TinyUSB CDC SET_CONTROL_LINE_STATE (DTR+RTS) to settle before sending commands.
    Start-Sleep -Milliseconds 200
    $devicePort.DiscardInBuffer()
    $devicePort.Write("?`n")
    Start-Sleep -Milliseconds 120
    $devicePort.Write("?V`n")
    Start-Sleep -Milliseconds 120
    $devicePort.Write("T`n")

    while ($timer.Elapsed.TotalSeconds -lt $TimeoutSeconds -and !$done) {
        try { $line = $devicePort.ReadLine().Trim() }
        catch [System.TimeoutException] { continue }
        if (-not $line) { continue }
        $lines.Add($line)
        Write-Output $line

        if ($line -match '\[error\]|Guru Meditation|panic|Brownout|stack overflow|abort\(|assert failed|Task watchdog|\[test\] cancelled') {
            throw "Device validation failed: $line"
        }
        if ($line -eq '[balance] updated') {
            $balanceSeen = $true
            $balanceState = 'ready'
        }
        if ($line -match '^\[status\]') {
            $parsedStatus = Parse-StatusLine -Line $line
            if ($parsedStatus) {
                if ($null -eq $preStatus) { $preStatus = $parsedStatus }
                $postStatus = $parsedStatus
                $balanceState = $parsedStatus.balance
                if ($parsedStatus.balance -eq 'ready') { $balanceSeen = $true }
            } elseif ($line -match 'balance=ready') {
                $balanceSeen = $true
                $balanceState = 'ready'
            }
        }
        if ($line -match '^\[perf\]') {
            $parsedPerf = Parse-PerfLine -Line $line
            if ($parsedPerf) {
                if ($null -eq $prePerf) { $prePerf = $parsedPerf }
                $postPerf = $parsedPerf
            }
        }
        if ($line -eq '[test] begin actions=30') {
            $testStarted = $true
            continue
        }
        if ($testStarted -and $line -match '^\[transition\] index=(\d+) steps=(\d+) elapsed=(\d+) max_step=(\d+)') {
            $index = [int]$Matches[1]; $steps = [int]$Matches[2]
            $elapsed = [int]$Matches[3]; $maxStep = [int]$Matches[4]
            if ($index -ne $transitions.Count -or $index -ne $cycles.Count -or
                $steps -ne $ExpectedTransitionSteps -or
                $elapsed -lt $MinTransitionElapsedMs -or $elapsed -gt $MaxTransitionElapsedMs -or
                $maxStep -gt $MaxTransitionStepMs) {
                throw "Incorrect transition sequence/timing (expected steps=$ExpectedTransitionSteps, elapsed=${MinTransitionElapsedMs}..${MaxTransitionElapsedMs}ms, max_step<=${MaxTransitionStepMs}ms): $line"
            }
            $transitions.Add([PSCustomObject]@{ index=$index; steps=$steps; elapsed_ms=$elapsed; max_step_ms=$maxStep })
        }
        if ($testStarted -and $line -match '^\[cycle\] index=(\d+) id=(\w+) rendered=(\d+)/(\d+) elapsed=(\d+) target=(\d+) max_render=(\d+) errors=(\d+)') {
            $index = [int]$Matches[1]; $id = $Matches[2]
            $rendered = [int]$Matches[3]; $total = [int]$Matches[4]
            $elapsed = [int]$Matches[5]; $target = [int]$Matches[6]
            $maxRender = [int]$Matches[7]; $errors = [int]$Matches[8]
            if ($index -ne $cycles.Count -or $index -ge 30) { throw "Unexpected sequence: $line" }
            $action = $expected.actions[$index]
            if ($id -ne $action.id -or $rendered -ne $action.frames -or $total -ne $action.frames -or $errors -ne 0) {
                throw "Incomplete/corrupt action: $line"
            }
            if ($target -ne $action.duration_ms -or $elapsed -lt $target -or $elapsed -gt $target + 1500) {
                throw "Incorrect playback duration: $line"
            }
            if ($maxRender -gt $MaxRenderMs) {
                throw "Frame renderer exceeded v9.0 budget (${MaxRenderMs}ms): $line"
            }
            $cycles.Add([PSCustomObject]@{ index=$index; id=$id; rendered=$rendered; total=$total; elapsed_ms=$elapsed; target_ms=$target; max_render_ms=$maxRender; errors=$errors })
        }
        if ($line -eq '[test] complete actions=30 errors=0') {
            if (!$testStarted -or $cycles.Count -ne 30 -or $transitions.Count -ne 30) {
                throw "Device reported completion without 30 verified actions ($($cycles.Count)) and transitions ($($transitions.Count))"
            }
            $done = $true
        }
    }

    if (!$done) { throw 'Timed out before all 30 complete actions were verified' }

    # Let the last transfer complete and the next transition publish its counters.
    Start-Sleep -Milliseconds 350
    $devicePort.Write("?`n?V`n")
    $postSw = [System.Diagnostics.Stopwatch]::StartNew()
    $gotPostStatus = $false
    $gotPostPerf = $false
    while ($postSw.ElapsedMilliseconds -lt 1500 -and (-not $gotPostStatus -or -not $gotPostPerf)) {
        try { $line = $devicePort.ReadLine().Trim() }
        catch [System.TimeoutException] { continue }
        if (-not $line) { continue }
        $lines.Add($line)
        Write-Output $line
        if ($line -match '^\[status\]') {
            $parsedStatus = Parse-StatusLine -Line $line
            if ($parsedStatus) {
                $postStatus = $parsedStatus
                $gotPostStatus = $true
                $balanceState = $parsedStatus.balance
                if ($parsedStatus.balance -eq 'ready') { $balanceSeen = $true }
            }
        }
        if ($line -match '^\[perf\]') {
            $parsedPerf = Parse-PerfLine -Line $line
            if ($parsedPerf) {
                $postPerf = $parsedPerf
                $gotPostPerf = $true
            }
        }
    }

    if (!$preStatus -or !$prePerf -or !$gotPostStatus -or !$gotPostPerf) {
        throw 'Missing serial telemetry at the start or end of the test.'
    }
    if (!$postPerf.mmap -or !$postPerf.psram -or $postPerf.spi_errors -or $postStatus.errors -or
        $postStatus.ncm_rx_drops -ne $preStatus.ncm_rx_drops -or
        $postStatus.ncm_tx_drops -ne $preStatus.ncm_tx_drops) {
        throw 'DMA / PSRAM / decoder or NCM telemetry failed. See validation log.'
    }
    # Each transition step sends the full 128x148 frame. Frame 1 onward
    # uses the action crop. Count returned pixel transactions, not decode calls.
    $minSplits = 0
    $minWindows = 0
    foreach ($action in $expected.actions) {
        $cropBytes = [int]$action.crop_box[2] * [int]$action.crop_box[3] * 2
        $minSplits += $ExpectedTransitionSteps
        if ($cropBytes -gt 32764) { $minSplits += [int]$action.frames - 1 }
        $minWindows += $ExpectedTransitionSteps + [int]$action.frames - 1
    }
    $minWindows += $minSplits
    $windows = $postPerf.dma_windows - $prePerf.dma_windows
    $splits = $postPerf.dma_splits - $prePerf.dma_splits
    if ($windows -lt $minWindows -or $splits -lt $minSplits) {
        throw "Missing DMA completions. Windows $windows/$minWindows, split transfers $splits/$minSplits."
    }
    if (!$balanceSeen -and !$AllowOfflineBalance) {
        throw "All animations passed, but balance display was never ready (state=$balanceState; pass -AllowOfflineBalance on offline lab Wi-Fi)"
    }

    $cycleArr = $cycles.ToArray()
    $transArr = $transitions.ToArray()
    $peakRenderMs = ($cycleArr | Measure-Object -Property max_render_ms -Maximum).Maximum
    $peakStepMs = ($transArr | Measure-Object -Property max_step_ms -Maximum).Maximum
    $minTransElapsed = ($transArr | Measure-Object -Property elapsed_ms -Minimum).Minimum
    $maxTransElapsed = ($transArr | Measure-Object -Property elapsed_ms -Maximum).Maximum

    $record = [ordered]@{
        port = $Port
        usb_cdc = $resolved.IsUsbCdc
        revision = '1.0.1-split-dma'
        build_id = $buildId
        result = 'PASS'
        actions = $cycles.Count
        dma_windows_minimum = $minWindows
        dma_windows_completed = $windows
        dma_splits_minimum = $minSplits
        dma_splits_completed = $splits
        rendered_frames = ($cycleArr | Measure-Object -Property rendered -Sum).Sum
        balance_ready = $balanceSeen
        balance_state = $balanceState
        allow_offline_balance = [bool]$AllowOfflineBalance
        max_render_ms_peak = $peakRenderMs
        max_transition_step_ms_peak = $peakStepMs
        transition_elapsed_min_ms = $minTransElapsed
        transition_elapsed_max_ms = $maxTransElapsed
        pre_status = $preStatus
        post_status = $postStatus
        pre_perf = $prePerf
        post_perf = $postPerf
        cycles = $cycleArr
        transitions = $transArr
        camera_scale = $expected.camera_scale
        target_anchor = $expected.target_anchor
        screen_y = $expected.screen_y
        asset_pack_sha256 = $expected.pack_sha256
    } | ConvertTo-Json -Depth 6

    # Write without a BOM so the record stays parseable by any strict JSON reader.
    [System.IO.File]::WriteAllText((Join-Path $logDir 'device-validation-v9_0.json'), $record, [System.Text.UTF8Encoding]::new($false))
    Write-Output ("PASS: 30 actions, 3600 frames, 30 transitions ({0} steps, {1}-{2}ms, max_step={3}ms), max_render={4}ms, 0 errors, balance={5}." -f `
        $ExpectedTransitionSteps, $minTransElapsed, $maxTransElapsed, $peakStepMs, $peakRenderMs, $(if ($balanceSeen) { 'ready' } else { "offline($balanceState)" }))
} finally {
    if ($devicePort.IsOpen) { $devicePort.Close() }
    $devicePort.Dispose()
    [System.IO.File]::WriteAllLines((Join-Path $logDir 'device-validation-v9_0.log'), $lines.ToArray(), [System.Text.UTF8Encoding]::new($false))
}
