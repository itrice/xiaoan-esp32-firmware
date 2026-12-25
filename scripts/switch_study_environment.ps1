# Switch one test ESP32 between the dev and prod Agent profiles over the
# UART console exposed by CONFIG_STUDY_M1_ENV_SWITCH=y.
#
#   .\scripts\switch_study_environment.ps1 -Port COM7 -Environment status
#   .\scripts\switch_study_environment.ps1 -Port COM7 -Environment dev
#   .\scripts\switch_study_environment.ps1 -Port COM7 -Environment prod
#
# The command output never contains device tokens. Opening the port can reset
# the board, so the script waits for the console prompt before sending anything.

param(
    [Parameter(Mandatory = $true)]
    [string]$Port,
    [Parameter(Mandatory = $true)]
    [ValidateSet('status', 'dev', 'prod')]
    [string]$Environment,
    [int]$Baud = 115200,
    [int]$BootWaitSeconds = 12,
    [int]$ReadSeconds = 4
)

$ErrorActionPreference = 'Stop'

function Get-SerialText([System.IO.Ports.SerialPort]$serial) {
    $text = ''
    try {
        $count = $serial.BytesToRead
        if ($count -gt 0) {
            $text = $serial.ReadExisting()
        }
    } catch {
        # A reboot can briefly make the handle unreadable; the caller will
        # report the timeout if the port never becomes usable again.
    }
    return $text
}

$serial = New-Object System.IO.Ports.SerialPort $Port, $Baud, 'None', 8, 'One'
$serial.Encoding = [System.Text.Encoding]::ASCII
$serial.ReadTimeout = 250
$serial.WriteTimeout = 1000
$serial.DtrEnable = $false
$serial.RtsEnable = $false

try {
    $serial.Open()
    $serial.DiscardInBuffer()

    $probe = ''
    $promptDeadline = (Get-Date).AddSeconds($BootWaitSeconds)
    while ((Get-Date) -lt $promptDeadline -and $probe -notmatch 'xiaoan>') {
        try {
            $serial.Write("`r`n")
        } catch {
            # Ignore while the board is resetting.
        }
        Start-Sleep -Milliseconds 300
        $probe += Get-SerialText $serial
    }
    if ($probe -notmatch 'xiaoan>') {
        throw (
            "environment console prompt not found on $Port after " +
            "$BootWaitSeconds seconds. Check that the test firmware is flashed, " +
            "the port is the board's UART console, and no monitor holds the port."
        )
    }

    $serial.DiscardInBuffer()
    $serial.Write("env $Environment`r`n")

    $response = ''
    $readDeadline = (Get-Date).AddSeconds($ReadSeconds)
    $confirmationPattern = if ($Environment -eq 'status') {
        'paired='
    } else {
        "(?:environment to|already using) $Environment"
    }
    while ((Get-Date) -lt $readDeadline -and $response -notmatch $confirmationPattern) {
        Start-Sleep -Milliseconds 150
        $chunk = Get-SerialText $serial
        if ($chunk) {
            $response += $chunk
        }
    }

    if ($response.Length -gt 0) {
        Write-Host $response.TrimEnd()
    }

    if ($response -notmatch $confirmationPattern) {
        throw (
            "device did not confirm '$Environment' within $ReadSeconds seconds. " +
            'Use scripts/serial_capture.ps1 to inspect the boot log.'
        )
    }
} finally {
    if ($null -ne $serial) {
        try {
            if ($serial.IsOpen) {
                $serial.Close()
            }
        } catch {
        }
        try {
            $serial.Dispose()
        } catch {
        }
    }
}
