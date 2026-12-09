@echo off
rem Build Unicorn 2.1.4 for the Windows tools: ARM target only, one static unicorn.lib, with
rem third_party\unicorn-2.1.4-fast-stores.patch applied (RAM stores take QEMU's fast path again;
rem about 1.5x faster emulation). Needs the Unicorn source in third_party\unicorn-src-dl\unicorn-2.1.4
rem (the release tarball, as for the Android build). Output: third_party\unicorn-build-win\unicorn.lib,
rem which build.bat and build_gui.bat use when it exists.
setlocal
set ROOT=%~dp0..
set SRC=%ROOT%\third_party\unicorn-src-dl\unicorn-2.1.4
set OUT=%ROOT%\third_party\unicorn-build-win
set VS=C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools
set CMAKE="%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set NINJA=%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe
if not exist "%SRC%\qemu\accel\tcg\cputlb.c" (echo Unicorn source not found in %SRC% & exit /b 1)
findstr /c:"T369 patch" "%SRC%\qemu\accel\tcg\cputlb.c" >nul || (pushd "%ROOT%" && git apply --directory=third_party/unicorn-src-dl/unicorn-2.1.4 third_party/unicorn-2.1.4-fast-stores.patch & popd)
findstr /c:"T369 patch" "%SRC%\qemu\accel\tcg\cputlb.c" >nul || (echo could not apply third_party\unicorn-2.1.4-fast-stores.patch & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
%CMAKE% -S "%SRC%" -B "%OUT%" -G Ninja "-DCMAKE_MAKE_PROGRAM=%NINJA%" -DCMAKE_BUILD_TYPE=Release -DUNICORN_ARCH=arm -DBUILD_SHARED_LIBS=OFF -DUNICORN_BUILD_TESTS=OFF -DUNICORN_INSTALL=OFF -DUNICORN_LEGACY_STATIC_ARCHIVE=ON || exit /b 1
rem (the last step, a unicorn.o symlink, fails without symlink rights; unicorn.lib is complete by then)
%CMAKE% --build "%OUT%"
set ERR=0
if not exist "%OUT%\unicorn.lib" set ERR=1
taskkill /F /IM vctip.exe >nul 2>&1
exit /b %ERR%
