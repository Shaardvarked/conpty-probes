@echo off
rem Builds bin\conprobe.exe and bin\conchild.exe with the newest Visual Studio C compiler,
rem for the machine's own architecture (x64 or arm64).
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VS=%%i"
if not defined VS (
    echo Visual Studio was not found.
    exit /b 1
)
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" (set ARCH=arm64) else (set ARCH=x64)
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" %ARCH% >nul || exit /b 1
if not exist bin mkdir bin
set FLAGS=/nologo /W3 /O2 /std:c11 /D_CRT_SECURE_NO_WARNINGS /Fobin\
cl %FLAGS% src\conprobe.c /Fe:bin\conprobe.exe /link user32.lib advapi32.lib version.lib || exit /b 1
cl %FLAGS% src\conchild.c /Fe:bin\conchild.exe /link user32.lib || exit /b 1
echo Built for %ARCH%.
