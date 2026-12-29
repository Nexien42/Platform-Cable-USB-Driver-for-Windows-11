@echo off
rem Builds the iMPACT-over-WinUSB redirection (x64) with the Visual Studio C compiler:
rem   xpcwd64.dll     WinDriver (WINDRVR6) emulation on WinUSB, loaded into iMPACT
rem   xpcwd-run.exe   console launcher (iMPACT batch / _impact.exe)
rem   xpcwd-runw.exe  the same launcher without a console (iMPACT GUI / _impact4.exe)
rem Usage: build.cmd [output folder]   (default: .\bin, which install-impact.ps1 installs from)
setlocal
set "SRC=%~dp0"
set "OUT=%~1"
if "%OUT%"=="" set "OUT=%SRC%bin"
if not exist "%OUT%" mkdir "%OUT%"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSDIR="
if exist "%VSWHERE%" call :findvs
if "%VSDIR%"=="" set "VSDIR=%ProgramFiles%\Microsoft Visual Studio\2022\Community"
if not exist "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" (
  echo build.cmd: Visual Studio C++ tools not found >&2
  exit /b 1
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || exit /b 1

set "CFLAGS=/nologo /W4 /O2 /MT /GS /guard:cf /DUNICODE /D_UNICODE /wd4201 /wd4204"
set "LFLAGS=/DYNAMICBASE /NXCOMPAT /guard:cf"
pushd "%OUT%"
cl %CFLAGS% /LD "%SRC%hook.c" "%SRC%wdemu.c" "%SRC%inject.c" /Fe:xpcwd64.dll ^
   /link %LFLAGS% kernel32.lib advapi32.lib setupapi.lib winusb.lib cfgmgr32.lib || goto :fail
cl %CFLAGS% "%SRC%xpcwd-run.c" "%SRC%inject.c" /Fe:xpcwd-run.exe ^
   /link %LFLAGS% kernel32.lib advapi32.lib || goto :fail
cl %CFLAGS% /DXPCWD_GUI "%SRC%xpcwd-run.c" "%SRC%inject.c" /Fe:xpcwd-runw.exe ^
   /link %LFLAGS% /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup kernel32.lib advapi32.lib user32.lib || goto :fail
del /q *.obj *.exp *.lib 2>nul
popd
echo Built xpcwd64.dll, xpcwd-run.exe and xpcwd-runw.exe in "%OUT%"
exit /b 0

:fail
popd
exit /b 1

:findvs
rem run vswhere from its own folder: the "(x86)" in its path upsets for /f quoting
pushd "%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
for /f "usebackq delims=" %%i in (`.\vswhere.exe -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
popd
exit /b 0
