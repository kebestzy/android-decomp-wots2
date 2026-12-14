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
    }

    public static native void nativeSetTouch(int mask, int lx, int ly, int rx, int ry);

    public static native void nativeApplySettings(float resMult, int fps, boolean widescreen,
                                                  boolean lighting, int volume, boolean vibration, boolean drs, boolean mipmap,
                                                  boolean drsIndicator, boolean debugNoCull, int debugMapTile, int rumblePad);

    public static native int nativeFrameCount();


    /** Called from native (game thread) when DRS changes resolution. */
    public static void onDrsIndicator(float mult) {
        Context ctx = appContext;
        if (ctx == null) return;
        new Handler(Looper.getMainLooper()).post(() ->
                Toast.makeText(ctx, String.format(java.util.Locale.US,
                        "Resolusi %.2fx (DRS)", mult), Toast.LENGTH_SHORT).show());
    }

    /** Called from native (game thread) when the game rumbles the pad. */
    public static void onRumble(boolean small, int big) {
        Context ctx = appContext;
        if (ctx == null) return;
        Vibrator vib = (Vibrator) ctx.getSystemService(Context.VIBRATOR_SERVICE);
        if (vib == null || !vib.hasVibrator()) return;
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
