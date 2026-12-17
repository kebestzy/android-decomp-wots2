package com.zuher.wots2;

import android.annotation.TargetApi;
import android.app.Activity;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;

/**
 * Beta 8.1: callback gesture Back API 33+ sebagai kelas nyata.
 *
 * Beta 8 memakai java.lang.reflect.Proxy untuk mengimplementasikan
 * OnBackInvokedCallback. Itu rapuh: handler mengembalikan null untuk
 * hashCode()/equals()/toString() (NPE saat unboxing hashCode di dalam
 * dispatcher), dan kegagalan Proxy di Android bisa berupa Error yang
 * lolos dari catch (Exception). Kelas ini hanya dimuat lewat refleksi
 * bila SDK >= 33, jadi minSdk 24 tetap aman dan tidak ada Proxy sama
 * sekali di jalur Play.
 */
@TargetApi(33)
public final class BackGesture {
    private BackGesture() {}

    public static Object register(Activity activity, Runnable onBack) {
        OnBackInvokedCallback callback = onBack::run;
        activity.getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_OVERLAY, callback);
        return callback;
    }

    public static void unregister(Activity activity, Object callback) {
        if (callback instanceof OnBackInvokedCallback) {
            activity.getOnBackInvokedDispatcher()
                    .unregisterOnBackInvokedCallback((OnBackInvokedCallback) callback);
        }
    }
}
