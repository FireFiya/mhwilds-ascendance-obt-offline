@echo off
setlocal
if not defined VSCMD_ARG_TGT_ARCH call "%~dp0..\msvc_env.cmd"
if errorlevel 1 exit /b 1
cd /d "%~dp0"
cl /nologo /O2 /EHsc /std:c++17 /c steam_shim.cpp /Fo:steam_shim.obj
if errorlevel 1 exit /b 1
ml64 /nologo /c trampoline.asm /Fo:trampoline.obj
if errorlevel 1 exit /b 1
link /nologo /DLL /DEF:steam_shim.def /OUT:mhws_steam_shim.dll steam_shim.obj trampoline.obj psapi.lib bcrypt.lib advapi32.lib
exit /b %errorlevel%
