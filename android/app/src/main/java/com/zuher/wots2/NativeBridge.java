package com.zuher.wots2;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.widget.Toast;
import android.os.Build;
import android.os.VibrationEffect;
import android.os.Vibrator;

/** JNI bridge to libwots2.so (android_glue.cpp). */
public final class NativeBridge {
    private static Context appContext;
    private static boolean loaded;

    // Dipakai ulang (Beta 5): dulu Handler + Vibrator lookup + Toast baru
    // tiap panggilan dari thread game.
    private static final Handler MAIN_HANDLER = new Handler(Looper.getMainLooper());
    private static volatile Vibrator vibrator;
    private static volatile boolean vibratorChecked;
    private static volatile boolean hasVibrator;
    // Hanya disentuh di main thread (lewat MAIN_HANDLER).
    private static Toast drsToast;
    private static final StringBuilder drsBuilder = new StringBuilder(24);

    private NativeBridge() {}

    public static synchronized void ensureLoaded() {
        if (loaded) return;
        try {
            System.loadLibrary("SDL2");
            System.loadLibrary("wots2");
            loaded = true;
        } catch (UnsatisfiedLinkError e) {
            // SDLActivity will surface the real error when the game starts.
            loaded = false;
        }
    }

    public static void setContext(Context ctx) {
        appContext = ctx.getApplicationContext();
        // Konteks berganti: jangan pakai Vibrator/Toast dari konteks lama.
        vibrator = null;
        vibratorChecked = false;
        hasVibrator = false;
        MAIN_HANDLER.post(() -> drsToast = null);
    }

    public static native void nativeSetTouch(int mask, int lx, int ly, int rx, int ry);

    public static native void nativeApplySettings(float resMult, int fps, boolean widescreen,
                                                  boolean lighting, int volume, boolean vibration, boolean drs, boolean mipmap,
                                                  boolean drsIndicator, boolean debugNoCull, int debugMapTile, int rumblePad);

    public static native int nativeFrameCount();

    /** 1.0: jeda game di batas frame (audio ikut jeda). Aman dipanggil
     *  berulang; false = lanjut. */
    public static native void nativeSetPaused(boolean paused);


    /** Called from native (game thread) when DRS changes resolution. */
    public static void onDrsIndicator(float mult) {
        Context ctx = appContext;
        if (ctx == null) return;
        MAIN_HANDLER.post(() -> {
            // Setara String.format("Resolusi %.2fx (DRS)", mult) untuk
            // mult >= 0, tanpa Formatter.  Toast yang sama dipakai ulang:
            // perubahan DRS beruntun memperbarui teks, bukan menumpuk toast.
            int hundredths = Math.round(mult * 100f);
            drsBuilder.setLength(0);
            drsBuilder.append(Lang.t(new SettingsStore(ctx), "Resolusi ", "Resolution ")).append(hundredths / 100).append('.');
            int frac = hundredths % 100;
            if (frac < 10) drsBuilder.append('0');
            drsBuilder.append(frac).append("x (DRS)");
            if (drsToast == null) {
                drsToast = Toast.makeText(ctx, drsBuilder.toString(),
                        Toast.LENGTH_SHORT);
            } else {
                drsToast.setText(drsBuilder.toString());
                drsToast.setDuration(Toast.LENGTH_SHORT);
            }
            drsToast.show();
        });
    }

    /** Called from native (game thread) when the game rumbles the pad. */
    public static void onRumble(boolean small, int big) {
        Vibrator vib = vibrator;
        if (!vibratorChecked) {
            Context ctx = appContext;
            if (ctx == null) return;
            vib = (Vibrator) ctx.getSystemService(Context.VIBRATOR_SERVICE);
            hasVibrator = vib != null && vib.hasVibrator();
            vibrator = vib;
            vibratorChecked = true;
        }
        if (vib == null || !hasVibrator) return;
        if (!small && big <= 0) {
            vib.cancel();
            return;
        }
        int amplitude = small ? 255 : Math.max(40, Math.min(255, big));
        if (Build.VERSION.SDK_INT >= 26) {
            vib.vibrate(VibrationEffect.createOneShot(140, amplitude));
        } else {
            vib.vibrate(140);
        }
    }
}
