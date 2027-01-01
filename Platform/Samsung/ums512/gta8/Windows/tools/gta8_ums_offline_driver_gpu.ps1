$ErrorActionPreference = 'Continue'
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..\..\..\..')).Path
$outDir = Join-Path $repoRoot 'out'
if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }
$log = Join-Path $outDir 'gta8_ums_offline_driver_gpu.log'
function L($m) { Add-Content -Path $log -Value ([string]$m) -Encoding UTF8 }
"=== gta8_ums_offline_driver_gpu $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') ===" | Set-Content -Path $log -Encoding UTF8
$d4 = Get-Disk -Number 4 -ErrorAction SilentlyContinue
L "disk4 serial=$($d4.SerialNumber) friendly=$($d4.FriendlyName)"
if (-not $d4 -or $d4.SerialNumber -ne 'GTA8EMMC0001') { L 'ABORT: disk 4 is not GTA8EMMC0001'; exit 2 }
if (-not (Test-Path 'W:\Windows\System32\config\SOFTWARE')) { L 'ABORT: W: not mounted'; exit 2 }

$srcDir = Join-Path $repoRoot 'Platform\Samsung\ums512\gta8\Windows\gta8gpu\signed'
$inf = Join-Path $srcDir 'gta8gpu.inf'
if (-not (Test-Path $inf)) { L "ABORT: INF missing $inf"; exit 2 }
L "INF: $inf"
Get-ChildItem $srcDir | ForEach-Object { L ("file {0} {1} bytes sha256 {2}" -f $_.Name, $_.Length, (Get-FileHash $_.FullName -Algorithm SHA256).Hash) }

# Find and remove published oem*.inf for gta8gpu
$oems = @()
Get-ChildItem 'W:\Windows\INF\oem*.inf' -ErrorAction SilentlyContinue | ForEach-Object {
  $c = Get-Content $_.FullName -Raw -ErrorAction SilentlyContinue
  if ($c -match 'gta8gpu\.sys|Gta8Gpu_Inst') { $oems += $_.Name; L "found published inf: $($_.Name)" }
}
foreach ($oem in $oems) {
  L "--- dism remove $oem ---"
  $out = & dism.exe /English /Image:W:\ /Remove-Driver /Driver:$oem /LogLevel:3 2>&1
  $rc = $LASTEXITCODE
  $out | ForEach-Object { L $_ }
  L "remove_rc=$rc"
}

L '--- cleanup leftover driverstore ---'
$found = Get-ChildItem 'W:\Windows\System32\DriverStore\FileRepository' -Filter 'gta8gpu.inf_*' -ErrorAction SilentlyContinue
if ($found) {
  $found | ForEach-Object { L "removing leftover $($_.FullName)"; Remove-Item $_.FullName -Recurse -Force -ErrorAction SilentlyContinue }
} else { L 'no leftover gta8gpu driverstore folder' }

Get-ChildItem 'W:\Windows\INF\oem*.inf' -ErrorAction SilentlyContinue | ForEach-Object {
  $c = Get-Content $_.FullName -Raw -ErrorAction SilentlyContinue
  if ($c -match 'gta8gpu\.sys|Gta8Gpu_Inst') { L "removing stale published $($_.Name)"; Remove-Item $_.FullName -Force -ErrorAction SilentlyContinue }
}

L '--- dism add-driver ---'
$out = & dism.exe /English /Image:W:\ /Add-Driver /Driver:$inf /ForceUnsigned /LogLevel:3 2>&1
$rc = $LASTEXITCODE
$out | ForEach-Object { L $_ }
L "dism_rc=$rc"

L '--- copy system32 driver ---'
$sysDst = 'W:\Windows\System32\drivers\gta8gpu.sys'
# The existing driver file is TrustedInstaller-owned; grant Administrators
# modify rights offline before overwriting it.
& takeown.exe /F $sysDst *> $null
& icacls.exe $sysDst /grant '*S-1-5-32-544:F' *> $null
Copy-Item (Join-Path $srcDir 'gta8gpu.sys') $sysDst -Force
L ("system32 gta8gpu.sys {0} bytes sha256 {1}" -f (Get-Item $sysDst).Length, (Get-FileHash $sysDst -Algorithm SHA256).Hash)

L '--- driverstore ---'
$found = Get-ChildItem 'W:\Windows\System32\DriverStore\FileRepository' -Filter 'gta8gpu.inf_*' -ErrorAction SilentlyContinue
if ($found) {
  $found | ForEach-Object {
    L "DriverStore: $($_.FullName)"
    Get-ChildItem $_.FullName | ForEach-Object { L ("  {0} {1} bytes" -f $_.Name, $_.Length) }
    foreach ($n in @('gta8gpu.sys','gta8gpu.cat','gta8gpu.inf')) {
      $p = Join-Path $_.FullName $n
      if (Test-Path $p) { L ("  {0} sha256 {1}" -f $n, (Get-FileHash $p -Algorithm SHA256).Hash) }
    }
  }
} else { L 'WARN: no gta8gpu.inf_* in offline DriverStore' }

L '--- published infs ---'
Get-ChildItem 'W:\Windows\INF\oem*.inf' -ErrorAction SilentlyContinue | ForEach-Object {
  $c = Get-Content $_.FullName -Raw -ErrorAction SilentlyContinue
  if ($c -match 'gta8gpu') { L "published: $($_.Name)" }
}
L 'UMS_OFFLINE_DRIVER_GPU_DONE'
exit 0
