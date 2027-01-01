# Step 2: offline Windows image configuration (UMS session).
#
# - DISM-adds signed INF drivers present under
#   Platform/Samsung/ums512/gta8/Windows/<driver>/signed
#   (sprdsdhc is required; gta8himax, gta8batt, gta8sdio, gta8wcn are optional)
# - installs gta8ppm.sys as a boot-start kernel service (if signed present)
# - copies optional wcnmodem.bin into the driver folder (out/firmware/wcnmodem.bin)
# - applies SYSTEM/SOFTWARE hive tweaks (SanPolicy, crash dump, no BitLocker,
#   BypassNRO, tablet tips, no first-logon animation)
# - installs the test signing certificate into Root, TrustedPublisher, AuthRoot
# - writes unattend.xml (local admin, empty password, autologon)
#
# Build and sign the drivers first (see driver READMEs / root README).
# Usage:
#   powershell -ExecutionPolicy Bypass -File tools/install/winprep-2-configure.ps1
param(
    [string]$WindowsDrive = 'W:',
    [string]$DriversRoot = '',
    [string]$DriverNames = 'sprdsdhc,gta8himax,gta8batt,gta8sdio,gta8wcn',
    [string]$WcnFirmware = '',
    [string]$UserName = 'gta8',
    [string]$ComputerName = 'GTA8-WIN11',
    [string]$TimeZone = 'UTC'
)

$ErrorActionPreference = 'Stop'
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if (-not $DriversRoot) {
    $DriversRoot = Join-Path $repoRoot 'Platform\Samsung\ums512\gta8\Windows'
}
if (-not $WcnFirmware) {
    $WcnFirmware = Join-Path $repoRoot 'out\firmware\wcnmodem.bin'
}
$logDir = Join-Path $repoRoot 'out'
New-Item -ItemType Directory -Force -Path $logDir | Out-Null
$log = Join-Path $logDir 'gta8-winprep.log'
function Log($m) {
    $line = "$(Get-Date -Format 'HH:mm:ss') $m"
    Write-Host $line
    Add-Content -Path $log -Value $line -Encoding UTF8
}

$sysHivePath = "$WindowsDrive\Windows\System32\config\SYSTEM"
$swHivePath = "$WindowsDrive\Windows\System32\config\SOFTWARE"
if (-not (Test-Path $sysHivePath)) { throw "Windows image not applied on $WindowsDrive ($sysHivePath missing)" }
Log "===== WINPREP STEP 2 $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') ====="

# --- 1. Driver injection ---
$certPath = $null
$sysDriversDir = "$WindowsDrive\Windows\System32\drivers"
New-Item -ItemType Directory -Force -Path $sysDriversDir | Out-Null
foreach ($name in ($DriverNames -split ',')) {
    $name = $name.Trim()
    if (-not $name) { continue }
    if ($name -eq 'gta8ppm') { continue }
    $drvDir = Join-Path $DriversRoot "$name\signed"
    $inf = Join-Path $drvDir "$name.inf"
    if (-not (Test-Path $inf)) {
        if ($name -eq 'sprdsdhc') { throw "Required driver INF missing: $inf" }
        Log "SKIP ${name}: signed INF missing ($inf)"
        continue
    }
    if (-not $certPath) {
        $c = Join-Path $drvDir 'gta8_test.cer'
        if (Test-Path $c) { $certPath = $c }
    }
    Log "Injecting driver $name ($inf)"
    Get-ChildItem $drvDir -File | ForEach-Object {
        Log ("  file {0} {1} bytes sha256 {2}" -f $_.Name, $_.Length, (Get-FileHash $_.FullName -Algorithm SHA256).Hash)
    }
    & dism.exe /English "/Image:$WindowsDrive\" /Add-Driver "/Driver:$inf" /ForceUnsigned /LogLevel:3 2>&1 | ForEach-Object { Log "  $_" }
    if ($LASTEXITCODE -ne 0) { throw "dism Add-Driver failed for $name ($LASTEXITCODE)" }
    Get-ChildItem $drvDir -Filter '*.sys' -File | ForEach-Object {
        $dst = Join-Path $sysDriversDir $_.Name
        Copy-Item $_.FullName $dst -Force
        Log ("  copied {0} -> {1} ({2} bytes sha256 {3})" -f $_.Name, $dst, (Get-Item $dst).Length, (Get-FileHash $dst -Algorithm SHA256).Hash)
    }
    if ($name -eq 'gta8wcn') {
        if (Test-Path $WcnFirmware) {
            $gcn = Join-Path $sysDriversDir 'gcn'
            New-Item -ItemType Directory -Force -Path $gcn | Out-Null
            $fwDst = Join-Path $gcn 'wcnmodem.bin'
            Copy-Item $WcnFirmware $fwDst -Force
            Log ("  copied wcnmodem.bin -> {0} ({1} bytes)" -f $fwDst, (Get-Item $fwDst).Length)
        } else {
            Log "  WARN: $WcnFirmware not found; gta8wcn will boot without the fallback firmware"
        }
    }
}
Get-ChildItem "$WindowsDrive\Windows\System32\DriverStore\FileRepository" -Directory -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '^(sprdsdhc|gta8)' } | ForEach-Object {
    Log "  DriverStore: $($_.Name)"
}

# --- 2. gta8ppm boot-start kernel service (no INF) ---
$ppmSys = Join-Path $DriversRoot 'gta8ppm\signed\gta8ppm.sys'
$ppmPresent = Test-Path $ppmSys
if ($ppmPresent) {
    Copy-Item $ppmSys (Join-Path $sysDriversDir 'gta8ppm.sys') -Force
    Log ("gta8ppm.sys -> {0} (sha256 {1})" -f (Join-Path $sysDriversDir 'gta8ppm.sys'), (Get-FileHash (Join-Path $sysDriversDir 'gta8ppm.sys') -Algorithm SHA256).Hash)
} else {
    Log "SKIP gta8ppm service: $ppmSys missing"
}

# --- 3. SYSTEM hive tweaks ---
Log 'Loading SYSTEM hive...'
& reg.exe load HKLM\W11_SYS $sysHivePath | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'reg load SYSTEM failed' }
try {
    & reg.exe add 'HKLM\W11_SYS\ControlSet001\Services\partmgr\Parameters' /v SanPolicy /t REG_DWORD /d 1 /f | Out-Null
    & reg.exe add 'HKLM\W11_SYS\ControlSet001\Control\CrashControl' /v AutoReboot /t REG_DWORD /d 0 /f | Out-Null
    & reg.exe add 'HKLM\W11_SYS\ControlSet001\Control\CrashControl' /v CrashDumpEnabled /t REG_DWORD /d 7 /f | Out-Null
    & reg.exe add 'HKLM\W11_SYS\ControlSet001\Control\CrashControl' /v AlwaysKeepMemoryDump /t REG_DWORD /d 1 /f | Out-Null
    & reg.exe add 'HKLM\W11_SYS\ControlSet001\Control\CrashControl' /v DisplayParameters /t REG_DWORD /d 1 /f | Out-Null
    & reg.exe add 'HKLM\W11_SYS\ControlSet001\Control\CrashControl' /v LogEvent /t REG_DWORD /d 1 /f | Out-Null
    & reg.exe add 'HKLM\W11_SYS\ControlSet001\Control\BitLocker' /v PreventDeviceEncryption /t REG_DWORD /d 1 /f | Out-Null
    if ($ppmPresent) {
        $svc = 'HKLM\W11_SYS\ControlSet001\Services\gta8ppm'
        & reg.exe add $svc /v Type /t REG_DWORD /d 1 /f | Out-Null
        & reg.exe add $svc /v Start /t REG_DWORD /d 0 /f | Out-Null
        & reg.exe add $svc /v ErrorControl /t REG_DWORD /d 1 /f | Out-Null
        & reg.exe add $svc /v ImagePath /t REG_EXPAND_SZ /d '\SystemRoot\System32\drivers\gta8ppm.sys' /f | Out-Null
        & reg.exe add $svc /v DisplayName /t REG_SZ /d 'GTA8 CPPC PPM Helper' /f | Out-Null
        Log 'gta8ppm service registered (type=kernel, start=boot)'
    }
    Log 'SYSTEM tweaks applied'
} finally {
    [gc]::Collect(); [gc]::WaitForPendingFinalizers()
    & reg.exe unload HKLM\W11_SYS | Out-Null
}

# --- 4. SOFTWARE hive tweaks + test certificate ---
if (-not $certPath) {
    $certPath = Get-ChildItem $DriversRoot -Recurse -File -Filter 'gta8_test.cer' -ErrorAction SilentlyContinue |
        Select-Object -First 1 -ExpandProperty FullName
}
if (-not $certPath) { throw 'gta8_test.cer not found in any signed driver directory; run sign.ps1 first' }
Log "Using test certificate: $certPath"
$cer = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($certPath)
$thumb = $cer.Thumbprint
$bytes = [System.IO.File]::ReadAllBytes($certPath)
Log "Cert thumbprint: $thumb"

Log 'Loading SOFTWARE hive...'
& reg.exe load HKLM\W11_SW $swHivePath | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'reg load SOFTWARE failed' }
try {
    & reg.exe add 'HKLM\W11_SW\Microsoft\Windows\CurrentVersion\OOBE' /v BypassNRO /t REG_DWORD /d 1 /f | Out-Null
    & reg.exe add 'HKLM\W11_SW\Microsoft\TabletTip\1.7' /v EnableDesktopModeAutoInvoke /t REG_DWORD /d 1 /f | Out-Null
    & reg.exe add 'HKLM\W11_SW\Microsoft\TabletTip\1.7' /v TipbandDesiredVisibility /t REG_DWORD /d 1 /f | Out-Null
    & reg.exe add 'HKLM\W11_SW\Microsoft\Windows\CurrentVersion\Policies\System' /v EnableFirstLogonAnimation /t REG_DWORD /d 0 /f | Out-Null

    $swKey = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('W11_SW', $true)
    foreach ($store in @('Microsoft\SystemCertificates\Root\Certificates', 'Microsoft\SystemCertificates\TrustedPublisher\Certificates', 'Microsoft\SystemCertificates\AuthRoot\Certificates')) {
        $k = $swKey.CreateSubKey("$store\$thumb")
        $k.SetValue('Blob', $bytes, [Microsoft.Win32.RegistryValueKind]::Binary)
        $k.Close()
        Log "  cert added to $store"
    }
    $swKey.Close()
} finally {
    [gc]::Collect(); [gc]::WaitForPendingFinalizers()
    & reg.exe unload HKLM\W11_SW | Out-Null
}

# Re-load and check that the cert blob really landed.
& reg.exe load HKLM\W11_SW $swHivePath | Out-Null
$val = & reg.exe query "HKLM\W11_SW\Microsoft\SystemCertificates\Root\Certificates\$thumb" /v Blob 2>&1 | Out-String
Log "Cert registry check: $($val.Trim().Substring(0, [Math]::Min(160, $val.Trim().Length)))"
[gc]::Collect(); [gc]::WaitForPendingFinalizers()
& reg.exe unload HKLM\W11_SW | Out-Null

# --- 5. unattend.xml (skip OOBE, local admin, autologon) ---
$unattend = @'
<?xml version="1.0" encoding="utf-8"?>
<unattend xmlns="urn:schemas-microsoft-com:unattend" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
  <settings pass="specialize">
    <component name="Microsoft-Windows-Shell-Setup" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <ComputerName>__COMPUTERNAME__</ComputerName>
      <TimeZone>__TIMEZONE__</TimeZone>
    </component>
  </settings>
  <settings pass="oobeSystem">
    <component name="Microsoft-Windows-International-Core" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <InputLocale>en-US</InputLocale>
      <SystemLocale>en-US</SystemLocale>
      <UILanguage>en-US</UILanguage>
      <UserLocale>en-US</UserLocale>
    </component>
    <component name="Microsoft-Windows-Shell-Setup" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <OOBE>
        <HideEULAPage>true</HideEULAPage>
        <HideLocalAccountScreen>true</HideLocalAccountScreen>
        <HideOEMRegistrationScreen>true</HideOEMRegistrationScreen>
        <HideOnlineAccountScreens>true</HideOnlineAccountScreens>
        <HideWirelessSetupInOOBE>true</HideWirelessSetupInOOBE>
        <ProtectYourPC>3</ProtectYourPC>
      </OOBE>
      <UserAccounts>
        <LocalAccounts>
          <LocalAccount wcm:action="add">
            <Name>__USERNAME__</Name>
            <DisplayName>__USERNAME__</DisplayName>
            <Group>Administrators</Group>
            <Password>
              <Value></Value>
              <PlainText>true</PlainText>
            </Password>
          </LocalAccount>
        </LocalAccounts>
      </UserAccounts>
      <AutoLogon>
        <Enabled>true</Enabled>
        <LogonCount>5</LogonCount>
        <Username>__USERNAME__</Username>
        <Password>
          <Value></Value>
          <PlainText>true</PlainText>
        </Password>
      </AutoLogon>
      <FirstLogonCommands>
        <SynchronousCommand wcm:action="add">
          <Order>1</Order>
          <CommandLine>reg add HKCU\Software\Microsoft\TabletTip\1.7 /v EnableDesktopModeAutoInvoke /t REG_DWORD /d 1 /f</CommandLine>
          <Description>Enable Touch Keyboard Auto-Invoke</Description>
        </SynchronousCommand>
        <SynchronousCommand wcm:action="add">
          <Order>2</Order>
          <CommandLine>reg add HKCU\Software\Microsoft\TabletTip\1.7 /v TipbandDesiredVisibility /t REG_DWORD /d 1 /f</CommandLine>
          <Description>Show Touch Keyboard Taskbar Button</Description>
        </SynchronousCommand>
        <SynchronousCommand wcm:action="add">
          <Order>3</Order>
          <CommandLine>cmd /c powercfg /change standby-timeout-ac 0 &amp; powercfg /change monitor-timeout-ac 0</CommandLine>
          <Description>Disable sleep and display timeout while on AC</Description>
        </SynchronousCommand>
      </FirstLogonCommands>
    </component>
  </settings>
</unattend>
'@
$unattend = $unattend.Replace('__USERNAME__', $UserName).Replace('__COMPUTERNAME__', $ComputerName).Replace('__TIMEZONE__', $TimeZone)
New-Item -ItemType Directory -Force -Path "$WindowsDrive\Windows\Panther" | Out-Null
Set-Content -Path "$WindowsDrive\Windows\Panther\unattend.xml" -Value $unattend -Encoding UTF8
Log "unattend.xml written ($((Get-Item "$WindowsDrive\Windows\Panther\unattend.xml").Length) bytes)"

Copy-Item $certPath "$WindowsDrive\gta8_test.cer" -Force
$sprdInf = Join-Path $DriversRoot 'sprdsdhc\signed\sprdsdhc.inf'
if (Test-Path $sprdInf) { Copy-Item $sprdInf "$WindowsDrive\gta8_sprdsdhc.inf" -Force }
Log 'STEP2_DONE'
