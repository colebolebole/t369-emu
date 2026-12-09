@echo off
rem Build libt369.so (Unicorn + emulator core + JNI) for the Android app, for each ABI.
rem Unicorn runs QEMU's configure script, which refuses paths with spaces, so the build goes
rem through a temporary drive letter (subst) mapped to the t369-emu folder.
setlocal
set ROOT=%~dp0..
set DRV=Q:
if exist %DRV%\ subst %DRV% /d >nul 2>&1
subst %DRV% "%ROOT%" || exit /b 1
set CMAKE="C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set NINJA=C:/Program Files (x86)/Microsoft Visual Studio/18/BuildTools/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe
if "%ANDROID_NDK%"=="" set ANDROID_NDK=C:/Android/sdk/ndk/29.0.14206865
rem Unicorn patch: RAM stores take QEMU's fast path again (~2x faster emulation)
set UCSRC=%ROOT%\third_party\unicorn-src-dl\unicorn-2.1.4
findstr /c:"T369 patch" "%UCSRC%\qemu\accel\tcg\cputlb.c" >nul || (pushd "%ROOT%" && git apply --directory=third_party/unicorn-src-dl/unicorn-2.1.4 third_party/unicorn-2.1.4-fast-stores.patch & popd)
findstr /c:"T369 patch" "%UCSRC%\qemu\accel\tcg\cputlb.c" >nul || (echo could not apply third_party\unicorn-2.1.4-fast-stores.patch & subst %DRV% /d >nul 2>&1 & exit /b 1)
set ERR=0
for %%A in (arm64-v8a x86_64) do (
  %CMAKE% -S %DRV%/android/native -B %DRV%/android/build-native/%%A -G Ninja "-DCMAKE_MAKE_PROGRAM=%NINJA%" -DCMAKE_TOOLCHAIN_FILE=%ANDROID_NDK%/build/cmake/android.toolchain.cmake -DANDROID_ABI=%%A -DANDROID_PLATFORM=android-26 -DCMAKE_BUILD_TYPE=Release || set ERR=1
  if not errorlevel 1 %CMAKE% --build %DRV%/android/build-native/%%A --target t369 || set ERR=1
  if not exist "%ROOT%\android\app\src\main\jniLibs\%%A" mkdir "%ROOT%\android\app\src\main\jniLibs\%%A"
  copy /y "%ROOT%\android\build-native\%%A\libt369.so" "%ROOT%\android\app\src\main\jniLibs\%%A\" >nul || set ERR=1
)
subst %DRV% /d >nul 2>&1
if %ERR%==0 echo native libraries built
exit /b %ERR%
