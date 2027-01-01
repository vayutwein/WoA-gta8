$ErrorActionPreference = 'Continue'
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..\..\..\..')).Path
$outDir = Join-Path $repoRoot 'out'
if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }
$log = Join-Path $outDir 'gta8_ums_gpu_deploy.log'
"=== gta8_ums_gpu_deploy $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') ===" | Set-Content -Path $log -Encoding UTF8
function L($m) { Add-Content -Path $log -Value ([string]$m) -Encoding UTF8 }

& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'gta8_ums_offline_driver_gpu.ps1') *>&1 | ForEach-Object { L $_ }
L "offline_driver_exit=$LASTEXITCODE"

L '--- rawflash boot-gta8.img ---'
& powershell -NoProfile -ExecutionPolicy Bypass -Command "& '$(Join-Path $PSScriptRoot 'gta8_rawflash.ps1')' -ExpectedOld ''" *>&1 | ForEach-Object { L $_ }
L "rawflash_exit=$LASTEXITCODE"
L 'UMS_GPU_DEPLOY_DONE'
