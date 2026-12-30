@echo off
rem Builds the versioned Windows x64 Release package:
rem   dist\msix-transport-<version>-windows-x64.zip  and  .zip.sha256
setlocal
call "%~dp0vsenv.cmd" || exit /b 1
pushd "%~dp0.."
cmake --preset windows-x64 || goto :fail
cmake --build --preset release || goto :fail
cpack -C Release --config build\windows-x64\CPackConfig.cmake || goto :fail
for %%Z in (dist\msix-transport-*-windows-x64.zip) do (
    cmake -E sha256sum "%%Z" > "%%Z.sha256"
    type "%%Z.sha256"
)
popd
exit /b 0
:fail
popd
exit /b 1
