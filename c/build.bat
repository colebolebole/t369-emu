@echo off
rem Build t369emu.exe (T369 emulator, C core) with MSVC. Run from any folder; uses paths relative to this file.
setlocal
cd /d "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cl /nologo /O2 /MD /W3 /I..\third_party\unicorn\include t369.c sim.c main.c /Fe:t369emu.exe /link ..\third_party\unicorn\lib\unicorn.lib advapi32.lib
set ERR=%ERRORLEVEL%
taskkill /F /IM vctip.exe >nul 2>&1
exit /b %ERR%
