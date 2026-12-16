@echo off
setlocal EnableExtensions
title Monster Hunter Wilds: Ascendance - Offline

rem Fixed copy of Play_Offline.cmd: Windows (CRLF) line endings, ASCII text only, no chcp.
rem The original used Unix (LF) line endings plus UTF-8 Chinese text, which cmd.exe misreads.
rem Added: if a leftover MonsterHunterWilds.exe is running, offers to force-close it first.

set "HERE=%~dp0"
set "GAME_EXE=%HERE%MonsterHunterWilds.exe"
set "MOD_DIR=%HERE%mhws_offline"
set "LAUNCHER=%MOD_DIR%\inject_launcher.exe"
set "SHIM=%MOD_DIR%\mhws_steam_shim.dll"
set "ASSET_MARKER=%MOD_DIR%\assets\countries.json"
set "LOG=%MOD_DIR%\steam_shim_calls.log"

if not exist "%GAME_EXE%" goto :bad_layout
if not exist "%LAUNCHER%" goto :bad_layout
if not exist "%SHIM%" goto :bad_layout
if not exist "%ASSET_MARKER%" goto :bad_layout

call :is_running
if errorlevel 1 goto :launch

echo [!] MonsterHunterWilds.exe is already running, probably left over from an earlier launch.
echo     If you are still playing, press N and quit from the game menu first.
echo.
choice /C YN /M "Force-close it now and continue"
if errorlevel 2 exit /b 1
call :force_close
if errorlevel 1 goto :close_failed
echo Closed. Continuing...
echo.

:launch
if exist "%LOG%" del /q "%LOG%" >nul 2>nul

echo Starting Monster Hunter Wilds: Ascendance in offline mode...
echo The game window appears after injection. The title screen takes about 40 seconds.
echo.

"%LAUNCHER%" "%GAME_EXE%" "%SHIM%" "%LOG%"
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" (
    echo.
    echo [ERROR] Launch failed, error code %RC%.
    echo Make sure steam_api64.dll in the demo folder is the original file.
    echo Log: "%LOG%"
    echo.
    pause
    exit /b %RC%
)

echo.
echo Game started. You can close this window.
echo Log: "%LOG%"
timeout /t 5 /nobreak >nul
exit /b 0

:close_failed
echo.
echo [ERROR] Could not close MonsterHunterWilds.exe.
echo Close it in Task Manager, Details tab, then run this file again.
echo.
pause
exit /b 1

:bad_layout
echo [ERROR] Offline package files were not found next to this file.
echo Put Play_Offline.cmd and the mhws_offline folder in the demo root folder
echo (the folder that contains MonsterHunterWilds.exe), then run it again.
echo.
echo Current folder: "%HERE%"
pause
exit /b 1

:is_running
rem Errorlevel 0 if MonsterHunterWilds.exe is running, 1 if not.
tasklist /FI "IMAGENAME eq MonsterHunterWilds.exe" /NH 2>nul | find /I "MonsterHunterWilds.exe" >nul
exit /b %errorlevel%

:force_close
rem Ends the launcher and the game, then waits up to 10 seconds. Errorlevel 0 = closed.
taskkill /F /IM inject_launcher.exe >nul 2>nul
taskkill /F /IM MonsterHunterWilds.exe >nul 2>nul
for /L %%i in (1,1,10) do (
    call :is_running
    if errorlevel 1 exit /b 0
    timeout /t 1 /nobreak >nul
)
exit /b 1
