@echo off
setlocal
if not defined VSCMD_ARG_TGT_ARCH call "%~dp0..\msvc_env.cmd"
if errorlevel 1 exit /b 1
cd /d "%~dp0"
cl /nologo /O2 /EHsc /std:c++17 inject_launcher.cpp /Fo:inject_launcher.obj /Fe:inject_launcher.exe /link psapi.lib
if errorlevel 1 exit /b 1
cl /nologo /O2 /utf-8 start_offline.c /Fo:start_offline.obj /Fe:Start_Offline.exe /link /SUBSYSTEM:WINDOWS advapi32.lib user32.lib
exit /b %errorlevel%
