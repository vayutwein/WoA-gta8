@echo off
setlocal
set LOG=C:\gta8_agent.log
echo ==== agent %DATE% %TIME% ==== >> "%LOG%"
powershell -NoProfile -Command "Set-Date -Date '2027-01-01 12:00:00'" >> "%LOG%" 2>&1
echo clock after set: %DATE% %TIME% >> "%LOG%"
ping -n 4 127.0.0.1 >nul
if exist C:\gta8_mount.ps1 call :mount
if not exist C:\esp\gta8_run.cmd ping -n 3 127.0.0.1 >nul
if not exist C:\esp\gta8_run.cmd if exist C:\gta8_mount.ps1 call :mount
if exist C:\esp\gta8_run.cmd (
  call C:\esp\gta8_run.cmd >> "%LOG%" 2>&1
) else (
  echo C:\esp\gta8_run.cmd missing >> "%LOG%"
)
if exist C:\esp\logs if exist "%LOG%" copy /y "%LOG%" C:\esp\logs\gta8_agent.log >nul 2>&1
echo ==== agent done %DATE% %TIME% ==== >> "%LOG%"
exit /b 0
:mount
powershell -NoProfile -ExecutionPolicy Bypass -File C:\gta8_mount.ps1 >> "%LOG%" 2>&1
exit /b 0