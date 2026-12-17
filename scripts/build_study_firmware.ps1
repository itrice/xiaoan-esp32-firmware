# Builds every study board variant and keeps each firmware in dist/.
#
# build/ can only hold the variant that was compiled last, so this script copies
# the merged image out after each build. dist/ is gitignored.
#
#   .\scripts\build_study_firmware.ps1
#   .\scripts\build_study_firmware.ps1 -Language en-US -WakeWord disabled
#
# Each build needs idf.py to capture cmake/ninja output through pipes; under a
# restricted sandbox that is denied (WinError 5), so run this from a normal
# terminal or with full access.

param(
    [string]$Language = 'zh-CN',
    [string]$WakeWord = 'nihaoxiaozhi',
    [string]$CustomWakeWord = 'ni hao xiao bu',
    [string]$CustomWakeWordDisplay = '你好小布',
    [string]$OutDir = 'dist',
    [string[]]$Only = @()
)

$ErrorActionPreference = 'Continue'

. (Join-Path $PSScriptRoot 'activate_idf.ps1')

$boards = @(
    @{ Dir = 'study-ai/study-s3-epaper75'; Name = 'study-epaper-75'; Note = '7.5in e-paper, breadboard audio' },
    @{ Dir = 'study-ai/study-s3-epaper75-simplex'; Name = 'study-epaper-75-simplex'; Note = '7.5in e-paper, existing TFT simplex audio'; WakeWord = 'custom' },
    @{ Dir = 'study-ai/study-s3-tft18';    Name = 'study-tft-18';    Note = '1.8in TFT fallback' },
    @{ Dir = 'study-ai/reterminal-e1001';  Name = 'reterminal-e1001'; Note = 'Seeed E1001, PDM mic + header amplifier' }
)

if ($Only.Count -gt 0) {
    $boards = $boards | Where-Object { $Only -contains $_.Name }
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$results = @()
$failed = @()

foreach ($board in $boards) {
    Write-Host ""
    Write-Host "=== $($board.Name)  ($($board.Note))" -ForegroundColor Cyan

    $started = Get-Date
    $boardWakeWord = if ($PSBoundParameters.ContainsKey('WakeWord') -or -not $board.ContainsKey('WakeWord')) {
        $WakeWord
    } else {
        $board.WakeWord
    }
    $buildArgs = @(
        $board.Dir,
        '--name', $board.Name,
        '--language', $Language,
        '--wake-word', $boardWakeWord
    )
    if ($boardWakeWord -eq 'custom') {
        $buildArgs += @(
            '--custom-wake-word', $CustomWakeWord,
            '--custom-wake-word-display', $CustomWakeWordDisplay
        )
    }
    & python (Join-Path $PSScriptRoot 'build.py') @buildArgs

    $merged = Join-Path (Get-Location) 'build\merged-binary.bin'
    if (-not (Test-Path $merged) -or (Get-Item $merged).LastWriteTime -lt $started) {
        Write-Host "!!! $($board.Name) produced no fresh image" -ForegroundColor Red
        $failed += $board.Name
        continue
    }

    $target = Join-Path $OutDir "$($board.Name).bin"
    Copy-Item $merged $target -Force
    $hash = (Get-FileHash $target -Algorithm SHA256).Hash
    $size = [math]::Round((Get-Item $target).Length / 1MB, 2)
    $results += [pscustomobject]@{ Name = $board.Name; MB = $size; Sha256 = $hash.Substring(0, 16); Path = $target }
    Write-Host "-> $target  ($size MB)" -ForegroundColor Green
}

Write-Host ""
if ($results.Count -gt 0) {
    $results | Format-Table Name, MB, Sha256, Path -AutoSize
}
if ($failed.Count -gt 0) {
    Write-Host "FAILED: $($failed -join ', ')" -ForegroundColor Red
    exit 1
}
Write-Host "All requested variants built." -ForegroundColor Green
