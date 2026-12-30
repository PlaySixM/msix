@echo off
rem Loads the MSVC x64 developer environment and sets VCPKG_ROOT to the
rem Visual Studio bundled vcpkg when VCPKG_ROOT is not already set.
rem Override the Visual Studio location by setting MSIX_VS beforehand.
setlocal EnableDelayedExpansion
if defined MSIX_VS goto :found
set "PF86=%ProgramFiles(x86)%"
for %%R in ("!PF86!" "%ProgramFiles%") do for %%E in (BuildTools Community Professional Enterprise) do (
    if not defined MSIX_VS if exist "%%~R\Microsoft Visual Studio\2022\%%E\VC\Auxiliary\Build\vcvars64.bat" set "MSIX_VS=%%~R\Microsoft Visual Studio\2022\%%E"
)
if not defined MSIX_VS (
    echo [msix] Visual Studio 2022 with the C++ x64 toolset was not found. Set MSIX_VS. 1>&2
    exit /b 1
)
:found
endlocal & set "MSIX_VS=%MSIX_VS%"
call "%MSIX_VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
if not defined VCToolsInstallDir (
    echo [msix] vcvars64.bat failed. 1>&2
    exit /b 1
)
if not defined VCPKG_ROOT if exist "%MSIX_VS%\VC\vcpkg\vcpkg.exe" set "VCPKG_ROOT=%MSIX_VS%\VC\vcpkg"
exit /b 0
