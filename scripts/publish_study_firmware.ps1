# Publish the study firmware to the shared folder with the build's version in
# the name, and keep SHA256SUMS.txt in sync.
#
# The version is stamped by scripts/build.py from the board config.json
# "version" (for example "0.1.0") plus the build time, so two builds never
# overwrite each other and it is always clear which firmware is on a board.
#
#   .\scripts\publish_study_firmware.ps1                  # all study variants
#   .\scripts\publish_study_firmware.ps1 -Only study-tft-18
#   .\scripts\publish_study_firmware.ps1 -Dest D:\esp32-bin
param(
    [string]$Dest = '\\192.168.1.66\Extend\WorkingExtend\esp32-bin',
    [string]$Language = 'zh-CN',
    [string]$WakeWord = 'nihaoxiaozhi',
    [string]$CustomWakeWord = 'ni hao xiao bu',
    [string]$CustomWakeWordDisplay = '你好小布',
    [string[]]$Only = @()
)

$ErrorActionPreference = 'Stop'
# The IDF environment is expected to be active already (or activated by the
# caller). scripts/activate_idf.ps1 is only a convenience for the old Windows
# toolchain and is skipped when its paths do not exist.
$activate = Join-Path $PSScriptRoot 'activate_idf.ps1'
if (Test-Path $activate) {
    try { . $activate } catch { Write-Host "activate_idf.ps1 skipped: $($_.Exception.Message)" -ForegroundColor Yellow }
}

$boards = @(
    @{ Dir = 'study-ai/study-s3-tft18';     Name = 'study-tft-18' },
    @{ Dir = 'study-ai/study-s3-epaper75';  Name = 'study-epaper-75' },
    @{ Dir = 'study-ai/study-s3-epaper75-simplex'; Name = 'study-epaper-75-simplex'; WakeWord = 'custom' },
    @{ Dir = 'study-ai/reterminal-e1001';   Name = 'reterminal-e1001' }
)
if ($Only.Count -gt 0) {
    $boards = $boards | Where-Object { $Only -contains $_.Name }
}

New-Item -ItemType Directory -Force -Path $Dest | Out-Null

foreach ($board in $boards) {
    Write-Host ""
    Write-Host "=== $($board.Name)" -ForegroundColor Cyan
    $boardWakeWord = if ($PSBoundParameters.ContainsKey('WakeWord') -or -not $board.ContainsKey('WakeWord')) {
        $WakeWord
    } else {
        $board.WakeWord
    }
    $buildArgs = @(
        $board.Dir,
        '--name', $board.Name,
        '--language', $Language,
        '--wake-word', $boardWakeWord,
        '--artifacts', $Dest
    )
    if ($boardWakeWord -eq 'custom') {
        $buildArgs += @(
            '--custom-wake-word', $CustomWakeWord,
            '--custom-wake-word-display', $CustomWakeWordDisplay
        )
    }
    & python (Join-Path $PSScriptRoot 'build.py') @buildArgs
    if ($LASTEXITCODE -ne 0) { throw "build failed for $($board.Name)" }
}

# Regenerate the checksum file from every versioned image present.
$images = Get-ChildItem $Dest -Filter '*_v*_*.bin' | Sort-Object Name
$lines = foreach ($image in $images) {
    $hash = (Get-FileHash $image.FullName -Algorithm SHA256).Hash.ToLower()
    "$hash  $($image.Name)"
}
[System.IO.File]::WriteAllLines((Join-Path $Dest 'SHA256SUMS.txt'), $lines)
Write-Host ""
Write-Host "Published to ${Dest}:" -ForegroundColor Green
$images | ForEach-Object { Write-Host "  $($_.Name)" }
