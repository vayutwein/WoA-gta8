# Step 3: create ESP boot files (ARM64 loaders), BCD and boot tweaks.
#
# Runs on the host Windows from the UMS session (S: = ESP, W: = Windows NTFS).
# bcdboot (x64 host) creates the BCD store and copies host loaders; this
# script then overwrites them with the ARM64 loaders from the applied image.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File tools/install/winprep-3-boot.ps1
param(
    [string]$WindowsDrive = 'W:',
    [string]$EspDrive = 'S:'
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
function Get-PeMachine($path) {
    $fs = [System.IO.File]::OpenRead($path)
    try {
        $br = New-Object System.IO.BinaryReader($fs)
        $fs.Seek(0x3C, 'Begin') | Out-Null
        $peOff = $br.ReadInt32()
        $fs.Seek($peOff + 4, 'Begin') | Out-Null
        return $br.ReadUInt16()
    } finally { $fs.Close() }
}

$winRoot = "$WindowsDrive\"
$espRoot = "$EspDrive\"
Log "===== WINPREP STEP 3 $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') ====="
if (-not (Test-Path $espRoot)) { throw "$EspDrive ESP not mounted" }
if (-not (Test-Path "$WindowsDrive\Windows\System32\winload.efi")) { throw "winload.efi missing on $WindowsDrive" }

$srcBoot = "$WindowsDrive\Windows\Boot\EFI"
Log "Files in $srcBoot :"
Get-ChildItem $srcBoot -ErrorAction SilentlyContinue | ForEach-Object { Log ("  {0,-28} {1,10}" -f $_.Name, $_.Length) }

# 1. bcdboot creates BCD store + copies host loaders (overwritten with ARM64 next).
& bcdboot.exe "$WindowsDrive\Windows" /s $EspDrive /f UEFI /l en-us
Log "bcdboot exit=$LASTEXITCODE"
if ($LASTEXITCODE -ne 0) { throw 'bcdboot failed' }

# 2. overwrite loaders with ARM64 versions from the applied image.
$dstBoot = "$EspDrive\EFI\Microsoft\Boot"
New-Item -ItemType Directory -Force -Path $dstBoot | Out-Null
$map = @{
    'bootmgfw.efi' = 'bootmgfw.efi'
    'bootmgr.efi'  = 'bootmgr.efi'
}
foreach ($k in $map.Keys) {
    $from = Join-Path $srcBoot $k
    if (Test-Path $from) {
        Copy-Item $from (Join-Path $dstBoot $map[$k]) -Force
        Log "copied $k -> $dstBoot\$($map[$k]) (machine=0x$('{0:X4}' -f (Get-PeMachine (Join-Path $dstBoot $map[$k]))))"
    } else {
        throw "$from not found"
    }
}
foreach ($extra in @('memtest.efi', 'boot.stl', 'bootuwf.dll', 'bootim.exe', 'winsipolicy.p7b', 'bootux.dll', 'bootsect.exe')) {
    $from = Join-Path $srcBoot $extra
    if (Test-Path $from) { Copy-Item $from (Join-Path $dstBoot $extra) -Force; Log "copied extra $extra" }
}

# fallback removable-media paths
New-Item -ItemType Directory -Force -Path "$EspDrive\EFI\Boot" | Out-Null
$armBoot = Join-Path $dstBoot 'bootmgfw.efi'
Copy-Item $armBoot "$EspDrive\EFI\Boot\bootaa64.efi" -Force
Copy-Item $armBoot "$EspDrive\EFI\Boot\bootx64.efi" -Force
Log 'bootaa64.efi/bootx64.efi staged'

# 3. BCD tweaks
$bcd = "$EspDrive\EFI\Microsoft\Boot\BCD"
$sets = @(
    @('{default}', 'numproc', '1'),
    @('{default}', 'testsigning', 'on'),
    @('{default}', 'nointegritychecks', 'on'),
    @('{default}', 'highestmode', 'yes'),
    @('{default}', 'bootstatuspolicy', 'IgnoreAllFailures'),
    @('{default}', 'recoveryenabled', 'no'),
    @('{default}', 'sos', 'on'),
    @('{default}', 'bootlog', 'on'),
    @('{bootmgr}', 'testsigning', 'on'),
    @('{bootmgr}', 'nointegritychecks', 'on'),
    @('{bootmgr}', 'displaybootmenu', 'no'),
    @('{bootmgr}', 'timeout', '3')
)
foreach ($s in $sets) {
    & bcdedit.exe /store $bcd /set $s[0] $s[1] $s[2] | Out-Null
    Log "bcdedit $($s[0]) $($s[1]) $($s[2]) -> exit $LASTEXITCODE"
}
Log '--- BCD /enum all ---'
$enum = & bcdedit.exe /store $bcd /enum all /v 2>&1 | Out-String
Log $enum
Log '--- ESP tree ---'
Get-ChildItem "$EspDrive\EFI" -Recurse -File | ForEach-Object { Log ("  {0,-70} {1,10}" -f $_.FullName, $_.Length) }
$mgfw = "$EspDrive\EFI\Microsoft\Boot\bootmgfw.efi"
if (Test-Path $mgfw) {
    Log "bootmgfw.efi machine=0x$('{0:X4}' -f (Get-PeMachine $mgfw)) (0xAA64 = ARM64)"
}
Log 'STEP3_DONE'
