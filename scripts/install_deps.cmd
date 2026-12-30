@echo off
rem Builds the pinned third-party dependencies (vcpkg.json) into vcpkg_installed\.
rem CMake configure does the same automatically; this script exists to pre-build them.
setlocal
call "%~dp0vsenv.cmd" || exit /b 1
if not defined VCPKG_ROOT (
    echo [msix] VCPKG_ROOT is not set and no Visual Studio bundled vcpkg was found. 1>&2
    exit /b 1
)
pushd "%~dp0.."
"%VCPKG_ROOT%\vcpkg.exe" install --triplet x64-windows-msix --host-triplet x64-windows-msix --overlay-triplets=cmake/triplets --x-install-root=vcpkg_installed %*
set RC=%ERRORLEVEL%
popd
exit /b %RC%
