package com.linxulate.t369emu;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.os.SystemClock;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.concurrent.ConcurrentLinkedQueue;

/**
 * Runs the emulator on its own thread, paced to real time: the phone's clock follows the device's
 * (Native.clockHz() per second). When it falls more than 200 ms behind it drops the backlog
 * instead of rushing; turbo runs unpaced. Sound goes to an AudioTrack, the screen to a ScreenView.
 */
final class Emulator implements Runnable {
    /** The phone's keyboard task debounces: a key must stay down this many steps to register. */
    private static final long MIN_HOLD_STEPS = 30_000_000L;

    interface Listener {
        void onStatus(double speed, double load, long steps);
        void onStopped(String reason);
        void onNetResult(String message);
    }

    private final String fwDir, diskImage, statePath;
    private final ScreenView screen;
    private final Listener listener;
    private long savedWrites;   // storage write count at the last save
    private final ConcurrentLinkedQueue<int[]> keyEvents = new ConcurrentLinkedQueue<>();
    private final ConcurrentLinkedQueue<String[]> netEvents = new ConcurrentLinkedQueue<>();   // {kind, a, b}
    private final long[] keyDownAt = new long[64];       // steps when pressed, index row*8+col
    private final boolean[] keyUpWanted = new boolean[64];
    private volatile boolean running = true, paused, turbo, muted;
    private Thread thread;

    /** statePath: the saved phone state (settings, theme, files), loaded at start and kept saved. */
    Emulator(String fwDir, String diskImage, String statePath, ScreenView screen, Listener listener) {
        this.fwDir = fwDir;
        this.diskImage = diskImage;
        this.statePath = statePath;
        this.screen = screen;
        this.listener = listener;
    }

    void start() {
        thread = new Thread(this, "t369-emu");
        thread.setPriority(Thread.MAX_PRIORITY);
        thread.start();
    }

    void stop() {
        running = false;
        if (thread != null) try { thread.join(2000); } catch (InterruptedException ignored) {}
    }

    void setPaused(boolean p) { paused = p; }
    void setTurbo(boolean t) { turbo = t; }
    void setMuted(boolean m) { muted = m; }
    boolean isTurbo() { return turbo; }
    boolean isMuted() { return muted; }

    /** Key press/release from the UI thread; row/col in the phone's keypad matrix. */
    void key(int row, int col, boolean down) {
        keyEvents.add(new int[] {row, col, down ? 1 : 0});
    }

    /** Fake network requests from the UI thread; run on the emulator thread, result via onNetResult. */
    void netCall(String number) { netEvents.add(new String[] {"call", number, null}); }
    void netHangup() { netEvents.add(new String[] {"hangup", null, null}); }
    void netSms(String from, String text) { netEvents.add(new String[] {"sms", from, text}); }

    private void saveState(long h) {
        long w = Native.storageWrites(h);
        if (statePath == null || w == savedWrites) return;
        if (Native.saveState(h, statePath)) savedWrites = w;
    }

    @Override
    public void run() {
        long h = Native.create(fwDir, diskImage);
        if (h == 0) {
            listener.onStopped("Could not start the emulator (firmware files unreadable?)");
            return;
        }
        // A save for other firmware or another disk image is ignored (and replaced by the next save).
        if (statePath != null) Native.loadState(h, statePath);
        double hz = Native.clockHz();
        int minBuf = AudioTrack.getMinBufferSize(Native.AUDIO_RATE, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT);
        AudioTrack audio = new AudioTrack.Builder()
                .setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_GAME)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
                .setAudioFormat(new AudioFormat.Builder().setSampleRate(Native.AUDIO_RATE)
                        .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                .setBufferSizeInBytes(Math.max(minBuf, Native.AUDIO_RATE * 4 / 10))   // ~100 ms
                .setTransferMode(AudioTrack.MODE_STREAM)
                .build();
        int trackFrames = audio.getBufferSizeInFrames();
        // Sound path: native ring -> pending (Java) -> AudioTrack, writing only what fits so nothing
        // is lost. Android starts (and, after running dry, restarts) a streaming track only once its
        // buffer is completely full, so a sound that starts from silence first fills the track with
        // silence: it starts at once, with the track's ~100 ms as a cushion against scheduling
        // jitter, and short sounds (key beeps) aren't left waiting. More than MAX_PENDING waiting on
        // top of that is dropped (oldest first) to keep the delay short. The backlog also nudges the
        // emulator's pacing (below), so the audio clock leads and the two never drift apart.
        final int MAX_PENDING = Native.AUDIO_RATE * 200 / 1000;
        short[] pending = new short[Native.AUDIO_RATE * 2];       // 1 s of stereo samples
        short[] silence = new short[trackFrames * 2];
        int pendingN = 0;
        long framesWritten = 0, lastSoundT = 0, nudgeT = 0, lastHead = 0, headMovedT = 0;
        audio.play();
        ByteBuffer frame = ByteBuffer.allocateDirect(Native.SCREEN_W * Native.SCREEN_H * 2).order(ByteOrder.LITTLE_ENDIAN);

        long baseT = System.nanoTime(), baseClock = Native.clock(h);
        long statT = baseT, statClock = baseClock, busy = 0, lastFrame = 0;
        boolean wasPaused = false, wasTurbo = false;
        long seenWrites = 0, seenWritesT = 0;
        String stopReason = null;
        while (running && stopReason == null) {
            long now = System.nanoTime();
            if (paused) {                                   // app in the background: save once
                if (!wasPaused) saveState(h);
                wasPaused = true; SystemClock.sleep(30); continue;
            }
            // autosave: the phone wrote to its storage and has been quiet for 2 s since
            long sw = Native.storageWrites(h);
            if (sw != seenWrites) { seenWrites = sw; seenWritesT = now; }
            else if (sw != savedWrites && now - seenWritesT > 2_000_000_000L) saveState(h);
            if (wasPaused || turbo != wasTurbo) { baseT = now; baseClock = Native.clock(h); wasPaused = false; wasTurbo = turbo; }

            for (String[] ne; (ne = netEvents.poll()) != null; ) {
                String r;
                if (ne[0].equals("call")) r = Native.netCall(h, ne[1]) ? "The phone is ringing (" + ne[1] + ")." : "A call is already up: hang it up first.";
                else if (ne[0].equals("hangup")) r = Native.netHangup(h) ? "The caller hung up." : "There is no call to hang up.";
                else r = Native.netSms(h, ne[1], ne[2]) ? "Text sent from " + ne[1] + "." : "Could not send the text.";
                listener.onNetResult(r);
            }
            long steps = Native.steps(h);
            for (int[] ev; (ev = keyEvents.poll()) != null; ) {
                int idx = (ev[0] * 8 + ev[1]) & 63;
                if (ev[2] == 1) { Native.key(h, ev[0], ev[1], true); keyDownAt[idx] = steps; keyUpWanted[idx] = false; }
                else keyUpWanted[idx] = true;
            }
            for (int i = 0; i < 64; i++)
                if (keyUpWanted[i] && steps - keyDownAt[i] >= MIN_HOLD_STEPS) {
                    keyUpWanted[i] = false;
                    Native.key(h, i / 8, i % 8, false);
                }

            long clk = Native.clock(h);
            long target = baseClock + (long) ((now - baseT) / 1e9 * hz);
            if (turbo) target = clk + (long) (0.05 * hz);
            else if (target > clk + (long) (0.2 * hz)) { baseT = now; baseClock = clk; target = clk + (long) (0.02 * hz); }
            if (target > clk) {
                long r0 = System.nanoTime();
                stopReason = Native.runUntil(h, target);
                busy += System.nanoTime() - r0;
            } else {
                SystemClock.sleep(2);
            }

            // sound: collect, then write what the track has room for
            int got = Native.readAudio(h, pending, pendingN);
            if (muted || turbo) { pendingN = 0; got = 0; }
            else pendingN += got;
            if (got > 0) lastSoundT = now;
            long head = audio.getPlaybackHeadPosition() & 0xFFFFFFFFL;
            if (head != lastHead) { lastHead = head; headMovedT = now; }
            long queued = framesWritten - head;
            if (queued < 0) queued = 0;
            if (queued == 0 && pendingN > 0) {                                  // (re)start from silence: fill the track
                int s = audio.write(silence, 0, silence.length, AudioTrack.WRITE_NON_BLOCKING);
                if (s > 0) { framesWritten += s / 2; queued += s / 2; }
            }
            if (pendingN / 2 > MAX_PENDING) {                                   // too much delay: drop oldest
                int drop = pendingN - MAX_PENDING * 2;
                System.arraycopy(pending, drop, pending, 0, pendingN - drop);
                pendingN -= drop;
            }
            int room = (int) Math.max(0, trackFrames - queued) * 2;
            int w = Math.min(room, pendingN);
            if (w > 0) {
                int done = audio.write(pending, 0, w, AudioTrack.WRITE_NON_BLOCKING);
                if (done > 0) {
                    framesWritten += done / 2;
                    queued += done / 2;
                    System.arraycopy(pending, done, pending, 0, pendingN - done);
                    pendingN -= done;
                }
            }
            boolean soundIdle = now - lastSoundT > 30_000_000L;
            // let the audio clock lead: keep the track at least half full and under ~80 ms waiting on
            // top, by running the phone up to 2 ms ahead of / behind the device clock every 50 ms (at
            // most 4% off real speed) - only while the device is actually playing (its head moved
            // lately; not when the output is stalled or gone)
            if (!turbo && !muted && !soundIdle && now - headMovedT < 200_000_000L && now - nudgeT >= 50_000_000L) {
                long total = queued + pendingN / 2;
                if (total < trackFrames / 2) baseT -= 2_000_000L;
                else if (total > trackFrames + Native.AUDIO_RATE * 80 / 1000) baseT += 2_000_000L;
                nudgeT = now;
            }

            if (now - lastFrame >= 16_000_000L) {
                lastFrame = now;
                if (Native.screen(h, frame)) screen.update(frame);
            }
            if (now - statT >= 500_000_000L) {
                double span = (now - statT) / 1e9;
                listener.onStatus((Native.clock(h) - statClock) / hz / span, busy / 1e9 / span, Native.steps(h));
                statT = now; statClock = Native.clock(h); busy = 0;
            }
        }
        audio.stop();
        audio.release();
        saveState(h);
        Native.destroy(h);
        if (stopReason != null) listener.onStopped(stopReason);
    }
}
