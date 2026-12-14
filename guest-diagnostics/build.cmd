@echo off
setlocal
pushd "%~dp0" || exit /b 1
if /i "%VSCMD_ARG_TGT_ARCH%"=="x64" goto compile
set "finder=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%finder%" goto missing
for /f "delims=" %%i in ('"%finder%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath') do set "vsroot=%%i"
if not defined vsroot goto missing
call "%vsroot%\VC\Auxiliary\Build\vcvars64.bat" || goto failed
:compile
set "out=..\..\bin\diagnostics"
set "obj=..\..\obj\diagnostics"
if not exist "%out%" mkdir "%out%" || goto failed
if not exist "%obj%" mkdir "%obj%" || goto failed
set "flags=/nologo /std:c++17 /permissive- /O2 /W4 /EHsc /MT /DUNICODE /D_UNICODE /utf-8"
cl %flags% MemoryWatch.cpp /Fo"%obj%\MemoryWatch.obj" /Fe"%out%\MemoryWatch.exe" || goto failed
cl %flags% GpuLoad.cpp /Fo"%obj%\GpuLoad.obj" /Fe"%out%\GpuLoad.exe" /link d3d12.lib dxgi.lib d3dcompiler.lib user32.lib || goto failed
copy /y RunBoth.cmd "%out%\" >nul || goto failed
copy /y RunStreaming.cmd "%out%\" >nul || goto failed
copy /y README.md "%out%\" >nul || goto failed
echo Built both utilities in %out%
popd
exit /b 0
:missing
echo Install Visual Studio C++ x64 tools and a Windows SDK, or use an x64 developer prompt.
:failed
popd
exit /b 1
