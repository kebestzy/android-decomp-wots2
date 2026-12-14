package com.zuher.wots2;

import android.content.Context;
import android.graphics.Color;
import android.hardware.input.InputManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Process;
import android.os.Looper;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.RelativeLayout;
import android.widget.TextView;
import android.widget.Toast;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.util.Locale;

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
    private TextView selectedText;
    private Button toggleVisButton;
    private Button undoButton;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private int lastFrameCount;
    private long lastFpsTime;
    private boolean fpsRunning;

    private InputManager inputManager;
    private boolean padConnected;
    private String padName = "";
    private boolean padStateKnown;
    private boolean manualShowOverride;  // long-press gear: paksa overlay tampil

    private final InputManager.InputDeviceListener padListener =
            new InputManager.InputDeviceListener() {
                @Override public void onInputDeviceAdded(int deviceId) {
                    refreshPadState(true);
                }
                @Override public void onInputDeviceRemoved(int deviceId) {
                    refreshPadState(true);
                }
                @Override public void onInputDeviceChanged(int deviceId) {
                    refreshPadState(true);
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

        // Gear, top-right corner, above everything (touch controls included).
        // Tetap bisa ditap walau overlay auto-hide karena gamepad.
        Button gear = new Button(this);
        gear.setText("⚙");
        gear.setTextSize(20);
        gear.setTextColor(Color.WHITE);
        gear.setBackgroundColor(Color.argb(120, 20, 22, 28));
        RelativeLayout.LayoutParams gearLp = new RelativeLayout.LayoutParams(dp(52), dp(52));
        gearLp.addRule(RelativeLayout.ALIGN_PARENT_TOP);
        gearLp.addRule(RelativeLayout.ALIGN_PARENT_RIGHT);
        gearLp.topMargin = dp(6);
        gearLp.rightMargin = dp(6);
        gear.setLayoutParams(gearLp);
        gear.setOnClickListener(v -> showSettings());
        gear.setOnLongClickListener(v -> {
            // Override manual auto-hide: paksa tampil / kembali otomatis.
            manualShowOverride = !manualShowOverride;
            Toast.makeText(this, manualShowOverride
                    ? "Kontrol sentuh ditampilkan (override manual)"
                    : "Kontrol sentuh otomatis lagi", Toast.LENGTH_SHORT).show();
            applyPadVisibility();
            return true;
        });
        mLayout.addView(gear);

        fpsText = new TextView(this);
        fpsText.setTextColor(Color.argb(220, 140, 255, 140));
        fpsText.setTextSize(13);
        fpsText.setBackgroundColor(Color.argb(110, 0, 0, 0));
        fpsText.setPadding(dp(6), dp(2), dp(6), dp(2));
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
        refreshPadState(false);
    }

    private void buildEditBar() {
        // Edit-layout bar (hidden until settings -> Edit posisi tombol).
        editBar = new LinearLayout(this);
        editBar.setOrientation(LinearLayout.VERTICAL);
        editBar.setGravity(Gravity.CENTER);
        editBar.setBackgroundColor(Color.argb(200, 16, 18, 22));
        editBar.setPadding(dp(6), dp(4), dp(6), dp(4));

        LinearLayout row1 = new LinearLayout(this);
        row1.setOrientation(LinearLayout.HORIZONTAL);
        row1.setGravity(Gravity.CENTER);
        row1.addView(editButton("Selesai", v -> setEditMode(false)));
        undoButton = editButton("Undo", v -> {
            overlay.undoEdit();
            updateEditBar();
        });
        row1.addView(undoButton);
        row1.addView(editButton("Preset standar", v -> {
            overlay.applyPreset(TouchOverlayView.PRESET_STANDAR);
            updateEditBar();
        }));
        row1.addView(editButton("Preset ringkas", v -> {
            overlay.applyPreset(TouchOverlayView.PRESET_RINGKAS);
            updateEditBar();
        }));
        row1.addView(editButton("Reset", v -> {
            overlay.resetLayoutAll();
            updateEditBar();
        }));
        editBar.addView(row1);

        LinearLayout row2 = new LinearLayout(this);
        row2.setOrientation(LinearLayout.HORIZONTAL);
        row2.setGravity(Gravity.CENTER);
        selectedText = new TextView(this);
        selectedText.setTextColor(Color.WHITE);
        selectedText.setTextSize(13);
        selectedText.setPadding(dp(8), 0, dp(8), 0);
        row2.addView(selectedText);
        toggleVisButton = editButton("Sembunyikan", v -> {
            overlay.toggleSelectedVisibility();
            updateEditBar();
        });
        row2.addView(toggleVisButton);
        row2.addView(editButton("Ukuran −", v -> {
            overlay.resizeSelected(-10);
            updateEditBar();
        }));
        row2.addView(editButton("Ukuran +", v -> {
            overlay.resizeSelected(10);
            updateEditBar();
        }));
        row2.addView(editButton("Global −", v -> resizeTouch(-10)));
        row2.addView(editButton("Global +", v -> resizeTouch(10)));
        editBar.addView(row2);

        RelativeLayout.LayoutParams editLp = new RelativeLayout.LayoutParams(
                RelativeLayout.LayoutParams.WRAP_CONTENT,
                RelativeLayout.LayoutParams.WRAP_CONTENT);
        editLp.addRule(RelativeLayout.ALIGN_PARENT_TOP);
        editLp.addRule(RelativeLayout.CENTER_HORIZONTAL);
        editLp.topMargin = dp(44);
        editBar.setLayoutParams(editLp);
        editBar.setVisibility(View.GONE);
        mLayout.addView(editBar);
        overlay.setOnSelectionChanged(this::updateEditBar);
        updateEditBar();
    }

    private void updateEditBar() {
        if (selectedText == null) return;
        selectedText.setText(overlay.selectedLabel());
        toggleVisButton.setText(overlay.selectedShown() ? "Sembunyikan" : "Tampilkan");
        toggleVisButton.setEnabled(overlay.hasSelection());
        undoButton.setEnabled(overlay.canUndo());
    }

    private Button editButton(String label, View.OnClickListener onClick) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setTextSize(13);
        b.setOnClickListener(onClick);
        return b;
    }

    private void resizeTouch(int delta) {
        settings.touchScale = Math.max(70, Math.min(160, settings.touchScale + delta));
        settings.save();
        overlay.refreshFromSettings();
        updateEditBar();
    }

    private void setEditMode(boolean edit) {
        overlay.setEditMode(edit);
        editBar.setVisibility(edit ? View.VISIBLE : View.GONE);
        if (edit) updateEditBar();
        applyPadVisibility();
    }

    // ---- Gamepad connect/disconnect + auto-hide overlay ----

    private void refreshPadState(boolean toastOnChange) {
        boolean connected = false;
        String name = "";
        for (int id : InputDevice.getDeviceIds()) {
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
                    ? "Gamepad terhubung: " + padName
                    : "Gamepad terputus", Toast.LENGTH_SHORT).show();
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
        SettingsDialog.show(this, settings, new SettingsDialog.Listener() {
            @Override public void onSettingsChanged() {
                manualShowOverride = false;
                overlay.refreshFromSettings();
                fpsText.setVisibility(settings.fpsOverlay ? View.VISIBLE : View.GONE);
                refreshPadState(false);
            }
            @Override public void onEditLayout() { setEditMode(true); }
            @Override public boolean onEditLayoutSupported() { return true; }
            @Override public void onExitGame() {
                // Back to the launcher.  onDestroy() then exits this
                // ":game" process, so the next Play gets a fresh address
                // space; the launcher process is untouched.
                finish();
            }
            @Override public boolean onExitSupported() { return true; }
        });
    }

    @Override
    public void onBackPressed() {
        if (overlay != null && overlay.isEditMode()) {
            setEditMode(false);
        } else {
            showSettings();
        }
    }

    @Override
    protected void onDestroy() {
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
        refreshPadState(true);
        handler.postDelayed(this::updateFps, 500);
    }

    private void updateFps() {
        if (!fpsRunning) return;
        // Polling ringan gamepad (listener bisa melewatkan Bluetooth).
        refreshPadState(true);
        if (settings.fpsOverlay) {
            try {
                int frames = NativeBridge.nativeFrameCount();
                long now = System.currentTimeMillis();
                double dt = (now - lastFpsTime) / 1000.0;
                if (dt > 0) {
                    double fps = (frames - lastFrameCount) / dt;
                    fpsText.setText(String.format(Locale.US, "%.0f fps  frame %d", fps, frames));
                }
                lastFrameCount = frames;
                lastFpsTime = now;
            } catch (UnsatisfiedLinkError ignored) {
            }
        }
        handler.postDelayed(this::updateFps, 500);
    }

    private int dp(int v) {
        return (int) (v * getResources().getDisplayMetrics().density + 0.5f);
    }
}
