@echo off
setlocal
call "%~dp0steam_shim\build.cmd"
if errorlevel 1 exit /b %errorlevel%
call "%~dp0launcher\build_inject.cmd"
exit /b %errorlevel%
