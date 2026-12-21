@echo off
setlocal
set "PACKAGE_SCRIPT=%~dp0..\dep\CXEmulator\packaging\package.cmake"
if not exist "%PACKAGE_SCRIPT%" set "PACKAGE_SCRIPT=%~dp0..\..\CXEmulator\packaging\package.cmake"
cmake %* "-DCX_PACKAGE_SOURCE=%~dp0.." -P "%PACKAGE_SCRIPT%"
exit /b %errorlevel%
