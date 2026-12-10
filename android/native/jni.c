/* JNI glue between the Android app (com.linxulate.t369emu.Native) and the T369 emulator core.
 * One emulator per handle; all calls come from the app's single emulation thread. */
#include <jni.h>
#include <stdlib.h>
#include <string.h>
#include <android/log.h>
#include "t369.h"

#define TAG "t369"
#define AUDIO_CAP (T369_AUDIO_RATE * 2 * 2)   /* 2 s of stereo samples */

typedef struct {
    t369 *e;
    int16_t *audio; int audio_r, audio_w, audio_n;   /* ring of interleaved samples */
    int rate, channels;
} handle;

static void on_pcm(void *ud, const int16_t *frames, int nframes, int channels, int rate) {
    handle *h = ud;
    h->rate = rate; h->channels = channels;
    int n = nframes * channels;
    for (int i = 0; i < n; i++) {
        if (h->audio_n == AUDIO_CAP) { h->audio_r = (h->audio_r + 1) % AUDIO_CAP; h->audio_n--; }  /* drop oldest */
        h->audio[h->audio_w] = frames[i];
        h->audio_w = (h->audio_w + 1) % AUDIO_CAP; h->audio_n++;
    }
}

JNIEXPORT jlong JNICALL Java_com_linxulate_t369emu_Native_create(JNIEnv *env, jclass cls, jstring fwDir, jstring disk) {
    (void)cls;
    const char *fw = (*env)->GetStringUTFChars(env, fwDir, NULL);
    const char *err = NULL;
    t369 *e = t369_create(fw, &err);
    (*env)->ReleaseStringUTFChars(env, fwDir, fw);
    if (!e) { __android_log_print(ANDROID_LOG_ERROR, TAG, "create failed: %s", err ? err : "?"); return 0; }
    handle *h = calloc(1, sizeof *h);
    h->e = e; h->audio = calloc(AUDIO_CAP, sizeof(int16_t)); h->rate = T369_AUDIO_RATE; h->channels = 2;
    if (disk) {
        const char *d = (*env)->GetStringUTFChars(env, disk, NULL);
        if (!t369_set_disk_image(e, d)) __android_log_print(ANDROID_LOG_WARN, TAG, "no disk image at %s", d);
        (*env)->ReleaseStringUTFChars(env, disk, d);
    }
    t369_set_sim(e, true);
    t369_set_fake_audio(e, true);
    t369_set_audio_out(e, on_pcm, h);
    t369_set_fast(e, true);
    t369_set_network(e, true, NULL);
    return (jlong)(intptr_t)h;
}

JNIEXPORT void JNICALL Java_com_linxulate_t369emu_Native_destroy(JNIEnv *env, jclass cls, jlong hp) {
    (void)env; (void)cls;
    handle *h = (handle *)(intptr_t)hp;
    if (!h) return;
    t369_destroy(h->e); free(h->audio); free(h);
}

/* Runs until the emulated clock reaches `target`; returns the stop reason, or null. */
JNIEXPORT jstring JNICALL Java_com_linxulate_t369emu_Native_runUntil(JNIEnv *env, jclass cls, jlong hp, jlong target) {
    (void)cls;
    handle *h = (handle *)(intptr_t)hp;
    const char *r = t369_run_until_clock(h->e, (uint64_t)target);
    return r ? (*env)->NewStringUTF(env, r) : NULL;
}

JNIEXPORT jlong JNICALL Java_com_linxulate_t369emu_Native_clock(JNIEnv *env, jclass cls, jlong hp) {
    (void)env; (void)cls;
    return (jlong)t369_clock(((handle *)(intptr_t)hp)->e);
}

JNIEXPORT jlong JNICALL Java_com_linxulate_t369emu_Native_steps(JNIEnv *env, jclass cls, jlong hp) {
    (void)env; (void)cls;
    return (jlong)t369_steps(((handle *)(intptr_t)hp)->e);
}

JNIEXPORT jdouble JNICALL Java_com_linxulate_t369emu_Native_clockHz(JNIEnv *env, jclass cls) {
    (void)env; (void)cls;
    return T369_CLOCK_HZ;
}

/* Copies the 240x320 RGB565 screen into a direct ByteBuffer; false if the screen isn't up yet. */
JNIEXPORT jboolean JNICALL Java_com_linxulate_t369emu_Native_screen(JNIEnv *env, jclass cls, jlong hp, jobject buf) {
    (void)cls;
    handle *h = (handle *)(intptr_t)hp;
    void *px = (*env)->GetDirectBufferAddress(env, buf);
    if (!px || (*env)->GetDirectBufferCapacity(env, buf) < T369_SCREEN_W * T369_SCREEN_H * 2) return JNI_FALSE;
    return t369_screen(h->e, px) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_linxulate_t369emu_Native_key(JNIEnv *env, jclass cls, jlong hp, jint row, jint col, jboolean down) {
    (void)env; (void)cls;
    t369_key(((handle *)(intptr_t)hp)->e, row, col, down);
}

/* Saved phone state (settings, theme, files): 1 loaded, 0 no file, -1 not usable. */
JNIEXPORT jint JNICALL Java_com_linxulate_t369emu_Native_loadState(JNIEnv *env, jclass cls, jlong hp, jstring path) {
    (void)cls;
    const char *p = (*env)->GetStringUTFChars(env, path, NULL);
    int r = t369_load_state(((handle *)(intptr_t)hp)->e, p);
    (*env)->ReleaseStringUTFChars(env, path, p);
    return r;
}
JNIEXPORT jboolean JNICALL Java_com_linxulate_t369emu_Native_saveState(JNIEnv *env, jclass cls, jlong hp, jstring path) {
    (void)cls;
    const char *p = (*env)->GetStringUTFChars(env, path, NULL);
    bool ok = t369_save_state(((handle *)(intptr_t)hp)->e, p);
    (*env)->ReleaseStringUTFChars(env, path, p);
    return ok ? JNI_TRUE : JNI_FALSE;
}
/* Fake network: incoming call from a number, the caller hangs up, a text message to the phone. */
JNIEXPORT jboolean JNICALL Java_com_linxulate_t369emu_Native_netCall(JNIEnv *env, jclass cls, jlong hp, jstring number) {
    (void)cls;
    const char *n = (*env)->GetStringUTFChars(env, number, NULL);
    bool ok = t369_net_incoming_call(((handle *)(intptr_t)hp)->e, n);
    (*env)->ReleaseStringUTFChars(env, number, n);
    return ok ? JNI_TRUE : JNI_FALSE;
}
JNIEXPORT jboolean JNICALL Java_com_linxulate_t369emu_Native_netHangup(JNIEnv *env, jclass cls, jlong hp) {
    (void)env; (void)cls;
    return t369_net_remote_hangup(((handle *)(intptr_t)hp)->e) ? JNI_TRUE : JNI_FALSE;
}
JNIEXPORT jboolean JNICALL Java_com_linxulate_t369emu_Native_netSms(JNIEnv *env, jclass cls, jlong hp, jstring from, jstring text) {
    (void)cls;
    const char *f = (*env)->GetStringUTFChars(env, from, NULL), *t = (*env)->GetStringUTFChars(env, text, NULL);
    bool ok = t369_net_sms(((handle *)(intptr_t)hp)->e, f, t);
    (*env)->ReleaseStringUTFChars(env, from, f); (*env)->ReleaseStringUTFChars(env, text, t);
    return ok ? JNI_TRUE : JNI_FALSE;
}
JNIEXPORT jint JNICALL Java_com_linxulate_t369emu_Native_netCallState(JNIEnv *env, jclass cls, jlong hp) {
    (void)env; (void)cls;
    return t369_net_call_state(((handle *)(intptr_t)hp)->e, NULL, 0);
}
JNIEXPORT jlong JNICALL Java_com_linxulate_t369emu_Native_storageWrites(JNIEnv *env, jclass cls, jlong hp) {
    (void)env; (void)cls;
    return (jlong)t369_storage_writes(((handle *)(intptr_t)hp)->e);
}

/* Moves queued audio samples (interleaved 16-bit stereo at T369_AUDIO_RATE) into buf[offset..];
 * returns how many (whole stereo frames only). */
JNIEXPORT jint JNICALL Java_com_linxulate_t369emu_Native_readAudio(JNIEnv *env, jclass cls, jlong hp, jshortArray buf, jint offset) {
    (void)cls;
    handle *h = (handle *)(intptr_t)hp;
    jsize cap = (*env)->GetArrayLength(env, buf) - offset;
    int n = h->audio_n < cap ? h->audio_n : cap;
    n &= ~1;
    if (n <= 0 || offset < 0) return 0;
    int first = AUDIO_CAP - h->audio_r < n ? AUDIO_CAP - h->audio_r : n;   /* up to the ring's end, then the rest */
    (*env)->SetShortArrayRegion(env, buf, offset, first, h->audio + h->audio_r);
    if (n > first) (*env)->SetShortArrayRegion(env, buf, offset + first, n - first, h->audio);
    h->audio_r = (h->audio_r + n) % AUDIO_CAP;
    h->audio_n -= n;
    return n;
}
