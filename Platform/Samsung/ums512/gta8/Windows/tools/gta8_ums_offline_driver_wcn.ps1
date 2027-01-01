$ErrorActionPreference = 'Continue'
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..\..\..\..')).Path
$outDir = Join-Path $repoRoot 'out'
if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }
$log = Join-Path $outDir 'gta8_ums_offline_driver_wcn.log'
function L($m) { Add-Content -Path $log -Value ([string]$m) -Encoding UTF8 }
"=== gta8_ums_offline_driver_wcn $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') ===" | Set-Content -Path $log -Encoding UTF8
$d4 = Get-Disk -Number 4 -ErrorAction SilentlyContinue
L "disk4 serial=$($d4.SerialNumber) friendly=$($d4.FriendlyName)"
if (-not $d4 -or $d4.SerialNumber -ne 'GTA8EMMC0001') { L 'ABORT: disk 4 is not GTA8EMMC0001'; exit 2 }
if (-not (Test-Path 'W:\Windows\System32\config\SOFTWARE')) { L 'ABORT: W: not mounted'; exit 2 }

$srcDir = Join-Path $repoRoot 'Platform\Samsung\ums512\gta8\Windows\gta8wcn\signed'
$inf = Join-Path $srcDir 'gta8wcn.inf'
if (-not (Test-Path $inf)) { L "ABORT: INF missing $inf"; exit 2 }
L "INF: $inf"
Get-ChildItem $srcDir | ForEach-Object { L ("file {0} {1} bytes sha256 {2}" -f $_.Name, $_.Length, (Get-FileHash $_.FullName -Algorithm SHA256).Hash) }

# Find published oem*.inf for gta8wcn
$oems = @()
Get-ChildItem 'W:\Windows\INF\oem*.inf' -ErrorAction SilentlyContinue | ForEach-Object {
  $c = Get-Content $_.FullName -Raw -ErrorAction SilentlyContinue
  if ($c -match 'gta8wcn') { $oems += $_.Name; L "found published inf: $($_.Name)" }
}
foreach ($oem in $oems) {
  L "--- dism remove $oem ---"
  $out = & dism.exe /English /Image:W:\ /Remove-Driver /Driver:$oem /LogLevel:3 2>&1
  $rc = $LASTEXITCODE
  $out | ForEach-Object { L $_ }
  L "remove_rc=$rc"
}

L '--- cleanup leftover driverstore / drivers ---'
$found = Get-ChildItem 'W:\Windows\System32\DriverStore\FileRepository' -Filter 'gta8wcn.inf_*' -ErrorAction SilentlyContinue
if ($found) {
  $found | ForEach-Object { L "removing leftover $($_.FullName)"; Remove-Item $_.FullName -Recurse -Force -ErrorAction SilentlyContinue }
} else { L 'no leftover gta8wcn driverstore folder' }
foreach ($f in @('gta8wcn.sys','gta8wcnflt.sys')) {
  $p = "W:\Windows\System32\drivers\$f"
  if (Test-Path $p) { L "removing stale $p"; Remove-Item $p -Force -ErrorAction SilentlyContinue }
}

L '--- clean old service/enum keys from offline SYSTEM hive ---'
$syshive = 'W:\Windows\System32\config\SYSTEM'
& reg.exe unload HKLM\GTA8SYS *> $null
$o = & reg.exe load HKLM\GTA8SYS $syshive 2>&1
$o | ForEach-Object { L $_ }
if ($LASTEXITCODE -eq 0) {
  $sets = @()
  $q = & reg.exe query 'HKLM\GTA8SYS' 2>&1
  foreach ($line in $q) {
    if ($line -match 'HKEY_LOCAL_MACHINE\\GTA8SYS\\(ControlSet\d+)') { $sets += $Matches[1] }
  }
  foreach ($cs in $sets) {
    foreach ($k in @('Services\gta8wcn','Services\gta8wcnflt','Enum\SD\VID_0000&PID_0000')) {
      $p = "HKLM\GTA8SYS\$cs\$k"
      $o = & reg.exe delete $p /f 2>&1
      $o | ForEach-Object { L ("del $p : " + $_) }
    }
  }
  $o = & reg.exe unload HKLM\GTA8SYS 2>&1
  $o | ForEach-Object { L $_ }
} else {
  L 'WARN: could not load offline SYSTEM hive'
}

L '--- copy firmware ---'
$fwSrc = Join-Path $outDir 'firmware\wcnmodem.bin'
$fwDstDir = 'W:\Windows\System32\drivers\gcn'
if (-not (Test-Path $fwSrc)) { L "ABORT: firmware missing $fwSrc"; exit 2 }
New-Item -ItemType Directory -Force -Path $fwDstDir | Out-Null
$fwDst = Join-Path $fwDstDir 'wcnmodem.bin'
Copy-Item $fwSrc $fwDst -Force
$f1 = Get-Item $fwSrc; $f2 = Get-Item $fwDst
L ("firmware src {0} bytes sha256 {1}" -f $f1.Length, (Get-FileHash $fwSrc -Algorithm SHA256).Hash)
L ("firmware dst {0} bytes sha256 {1}" -f $f2.Length, (Get-FileHash $fwDst -Algorithm SHA256).Hash)

L '--- dism add-driver ---'
$out = & dism.exe /English /Image:W:\ /Add-Driver /Driver:$inf /ForceUnsigned /LogLevel:3 2>&1
$rc = $LASTEXITCODE
$out | ForEach-Object { L $_ }
L "dism_rc=$rc"

L '--- driverstore ---'
$found = Get-ChildItem 'W:\Windows\System32\DriverStore\FileRepository' -Filter 'gta8wcn.inf_*' -ErrorAction SilentlyContinue
if ($found) {
  $found | ForEach-Object {
    L "DriverStore: $($_.FullName)"
    Get-ChildItem $_.FullName | ForEach-Object { L ("  {0} {1} bytes" -f $_.Name, $_.Length) }
    foreach ($n in @('gta8wcn.sys','gta8wcnflt.sys','gta8wcn.cat')) {
      $p = Join-Path $_.FullName $n
      if (Test-Path $p) { L ("  {0} sha256 {1}" -f $n, (Get-FileHash $p -Algorithm SHA256).Hash) }
    }
  }
} else { L 'WARN: no gta8wcn.inf_* in offline DriverStore' }

L '--- published infs ---'
Get-ChildItem 'W:\Windows\INF\oem*.inf' -ErrorAction SilentlyContinue | ForEach-Object {
  $c = Get-Content $_.FullName -Raw -ErrorAction SilentlyContinue
  if ($c -match 'gta8wcn') { L "published: $($_.Name)" }
}

L '--- verify system32 drivers ---'
foreach ($f in @('gta8sdio.sys','gta8wcn.sys','gta8wcnflt.sys','sdport.sys','sdbus.sys')) {
  $p = "W:\Windows\System32\drivers\$f"
  if (Test-Path $p) { L ("present {0} {1} bytes sha256 {2}" -f $f, (Get-Item $p).Length, (Get-FileHash $p -Algorithm SHA256).Hash) } else { L "MISSING $f" }
}
foreach ($pat in @('gta8sdio.inf_*','c_sdhost.inf_*','sdbus.inf_*','sdstor.inf_*')) {
  $g = Get-ChildItem 'W:\Windows\System32\DriverStore\FileRepository' -Filter $pat -ErrorAction SilentlyContinue
  if ($g) { $g | ForEach-Object { L "driverstore has $($_.Name)" } } else { L "WARN driverstore missing $pat" }
}
L 'UMS_OFFLINE_DRIVER_WCN_DONE'
exit 0

