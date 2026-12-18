package com.zuher.wots2;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.hardware.input.InputManager;
import android.os.Handler;
import android.os.Looper;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Spinner;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileWriter;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * Layar gamepad (Beta 1, rancangan §6): status pad terhubung, remapping
 * per tombol DualShock dengan capture tombol fisik, dan pilihan rumble.
 *
 * Jalur input game tetap SDL GameController di native (pad.cpp) — layar
 * ini hanya UI status + penulis mapping, bukan jalur input kedua.
 * Hasil remap disimpan dua tempat:
 *   1. SharedPreferences "pad_remap" (per descriptor perangkat), dan
 *   2. filesDir/pad_mappings.txt — satu baris mapping SDL per perangkat
 *      (format SDL_GameControllerAddMapping) yang dibaca pad.cpp saat
 *      start dan dimuat ulang live bila file berubah, jadi remap dari
 *      menu gir berlaku tanpa restart game.
 *
 * Indeks tombol/axis yang ditulis mengikuti urutan yang dilaporkan
 * driver Android SDL (SDLControllerManager + keycode_to_SDL):
 * tombol A=0 B=1 X=2 Y=3 BACK=4 GUIDE=5 START=6 L3=7 R3=8 L1=9 R1=10
 * DPAD=11..14 L2=15 R2=16; axis terurut X,Y,RX,RY,lalu trigger.
 * GUID SDL tidak bisa direproduksi persis dari Java (CRC descriptor +
 * bit axis-mask + jalur HIDAPI), jadi tiap baris didahului komentar
 * "# wots2-remap-name: <nama>" dan pad.cpp mendaftarkan ulang mapping
 * itu di bawah GUID yang benar-benar dilaporkan SDL untuk nama tersebut.
 */
public final class GamepadUi {
    private GamepadUi() {}

    private static final String PREFS = "pad_remap";
    private static final String MAPPING_FILE = "pad_mappings.txt";

    /** Target DualShock: {kunci SDL, label, binding default}. */
    private static final String[][] TARGETS = {
            {"a", "✕  Silang", "b0", "✕  Cross"},
            {"b", "○  Lingkaran", "b1", "○  Circle"},
            {"x", "□  Kotak", "b2", "□  Square"},
            {"y", "△  Segitiga", "b3", "△  Triangle"},
            {"leftshoulder", "L1", "b9", "L1"},
            {"rightshoulder", "R1", "b10", "R1"},
            {"lefttrigger", "L2", "b15", "L2"},
            {"righttrigger", "R2", "b16", "R2"},
            {"back", "Select", "b4", "Select"},
            {"start", "Start", "b6", "Start"},
            {"leftstick", "L3 (tekan stick kiri)", "b7", "L3 (press left stick)"},
            {"rightstick", "R3 (tekan stick kanan)", "b8", "R3 (press right stick)"},
            {"dpup", "D-Pad Atas", "b11", "D-Pad Up"},
            {"dpdown", "D-Pad Bawah", "b12", "D-Pad Down"},
            {"dpleft", "D-Pad Kiri", "b13", "D-Pad Left"},
            {"dpright", "D-Pad Kanan", "b14", "D-Pad Right"},
            {"leftx", "Stick kiri — horizontal", "a0", "Left stick — horizontal"},
            {"lefty", "Stick kiri — vertikal", "a1", "Left stick — vertical"},
            {"rightx", "Stick kanan — horizontal", "a2", "Right stick — horizontal"},
            {"righty", "Stick kanan — vertikal", "a3", "Right stick — vertical"},
    };

    public static void show(Activity activity, SettingsStore settings) {
        new Screen(activity, settings).show();
    }

    // ── Perangkat ────────────────────────────────────────────────────────

    // Token nama yang tidak pernah gamepad — cermin hal/pad_filter.h di
    // native, supaya UI, status, dan auto-hide touch sepakat dengan
    // saringan port di pad.cpp.
    private static final String[] NAME_REJECT_SUBSTRINGS = {
            "fingerprint", "uinput", "accelerometer", "gyroscope",
            "touchpad", "touchscreen", "keyboard",
    };
    private static final String[] NAME_REJECT_TOKENS = {
            "fpc", "sensor", "gyro", "mouse", "stylus", "keypad", "goodix",
    };

    // Tanpa alokasi per panggilan (dulu toLowerCase + split regex):
    // substring dicek case-insensitive via regionMatches, token = rentang
    // maksimal [a-zA-Z0-9] — setara split("[^a-z0-9]+") pada nama ASCII
    // perangkat input.  Dipanggil dari polling GameActivity, jadi harus
    // bebas sampah GC.
    static boolean isNonGamepadName(String name) {
        if (name == null) return false;
        int len = name.length();
        for (int i = 0; i < NAME_REJECT_SUBSTRINGS.length; i++) {
            String s = NAME_REJECT_SUBSTRINGS[i];
            int max = len - s.length();
            for (int pos = 0; pos <= max; pos++) {
                if (name.regionMatches(true, pos, s, 0, s.length())) return true;
            }
        }
        int start = -1;
        for (int i = 0; i <= len; i++) {
            char ch = i < len ? name.charAt(i) : 0;
            boolean tokenChar = (ch >= 'a' && ch <= 'z')
                    || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
            if (tokenChar) {
                if (start < 0) start = i;
            } else if (start >= 0) {
                int tokenLen = i - start;
                for (int j = 0; j < NAME_REJECT_TOKENS.length; j++) {
                    String t = NAME_REJECT_TOKENS[j];
                    if (t.length() == tokenLen
                            && name.regionMatches(true, start, t, 0, tokenLen)) {
                        return true;
                    }
                }
                start = -1;
            }
        }
        return false;
    }

    /**
     * Gamepad asli, bukan perangkat lain yang kebetulan terdaftar sebagai
     * input.  Beta 1 menerima SOURCE_DPAD / CLASS_JOYSTICK saja, jadi
     * sensor fingerprint Xiaomi "uinput-fpc" (navigasi swipe = DPAD)
     * tampil sebagai pad pertama dan remap menempel ke dia, sementara
     * GameSir/Xbox asli tidak pernah sampai ke game.  Aturan sekarang
     * sama dengan native: nama sensor/keyboard/virtual ditolak, DPAD
     * saja tidak cukup, dan tanpa axis/hat harus ada tombol wajah +
     * d-pad lengkap (pad retro).
     */
    static boolean isRealGamepad(InputDevice d) {
        if (d == null || d.getId() < 0 || d.isVirtual()) return false;
        if (isNonGamepadName(d.getName())) return false;
        int sources = d.getSources();
        boolean gamepadSource = (sources & InputDevice.SOURCE_GAMEPAD)
                == InputDevice.SOURCE_GAMEPAD;
        boolean joystickSource = (sources & InputDevice.SOURCE_JOYSTICK)
                == InputDevice.SOURCE_JOYSTICK;
        int axes = 0, hats = 0;
        List<InputDevice.MotionRange> ranges = d.getMotionRanges();
        for (int i = 0; i < ranges.size(); i++) {
            InputDevice.MotionRange r = ranges.get(i);
            if ((r.getSource() & InputDevice.SOURCE_CLASS_JOYSTICK) == 0) continue;
            if (r.getAxis() == MotionEvent.AXIS_HAT_X
                    || r.getAxis() == MotionEvent.AXIS_HAT_Y) hats++;
            else axes++;
        }
        hats /= 2;
        // DPAD/kelas-joystick saja (fingerprint, remote) bukan pad.
        if (!gamepadSource && !joystickSource && axes < 2) return false;
        if (axes == 0 && hats == 0) {
            return countKeys(d, FACE_KEYS) >= 2 && countKeys(d, DPAD_KEYS) >= 2;
        }
        // Axis tanpa tombol pad sama sekali = sensor gerak, kecuali
        // Android sendiri mengklasifikasikannya SOURCE_GAMEPAD.
        if (!gamepadSource && countKeys(d, PAD_KEYS) == 0) {
            return false;
        }
        return true;
    }

    // Array statis: countKeys varargs dulu mengalokasi int[] tiap panggilan.
    // hasKeys() tidak mengubah array masukan, jadi aman dipakai ulang.
    private static final int[] FACE_KEYS = {
            KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B,
            KeyEvent.KEYCODE_BUTTON_X, KeyEvent.KEYCODE_BUTTON_Y,
    };
    private static final int[] DPAD_KEYS = {
            KeyEvent.KEYCODE_DPAD_UP, KeyEvent.KEYCODE_DPAD_DOWN,
            KeyEvent.KEYCODE_DPAD_LEFT, KeyEvent.KEYCODE_DPAD_RIGHT,
    };
    private static final int[] PAD_KEYS = {
            KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B,
            KeyEvent.KEYCODE_BUTTON_X, KeyEvent.KEYCODE_BUTTON_Y,
            KeyEvent.KEYCODE_BUTTON_L1, KeyEvent.KEYCODE_BUTTON_R1,
            KeyEvent.KEYCODE_BUTTON_START, KeyEvent.KEYCODE_BUTTON_SELECT,
    };

    private static int countKeys(InputDevice d, int[] keycodes) {
        int n = 0;
        for (boolean has : d.hasKeys(keycodes)) {
            if (has) n++;
        }
        return n;
    }

    private static List<InputDevice> gamepads() {
        List<InputDevice> out = new ArrayList<>();
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (isRealGamepad(d)) out.add(d);
        }
        return out;
    }

    /** Axis joystick terurut seperti SDLControllerManager.RangeComparator. */
    private static List<InputDevice.MotionRange> sortedAxes(InputDevice d) {
        List<InputDevice.MotionRange> ranges = new ArrayList<>();
        for (InputDevice.MotionRange r : d.getMotionRanges()) {
            if ((r.getSource() & InputDevice.SOURCE_CLASS_JOYSTICK) != 0
                    && r.getAxis() != MotionEvent.AXIS_HAT_X
                    && r.getAxis() != MotionEvent.AXIS_HAT_Y) {
                ranges.add(r);
            }
        }
        Collections.sort(ranges, new Comparator<InputDevice.MotionRange>() {
            private int key(int axis) {
                if (axis == MotionEvent.AXIS_GAS) axis = MotionEvent.AXIS_BRAKE;
                else if (axis == MotionEvent.AXIS_BRAKE) axis = MotionEvent.AXIS_GAS;
                if (axis == MotionEvent.AXIS_Z) axis = MotionEvent.AXIS_RZ - 1;
                else if (axis > MotionEvent.AXIS_Z && axis < MotionEvent.AXIS_RZ) axis--;
                return axis;
            }
            @Override public int compare(InputDevice.MotionRange a, InputDevice.MotionRange b) {
                return key(a.getAxis()) - key(b.getAxis());
            }
        });
        return ranges;
    }

    /** Keycode Android → indeks tombol joystick SDL, -1 bila bukan tombol pad. */
    private static int sdlButtonIndex(int keycode) {
        switch (keycode) {
            case KeyEvent.KEYCODE_BUTTON_A:
            case KeyEvent.KEYCODE_DPAD_CENTER: return 0;
            case KeyEvent.KEYCODE_BUTTON_B: return 1;
            case KeyEvent.KEYCODE_BUTTON_X: return 2;
            case KeyEvent.KEYCODE_BUTTON_Y: return 3;
            case KeyEvent.KEYCODE_BACK:
            case KeyEvent.KEYCODE_BUTTON_SELECT: return 4;
            case KeyEvent.KEYCODE_BUTTON_MODE: return 5;
            case KeyEvent.KEYCODE_MENU:
            case KeyEvent.KEYCODE_BUTTON_START: return 6;
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return 7;
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return 8;
            case KeyEvent.KEYCODE_BUTTON_L1: return 9;
            case KeyEvent.KEYCODE_BUTTON_R1: return 10;
            case KeyEvent.KEYCODE_DPAD_UP: return 11;
            case KeyEvent.KEYCODE_DPAD_DOWN: return 12;
            case KeyEvent.KEYCODE_DPAD_LEFT: return 13;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return 14;
            case KeyEvent.KEYCODE_BUTTON_L2: return 15;
            case KeyEvent.KEYCODE_BUTTON_R2: return 16;
            case KeyEvent.KEYCODE_BUTTON_C: return 17;
            case KeyEvent.KEYCODE_BUTTON_Z: return 18;
            default:
                if (keycode >= KeyEvent.KEYCODE_BUTTON_1
                        && keycode <= KeyEvent.KEYCODE_BUTTON_16) {
                    return 20 + (keycode - KeyEvent.KEYCODE_BUTTON_1);
                }
                return -1;
        }
    }

    // ── Penyimpanan mapping ──────────────────────────────────────────────

    /**
     * Tulis ulang pad_mappings.txt dari semua remap tersimpan + mode
     * rumble.  Dipanggil setiap ada perubahan; pad.cpp memuat ulang live.
     */
    static void writeMappingFile(Context ctx, int rumbleMode) {
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        StringBuilder sb = new StringBuilder();
        sb.append("# WOTS2 pad mappings — ditulis GamepadUi, dibaca pad.cpp.\n");
        sb.append("# wots2-rumble-mode: ").append(rumbleMode).append('\n');
        for (String descriptor : prefs.getStringSet("devices", Collections.<String>emptySet())) {
            String name = prefs.getString(descriptor + "|name", "Gamepad");
            // Remap lama untuk perangkat bukan-gamepad (Beta 1: remap
            // menempel ke uinput-fpc) tidak ditulis ulang; pad.cpp juga
            // menolak mendaftarkannya.  Prefs-nya dibiarkan, tidak aktif.
            if (isNonGamepadName(name)) continue;
            int vendor = prefs.getInt(descriptor + "|vendor", 0);
            int product = prefs.getInt(descriptor + "|product", 0);
            int axisMask = prefs.getInt(descriptor + "|axisMask", 0x3f);
            sb.append("# wots2-remap-name: ").append(name).append('\n');
            sb.append(sdlGuid(vendor, product, axisMask)).append(',')
                    .append(name.replace(',', ' ')).append(',');
            for (String[] t : TARGETS) {
                String binding = prefs.getString(descriptor + "|" + t[0], t[2]);
                sb.append(t[0]).append(':').append(binding).append(',');
            }
            sb.append("platform:Android,\n");
        }
        File f = new File(ctx.getFilesDir(), MAPPING_FILE);
        try (FileWriter w = new FileWriter(f)) {
            w.write(sb.toString());
        } catch (IOException e) {
            Toast.makeText(ctx, Lang.t(new SettingsStore(ctx), "Gagal menulis ", "Failed to write ") + MAPPING_FILE + ": " + e.getMessage(),
                    Toast.LENGTH_LONG).show();
        }
    }

    /**
     * GUID gaya Android SDL (bus Bluetooth=5, CRC dikosongkan karena
     * pencocokan SDL mengabaikannya, vendor/product, axis-mask di byte
     * terakhir).  Best-effort: pad.cpp tetap mendaftarkan ulang mapping
     * berdasarkan nama perangkat, jadi GUID ini bukan satu-satunya kunci.
     */
    private static String sdlGuid(int vendor, int product, int axisMask) {
        return String.format(Locale.US, "05000000%02x%02x0000%02x%02x00000000%02x%02x",
                vendor & 0xff, (vendor >> 8) & 0xff,
                product & 0xff, (product >> 8) & 0xff,
                axisMask & 0xff, (axisMask >> 8) & 0xff);
    }

    private static int axisMask(InputDevice d) {
        List<InputDevice.MotionRange> axes = sortedAxes(d);
        int mask = 0;
        if (axes.size() >= 2) mask |= 0x0003;
        if (axes.size() >= 4) mask |= 0x000c;
        if (axes.size() >= 6) mask |= 0x0030;
        boolean haveZ = false, havePastZ = false;
        for (InputDevice.MotionRange r : axes) {
            if (r.getAxis() == MotionEvent.AXIS_Z) haveZ = true;
            else if (r.getAxis() > MotionEvent.AXIS_Z
                    && r.getAxis() < MotionEvent.AXIS_RZ) havePastZ = true;
        }
        if (haveZ && havePastZ) mask |= 0x8000;
        return mask;
    }

    // ── Layar ────────────────────────────────────────────────────────────

    private static final class Screen {
        private final Activity activity;
        private final SettingsStore settings;
        private final SharedPreferences prefs;
        private LinearLayout root;
        private TextView statusView;
        private LinearLayout remapCard;
        private InputDevice selected;
        private String awaitingTarget;          // kunci SDL yang menunggu capture
        private final Map<String, Button> rowButtons = new LinkedHashMap<>();
        private Spinner rumbleSpinner;
        private InputManager inputManager;
        private InputManager.InputDeviceListener deviceListener;

        Screen(Activity activity, SettingsStore settings) {
            this.activity = activity;
            this.settings = settings;
            this.prefs = activity.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        }

        void show() {
            root = new LinearLayout(activity);
            root.setOrientation(LinearLayout.VERTICAL);
            root.setBackgroundColor(Ui.BG);
            int pad = Ui.dp(activity, 18);
            root.setPadding(pad, Ui.dp(activity, 6), pad, Ui.dp(activity, 10));
            root.setFocusable(true);
            root.setFocusableInTouchMode(true);

            root.addView(Ui.header(activity, "GAMEPAD"));
            LinearLayout status = Ui.card(activity);
            statusView = Ui.body(activity, "");
            status.addView(statusView);
            status.addView(Ui.caption(activity,
                    Lang.t(settings, "Cara menyambungkan: Bluetooth (pairing dulu di Pengaturan Android) atau kabel/dongle 2,4 GHz lewat USB-OTG — dongle wireless terbaca sebagai gamepad USB. Gamepad \"WiFi\" tidak punya protokol standar yang dikenali Android sebagai perangkat input, jadi tidak didukung; yang dijual sebagai wireless hampir selalu Bluetooth atau dongle USB di atas.", "How to connect: Bluetooth (pair first in Android Settings) or a cable/2.4 GHz dongle via USB-OTG — a wireless dongle shows up as a USB gamepad. \"WiFi\" gamepads have no standard protocol Android recognizes as an input device, so they are not supported; ones sold as wireless are almost always Bluetooth or a USB dongle as above.")));
            status.addView(Ui.secondaryButton(activity, Lang.t(settings, "Perbarui status", "Refresh status"), v -> refresh()));
            root.addView(status);

            root.addView(Ui.header(activity, Lang.t(settings, "GETARAN", "RUMBLE")));
            LinearLayout rumbleCard = Ui.card(activity);
            rumbleCard.addView(Ui.label(activity, Lang.t(settings, "Getaran diarahkan ke", "Rumble goes to")));
            final Spinner rumble = Ui.spinner(activity,
                    new String[]{Lang.t(settings, "Mati", "Off"), Lang.t(settings, "Gamepad saja", "Gamepad only"), Lang.t(settings, "HP saja", "Phone only")},
                    Math.max(0, Math.min(2, settings.rumblePad)));
            rumbleSpinner = rumble;
            rumbleCard.addView(rumble);
            rumbleCard.addView(Ui.caption(activity,
                    Lang.t(settings, "Berlaku untuk getaran dari game. Getaran HP juga mengikuti saklar getaran utama di Pengaturan.", "Applies to rumble from the game. Phone vibration also follows the main vibration switch in Settings.")));
            root.addView(rumbleCard);

            root.addView(Ui.header(activity, Lang.t(settings, "PETAKAN ULANG TOMBOL (DUALSHOCK)", "REMAP BUTTONS (DUALSHOCK)")));
            remapCard = Ui.card(activity);
            root.addView(remapCard);

            ScrollView scroll = new ScrollView(activity);
            scroll.setBackgroundColor(Ui.BG);
            scroll.addView(root);

            AlertDialog dialog = new AlertDialog.Builder(activity)
                    .setTitle("Gamepad")
                    .setView(scroll)
                    .setPositiveButton(Lang.t(settings, "Simpan & terapkan", "Save & apply"), (d, w) -> {
                        settings.rumblePad = rumble.getSelectedItemPosition();
                        settings.save();
                        writeMappingFile(activity, settings.rumblePad);
                        Toast.makeText(activity,
                                Lang.t(settings, "Pemetaan gamepad disimpan — berlaku tanpa restart.", "Gamepad mapping saved — applies without a restart."),
                                Toast.LENGTH_SHORT).show();
                    })
                    .setNegativeButton(Lang.t(settings, "Tutup", "Close"), null)
                    .create();
            dialog.setOnDismissListener(d -> unregisterListener());
            // Capture di level dialog: tombol fisik tidak boleh tertelan
            // fokus tombol/spinner di dalam dialog sebelum sampai ke root.
            dialog.setOnKeyListener((d, keyCode, event) -> {
                if (awaitingTarget == null) return false;
                if (event.getAction() != KeyEvent.ACTION_DOWN) return true;
                if (!isRealGamepad(InputDevice.getDevice(event.getDeviceId()))) return false;
                int index = sdlButtonIndex(keyCode);
                if (index < 0) return false;
                assign("b" + index);
                return true;
            });
            dialog.show();
            if (dialog.getWindow() != null) {
                int screenPx = activity.getResources().getDisplayMetrics().widthPixels;
                int width = Math.min(Ui.dp(activity, 680), (int) (screenPx * 0.94f));
                dialog.getWindow().setLayout(width, WindowManager.LayoutParams.WRAP_CONTENT);
                dialog.getWindow().setBackgroundDrawable(
                        Ui.rounded(activity, Ui.BG, Ui.BORDER, 16));
            }

            // Capture tombol/axis fisik untuk remap.  Listener dipasang di
            // root dialog; fokus diminta ulang setiap capture dimulai.
            root.setOnKeyListener((v, keyCode, event) -> {
                if (awaitingTarget == null) return false;
                if (event.getAction() != KeyEvent.ACTION_DOWN) return true;
                if (!isRealGamepad(InputDevice.getDevice(event.getDeviceId()))) return false;
                int index = sdlButtonIndex(keyCode);
                if (index < 0) return false;
                assign("b" + index);
                return true;
            });
            root.setOnGenericMotionListener((v, event) -> {
                if (awaitingTarget == null) return false;
                InputDevice device = InputDevice.getDevice(event.getDeviceId());
                if (!isRealGamepad(device)) return false;
                // D-pad lewat hat.
                float hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X);
                float hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
                if (awaitingTarget.startsWith("dp")) {
                    if (hatY < -0.5f && awaitingTarget.equals("dpup")) { assign("b11"); return true; }
                    if (hatY > 0.5f && awaitingTarget.equals("dpdown")) { assign("b12"); return true; }
                    if (hatX < -0.5f && awaitingTarget.equals("dpleft")) { assign("b13"); return true; }
                    if (hatX > 0.5f && awaitingTarget.equals("dpright")) { assign("b14"); return true; }
                    return false;
                }
                List<InputDevice.MotionRange> axes = sortedAxes(device);
                for (int i = 0; i < axes.size(); i++) {
                    InputDevice.MotionRange r = axes.get(i);
                    float value = event.getAxisValue(r.getAxis());
                    float flat = Math.max(r.getFlat(), 0.2f);
                    if (Math.abs(value) > Math.max(0.6f, flat)) {
                        assign("a" + i);
                        return true;
                    }
                }
                return false;
            });

            registerListener();
            refresh();
            root.requestFocus();
        }

        private void registerListener() {
            inputManager = (InputManager) activity.getSystemService(Context.INPUT_SERVICE);
            if (inputManager == null) return;
            deviceListener = new InputManager.InputDeviceListener() {
                @Override public void onInputDeviceAdded(int deviceId) { refreshSoon(); }
                @Override public void onInputDeviceRemoved(int deviceId) { refreshSoon(); }
                @Override public void onInputDeviceChanged(int deviceId) { refreshSoon(); }
            };
            inputManager.registerInputDeviceListener(
                    deviceListener, new Handler(Looper.getMainLooper()));
        }

        private void unregisterListener() {
            if (inputManager != null && deviceListener != null) {
                inputManager.unregisterInputDeviceListener(deviceListener);
            }
            awaitingTarget = null;
        }

        private int currentRumble() {
            return rumbleSpinner != null
                    ? rumbleSpinner.getSelectedItemPosition() : settings.rumblePad;
        }

        private void refreshSoon() {
            new Handler(Looper.getMainLooper()).post(this::refresh);
        }

        private void refresh() {
            List<InputDevice> pads = gamepads();
            if (pads.isEmpty()) {
                selected = null;
                statusView.setText(Lang.t(settings, "Tidak ada gamepad terhubung.\nSambungkan lewat Bluetooth atau USB-OTG, lalu tekan \"Perbarui status\". Di dalam game, koneksi juga tercatat di log sebagai baris [PAD].", "No gamepad connected.\nConnect via Bluetooth or USB-OTG, then tap \"Refresh status\". In game, connections are also recorded in the log as [PAD] lines."));
            } else {
                StringBuilder sb = new StringBuilder();
                for (InputDevice d : pads) {
                    sb.append("● ").append(d.getName())
                            .append(String.format(Locale.US, (Lang.en(settings) ? "  (vendor %04x, product %04x, %d axes)" : "  (vendor %04x, produk %04x, %d axis)"),
                                    d.getVendorId(), d.getProductId(), sortedAxes(d).size()))
                            .append('\n');
                }
                sb.append(Lang.t(settings, "Pemetaan ulang di bawah berlaku untuk perangkat pertama. Pad tanpa pemetaan bawaan SDL tetap dipakai dengan pemetaan posisional; pemetaan ulang di sini menimpanya.", "The remap below applies to the first device. A pad without a built-in SDL mapping still works with positional mapping; remapping here overrides it."));
                statusView.setText(sb.toString());
                selected = pads.get(0);
            }
            rebuildRemapRows();
        }

        private String descriptor() {
            return selected == null ? null : selected.getDescriptor();
        }

        private String bindingFor(String target, String fallback) {
            String desc = descriptor();
            if (desc == null) return fallback;
            // Trigger analog sebagai default bila axis cukup (a4/a5).
            if (target.equals("lefttrigger") && sortedAxes(selected).size() >= 6) fallback = "a4";
            if (target.equals("righttrigger") && sortedAxes(selected).size() >= 6) fallback = "a5";
            return prefs.getString(desc + "|" + target, fallback);
        }

        private void rebuildRemapRows() {
            remapCard.removeAllViews();
            rowButtons.clear();
            if (selected == null) {
                remapCard.addView(Ui.caption(activity,
                        Lang.t(settings, "Sambungkan gamepad dulu untuk memetakan ulang. Pemetaan yang sudah tersimpan tetap berlaku saat perangkat itu tersambung lagi.", "Connect a gamepad first to remap. Saved mappings still apply when that device reconnects.")));
                return;
            }
            remapCard.addView(Ui.caption(activity,
                    Lang.t(settings, "Ketuk baris, lalu tekan tombol fisik / gerakkan stick atau trigger yang diinginkan. Tersimpan per perangkat (", "Tap a row, then press the physical button / move the stick or trigger you want. Saved per device (")
                            + selected.getName() + ")."));
            for (String[] t : TARGETS) {
                final String target = t[0];
                Button b = Ui.secondaryButton(activity,
                        (Lang.en(settings) ? t[3] : t[1]) + "   →   " + bindingFor(target, t[2]),
                        v -> startCapture(target, Lang.en(settings) ? t[3] : t[1]));
                rowButtons.put(target, b);
                remapCard.addView(b);
            }
            remapCard.addView(Ui.smallButton(activity, Lang.t(settings, "Atur ulang pemetaan perangkat ini", "Reset this device\u2019s remap"), true, v -> {
                String desc = descriptor();
                if (desc == null) return;
                SharedPreferences.Editor e = prefs.edit();
                for (String[] t : TARGETS) e.remove(desc + "|" + t[0]);
                e.apply();
                writeMappingFile(activity, currentRumble());
                rebuildRemapRows();
                Toast.makeText(activity, Lang.t(settings, "Pemetaan diatur ulang ke bawaan posisional.", "Remap reset to positional default."),
                        Toast.LENGTH_SHORT).show();
            }));
        }

        private void startCapture(String target, String label) {
            awaitingTarget = target;
            Button b = rowButtons.get(target);
            if (b != null) b.setText(label + Lang.t(settings, "   →   tekan tombol fisik…", "   →   press a physical button…"));
            root.requestFocus();
            Toast.makeText(activity, Lang.t(settings, "Tekan tombol untuk ", "Press a button for ") + label,
                    Toast.LENGTH_SHORT).show();
        }

        private void assign(String binding) {
            String desc = descriptor();
            if (desc == null || awaitingTarget == null) return;
            java.util.Set<String> devices =
                    new java.util.HashSet<>(prefs.getStringSet("devices",
                            Collections.<String>emptySet()));
            devices.add(desc);
            prefs.edit()
                    .putStringSet("devices", devices)
                    .putString(desc + "|name", selected.getName())
                    .putInt(desc + "|vendor", selected.getVendorId())
                    .putInt(desc + "|product", selected.getProductId())
                    .putInt(desc + "|axisMask", axisMask(selected))
                    .putString(desc + "|" + awaitingTarget, binding)
                    .apply();
            awaitingTarget = null;
            // Langsung tulis file: pad.cpp memuat ulang live, jadi hasil
            // remap bisa dicoba tanpa menutup dialog.
            writeMappingFile(activity, currentRumble());
            rebuildRemapRows();
        }
    }
}
