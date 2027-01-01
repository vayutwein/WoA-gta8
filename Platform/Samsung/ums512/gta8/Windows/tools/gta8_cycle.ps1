param(
    [switch]$BuildWcn,
    [switch]$BuildSdio,
    [switch]$DeploySdio,
    [switch]$SkipPull,
    [switch]$NoDeploy,
    [switch]$LogsOnly,
    [string]$SetParam = '',
    [switch]$WaitLogs,
    [int]$WaitSec = 900
)

$ErrorActionPreference = 'Continue'
$OutputEncoding = [Console]::OutputEncoding = [Text.Encoding]::UTF8

$tools = $PSScriptRoot
$repo  = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..\..\..\..')).Path
$out   = Join-Path $repo 'out'
$images = Join-Path $repo 'images'
$logs  = Join-Path $out 'logs_sdio'
$serial = 'R9JT403T5PM'
$repoWsl = (& wsl.exe wslpath -a ($repo -replace '\\','/') 2>$null | Out-String).Trim()
if (-not $repoWsl) { $repoWsl = '/mnt/' + ($repo.Substring(0,1).ToLower()) + ($repo.Substring(2) -replace '\\','/') }
New-Item -ItemType Directory -Force -Path $out | Out-Null
if (-not (Test-Path $logs)) { New-Item -ItemType Directory -Force -Path $logs | Out-Null }

function Step($m) { Write-Host "`n== $m ==" -ForegroundColor Cyan }
function Ok($m)   { Write-Host "OK: $m" -ForegroundColor Green }
function Warn($m) { Write-Host "WARN: $m" -ForegroundColor Yellow }

function Get-AdbState {
    $o = & adb devices 2>&1 | Out-String
    if ($o -match 'recovery') { return 'recovery' }
    if ($o -match "`tdevice") { return 'device' }
    return 'none'
}

function Get-UmsDisk {
    Get-Disk -ErrorAction SilentlyContinue | Where-Object { $_.SerialNumber -eq 'GTA8EMMC0001' } | Select-Object -First 1
}

function Build-Driver([string]$name) {
    $drv  = Join-Path $repo "Platform/Samsung/ums512/gta8/Windows/gta8$name"
    $sh   = "$repoWsl/Platform/Samsung/ums512/gta8/Windows/gta8$name/build.sh"
    $sign = Join-Path $drv 'sign.ps1'
    Step "build gta8$name"
    & wsl.exe bash -lc "bash '$sh'" 2>&1 | ForEach-Object { Write-Host $_ }
    if ($LASTEXITCODE -ne 0) { Warn "build gta8$name failed rc=$LASTEXITCODE"; return $false }
    Step "sign gta8$name"
    & powershell -NoProfile -ExecutionPolicy Bypass -File $sign 2>&1 | ForEach-Object { Write-Host $_ }
    if ($LASTEXITCODE -ne 0) { Warn "sign gta8$name failed rc=$LASTEXITCODE"; return $false }
    Ok "built+signed gta8$name"
    return $true
}

function Pull-And-Decode {
    if ((Get-AdbState) -ne 'recovery') { Warn 'pull skipped: adb is not in recovery'; return }
    Step 'pull logs from TWRP ESP + decode'
    & adb -s $serial shell 'mkdir -p /mnt/esp; mount -t vfat /dev/block/mmcblk0p53 /mnt/esp 2>/dev/null; ls -l /mnt/esp/logs/gta8_diag.log /mnt/esp/logs/gta8_run.log /mnt/esp/logs/gta8_agent.log /mnt/esp/gta8_diag.log 2>&1' 2>&1 | ForEach-Object { Write-Host $_ }
    $baseDir = '/mnt/esp/logs'
    $chk = & adb -s $serial shell 'ls /mnt/esp/logs/gta8_diag.log 2>/dev/null' 2>&1 | Out-String
    if ($chk -notmatch 'gta8_diag\.log') { $baseDir = '/mnt/esp' }
    $maxN = 0
    Get-ChildItem $logs -Filter 'gta8_diag*.log' -ErrorAction SilentlyContinue | ForEach-Object {
        if ($_.Name -match '^gta8_diag(\d+)\.log$') {
            $v = [int]$Matches[1]
            if ($v -gt $maxN) { $maxN = $v }
        }
    }
    $n = $maxN + 1
    $pulled = $false
    foreach ($base in @('gta8_diag', 'gta8_run', 'gta8_agent')) {
        $local = Join-Path $logs ("{0}{1}.log" -f $base, $n)
        if (Test-Path $local) { Remove-Item $local -Force -ErrorAction SilentlyContinue }
        & adb -s $serial pull "$baseDir/$base.log" $local 2>&1 | Out-Null
        if (Test-Path $local) {
            Write-Host ("pulled {0} ({1} bytes)" -f $local, (Get-Item $local).Length)
            if ($base -eq 'gta8_diag') { $pulled = $true }
        } else {
            Write-Host "missing $baseDir/$base.log"
        }
    }
    if (-not $pulled) { Warn 'no gta8_diag.log on ESP'; return }
    $wslLog = "$repoWsl/out/logs_sdio/gta8_diag$n.log"
    $decoder = "$repoWsl/Platform/Samsung/ums512/gta8/Windows/tools/decode_sdio_log.py"
    & wsl.exe python3 "$decoder" "$wslLog" 2>&1 | ForEach-Object { Write-Host $_ }
}

function Wait-Ums([int]$timeoutSec = 45) {
    for ($i = 0; $i -lt $timeoutSec; $i++) {
        $d = Get-UmsDisk
        if ($d) {
            $v = Get-Volume -DriveLetter W -ErrorAction SilentlyContinue
            if ($v) { return $true }
        }
        Start-Sleep -Seconds 1
    }
    return $false
}

function Run-Elevated([string]$script, [string]$logFile, [string]$doneMarker, [int]$timeoutSec = 300) {
    Remove-Item $logFile -ErrorAction SilentlyContinue
    & 'C:\Windows\System32\sudo.exe' -N powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $tools $script) 2>&1 | Out-Null
    $esc = [regex]::Escape($doneMarker)
    for ($i = 0; $i -lt $timeoutSec; $i += 2) {
        if ((Test-Path $logFile) -and ((Get-Content $logFile -Raw -ErrorAction SilentlyContinue) -match $esc)) { return $true }
        Start-Sleep -Seconds 2
    }
    return $false
}

function Set-OfflineParams([string]$spec) {
    $pf = Join-Path $tools 'ums_params.txt'
    $lines = @()
    foreach ($part in ($spec -split '[,;]')) {
        $t = $part.Trim()
        if ($t -ne '') { $lines += $t }
    }
    Set-Content -Path $pf -Value $lines -Encoding ASCII
    $log = Join-Path $out 'gta8_ums_set_params.log'
    Remove-Item $log -ErrorAction SilentlyContinue
    & 'C:\Windows\System32\sudo.exe' -N powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $tools 'gta8_ums_set_params.ps1') 2>&1 | Out-Null
    $esc = [regex]::Escape('UMS_SET_PARAMS_DONE')
    for ($i = 0; $i -lt 60; $i += 2) {
        if ((Test-Path $log) -and ((Get-Content $log -Raw -ErrorAction SilentlyContinue) -match $esc)) { break }
        Start-Sleep -Seconds 2
    }
    if (Test-Path $log) {
        Get-Content $log | Where-Object { $_ -match '^set |^active |UMS_SET_PARAMS_DONE' } | ForEach-Object { Write-Host "  $_" }
    }
}

function Show-DeploySummary([string]$tag) {
    $log = Join-Path $out "gta8_ums_offline_driver_$tag.log"
    if (Test-Path $log) {
        Get-Content $log | Where-Object { $_ -match 'dism_rc=|gta8.*\.sys sha256|gta8.*\.cat sha256|published:|UMS_OFFLINE' } | ForEach-Object { Write-Host "  $_" }
    }
    $dlog = Join-Path $out "gta8_ums_${tag}_deploy.log"
    if (Test-Path $dlog) {
        Get-Content $dlog | Where-Object { $_ -match 'RAWFLASH|New image|rawflash_exit' } | ForEach-Object { Write-Host "  $_" }
    }
}

if ($BuildWcn)  { if (-not (Build-Driver 'wcn'))  { exit 1 } }
if ($BuildSdio) { if (-not (Build-Driver 'sdio')) { exit 1 } }

if ($LogsOnly) {
    Pull-And-Decode
    exit 0
}

$ums = Get-UmsDisk
$adb = Get-AdbState
if ($ums) { $state = 'ums' }
elseif ($adb -in @('recovery', 'device')) { $state = 'twrp' }
else { $state = 'none' }

Write-Host "state: $state"

if ($state -eq 'none') {
    Warn 'tablet not visible (not in TWRP/adb and not in UMS).'
    Write-Host 'Boot TWRP on the tablet and run this script again.'
    exit 2
}

if ($state -eq 'twrp') {
    if (-not $SkipPull) { Pull-And-Decode }

    Step 'stage UMS boot image + flash p37'
    & adb -s $serial push (Join-Path $images 'boot-pmos-ums.img') /tmp/boot-pmos-ums.img 2>&1 | Out-Null
    & adb -s $serial push (Join-Path $tools 'twrp_flash_ums.sh') /tmp/twrp_flash_ums.sh 2>&1 | Out-Null
    $fout = & adb -s $serial shell 'sh /tmp/twrp_flash_ums.sh' 2>&1 | Out-String
    Write-Host $fout.Trim()
    if ($fout -notmatch 'after:') { Warn 'flash output incomplete, continuing anyway' }
    & adb -s $serial reboot 2>&1 | Out-Null
    Step 'waiting for UMS disk GTA8EMMC0001'
    if (-not (Wait-Ums 50)) { Warn 'UMS disk did not appear'; exit 3 }
    Ok 'UMS visible'
    $state = 'ums'
}

if ($state -eq 'ums' -and -not $NoDeploy) {
    Step 'deploy gta8wcn (DISM offline + rawflash boot-gta8)'
    if (-not (Run-Elevated 'gta8_ums_wcn_deploy.ps1' (Join-Path $out 'gta8_ums_wcn_deploy.log') 'UMS_WCN_DEPLOY_DONE' 300)) {
        Warn 'gta8wcn deploy did not finish'
        if (Test-Path (Join-Path $out 'gta8_ums_wcn_deploy.log')) { Get-Content (Join-Path $out 'gta8_ums_wcn_deploy.log') -Tail 15 | ForEach-Object { Write-Host "  $_" } }
        exit 4
    }
    Ok 'gta8wcn deployed (autorun/boot-gta8 flashed)'
    Show-DeploySummary 'wcn'

    if ($DeploySdio) {
        Step 'deploy gta8sdio (DISM offline + rawflash boot-gta8)'
        if (-not (Run-Elevated 'gta8_ums_sdio_deploy.ps1' (Join-Path $out 'gta8_ums_sdio_deploy.log') 'UMS_SDIO_DEPLOY_DONE' 300)) {
            Warn 'gta8sdio deploy did not finish'; exit 5
        }
        Ok 'gta8sdio deployed'
        Show-DeploySummary 'sdio'
    }
}

if ($state -eq 'ums' -and $NoDeploy) {
    Step 'flash boot-gta8.img only (no driver reinstall)'
    if (-not (Run-Elevated 'gta8_ums_flash_boot.ps1' (Join-Path $out 'gta8_ums_flash_boot.log') 'UMS_FLASH_BOOT_DONE' 240)) {
        Warn 'rawflash boot-gta8 did not finish'; exit 5
    }
    Get-Content (Join-Path $out 'gta8_ums_flash_boot.log') | Where-Object { $_ -match 'RAWFLASH|New image|rawflash_exit' } | ForEach-Object { Write-Host "  $_" }
    Ok 'boot-gta8 flashed'
}

if ($state -eq 'ums' -and $SetParam -ne '') {
    Step "set offline gta8wcn Parameters: $SetParam"
    Set-OfflineParams $SetParam
    Ok 'offline parameters updated'
}

if ($WaitLogs) {
    Step "waiting for TWRP adb (up to $WaitSec s) - reboot tablet to Windows, test, then to TWRP"
    $seen = $false
    for ($i = 0; $i -lt $WaitSec; $i += 2) {
        if ((Get-AdbState) -eq 'recovery') { $seen = $true; break }
        if (($i % 30) -eq 0) { Write-Host ("  waiting... {0}s" -f $i) }
        Start-Sleep -Seconds 2
    }
    if (-not $seen) { Warn 'TWRP adb did not appear before timeout'; exit 6 }
    Start-Sleep -Seconds 2
    Pull-And-Decode
    exit 0
}

Write-Host ''
Write-Host '============================================================' -ForegroundColor Green
Write-Host 'NEXT on tablet: reboot to Windows, wait 2-3 minutes, then reboot to TWRP.' -ForegroundColor Green
Write-Host 'Then run this script again (or use -WaitLogs): it pulls+decodes logs and prepares the next UMS pass.' -ForegroundColor Green
Write-Host '============================================================' -ForegroundColor Green
