@echo off
rem Builds bin\conprobe.exe, bin\conchild.exe, bin\consmoke.exe and bin\test_portable.exe with the newest Visual
rem Studio C compiler for the machine's own architecture (x64 or arm64), then runs the portable
rem tests (record formatting and the terminal responder). Fails if any step fails.
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VS=%%i"
if not defined VS (
    echo Visual Studio was not found.
    exit /b 1
)
if /i "%PROCESSOR_ARCHITECTURE%"=="ARM64" (set ARCH=arm64) else (set ARCH=x64)
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" %ARCH% >nul || exit /b 1
for %%d in (bin bin\obj-host bin\obj-child bin\obj-test) do if not exist %%d mkdir %%d
set FLAGS=/nologo /W3 /O2 /std:c11 /D_CRT_SECURE_NO_WARNINGS /Isrc\common /Isrc\host
cl %FLAGS% /Fobin\obj-host\ src\host\*.c src\common\fmt.c /Fe:bin\conprobe.exe ^
    /link user32.lib advapi32.lib version.lib bcrypt.lib userenv.lib || exit /b 1
cl %FLAGS% /Fobin\obj-child\ src\child\conchild.c /Fe:bin\conchild.exe /link user32.lib advapi32.lib || exit /b 1
cl %FLAGS% /Fobin\obj-test\ tests\test_portable.c src\common\fmt.c src\host\responder.c ^
    /Fe:bin\test_portable.exe || exit /b 1
rem consmoke: kernel32 alone and the static C runtime, for minimal images (nanoserver)
if not exist bin\obj-smoke mkdir bin\obj-smoke
cl /nologo /W3 /O2 /MT /D_CRT_SECURE_NO_WARNINGS /Fobin\obj-smoke\ src\smoke\consmoke.c /Fe:bin\consmoke.exe ^
    /link /NODEFAULTLIB:user32.lib kernel32.lib || exit /b 1
rem the DLLs each binary imports, for the container probes
for %%e in (consmoke conprobe conchild) do dumpbin /nologo /imports bin\%%e.exe > bin\%%e.imports.txt
bin\test_portable.exe || exit /b 1
echo Built and tested for %ARCH%.
