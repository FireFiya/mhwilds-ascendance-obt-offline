@echo off
setlocal EnableExtensions
chcp 65001 >nul
title Monster Hunter Wilds: Ascendance - Offline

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

tasklist /FI "IMAGENAME eq MonsterHunterWilds.exe" /NH 2>nul | find /I "MonsterHunterWilds.exe" >nul
if not errorlevel 1 (
    echo [提示] 游戏已经在运行。
    echo 请先完全退出 MonsterHunterWilds，再运行本启动器。
    echo.
    pause
    exit /b 1
)

if exist "%LOG%" del /q "%LOG%" >nul 2>nul

echo 正在启动 Monster Hunter Wilds: Ascendance 离线模式...
echo 注入完成后游戏窗口会自动出现，请等待约 40 秒进入标题画面。
echo 已启用本地手柄输入模式（/HID/UseISteamInput:False）。
echo.

"%LAUNCHER%" "%GAME_EXE%" "%SHIM%" "%LOG%"
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" (
    echo.
    echo [错误] 启动失败，错误码 %RC%。
    echo 请确认没有替换demo目录里的原版 steam_api64.dll。
    echo 日志位置: "%LOG%"
    echo.
    pause
    exit /b %RC%
)

echo.
echo 游戏已启动。可以关闭本窗口。
echo 日志位置: "%LOG%"
timeout /t 5 /nobreak >nul
exit /b 0

:bad_layout
echo [错误] 没有在当前目录找到完整的离线包文件。
echo 请把压缩包里的 Play_Offline.cmd 和 mhws_offline 文件夹一起解压到demo根目录
echo （也就是 MonsterHunterWilds.exe 所在的文件夹），然后再双击 Play_Offline.cmd。
echo.
echo 当前目录: "%HERE%"
pause
exit /b 1
