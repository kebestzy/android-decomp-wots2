package com.zuher.wots2;

import android.content.Context;
import android.graphics.Color;
import android.hardware.input.InputManager;
import android.app.AlertDialog;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Process;
import android.os.Looper;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.RelativeLayout;
import android.widget.TextView;
import android.widget.Toast;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.util.Arrays;

/**
 * The game screen: SDLActivity (surface + native thread) with the touch
 * overlay and an always-tappable gear button on top, including during
 * cutscenes/menus.  Settings changes apply live via the native frame hook.
 *
 * Beta 1: overlay auto-hide saat gamepad terhubung (settings.hideTouchOnPad;
 * gear tetap bisa ditap, long-press gear = override manual tampilkan lagi,
 * editor selalu menampilkan overlay).  Edit bar: preset, undo, sembunyi/
 * tampil + ukuran tombol terpilih.  Game tidak di-pause selama editor
 * (tidak ada API pause yang aman).
 */
public final class GameActivity extends SDLActivity {
    private SettingsStore settings;
    private TouchOverlayView overlay;
    private TextView fpsText;
    private LinearLayout editBar;
    private final Handler handler = new Handler(Looper.getMainLooper());
    // Satu Runnable untuk rantai updateFps: dulu this::updateFps membuat
    // objek baru tiap post dan onPause tidak membatalkannya, jadi rantai
    // bisa berlipat tiap pause/resume.  Sekarang selalu removeCallbacks
    // dulu sebelum post, dan dibatalkan di onPause/onDestroy.
    private final Runnable fpsRunnable = this::updateFps;
    private int lastFrameCount;
    private long lastFpsTime;
    private boolean fpsRunning;
    private final StringBuilder fpsBuilder = new StringBuilder(24);
    private String lastFpsText = "";
    private AlertDialog settingsDialog;
    private boolean pauseHeld;  // 1.0: native pause sedang diminta dari sini
    private Object backCallback;  // OnBackInvokedCallback (API 33+), refleksi agar minSdk 24 aman

    private InputManager inputManager;
    private boolean padConnected;
    private String padName = "";
    private boolean padStateKnown;
    private boolean manualShowOverride;  // long-press gear: paksa overlay tampil
    // Cache daftar deviceId hasil scan terakhir.  Polling 500ms dulu
    // selalu getDevice() (IPC) per perangkat + isRealGamepad penuh walau
    // tidak ada yang berubah; sekarang scan penuh hanya bila daftar id
    // berubah, listener memaksa, atau berkala (lihat updateFps).
    private int[] cachedDeviceIds;
    private int pollsSincePadScan;

    private final InputManager.InputDeviceListener padListener =
            new InputManager.InputDeviceListener() {
                @Override public void onInputDeviceAdded(int deviceId) {
                    refreshPadState(true, true);
                }
                @Override public void onInputDeviceRemoved(int deviceId) {
                    refreshPadState(true, true);
                }
                @Override public void onInputDeviceChanged(int deviceId) {
                    // Id sama tapi sifat perangkat berubah: wajib scan penuh.
                    refreshPadState(true, true);
                }
            };

    @Override
    protected String[] getLibraries() {
        return new String[]{"SDL2", "wots2"};
    }

    @Override
    protected String[] getArguments() {
        // argv[1] = extracted game data, argv[2] = app files dir.
        return new String[]{
                MainActivity.gameDir(this).getAbsolutePath(),
                getFilesDir().getAbsolutePath(),
        };
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        settings = new SettingsStore(this);
        // Deliberately no settings.writeNativeFile() here: the launcher
        // wrote settings.txt right before starting us, and this process's
        // SharedPreferences view could be staler than that file.  Gear-menu
        // changes save (commit) and apply live from here.
        NativeBridge.setContext(this);
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        overlay = new TouchOverlayView(this, settings);
        mLayout.addView(overlay, new RelativeLayout.LayoutParams(
                RelativeLayout.LayoutParams.MATCH_PARENT,
                RelativeLayout.LayoutParams.MATCH_PARENT));

        // Beta 7: gear adalah kontrol overlay (matching PS2, bisa
        // digeser/disembunyikan di editor/submenu). Sembunyi = Back.
        overlay.setGearCallback(this::showSettings);
        overlay.setOnLongClickListener(v -> {
            manualShowOverride = !manualShowOverride;
            applyPadVisibility();
            return true;
        });

        fpsText = new TextView(this);
        fpsText.setTextColor(Color.argb(235, 255, 255, 255));
        fpsText.setTextSize(13);
        fpsText.setTypeface(android.graphics.Typeface.DEFAULT_BOLD);
        fpsText.setBackground(Ui.rounded(this, 0x8C121216, 0x59FFFFFF, 9));
        fpsText.setPadding(dp(9), dp(4), dp(9), dp(4));
        RelativeLayout.LayoutParams fpsLp = new RelativeLayout.LayoutParams(
                RelativeLayout.LayoutParams.WRAP_CONTENT,
                RelativeLayout.LayoutParams.WRAP_CONTENT);
        fpsLp.addRule(RelativeLayout.ALIGN_PARENT_TOP);
        fpsLp.addRule(RelativeLayout.ALIGN_PARENT_LEFT);
        fpsLp.topMargin = dp(6);
        fpsLp.leftMargin = dp(6);
        fpsText.setLayoutParams(fpsLp);
        fpsText.setVisibility(settings.fpsOverlay ? View.VISIBLE : View.GONE);
        mLayout.addView(fpsText);

        buildEditBar();

        // Gamepad: listener + polling ringan di updateFps sebagai cadangan
        // (Bluetooth kadang tidak memicu listener dengan andal).
        inputManager = (InputManager) getSystemService(Context.INPUT_SERVICE);
        if (inputManager != null)
            inputManager.registerInputDeviceListener(padListener, handler);
        refreshPadState(false, true);
        registerBackGesture();
    }

    /**
     * Beta 8: swipe Back (gesture tepi layar) tidak membuka pengaturan di
     * Beta 7. Jalur lama onBackPressed tidak cukup: view SDL yang fokus
     * menelan KEYCODE_BACK sebagai key event native, dan gesture modern
     * (MIUI/Android 13) lewat OnBackInvokedCallback. Tangkap tiga jalur:
     * callback gesture, dispatchKeyEvent, dan onBackPressed lama.
     */
    /** Catat jalur Back ke logcat + wots2.log; tidak pernah melempar. */
    private void logBack(String msg, Throwable t) {
        try {
            if (t != null) android.util.Log.e("WOTS2", "[back] " + msg, t);
            else android.util.Log.i("WOTS2", "[back] " + msg);
        } catch (Throwable ignored) {}
        try {
            java.io.FileWriter w = new java.io.FileWriter(
                    new File(getFilesDir(), "wots2.log"), true);
            w.write("[back] " + msg
                    + (t != null ? " : " + t.getClass().getName()
                            + " " + t.getMessage() : "") + "\n");
            w.close();
        } catch (Throwable ignored) {}
    }

    private void registerBackGesture() {
        if (Build.VERSION.SDK_INT < 33) {
            logBack("sdk<33, gesture callback dilewati", null);
            return;
        }
        try {
            // Beta 8.1: kelas nyata BackGesture, bukan Proxy. Refleksi
            // hanya untuk memuat kelas app ini di SDK >= 33.
            Class<?> cls = Class.forName("com.zuher.wots2.BackGesture");
            backCallback = cls.getDeclaredMethod("register",
                    android.app.Activity.class, Runnable.class)
                    .invoke(null, this, (Runnable) this::handleBack);
            logBack("gesture callback terdaftar", null);
        } catch (Throwable t) {
            // Throwable, bukan Exception: kegagalan kelas/API di Android
            // bisa berupa Error dan tidak boleh menjatuhkan Play.
            backCallback = null;
            logBack("gesture callback gagal, fallback dispatchKeyEvent", t);
        }
    }

    private void unregisterBackGesture() {
        if (backCallback == null || Build.VERSION.SDK_INT < 33) return;
        try {
            Class<?> cls = Class.forName("com.zuher.wots2.BackGesture");
            cls.getDeclaredMethod("unregister", android.app.Activity.class, Object.class)
                    .invoke(null, this, backCallback);
        } catch (Throwable t) {
            logBack("unregister gesture gagal", t);
        }
        backCallback = null;
    }

    /** Back di mana pun: tutup panel bila terbuka, selain itu buka pengaturan. */
    private void handleBack() {
        logBack("handleBack terpanggil", null);
        try {
            if (settingsDialog != null && settingsDialog.isShowing()) {
                settingsDialog.dismiss();
            } else if (overlay != null && overlay.isEditMode()) {
                setEditMode(false);
            } else {
                showSettings();
            }
        } catch (Throwable t) {
            logBack("handleBack gagal", t);
        }
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        try {
            if (event.getKeyCode() == KeyEvent.KEYCODE_BACK) {
                int src = event.getSource();
                boolean pad = (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                        || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
                        || (src & InputDevice.SOURCE_DPAD) == InputDevice.SOURCE_DPAD;
                if (!pad) {
                    if (event.getAction() == KeyEvent.ACTION_UP) handleBack();
                    return true;  // jangan sampai SDL menelannya sebagai key native
                }
            }
        } catch (Throwable t) {
            logBack("dispatchKeyEvent gagal, fallback super", t);
        }
        return super.dispatchKeyEvent(event);
    }

    private void buildEditBar() {
        // Panel editor kecil dua baris di tengah atas (mockup final),
        // bukan bar raksasa atas-bawah.  Lebar ~72% layar, maks 560dp,
        // di bawah hint MODE EDIT yang digambar overlay.
        editBar = Ui.editorPanel(this, settings, overlay,
                () -> setEditMode(false));
        int screenPx = getResources().getDisplayMetrics().widthPixels;
        int width = Math.min(dp(560), (int) (screenPx * 0.72f));
        RelativeLayout.LayoutParams editLp = new RelativeLayout.LayoutParams(
                width, RelativeLayout.LayoutParams.WRAP_CONTENT);
        editLp.addRule(RelativeLayout.ALIGN_PARENT_TOP);
        editLp.addRule(RelativeLayout.CENTER_HORIZONTAL);
        editLp.topMargin = dp(38);
        editBar.setLayoutParams(editLp);
        editBar.setVisibility(View.GONE);
        mLayout.addView(editBar);
    }

    private void setEditMode(boolean edit) {
        overlay.setEditMode(edit);
        editBar.setVisibility(edit ? View.VISIBLE : View.GONE);
        applyPadVisibility();
        updatePause();
    }

    /**
     * 1.0: "Saat pengaturan dibuka" — Jeda game (default) menghentikan
     * game di batas frame native (audio ikut jeda) selama panel
     * pengaturan (gear/swipe Back, termasuk submenu) atau editor tata
     * letak terbuka; Tetap jalan = perilaku lama. Dipanggil di setiap
     * transisi buka/tutup supaya tidak ada jalur yang lupa resume.
     */
    private void updatePause() {
        boolean want = settings != null && settings.pauseOnSettings
                && ((settingsDialog != null && settingsDialog.isShowing())
                    || (overlay != null && overlay.isEditMode()));
        if (want == pauseHeld) return;
        pauseHeld = want;
        if (overlay != null) overlay.resetState();
        try {
            NativeBridge.nativeSetPaused(want);
        } catch (UnsatisfiedLinkError ignored) {
        }
        logBack(want ? "jeda game (pengaturan/editor terbuka)"
                     : "game lanjut", null);
    }

    // ---- Gamepad connect/disconnect + auto-hide overlay ----

    /**
     * @param force scan penuh walau daftar deviceId tidak berubah
     *              (listener perangkat, awal, resume, berkala).  Tanpa
     *              force, daftar id yang sama = keadaan pad sama, jadi
     *              cukup terapkan ulang visibilitas (pengaturan bisa
     *              berubah) tanpa IPC getDevice per perangkat.
     */
    private void refreshPadState(boolean toastOnChange, boolean force) {
        int[] ids = InputDevice.getDeviceIds();
        if (!force && padStateKnown && Arrays.equals(ids, cachedDeviceIds)) {
            applyPadVisibility();
            return;
        }
        cachedDeviceIds = ids;
        pollsSincePadScan = 0;
        boolean connected = false;
        String name = "";
        for (int id : ids) {
            InputDevice dev = InputDevice.getDevice(id);
            // Auto-hide touch hanya untuk gamepad asli — saringan yang
            // sama dengan remap UI + native (pad_filter.h), jadi sensor
            // fingerprint/keyboard/virtual tidak menyembunyikan overlay.
            if (GamepadUi.isRealGamepad(dev)) {
                connected = true;
                name = dev.getName() != null ? dev.getName() : "Gamepad";
                break;
            }
        }
        boolean changed = !padStateKnown || connected != padConnected;
        padConnected = connected;
        padName = name;
        padStateKnown = true;
        if (changed && toastOnChange) {
            Toast.makeText(this, connected
                    ? Lang.t(settings, "Gamepad terhubung: ", "Gamepad connected: ") + padName
                    : Lang.t(settings, "Gamepad terputus", "Gamepad disconnected"), Toast.LENGTH_SHORT).show();
            if (!connected) manualShowOverride = false;
        }
        applyPadVisibility();
    }

    private void applyPadVisibility() {
        if (overlay == null) return;
        boolean hide = padConnected && settings.hideTouchOnPad
                && !manualShowOverride && !overlay.isEditMode();
        overlay.setAutoHidden(hide);
    }

    private void showSettings() {
        if (overlay != null) overlay.resetState();
        settingsDialog = SettingsDialog.show(this, settings, new SettingsDialog.Listener() {
            @Override public void onSettingsChanged() {
                manualShowOverride = false;
                overlay.setOpacityPreview(-1);
                overlay.refreshFromSettings();
                fpsText.setVisibility(settings.fpsOverlay ? View.VISIBLE : View.GONE);
                refreshPadState(false, false);
            }
            @Override public void onOpacityPreview(int opacity) {
                overlay.setOpacityPreview(opacity);
            }
            @Override public void onEditLayout() { setEditMode(true); }
            @Override public boolean onEditLayoutSupported() { return true; }
            @Override public void onExitGame() {
                if (pauseHeld) {
                    pauseHeld = false;
                    try { NativeBridge.nativeSetPaused(false); }
                    catch (UnsatisfiedLinkError ignored) {}
                }
                // Back to the launcher.  onDestroy() then exits this
                // ":game" process, so the next Play gets a fresh address
                // space; the launcher process is untouched.
                finish();
            }
            @Override public boolean onExitSupported() { return true; }
        });
        // Tutup panel (Simpan/Batal/swipe Back/keluar editor) -> cek ulang
        // jeda setelah transisi selesai: masuk editor dari submenu
        // men-dismiss panel dulu baru setEditMode(true), jadi ceknya
        // di-post agar editor yang baru terbuka tetap menjeda.
        settingsDialog.setOnDismissListener(d -> handler.post(this::updatePause));
        updatePause();
    }

    @Override
    public void onBackPressed() {
        handleBack();
    }

    @Override
    protected void onDestroy() {
        if (pauseHeld) {
            pauseHeld = false;
            try { NativeBridge.nativeSetPaused(false); }
            catch (UnsatisfiedLinkError ignored) {}
        }
        unregisterBackGesture();
        handler.removeCallbacks(fpsRunnable);
        if (inputManager != null)
            inputManager.unregisterInputDeviceListener(padListener);
        super.onDestroy();
        // This activity is the only thing in the ":game" process.  Guest
        // memory is mapped at fixed PS2 addresses and engine state is not
        // resettable, so the process must not be reused for a second
        // session: die here and let the next Play fork a fresh one.
        // killProcess, not System.exit: exit() runs Java shutdown hooks
        // and static teardown while SDL/audio native threads may still be
        // winding down — the 0.3-claude log shows exactly that race
        // ("pthread_mutex_lock called on a destroyed mutex" + abort right
        // after a clean game exit).  This process is meant to die whole;
        // kill it whole, no teardown ordering to race.
        Process.killProcess(Process.myPid());
    }

    @Override
    protected void onPause() {
        if (overlay != null) overlay.resetState();
        fpsRunning = false;
        handler.removeCallbacks(fpsRunnable);
        super.onPause();
    }

    @Override
    protected void onResume() {
        super.onResume();
        fpsRunning = true;
        lastFpsTime = System.currentTimeMillis();
        try {
            lastFrameCount = NativeBridge.nativeFrameCount();
        } catch (UnsatisfiedLinkError ignored) {
            lastFrameCount = 0;
        }
        refreshPadState(true, true);
        handler.removeCallbacks(fpsRunnable);
        handler.postDelayed(fpsRunnable, 500);
    }

    private void updateFps() {
        if (!fpsRunning) return;
        // Polling ringan gamepad (listener bisa melewatkan Bluetooth):
        // biasanya hanya membandingkan daftar deviceId; scan penuh paksa
        // tiap 10 poll (~5 dtk) sebagai jaring pengaman bila perangkat
        // berganti sifat tanpa ganti id dan tanpa event listener.
        refreshPadState(true, ++pollsSincePadScan >= 10);
        if (settings.fpsOverlay) {
            try {
                int frames = NativeBridge.nativeFrameCount();
                long now = System.currentTimeMillis();
                double dt = (now - lastFpsTime) / 1000.0;
                if (dt > 0) {
                    double fps = (frames - lastFrameCount) / dt;
                    // Beta 8: FPS watch simpel, cuma angka FPS.
                    fpsBuilder.setLength(0);
                    fpsBuilder.append(Math.round(fps)).append(" FPS");
                    if (!builderEquals(fpsBuilder, lastFpsText)) {
                        lastFpsText = fpsBuilder.toString();
                        fpsText.setText(lastFpsText);
                    }
                }
                lastFrameCount = frames;
                lastFpsTime = now;
            } catch (UnsatisfiedLinkError ignored) {
            }
        }
        handler.postDelayed(fpsRunnable, 500);
    }

    private static boolean builderEquals(StringBuilder sb, String s) {
        if (sb.length() != s.length()) return false;
        for (int i = 0; i < sb.length(); i++) {
            if (sb.charAt(i) != s.charAt(i)) return false;
        }
        return true;
    }

    private int dp(int v) {
        return (int) (v * getResources().getDisplayMetrics().density + 0.5f);
    }
}
