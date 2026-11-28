@echo off
rem Builds AnyWheel.exe into windows\app. Needs Visual Studio Build Tools (C++) and the vJoy SDK in windows\sdk
rem (run get-sdk.ps1 once). The version comes from the VERSION file at the repo root.
setlocal
cd /d "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || (echo Visual Studio Build Tools not found & exit /b 1)
if not exist sdk\inc\vjoyinterface.h (echo vJoy SDK missing - run: powershell -File get-sdk.ps1 & exit /b 1)
for %%d in (app obj res) do if not exist %%d mkdir %%d
set /p VER=<..\VERSION
for /f "tokens=1-3 delims=." %%a in ("%VER%") do (set VMAJ=%%a& set VMIN=%%b& set VPAT=%%c)
> obj\version.h (
  echo #pragma once
  echo #define AW_VERSION "%VER%"
  echo #define AW_VERSION_W L"%VER%"
  echo #define AW_VMAJ %VMAJ%
  echo #define AW_VMIN %VMIN%
  echo #define AW_VPAT %VPAT%
)
echo Building AnyWheel %VER%
rem 1) logo, icons, Android launcher icons and the download QR
cl /nologo /O2 /EHsc /utf-8 /DUNICODE /D_UNICODE /Foobj\ src\logo_gen.cpp /Feobj\logo_gen.exe >nul || exit /b 1
obj\logo_gen.exe res ..\android\res ..\docs https://github.com/calebwilsonit-tech/AnyWheel/releases/latest/download/AnyWheel.apk || exit /b 1
rem 2) resources: icon, version info, embedded phone web UI
copy /y ..\web\index.html obj\index.html >nul
rc /nologo /i obj /i res /fo obj\app.res res\app.rc || exit /b 1
rem 3) app (vJoyInterface.dll is delay-loaded from the vJoy install folder)
cl /nologo /O2 /EHsc /MT /W3 /utf-8 /DUNICODE /D_UNICODE /Isdk\inc /Iobj /Foobj\ src\main.cpp obj\app.res ^
   /Feapp\AnyWheel.exe /link /LIBPATH:sdk\lib\x64 /SUBSYSTEM:WINDOWS /DELAYLOAD:vJoyInterface.dll ^
   /MANIFEST:EMBED /MANIFESTUAC:"level='requireAdministrator' uiAccess='false'" || exit /b 1
echo BUILD OK
