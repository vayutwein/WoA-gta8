# Sign gta8ppm.sys with the test certificate.
# Usage: powershell -ExecutionPolicy Bypass -File sign.ps1 [-BuildDir <dir>] [-SignedDir <dir>]
param(
    [string]$BuildDir = (Join-Path $PSScriptRoot 'build'),
    [string]$SignedDir = (Join-Path $PSScriptRoot 'signed'),
    [string]$Subject = 'CN=GTA8 WoA Test',
    [string]$Wdk = 'C:\Users\vayutwein\AppData\Local\Temp\opencode\wdk'
)
$ErrorActionPreference = 'Stop'
$signtool = Join-Path $Wdk 'sdk-cpp\c\bin\10.0.26100.0\x64\signtool.exe'

New-Item -ItemType Directory -Force -Path $SignedDir | Out-Null
Copy-Item (Join-Path $BuildDir 'gta8ppm.sys') (Join-Path $SignedDir 'gta8ppm.sys') -Force

$cert = Get-ChildItem Cert:\CurrentUser\My |
    Where-Object { $_.Subject -eq $Subject -and $_.HasPrivateKey } |
    Sort-Object NotAfter -Descending | Select-Object -First 1
if (-not $cert) { throw "test cert missing: $Subject" }
"cert thumbprint: $($cert.Thumbprint)  notAfter: $($cert.NotAfter)"

$f = Join-Path $SignedDir 'gta8ppm.sys'
& $signtool sign /fd SHA256 /s My /sha1 $cert.Thumbprint /d 'GTA8 WoA Test Driver' $f
if ($LASTEXITCODE -ne 0) { throw "signtool failed: $f" }
Get-ChildItem $SignedDir | Format-Table Name, Length, LastWriteTime -AutoSize
(Get-FileHash $f -Algorithm SHA256).Hash
