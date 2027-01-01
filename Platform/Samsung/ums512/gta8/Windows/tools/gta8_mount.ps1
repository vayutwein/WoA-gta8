$ErrorActionPreference = 'Continue'
"=== gta8_mount $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') ==="
$mountDir = 'C:\esp'
if (-not (Test-Path $mountDir)) { New-Item -ItemType Directory -Path $mountDir -Force | Out-Null }
$guid = '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}'
$esp = Get-Partition | Where-Object { $_.GptType -eq $guid } | Select-Object -First 1
if (-not $esp) { 'no ESP partition found by GptType'; exit 1 }
"ESP: disk $($esp.DiskNumber) part $($esp.PartitionNumber) letter=$($esp.DriveLetter)"
if (Test-Path "$mountDir\simpleinit.uefi.cfg") {
  'ESP already accessible at C:\esp'
} else {
  try {
    Add-PartitionAccessPath -DiskNumber $esp.DiskNumber -PartitionNumber $esp.PartitionNumber -AccessPath "$mountDir\" -ErrorAction Stop
    'mounted ESP at C:\esp'
  } catch { "Add-PartitionAccessPath failed: $($_.Exception.Message)" }
  Start-Sleep -Milliseconds 500
}
if (Test-Path "$mountDir\simpleinit.uefi.cfg") { 'ESP verified: C:\esp\simpleinit.uefi.cfg present' } else { 'WARN: simpleinit.uefi.cfg not found on C:\esp'; Get-ChildItem $mountDir -Force | Format-Table Name,Length -AutoSize | Out-String | Write-Output }
'=== end gta8_mount ==='