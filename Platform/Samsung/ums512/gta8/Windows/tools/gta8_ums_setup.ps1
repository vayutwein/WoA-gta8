# UMS session setup: install Windows agent (Run key + no UAC), stage driver + run script on ESP
$ErrorActionPreference = 'Continue'
$tools = $PSScriptRoot
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..\..\..\..')).Path
$out = Join-Path $repoRoot 'out'
$log = Join-Path $out 'gta8_ums_setup.log'
New-Item -ItemType Directory -Force -Path $out | Out-Null
"=== gta8_ums_setup $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') ===" | Set-Content -Path $log -Encoding UTF8
function L($m) { Add-Content -Path $log -Value ([string]$m) -Encoding UTF8 }

L '--- disks ---'
try {
  Get-Disk | Format-Table Number,FriendlyName,SerialNumber,Size,OperationalStatus | Out-String | ForEach-Object { L $_ }
} catch { L "Get-Disk failed: $($_.Exception.Message)" }
try {
  $d4 = Get-Disk -Number 4 -ErrorAction Stop
  L "disk4 serial=$($d4.SerialNumber) friendly=$($d4.FriendlyName)"
  if ($d4.SerialNumber -ne 'GTA8EMMC0001') { L 'ABORT: disk 4 is not GTA8EMMC0001'; exit 2 }
} catch { L "ABORT: disk 4 missing: $($_.Exception.Message)"; exit 2 }
try {
  Get-Partition -DiskNumber 4 | Format-Table PartitionNumber,DriveLetter,Size,Type | Out-String | ForEach-Object { L $_ }
} catch { L "Get-Partition failed: $($_.Exception.Message)" }

$esp = 'S:\'
$win = 'W:\'
if (-not (Test-Path "$esp\simpleinit.uefi.cfg")) {
  L "WARN: S:\simpleinit.uefi.cfg missing, trying mountvol S: /S"
  & mountvol.exe S: /S 2>&1 | ForEach-Object { L $_ }
}
if (-not (Test-Path "$esp\simpleinit.uefi.cfg")) { L 'ABORT: S: does not look like the gta8 ESP'; exit 2 }
if (-not (Test-Path "$win\Windows\System32\config\SOFTWARE")) { L 'ABORT: W: does not look like the gta8 Windows'; exit 2 }
L 'S: and W: verified'

# 1. Driver package + run script on ESP
$drvDst = "$esp\drivers\gta8himax"
try {
  New-Item -ItemType Directory -Force -Path $drvDst | Out-Null
  $src = Join-Path $repoRoot 'Platform\Samsung\ums512\gta8\Windows\gta8himax\signed'
  foreach ($f in 'gta8himax.sys', 'gta8himax.inf', 'gta8himax.cat', 'gta8_test.cer') {
    Copy-Item (Join-Path $src $f) (Join-Path $drvDst $f) -Force
    L "copied $f -> $drvDst ($((Get-Item (Join-Path $drvDst $f)).Length) bytes)"
  }
  Copy-Item (Join-Path $tools 'gta8_run.cmd') "$esp\gta8_run.cmd" -Force
  L "copied gta8_run.cmd -> S:\ ($((Get-Item "$esp\gta8_run.cmd").Length) bytes)"
} catch { L "ESP staging failed: $($_.Exception.Message)" }

# 2. Agent script on Windows
try {
  Copy-Item (Join-Path $tools 'gta8_agent.cmd') "$win\gta8_agent.cmd" -Force
  L "copied gta8_agent.cmd -> W:\ ($((Get-Item "$win\gta8_agent.cmd").Length) bytes)"
  Copy-Item (Join-Path $tools 'gta8_mount.ps1') "$win\gta8_mount.ps1" -Force
  L "copied gta8_mount.ps1 -> W:\ ($((Get-Item "$win\gta8_mount.ps1").Length) bytes)"
} catch { L "agent copy failed: $($_.Exception.Message)" }

# 3. Offline SOFTWARE hive edits
$sw = "$win\Windows\System32\config\SOFTWARE"
& reg.exe load 'HKLM\GTA8_SW' $sw 2>&1 | ForEach-Object { L $_ }
if ($LASTEXITCODE -ne 0) { L "ABORT: reg load SOFTWARE failed $LASTEXITCODE"; exit 3 }
try {
  # Run key (HKLM, all users)
  & reg.exe add 'HKLM\GTA8_SW\Microsoft\Windows\CurrentVersion\Run' /v Gta8Agent /t REG_SZ /d 'cmd.exe /c C:\gta8_agent.cmd' /f 2>&1 | ForEach-Object { L $_ }
  & reg.exe delete 'HKLM\GTA8_SW\Microsoft\Windows\CurrentVersion\RunOnce' /v Gta8ResetTest /f 2>&1 | ForEach-Object { L $_ }
  # Disable UAC so Run commands run elevated
  & reg.exe add 'HKLM\GTA8_SW\Microsoft\Windows\CurrentVersion\Policies\System' /v EnableLUA /t REG_DWORD /d 0 /f 2>&1 | ForEach-Object { L $_ }
  & reg.exe add 'HKLM\GTA8_SW\Microsoft\Windows\CurrentVersion\Policies\System' /v ConsentPromptBehaviorAdmin /t REG_DWORD /d 0 /f 2>&1 | ForEach-Object { L $_ }
  & reg.exe add 'HKLM\GTA8_SW\Microsoft\Windows\CurrentVersion\Policies\System' /v PromptOnSecureDesktop /t REG_DWORD /d 0 /f 2>&1 | ForEach-Object { L $_ }
  # Auto logon gta8 (empty password), persist every boot
  $wl = 'HKLM\GTA8_SW\Microsoft\Windows NT\CurrentVersion\Winlogon'
  & reg.exe add $wl /v AutoAdminLogon /t REG_SZ /d '1' /f 2>&1 | ForEach-Object { L $_ }
  & reg.exe add $wl /v ForceAutoLogon /t REG_SZ /d '1' /f 2>&1 | ForEach-Object { L $_ }
  & reg.exe add $wl /v DefaultUserName /t REG_SZ /d 'gta8' /f 2>&1 | ForEach-Object { L $_ }
  $wlKey = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('GTA8_SW\Microsoft\Windows NT\CurrentVersion\Winlogon', $true)
  if ($wlKey) {
    $wlKey.SetValue('DefaultPassword', '', [Microsoft.Win32.RegistryValueKind]::String)
    $wlKey.SetValue('DefaultDomainName', 'GTA8-WIN11', [Microsoft.Win32.RegistryValueKind]::String)
    $wlKey.Close()
    L 'DefaultPassword set to empty string via registry API'
  } else { L 'ERROR: cannot open Winlogon key for DefaultPassword' }
  & reg.exe add $wl /v DefaultDomainName /t REG_SZ /d 'GTA8-WIN11' /f 2>&1 | ForEach-Object { L $_ }
  & reg.exe delete $wl /v AutoLogonCount /f 2>&1 | ForEach-Object { L $_ }
  & reg.exe delete $wl /v AutoLogonSID /f 2>&1 | ForEach-Object { L $_ }
  L '--- verify Run ---'
  & reg.exe query 'HKLM\GTA8_SW\Microsoft\Windows\CurrentVersion\Run' 2>&1 | ForEach-Object { L $_ }
  L '--- verify Policies\System ---'
  & reg.exe query 'HKLM\GTA8_SW\Microsoft\Windows\CurrentVersion\Policies\System' /v EnableLUA 2>&1 | ForEach-Object { L $_ }
  L '--- verify Winlogon ---'
  & reg.exe query $wl 2>&1 | ForEach-Object { L $_ }
} finally {
  [gc]::Collect(); [gc]::WaitForPendingFinalizers()
  & reg.exe unload 'HKLM\GTA8_SW' 2>&1 | ForEach-Object { L $_ }
}

# 4. Pull a few interesting files back to host for inspection
foreach ($f in 'W:\gta8_reset_test.log', 'W:\gta8_agent.log', 'W:\gta8_touch.log', 'W:\Windows\System32\config\SYSTEM', 'W:\Windows\System32\config\SOFTWARE') {
  try {
    if ($f -like '*config*') { continue }
    $n = Split-Path $f -Leaf
    Copy-Item $f (Join-Path $out "ums_pull_$n") -Force
    L "pulled $f -> out\ums_pull_$n"
  } catch { L "pull failed $f : $($_.Exception.Message)" }
}
L 'UMS_SETUP_DONE'
exit 0
