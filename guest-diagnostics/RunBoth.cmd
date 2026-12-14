@echo off
setlocal
cd /d "%~dp0" || exit /b 1
if not exist MemoryWatch.exe goto missing
if not exist GpuLoad.exe goto missing
echo Checking 1 GiB of RAM for 65 minutes and running a 4K GPU load with 10 GiB of buffers for 60 minutes.
echo Press Ctrl+C in either console to stop that program. Logs are in "%CD%\logs".
start "MemoryWatch" "%ComSpec%" /d /c ".\MemoryWatch.exe --mib 1024 --seconds 3900 --pause-ms 100 & pause"
if errorlevel 1 goto missing
"%CD%\GpuLoad.exe" --mode mixed --width 3840 --height 2160 --vram-mib 10240 --seconds 3600
set "result=%errorlevel%"
echo GPU session ended with exit code %result%. Check the separate MemoryWatch console.
pause
exit /b %result%
:missing
echo Extract the entire archive to a local folder containing both executables.
pause
exit /b 1
