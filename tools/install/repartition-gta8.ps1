# Repartition the gta8 eMMC (UMS session) for Windows on ARM.
#
# Deletes the Android userdata partition (p53) and creates:
#   p53: ESP  (FAT32, label SYSTEM, default S:)
#   p54: MSR  (16 MiB)
#   p55: Windows NTFS (rest of usable space, default W:)
#
# Run from an elevated PowerShell while the tablet is booted into the UMS
# image (disk serial GTA8EMMC0001). Saves the original GPT tables (LBA 0..33
# and the backup GPT) and partition listings to out/.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File tools/install/repartition-gta8.ps1
param(
    [string]$DiskSerial = 'GTA8EMMC0001',
    [int]$UserdataPartition = 53,
    [uint64]$ExpectedOffset = 7905214464,
    [uint64]$ExpectedSize = 117168910336,
    [uint64]$UsableEnd = 125074128384,
    [string]$EspLetter = 'S',
    [string]$WinLetter = 'W',
    [uint64]$EspSize = 536870912,
    [uint64]$MsrSize = 16777216
)

$ErrorActionPreference = 'Stop'
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$logDir = Join-Path $repoRoot 'out'
New-Item -ItemType Directory -Force -Path $logDir | Out-Null
$log = Join-Path $logDir 'gta8-repartition.log'
Start-Transcript -Path $log -Force

try {
    $disks = @(Get-Disk | Where-Object { $_.BusType -eq 'USB' -and $_.SerialNumber -eq $DiskSerial })
    if ($disks.Count -ne 1) { throw "Expected exactly one $DiskSerial USB disk, found $($disks.Count)" }
    $disk = $disks[0]
    $diskNum = $disk.Number
    Write-Host "Target disk: $diskNum $($disk.FriendlyName) serial=$($disk.SerialNumber) size=$($disk.Size)"

    $p53 = Get-Partition -DiskNumber $diskNum -PartitionNumber $UserdataPartition
    if ($p53.Offset -ne $ExpectedOffset -or $p53.Size -ne $ExpectedSize) {
        throw "Partition $UserdataPartition geometry mismatch: offset=$($p53.Offset) size=$($p53.Size) (expected offset=$ExpectedOffset size=$ExpectedSize; pass -ExpectedOffset/-ExpectedSize if the stock layout differs)"
    }

    Get-Partition -DiskNumber $diskNum | Sort-Object PartitionNumber |
        Format-Table PartitionNumber,DriveLetter,Offset,Size,GptType,Guid,IsHidden,NoDefaultDriveLetter -AutoSize |
        Out-File (Join-Path $logDir 'gta8-partitions-before.txt') -Encoding utf8

    # Backup primary GPT (LBA 0..33) and backup GPT (last 34 sectors).
    $devPath = "\\.\PhysicalDrive$diskNum"
    $sector = [uint32]512
    $gptBytes = 34L * $sector
    $raw = [System.IO.File]::Open($devPath, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
    try {
        $primary = New-Object byte[] $gptBytes
        $raw.Seek(0, [System.IO.SeekOrigin]::Begin) | Out-Null
        $read = $raw.Read($primary, 0, $primary.Length)
        if ($read -ne $primary.Length) { throw "Short read of primary GPT: $read" }
        $backup = New-Object byte[] $gptBytes
        $raw.Seek($disk.Size - $gptBytes, [System.IO.SeekOrigin]::Begin) | Out-Null
        $read2 = $raw.Read($backup, 0, $backup.Length)
        if ($read2 -ne $backup.Length) { throw "Short read of backup GPT: $read2" }
        $gptDump = Join-Path $logDir 'gta8-gpt-backup.bin'
        $out = [System.IO.File]::Create($gptDump)
        try { $out.Write($primary, 0, $primary.Length); $out.Write($backup, 0, $backup.Length) } finally { $out.Close() }
        Write-Host "GPT backup saved: $gptDump ($($primary.Length + $backup.Length) bytes)"
    } finally { $raw.Close() }

    # Remove drive letters occupied by the small stock partitions on this disk.
    $existing = @(Get-Partition -DiskNumber $diskNum | Where-Object { $_.DriveLetter })
    foreach ($p in $existing) {
        $dl = [string]$p.DriveLetter
        if ($dl -and $dl -ne [char]0) {
            Write-Host "Removing access path ${dl}:\ from partition $($p.PartitionNumber)"
            Remove-PartitionAccessPath -DiskNumber $diskNum -PartitionNumber $p.PartitionNumber -AccessPath ($dl + ':\') -Confirm:$false -ErrorAction SilentlyContinue
        }
    }
    Start-Sleep -Seconds 2

    Write-Host "Deleting userdata partition $UserdataPartition..."
    Remove-Partition -DiskNumber $diskNum -PartitionNumber $UserdataPartition -Confirm:$false
    Start-Sleep -Seconds 2

    $start = [uint64]$ExpectedOffset
    $espType = '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}'
    $msrType = '{e3c9e316-0b5c-4db8-817d-f92df00215ae}'
    $basicType = '{ebd0a0a2-b9e5-4433-87c0-68b6b72699c7}'

    Write-Host "Creating ESP: offset=$start size=$EspSize"
    $esp = New-Partition -DiskNumber $diskNum -Offset $start -Size $EspSize -GptType $espType -DriveLetter $EspLetter

    $msrOffset = $start + $EspSize
    Write-Host "Creating MSR: offset=$msrOffset size=$MsrSize"
    $msr = New-Partition -DiskNumber $diskNum -Offset $msrOffset -Size $MsrSize -GptType $msrType

    $winOffset = $msrOffset + $MsrSize
    $winSize = [uint64]([math]::Floor(($UsableEnd - $winOffset) / 1MB) * 1MB)
    if ($winSize -le 0) { throw "No space left for Windows partition (winOffset=$winOffset usableEnd=$UsableEnd)" }
    Write-Host "Creating Windows NTFS: offset=$winOffset size=$winSize"
    $win = New-Partition -DiskNumber $diskNum -Offset $winOffset -Size $winSize -GptType $basicType -DriveLetter $WinLetter

    Start-Sleep -Seconds 2
    Update-HostStorageCache -ErrorAction SilentlyContinue

    $esp = Get-Partition -DiskNumber $diskNum -PartitionNumber $esp.PartitionNumber
    $msr = Get-Partition -DiskNumber $diskNum -PartitionNumber $msr.PartitionNumber
    $win = Get-Partition -DiskNumber $diskNum -PartitionNumber $win.PartitionNumber

    Write-Host "Formatting ESP (partition $($esp.PartitionNumber), letter $($esp.DriveLetter)) as FAT32 SYSTEM..."
    Format-Volume -Partition $esp -FileSystem FAT32 -NewFileSystemLabel 'SYSTEM' -Confirm:$false -Force | Out-Null

    Write-Host "Formatting Windows (partition $($win.PartitionNumber), letter $($win.DriveLetter)) as NTFS Windows..."
    Format-Volume -Partition $win -FileSystem NTFS -NewFileSystemLabel 'Windows' -Confirm:$false -Force | Out-Null

    Start-Sleep -Seconds 2
    Update-HostStorageCache -ErrorAction SilentlyContinue

    Write-Host '=== New partitions ==='
    Get-Partition -DiskNumber $diskNum | Sort-Object PartitionNumber |
        Select-Object -Last 6 |
        Format-Table PartitionNumber,DriveLetter,Offset,Size,GptType -AutoSize | Out-String -Width 220 | Write-Host

    Write-Host '=== Volumes on disk ==='
    Get-Partition -DiskNumber $diskNum | Where-Object { $_.DriveLetter -in @($EspLetter, $WinLetter) } | ForEach-Object {
        Get-Volume -Partition $_ | Format-List DriveLetter,FileSystemLabel,FileSystem,Size,SizeRemaining,HealthStatus | Out-String | Write-Host
    }

    Get-Partition -DiskNumber $diskNum | Sort-Object PartitionNumber |
        Format-Table PartitionNumber,DriveLetter,Offset,Size,GptType,Guid,IsHidden,NoDefaultDriveLetter -AutoSize |
        Out-File (Join-Path $logDir 'gta8-partitions-after.txt') -Encoding utf8

    Write-Host 'REPARTITION_OK'
} catch {
    Write-Host "REPARTITION_FAILED: $($_.Exception.Message)"
    Write-Host $_.ScriptStackTrace
    exit 1
} finally {
    Stop-Transcript
}
