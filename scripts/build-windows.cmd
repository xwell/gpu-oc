@echo off
setlocal
cd /d "%~dp0.." || exit /b 1
set "vsroot="
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "vsroot=%%i"
if not defined vsroot exit /b 1
call "%vsroot%\VC\Auxiliary\Build\vcvars64.bat" || exit /b 1
if not exist build mkdir build
cl /nologo /std:c11 /W3 /WX /O1 /MT /Fobuild\gpu-oc.obj /Febuild\gpu-oc.exe src\gpu-oc.c shell32.lib ole32.lib
exit /b %errorlevel%
