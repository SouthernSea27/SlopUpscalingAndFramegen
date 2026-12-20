@echo off
rem Re-creates the mod archive for the current VERSION when it is missing (never overwrites).
cd /d "%~dp0"
set /p VER=<VERSION
set "MOD=C:\dev\_releases\FSR4Standalone\SlopUpscalingAndFramegen_v%VER%.zip"
if exist "%MOD%" (echo exists %VER%> repack.status & exit /b 1)
powershell -NoProfile -Command "Compress-Archive -Path 'C:\dev\_build\FSR4Standalone\dist\SKSE' -DestinationPath '%MOD%'" || (echo fail> repack.status & exit /b 1)
echo %VER%> repack.status
