package com.zuher.wots2;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.DashPathEffect;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.util.SparseArray;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * Touch controls ala AetherSX2 di atas layout DualShock:
 * stick kiri DAN D-Pad bisa tampil bersamaan, stick kanan DAN swipe kamera
 * bersamaan — visibilitas per kontrol yang menentukan (mode lama
 * leftMode/cameraMode/extraButtons hanya default awal; mengubahnya di
 * dialog pengaturan tetap menerapkan ke visibilitas).  Ada tombol combo
 * L1+R1 (default sembunyi), rollover/slide antar tombol, haptic ringan,
 * deadzone dari settings, dan editor: drag clamp+snap, simpan saat jari
 * lepas, undo satu langkah, ukuran per tombol (cubit atau tombol +/- di
 * edit bar), sembunyi/tampil per tombol, preset standar/ringkas.
 *
 * Visibilitas & ukuran per tombol disimpan langsung dari view ini ke
 * SharedPreferences "settings" dengan key sendiri (touchvis_<id>,
 * touchscale_<id>); posisi tetap lewat SettingsStore.layoutX/Y/saveLayout.
 *
 * State dikirim ke native (hal::pad port 0) tiap perubahan:
 * NativeBridge.nativeSetTouch(mask,lx,ly,rx,ry), bit tombol sesuai
 * include/hal/pad.h, stick byte DualShock (0x80 tengah).
 *
 * Catatan beta: game TIDAK di-pause selama editor (tidak ada API pause
 * yang aman) — edit saat di menu/area aman.
 */
public final class TouchOverlayView extends View {
    // Button bits (hal::pad::Button)
    static final int B_SELECT = 0x0001, B_L3 = 0x0002, B_R3 = 0x0004, B_START = 0x0008;
    static final int B_UP = 0x0010, B_RIGHT = 0x0020, B_DOWN = 0x0040, B_LEFT = 0x0080;
    static final int B_L2 = 0x0100, B_R2 = 0x0200, B_L1 = 0x0400, B_R1 = 0x0800;
    static final int B_TRIANGLE = 0x1000, B_CIRCLE = 0x2000, B_CROSS = 0x4000, B_SQUARE = 0x8000;

    public static final int PRESET_STANDAR = 0;
    public static final int PRESET_RINGKAS = 1;

    private static final int TYPE_BUTTON = 0;
    private static final int TYPE_STICK_L = 1;
    private static final int TYPE_STICK_R = 2;
    private static final int TYPE_DPAD = 3;
    private static final int TYPE_SWIPE = 4;
    private static final int TYPE_GEAR = 5;  // Beta 7: gear matching PS2, bisa digeser/disembunyikan  // ghost di editor; di play = area swipe

    private static final int KIND_BUTTON = 0;  // bisa rollover/slide
    private static final int KIND_FIXED = 1;   // stick/dpad terikat jari
    private static final int KIND_SWIPE = 2;

    private static final class Control {
        String id;
        String label;
        int type;
        int bit;
        float defX, defY;     // percent
        float radiusDp;
        boolean extra;
        float x, y;           // current centre, px
        boolean pressed;
        boolean shown;        // visibilitas per kontrol (persisten)
        int scalePct = 100;   // ukuran per tombol, persen (persisten)
    }

    private static final class Pointer {
        Control control;      // null = swipe, atau tombol yang sedang dilepas saat slide
        int kind;
        float originX, originY;  // stick origin (sticky) / swipe start
        float curX, curY;
    }

    /** Snapshot layout untuk undo satu langkah: id -> {xPct, yPct, shown, scalePct}. */
    private static final class Snapshot {
        final Map<String, float[]> pos = new HashMap<>();
        final Map<String, Boolean> shown = new HashMap<>();
        final Map<String, Integer> scale = new HashMap<>();
    }

    private final SettingsStore settings;
    private final SharedPreferences prefs;
    private final List<Control> controls = new ArrayList<>();
    private final SparseArray<Pointer> pointers = new SparseArray<>();
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint stroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint icon = new Paint(Paint.ANTI_ALIAS_FLAG);
    // Objek gambar dipakai ulang (tanpa alokasi per frame / bitmap).
    private final Path shapePath = new Path();
    private final RectF shapeRect = new RectF();
    private final Paint.FontMetrics fmReuse = new Paint.FontMetrics();
    // Scratch stickVector: pemanggil (drawStick/sendState) langsung
    // mengonsumsi nilainya sebelum panggilan berikutnya.
    private final float[] stickScratch = new float[2];
    // Density tidak berubah selama activity hidup (perubahan density
    // membuat activity dibuat ulang; configChanges tidak mencakupnya).
    private final float density;
    private DashPathEffect ghostDash;
    private boolean editMode;
    private boolean autoHidden;   // gamepad terhubung + hideTouchOnPad (dari GameActivity)
    private Runnable selectionListener;
    private Runnable gearCallback;
    private int previewOpacity = -1;

    // Editor state
    private Control selected;
    private int editPointerId = -1;
    private float dragOffX, dragOffY, dragStartX, dragStartY;
    private boolean dragMoved;
    private final SparseArray<float[]> editPointers = new SparseArray<>();
    private boolean pinching;
    private float pinchStartDist;
    private int pinchStartScale;
    private Snapshot pendingUndo;  // diambil saat gestur mulai, jadi undo bila ada perubahan
    private Snapshot undoSnapshot;

    // Mode lama terakhir terlihat: perubahan di dialog pengaturan diterapkan
    // ke visibilitas; tanpa perubahan, visibilitas per tombol yang menang.
    private int lastLeftMode, lastCameraMode;
    private boolean lastExtraButtons;

    public TouchOverlayView(Context context, SettingsStore settings) {
        super(context);
        this.density = context.getResources().getDisplayMetrics().density;
        this.settings = settings;
        this.prefs = context.getApplicationContext()
                .getSharedPreferences("settings", Context.MODE_PRIVATE);
        setWillNotDraw(false);
        stroke.setStyle(Paint.Style.STROKE);
        stroke.setStrokeWidth(dp(2));
        stroke.setStrokeJoin(Paint.Join.ROUND);
        stroke.setStrokeCap(Paint.Cap.ROUND);
        text.setTextAlign(Paint.Align.CENTER);
        text.setFakeBoldText(true);
        icon.setStyle(Paint.Style.STROKE);
        icon.setStrokeJoin(Paint.Join.ROUND);
        icon.setStrokeCap(Paint.Cap.ROUND);
        ghostDash = new DashPathEffect(new float[]{dp(5), dp(4)}, 0);
        lastLeftMode = settings.leftMode;
        lastCameraMode = settings.cameraMode;
        lastExtraButtons = settings.extraButtons;
        buildControls();
    }

    private void add(String id, String label, int type, int bit,
                     float x, float y, float radiusDp, boolean extra) {
        Control c = new Control();
        c.id = id; c.label = label; c.type = type; c.bit = bit;
        c.defX = x; c.defY = y; c.radiusDp = radiusDp; c.extra = extra;
        c.shown = prefs.getBoolean("touchvis_" + id, defaultShown(c));
        c.scalePct = clampInt(prefs.getInt("touchscale_" + id, 100), 60, 180);
        controls.add(c);
    }

    /** Default awal dari mode lama, sebelum user mengatur per tombol. */
    private boolean defaultShown(Control c) {
        if (c.type == TYPE_GEAR) return settings.gearVisible;
        switch (c.type) {
            case TYPE_STICK_L: return settings.leftMode != SettingsStore.LEFT_DPAD;
            case TYPE_DPAD: return settings.leftMode == SettingsStore.LEFT_DPAD;
            case TYPE_STICK_R: return settings.cameraMode != SettingsStore.CAMERA_SWIPE;
            case TYPE_SWIPE: return settings.cameraMode == SettingsStore.CAMERA_SWIPE;
            default:
                if ("combo_l1r1".equals(c.id)) return false;
                return !c.extra || settings.extraButtons;
        }
    }

    private void buildControls() {
        String selectedId = selected != null ? selected.id : null;
        controls.clear();
        // Shoulders (gear button sits in the very top-right corner, above R2).
        add("l2", "L2", TYPE_BUTTON, B_L2, 0.055f, 0.10f, 26, true);
        add("l1", "L1", TYPE_BUTTON, B_L1, 0.055f, 0.22f, 30, false);
        add("r2", "R2", TYPE_BUTTON, B_R2, 0.945f, 0.17f, 26, true);
        add("r1", "R1", TYPE_BUTTON, B_R1, 0.945f, 0.29f, 30, false);
        // Start / Select top-centre.
        add("select", "SELECT", TYPE_BUTTON, B_SELECT, 0.435f, 0.09f, 24, true);
        add("start", "START", TYPE_BUTTON, B_START, 0.565f, 0.09f, 24, false);
        // Combo L1+R1, default sembunyi; tampilkan lewat editor.
        add("combo_l1r1", "L1+R1", TYPE_BUTTON, B_L1 | B_R1, 0.50f, 0.22f, 30, false);
        // Face diamond, DualShock positions: △ top, ○ right, ✕ bottom, □ left.
        add("triangle", "△", TYPE_BUTTON, B_TRIANGLE, 0.885f, 0.545f, 31, false);
        add("circle", "○", TYPE_BUTTON, B_CIRCLE, 0.945f, 0.68f, 31, false);
        add("cross", "✕", TYPE_BUTTON, B_CROSS, 0.885f, 0.815f, 31, false);
        add("square", "□", TYPE_BUTTON, B_SQUARE, 0.825f, 0.68f, 31, false);
        // Kiri: D-Pad kiri-atas + stick kiri kiri-bawah, keduanya bisa tampil.
        // User mode D-Pad lama (tanpa layout tersimpan) tetap di posisi lama
        // kiri-bawah; preset standar memakai posisi kanonis kiri-atas.
        boolean dpadMode = settings.leftMode == SettingsStore.LEFT_DPAD;
        add("dpad", "+", TYPE_DPAD, 0,
                dpadMode ? 0.13f : 0.115f, dpadMode ? 0.70f : 0.40f, 52, false);
        add("lstick", "", TYPE_STICK_L, 0, 0.13f, 0.72f, 64, false);
        // Kanan: stick kanan + swipe (ghost SWIPE hanya terlihat di editor).
        add("rstick", "", TYPE_STICK_R, 0, 0.705f, 0.79f, 58, false);
        add("swipe", "SWIPE", TYPE_SWIPE, 0, 0.60f, 0.42f, 30, false);
        add("gear", "⚙", TYPE_GEAR, 0, 0.972f, 0.055f, 19, false);
        add("l3", "L3", TYPE_BUTTON, B_L3, 0.255f, 0.90f, 22, true);
        add("r3", "R3", TYPE_BUTTON, B_R3, 0.60f, 0.90f, 22, true);
        selected = selectedId != null ? byId(selectedId) : null;
        layoutControls();
    }

    private Control byId(String id) {
        for (Control c : controls) if (c.id.equals(id)) return c;
        return null;
    }

    public void refreshFromSettings() {
        // Mode lama berubah di dialog -> terapkan ke visibilitas terkait.
        SharedPreferences.Editor e = null;
        if (settings.leftMode != lastLeftMode) {
            e = putVis(e, "lstick", settings.leftMode != SettingsStore.LEFT_DPAD);
            e = putVis(e, "dpad", settings.leftMode == SettingsStore.LEFT_DPAD);
            lastLeftMode = settings.leftMode;
        }
        if (settings.cameraMode != lastCameraMode) {
            e = putVis(e, "rstick", settings.cameraMode != SettingsStore.CAMERA_SWIPE);
            e = putVis(e, "swipe", settings.cameraMode == SettingsStore.CAMERA_SWIPE);
            lastCameraMode = settings.cameraMode;
        }
        if (settings.extraButtons != lastExtraButtons) {
            for (String id : new String[]{"l2", "r2", "select", "l3", "r3"})
                e = putVis(e, id, settings.extraButtons);
            lastExtraButtons = settings.extraButtons;
        }
        e = putVis(e, "gear", settings.gearVisible);
        if (e != null) e.commit();
        buildControls();
        pointers.clear();
        sendState();
        invalidate();
    }

    private SharedPreferences.Editor putVis(SharedPreferences.Editor e, String id, boolean shown) {
        if (e == null) e = prefs.edit();
        return e.putBoolean("touchvis_" + id, shown);
    }

    public void setEditMode(boolean edit) {
        editMode = edit;
        pointers.clear();
        editPointers.clear();
        editPointerId = -1;
        pinching = false;
        sendState();
        invalidate();
    }

    public boolean isEditMode() {
        return editMode;
    }

    /** Auto-hide saat gamepad terhubung; editor tetap menampilkan overlay. */
    public void setAutoHidden(boolean hidden) {
        if (autoHidden == hidden) return;
        autoHidden = hidden;
        if (hidden) resetState();
        invalidate();
    }

    public boolean isAutoHidden() {
        return autoHidden;
    }

    private boolean overlayHidden() {
        return autoHidden && !editMode;
    }

    public void setGearCallback(Runnable cb) { gearCallback = cb; }
    /** Preview transparansi langsung dari slider submenu. */
    public void setOpacityPreview(int opacity) {
        previewOpacity = opacity;
        invalidate();
    }
    public void setOnSelectionChanged(Runnable listener) {
        selectionListener = listener;
    }

    private void notifySelection() {
        if (selectionListener != null) selectionListener.run();
    }

    // ---- API edit bar (GameActivity) ----

    public String selectedLabel() {
        if (selected == null)
            return Lang.t(settings, "Tidak ada tombol dipilih", "No button selected");
        String name = selected.label.isEmpty()
                ? (selected.type == TYPE_STICK_L
                        ? Lang.t(settings, "Stick kiri", "Left stick")
                        : Lang.t(settings, "Stick kanan", "Right stick"))
                : selected.label;
        return Lang.t(settings, "Dipilih: ", "Selected: ") + name
                + (selected.shown ? "" : Lang.t(settings, " (sembunyi)", " (hidden)"))
                + " • " + selected.scalePct + "%";
    }

    public boolean hasSelection() {
        return selected != null;
    }

    public boolean selectedShown() {
        return selected != null && selected.shown;
    }

    public void toggleSelectedVisibility() {
        if (selected == null) return;
        undoSnapshot = snapshot();
        selected.shown = !selected.shown;
        prefs.edit().putBoolean("touchvis_" + selected.id, selected.shown).commit();
        if (selected.type == TYPE_GEAR) {
            settings.gearVisible = selected.shown;
            settings.save();
        }
        pointers.clear();
        sendState();
        notifySelection();
        invalidate();
    }

    public void resizeSelected(int deltaPct) {
        if (selected == null) return;
        int next = clampInt(selected.scalePct + deltaPct, 60, 180);
        if (next == selected.scalePct) return;
        undoSnapshot = snapshot();
        selected.scalePct = next;
        prefs.edit().putInt("touchscale_" + selected.id, next).commit();
        notifySelection();
        invalidate();
    }

    /** Ukuran global semua tombol (settings.touchScale, persen). */
    public void resizeGlobal(int deltaPct) {
        int next = clampInt(settings.touchScale + deltaPct, 70, 160);
        if (next == settings.touchScale) return;
        settings.touchScale = next;
        settings.save();
        notifySelection();
        invalidate();
    }

    public boolean canUndo() {
        return undoSnapshot != null;
    }

    public void undoEdit() {
        if (undoSnapshot == null) return;
        applySnapshot(undoSnapshot);
        undoSnapshot = null;
        notifySelection();
        invalidate();
    }

    /**
     * Preset standar = tata letak screenshot gameplay user persis:
     * L2 tepat di bawah indikator FPS, L1 di bawahnya, SELECT/START
     * tengah atas, R2/R1 kanan atas, stick besar, L3/R3, face kanan;
     * D-pad/L1+R1/SWIPE sembunyi.  Ringkas = seperlunya saja.
     */
    public void applyPreset(int preset) {
        undoSnapshot = snapshot();
        if (preset == PRESET_STANDAR) {
            settings.touchScale = 115;  // proporsi screenshot user
            settings.save();
        }
        SharedPreferences.Editor e = prefs.edit();
        for (Control c : controls) {
            float px = "dpad".equals(c.id) ? 0.115f : c.defX;
            float py = "dpad".equals(c.id) ? 0.40f : c.defY;
            c.x = px * getWidth();
            c.y = py * getHeight();
            settings.saveLayout(c.id, px, py);
            c.scalePct = 100;
            e.putInt("touchscale_" + c.id, 100);
            c.shown = presetShown(preset, c);
            e.putBoolean("touchvis_" + c.id, c.shown);
        }
        e.commit();
        pointers.clear();
        sendState();
        notifySelection();
        invalidate();
    }

    private boolean presetShown(int preset, Control c) {
        if (c.type == TYPE_GEAR) return settings.gearVisible;
        if (preset == PRESET_RINGKAS) {
            switch (c.id) {
                case "lstick": case "swipe": case "l1": case "r1": case "start":
                case "triangle": case "circle": case "cross": case "square":
                    return true;
                default:
                    return false;
            }
        }
        // Standar (screenshot user): stick kiri/kanan besar, extra tampil;
        // D-pad, combo L1+R1, dan SWIPE sembunyi (garis putus di editor).
        return !"combo_l1r1".equals(c.id) && c.type != TYPE_SWIPE
                && c.type != TYPE_DPAD;
    }

    /** Reset = preset Standar persis (posisi, visibilitas, ukuran). */
    public void resetLayoutAll() {
        applyPreset(PRESET_STANDAR);
    }

    private Snapshot snapshot() {
        Snapshot s = new Snapshot();
        int w = Math.max(1, getWidth()), h = Math.max(1, getHeight());
        for (Control c : controls) {
            s.pos.put(c.id, new float[]{c.x / w, c.y / h});
            s.shown.put(c.id, c.shown);
            s.scale.put(c.id, c.scalePct);
        }
        return s;
    }

    private void applySnapshot(Snapshot s) {
        SharedPreferences.Editor e = prefs.edit();
        for (Control c : controls) {
            float[] p = s.pos.get(c.id);
            if (p != null) {
                c.x = p[0] * getWidth();
                c.y = p[1] * getHeight();
                settings.saveLayout(c.id, p[0], p[1]);
            }
            Boolean shown = s.shown.get(c.id);
            if (shown != null) {
                c.shown = shown;
                e.putBoolean("touchvis_" + c.id, shown);
            }
            Integer scale = s.scale.get(c.id);
            if (scale != null) {
                c.scalePct = scale;
                e.putInt("touchscale_" + c.id, scale);
            }
        }
        e.commit();
        pointers.clear();
        sendState();
    }

    // ---- Layout & gambar ----

    private float dp(float v) {
        return v * density;
    }

    private void layoutControls() {
        int w = getWidth(), h = getHeight();
        if (w == 0 || h == 0) return;
        for (int i = 0; i < controls.size(); i++) {
            Control c = controls.get(i);
            c.x = settings.layoutX(c.id, c.defX) * w;
            c.y = settings.layoutY(c.id, c.defY) * h;
        }
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        layoutControls();
    }

    private float radiusPx(Control c) {
        return dp(c.radiusDp) * settings.touchScale / 100f * c.scalePct / 100f;
    }

    // ---- Gaya visual (AetherSX2/PPSSPP): canvas vector ringan, tanpa bitmap.
    // Semua alpha diturunkan dari settings.opacity supaya konsisten; pressed
    // selalu lebih terang + outline lebih tegas.  Bentuk visual tetap di
    // dalam radius/hit-area lama (pill bahu melebar sampai batas hit 1.25r),
    // jadi layout tersimpan & area sentuh tidak berubah.

    // Warna khas PlayStation untuk ikon aksi.
    private static final int COL_TRIANGLE = Color.rgb(62, 207, 110);   // hijau
    private static final int COL_CIRCLE = Color.rgb(255, 90, 90);      // merah
    private static final int COL_CROSS = Color.rgb(91, 141, 239);      // biru
    private static final int COL_SQUARE = Color.rgb(255, 126, 182);    // pink/magenta

    private static int withAlpha(int rgb, int alpha) {
        return Color.argb(Math.max(0, Math.min(255, alpha)),
                Color.red(rgb), Color.green(rgb), Color.blue(rgb));
    }

    private int faceColor(String id) {
        switch (id) {
            case "triangle": return COL_TRIANGLE;
            case "circle": return COL_CIRCLE;
            case "cross": return COL_CROSS;
            case "square": return COL_SQUARE;
            default: return 0;
        }
    }

    private boolean isShoulder(String id) {
        return "l1".equals(id) || "l2".equals(id)
                || "r1".equals(id) || "r2".equals(id);
    }

    private boolean isSmallPill(String id) {
        return "start".equals(id) || "select".equals(id) || "combo_l1r1".equals(id);
    }

    /** Setengah lebar/tinggi pill; lebar dibatasi hit-area lama (1.25r). */
    private float pillHalfW(Control c, float r) {
        return r * (isSmallPill(c.id) ? 1.30f : 1.25f);
    }

    private float pillHalfH(Control c, float r) {
        return r * ("start".equals(c.id) || "select".equals(c.id) ? 0.52f : 0.62f);
    }

    /** Pusat pill digeser seperlunya agar tak terpotong tepi layar. */
    private float pillCentreX(float cx, float halfW) {
        float m = dp(2);
        return Math.max(m + halfW, Math.min(getWidth() - m - halfW, cx));
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        int alpha = (int) (255 * (previewOpacity >= 0 ? previewOpacity
                : settings.opacity) / 100f);
        boolean controlsHidden = overlayHidden() || !settings.touchEnabled;
        for (int ci = 0; ci < controls.size(); ci++) {
            Control c = controls.get(ci);
            boolean ghost = editMode && !c.shown;
            if (!c.shown && !editMode) continue;
            if (controlsHidden && !editMode && c.type != TYPE_GEAR) continue;
            if (c.type == TYPE_SWIPE && !editMode) continue;  // swipe tak digambar saat main
            float r = radiusPx(c);
            float cx = c.x, cy = c.y;
            // Sticky stick: draw at the finger origin while held.
            Pointer holder = holderOf(c);
            if (holder != null && (c.type == TYPE_STICK_L || c.type == TYPE_STICK_R)) {
                cx = holder.originX;
                cy = holder.originY;
            }
            boolean active = c.pressed || holder != null;
            if (c.type == TYPE_STICK_L || c.type == TYPE_STICK_R) {
                drawStick(canvas, c, holder, cx, cy, r, alpha, ghost, active);
            } else if (c.type == TYPE_DPAD) {
                drawDpad(canvas, c, holder, cx, cy, r, alpha, ghost);
            } else if (c.type == TYPE_SWIPE) {
                drawSwipeGhost(canvas, cx, cy, r, alpha, ghost);
            } else if (c.type == TYPE_GEAR) {
                drawGearButton(canvas, c, cx, cy, r, alpha, ghost);
            } else if (isShoulder(c.id) || isSmallPill(c.id)) {
                drawPillButton(canvas, c, cx, cy, r, alpha, ghost);
            } else {
                drawRoundButton(canvas, c, cx, cy, r, alpha, ghost);
            }
            // Editor: outline bentuk terpilih (emas) / sembunyi (merah putus).
            if (editMode && (c == selected || ghost)) {
                stroke.setPathEffect(ghost && c != selected ? ghostDash : null);
                stroke.setColor(c == selected
                        ? Color.argb(255, 255, 205, 80)
                        : Color.argb(190, 255, 100, 100));
                stroke.setStrokeWidth(dp(c == selected ? 2.5f : 1.8f));
                drawShapeOutline(canvas, c, cx, cy, r, dp(5));
                stroke.setPathEffect(null);
            }
            if (ghost) drawLabel(canvas, "✕", cx + r * 0.78f, cy - r * 0.78f,
                    Color.argb(220, 255, 110, 110), dp(13));
        }
        if (editMode) {
            text.setColor(Color.argb(230, 255, 220, 130));
            text.setTextSize(dp(14));
            text.setLetterSpacing(0f);
            canvas.drawText(Lang.t(settings, "MODE EDIT: seret = pindah • cubit = ukuran • merah = sembunyi", "EDIT MODE: drag = move • pinch = size • red = hidden"),
                    getWidth() / 2f, dp(28), text);
        }
    }

    /** Outline mengikuti bentuk kontrol, diperbesar sebesar grow px. */
    private void drawShapeOutline(Canvas canvas, Control c, float cx, float cy,
                                  float r, float grow) {
        if (c.type == TYPE_DPAD) {
            dpadPath(cx, cy, r + grow);
            canvas.drawPath(shapePath, stroke);
        } else if (c.type == TYPE_GEAR) {
            shapeRect.set(cx - r - grow, cy - r - grow, cx + r + grow, cy + r + grow);
            canvas.drawRoundRect(shapeRect, dp(11) + grow, dp(11) + grow, stroke);
        } else if (isShoulder(c.id) || isSmallPill(c.id)) {
            float hw = pillHalfW(c, r) + grow, hh = pillHalfH(c, r) + grow;
            float px = pillCentreX(cx, pillHalfW(c, r));
            shapeRect.set(px - hw, cy - hh, px + hw, cy + hh);
            canvas.drawRoundRect(shapeRect, hh, hh, stroke);
        } else {
            canvas.drawCircle(cx, cy, r + grow, stroke);
        }
    }

    /**
     * Isi + outline halus satu bentuk: bayangan lembut, isi gelap translusen,
     * kilau atas tipis, rim terang.  pressed = isi & rim jauh lebih terang.
     * Bentuk digambar lewat callback kecil per jenis (circle/pill/path).
     */
    private void baseFill(boolean pressed, boolean ghost, int alpha) {
        int a = ghost ? 42 : (pressed ? Math.min(255, alpha + 78 * alpha / 255) : alpha);
        fill.setColor(pressed && !ghost
                ? Color.argb(a, 74, 80, 98)
                : Color.argb(a, 18, 20, 28));
    }

    private void rimStroke(boolean pressed, boolean ghost, int alpha, int accent) {
        if (ghost) {
            stroke.setColor(Color.argb(170, 230, 110, 110));
        } else if (pressed && accent != 0) {
            stroke.setColor(withAlpha(accent, Math.min(255, alpha + 130 * alpha / 255)));
        } else {
            stroke.setColor(Color.argb(
                    Math.min(255, alpha + (pressed ? 115 : 72)), 235, 238, 245));
        }
        stroke.setStrokeWidth(dp(pressed ? 2.2f : 1.5f));
    }

    /** Beta 8: gear kotak membulat kecil di pojok, transparan rapi.
     *  Sembunyi berarti tidak digambar sama sekali (onDraw melewati
     *  kontrol !shown di luar editor); alpha mengikuti slider. */
    private void drawGearButton(Canvas canvas, Control c, float cx, float cy,
                                float r, int alpha, boolean ghost) {
        float rad = Math.min(dp(11), r * 0.58f);
        shapeRect.set(cx - r, cy - r + dp(1.5f), cx + r, cy + r + dp(1.5f));
        fill.setColor(Color.argb(ghost ? 0 : 60 * alpha / 255, 0, 0, 0));
        canvas.drawRoundRect(shapeRect, rad, rad, fill);
        baseFill(c.pressed, ghost, alpha);
        shapeRect.set(cx - r, cy - r, cx + r, cy + r);
        canvas.drawRoundRect(shapeRect, rad, rad, fill);
        rimStroke(c.pressed, ghost, alpha, 0);
        canvas.drawRoundRect(shapeRect, rad, rad, stroke);
        int textAlpha = ghost ? 130 : Math.min(255, alpha + 115 * alpha / 255);
        drawLabel(canvas, c.label, cx, cy,
                Color.argb(textAlpha, 255, 255, 255), r * 0.95f);
    }

    private void drawRoundButton(Canvas canvas, Control c, float cx, float cy,
                                 float r, int alpha, boolean ghost) {
        int accent = faceColor(c.id);
        boolean pressed = c.pressed;
        // Bayangan + isi + kilau atas + rim.
        fill.setColor(Color.argb(ghost ? 0 : 70 * alpha / 255, 0, 0, 0));
        canvas.drawCircle(cx, cy + dp(1.5f), r, fill);
        baseFill(pressed, ghost, alpha);
        canvas.drawCircle(cx, cy, r, fill);
        if (pressed && accent != 0 && !ghost) {  // semburat warna ikon saat ditekan
            fill.setColor(withAlpha(accent, Math.min(120, alpha / 2 + 34 * alpha / 255)));
            canvas.drawCircle(cx, cy, r * 0.94f, fill);
        }
        fill.setColor(Color.argb(ghost ? 0 : (pressed ? 52 : 34) * alpha / 255, 255, 255, 255));
        canvas.drawCircle(cx, cy - r * 0.34f, r * 0.60f, fill);
        rimStroke(pressed, ghost, alpha, accent);
        canvas.drawCircle(cx, cy, r, stroke);
        stroke.setColor(Color.argb(ghost ? 60 : Math.min(255, alpha + 30 * alpha / 255),
                255, 255, 255));
        stroke.setStrokeWidth(dp(1));
        canvas.drawCircle(cx, cy, r * 0.86f, stroke);  // cincin dalam halus
        if (accent != 0) {
            drawFaceIcon(canvas, c.id, cx, cy, r, alpha, ghost, pressed);
        } else {  // L3 / R3
            int textAlpha = ghost ? 130 : Math.min(255, alpha + 115 * alpha / 255);
            drawLabel(canvas, c.label, cx, cy,
                    Color.argb(textAlpha, 255, 255, 255), r * 0.62f);
        }
    }

    /** Ikon △ ○ ✕ □ digambar vektor (bukan glyph font) berwarna khas PS. */
    private void drawFaceIcon(Canvas canvas, String id, float cx, float cy,
                              float r, int alpha, boolean ghost, boolean pressed) {
        int col = faceColor(id);
        int a = ghost ? 120 : Math.min(255, alpha + (pressed ? 150 : 118));
        icon.setColor(withAlpha(col, a));
        icon.setStrokeWidth(Math.max(dp(2.2f), r * (pressed ? 0.115f : 0.095f)));
        float s = r * 0.46f;  // setengah ukuran ikon
        switch (id) {
            case "triangle":
                shapePath.reset();
                shapePath.moveTo(cx, cy - s * 1.08f);
                shapePath.lineTo(cx + s, cy + s * 0.82f);
                shapePath.lineTo(cx - s, cy + s * 0.82f);
                shapePath.close();
                canvas.drawPath(shapePath, icon);
                break;
            case "circle":
                canvas.drawCircle(cx, cy, s * 0.92f, icon);
                break;
            case "cross": {
                float d = s * 0.80f;
                canvas.drawLine(cx - d, cy - d, cx + d, cy + d, icon);
                canvas.drawLine(cx + d, cy - d, cx - d, cy + d, icon);
                break;
            }
            case "square":
                shapeRect.set(cx - s * 0.86f, cy - s * 0.86f,
                        cx + s * 0.86f, cy + s * 0.86f);
                canvas.drawRoundRect(shapeRect, dp(2), dp(2), icon);
                break;
            default:
                break;
        }
    }

    /** L1/L2/R1/R2 pill bahu memanjang; Start/Select/combo pill kecil. */
    private void drawPillButton(Canvas canvas, Control c, float cx, float cy,
                                float r, int alpha, boolean ghost) {
        boolean pressed = c.pressed;
        float hw = pillHalfW(c, r), hh = pillHalfH(c, r);
        float px = pillCentreX(cx, hw);
        fill.setColor(Color.argb(ghost ? 0 : 70 * alpha / 255, 0, 0, 0));
        shapeRect.set(px - hw, cy - hh + dp(1.5f), px + hw, cy + hh + dp(1.5f));
        canvas.drawRoundRect(shapeRect, hh, hh, fill);
        baseFill(pressed, ghost, alpha);
        shapeRect.set(px - hw, cy - hh, px + hw, cy + hh);
        canvas.drawRoundRect(shapeRect, hh, hh, fill);
        // Kilau garis atas pill.
        stroke.setColor(Color.argb(ghost ? 0 : (pressed ? 90 : 55) * alpha / 255, 255, 255, 255));
        stroke.setStrokeWidth(dp(1.2f));
        canvas.drawLine(px - hw + hh * 0.9f, cy - hh + dp(2.5f),
                px + hw - hh * 0.9f, cy - hh + dp(2.5f), stroke);
        rimStroke(pressed, ghost, alpha, 0);
        shapeRect.set(px - hw, cy - hh, px + hw, cy + hh);
        canvas.drawRoundRect(shapeRect, hh, hh, stroke);
        boolean small = "start".equals(c.id) || "select".equals(c.id);
        int textAlpha = ghost ? 130 : Math.min(255, alpha + (pressed ? 145 : 115));
        text.setLetterSpacing(small ? 0.08f : 0.02f);
        drawLabel(canvas, c.label, px, cy,
                Color.argb(textAlpha, 255, 255, 255),
                small ? hh * 0.92f : hh * 1.02f);
        text.setLetterSpacing(0f);
    }

    /** Path salib D-Pad: lengan setengah-lebar 0.34r, ujung 0.98r. */
    private void dpadPath(float cx, float cy, float r) {
        float a = r * 0.34f, e = r * 0.98f;
        shapePath.reset();
        shapePath.moveTo(cx - a, cy - e);
        shapePath.lineTo(cx + a, cy - e);
        shapePath.lineTo(cx + a, cy - a);
        shapePath.lineTo(cx + e, cy - a);
        shapePath.lineTo(cx + e, cy + a);
        shapePath.lineTo(cx + a, cy + a);
        shapePath.lineTo(cx + a, cy + e);
        shapePath.lineTo(cx - a, cy + e);
        shapePath.lineTo(cx - a, cy + a);
        shapePath.lineTo(cx - e, cy + a);
        shapePath.lineTo(cx - e, cy - a);
        shapePath.lineTo(cx - a, cy - a);
        shapePath.close();
    }

    private void drawDpad(Canvas canvas, Control c, Pointer holder,
                          float cx, float cy, float r, int alpha, boolean ghost) {
        // Arah aktif dari posisi jari, deadzone sama seperti sendState().
        boolean up = false, down = false, left = false, right = false;
        if (holder != null && !ghost) {
            float dx = holder.curX - c.x, dy = holder.curY - c.y;
            float dead = r * 0.28f;
            left = dx < -dead; right = dx > dead;
            up = dy < -dead; down = dy > dead;
        }
        boolean any = up || down || left || right;
        // Piringan panduan sangat samar di belakang salib.
        fill.setColor(Color.argb(ghost ? 26 : Math.min(70, alpha / 3), 18, 20, 28));
        canvas.drawCircle(cx, cy, r, fill);
        // Bayangan + badan salib (stroke tebal sewarna = sudut membulat).
        fill.setColor(Color.argb(ghost ? 0 : 70 * alpha / 255, 0, 0, 0));
        dpadPath(cx, cy + dp(1.5f), r);
        canvas.drawPath(shapePath, fill);
        baseFill(any, ghost, alpha);
        dpadPath(cx, cy, r);
        canvas.drawPath(shapePath, fill);
        stroke.setColor(fill.getColor());
        stroke.setStrokeWidth(dp(5));
        canvas.drawPath(shapePath, stroke);
        // Sorotan lengan yang ditekan.
        if (any) {
            fill.setColor(Color.argb(Math.min(150, alpha + 40 * alpha / 255), 255, 255, 255));
            float a = r * 0.34f, e = r * 0.98f;
            if (up) { shapeRect.set(cx - a, cy - e, cx + a, cy - a * 0.4f);
                canvas.drawRoundRect(shapeRect, dp(4), dp(4), fill); }
            if (down) { shapeRect.set(cx - a, cy + a * 0.4f, cx + a, cy + e);
                canvas.drawRoundRect(shapeRect, dp(4), dp(4), fill); }
            if (left) { shapeRect.set(cx - e, cy - a, cx - a * 0.4f, cy + a);
                canvas.drawRoundRect(shapeRect, dp(4), dp(4), fill); }
            if (right) { shapeRect.set(cx + a * 0.4f, cy - a, cx + e, cy + a);
                canvas.drawRoundRect(shapeRect, dp(4), dp(4), fill); }
        }
        rimStroke(any, ghost, alpha, 0);
        stroke.setStrokeWidth(dp(any ? 2 : 1.5f));
        dpadPath(cx, cy, r);
        canvas.drawPath(shapePath, stroke);
        // Poros tengah + chevron arah di tiap ujung lengan.
        fill.setColor(Color.argb(ghost ? 60 : Math.min(255, alpha + 50 * alpha / 255),
                90, 96, 112));
        canvas.drawCircle(cx, cy, r * 0.17f, fill);
        stroke.setColor(Color.argb(ghost ? 80 : Math.min(255, alpha + 60 * alpha / 255),
                235, 238, 245));
        stroke.setStrokeWidth(dp(1.2f));
        canvas.drawCircle(cx, cy, r * 0.17f, stroke);
        drawChevron(canvas, cx, cy - r * 0.68f, 0, r, alpha, ghost, up);
        drawChevron(canvas, cx, cy + r * 0.68f, 1, r, alpha, ghost, down);
        drawChevron(canvas, cx - r * 0.68f, cy, 2, r, alpha, ghost, left);
        drawChevron(canvas, cx + r * 0.68f, cy, 3, r, alpha, ghost, right);
    }

    /** Segitiga arah kecil; dir 0=atas 1=bawah 2=kiri 3=kanan. */
    private void drawChevron(Canvas canvas, float cx, float cy, int dir,
                             float r, int alpha, boolean ghost, boolean activeDir) {
        float s = r * 0.16f;
        int a = ghost ? 110 : Math.min(255, alpha + (activeDir ? 150 : 105));
        fill.setColor(activeDir && !ghost
                ? Color.argb(a, 30, 34, 44)
                : Color.argb(a, 255, 255, 255));
        shapePath.reset();
        switch (dir) {
            case 0:
                shapePath.moveTo(cx, cy - s);
                shapePath.lineTo(cx + s, cy + s * 0.8f);
                shapePath.lineTo(cx - s, cy + s * 0.8f);
                break;
            case 1:
                shapePath.moveTo(cx, cy + s);
                shapePath.lineTo(cx + s, cy - s * 0.8f);
                shapePath.lineTo(cx - s, cy - s * 0.8f);
                break;
            case 2:
                shapePath.moveTo(cx - s, cy);
                shapePath.lineTo(cx + s * 0.8f, cy - s);
                shapePath.lineTo(cx + s * 0.8f, cy + s);
                break;
            default:
                shapePath.moveTo(cx + s, cy);
                shapePath.lineTo(cx - s * 0.8f, cy - s);
                shapePath.lineTo(cx - s * 0.8f, cy + s);
                break;
        }
        shapePath.close();
        canvas.drawPath(shapePath, fill);
    }

    /** Analog: ring luar berlapis + titik kardinal + knob dalam berkilau. */
    private void drawStick(Canvas canvas, Control c, Pointer holder,
                           float cx, float cy, float r, int alpha,
                           boolean ghost, boolean active) {
        fill.setColor(Color.argb(ghost ? 0 : 70 * alpha / 255, 0, 0, 0));
        canvas.drawCircle(cx, cy + dp(1.5f), r, fill);
        // Dasar ring lebih samar dari tombol agar knob yang menonjol.
        int baseA = ghost ? 42 : (active ? Math.min(255, alpha + 46 * alpha / 255) : (int) (alpha * 0.82f));
        fill.setColor(Color.argb(baseA, 18, 20, 28));
        canvas.drawCircle(cx, cy, r, fill);
        rimStroke(active, ghost, alpha, 0);
        canvas.drawCircle(cx, cy, r, stroke);
        stroke.setColor(Color.argb(ghost ? 60 : Math.min(255, alpha + 26 * alpha / 255),
                255, 255, 255));
        stroke.setStrokeWidth(dp(1));
        canvas.drawCircle(cx, cy, r * 0.80f, stroke);  // ring dalam
        // Titik penanda empat arah pada ring.
        fill.setColor(Color.argb(ghost ? 80 : Math.min(255, alpha + 70 * alpha / 255),
                235, 238, 245));
        float dot = Math.max(dp(1.6f), r * 0.045f), ring = r * 0.90f;
        canvas.drawCircle(cx, cy - ring, dot, fill);
        canvas.drawCircle(cx, cy + ring, dot, fill);
        canvas.drawCircle(cx - ring, cy, dot, fill);
        canvas.drawCircle(cx + ring, cy, dot, fill);
        // Knob mengikuti vektor stick (panjang visual dibatasi 1).
        float kx = cx, ky = cy;
        if (holder != null) {
            float[] v = stickVector(holder, r);
            float len = (float) Math.hypot(v[0], v[1]);
            float gain = len > 1f ? 1f / len : 1f;
            kx = cx + v[0] * gain * r * 0.50f;
            ky = cy + v[1] * gain * r * 0.50f;
        }
        float kr = r * 0.42f;
        fill.setColor(Color.argb(ghost ? 0 : 90 * alpha / 255, 0, 0, 0));
        canvas.drawCircle(kx, ky + dp(2), kr, fill);
        int knobA = ghost ? 60 : Math.min(255, alpha + (active ? 92 : 58));
        fill.setColor(active && !ghost
                ? Color.argb(knobA, 104, 112, 132)
                : Color.argb(knobA, 66, 72, 88));
        canvas.drawCircle(kx, ky, kr, fill);
        fill.setColor(Color.argb(ghost ? 0 : (active ? 66 : 44) * alpha / 255, 255, 255, 255));
        canvas.drawCircle(kx - kr * 0.30f, ky - kr * 0.34f, kr * 0.52f, fill);
        rimStroke(active, ghost, alpha, 0);
        canvas.drawCircle(kx, ky, kr, stroke);
        // Cekungan tengah knob.
        fill.setColor(Color.argb(ghost ? 50 : Math.min(255, alpha + 40 * alpha / 255),
                34, 38, 48));
        canvas.drawCircle(kx, ky, kr * 0.34f, fill);
        stroke.setColor(Color.argb(ghost ? 60 : Math.min(255, alpha + 44 * alpha / 255),
                255, 255, 255));
        stroke.setStrokeWidth(dp(1));
        canvas.drawCircle(kx, ky, kr * 0.34f, stroke);
        if (editMode) {
            int textAlpha = ghost ? 130 : Math.min(255, alpha + 80 * alpha / 255);
            drawLabel(canvas, c.type == TYPE_STICK_L ? "L" : "R",
                    cx, cy - r - dp(9), Color.argb(textAlpha, 255, 255, 255), dp(11));
        }
    }

    /** Ghost SWIPE di editor: cincin putus + panah geser dua arah. */
    private void drawSwipeGhost(Canvas canvas, float cx, float cy, float r,
                                int alpha, boolean ghost) {
        baseFill(false, ghost, alpha);
        canvas.drawCircle(cx, cy, r, fill);
        stroke.setPathEffect(ghostDash);
        rimStroke(false, ghost, alpha, 0);
        canvas.drawCircle(cx, cy, r, stroke);
        stroke.setPathEffect(null);
        int textAlpha = ghost ? 130 : Math.min(255, alpha + 100 * alpha / 255);
        drawLabel(canvas, "SWIPE", cx, cy - dp(6),
                Color.argb(textAlpha, 255, 255, 255), dp(10));
        icon.setColor(Color.argb(textAlpha, 255, 255, 255));
        icon.setStrokeWidth(dp(2));
        float y = cy + dp(10), d = r * 0.42f, h = dp(4.5f);
        canvas.drawLine(cx - d, y, cx + d, y, icon);
        canvas.drawLine(cx - d, y, cx - d + h, y - h, icon);
        canvas.drawLine(cx - d, y, cx - d + h, y + h, icon);
        canvas.drawLine(cx + d, y, cx + d - h, y - h, icon);
        canvas.drawLine(cx + d, y, cx + d - h, y + h, icon);
    }

    private void drawLabel(Canvas canvas, String label, float cx, float cy,
                           int color, float sizePx) {
        text.setColor(color);
        text.setTextSize(sizePx);
        text.getFontMetrics(fmReuse);
        canvas.drawText(label, cx, cy - (fmReuse.ascent + fmReuse.descent) / 2f, text);
    }

    private Pointer holderOf(Control c) {
        for (int i = 0; i < pointers.size(); i++) {
            Pointer p = pointers.valueAt(i);
            if (p.control == c) return p;
        }
        return null;
    }

    /** Normalised stick vector -1..1, deadzone settings + circle-to-square.
     *  Mengembalikan stickScratch yang sama tiap panggilan — salin dulu
     *  bila nilainya harus hidup melewati panggilan stickVector berikutnya. */
    private float[] stickVector(Pointer p, float radiusPx) {
        float dx = (p.curX - p.originX) / radiusPx;
        float dy = (p.curY - p.originY) / radiusPx;
        float len = (float) Math.hypot(dx, dy);
        float dz = Math.max(0f, Math.min(0.40f, settings.stickDeadzone / 100f));
        if (len < dz || len == 0f) { stickScratch[0] = 0; stickScratch[1] = 0; return stickScratch; }
        if (len > 1f) { dx /= len; dy /= len; len = 1f; }
        // Rescale past the deadzone, then stretch circle toward square
        // (max 1.3) like pad.cpp does for gamepads.
        float scaled = (len - dz) / (1f - dz);
        dx = dx / len * scaled;
        dy = dy / len * scaled;
        float most = Math.max(Math.abs(dx), Math.abs(dy));
        if (most > 0) {
            float gain = Math.min(1.3f, (float) Math.hypot(dx, dy) / most);
            dx *= gain;
            dy *= gain;
        }
        stickScratch[0] = clamp(dx);
        stickScratch[1] = clamp(dy);
        return stickScratch;
    }

    private static float clamp(float v) {
        return Math.max(-1f, Math.min(1f, v));
    }

    private static int clampInt(int v, int lo, int hi) {
        return Math.max(lo, Math.min(hi, v));
    }

    private static int stickByte(float v) {
        return Math.max(0, Math.min(255, 0x80 + Math.round(v * 127f)));
    }

    private void haptic() {
        if (settings.touchHaptic)
            performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
    }

    private void sendState() {
        int mask = 0;
        int lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80;
        boolean lstickHeld = false, rstickHeld = false;
        Pointer dpadPointer = null, swipePointer = null;
        for (int i = 0; i < controls.size(); i++) controls.get(i).pressed = false;
        for (int i = 0; i < pointers.size(); i++) {
            Pointer p = pointers.valueAt(i);
            if (p.kind == KIND_SWIPE) {
                swipePointer = p;
                continue;
            }
            Control c = p.control;
            if (c == null) continue;  // slide sedang di area kosong: lepas
            c.pressed = true;
            if (c.type == TYPE_BUTTON) {
                mask |= c.bit;  // combo: bit gabungan L1|R1
            } else if (c.type == TYPE_STICK_L) {
                float[] v = stickVector(p, radiusPx(c));
                lx = stickByte(v[0]); ly = stickByte(v[1]);
                lstickHeld = true;
            } else if (c.type == TYPE_STICK_R) {
                float[] v = stickVector(p, radiusPx(c));
                rx = stickByte(v[0]); ry = stickByte(v[1]);
                rstickHeld = true;
            } else if (c.type == TYPE_DPAD) {
                dpadPointer = p;
            }
        }
        if (dpadPointer != null) {
            Control c = dpadPointer.control;
            float dx = dpadPointer.curX - c.x, dy = dpadPointer.curY - c.y;
            float dead = radiusPx(c) * 0.28f;
            if (dx < -dead) mask |= B_LEFT;
            if (dx > dead) mask |= B_RIGHT;
            if (dy < -dead) mask |= B_UP;
            if (dy > dead) mask |= B_DOWN;
            // Stick kiri asli menang bila keduanya dipegang bersamaan.
            if (!lstickHeld) {
                lx = dx < -dead ? 0 : dx > dead ? 255 : 0x80;
                ly = dy < -dead ? 0 : dy > dead ? 255 : 0x80;
            }
        }
        if (swipePointer != null && !rstickHeld) {
            // Swipe kamera: deflection from the swipe origin.
            float[] v = stickVector(swipePointer, dp(85));
            rx = stickByte(v[0]);
            ry = stickByte(v[1]);
        }
        try {
            NativeBridge.nativeSetTouch(mask, lx, ly, rx, ry);
        } catch (UnsatisfiedLinkError ignored) {
        }
        invalidate();
    }

    public void resetState() {
        pointers.clear();
        sendState();
    }

    private Control controlAt(float x, float y, boolean edit) {
        Control best = null;
        float bestDist = Float.MAX_VALUE;
        for (int i = 0; i < controls.size(); i++) {
            Control c = controls.get(i);
            if (!edit && (!c.shown || c.type == TYPE_SWIPE)) continue;
            float r = Math.max(radiusPx(c), dp(24));  // hit area >= 48dp
            float d = (float) Math.hypot(x - c.x, y - c.y);
            if (d <= r * 1.25f && d < bestDist) {
                best = c;
                bestDist = d;
            }
        }
        return best;
    }

    /** Tombol (bukan stick/dpad) terdekat di bawah jari, untuk rollover. */
    private Control buttonAt(float x, float y) {
        Control best = null;
        float bestDist = Float.MAX_VALUE;
        for (int i = 0; i < controls.size(); i++) {
            Control c = controls.get(i);
            if (!c.shown || c.type != TYPE_BUTTON) continue;
            float r = Math.max(radiusPx(c), dp(24));
            float d = (float) Math.hypot(x - c.x, y - c.y);
            if (d <= r * 1.25f && d < bestDist) {
                best = c;
                bestDist = d;
            }
        }
        return best;
    }

    @Override
    public boolean onTouchEvent(MotionEvent ev) {
        if (!editMode && (overlayHidden() || !settings.touchEnabled)) {
            // Gear tetap bisa ditap walau tombol layar mati/sembunyi.
            if (ev.getActionMasked() == MotionEvent.ACTION_DOWN) {
                Control g = byId("gear");
                if (g != null && g.shown && settings.gearVisible
                        && Math.hypot(ev.getX() - g.x, ev.getY() - g.y)
                                <= Math.max(radiusPx(g), dp(24)) * 1.25f) {
                    if (gearCallback != null) gearCallback.run();
                    return true;
                }
            }
            return false;  // teruskan ke surface game
        }
        int action = ev.getActionMasked();
        int index = ev.getActionIndex();
        int id = ev.getPointerId(index);
        float x = ev.getX(index), y = ev.getY(index);

        if (editMode) return onEditTouch(ev, action, index, id, x, y);

        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                Control c = controlAt(x, y, false);
                if (c != null && c.type == TYPE_GEAR) {
                    if (gearCallback != null) gearCallback.run();
                    return true;
                }
                Pointer p = new Pointer();
                p.curX = x; p.curY = y;
                if (c != null && holderOf(c) == null) {
                    p.control = c;
                    p.kind = c.type == TYPE_BUTTON ? KIND_BUTTON : KIND_FIXED;
                    if ((c.type == TYPE_STICK_L || c.type == TYPE_STICK_R) && settings.stickyStick) {
                        p.originX = x; p.originY = y;
                    } else {
                        p.originX = c.x; p.originY = c.y;
                    }
                    if (c.type == TYPE_BUTTON) haptic();
                } else if (c == null && swipeShown() && x > getWidth() * 0.30f) {
                    p.control = null;  // swipe camera
                    p.kind = KIND_SWIPE;
                    p.originX = x; p.originY = y;
                } else {
                    return true;  // ignore touches on empty area / busy control
                }
                pointers.put(id, p);
                sendState();
                break;
            }
            case MotionEvent.ACTION_MOVE:
                for (int i = 0; i < ev.getPointerCount(); i++) {
                    Pointer p = pointers.get(ev.getPointerId(i));
                    if (p == null) continue;
                    p.curX = ev.getX(i);
                    p.curY = ev.getY(i);
                    // Rollover/slide: tekanan mengikuti jari antar tombol;
                    // geser ke area kosong = lepas, geser masuk tombol lain
                    // = tekan tombol itu (kecuali dipegang jari lain).
                    if (p.kind == KIND_BUTTON) {
                        Control under = buttonAt(p.curX, p.curY);
                        if (under != p.control) {
                            if (under == null || holderOf(under) == null) {
                                p.control = under;
                                if (under != null) haptic();
                            }
                        }
                    }
                }
                sendState();
                break;
            case MotionEvent.ACTION_POINTER_UP:
            case MotionEvent.ACTION_UP:
                pointers.remove(id);
                sendState();
                break;
            case MotionEvent.ACTION_CANCEL:
                resetState();
                break;
        }
        return true;
    }

    private boolean swipeShown() {
        Control swipe = byId("swipe");
        return swipe != null && swipe.shown;
    }

    // ---- Editor: drag clamp+snap, simpan saat jari lepas, cubit = ukuran ----

    private boolean onEditTouch(MotionEvent ev, int action, int index,
                                int id, float x, float y) {
        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                editPointers.put(id, new float[]{x, y});
                if (editPointers.size() == 1) {
                    Control hit = controlAt(x, y, true);
                    if (hit != null) {
                        selected = hit;
                        editPointerId = id;
                        dragOffX = hit.x - x;
                        dragOffY = hit.y - y;
                        dragStartX = x;
                        dragStartY = y;
                        dragMoved = false;
                        pendingUndo = snapshot();
                        notifySelection();
                    } else {
                        selected = null;
                        editPointerId = -1;
                        notifySelection();
                    }
                } else if (editPointers.size() == 2 && selected != null) {
                    // Jari kedua = cubit untuk ukuran tombol terpilih.
                    pinching = true;
                    pinchStartDist = Math.max(1f, editPointerDist());
                    pinchStartScale = selected.scalePct;
                    if (pendingUndo == null) pendingUndo = snapshot();
                }
                invalidate();
                break;
            }
            case MotionEvent.ACTION_MOVE: {
                for (int i = 0; i < ev.getPointerCount(); i++) {
                    float[] pos = editPointers.get(ev.getPointerId(i));
                    if (pos != null) {
                        pos[0] = ev.getX(i);
                        pos[1] = ev.getY(i);
                    }
                }
                if (pinching && selected != null && editPointers.size() >= 2) {
                    float dist = editPointerDist();
                    selected.scalePct = clampInt(
                            Math.round(pinchStartScale * dist / pinchStartDist), 60, 180);
                    notifySelection();
                    invalidate();
                } else if (editPointerId >= 0 && selected != null) {
                    float[] pos = editPointers.get(editPointerId);
                    if (pos != null) {
                        if (Math.hypot(pos[0] - dragStartX, pos[1] - dragStartY) > dp(4))
                            dragMoved = true;
                        if (dragMoved) {
                            // Snap grid halus dp(4) + clamp: tombol tak bisa hilang.
                            float grid = dp(4);
                            float nx = Math.round((pos[0] + dragOffX) / grid) * grid;
                            float ny = Math.round((pos[1] + dragOffY) / grid) * grid;
                            float margin = Math.min(radiusPx(selected) * 0.6f, dp(36));
                            selected.x = Math.max(margin, Math.min(getWidth() - margin, nx));
                            selected.y = Math.max(margin, Math.min(getHeight() - margin, ny));
                            invalidate();
                        }
                    }
                }
                break;
            }
            case MotionEvent.ACTION_POINTER_UP:
            case MotionEvent.ACTION_UP: {
                boolean wasPinch = pinching;
                editPointers.remove(id);
                if (editPointers.size() < 2) pinching = false;
                if (wasPinch && selected != null
                        && selected.scalePct != pinchStartScale) {
                    // Simpan ukuran saat jari lepas, bukan tiap MOVE.
                    prefs.edit().putInt("touchscale_" + selected.id,
                            selected.scalePct).commit();
                    if (pendingUndo != null) undoSnapshot = pendingUndo;
                    pendingUndo = null;
                    notifySelection();
                }
                if (wasPinch && editPointers.size() == 1 && editPointerId >= 0
                        && selected != null) {
                    // Cubit selesai, satu jari tersisa: mulai drag dari posisi
                    // jari itu supaya tombol tidak melompat.
                    float[] pos = editPointers.get(editPointerId);
                    if (pos != null) {
                        dragOffX = selected.x - pos[0];
                        dragOffY = selected.y - pos[1];
                        dragStartX = pos[0];
                        dragStartY = pos[1];
                        dragMoved = false;
                    }
                }
                if (id == editPointerId) {
                    if (dragMoved && selected != null && !wasPinch) {
                        // Simpan posisi saat jari lepas, bukan tiap MOVE.
                        settings.saveLayout(selected.id,
                                selected.x / Math.max(1, getWidth()),
                                selected.y / Math.max(1, getHeight()));
                        if (pendingUndo != null) undoSnapshot = pendingUndo;
                    }
                    pendingUndo = null;
                    editPointerId = -1;
                    dragMoved = false;
                }
                invalidate();
                break;
            }
            case MotionEvent.ACTION_CANCEL:
                // Batal: kembalikan ke snapshot awal gestur, jangan simpan.
                if (pendingUndo != null) applySnapshot(pendingUndo);
                pendingUndo = null;
                editPointers.clear();
                editPointerId = -1;
                pinching = false;
                dragMoved = false;
                invalidate();
                break;
        }
        return true;
    }

    private float editPointerDist() {
        if (editPointers.size() < 2) return 0f;
        float[] a = editPointers.valueAt(0);
        float[] b = editPointers.valueAt(1);
        return (float) Math.hypot(a[0] - b[0], a[1] - b[1]);
    }
}
