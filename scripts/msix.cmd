@echo off
rem Runs a command inside the MSVC developer environment, e.g.
rem   scripts\msix.cmd cmake --preset release
setlocal
call "%~dp0vsenv.cmd" || exit /b 1
%*
