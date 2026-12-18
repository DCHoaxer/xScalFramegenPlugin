@echo off
setlocal EnableExtensions EnableDelayedExpansion

cd /d "%~dp0..\.."

if not "%~1"=="" goto usage
if defined VSCMD_VER if defined UniversalCRTSdkDir if defined UCRTVersion if exist "%UniversalCRTSdkDir%Lib\%UCRTVersion%\ucrt\x64\ucrt.lib" goto toolchain_ready

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto toolchain_missing

for /f "usebackq tokens=*" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%I"
if not defined VSINSTALL goto toolchain_missing

set "WINDOWS_SDK_LIB=%ProgramFiles(x86)%\Windows Kits\10\Lib"
for /f "delims=" %%I in ('dir /b /ad /o-n "%WINDOWS_SDK_LIB%\10.*" 2^>nul') do (
    if not defined WINDOWS_SDK_VERSION (
        if exist "%WINDOWS_SDK_LIB%\%%I\ucrt\x64\ucrt.lib" if exist "%WINDOWS_SDK_LIB%\%%I\um\x64\kernel32.lib" set "WINDOWS_SDK_VERSION=%%I"
    )
)
if not defined WINDOWS_SDK_VERSION goto sdk_missing

set "VSDEVCMD=%VSINSTALL%\Common7\Tools\VsDevCmd.bat"
if not exist "%VSDEVCMD%" goto toolchain_missing
call "%VSDEVCMD%" -arch=amd64 -host_arch=amd64 -winsdk=!WINDOWS_SDK_VERSION!
if errorlevel 1 exit /b 1

:toolchain_ready
where cmake >nul 2>nul
if errorlevel 1 goto cmake_missing
where nmake >nul 2>nul
if errorlevel 1 goto toolchain_missing

cmake -S . -B build/dlss-frame-gen-plugin -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=MinSizeRel -DXSCAL_BUILD_TESTS=OFF -DXSCAL_BUILD_DLSS_FRAME_GEN_PLUGIN=ON
if errorlevel 1 exit /b 1

cmake --build build/dlss-frame-gen-plugin --target xscal_dlss_frame_gen_plugin
if errorlevel 1 exit /b 1

cmake -E make_directory "dist/Data/XSCAL/Plugins"
if errorlevel 1 exit /b 1
if exist "build\dlss-frame-gen-plugin\MinSizeRel\Data\XSCAL\Plugins\Fallout76_DLSSFrameGen.ini" del /q "build\dlss-frame-gen-plugin\MinSizeRel\Data\XSCAL\Plugins\Fallout76_DLSSFrameGen.ini"
if exist "dist\Data\XSCAL\Plugins\Fallout76_DLSSFrameGen.ini" del /q "dist\Data\XSCAL\Plugins\Fallout76_DLSSFrameGen.ini"
cmake -E copy_directory "build/dlss-frame-gen-plugin/MinSizeRel/Data/XSCAL/Plugins" "dist/Data/XSCAL/Plugins"
if errorlevel 1 exit /b 1

echo.
echo Build complete: dist\Data\XSCAL\Plugins\Fallout76_DLSSFrameGen.dll and runtime assets
exit /b 0

:usage
echo Usage: build.bat
exit /b 2

:toolchain_missing
echo Error: an x64 Visual C++ toolchain was not found.
echo Install Visual Studio Build Tools with the C++ workload,
echo or run this script from an x64 Visual Studio developer prompt.
exit /b 1

:sdk_missing
echo Error: no complete Windows SDK with x64 UCRT and UM libraries was found.
exit /b 1

:cmake_missing
echo Error: CMake was not found on PATH.
exit /b 1
