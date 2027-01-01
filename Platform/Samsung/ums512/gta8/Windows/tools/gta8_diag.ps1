$ErrorActionPreference = 'Continue'
function Sec($t) { Write-Output ""; Write-Output "=== $t ===" }

Sec 'bcdedit'
& bcdedit /enum '{default}' 2>&1 | ForEach-Object { Write-Output $_ }

Sec 'cpu'
try {
  Get-CimInstance Win32_Processor | Select-Object Name,NumberOfCores,NumberOfLogicalProcessors,MaxClockSpeed,CurrentClockSpeed,LoadPercentage | Format-List | Out-String | Write-Output
} catch { Write-Output "cpu query failed: $($_.Exception.Message)" }
try {
  Get-CimInstance Win32_ComputerSystem | Select-Object NumberOfProcessors,NumberOfLogicalProcessors,TotalPhysicalMemory | Format-List | Out-String | Write-Output
} catch { Write-Output "cs query failed: $($_.Exception.Message)" }
try {
  Get-PnpDevice -Class Processor | Format-Table Status,Class,FriendlyName,InstanceId,Problem -AutoSize | Out-String | Write-Output
} catch { Write-Output "processor devices query failed: $($_.Exception.Message)" }

Sec 'battery pnp'
try {
  Get-PnpDevice -Class Battery | Format-Table Status,Class,FriendlyName,InstanceId,Problem -AutoSize | Out-String | Write-Output
} catch { Write-Output "battery devices query failed: $($_.Exception.Message)" }
try {
  Get-PnpDevice | Where-Object { $_.InstanceId -like 'ACPI\SPRD*' -or $_.InstanceId -like 'ACPI\GTA*' -or $_.InstanceId -like 'ACPI\ACPI0007*' } | Format-Table Status,Class,FriendlyName,InstanceId,Problem -AutoSize | Out-String | Write-Output
} catch { Write-Output "acpi devices query failed: $($_.Exception.Message)" }
try {
  Get-CimInstance Win32_Battery | Format-List | Out-String | Write-Output
} catch { Write-Output "Win32_Battery query failed: $($_.Exception.Message)" }

Sec 'sprd0033 reg'
& reg query 'HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\SPRD0033' /s 2>&1 | ForEach-Object { Write-Output $_ }

Sec 'gta8batt service'
& reg query 'HKLM\SYSTEM\CurrentControlSet\Services\gta8batt' /s 2>&1 | ForEach-Object { Write-Output $_ }
& sc.exe query gta8batt 2>&1 | ForEach-Object { Write-Output $_ }
& sc.exe qc gta8batt 2>&1 | ForEach-Object { Write-Output $_ }

Sec 'drivers gta8'
& pnputil /enum-drivers 2>&1 | Select-String -Pattern 'gta8' -Context 3,8 | Out-String | Write-Output

Sec 'problem devices'
& pnputil /enum-devices /problem 2>&1 | Out-String | Write-Output

Sec 'battery log tail'
if (Test-Path 'C:\gta8_batt.log') {
  $b = Get-Content 'C:\gta8_batt.log' -ErrorAction SilentlyContinue
  Write-Output ("batt log lines={0} bytes={1}" -f @($b).Count, (Get-Item 'C:\gta8_batt.log').Length)
  $b | Select-Object -Last 80 | ForEach-Object { Write-Output $_ }
} else {
  Write-Output 'no C:\gta8_batt.log'
}

Sec 'setupapi tail'
if (Test-Path 'C:\Windows\INF\setupapi.dev.log') {
  Get-Content 'C:\Windows\INF\setupapi.dev.log' -Tail 120 -ErrorAction SilentlyContinue | ForEach-Object { Write-Output $_ }
}

Sec 'eventlog battery'
try {
  Get-WinEvent -FilterHashtable @{ LogName = 'System'; StartTime = (Get-Date).AddMinutes(-30) } -MaxEvents 200 -ErrorAction SilentlyContinue |
    Where-Object { $_.Message -match 'gta8batt|SPRD0033|Battery|ACPI0007|processor' -or $_.ProviderName -match 'Kernel-PnP|UserPnp' } |
    Select-Object -First 30 TimeCreated, ProviderName, Id, LevelDisplayName, Message | Format-List | Out-String | Write-Output
} catch { Write-Output "eventlog query failed: $($_.Exception.Message)" }

Sec 'root wmi battery'
try {
  Get-CimClass -Namespace root\wmi -ClassName 'Battery*' -ErrorAction SilentlyContinue | ForEach-Object { Write-Output ("class " + $_.CimClassName) }
  foreach ($c in @('BatteryStaticData','BatteryStatus','BatteryFullChargedCapacity','BatteryCycleCount','BatteryTemperature','BatteryEstimatedTime','BatteryCapacity','BatteryHealth')) {
    try {
      $o = Get-CimInstance -Namespace root\wmi -ClassName $c -ErrorAction Stop
      if ($o) { Write-Output ("--- root\wmi:" + $c + " ---"); $o | Format-List * | Out-String -Width 200 | Write-Output }
    } catch { Write-Output ("root\wmi:" + $c + " : " + $_.Exception.Message) }
  }
} catch { Write-Output ("root wmi query failed: " + $_.Exception.Message) }

Sec 'powercfg battery'
Remove-Item 'C:\esp\logs\battery-report.html' -ErrorAction SilentlyContinue
Remove-Item 'C:\esp\logs\battery-report.xml' -ErrorAction SilentlyContinue
& powercfg /batteryreport /output C:\esp\logs\battery-report.html 2>&1 | Out-String | Write-Output
& powercfg /batteryreport /xml /output C:\esp\logs\battery-report.xml 2>&1 | Out-String | Write-Output
if (Test-Path 'C:\esp\logs\battery-report.xml') {
  Get-Content 'C:\esp\logs\battery-report.xml' -TotalCount 150 | ForEach-Object { Write-Output $_ }
}

Sec 'cpu detail'
try { Get-CimInstance Win32_Processor | Format-List * | Out-String -Width 220 | Write-Output } catch { Write-Output ("cpu full failed: " + $_.Exception.Message) }
try { Get-Counter '\Processor Information(*)\Processor Frequency' -ErrorAction Stop | Select-Object -ExpandProperty CounterSamples | Format-Table InstanceName,CookedValue -AutoSize | Out-String | Write-Output } catch { Write-Output ("counter freq failed: " + $_.Exception.Message) }
try { Get-Counter '\Processor Information(*)\% Processor Performance' -ErrorAction Stop | Select-Object -ExpandProperty CounterSamples | Format-Table InstanceName,CookedValue -AutoSize | Out-String | Write-Output } catch { Write-Output ("counter perf failed: " + $_.Exception.Message) }

Sec 'hardware desc'
& reg query 'HKLM\HARDWARE\DESCRIPTION\System\BIOS' 2>&1 | ForEach-Object { Write-Output $_ }
& reg query 'HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor\0' 2>&1 | ForEach-Object { Write-Output $_ }

Sec 'smbios raw'
try {
  $src = @'
using System;
using System.Runtime.InteropServices;
public static class Gta8Fw {
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern uint GetSystemFirmwareTable(uint provider, uint tableId, byte[] buffer, uint size);
}
'@
  Add-Type -TypeDefinition $src
  $sz = [Gta8Fw]::GetSystemFirmwareTable(0x52534D42, 0, $null, 0)
  Write-Output ("smbios size=" + $sz)
  if ($sz -gt 0) {
    $buf = New-Object byte[] $sz
    $got = [Gta8Fw]::GetSystemFirmwareTable(0x52534D42, 0, $buf, $sz)
    Write-Output ("smbios got=" + $got + " major=" + $buf[1] + " minor=" + $buf[2] + " dmi=" + $buf[3] + " len=" + [BitConverter]::ToUInt32($buf, 4))
    [IO.File]::WriteAllBytes('C:\esp\logs\smbios.bin', $buf)
    $pos = 8
    while ($pos + 4 -le $got) {
      $type = $buf[$pos]; $len = $buf[$pos + 1]
      if ($type -eq 4 -and $len -ge 26) {
        $max = [BitConverter]::ToUInt16($buf, $pos + 20)
        $cur = [BitConverter]::ToUInt16($buf, $pos + 22)
        $ext = [BitConverter]::ToUInt16($buf, $pos + 18)
        Write-Output ("SMBIOS Type4 handle=" + [BitConverter]::ToUInt16($buf, $pos + 2) + " len=" + $len + " ext=" + $ext + " max=" + $max + " cur=" + $cur + " verstr=" + $buf[$pos + 16])
      }
      $p = $pos + $len
      while (($p + 1) -lt $got -and -not ($buf[$p] -eq 0 -and $buf[$p + 1] -eq 0)) { $p++ }
      $pos = $p + 2
    }
  }
} catch { Write-Output ("smbios dump failed: " + $_.Exception.Message) }

Sec 'processor power info'
try {
  $src2 = @'
using System;
using System.Runtime.InteropServices;
public static class Gta8Pwr {
    [StructLayout(LayoutKind.Sequential)]
    public struct PROC_POWER_INFO {
        public uint Number;
        public uint MaxMhz;
        public uint CurrentMhz;
        public uint MhzLimit;
        public uint MaxIdleState;
        public uint CurrentIdleState;
    }
    [DllImport("powrprof.dll")]
    public static extern uint CallNtPowerInformation(int level, IntPtr inBuf, uint inLen, [Out] PROC_POWER_INFO[] outBuf, uint outLen);
}
'@
  Add-Type -TypeDefinition $src2
  $n = [Environment]::ProcessorCount
  $arr = New-Object 'Gta8Pwr+PROC_POWER_INFO[]' $n
  $rc = [Gta8Pwr]::CallNtPowerInformation(11, [IntPtr]::Zero, 0, $arr, [uint32]($n * 24))
  Write-Output ("CallNtPowerInformation rc=" + $rc)
  $arr | ForEach-Object { Write-Output ("cpu" + $_.Number + " MaxMhz=" + $_.MaxMhz + " CurrentMhz=" + $_.CurrentMhz + " MhzLimit=" + $_.MhzLimit + " MaxIdle=" + $_.MaxIdleState + " CurIdle=" + $_.CurrentIdleState) }
} catch { Write-Output ("power info failed: " + $_.Exception.Message) }

Sec 'gta8gpu display diag'
& reg query 'HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\GTA8003' /s 2>&1 | ForEach-Object { Write-Output $_ }
& reg query 'HKLM\SYSTEM\CurrentControlSet\Services\gta8gpu' /s 2>&1 | ForEach-Object { Write-Output $_ }
& sc.exe query gta8gpu 2>&1 | ForEach-Object { Write-Output $_ }
& sc.exe qc gta8gpu 2>&1 | ForEach-Object { Write-Output $_ }
try {
  Get-PnpDevice | Where-Object { $_.InstanceId -like 'ACPI\GTA8003*' -or $_.Class -eq 'Display' } | Format-Table Status,Class,FriendlyName,InstanceId,Problem -AutoSize | Out-String -Width 220 | Write-Output
} catch { Write-Output ("gpu pnp query failed: " + $_.Exception.Message) }
try {
  Get-CimInstance Win32_VideoController | Select-Object Name,AdapterCompatibility,DriverVersion,VideoModeDescription,CurrentHorizontalResolution,CurrentVerticalResolution,CurrentRefreshRate,Status | Format-List | Out-String | Write-Output
} catch { Write-Output ("video controller query failed: " + $_.Exception.Message) }
if (Test-Path 'C:\gta8_gpu.log') {
  $g = Get-Content 'C:\gta8_gpu.log' -ErrorAction SilentlyContinue
  Write-Output ("gpu log lines={0} bytes={1}" -f @($g).Count, (Get-Item 'C:\gta8_gpu.log').Length)
  $g | Select-Object -Last 80 | ForEach-Object { Write-Output $_ }
} else { Write-Output 'no C:\gta8_gpu.log' }
if (Test-Path 'C:\Windows\INF\setupapi.dev.log') {
  Write-Output '--- setupapi gta8gpu/GTA8003 ---'
  Select-String -Path 'C:\Windows\INF\setupapi.dev.log' -Pattern 'gta8gpu|GTA8003' -Context 2,8 -ErrorAction SilentlyContinue | Select-Object -Last 12 | ForEach-Object { Write-Output $_.Line; $_.Context.PostContext | ForEach-Object { Write-Output $_ } }
}

Sec 'gta8sdio diag'
& reg query 'HKLM\SYSTEM\CurrentControlSet\Services\gta8sdio' /s 2>&1 | ForEach-Object { Write-Output $_ }
& sc.exe query gta8sdio 2>&1 | ForEach-Object { Write-Output $_ }
& sc.exe qc gta8sdio 2>&1 | ForEach-Object { Write-Output $_ }
try {
  Get-PnpDevice | Where-Object { $_.InstanceId -like 'ACPI\GTA8002*' -or $_.InstanceId -like 'ACPI\SPRD0002*' -or $_.Class -eq 'SDHost' -or $_.Class -eq 'SDIO' -or $_.Class -eq 'SDStorage' -or $_.FriendlyName -match 'SDIO|SD Host|SDA' } | Format-Table Status,Class,FriendlyName,InstanceId,Problem -AutoSize | Out-String -Width 220 | Write-Output
} catch { Write-Output ("sd pnp query failed: " + $_.Exception.Message) }
& reg query 'HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\GTA8002' /s 2>&1 | ForEach-Object { Write-Output $_ }
& reg query 'HKLM\SYSTEM\CurrentControlSet\Services\sdport' /s 2>&1 | ForEach-Object { Write-Output $_ }
& reg query 'HKLM\SYSTEM\CurrentControlSet\Services\sdbus' /s 2>&1 | ForEach-Object { Write-Output $_ }
if (Test-Path 'C:\Windows\INF\setupapi.dev.log') {
  Write-Output '--- setupapi gta8sdio/GTA8002 ---'
  Select-String -Path 'C:\Windows\INF\setupapi.dev.log' -Pattern 'gta8sdio|GTA8002|sdport' -Context 2,6 -ErrorAction SilentlyContinue | Select-Object -Last 12 | ForEach-Object { Write-Output $_.Line; $_.Context.PostContext | ForEach-Object { Write-Output $_ } }
}

Sec 'gta8wcn'
& reg query 'HKLM\SYSTEM\CurrentControlSet\Services\gta8wcn' /s 2>&1 | ForEach-Object { Write-Output $_ }
& reg query 'HKLM\SYSTEM\CurrentControlSet\Services\gta8wcnflt' /s 2>&1 | ForEach-Object { Write-Output $_ }
& sc.exe query gta8wcn 2>&1 | ForEach-Object { Write-Output $_ }
& sc.exe qc gta8wcn 2>&1 | ForEach-Object { Write-Output $_ }
& sc.exe query gta8wcnflt 2>&1 | ForEach-Object { Write-Output $_ }
& sc.exe qc gta8wcnflt 2>&1 | ForEach-Object { Write-Output $_ }
& reg query 'HKLM\SYSTEM\CurrentControlSet\Enum\SD' /s 2>&1 | ForEach-Object { Write-Output $_ }
try {
  Get-PnpDevice | Where-Object { $_.InstanceId -like 'SD\VID_0000*' -or $_.InstanceId -like 'ACPI\GTA8002*' } | Format-Table Status,Class,FriendlyName,InstanceId,Problem -AutoSize | Out-String -Width 240 | Write-Output
} catch { Write-Output ("gta8wcn pnp query failed: " + $_.Exception.Message) }
if (Test-Path 'C:\Windows\INF\setupapi.dev.log') {
  Write-Output '--- setupapi gta8wcn/gta8wcnflt ---'
  Select-String -Path 'C:\Windows\INF\setupapi.dev.log' -Pattern 'gta8wcn|gta8wcnflt' -Context 2,8 -ErrorAction SilentlyContinue | Select-Object -Last 24 | ForEach-Object { Write-Output $_.Line; $_.Context.PostContext | ForEach-Object { Write-Output $_ } }
}
Write-Output '--- minidump listing ---'
if (Test-Path 'C:\Windows\Minidump') {
  Get-ChildItem 'C:\Windows\Minidump' -ErrorAction SilentlyContinue | Format-Table Name,Length,LastWriteTime -AutoSize | Out-String | Write-Output
} else { Write-Output 'no C:\Windows\Minidump' }
if (Test-Path 'C:\Windows\MEMORY.DMP') { Write-Output ("MEMORY.DMP present " + (Get-Item 'C:\Windows\MEMORY.DMP').Length + " bytes") }
Sec 'eventlog recent bugcheck'
try {
  Get-WinEvent -FilterHashtable @{ LogName = 'System'; StartTime = (Get-Date).AddMinutes(-30) } -MaxEvents 300 -ErrorAction SilentlyContinue |
    Where-Object { $_.ProviderName -match 'BugCheck' -or $_.Id -in 41,1001,6008,7000,7009,7011,7026 } |
    Select-Object -First 20 TimeCreated, ProviderName, Id, LevelDisplayName, Message | Format-List | Out-String -Width 220 | Write-Output
} catch { Write-Output ("eventlog bugcheck query failed: " + $_.Exception.Message) }

Write-Output 'DIAG_DONE'
