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
    }

    private final String fwDir, diskImage;
    private final ScreenView screen;
    private final Listener listener;
    private final ConcurrentLinkedQueue<int[]> keyEvents = new ConcurrentLinkedQueue<>();
    private final long[] keyDownAt = new long[64];       // steps when pressed, index row*8+col
    private final boolean[] keyUpWanted = new boolean[64];
    private volatile boolean running = true, paused, turbo, muted;
    private Thread thread;

    Emulator(String fwDir, String diskImage, ScreenView screen, Listener listener) {
        this.fwDir = fwDir;
        this.diskImage = diskImage;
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

    @Override
    public void run() {
        long h = Native.create(fwDir, diskImage);
        if (h == 0) {
            listener.onStopped("Could not start the emulator (firmware files unreadable?)");
            return;
        }
        double hz = Native.clockHz();
        int minBuf = AudioTrack.getMinBufferSize(Native.AUDIO_RATE, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT);
        AudioTrack audio = new AudioTrack.Builder()
                .setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_GAME)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
                .setAudioFormat(new AudioFormat.Builder().setSampleRate(Native.AUDIO_RATE)
                        .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                .setBufferSizeInBytes(Math.max(minBuf * 2, Native.AUDIO_RATE * 4 * 2 / 5))   // >= 400 ms
                .setTransferMode(AudioTrack.MODE_STREAM)
                .build();
        int trackFrames = audio.getBufferSizeInFrames();
        // Sound path: native ring -> pending (Java) -> AudioTrack, writing only what fits so nothing
        // is lost. A sound that starts from silence gets START_MS of silence in front, a cushion so
        // thread scheduling jitter doesn't cut holes in it (a streaming AudioTrack that ran dry
        // resumes by itself when data comes); above MAX_MS queued the oldest samples are dropped to
        // keep the delay short. The queue depth also nudges the emulator's pacing (below), so the
        // audio clock leads and the two never drift apart.
        final int START_FRAMES = Native.AUDIO_RATE * 80 / 1000, MAX_FRAMES = Native.AUDIO_RATE * 300 / 1000;
        short[] pending = new short[Native.AUDIO_RATE * 2];       // 1 s of stereo samples
        short[] silence = new short[START_FRAMES * 2];
        int pendingN = 0;
        long framesWritten = 0, lastSoundT = 0, nudgeT = 0, lastHead = 0, headMovedT = 0;
        audio.play();
        ByteBuffer frame = ByteBuffer.allocateDirect(Native.SCREEN_W * Native.SCREEN_H * 2).order(ByteOrder.LITTLE_ENDIAN);

        long baseT = System.nanoTime(), baseClock = Native.clock(h);
        long statT = baseT, statClock = baseClock, busy = 0, lastFrame = 0;
        boolean wasPaused = false, wasTurbo = false;
        String stopReason = null;
        while (running && stopReason == null) {
            long now = System.nanoTime();
            if (paused) { wasPaused = true; SystemClock.sleep(30); continue; }
            if (wasPaused || turbo != wasTurbo) { baseT = now; baseClock = Native.clock(h); wasPaused = false; wasTurbo = turbo; }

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
            if (queued == 0 && got > 0 && pendingN == got) {                    // sound starts from silence
                int s = audio.write(silence, 0, silence.length, AudioTrack.WRITE_NON_BLOCKING);
                if (s > 0) { framesWritten += s / 2; queued += s / 2; }
            }
            if (queued + pendingN / 2 > MAX_FRAMES && pendingN > 0) {           // too much delay: drop oldest
                int drop = Math.min(pendingN, (int) (queued + pendingN / 2 - MAX_FRAMES) * 2);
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
            // let the audio clock lead: keep 50-200 ms queued by running the phone up to 2 ms ahead of /
            // behind the device clock every 50 ms (at most 4% off real speed) - only while the device
            // is actually playing (its head moved lately; not when the output is stalled or gone)
            if (!turbo && !muted && !soundIdle && now - headMovedT < 200_000_000L && now - nudgeT >= 50_000_000L) {
                long ms = queued * 1000 / Native.AUDIO_RATE;
                if (ms < 50) baseT -= 2_000_000L;
                else if (ms > 200) baseT += 2_000_000L;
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
        Native.destroy(h);
        if (stopReason != null) listener.onStopped(stopReason);
    }
}
