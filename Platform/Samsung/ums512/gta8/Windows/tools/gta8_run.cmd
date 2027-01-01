@echo off
setlocal
set E=C:\esp\logs
if not exist C:\esp\logs mkdir C:\esp\logs
echo ===== gta8_run %DATE% %TIME% ===== > "%E%\gta8_run.log"
if exist C:\esp\gta8_diag.ps1 powershell -NoProfile -ExecutionPolicy Bypass -File C:\esp\gta8_diag.ps1 > "%E%\gta8_diag.log" 2>&1
echo [diag done] >> "%E%\gta8_run.log"
if exist C:\esp\gta8_ppm.ps1 powershell -NoProfile -ExecutionPolicy Bypass -File C:\esp\gta8_ppm.ps1 > "%E%\gta8_ppm_console.log" 2>&1
if exist C:\gta8_ppm.log copy /y C:\gta8_ppm.log "%E%\gta8_ppm_boot.log" >nul 2>&1
if exist C:\gta8_batt.log copy /y C:\gta8_batt.log "%E%\gta8_batt.log" >nul 2>&1
if exist C:\gta8_touch.log copy /y C:\gta8_touch.log "%E%\gta8_touch.log" >nul 2>&1
if exist C:\gta8_gpu.log copy /y C:\gta8_gpu.log "%E%\gta8_gpu.log" >nul 2>&1
echo [run done] >> "%E%\gta8_run.log"
endlocal
