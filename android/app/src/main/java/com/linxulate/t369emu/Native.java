package com.linxulate.t369emu;

import java.nio.ByteBuffer;

/** JNI binding to libt369.so (Unicorn + the T369 emulator core, see ../../../../../native/jni.c). */
final class Native {
    static {
        System.loadLibrary("t369");
    }

    static final int SCREEN_W = 240, SCREEN_H = 320;
    /** Sound comes out as 16-bit stereo at this rate (T369_AUDIO_RATE in t369.h). */
    static final int AUDIO_RATE = 48000;

    private Native() {}

    /** Loads BootGen.cla + T369UVJK3.cla from fwDir and the FAT image (may be null); 0 on failure. */
    static native long create(String fwDir, String diskImage);
    static native void destroy(long h);
    /** Runs until the emulated clock reaches target; returns the stop reason or null. */
    static native String runUntil(long h, long target);
    static native long clock(long h);
    static native long steps(long h);
    /** Emulated clock units per second of phone time. */
    static native double clockHz();
    /** Copies the 240x320 RGB565 screen into a direct buffer; false until the screen is up. */
    static native boolean screen(long h, ByteBuffer rgb565);
    static native void key(long h, int row, int col, boolean down);
    /** Moves queued sound (interleaved 16-bit stereo, AUDIO_RATE) into buf from offset on; returns the sample count. */
    static native int readAudio(long h, short[] buf, int offset);
    /** Saved phone state (settings, theme, files): 1 loaded, 0 no file, -1 not usable (other firmware/image). */
    static native int loadState(long h, String path);
    static native boolean saveState(long h, String path);
    /** Counts the phone's storage writes (autosave when it changed and then stayed still). */
    static native long storageWrites(long h);
    /** Fake network: incoming call (digits, + * #), the caller hangs up, a text (from digits or a name). */
    static native boolean netCall(long h, String number);
    static native boolean netHangup(long h);
    static native boolean netSms(long h, String from, String text);
    static native int netCallState(long h);       // 0 none, 1 ringing, 2 in a call
}
