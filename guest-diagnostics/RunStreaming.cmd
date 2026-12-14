@echo off
setlocal
cd /d "%~dp0" || exit /b 1
if not exist MemoryWatch.exe goto missing
if not exist GpuLoad.exe goto missing
echo Guest streaming test: 4 GiB cycling RAM, 10 GiB GPU buffers, 4K fullscreen for 60 minutes.
echo MemoryWatch checks a separate 4 GiB for 65 minutes. Both programs stop automatically.
echo Esc stops GpuLoad. Ctrl+C in the MemoryWatch console stops its scans. Logs are in "%CD%\logs".
start "MemoryWatch" "%ComSpec%" /d /c ".\MemoryWatch.exe --mib 4096 --seconds 3900 --pause-ms 100 & pause"
if errorlevel 1 goto missing
"%CD%\GpuLoad.exe" --mode stream --width 3840 --height 2160 --ram-mib 4096 --vram-mib 10240 --seconds 3600
set "result=%errorlevel%"
echo GPU session ended with exit code %result%. Check the separate MemoryWatch console.
pause
exit /b %result%
:missing
echo Extract the entire archive to a local folder containing both executables.
pause
exit /b 1
