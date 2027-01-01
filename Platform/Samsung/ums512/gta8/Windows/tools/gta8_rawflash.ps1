# Raw-write gta8 boot partition on the UMS-exported eMMC (disk 4) from Windows.
# Usage: powershell -File gta8_rawflash.ps1 [-Image <path>] [-DryRun]
param(
  [string]$Image = (Join-Path (Resolve-Path (Join-Path $PSScriptRoot '..\..\..\..\..\..')).Path 'images\boot-gta8.img'),
  [string]$ExpectedOld = 'FD042D391C47A87CC9AB220FE2A5E3381452AD3EAC994170B8558324BB2BAC8C',
  [switch]$DryRun
)
$ErrorActionPreference = "Stop"
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..\..\..\..')).Path
$outDir = Join-Path $repoRoot 'out'
if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }
$log = Join-Path $outDir 'gta8-rawflash.log'
function Log($m) { $line = "$(Get-Date -Format 'HH:mm:ss') $m"; Write-Host $line; Add-Content -Path $log -Value $line -Encoding UTF8 }
Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using Microsoft.Win32.SafeHandles;

public static class RawFlash {
    const uint GENERIC_READ = 0x80000000;
    const uint GENERIC_WRITE = 0x40000000;
    const uint FILE_SHARE_READ = 1, FILE_SHARE_WRITE = 2;
    const uint OPEN_EXISTING = 3;
    const uint FSCTL_LOCK_VOLUME = 0x00090018;
    const uint FSCTL_UNLOCK_VOLUME = 0x0009001C;
    const uint FSCTL_DISMOUNT_VOLUME = 0x00090020;

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr sec, uint disp, uint flags, IntPtr templ);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(SafeFileHandle h, uint code, IntPtr inBuf, uint inSize, IntPtr outBuf, uint outSize, out uint ret, IntPtr ov);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool SetFilePointerEx(SafeFileHandle h, long dist, out long newPos, uint method);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool ReadFile(SafeFileHandle h, byte[] buf, uint n, out uint read, IntPtr ov);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool WriteFile(SafeFileHandle h, byte[] buf, uint n, out uint written, IntPtr ov);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool FlushFileBuffers(SafeFileHandle h);

    public static string ReadBytes(string dev, long offset, int len) {
        using (var h = CreateFileW(dev, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, IntPtr.Zero, OPEN_EXISTING, 0, IntPtr.Zero)) {
            if (h.IsInvalid) throw new Exception("open read failed: " + Marshal.GetLastWin32Error());
            long np; if (!SetFilePointerEx(h, offset, out np, 0)) throw new Exception("seek failed: " + Marshal.GetLastWin32Error());
            byte[] buf = new byte[len]; int total = 0;
            while (total < len) {
                byte[] chunk = new byte[Math.Min(1024 * 1024, len - total)];
                uint rd; if (!ReadFile(h, chunk, (uint)chunk.Length, out rd, IntPtr.Zero)) throw new Exception("read failed: " + Marshal.GetLastWin32Error());
                if (rd == 0) break;
                Buffer.BlockCopy(chunk, 0, buf, total, (int)rd); total += (int)rd;
            }
            if (total != len) throw new Exception("short read " + total + "/" + len);
            return Convert.ToBase64String(buf);
        }
    }

    public static void WriteAll(string dev, long offset, byte[] data, string[] volumeDevices, out string volLog) {
        var locks = new System.Collections.Generic.List<SafeFileHandle>();
        var sb = new System.Text.StringBuilder();
        try {
            foreach (var v in volumeDevices) {
                var vh = CreateFileW(v, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, IntPtr.Zero, OPEN_EXISTING, 0, IntPtr.Zero);
                if (vh.IsInvalid) { sb.Append(v + ": open ERR " + Marshal.GetLastWin32Error() + "; "); continue; }
                uint ret;
                bool okLock = DeviceIoControl(vh, FSCTL_LOCK_VOLUME, IntPtr.Zero, 0, IntPtr.Zero, 0, out ret, IntPtr.Zero);
                int e1 = Marshal.GetLastWin32Error();
                bool okDis = DeviceIoControl(vh, FSCTL_DISMOUNT_VOLUME, IntPtr.Zero, 0, IntPtr.Zero, 0, out ret, IntPtr.Zero);
                int e2 = Marshal.GetLastWin32Error();
                sb.Append(v + ": lock=" + okLock + "(err " + e1 + ") dismount=" + okDis + "(err " + e2 + "); ");
                locks.Add(vh);
            }
            using (var h = CreateFileW(dev, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, IntPtr.Zero, OPEN_EXISTING, 0, IntPtr.Zero)) {
                if (h.IsInvalid) throw new Exception("open write failed: " + Marshal.GetLastWin32Error() + " [" + sb + "]");
                long np; if (!SetFilePointerEx(h, offset, out np, 0)) throw new Exception("seek failed: " + Marshal.GetLastWin32Error());
                int off = 0;
                while (off < data.Length) {
                    int chunk = Math.Min(1024 * 1024, data.Length - off);
                    byte[] buf = new byte[chunk];
                    Buffer.BlockCopy(data, off, buf, 0, chunk);
                    uint wr; if (!WriteFile(h, buf, (uint)chunk, out wr, IntPtr.Zero) || wr != chunk) throw new Exception("write failed at " + off + ": " + Marshal.GetLastWin32Error());
                    off += chunk;
                }
                if (!FlushFileBuffers(h)) throw new Exception("flush failed: " + Marshal.GetLastWin32Error());
            }
        } finally {
            foreach (var vh in locks) { if (!vh.IsInvalid) vh.Close(); }
            volLog = sb.ToString();
        }
    }
}
'@

$diskPath = '\\.\PhysicalDrive4'
$d = Get-Disk -Number 4
Log "Disk 4: $($d.FriendlyName) serial=$($d.SerialNumber) size=$($d.Size) status=$($d.OperationalStatus)"
if ($d.SerialNumber -ne 'GTA8EMMC0001') { throw "disk 4 is not GTA8EMMC0001" }

# Parse GPT entries live (first 34 sectors)
$hdrB64 = [RawFlash]::ReadBytes($diskPath, 512, 33 * 512)
$hdr = [Convert]::FromBase64String($hdrB64)
$sig = [Text.Encoding]::ASCII.GetString($hdr, 0, 8)
if ($sig -ne 'EFI PART') { throw "bad GPT sig: $sig" }
$numParts = [BitConverter]::ToUInt32($hdr, 80)
$partSize = [BitConverter]::ToUInt32($hdr, 84)
$bootFirst = 0; $bootLast = 0; $bootName = ''
for ($i = 0; $i -lt $numParts; $i++) {
  $o = 512 + $i * $partSize
  $name = [Text.Encoding]::Unicode.GetString($hdr, $o + 56, 72).TrimEnd([char]0)
  if ($name -eq 'boot') {
    $bootFirst = [BitConverter]::ToUInt64($hdr, $o + 32); $bootLast = [BitConverter]::ToUInt64($hdr, $o + 40); $bootName = $name; break
  }
}
if (-not $bootName) { throw "boot partition not found in GPT" }
$bootOffset = [int64]$bootFirst * 512
$bootSize = [int64]($bootLast - $bootFirst + 1) * 512
Log "GPT boot partition: firstLBA=$bootFirst lastLBA=$bootLast offset=$bootOffset size=$bootSize"

$img = Get-Item $Image
Log "New image: $($img.FullName) size=$($img.Length) lastWrite=$($img.LastWriteTime)"
if ($img.Length -ne $bootSize) { throw "image size $($img.Length) != boot partition size $bootSize" }
$sha = [System.Security.Cryptography.SHA256]::Create()
$newHash = ([BitConverter]::ToString($sha.ComputeHash([IO.File]::ReadAllBytes($img.FullName)))).Replace('-','')
Log "New image sha256: $newHash"

# Read current content (64 MiB) and hash
$sw = [Diagnostics.Stopwatch]::StartNew()
$cur = [RawFlash]::ReadBytes($diskPath, $bootOffset, [int]$bootSize)
$oldHash = ([BitConverter]::ToString($sha.ComputeHash([Convert]::FromBase64String($cur)))).Replace('-','')
Log "Current boot sha256: $oldHash  (read $($sw.Elapsed.TotalSeconds.ToString('0.0'))s)"
if ($ExpectedOld -and $oldHash -ne $ExpectedOld) {
  throw "current boot content differs from expected pmOS UMS image; aborting (pass -ExpectedOld '' to override)"
}
if ($oldHash -eq $newHash) { Log "Boot partition already contains the new image - nothing to do"; Log "RAWFLASH_ALREADY"; exit 0 }
if ($DryRun) { Log "DRY_RUN_OK"; exit 0 }

# Collect mounted volumes on disk 4 for lock/dismount
$vols = @()
foreach ($p in Get-Partition -DiskNumber 4) {
  if ($p.DriveLetter) {
    $letter = "$($p.DriveLetter):"
    $vols += "\\.\$letter"
    Log "Will lock/dismount volume $letter (partition $($p.PartitionNumber))"
  }
}
$data = [IO.File]::ReadAllBytes($img.FullName)
$volLog = ''
[RawFlash]::WriteAll($diskPath, $bootOffset, $data, [string[]]$vols, [ref]$volLog)
Log "Volume lock info: $volLog"
Log "Write done, verifying by reading back..."
Start-Sleep -Seconds 2
$cur2 = [RawFlash]::ReadBytes($diskPath, $bootOffset, [int]$bootSize)
$newHash2 = ([BitConverter]::ToString($sha.ComputeHash([Convert]::FromBase64String($cur2)))).Replace('-','')
Log "Read-back sha256: $newHash2"
if ($newHash2 -ne $newHash) { throw "VERIFY FAILED: read-back hash mismatch!" }
Log "RAWFLASH_OK"
