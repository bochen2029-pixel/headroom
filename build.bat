@echo off
rem headroom build - MSVC (VS2022), static CRT, /W4 /WX (zero warnings).
rem Mirrors the build scripts of vramtop and everywho so the family builds alike.
rem
rem   build.bat           headroom.exe at the repo root (console; every verb)
rem   build.bat spikes    spikes\*.cpp -> build\spikes\<name>.exe   (stage 0 experiments)
rem   build.bat tests     tests\*.cpp  -> build\tests\<name>.exe    (load generators, the probe)
rem   build.bat all       all three
rem   build.bat clean     remove build\ and headroom.exe
rem
rem Objects go to build\obj so the tree stays clean. The exe stays at the repo root because that
rem path is what a scheduled task, a PATH alias and an MCP registration will point at.
rem
rem Each spike or test is ONE .cpp that builds to ONE exe and links only OS libraries.
rem
rem headroomw.exe is the same objects linked /SUBSYSTEM:WINDOWS, for the daemon that starts at
rem logon without a console window (as vramtopw.exe does). Once a daemon is running, the linker
rem cannot overwrite its exe (LNK1104): stop it first (headroom daemon --stop), or rename the
rem running exe aside, which Windows allows.
setlocal enabledelayedexpansion
cd /d "%~dp0"

if /i "%~1"=="clean" goto clean

where cl >nul 2>nul
if errorlevel 1 (
  set "VCV=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
  if not exist "!VCV!" (
    set "VSWHERE=C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
    for /f "usebackq tokens=*" %%i in (`""!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath"`) do set "VSDIR=%%i"
    set "VCV=!VSDIR!\VC\Auxiliary\Build\vcvars64.bat"
  )
  if not exist "!VCV!" ( echo build: vcvars64.bat not found & exit /b 1 )
  rem vcvars64 prints "'vswhere.exe' is not recognized" to stderr on this box and still works,
  rem so its noise is dropped and the result is checked instead.
  call "!VCV!" >nul 2>nul
  where cl >nul 2>nul
  if errorlevel 1 ( echo build: vcvars64.bat ran but cl is still not on PATH & exit /b 1 )
)

set CXXFLAGS=/nologo /c /std:c++20 /O2 /W4 /WX /permissive- /EHsc /utf-8 /MT /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /Isrc
set LIBS=kernel32.lib user32.lib advapi32.lib ole32.lib shell32.lib iphlpapi.lib ws2_32.lib gdi32.lib dwmapi.lib oleaut32.lib uuid.lib taskschd.lib secur32.lib

rem The product. Add a source here and its object on the next line.
set SRC=src\headroom.cpp src\nt.cpp src\snapshot.cpp src\identity.cpp src\topology.cpp src\focus.cpp src\audio.cpp src\classify.cpp src\observe.cpp src\run.cpp src\state.cpp src\pipe.cpp src\trees.cpp src\daemon.cpp src\log.cpp src\sense.cpp src\act.cpp src\config.cpp src\freeze.cpp src\ram.cpp src\diskwatch.cpp src\ui.cpp src\autostart.cpp src\blow.cpp
set OBJ=build\obj\headroom.obj build\obj\nt.obj build\obj\snapshot.obj build\obj\identity.obj build\obj\topology.obj build\obj\focus.obj build\obj\audio.obj build\obj\classify.obj build\obj\observe.obj build\obj\run.obj build\obj\state.obj build\obj\pipe.obj build\obj\trees.obj build\obj\daemon.obj build\obj\log.obj build\obj\sense.obj build\obj\act.obj build\obj\config.obj build\obj\freeze.obj build\obj\ram.obj build\obj\diskwatch.obj build\obj\ui.obj build\obj\autostart.obj build\obj\blow.obj

if /i "%~1"=="spikes" goto spikes
if /i "%~1"=="tests" goto tests
if /i "%~1"=="all" goto product
if not "%~1"=="" ( echo build: unknown target "%~1" ^(use: spikes, tests, all, clean^) & exit /b 1 )

:product
if not exist build\obj mkdir build\obj
cl %CXXFLAGS% /Fobuild\obj\ %SRC% || exit /b 1
rc /nologo /fo build\obj\headroom.res headroom.rc || exit /b 1
link /nologo /SUBSYSTEM:CONSOLE /OUT:headroom.exe %OBJ% build\obj\headroom.res %LIBS% || exit /b 1
echo OK: headroom.exe
rem The same objects without a console window: what `headroom autostart on` starts at logon.
link /nologo /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup /OUT:headroomw.exe %OBJ% build\obj\headroom.res %LIBS% || exit /b 1
echo OK: headroomw.exe
if /i not "%~1"=="all" exit /b 0

:spikes
if not exist build\obj\spikes mkdir build\obj\spikes
if not exist build\spikes mkdir build\spikes
set N=0
for %%f in (spikes\*.cpp) do (
  cl %CXXFLAGS% /Fobuild\obj\spikes\ "%%f" || exit /b 1
  link /nologo /SUBSYSTEM:CONSOLE /OUT:build\spikes\%%~nf.exe build\obj\spikes\%%~nf.obj %LIBS% || exit /b 1
  set /a N+=1
)
echo OK: !N! spike^(s^) in build\spikes
if /i not "%~1"=="all" exit /b 0

:tests
if not exist build\obj\tests mkdir build\obj\tests
if not exist build\tests mkdir build\tests
set N=0
for %%f in (tests\*.cpp) do (
  cl %CXXFLAGS% /Fobuild\obj\tests\ "%%f" || exit /b 1
  link /nologo /SUBSYSTEM:CONSOLE /OUT:build\tests\%%~nf.exe build\obj\tests\%%~nf.obj %LIBS% || exit /b 1
  set /a N+=1
)
echo OK: !N! test program^(s^) in build\tests
exit /b 0

:clean
if exist build rmdir /s /q build
if exist headroom.exe del /q headroom.exe
if exist headroomw.exe del /q headroomw.exe
echo OK: clean
exit /b 0
