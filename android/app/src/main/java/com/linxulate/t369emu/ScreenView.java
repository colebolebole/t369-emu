package com.linxulate.t369emu;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.view.View;

import java.nio.ByteBuffer;

/** Shows the phone's 240x320 screen, scaled to fit with the 3:4 aspect ratio kept. */
final class ScreenView extends View {
    private final Bitmap bitmap = Bitmap.createBitmap(Native.SCREEN_W, Native.SCREEN_H, Bitmap.Config.RGB_565);
    private final Paint paint = new Paint();
    private final Rect dst = new Rect();
    private String message;

    ScreenView(Context c) {
        super(c);
        paint.setFilterBitmap(false);
        paint.setTextSize(42);
        paint.setColor(Color.WHITE);
        paint.setTextAlign(Paint.Align.CENTER);
        bitmap.eraseColor(Color.BLACK);
    }

    /** Called from the emulation thread with a freshly copied frame. */
    void update(ByteBuffer rgb565) {
        synchronized (bitmap) {
            rgb565.rewind();
            bitmap.copyPixelsFromBuffer(rgb565);
        }
        postInvalidate();
    }

    /** A copy of the phone's screen, scaled up `scale` times with sharp (nearest-neighbour) pixels. */
    Bitmap snapshot(int scale) {
        Bitmap copy;
        synchronized (bitmap) { copy = bitmap.copy(Bitmap.Config.ARGB_8888, false); }
        if (scale <= 1) return copy;
        Bitmap big = Bitmap.createScaledBitmap(copy, copy.getWidth() * scale, copy.getHeight() * scale, false);
        copy.recycle();
        return big;
    }

    void setMessage(String m) {
        message = m;
        postInvalidate();
    }

    @Override
    protected void onMeasure(int wSpec, int hSpec) {
        int w = MeasureSpec.getSize(wSpec), h = MeasureSpec.getSize(hSpec);
        if (MeasureSpec.getMode(hSpec) == MeasureSpec.UNSPECIFIED) h = w * 4 / 3;
        int sw = Math.min(w, h * 3 / 4);
        setMeasuredDimension(w, Math.min(h, sw * 4 / 3));
    }

    @Override
    protected void onDraw(Canvas canvas) {
        canvas.drawColor(Color.BLACK);
        int w = getWidth(), h = getHeight();
        int sw = Math.min(w, h * 3 / 4), sh = sw * 4 / 3;
        int x = (w - sw) / 2, y = (h - sh) / 2;
        dst.set(x, y, x + sw, y + sh);
        synchronized (bitmap) {
            canvas.drawBitmap(bitmap, null, dst, paint);
        }
        if (message != null) {
            float ty = h / 2f;
            for (String line : message.split("\n")) {
                canvas.drawText(line, w / 2f, ty, paint);
                ty += paint.getTextSize() * 1.3f;
            }
        }
    }
}
