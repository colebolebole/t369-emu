package com.linxulate.t369emu;

import android.app.Activity;
import android.content.ClipData;
import android.content.Intent;
import android.database.Cursor;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.provider.OpenableColumns;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Locale;

/**
 * Samsung SGH-T369 firmware emulator: the phone's screen on top, its keypad below.
 * Needs the firmware (BootGen.cla, T369UVJK3.cla) and the file system image (tfs_a.img, built on a
 * PC with t369-emu/tools/make_fat.py), imported once with "Import files".
 */
public final class MainActivity extends Activity implements Emulator.Listener {
    private static final int REQ_IMPORT = 1;
    private static final String[] NEEDED = {"BootGen.cla", "T369UVJK3.cla"};

    private ScreenView screen;
    private TextView status;
    private Button turboButton, muteButton;
    private Emulator emu;

    /** Keypad matrix positions (row, col), as wired in the phone (see c/t369gui.c). */
    private static final int[] UP = {0, 0}, DOWN = {1, 3}, LEFT = {0, 2}, RIGHT = {0, 4}, OK = {0, 3},
            LSOFT = {1, 0}, RSOFT = {0, 1}, SEND = {1, 2}, CLEAR = {1, 4}, VOLUP = {4, 4}, VOLDOWN = {4, 3},
            STAR = {2, 3}, HASH = {2, 4};
    private static final int[][] DIGITS = {{2, 0}, {2, 1}, {2, 2}, {3, 0}, {3, 1}, {3, 2}, {3, 3}, {4, 0}, {4, 1}, {3, 4}};

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(0xFF202124);

        LinearLayout bar = row();
        status = new TextView(this);
        status.setTextColor(0xFFB0B0B0);
        status.setTextSize(12);
        status.setPadding(16, 4, 16, 0);
        root.addView(status);                                     // own line: the buttons need the width
        turboButton = smallButton("Turbo", v -> toggleTurbo());
        muteButton = smallButton("Mute", v -> toggleMute());
        bar.addView(turboButton);
        bar.addView(muteButton);
        bar.addView(smallButton("Network", v -> networkMenu()));
        bar.addView(smallButton("Screenshot", v -> screenshot()));
        Button importButton = smallButton("Import files", v -> pickFiles());
        importButton.setOnLongClickListener(v -> { confirmReset(); return true; });   // long press: reset the phone
        bar.addView(importButton);
        root.addView(bar);

        screen = new ScreenView(this);
        root.addView(screen, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1));
        root.addView(keypad());
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            root.setOnApplyWindowInsetsListener((v, insets) -> {    // keep clear of the status/nav bars
                android.graphics.Insets bars = insets.getInsets(android.view.WindowInsets.Type.systemBars());
                v.setPadding(bars.left, bars.top, bars.right, bars.bottom);
                return insets;
            });
        }
        setContentView(root);
    }

    // ---------------------------------------------------------------- keypad
    private LinearLayout keypad() {
        LinearLayout pad = new LinearLayout(this);
        pad.setOrientation(LinearLayout.VERTICAL);
        pad.setPadding(12, 8, 12, 12);
        pad.addView(keyRow(new String[] {"Menu", "▲", "Back"}, new int[][] {LSOFT, UP, RSOFT}));
        pad.addView(keyRow(new String[] {"◀", "OK", "▶"}, new int[][] {LEFT, OK, RIGHT}));
        pad.addView(keyRow(new String[] {"Call", "▼", "Clear"}, new int[][] {SEND, DOWN, CLEAR}));
        pad.addView(keyRow(new String[] {"1", "2", "3"}, new int[][] {DIGITS[1], DIGITS[2], DIGITS[3]}));
        pad.addView(keyRow(new String[] {"4", "5", "6"}, new int[][] {DIGITS[4], DIGITS[5], DIGITS[6]}));
        pad.addView(keyRow(new String[] {"7", "8", "9"}, new int[][] {DIGITS[7], DIGITS[8], DIGITS[9]}));
        pad.addView(keyRow(new String[] {"*", "0", "#"}, new int[][] {STAR, DIGITS[0], HASH}));
        pad.addView(keyRow(new String[] {"Vol −", "Vol +"}, new int[][] {VOLDOWN, VOLUP}));
        return pad;
    }

    private LinearLayout keyRow(String[] labels, int[][] keys) {
        LinearLayout r = row();
        for (int i = 0; i < labels.length; i++) r.addView(keyButton(labels[i], keys[i]),
                new LinearLayout.LayoutParams(0, dp(44), 1));
        return r;
    }

    private View keyButton(String label, int[] key) {
        TextView b = new TextView(this);
        b.setText(label);
        b.setGravity(Gravity.CENTER);
        b.setTextColor(Color.WHITE);
        b.setTextSize(16);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xFF3C4043);
        bg.setCornerRadius(dp(10));
        b.setBackground(bg);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, dp(44), 1);
        b.setLayoutParams(lp);
        b.setOnTouchListener((v, ev) -> {
            if (ev.getActionMasked() == MotionEvent.ACTION_DOWN) { bg.setColor(0xFF5F6368); press(key, true); }
            else if (ev.getActionMasked() == MotionEvent.ACTION_UP || ev.getActionMasked() == MotionEvent.ACTION_CANCEL) {
                bg.setColor(0xFF3C4043); press(key, false);
            }
            return true;
        });
        LinearLayout wrap = new LinearLayout(this);
        wrap.setPadding(dp(3), dp(3), dp(3), dp(3));
        wrap.addView(b, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.MATCH_PARENT));
        return wrap;
    }

    private void press(int[] key, boolean down) {
        if (emu != null) emu.key(key[0], key[1], down);
    }

    /** Hardware/adb keys: D-pad, Enter = OK, digits, * #, F1/F2 or Menu = soft keys, Del = Clear, Call. */
    private int[] mapKey(int code) {
        switch (code) {
            case KeyEvent.KEYCODE_DPAD_UP: return UP;
            case KeyEvent.KEYCODE_DPAD_DOWN: return DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT: return LEFT;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return RIGHT;
            case KeyEvent.KEYCODE_DPAD_CENTER: case KeyEvent.KEYCODE_ENTER: return OK;
            case KeyEvent.KEYCODE_F1: case KeyEvent.KEYCODE_MENU: return LSOFT;
            case KeyEvent.KEYCODE_F2: return RSOFT;
            case KeyEvent.KEYCODE_F3: case KeyEvent.KEYCODE_CALL: return SEND;
            case KeyEvent.KEYCODE_DEL: return CLEAR;
            case KeyEvent.KEYCODE_STAR: return STAR;
            case KeyEvent.KEYCODE_POUND: return HASH;
            default:
                if (code >= KeyEvent.KEYCODE_0 && code <= KeyEvent.KEYCODE_9) return DIGITS[code - KeyEvent.KEYCODE_0];
                return null;
        }
    }

    @Override
    public boolean onKeyDown(int code, KeyEvent ev) {
        int[] k = mapKey(code);
        if (k == null) return super.onKeyDown(code, ev);
        if (ev.getRepeatCount() == 0) press(k, true);
        return true;
    }

    @Override
    public boolean onKeyUp(int code, KeyEvent ev) {
        int[] k = mapKey(code);
        if (k == null) return super.onKeyUp(code, ev);
        press(k, false);
        return true;
    }

    // ---------------------------------------------------------------- lifecycle
    @Override
    protected void onResume() {
        super.onResume();
        if (emu == null) startEmulator();
        else emu.setPaused(false);
    }

    @Override
    protected void onPause() {
        super.onPause();
        if (emu != null) emu.setPaused(true);
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        if (emu != null) emu.stop();
        emu = null;
    }

    private File fwDir() { return new File(getFilesDir(), "firmware"); }
    private File diskFile() { return new File(getFilesDir(), "tfs_a.img"); }
    /** The phone's saved settings, theme and files (see Emulator). */
    private File stateFile() { return new File(getFilesDir(), "phone_state.sav"); }

    private void confirmReset() {
        new android.app.AlertDialog.Builder(this)
                .setTitle("Reset phone?")
                .setMessage("Forget the phone's saved settings, theme and files, and restart it fresh.")
                .setPositiveButton("Reset", (d, w) -> {
                    if (emu != null) emu.stop();     // saves on the way out, so delete afterwards
                    emu = null;
                    stateFile().delete();
                    startEmulator();
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void startEmulator() {
        for (String n : NEEDED)
            if (!new File(fwDir(), n).isFile()) {
                screen.setMessage("No firmware yet.\n\nTap \"Import files\" and pick\nBootGen.cla, T369UVJK3.cla\nand tfs_a.img");
                return;
            }
        screen.setMessage(diskFile().isFile() ? null : "(no tfs_a.img: the phone\nboots without its files)");
        emu = new Emulator(fwDir().getPath(), diskFile().isFile() ? diskFile().getPath() : null, stateFile().getPath(), screen, this);
        emu.start();
        if (diskFile().isFile()) screen.setMessage(null);
    }

    private void restartEmulator() {
        if (emu != null) emu.stop();
        emu = null;
        startEmulator();
    }

    @Override
    public void onStatus(double speed, double load, long steps) {
        runOnUiThread(() -> status.setText(String.format(Locale.US, "Speed %.0f%%%s · CPU %.0f%% · %.2f G",
                speed * 100, emu != null && emu.isTurbo() ? " turbo" : "", load * 100, steps / 1e9)));
    }

    @Override
    public void onNetResult(String message) {
        runOnUiThread(() -> Toast.makeText(this, message, Toast.LENGTH_SHORT).show());
    }

    // ---------------------------------------------------------------- screenshots
    /** Saves the phone's screen (3x, 720x960 PNG) to Pictures/T369 Emulator in the gallery. */
    private void screenshot() {
        if (emu == null) { Toast.makeText(this, "Import the firmware first.", Toast.LENGTH_SHORT).show(); return; }
        android.graphics.Bitmap shot = screen.snapshot(3);
        String name = "T369_" + new java.text.SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(new java.util.Date()) + ".png";
        try {
            String where;
            if (android.os.Build.VERSION.SDK_INT >= 29) {
                android.content.ContentValues cv = new android.content.ContentValues();
                cv.put(android.provider.MediaStore.Images.Media.DISPLAY_NAME, name);
                cv.put(android.provider.MediaStore.Images.Media.MIME_TYPE, "image/png");
                cv.put(android.provider.MediaStore.Images.Media.RELATIVE_PATH, "Pictures/T369 Emulator");
                cv.put(android.provider.MediaStore.Images.Media.IS_PENDING, 1);
                Uri uri = getContentResolver().insert(android.provider.MediaStore.Images.Media.EXTERNAL_CONTENT_URI, cv);
                if (uri == null) throw new java.io.IOException("no media store");
                try (OutputStream out = getContentResolver().openOutputStream(uri)) {
                    if (out == null || !shot.compress(android.graphics.Bitmap.CompressFormat.PNG, 100, out)) throw new java.io.IOException("write failed");
                }
                cv.clear();
                cv.put(android.provider.MediaStore.Images.Media.IS_PENDING, 0);
                getContentResolver().update(uri, cv, null, null);
                where = "Pictures/T369 Emulator";
            } else {                                   // Android 8-9: the app's own Pictures folder
                File dir = new File(getExternalFilesDir(android.os.Environment.DIRECTORY_PICTURES), "");
                dir.mkdirs();
                File f = new File(dir, name);
                try (OutputStream out = new FileOutputStream(f)) { shot.compress(android.graphics.Bitmap.CompressFormat.PNG, 100, out); }
                where = f.getParent();
            }
            screen.animate().alpha(0.3f).setDuration(60).withEndAction(() -> screen.animate().alpha(1f).setDuration(120));
            Toast.makeText(this, "Screenshot saved: " + where + "/" + name, Toast.LENGTH_SHORT).show();
        } catch (Exception e) {
            Toast.makeText(this, "Could not save the screenshot: " + e.getMessage(), Toast.LENGTH_LONG).show();
        } finally {
            shot.recycle();
        }
    }

    // ---------------------------------------------------------------- fake network
    private String lastCall = "+15551234567", lastSmsFrom = "+15551234567", lastSmsText = "";

    private void networkMenu() {
        if (emu == null) { Toast.makeText(this, "Import the firmware first.", Toast.LENGTH_SHORT).show(); return; }
        new android.app.AlertDialog.Builder(this)
                .setTitle("Network")
                .setItems(new String[] {"Incoming call…", "Caller hangs up", "Send a text message…"}, (d, which) -> {
                    if (which == 0) callDialog();
                    else if (which == 1) emu.netHangup();
                    else smsDialog();
                })
                .show();
    }

    private android.widget.EditText field(String hint, String value, int type) {
        android.widget.EditText e = new android.widget.EditText(this);
        e.setHint(hint);
        e.setText(value);
        e.setInputType(type);
        return e;
    }

    private LinearLayout dialogBox(View... views) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int p = (int) (20 * getResources().getDisplayMetrics().density);
        box.setPadding(p, p / 2, p, 0);
        for (View v : views) box.addView(v);
        return box;
    }

    private void callDialog() {
        android.widget.EditText num = field("Caller's phone number", lastCall, android.text.InputType.TYPE_CLASS_PHONE);
        TextView note = new TextView(this);
        note.setText("The phone rings: answer or reject it on the phone. Network > Caller hangs up ends it from the other side.");
        new android.app.AlertDialog.Builder(this)
                .setTitle("Incoming call")
                .setView(dialogBox(num, note))
                .setPositiveButton("Call", (d, w) -> {
                    String n = num.getText().toString().replaceAll("[\\s()\\-]", "");
                    if (!n.matches("[+]?[0-9*#]+")) { Toast.makeText(this, "A caller number can only have digits (and + * #).", Toast.LENGTH_LONG).show(); return; }
                    lastCall = n;
                    emu.netCall(n);
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void smsDialog() {
        android.widget.EditText from = field("From: a number, or a name (up to 11 letters)", lastSmsFrom, android.text.InputType.TYPE_CLASS_TEXT);
        android.widget.EditText text = field("Message (up to 160 characters)", lastSmsText,
                android.text.InputType.TYPE_CLASS_TEXT | android.text.InputType.TYPE_TEXT_FLAG_MULTI_LINE | android.text.InputType.TYPE_TEXT_FLAG_CAP_SENTENCES);
        text.setFilters(new android.text.InputFilter[] {new android.text.InputFilter.LengthFilter(160)});
        text.setMinLines(3);
        new android.app.AlertDialog.Builder(this)
                .setTitle("Send a text message to the phone")
                .setView(dialogBox(from, text))
                .setPositiveButton("Send", (d, w) -> {
                    String f = from.getText().toString().trim();
                    if (f.isEmpty()) { Toast.makeText(this, "Enter who it is from.", Toast.LENGTH_SHORT).show(); return; }
                    lastSmsFrom = f; lastSmsText = text.getText().toString();
                    emu.netSms(f, lastSmsText);
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    @Override
    public void onStopped(String reason) {
        runOnUiThread(() -> screen.setMessage("Stopped:\n" + reason));
    }

    private void toggleTurbo() {
        if (emu == null) return;
        emu.setTurbo(!emu.isTurbo());
        turboButton.setTextColor(emu.isTurbo() ? 0xFF8AB4F8 : Color.WHITE);
    }

    private void toggleMute() {
        if (emu == null) return;
        emu.setMuted(!emu.isMuted());
        muteButton.setTextColor(emu.isMuted() ? 0xFF8AB4F8 : Color.WHITE);
    }

    // ---------------------------------------------------------------- importing the files
    private void pickFiles() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        startActivityForResult(i, REQ_IMPORT);
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req != REQ_IMPORT || res != RESULT_OK || data == null) return;
        ClipData clip = data.getClipData();
        int n = clip != null ? clip.getItemCount() : 1, ok = 0;
        StringBuilder skipped = new StringBuilder();
        for (int k = 0; k < n; k++) {
            Uri u = clip != null ? clip.getItemAt(k).getUri() : data.getData();
            String name = displayName(u);
            File out = null;
            for (String need : NEEDED) if (need.equalsIgnoreCase(name)) out = new File(fwDir(), need);
            if (name != null && name.toLowerCase(Locale.US).endsWith(".img")) out = diskFile();
            if (out == null) { skipped.append(' ').append(name); continue; }
            if (copy(u, out)) ok++;
        }
        Toast.makeText(this, "Imported " + ok + " file(s)" + (skipped.length() > 0 ? "; ignored:" + skipped : ""),
                Toast.LENGTH_LONG).show();
        restartEmulator();
    }

    private String displayName(Uri u) {
        try (Cursor c = getContentResolver().query(u, new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst()) return c.getString(0);
        } catch (Exception ignored) {}
        return u.getLastPathSegment();
    }

    private boolean copy(Uri u, File out) {
        out.getParentFile().mkdirs();
        try (InputStream in = getContentResolver().openInputStream(u); OutputStream os = new FileOutputStream(out)) {
            byte[] buf = new byte[1 << 16];
            for (int r; (r = in.read(buf)) > 0; ) os.write(buf, 0, r);
            return true;
        } catch (Exception e) {
            Toast.makeText(this, "Copy failed: " + e.getMessage(), Toast.LENGTH_LONG).show();
            return false;
        }
    }

    // ---------------------------------------------------------------- helpers
    private LinearLayout row() {
        LinearLayout r = new LinearLayout(this);
        r.setOrientation(LinearLayout.HORIZONTAL);
        r.setGravity(Gravity.CENTER_VERTICAL);
        return r;
    }

    private Button smallButton(String text, View.OnClickListener l) {
        Button b = new Button(this, null, android.R.attr.borderlessButtonStyle);
        b.setText(text);
        b.setTextColor(Color.WHITE);
        b.setAllCaps(false);
        b.setFocusable(false);            // D-pad/Enter keys must reach the phone, not these buttons
        b.setOnClickListener(l);
        b.setMinWidth(0); b.setMinimumWidth(0);
        b.setPadding(4, b.getPaddingTop(), 4, b.getPaddingBottom());
        b.setTextSize(14);
        b.setLayoutParams(new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));   // share the bar
        return b;
    }

    private int dp(int v) { return Math.round(v * getResources().getDisplayMetrics().density); }
}
