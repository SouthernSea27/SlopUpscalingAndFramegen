@echo off
rem Packs the built mod (archive root = SKSE\...) and the source into versioned zips in
rem C:\dev\_releases\FSR4Standalone (outside OneDrive). Version from VERSION (or first argument).
rem Never overwrites an archive.
setlocal
cd /d "%~dp0"
set "DIST=C:\dev\_build\FSR4Standalone\dist"
set "OUT=C:\dev\_releases\FSR4Standalone"
if not exist "%OUT%" mkdir "%OUT%"

rem Archives from earlier runs were written into the project folder: move them out.
for %%Z in (FSR4Standalone_*.zip) do if not exist "%OUT%\%%Z" move "%%Z" "%OUT%\" >nul

set "VER=%~1"
if "%VER%"=="" set /p VER=<VERSION
set "MOD=%OUT%\SlopUpscalingAndFramegen_v%VER%.zip"
set "PDB=%OUT%\SlopUpscalingAndFramegen_pdb_v%VER%.zip"
set "SRC=%OUT%\SlopUpscalingAndFramegen_source_v%VER%.zip"
if exist "%MOD%" (echo %MOD% already exists - bump VERSION & echo exists %VER%> package.status & exit /b 1)
if exist "%PDB%" (echo %PDB% already exists - bump VERSION & echo exists %VER%> package.status & exit /b 1)
if exist "%SRC%" (echo %SRC% already exists - bump VERSION & echo exists %VER%> package.status & exit /b 1)
if not exist "%DIST%\SKSE\Plugins\FSR4Standalone.dll" (echo Missing %DIST%\SKSE\Plugins\FSR4Standalone.dll & echo nodll %VER%> package.status & exit /b 1)
if not exist "%DIST%\SKSE\Plugins\FSR4Standalone.pdb" (echo Missing %DIST%\SKSE\Plugins\FSR4Standalone.pdb & echo nopdb %VER%> package.status & exit /b 1)

powershell -NoProfile -Command "$v='%VER%'.Trim(); $dll='%DIST%\SKSE\Plugins\FSR4Standalone.dll'; $vi=(Get-Item $dll).VersionInfo; $fv=if($vi.FileVersion){$vi.FileVersion.Trim()}else{''}; $pv=if($vi.ProductVersion){$vi.ProductVersion.Trim()}else{''}; if($fv -ne $v -or $pv -ne $v){ Write-Error \"DLL version mismatch: FileVersion='$fv' ProductVersion='$pv' expected '$v'\"; exit 1 }; Write-Host \"Verified DLL version: $fv\""
if errorlevel 1 (echo vermismatch %VER%> package.status & exit /b 1)

set "MOD_TMP=%MOD%.tmp"
set "PDB_TMP=%PDB%.tmp"
set "SRC_TMP=%SRC%.tmp"
set "MOD_DONE="
set "PDB_DONE="
set "SRC_DONE="
del "%MOD_TMP%" "%PDB_TMP%" "%SRC_TMP%" 2>nul

powershell -NoProfile -Command "Add-Type -A System.IO.Compression.FileSystem; $z=[IO.Compression.ZipFile]::Open('%MOD_TMP%','Create'); try { $root=(Resolve-Path '%DIST%').Path.TrimEnd('\')+'\'; Get-ChildItem '%DIST%\SKSE' -Recurse -File | Where-Object { $_.Extension -ne '.pdb' } | ForEach-Object { $rel=$_.FullName.Substring($root.Length).Replace('\','/'); [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($z,$_.FullName,$rel,[IO.Compression.CompressionLevel]::Optimal)|Out-Null } } finally { $z.Dispose() }" || goto fail
powershell -NoProfile -Command "Add-Type -A System.IO.Compression.FileSystem; $z=[IO.Compression.ZipFile]::Open('%PDB_TMP%','Create'); try { $root=(Resolve-Path '%DIST%').Path.TrimEnd('\')+'\'; Get-ChildItem '%DIST%\SKSE' -Recurse -File -Filter '*.pdb' | ForEach-Object { $rel=$_.FullName.Substring($root.Length).Replace('\','/'); [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($z,$_.FullName,$rel,[IO.Compression.CompressionLevel]::Optimal)|Out-Null } } finally { $z.Dispose() }" || goto fail
powershell -NoProfile -Command "Add-Type -A System.IO.Compression.FileSystem; $z=[IO.Compression.ZipFile]::Open('%SRC_TMP%','Create'); try { $root=(Get-Location).Path.TrimEnd('\')+'\'; @('src','include','extern','package','tests','.gitignore','CMakeLists.txt','CMakePresets.json','vcpkg.json','build.bat','fetch_deps.bat','package.bat','repack_mod.bat','LICENSE','VERSION','README.md') | ForEach-Object { if (Test-Path $_ -PathType Container) { Get-ChildItem $_ -Recurse -File } else { Get-Item $_ } } | ForEach-Object { $rel=$_.FullName.Substring($root.Length).Replace('\','/'); [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($z,$_.FullName,$rel,[IO.Compression.CompressionLevel]::Optimal)|Out-Null } } finally { $z.Dispose() }" || goto fail

move /Y "%MOD_TMP%" "%MOD%" >nul || goto fail
set "MOD_DONE=1"
move /Y "%PDB_TMP%" "%PDB%" >nul || goto fail
set "PDB_DONE=1"
move /Y "%SRC_TMP%" "%SRC%" >nul || goto fail
set "SRC_DONE=1"
echo %VER%> package.status
echo Packed %MOD%, %PDB%, and %SRC%
exit /b 0

:fail
del "%MOD_TMP%" "%PDB_TMP%" "%SRC_TMP%" 2>nul
if defined MOD_DONE del "%MOD%" 2>nul
if defined PDB_DONE del "%PDB%" 2>nul
if defined SRC_DONE del "%SRC%" 2>nul
echo fail %VER%> package.status
exit /b 1
