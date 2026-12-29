# Serial capture that survives the device rebooting.
#
# A panic or watchdog reset re-enumerates the ESP32-S3 USB serial port, so a
# single open() goes silent forever. This script reopens the port whenever the
# handle is lost and marks the gap, so the panic text printed just before the
# reset is kept and the following boot is captured too.
#
# The device can also yank the port away mid-read, which surfaces as an
# arbitrary .NET exception ("Incorrect function") rather than a clean timeout,
# so every read is guarded and the whole outer loop is retried instead of
# letting one bad read kill the capture.
#
#   .\scripts\serial_capture.ps1 -Port COM3 -Minutes 20
#   .\scripts\serial_capture.ps1 -Port COM3 -Out dist\serial-capture.log
#
# Lines are printed to the console immediately and appended to the log file.
# Relative output paths are resolved against the current PowerShell directory,
# so the file is always created where the caller expects it.

param(
    [string]$Port = 'COM3',
    [ValidateRange(0, 1440)]
    [int]$Minutes = 20,
    [string]$Out = 'dist\serial-capture.log',
    [int]$Baud = 115200
)

$ErrorActionPreference = 'Stop'

try {
    [Console]::OutputEncoding = [System.Text.Encoding]::UTF8
} catch {
    # Some non-interactive hosts do not expose a configurable console.
}

if ([string]::IsNullOrWhiteSpace($Out)) {
    $Out = 'dist\serial-capture.log'
}
if (-not [System.IO.Path]::IsPathRooted($Out)) {
    $Out = [System.IO.Path]::Combine((Get-Location).ProviderPath, $Out)
}
$Out = [System.IO.Path]::GetFullPath($Out)

$dir = Split-Path -Parent $Out
if ($dir -and -not (Test-Path -LiteralPath $dir)) {
    try {
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
    } catch {
        $fallback = [System.IO.Path]::GetFullPath(
            (Join-Path (Split-Path -Parent $PSScriptRoot) 'dist\serial-capture.log')
        )
        Write-Host "无法创建目录 $dir，改用 $fallback" -ForegroundColor Yellow
        $Out = $fallback
        $dir = Split-Path -Parent $Out
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
    }
}

$script:OutPath = $Out
$script:Utf8NoBom = New-Object System.Text.UTF8Encoding($false)
$script:writeFailureReported = $false

function Write-Log([string]$text) {
    Write-Host $text
    try {
        [System.IO.File]::AppendAllText(
            $script:OutPath,
            $text + "`r`n",
            $script:Utf8NoBom
        )
    } catch {
        if (-not $script:writeFailureReported) {
            $script:writeFailureReported = $true
            Write-Host "日志写入失败：$($_.Exception.Message)" -ForegroundColor Red
        }
    }
}

$deadline = (Get-Date).AddMinutes($Minutes)
# A previous run's file is kept as .1 so one capture never mixes boots/sessions.
if (Test-Path -LiteralPath $Out) {
    Move-Item -LiteralPath $Out -Destination ($Out + '.1') -Force
}
try {
    [System.IO.File]::WriteAllText($Out, '', $script:Utf8NoBom)
} catch {
    throw "无法创建串口日志文件 ${Out}: $($_.Exception.Message)"
}

Write-Host "串口日志文件：$Out" -ForegroundColor Cyan
Write-Log "=== capture start $(Get-Date -Format o) port=$Port ==="

$reconnects = 0
while ((Get-Date) -lt $deadline) {
    $sp = $null
    try {
        $sp = New-Object System.IO.Ports.SerialPort $Port, $Baud, 'None', 8, 'One'
        # SerialPort defaults to ASCII, which turns every UTF-8 Chinese log
        # line into '?'. Select UTF-8 before opening the port.
        $sp.Encoding = [System.Text.Encoding]::UTF8
        $sp.ReadTimeout = 500
        $sp.Open()
        $reconnects++
        Write-Log "--- port open #$reconnects $(Get-Date -Format o) ---"

        while ((Get-Date) -lt $deadline) {
            try {
                $line = $sp.ReadLine()
                if ($line) { Write-Log $line.TrimEnd() }
            } catch [System.TimeoutException] {
                # No data this window; keep waiting.
            } catch {
                # "Incorrect function": the device re-enumerated mid-read.
                Write-Log "--- read failed: $($_.Exception.Message) $(Get-Date -Format o) ---"
                break
            }
        }
    } catch {
        Write-Log "--- port lost: $($_.Exception.Message) $(Get-Date -Format o) ---"
    } finally {
        if ($sp -ne $null) {
            try { if ($sp.IsOpen) { $sp.Close() } } catch {}
            try { $sp.Dispose() } catch {}
        }
    }
    Start-Sleep -Milliseconds 900
}

Write-Log "=== capture end $(Get-Date -Format o) reconnects=$reconnects ==="
