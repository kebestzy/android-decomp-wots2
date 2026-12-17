package com.zuher.wots2;

import android.content.Context;
import android.content.SharedPreferences;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.FileWriter;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Properties;

/**
 * All user settings, persisted in SharedPreferences and mirrored to
 * files/settings.txt, which the native side reads at startup (live changes
 * go through NativeBridge.nativeApplySettings).
 *
 * SD680 defaults: 1.0x resolution (448 lines), 30 fps, widescreen on,
 * modern lighting off.
 */
public final class SettingsStore {
    // Beta 1: tangga halus keputusan user, sama di UI dan DRS.
    // 0.75x/2.5x dibuang; nilai lama terdekat (0.75->1.0, 2.5->2.0),
    // 1.25x user tetap 1.25x karena resMult tersimpan dibaca apa adanya.
    public static final float[] RES_MULTS = {1.0f, 1.10f, 1.15f, 1.25f, 1.5f, 1.75f, 2.0f};
    // Pre-0.5 list: a stored resIndex from an older build indexes THIS.
    private static final float[] OLD_RES_MULTS = {0.75f, 1.0f, 1.25f, 1.5f, 1.75f, 2.0f, 2.5f};
    public static final String[] RES_LABELS = {
            "1.0x", "1.10x", "1.15x", "1.25x", "1.5x", "1.75x", "2.0x",
    };

    public static final int CAMERA_STICK = 0;
    public static final int CAMERA_SWIPE = 1;
    public static final int LEFT_STICK = 0;
    public static final int LEFT_DPAD = 1;

    private final Context ctx;
    private final SharedPreferences prefs;

    public int resIndex;
    public int fps;              // 30 or 60
    public boolean widescreen;
    public boolean lighting;
    public int volume;           // 0..100
    public int opacity;          // touch buttons, 10..100
    public boolean stickyStick;
    public int cameraMode;
    public int leftMode;
    public boolean extraButtons; // L2/R2/Select/L3/R3
    public boolean vibration;
    public boolean fpsOverlay;
    public int touchScale;       // percent, 70..160
    public boolean drs;          // dynamic resolution (opt-in; Beta 1: reaksi cepat)
    public boolean drsIndicator; // chip saat DRS berubah (Beta 1, default nyala)
    public boolean mipmap;       // mipmaps for 3D textures (0.5)
    public boolean debugNoCull;  // fase 1 A/B: WOTS2_NO_CULL (berlaku start berikut)
    public int debugMapTile;     // fase 1 A/B: 0=default 32, 16/32/64
    public boolean debugNoBlendOff; // Beta 2 A/B: matikan lever blend-off opaque
    public boolean debugNoTexBudget; // Beta 3 A/B: matikan budget ekspansi tekstur
    public boolean debugNoPresentQuad; // Beta 4 A/B: present blit lama
    public boolean touchHaptic;  // getar ringan saat tombol touch ditekan
    public int stickDeadzone;    // persen 0..40
    public boolean hideTouchOnPad; // sembunyikan overlay saat gamepad terhubung
    public int rumblePad;        // 0=mati 1=gamepad 2=HP (Beta 1)
    public int language;         // Beta 7: 0=Indonesia 1=English
    public boolean touchEnabled; // Beta 7 submenu Tombol Layar
    public boolean gearVisible;  // Beta 7: gear bisa disembunyikan (Back = pengaturan)
    public boolean pauseOnSettings; // 1.0: jeda game saat pengaturan/editor terbuka (default)

    public SettingsStore(Context context) {
        ctx = context.getApplicationContext();
        prefs = ctx.getSharedPreferences("settings", Context.MODE_PRIVATE);
        // 0.5 inserted 1.1x, shifting indices >= 2: a stored index with no
        // resMult beside it is a pre-0.5 index and must be read through the
        // old list, or 1.25x would silently become 1.1x on upgrade.
        if (prefs.contains("resMult")) {
            resIndex = indexOfMult(prefs.getFloat("resMult", 1.0f));
        } else if (prefs.contains("resIndex")) {
            int old = clamp(prefs.getInt("resIndex", 1), 0, OLD_RES_MULTS.length - 1);
            resIndex = indexOfMult(OLD_RES_MULTS[old]);
        } else {
            resIndex = 0;
        }
        fps = prefs.getInt("fps", 30) >= 60 ? 60 : 30;
        widescreen = prefs.getBoolean("widescreen", true);
        lighting = prefs.getBoolean("lighting", false);
        volume = clamp(prefs.getInt("volume", 50), 0, 100);
        opacity = clamp(prefs.getInt("opacity", 55), 10, 100);
        stickyStick = prefs.getBoolean("stickyStick", true);
        cameraMode = prefs.getInt("cameraMode", CAMERA_STICK);
        leftMode = prefs.getInt("leftMode", LEFT_STICK);
        extraButtons = prefs.getBoolean("extraButtons", true);
        vibration = prefs.getBoolean("vibration", true);
        fpsOverlay = prefs.getBoolean("fpsOverlay", false);
        touchScale = clamp(prefs.getInt("touchScale", 115), 70, 160);
        drs = prefs.getBoolean("drs", false);
        drsIndicator = prefs.getBoolean("drsIndicator", true);
        mipmap = prefs.getBoolean("mipmap", true);
        debugNoCull = prefs.getBoolean("debugNoCull", false);
        debugMapTile = prefs.getInt("debugMapTile", 0);
        debugNoBlendOff = prefs.getBoolean("debugNoBlendOff", false);
        debugNoTexBudget = prefs.getBoolean("debugNoTexBudget", false);
        debugNoPresentQuad = prefs.getBoolean("debugNoPresentQuad", false);
        touchHaptic = prefs.getBoolean("touchHaptic", true);
        stickDeadzone = clamp(prefs.getInt("stickDeadzone", 14), 0, 40);
        hideTouchOnPad = prefs.getBoolean("hideTouchOnPad", true);
        rumblePad = clamp(prefs.getInt("rumblePad", 1), 0, 2);
        language = clamp(prefs.getInt("language", 0), 0, 1);
        touchEnabled = prefs.getBoolean("touchEnabled", true);
        gearVisible = prefs.getBoolean("gearVisible", true);
        pauseOnSettings = prefs.getBoolean("pauseOnSettings", true);
        loadPropertiesFile();
    }

    // SharedPreferences instances are cached per process and never re-read
    // the file, so with the game in a ":game" process the launcher would
    // keep showing (and re-saving) stale values after a gear-menu change.
    // A plain properties file is the cross-process source of truth: written
    // synchronously on every save(), read fresh on every construction.
    private File propertiesFile() {
        return new File(ctx.getFilesDir(), "settings_all.properties");
    }

    private void loadPropertiesFile() {
        File f = propertiesFile();
        if (!f.isFile()) return;
        Properties p = new Properties();
        try (InputStream in = new FileInputStream(f)) {
            p.load(in);
        } catch (IOException e) {
            return;
        }
        if (p.getProperty("resMult") != null) {
            try {
                resIndex = indexOfMult(Float.parseFloat(p.getProperty("resMult")));
            } catch (NumberFormatException ignored) {
            }
        } else if (p.getProperty("resIndex") != null) {
            int old = clamp(intProp(p, "resIndex", 1), 0, OLD_RES_MULTS.length - 1);
            resIndex = indexOfMult(OLD_RES_MULTS[old]);
        }
        fps = intProp(p, "fps", fps) >= 60 ? 60 : 30;
        widescreen = boolProp(p, "widescreen", widescreen);
        lighting = boolProp(p, "lighting", lighting);
        volume = clamp(intProp(p, "volume", volume), 0, 100);
        opacity = clamp(intProp(p, "opacity", opacity), 10, 100);
        stickyStick = boolProp(p, "stickyStick", stickyStick);
        cameraMode = intProp(p, "cameraMode", cameraMode);
        leftMode = intProp(p, "leftMode", leftMode);
        extraButtons = boolProp(p, "extraButtons", extraButtons);
        vibration = boolProp(p, "vibration", vibration);
        fpsOverlay = boolProp(p, "fpsOverlay", fpsOverlay);
        touchScale = clamp(intProp(p, "touchScale", touchScale), 70, 160);
        drs = boolProp(p, "drs", drs);
        drsIndicator = boolProp(p, "drsIndicator", drsIndicator);
        mipmap = boolProp(p, "mipmap", mipmap);
        debugNoCull = boolProp(p, "debugNoCull", debugNoCull);
        debugMapTile = intProp(p, "debugMapTile", debugMapTile);
        debugNoBlendOff = boolProp(p, "debugNoBlendOff", debugNoBlendOff);
        debugNoTexBudget = boolProp(p, "debugNoTexBudget", debugNoTexBudget);
        debugNoPresentQuad = boolProp(p, "debugNoPresentQuad", debugNoPresentQuad);
        touchHaptic = boolProp(p, "touchHaptic", touchHaptic);
        stickDeadzone = clamp(intProp(p, "stickDeadzone", stickDeadzone), 0, 40);
        hideTouchOnPad = boolProp(p, "hideTouchOnPad", hideTouchOnPad);
        rumblePad = clamp(intProp(p, "rumblePad", rumblePad), 0, 2);
        language = clamp(intProp(p, "language", language), 0, 1);
        touchEnabled = boolProp(p, "touchEnabled", touchEnabled);
        gearVisible = boolProp(p, "gearVisible", gearVisible);
        pauseOnSettings = boolProp(p, "pauseOnSettings", pauseOnSettings);
    }

    private void writePropertiesFile() {
        Properties p = new Properties();
        p.setProperty("resIndex", Integer.toString(resIndex));
        p.setProperty("resMult", Float.toString(resMult()));
        p.setProperty("fps", Integer.toString(fps));
        p.setProperty("widescreen", Boolean.toString(widescreen));
        p.setProperty("lighting", Boolean.toString(lighting));
        p.setProperty("volume", Integer.toString(volume));
        p.setProperty("opacity", Integer.toString(opacity));
        p.setProperty("stickyStick", Boolean.toString(stickyStick));
        p.setProperty("cameraMode", Integer.toString(cameraMode));
        p.setProperty("leftMode", Integer.toString(leftMode));
        p.setProperty("extraButtons", Boolean.toString(extraButtons));
        p.setProperty("vibration", Boolean.toString(vibration));
        p.setProperty("fpsOverlay", Boolean.toString(fpsOverlay));
        p.setProperty("touchScale", Integer.toString(touchScale));
        p.setProperty("drs", Boolean.toString(drs));
        p.setProperty("drsIndicator", Boolean.toString(drsIndicator));
        p.setProperty("mipmap", Boolean.toString(mipmap));
        p.setProperty("debugNoCull", Boolean.toString(debugNoCull));
        p.setProperty("debugMapTile", Integer.toString(debugMapTile));
        p.setProperty("debugNoBlendOff", Boolean.toString(debugNoBlendOff));
        p.setProperty("debugNoTexBudget", Boolean.toString(debugNoTexBudget));
        p.setProperty("debugNoPresentQuad", Boolean.toString(debugNoPresentQuad));
        p.setProperty("touchHaptic", Boolean.toString(touchHaptic));
        p.setProperty("stickDeadzone", Integer.toString(stickDeadzone));
        p.setProperty("hideTouchOnPad", Boolean.toString(hideTouchOnPad));
        p.setProperty("rumblePad", Integer.toString(rumblePad));
        p.setProperty("language", Integer.toString(language));
        p.setProperty("touchEnabled", Boolean.toString(touchEnabled));
        p.setProperty("gearVisible", Boolean.toString(gearVisible));
        p.setProperty("pauseOnSettings", Boolean.toString(pauseOnSettings));
        try (OutputStream out = new FileOutputStream(propertiesFile())) {
            p.store(out, "WOTS2 settings (cross-process)");
        } catch (IOException ignored) {
            // SharedPreferences + settings.txt still carry the values.
        }
    }

    private static int intProp(Properties p, String key, int def) {
        try {
            return Integer.parseInt(p.getProperty(key, Integer.toString(def)));
        } catch (NumberFormatException e) {
            return def;
        }
    }

    private static boolean boolProp(Properties p, String key, boolean def) {
        String v = p.getProperty(key);
        return v == null ? def : Boolean.parseBoolean(v);
    }

    public float resMult() {
        return RES_MULTS[resIndex];
    }

    private static int indexOfMult(float mult) {
        int best = 0;
        for (int i = 0; i < RES_MULTS.length; i++)
            if (Math.abs(RES_MULTS[i] - mult) < Math.abs(RES_MULTS[best] - mult))
                best = i;
        return best;
    }

    public void save() {
        // commit(), not apply(): the game runs in a separate ":game"
        // process, and SharedPreferences are not multi-process safe — the
        // values must be on disk before the other process reads them.
        prefs.edit()
                .putInt("resIndex", resIndex)
                .putFloat("resMult", resMult())
                .putInt("fps", fps)
                .putBoolean("widescreen", widescreen)
                .putBoolean("lighting", lighting)
                .putInt("volume", volume)
                .putInt("opacity", opacity)
                .putBoolean("stickyStick", stickyStick)
                .putInt("cameraMode", cameraMode)
                .putInt("leftMode", leftMode)
                .putBoolean("extraButtons", extraButtons)
                .putBoolean("vibration", vibration)
                .putBoolean("fpsOverlay", fpsOverlay)
                .putInt("touchScale", touchScale)
                .putBoolean("drs", drs)
                .putBoolean("drsIndicator", drsIndicator)
                .putBoolean("mipmap", mipmap)
                .putBoolean("debugNoCull", debugNoCull)
                .putInt("debugMapTile", debugMapTile)
                .putBoolean("debugNoBlendOff", debugNoBlendOff)
                .putBoolean("debugNoTexBudget", debugNoTexBudget)
                .putBoolean("debugNoPresentQuad", debugNoPresentQuad)
                .putBoolean("touchHaptic", touchHaptic)
                .putInt("stickDeadzone", stickDeadzone)
                .putBoolean("hideTouchOnPad", hideTouchOnPad)
                .putInt("rumblePad", rumblePad)
                .putInt("language", language)
                .putBoolean("touchEnabled", touchEnabled)
                .putBoolean("gearVisible", gearVisible)
                .putBoolean("pauseOnSettings", pauseOnSettings)
                .commit();
        writePropertiesFile();
        writeNativeFile();
    }

    /** Mirror for the native side (read at SDL_main start). */
    public void writeNativeFile() {
        File f = new File(ctx.getFilesDir(), "settings.txt");
        try (FileWriter w = new FileWriter(f)) {
            w.write("res_mult=" + resMult() + "\n");
            w.write("fps=" + fps + "\n");
            w.write("widescreen=" + (widescreen ? 1 : 0) + "\n");
            w.write("lighting=" + (lighting ? 1 : 0) + "\n");
            w.write("volume=" + volume + "\n");
            w.write("vibration=" + (vibration ? 1 : 0) + "\n");
            w.write("drs=" + (drs ? 1 : 0) + "\n");
            w.write("drs_indicator=" + (drsIndicator ? 1 : 0) + "\n");
            w.write("mipmap=" + (mipmap ? 1 : 0) + "\n");
            w.write("debug_no_cull=" + (debugNoCull ? 1 : 0) + "\n");
            w.write("debug_map_tile=" + debugMapTile + "\n");
            w.write("debug_no_blendoff=" + (debugNoBlendOff ? 1 : 0) + "\n");
            w.write("debug_no_texbudget=" + (debugNoTexBudget ? 1 : 0) + "\n");
            w.write("debug_no_presentquad=" + (debugNoPresentQuad ? 1 : 0) + "\n");
            w.write("rumble_pad=" + rumblePad + "\n");
        } catch (IOException ignored) {
            // Native side falls back to SD680 defaults.
        }
    }

    /** Push to the running game (applied on the game thread). */
    public void applyLive() {
        try {
            NativeBridge.nativeApplySettings(resMult(), fps, widescreen, lighting, volume, vibration, drs, mipmap, drsIndicator, debugNoCull, debugMapTile, rumblePad);
        } catch (UnsatisfiedLinkError ignored) {
            // Library not loaded yet (launcher); settings.txt covers startup.
        }
    }

    // Touch layout positions (percent of screen), per control id.
    public float layoutX(String id, float def) {
        return prefs.getFloat("layout_" + id + "_x", def);
    }

    public float layoutY(String id, float def) {
        return prefs.getFloat("layout_" + id + "_y", def);
    }

    public void saveLayout(String id, float x, float y) {
        prefs.edit().putFloat("layout_" + id + "_x", x).putFloat("layout_" + id + "_y", y).commit();
    }

    public void resetLayout() {
        SharedPreferences.Editor e = prefs.edit();
        for (String k : prefs.getAll().keySet()) {
            if (k.startsWith("layout_")) e.remove(k);
        }
        e.commit();
    }

    private static int clamp(int v, int lo, int hi) {
        return Math.max(lo, Math.min(hi, v));
    }
}
