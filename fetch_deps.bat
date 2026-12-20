@echo off
rem Downloads third-party runtimes that are too large to keep in the project folder.
rem Everything goes to C:\dev\_deps (outside OneDrive). Safe to re-run: skips what exists.
setlocal
cd /d "%~dp0"
set "DEPS=C:\dev\_deps"
if not exist "%DEPS%" mkdir "%DEPS%"
echo running> fetch_deps.status
echo === %DATE% %TIME% > fetch_deps.log

set "SLVER=2.14.16"
set "SLDIR=%DEPS%\streamline-%SLVER%"
if not exist "%SLDIR%\bin\x64" (
  echo Downloading Streamline SDK %SLVER% ... >> fetch_deps.log
  curl.exe -L --fail -o "%DEPS%\streamline-%SLVER%.zip" "https://github.com/NVIDIA-RTX/Streamline/releases/download/v%SLVER%/streamline-sdk-v%SLVER%.zip" >> fetch_deps.log 2>&1 || goto fail
  mkdir "%SLDIR%"
  tar -xf "%DEPS%\streamline-%SLVER%.zip" -C "%SLDIR%" >> fetch_deps.log 2>&1 || goto fail
)
dir /s /b "%SLDIR%\bin\x64" > "%DEPS%\streamline-%SLVER%-files.txt" 2>&1
dir /s /b "%SLDIR%\lib" >> "%DEPS%\streamline-%SLVER%-files.txt" 2>&1
echo ok> fetch_deps.status
echo FETCH OK
exit /b 0
:fail
echo fail> fetch_deps.status
echo FETCH FAILED - see fetch_deps.log
exit /b 1
