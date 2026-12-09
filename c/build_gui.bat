@echo off
rem Build the windowed emulator: ..\T369 Emulator.exe (MSVC; Unicorn linked statically).
setlocal
cd /d "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
rem Patched ARM-only Unicorn from build_unicorn.bat if built (much faster), else the prebuilt one.
set UCLIB=..\third_party\unicorn\lib\unicorn.lib
if exist ..\third_party\unicorn-build-win\unicorn.lib set UCLIB=..\third_party\unicorn-build-win\unicorn.lib
cl /nologo /O2 /MD /W3 /I..\third_party\unicorn\include t369gui.c t369.c sim.c /Fe:"..\T369 Emulator.exe" /link /SUBSYSTEM:WINDOWS %UCLIB% advapi32.lib user32.lib gdi32.lib winmm.lib
set ERR=%ERRORLEVEL%
del /q t369gui.obj 2>nul
taskkill /F /IM vctip.exe >nul 2>&1
exit /b %ERR%
