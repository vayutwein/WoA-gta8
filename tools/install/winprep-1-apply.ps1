# Step 1: mount a Windows 11 ARM64 ISO and apply the selected edition to W:.
#
# With -Format, S: (ESP) and W: (Windows NTFS) are first formatted while
# booted into the UMS image (both volumes must be on disk GTA8EMMC0001).
# Use -Format for a clean reinstall; omit it after repartition-gta8.ps1.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File tools/install/winprep-1-apply.ps1 `
#       -Iso E:\ISO\win11-arm64-25h2-en-us.iso [-Format]
param(
    [Parameter(Mandatory = $true)][string]$Iso,
    [string]$WindowsDrive = 'W:',
    [string]$EspDrive = 'S:',
    [string]$ImageName = 'Windows 11 Pro',
    [int]$Index = 0,
    [uint64]$ExpectedIsoSize = 0,
    [switch]$Format,
    [string]$DiskSerial = 'GTA8EMMC0001'
)

$ErrorActionPreference = 'Stop'
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$logDir = Join-Path $repoRoot 'out'
New-Item -ItemType Directory -Force -Path $logDir | Out-Null
$log = Join-Path $logDir 'gta8-winprep.log'
function Log($m) {
    $line = "$(Get-Date -Format 'HH:mm:ss') $m"
    Write-Host $line
    Add-Content -Path $log -Value $line -Encoding UTF8
}

$winRoot = "$WindowsDrive\"
$espRoot = "$EspDrive\"
Log "===== WINPREP STEP 1 $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') ====="

if ($Format) {
    $umsDisk = Get-Disk | Where-Object { $_.SerialNumber -eq $DiskSerial } | Select-Object -First 1
    if (-not $umsDisk) { throw "UMS disk $DiskSerial not found" }
    $diskNum = $umsDisk.Number
    $espLetter = $EspDrive.TrimEnd(':')
    $winLetter = $WindowsDrive.TrimEnd(':')
    $sPart = Get-Partition -DriveLetter $espLetter
    $wPart = Get-Partition -DriveLetter $winLetter
    Log "UMS disk=$diskNum  ${EspDrive}=disk$($sPart.DiskNumber) part$($sPart.PartitionNumber)  ${WindowsDrive}=disk$($wPart.DiskNumber) part$($wPart.PartitionNumber)"
    if ($sPart.DiskNumber -ne $diskNum -or $wPart.DiskNumber -ne $diskNum) { throw "${EspDrive}/${WindowsDrive} are not on the UMS disk!" }

    Log "Formatting $EspDrive as FAT32 (label SYSTEM)..."
    $fmt = Format-Volume -DriveLetter $espLetter -FileSystem FAT32 -NewFileSystemLabel 'SYSTEM' -Confirm:$false -Force -ErrorAction Stop
    Log "  ${EspDrive} formatted: FS=$($fmt.FileSystem) label=$($fmt.FileSystemLabel) size=$($fmt.Size)"
    Log "Formatting $WindowsDrive as NTFS (label Windows)..."
    $fmt = Format-Volume -DriveLetter $winLetter -FileSystem NTFS -NewFileSystemLabel 'Windows' -Confirm:$false -Force -ErrorAction Stop
    Log "  ${WindowsDrive} formatted: FS=$($fmt.FileSystem) label=$($fmt.FileSystemLabel) size=$($fmt.Size)"
} else {
    if (-not (Test-Path $winRoot)) { throw "$WindowsDrive not mounted" }
    if (-not (Test-Path $espRoot)) { throw "$EspDrive not mounted" }
    $free = (Get-PSDrive $WindowsDrive.TrimEnd(':')).Free
    Log "${WindowsDrive} free before apply: $([math]::Round($free / 1GB, 2)) GiB"
    if ($free -lt 20GB) { throw "Not enough free space on $WindowsDrive" }
}

$f = Get-Item $Iso
if ($ExpectedIsoSize -gt 0 -and $f.Length -ne $ExpectedIsoSize) {
    throw "ISO size mismatch: $($f.Length) != expected $ExpectedIsoSize"
}
Log "ISO: $($f.FullName) ($($f.Length) bytes)"

$diskImg = Get-DiskImage -ImagePath $Iso -ErrorAction SilentlyContinue
if (-not $diskImg -or -not $diskImg.Attached) {
    $diskImg = Mount-DiskImage -ImagePath $Iso -PassThru
}
try {
    $vol = $null
    for ($i = 0; $i -lt 30; $i++) {
        $vol = Get-DiskImage -ImagePath $Iso | Get-Volume | Where-Object DriveLetter | Select-Object -First 1
        if ($vol) { break }
        Start-Sleep -Seconds 1
    }
    if (-not $vol) { throw 'Mounted ISO has no drive letter' }
    $isoDrive = "$($vol.DriveLetter):"
    Log "ISO mounted at $isoDrive"

    $src = Join-Path $isoDrive 'sources'
    $install = $null
    foreach ($n in @('install.wim', 'install.esd', 'install.swm')) {
        $p = Join-Path $src $n
        if (Test-Path $p) { $install = $p; break }
    }
    if (-not $install) { throw "install.wim/esd/swm not found under $src" }
    Log "Install image: $install ($([math]::Round((Get-Item $install).Length / 1GB, 3)) GiB)"

    $info = & dism.exe /English /Get-WimInfo "/WimFile:$install" 2>&1 | Out-String
    Log "WIM info:`n$info"
    $selected = $Index
    if ($selected -le 0) {
        $blocks = $info -split '(?m)^Index\s*:\s*'
        foreach ($b in $blocks | Select-Object -Skip 1) {
            $lines = $b -split "`r?`n"
            $num = ($lines[0]).Trim()
            $name = ($lines | Where-Object { $_ -match '^\s*Name\s*:' } | Select-Object -First 1)
            Log "  Index $num : $name"
            if ($name -match [regex]::Escape($ImageName) -and -not $selected) { $selected = [int]$num }
        }
    }
    if ($selected -le 0) { throw "Image '$ImageName' not found in $install; pass -ImageName or -Index" }
    Log "Selected index: $selected"

    & dism.exe /English /Apply-Image "/ImageFile:$install" "/Index:$selected" "/ApplyDir:$winRoot" /CheckIntegrity
    if ($LASTEXITCODE -ne 0) { throw "dism Apply-Image failed with $LASTEXITCODE" }
    Log 'Apply-Image completed OK'
    Log "${WindowsDrive} used after apply: $([math]::Round((Get-PSDrive $WindowsDrive.TrimEnd(':')).Used / 1GB, 2)) GiB, free $([math]::Round((Get-PSDrive $WindowsDrive.TrimEnd(':')).Free / 1GB, 2)) GiB"
} finally {
    try { Dismount-DiskImage -ImagePath $Iso | Out-Null } catch { Log "ISO dismount warning: $($_.Exception.Message)" }
    Log 'ISO dismounted'
}
Log 'STEP1_DONE'
