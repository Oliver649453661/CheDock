param(
    [switch]$Upload,
    [switch]$FirmwareOnly,
    [switch]$RebuildAssets,
    [string]$Port = 'COM6',
    [string]$Cli = '',
    [string]$Python = 'python'
)
$ErrorActionPreference = 'Stop'
$fqbn = 'esp32:esp32:esp32s3:FlashSize=16M,FlashMode=qio,PSRAM=opi,PartitionScheme=custom,USBMode=default,CDCOnBoot=default'
$buildPath = Join-Path $PSScriptRoot '.build'
$assetPath = Join-Path $PSScriptRoot 'generated\pet-assets.bin'
if (!$Cli) {
    if ($env:ARDUINO_CLI) { $Cli = $env:ARDUINO_CLI }
    else {
        $command = Get-Command arduino-cli -ErrorAction SilentlyContinue
        if ($command) { $Cli = $command.Source }
        else {
            $candidates = @(
                (Join-Path $env:LOCALAPPDATA 'Programs\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe'),
                (Join-Path $env:ProgramFiles 'Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe'),
                'D:\ESP_IDE\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe'
            )
            $Cli = $candidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
        }
    }
}
if (!$Cli -or !(Test-Path -LiteralPath $Cli)) { throw 'Arduino CLI not found. Add it to PATH, set ARDUINO_CLI, or pass -Cli with its absolute path.' }
$secrets = Join-Path $PSScriptRoot 'secrets.h'
if (!(Test-Path -LiteralPath $secrets)) {
    Copy-Item (Join-Path $PSScriptRoot 'secrets.example.h') $secrets
    Write-Warning 'secrets.h created from secrets.example.h. Animations will run, but WiFi, Print Bridge, and DeepSeek balance stay disabled until you fill in real credentials.'
}
if ($RebuildAssets -or !(Test-Path -LiteralPath $assetPath) -or !(Test-Path -LiteralPath (Join-Path $PSScriptRoot 'src\pet\pet_assets.h'))) {
    & $Python -X utf8 (Join-Path $PSScriptRoot 'scripts\build_pet_assets.py')
    if ($LASTEXITCODE -ne 0) { throw "Asset build failed: $LASTEXITCODE" }
}
if ((Get-Item -LiteralPath $assetPath).Length -gt 15073280) { throw 'Animation pack exceeds its Flash partition' }

# Arduino requires the sketch folder to be named after the main .ino. Stage root files and src/ if renamed (e.g. CheDock-main).
$sketchName = 'CheDock'
$sketchDir = $PSScriptRoot
if ((Split-Path -Leaf $PSScriptRoot) -ne $sketchName) {
    $sketchDir = Join-Path (Join-Path ([System.IO.Path]::GetTempPath()) 'CheDock_stage') $sketchName
    if (Test-Path -LiteralPath $sketchDir) { Remove-Item -LiteralPath $sketchDir -Recurse -Force }
    New-Item -ItemType Directory -Path $sketchDir -Force | Out-Null
    foreach ($ext in '*.ino', '*.h', '*.c', '*.cpp') {
        $files = Get-ChildItem -LiteralPath $PSScriptRoot -Filter $ext -File -ErrorAction SilentlyContinue
        if ($files) { Copy-Item -Path $files.FullName -Destination $sketchDir -Force }
    }
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'src') -Destination $sketchDir -Recurse -Force
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'partitions.csv') -Destination $sketchDir -Force
    Write-Host "Sketch folder is '$((Split-Path -Leaf $PSScriptRoot))'; staged a copy at $sketchDir for the compiler."
}

$cliArgs = @()
$ideConfig = Join-Path $env:USERPROFILE '.arduinoIDE\arduino-cli.yaml'
if (!$env:ARDUINO_CONFIG_FILE -and (Test-Path -LiteralPath $ideConfig)) {
    $cliArgs += @('--config-file', $ideConfig)
}
$compileArgs = @()
$docLibs = Join-Path $env:USERPROFILE 'Documents\Arduino\libraries'
if (Test-Path -LiteralPath $docLibs) {
    $compileArgs += @('--libraries', $docLibs)
}

& $Cli @cliArgs compile @compileArgs --fqbn $fqbn --build-property 'upload.maximum_size=1572864' --build-path $buildPath $sketchDir
if ($LASTEXITCODE -ne 0) { throw "Compile failed: $LASTEXITCODE" }

if ($Upload) {
    if ($FirmwareOnly) {
        Write-Host "Uploading firmware/bootloader/partitions only to $Port (keeping existing pet_assets at 0x190000)..."
        & $Cli @cliArgs upload --port $Port --fqbn $fqbn --input-dir $buildPath $sketchDir
    } else {
        # Upload firmware, partition table, and 15 MB animations in one esptool transaction/reset.
        & $Cli @cliArgs upload --port $Port --fqbn $fqbn --input-dir $buildPath --upload-property "upload.extra_flags=0x190000 `"$assetPath`"" $sketchDir
    }
    if ($LASTEXITCODE -ne 0) { throw "Upload failed: $LASTEXITCODE" }
}
