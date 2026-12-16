@echo off
setlocal EnableExtensions
title Close Monster Hunter Wilds - Offline

rem Force-closes a leftover MonsterHunterWilds.exe and inject_launcher.exe.
rem Unsaved progress is lost, so quit from the in-game menu first when you can.

call :is_running
if errorlevel 1 goto :not_running

echo This force-closes MonsterHunterWilds.exe and inject_launcher.exe.
echo Unsaved progress will be lost.
echo.
choice /C YN /M "Close them now"
if errorlevel 2 exit /b 1

taskkill /F /IM inject_launcher.exe >nul 2>nul
taskkill /F /IM MonsterHunterWilds.exe >nul 2>nul
for /L %%i in (1,1,10) do (
    call :is_running
    if errorlevel 1 goto :closed
    timeout /t 1 /nobreak >nul
)
echo.
echo [ERROR] Could not close MonsterHunterWilds.exe.
echo Right-click this file and choose Run as administrator, or use Task Manager.
pause
exit /b 1

:closed
echo Closed.
timeout /t 3 >nul
exit /b 0

:not_running
echo MonsterHunterWilds.exe is not running. Nothing to close.
timeout /t 3 >nul
exit /b 0

:is_running
rem Errorlevel 0 if MonsterHunterWilds.exe is running, 1 if not.
tasklist /FI "IMAGENAME eq MonsterHunterWilds.exe" /NH 2>nul | find /I "MonsterHunterWilds.exe" >nul
exit /b %errorlevel%
