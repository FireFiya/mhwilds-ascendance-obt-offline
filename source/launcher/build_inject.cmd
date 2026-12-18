@echo off
setlocal
if not defined VSCMD_ARG_TGT_ARCH call "%~dp0..\msvc_env.cmd"
if errorlevel 1 exit /b 1
cd /d "%~dp0"
cl /nologo /O2 /EHsc /std:c++17 inject_launcher.cpp /Fo:inject_launcher.obj /Fe:inject_launcher.exe /link psapi.lib
if errorlevel 1 exit /b 1
cl /nologo /O2 /EHsc /std:c++17 play_offline.cpp /Fo:Play_Offline.obj /Fe:Play_Offline.exe /link /SUBSYSTEM:WINDOWS user32.lib
exit /b %errorlevel%
