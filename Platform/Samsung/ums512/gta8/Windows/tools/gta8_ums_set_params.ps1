$ErrorActionPreference = 'Continue'
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..\..\..\..')).Path
$outDir = Join-Path $repoRoot 'out'
if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }
$log = Join-Path $outDir 'gta8_ums_set_params.log'
$pf  = Join-Path $PSScriptRoot 'ums_params.txt'
function L($m) { Add-Content -Path $log -Value ([string]$m) -Encoding UTF8 }
"=== gta8_ums_set_params $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') ===" | Set-Content -Path $log -Encoding UTF8

$d4 = Get-Disk -Number 4 -ErrorAction SilentlyContinue
L "disk4 serial=$($d4.SerialNumber)"
if (-not $d4 -or $d4.SerialNumber -ne 'GTA8EMMC0001') { L 'ABORT: disk 4 is not GTA8EMMC0001'; exit 2 }
if (-not (Test-Path 'W:\Windows\System32\config\SYSTEM')) { L 'ABORT: SYSTEM hive not found'; exit 2 }
if (-not (Test-Path $pf)) { L "ABORT: params file missing $pf"; exit 2 }

$pairs = @()
$spairs = @()
foreach ($line in Get-Content $pf) {
    $t = $line.Trim()
    if ($t -eq '' -or $t.StartsWith('#')) { continue }
    $i = $t.IndexOf('=')
    if ($i -lt 1) { continue }
    $n = $t.Substring(0, $i).Trim()
    $v = $t.Substring($i + 1).Trim()
    if ($n -notmatch '^[A-Za-z0-9_]+$') { L "skip bad name: $n"; continue }
    if ($v.StartsWith('str:')) {
        $spairs += @($n, $v.Substring(4))
        continue
    }
    $num = 0u
    if ($v -match '^0x[0-9A-Fa-f]+$') { $num = [Convert]::ToUInt32($v.Substring(2), 16) }
    elseif ($v -match '^-?[0-9]+$') { $num = [uint32]([int64]$v -band 0xffffffff) }
    else { L "skip bad value for $n : $v"; continue }
    $pairs += @($n, $num)
}
L ("params: " + (($pairs | ForEach-Object { $_ }) -join ' ') + " strings: " + (($spairs | ForEach-Object { $_ }) -join ' '))
if ($pairs.Count -eq 0 -and $spairs.Count -eq 0) { L 'no valid params'; L 'UMS_SET_PARAMS_DONE'; exit 0 }

& reg.exe unload HKLM\GTA8PAR 2>&1 | Out-Null
$o = & reg.exe load HKLM\GTA8PAR 'W:\Windows\System32\config\SYSTEM' 2>&1
$o | ForEach-Object { L $_ }
if ($LASTEXITCODE -ne 0) { L 'ABORT: reg load failed'; L 'UMS_SET_PARAMS_DONE'; exit 2 }

$cur = 1
$q = & reg.exe query 'HKLM\GTA8PAR\Select' /v Current 2>&1
foreach ($line in $q) {
    if ($line -match 'Current\s+REG_DWORD\s+0x([0-9A-Fa-f]+)') { $cur = [Convert]::ToInt32($Matches[1], 16) }
}
$cs = 'ControlSet{0:D3}' -f $cur
L "active control set: $cs"
$key = "HKLM\GTA8PAR\$cs\Services\gta8wcn\Parameters"
for ($i = 0; $i -lt $pairs.Count; $i += 2) {
    $n = $pairs[$i]
    $v = $pairs[$i + 1]
    $out = & reg.exe add $key /v $n /t REG_DWORD /d $v /f 2>&1
    L ("set {0}={1} -> {2}" -f $n, $v, (($out | Out-String).Trim()))
}
for ($i = 0; $i -lt $spairs.Count; $i += 2) {
    $n = $spairs[$i]
    $v = $spairs[$i + 1]
    $out = & reg.exe add $key /v $n /t REG_SZ /d $v /f 2>&1
    L ("set {0}={1} -> {2}" -f $n, ('*' * [Math]::Min($v.Length, 8)), (($out | Out-String).Trim()))
}
$out = & reg.exe query $key 2>&1
$out | ForEach-Object { L $_ }
& reg.exe unload HKLM\GTA8PAR 2>&1 | ForEach-Object { L $_ }
L 'UMS_SET_PARAMS_DONE'
exit 0
