# T369 Emulator for Android

The Samsung SGH-T369 firmware emulator (`../c`) as an Android app: the phone's screen on top, its
keypad below, sound through the speaker, paced to the real phone's speed (Turbo runs unpaced).

## Using it
1. Install `T369-Emulator.apk` (arm64 phones and x86_64 emulators, Android 8+).
2. Copy three files to the phone, e.g. into Downloads:
   - `BootGen.cla` and `T369UVJK3.cla` from the T369UVJK3 firmware package;
   - `tfs_a.img`, the phone's file system, built once on a PC from the same package:
     `py -I tools\make_fat.py <fw>\T369UVJK3.cfg <fw>\T369UVJK3.tfs disk\tfs_a.img 64`
3. Open the app, tap **Import files** and select all three. They are copied into the app's
   private storage; the phone boots (home screen after ~25 s, as on the real phone).

Keys: the on-screen keypad (Menu/Back are the soft keys), or a hardware keyboard / `adb shell input
keyevent`: D-pad, Enter = OK, digits, `*`, `#`, F1/Menu = left soft key, F2 = right soft key,
Del = Clear, F3/Call = Call. A key registers after a short hold, as on the phone.

## Building
- `build_native.bat` builds `libt369.so` for arm64-v8a and x86_64 with the NDK (29) and the CMake +
  Ninja that come with Visual Studio Build Tools: Unicorn 2.1.4 (ARM target only, source in
  `../third_party/unicorn-src-dl`) + `t369.c` + `sim.c` + `native/jni.c`. QEMU's configure refuses
  paths with spaces, so the script builds through a temporary `subst` drive (Q:).
- Then `gradlew assembleRelease` (JDK 17+, e.g. `C:\Android\jdk21`) packages the libraries;
  `assembleDebug` for a debuggable build (`adb shell run-as com.linxulate.t369emu` can then copy
  firmware into `files/firmware/` and `files/tfs_a.img` directly).

## Layout
- `native/jni.c`: JNI glue (create, run-until-clock, screen, keys, audio ring).
- `app/src/main/java/com/linxulate/t369emu/`: `MainActivity` (keypad, file import), `Emulator`
  (emulation thread, real-time pacing, AudioTrack), `ScreenView`, `Native`.

Tested on the Android 16 x86_64 emulator: boots to the home screen at 100% speed using ~40% of one
core; menus, Holdem with sound. Not yet tried on a real arm64 phone.
