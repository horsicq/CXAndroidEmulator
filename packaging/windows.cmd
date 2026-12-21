@echo off
cmake %* "-DCX_PACKAGE_SOURCE=%~dp0.." -P "%~dp0..\..\CXEmulator\packaging\package.cmake"
exit /b %errorlevel%
