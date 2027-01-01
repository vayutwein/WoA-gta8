# Sign gta8wcn.sys/gta8wcnflt.sys/.inf with the test certificate and build the catalog.
# Usage: powershell -ExecutionPolicy Bypass -File sign.ps1 [-BuildDir <dir>] [-SignedDir <dir>]
param(
    [string]$BuildDir = (Join-Path $PSScriptRoot 'build'),
    [string]$SignedDir = (Join-Path $PSScriptRoot 'signed'),
    [string]$Subject = 'CN=GTA8 WoA Test',
    [string]$Wdk = 'C:\Users\vayutwein\AppData\Local\Temp\opencode\wdk'
)
$ErrorActionPreference = 'Stop'
$inf2cat = Join-Path $Wdk 'x64\c\bin\10.0.26100.0\x86\Inf2Cat.exe'
$signtool = Join-Path $Wdk 'sdk-cpp\c\bin\10.0.26100.0\x64\signtool.exe'
$inf = Join-Path $PSScriptRoot 'gta8wcn.inf'

New-Item -ItemType Directory -Force -Path $SignedDir | Out-Null
foreach ($f in 'gta8wcn.sys', 'gta8wcnflt.sys') {
    Copy-Item (Join-Path $BuildDir $f) (Join-Path $SignedDir $f) -Force
}
Copy-Item $inf (Join-Path $SignedDir 'gta8wcn.inf') -Force
Remove-Item (Join-Path $SignedDir 'gta8wcn.cat') -ErrorAction SilentlyContinue

& $inf2cat "/driver:$SignedDir" "/os:10_VB_ARM64"
"inf2cat exit=$LASTEXITCODE"
if (-not (Test-Path (Join-Path $SignedDir 'gta8wcn.cat'))) { throw 'no cat produced' }

$cert = Get-ChildItem Cert:\CurrentUser\My |
    Where-Object { $_.Subject -eq $Subject -and $_.HasPrivateKey } |
    Sort-Object NotAfter -Descending | Select-Object -First 1
if (-not $cert) { throw "test cert missing: $Subject" }
"cert thumbprint: $($cert.Thumbprint)  notAfter: $($cert.NotAfter)"
Export-Certificate -Cert $cert -FilePath (Join-Path $SignedDir 'gta8_test.cer') -Force | Out-Null

foreach ($f in @(
    (Join-Path $SignedDir 'gta8wcn.sys'),
    (Join-Path $SignedDir 'gta8wcnflt.sys'),
    (Join-Path $SignedDir 'gta8wcn.cat')
)) {
    & $signtool sign /fd SHA256 /s My /sha1 $cert.Thumbprint /d 'GTA8 WoA Test Driver' $f
    if ($LASTEXITCODE -ne 0) { throw "signtool failed: $f" }
}
Get-ChildItem $SignedDir | Format-Table Name, Length, LastWriteTime -AutoSize
foreach ($f in 'gta8wcn.sys', 'gta8wcnflt.sys', 'gta8wcn.cat') {
    "{0} sha256 {1}" -f $f, (Get-FileHash (Join-Path $SignedDir $f) -Algorithm SHA256).Hash
}
