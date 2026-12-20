@echo off
setlocal
cd /d "%~dp0"
if not defined VCPKG_ROOT set "VCPKG_ROOT=C:\vcpkg"
set "CMAKE=cmake"
where cmake >nul 2>nul || set "CMAKE=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
rem Everything large stays outside the (OneDrive) project folder.
set "BUILD=C:\dev\_build\FSR4Standalone"
set "DIST=%BUILD%\dist"
set "FFXSDK=C:\dev\FidelityFX-SDK\GPUOpen-LibrariesAndSDKs-FidelityFX-SDK-7539ae8\Kits\FidelityFX\signedbin"
if not exist "%BUILD%" mkdir "%BUILD%"

rem Earlier builds put dist\ and copies of the two large AMD DLLs in the project folder: move them out.
if exist dist if not exist "%BUILD%\old_dist" move dist "%BUILD%\old_dist" >nul
for %%F in (amd_fidelityfx_upscaler_dx12.dll amd_fidelityfx_framegeneration_dx12.dll) do if exist "extern\FidelityFX\bin\%%F" move /Y "extern\FidelityFX\bin\%%F" "%BUILD%\" >nul

del build.status 2>nul
echo running> build.status
echo === %DATE% %TIME% VCPKG_ROOT=%VCPKG_ROOT% CMAKE=%CMAKE% > build.log
"%CMAKE%" --preset release >> build.log 2>&1
if errorlevel 1 goto fail
"%CMAKE%" --build "%BUILD%" --config RelWithDebInfo >> build.log 2>&1
if errorlevel 1 goto fail
if exist "%DIST%" rmdir /s /q "%DIST%"
mkdir "%DIST%\SKSE\Plugins\FSR4Standalone"
copy /Y "%BUILD%\RelWithDebInfo\FSR4Standalone.dll" "%DIST%\SKSE\Plugins\" >> build.log
copy /Y "%BUILD%\RelWithDebInfo\FSR4Standalone.pdb" "%DIST%\SKSE\Plugins\" >> build.log
copy /Y package\FSR4Standalone.ini "%DIST%\SKSE\Plugins\" >> build.log
copy /Y extern\FidelityFX\bin\amd_fidelityfx_loader_dx12.dll "%DIST%\SKSE\Plugins\FSR4Standalone\" >> build.log
copy /Y "%FFXSDK%\amd_fidelityfx_upscaler_dx12.dll" "%DIST%\SKSE\Plugins\FSR4Standalone\" >> build.log
copy /Y "%FFXSDK%\amd_fidelityfx_framegeneration_dx12.dll" "%DIST%\SKSE\Plugins\FSR4Standalone\" >> build.log
rem Intel XeSS 3 runtime (SR, FG, XeLL) from the local SDK checkout.
mkdir "%DIST%\SKSE\Plugins\FSR4Standalone\xess"
for %%F in (libxess.dll libxess_fg.dll libxell.dll) do copy /Y "C:\dev\xess\bin\%%F" "%DIST%\SKSE\Plugins\FSR4Standalone\xess\" >> build.log || goto fail
rem NVIDIA Streamline runtime (DLSS, DLSS-G, Reflex), fetched by fetch_deps.bat.
set "SLBIN=C:\dev\_deps\streamline-2.14.16\bin\x64"
if not exist "%SLBIN%\sl.interposer.dll" (echo Streamline missing - run fetch_deps.bat first >> build.log & goto fail)
mkdir "%DIST%\SKSE\Plugins\FSR4Standalone\streamline"
for %%F in (sl.interposer.dll sl.common.dll sl.dlss.dll sl.dlss_g.dll sl.reflex.dll sl.pcl.dll nvngx_dlss.dll nvngx_dlssg.dll) do copy /Y "%SLBIN%\%%F" "%DIST%\SKSE\Plugins\FSR4Standalone\streamline\" >> build.log || goto fail
echo ok> build.status
echo BUILD OK - mod files in %DIST%
exit /b 0
:fail
echo fail> build.status
echo BUILD FAILED - see build.log
exit /b 1
