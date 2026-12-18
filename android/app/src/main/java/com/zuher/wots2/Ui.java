package com.zuher.wots2;

import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.graphics.drawable.StateListDrawable;
import android.hardware.input.InputManager;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.View;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.SeekBar;
import android.widget.Spinner;
import android.widget.Switch;
import android.widget.TextView;

/**
 * Satu design system programmatic untuk launcher, pengaturan, dan log
 * (Beta 1, rancangan §4).  Palet gelap + emas mengikuti tema platform
 * (#101216 / #c8a24a di styles.xml); tanpa AndroidX/Compose.
 *
 * Semua layar membangun view lewat helper di sini supaya dp(), warna, dan
 * komponen (header/label/tombol/kartu/baris switch/spinner/seek) hanya
 * didefinisikan satu kali.
 */
final class Ui {
    private Ui() {}

    // ── Palet ────────────────────────────────────────────────────────────
    static final int BG = 0xF2141418;
    static final int SURFACE = 0xE61C1C22;
    static final int SURFACE_2 = 0xE626262E;
    static final int BORDER = 0xFF3A3A42;
    static final int GOLD = 0xFFC8402E;
    static final int GOLD_BRIGHT = 0xFFFF7A66;
    static final int ON_GOLD = 0xFFFFFFFF;
    static final int TEXT = 0xFFF2EFE7;
    static final int MUTED = 0xFFA7ADB9;
    static final int DANGER = 0xFFFF8A7A;
    static final int DANGER_BG = 0xFF2B1A1C;
    static final int DANGER_BORDER = 0xFF7A3A36;
    static final int SUCCESS = 0xFF8FD694;
    static final int WARNING = 0xFFE8BE6A;
    static final int DISABLED_BG = 0xFF2A2E37;
    static final int DISABLED_TEXT = 0xFF6E7482;

    static int dp(Context ctx, int v) {
        return (int) (v * ctx.getResources().getDisplayMetrics().density + 0.5f);
    }

    /** LayoutParams selebar parent dengan margin bawah (dp). */
    static LinearLayout.LayoutParams matchWidth(Context ctx, int bottomDp) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(ctx, bottomDp);
        return lp;
    }

    static View spacer(Context ctx, int heightDp) {
        View v = new View(ctx);
        v.setLayoutParams(new LinearLayout.LayoutParams(1, dp(ctx, heightDp)));
        return v;
    }

    static View divider(Context ctx) {
        View v = new View(ctx);
        v.setBackgroundColor(BORDER);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, Math.max(1, dp(ctx, 1) / 2));
        lp.topMargin = dp(ctx, 6);
        lp.bottomMargin = dp(ctx, 6);
        v.setLayoutParams(lp);
        return v;
    }

    // ── Teks ─────────────────────────────────────────────────────────────

    /** Judul layar besar. */
    static TextView title(Context ctx, String text) {
        TextView t = new TextView(ctx);
        t.setText(text);
        t.setTextSize(28);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setTextColor(TEXT);
        return t;
    }

    /** Overline kecil emas di atas judul (mis. nama game). */
    static TextView overline(Context ctx, String text) {
        TextView t = new TextView(ctx);
        t.setText(text);
        t.setTextSize(12);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setTextColor(GOLD);
        t.setLetterSpacing(0.18f);
        return t;
    }

    /** Header seksi (GRAFIS & PERFORMA, KONTROL, …). */
    static TextView header(Context ctx, String text) {
        TextView t = new TextView(ctx);
        t.setText(text);
        t.setTextSize(13);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setTextColor(GOLD);
        t.setLetterSpacing(0.12f);
        LinearLayout.LayoutParams lp = matchWidth(ctx, 8);
        lp.topMargin = dp(ctx, 20);
        t.setLayoutParams(lp);
        return t;
    }

    /** Label kontrol (di atas spinner/seek). */
    static TextView label(Context ctx, String text) {
        TextView t = new TextView(ctx);
        t.setText(text);
        t.setTextSize(15);
        t.setTextColor(TEXT);
        t.setLayoutParams(matchWidth(ctx, 4));
        return t;
    }

    /** Teks isi biasa. */
    static TextView body(Context ctx, String text) {
        TextView t = new TextView(ctx);
        t.setText(text);
        t.setTextSize(14);
        t.setTextColor(TEXT);
        t.setLineSpacing(0, 1.15f);
        t.setLayoutParams(matchWidth(ctx, 8));
        return t;
    }

    /** Teks pendukung redup (keterangan, status ringkas). */
    static TextView caption(Context ctx, String text) {
        TextView t = new TextView(ctx);
        t.setText(text);
        t.setTextSize(13);
        t.setTextColor(MUTED);
        t.setLineSpacing(0, 1.15f);
        t.setLayoutParams(matchWidth(ctx, 8));
        return t;
    }

    /** Peringatan kontekstual (kuning). */
    static TextView warning(Context ctx, String text) {
        TextView t = caption(ctx, text);
        t.setTextColor(WARNING);
        return t;
    }

    // ── Kartu ────────────────────────────────────────────────────────────

    /** Kartu vertikal: permukaan gelap, sudut membulat, garis tepi halus. */
    static LinearLayout card(Context ctx) {
        LinearLayout c = new LinearLayout(ctx);
        c.setOrientation(LinearLayout.VERTICAL);
        c.setBackground(rounded(ctx, SURFACE, BORDER, 14));
        int pad = dp(ctx, 16);
        c.setPadding(pad, dp(ctx, 14), pad, dp(ctx, 14));
        c.setLayoutParams(matchWidth(ctx, 12));
        return c;
    }

    static GradientDrawable rounded(Context ctx, int fill, int stroke, int radiusDp) {
        GradientDrawable d = new GradientDrawable();
        d.setShape(GradientDrawable.RECTANGLE);
        d.setColor(fill);
        d.setCornerRadius(dp(ctx, radiusDp));
        if (stroke != 0) d.setStroke(Math.max(1, dp(ctx, 1) / 2), stroke);
        return d;
    }

    // ── Tombol ───────────────────────────────────────────────────────────

    /** CTA dominan: emas penuh, teks gelap, tinggi besar. */
    static Button primaryButton(Context ctx, String text, View.OnClickListener onClick) {
        Button b = baseButton(ctx, text, onClick);
        b.setTextSize(17);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setMinHeight(dp(ctx, 56));
        b.setTextColor(new ColorStateList(
                new int[][]{{-android.R.attr.state_enabled}, {}},
                new int[]{DISABLED_TEXT, ON_GOLD}));
        b.setBackground(buttonBg(ctx, GOLD, 0, DISABLED_BG, 0x33FFFFFF));
        return b;
    }

    /** Tombol biasa: permukaan terang, garis tepi. */
    static Button secondaryButton(Context ctx, String text, View.OnClickListener onClick) {
        Button b = baseButton(ctx, text, onClick);
        b.setTextSize(15);
        b.setMinHeight(dp(ctx, 52));
        b.setTextColor(new ColorStateList(
                new int[][]{{-android.R.attr.state_enabled}, {}},
                new int[]{DISABLED_TEXT, TEXT}));
        b.setBackground(buttonBg(ctx, SURFACE_2, BORDER, DISABLED_BG, 0x22FFFFFF));
        return b;
    }

    /** Tombol destruktif: merah redup, terpisah visual dari tombol biasa. */
    static Button destructiveButton(Context ctx, String text, View.OnClickListener onClick) {
        Button b = baseButton(ctx, text, onClick);
        b.setTextSize(15);
        b.setMinHeight(dp(ctx, 52));
        b.setTextColor(new ColorStateList(
                new int[][]{{-android.R.attr.state_enabled}, {}},
                new int[]{DISABLED_TEXT, DANGER}));
        b.setBackground(buttonBg(ctx, DANGER_BG, DANGER_BORDER, DISABLED_BG, 0x33FF8A7A));
        return b;
    }

    /** Varian kecil untuk baris tombol sejajar (slot backup, log). */
    static Button smallButton(Context ctx, String text, boolean destructive,
                              View.OnClickListener onClick) {
        Button b = destructive ? destructiveButton(ctx, text, onClick)
                : secondaryButton(ctx, text, onClick);
        b.setTextSize(13);
        b.setMinHeight(dp(ctx, 42));
        return b;
    }

    /** Tombol ramping panel editor: modern membulat, tidak terlalu besar. */
    static Button editorButton(Context ctx, String text, boolean red,
                               View.OnClickListener onClick) {
        Button b = baseButton(ctx, text, onClick);
        b.setTextSize(12.5f);
        b.setMinHeight(dp(ctx, 36));
        b.setMinimumHeight(dp(ctx, 36));
        b.setPadding(dp(ctx, 6), dp(ctx, 6), dp(ctx, 6), dp(ctx, 6));
        b.setTextColor(new ColorStateList(
                new int[][]{{-android.R.attr.state_enabled}, {}},
                new int[]{DISABLED_TEXT, TEXT}));
        b.setBackground(buttonBg(ctx, red ? GOLD : 0xFF3A3A42, 0,
                DISABLED_BG, 0x22FFFFFF));
        return b;
    }

    /**
     * Panel editor tata letak kecil di tengah atas (mockup final):
     * dua baris tombol ramping membulat, bukan bar raksasa atas-bawah.
     * Baris 1 Selesai/Undo/Preset standar/Preset ringkas/Reset;
     * baris 2 info dipilih + Tampilkan/Ukuran/Global.  Dipakai editor
     * in-game (GameActivity) dan editor launcher (SettingsDialog).
     * Pemanggil yang menempatkan panel (tengah atas, lebar ~72%).
     */
    static LinearLayout editorPanel(Context ctx, SettingsStore s,
                                    TouchOverlayView overlay, Runnable onDone) {
        LinearLayout panel = new LinearLayout(ctx);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setBackground(rounded(ctx, 0xF018181E, 0x26FFFFFF, 16));
        panel.setPadding(dp(ctx, 10), dp(ctx, 10), dp(ctx, 10), dp(ctx, 10));

        TextView selected = new TextView(ctx);
        selected.setTextColor(0xFFD8D5CD);
        selected.setTextSize(12.5f);
        selected.setPadding(dp(ctx, 4), 0, dp(ctx, 4), 0);
        Button toggle = editorButton(ctx, Lang.t(s, "Tampilkan", "Show"), false,
                v -> overlay.toggleSelectedVisibility());
        Button undo = editorButton(ctx, Lang.t(s, "Urungkan", "Undo"), false, v -> overlay.undoEdit());
        Runnable refresh = () -> {
            selected.setText(overlay.selectedLabel());
            toggle.setText(overlay.selectedShown()
                    ? Lang.t(s, "Sembunyikan", "Hide")
                    : Lang.t(s, "Tampilkan", "Show"));
            toggle.setEnabled(overlay.hasSelection());
            undo.setEnabled(overlay.canUndo());
        };

        LinearLayout row1 = new LinearLayout(ctx);
        row1.setOrientation(LinearLayout.HORIZONTAL);
        row1.setGravity(Gravity.CENTER_VERTICAL);
        Button done = editorButton(ctx, Lang.t(s, "Selesai", "Done"), true,
                v -> { if (onDone != null) onDone.run(); });
        Button standard = editorButton(ctx,
                Lang.t(s, "Preset standar", "Standard preset"), false,
                v -> { overlay.applyPreset(TouchOverlayView.PRESET_STANDAR); refresh.run(); });
        Button compact = editorButton(ctx,
                Lang.t(s, "Preset ringkas", "Compact preset"), false,
                v -> { overlay.applyPreset(TouchOverlayView.PRESET_RINGKAS); refresh.run(); });
        Button reset = editorButton(ctx, Lang.t(s, "Atur ulang", "Reset"), false,
                v -> { overlay.resetLayoutAll(); refresh.run(); });
        undo.setOnClickListener(v -> { overlay.undoEdit(); refresh.run(); });
        for (Button b : new Button[]{done, undo, standard, compact, reset}) {
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
            lp.leftMargin = dp(ctx, 4);
            lp.rightMargin = dp(ctx, 4);
            b.setLayoutParams(lp);
            row1.addView(b);
        }
        panel.addView(row1);

        LinearLayout row2 = new LinearLayout(ctx);
        row2.setOrientation(LinearLayout.HORIZONTAL);
        row2.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams row2Lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        row2Lp.topMargin = dp(ctx, 8);
        row2.setLayoutParams(row2Lp);
        selected.setLayoutParams(new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.5f));
        row2.addView(selected);
        toggle.setOnClickListener(v -> {
            overlay.toggleSelectedVisibility();
            refresh.run();
        });
        Button smaller = editorButton(ctx, Lang.t(s, "Ukuran −", "Size −"), false,
                v -> { overlay.resizeSelected(-10); refresh.run(); });
        Button bigger = editorButton(ctx, Lang.t(s, "Ukuran +", "Size +"), false,
                v -> { overlay.resizeSelected(10); refresh.run(); });
        Button globalDown = editorButton(ctx, Lang.t(s, "Global −", "Global −"), false,
                v -> { overlay.resizeGlobal(-5); refresh.run(); });
        Button globalUp = editorButton(ctx, "Global +", false,
                v -> { overlay.resizeGlobal(5); refresh.run(); });
        for (Button b : new Button[]{toggle, smaller, bigger, globalDown, globalUp}) {
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
            lp.leftMargin = dp(ctx, 4);
            lp.rightMargin = dp(ctx, 4);
            b.setLayoutParams(lp);
            row2.addView(b);
        }
        panel.addView(row2);

        overlay.setOnSelectionChanged(refresh);
        refresh.run();
        return panel;
    }

    private static Button baseButton(Context ctx, String text, View.OnClickListener onClick) {
        Button b = new Button(ctx);
        b.setText(text);
        b.setAllCaps(false);
        b.setGravity(Gravity.CENTER);
        int pad = dp(ctx, 14);
        b.setPadding(pad, dp(ctx, 10), pad, dp(ctx, 10));
        b.setLayoutParams(matchWidth(ctx, 10));
        b.setOnClickListener(onClick);
        return b;
    }

    private static Drawable buttonBg(Context ctx, int fill, int stroke,
                                     int disabledFill, int rippleColor) {
        StateListDrawable states = new StateListDrawable();
        states.addState(new int[]{-android.R.attr.state_enabled},
                rounded(ctx, disabledFill, 0, 12));
        states.addState(new int[]{}, rounded(ctx, fill, stroke, 12));
        return new RippleDrawable(ColorStateList.valueOf(rippleColor), states,
                rounded(ctx, 0xFFFFFFFF, 0, 12));
    }

    /**
     * Baris tombol sejajar sama lebar.  Margin antar tombol diatur di sini;
     * tombol di dalamnya tidak lagi selebar parent.
     */
    static LinearLayout buttonRow(Context ctx, Button... buttons) {
        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setLayoutParams(matchWidth(ctx, 10));
        for (int i = 0; i < buttons.length; i++) {
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 0) lp.leftMargin = dp(ctx, 10);
            buttons[i].setLayoutParams(lp);
            row.addView(buttons[i]);
        }
        return row;
    }

    // ── Baris switch ─────────────────────────────────────────────────────

    /** Baris pengaturan on/off: judul + keterangan kiri, switch kanan. */
    static final class SwitchRow {
        final View view;
        final Switch toggle;

        SwitchRow(View view, Switch toggle) {
            this.view = view;
            this.toggle = toggle;
        }

        boolean isChecked() {
            return toggle.isChecked();
        }
    }

    static SwitchRow switchRow(Context ctx, String title, String description, boolean checked) {
        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setLayoutParams(matchWidth(ctx, 4));
        row.setPadding(0, dp(ctx, 10), 0, dp(ctx, 10));
        row.setMinimumHeight(dp(ctx, 48));

        LinearLayout texts = new LinearLayout(ctx);
        texts.setOrientation(LinearLayout.VERTICAL);
        texts.setLayoutParams(new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        TextView t = new TextView(ctx);
        t.setText(title);
        t.setTextSize(15);
        t.setTextColor(TEXT);
        texts.addView(t);
        if (description != null && !description.isEmpty()) {
            TextView d = new TextView(ctx);
            d.setText(description);
            d.setTextSize(13);
            d.setTextColor(MUTED);
            d.setLineSpacing(0, 1.12f);
            LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            dlp.topMargin = dp(ctx, 2);
            dlp.rightMargin = dp(ctx, 12);
            d.setLayoutParams(dlp);
            texts.addView(d);
        }
        row.addView(texts);

        Switch sw = new Switch(ctx);
        sw.setChecked(checked);
        sw.setShowText(false);
        ColorStateList thumb = new ColorStateList(
                new int[][]{{android.R.attr.state_checked}, {}},
                new int[]{GOLD_BRIGHT, 0xFFC9CDD6});
        ColorStateList track = new ColorStateList(
                new int[][]{{android.R.attr.state_checked}, {}},
                new int[]{0xFF8E2B1F, 0xFF3A404D});
        sw.setThumbTintList(thumb);
        sw.setTrackTintList(track);
        row.addView(sw);

        // Ketuk di mana saja pada baris = toggle, bukan cuma di switch-nya.
        row.setOnClickListener(v -> sw.setChecked(!sw.isChecked()));
        return new SwitchRow(row, sw);
    }

    // ── Spinner ──────────────────────────────────────────────────────────

    static Spinner spinner(Context ctx, String[] items, int selected) {
        Spinner sp = new Spinner(ctx);
        ArrayAdapter<String> adapter = new ArrayAdapter<>(
                ctx, android.R.layout.simple_spinner_item, items);
        adapter.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        sp.setAdapter(adapter);
        if (selected >= 0 && selected < items.length) sp.setSelection(selected);
        sp.setBackground(rounded(ctx, SURFACE_2, BORDER, 10));
        sp.setPopupBackgroundDrawable(rounded(ctx, SURFACE_2, BORDER, 10));
        int pad = dp(ctx, 12);
        sp.setPadding(pad, dp(ctx, 10), pad, dp(ctx, 10));
        sp.setMinimumHeight(dp(ctx, 48));
        sp.setLayoutParams(matchWidth(ctx, 10));
        return sp;
    }

    // ── SeekBar ──────────────────────────────────────────────────────────

    interface SeekFormatter {
        String format(int value);
    }

    /** Label + nilai + slider dalam satu blok; nilai mengikuti slider. */
    static final class SeekRow {
        final View view;
        final SeekBar seek;

        SeekRow(View view, SeekBar seek) {
            this.view = view;
            this.seek = seek;
        }

        int value() {
            return seek.getProgress();
        }
    }

    static SeekRow seekRow(Context ctx, String title, int min, int max, int value,
                           SeekFormatter formatter) {
        LinearLayout box = new LinearLayout(ctx);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setLayoutParams(matchWidth(ctx, 6));

        LinearLayout head = new LinearLayout(ctx);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        TextView t = new TextView(ctx);
        t.setText(title);
        t.setTextSize(15);
        t.setTextColor(TEXT);
        t.setLayoutParams(new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        head.addView(t);
        TextView val = new TextView(ctx);
        val.setText(formatter.format(value));
        val.setTextSize(14);
        val.setTypeface(Typeface.DEFAULT_BOLD);
        val.setTextColor(GOLD_BRIGHT);
        head.addView(val);
        box.addView(head);

        SeekBar sb = seek(ctx, min, max, value);
        sb.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar s, int p, boolean fromUser) {
                val.setText(formatter.format(p));
            }

            @Override
            public void onStartTrackingTouch(SeekBar s) {}

            @Override
            public void onStopTrackingTouch(SeekBar s) {}
        });
        box.addView(sb);
        return new SeekRow(box, sb);
    }

    static SeekBar seek(Context ctx, int min, int max, int value) {
        SeekBar sb = new SeekBar(ctx);
        sb.setMin(min);
        sb.setMax(max);
        sb.setProgress(Math.max(min, Math.min(max, value)));
        sb.setProgressTintList(ColorStateList.valueOf(GOLD));
        sb.setThumbTintList(ColorStateList.valueOf(GOLD_BRIGHT));
        sb.setProgressBackgroundTintList(ColorStateList.valueOf(0xFF3A404D));
        sb.setLayoutParams(matchWidth(ctx, 2));
        return sb;
    }

    // ── Gamepad ──────────────────────────────────────────────────────────

    /**
     * Nama gamepad fisik pertama yang terhubung (Bluetooth/USB), atau null.
     * Perangkat virtual (id -1, mis. keyboard virtual) diabaikan.
     */
    static String connectedGamepadName(Context ctx) {
        InputManager im = (InputManager) ctx.getSystemService(Context.INPUT_SERVICE);
        if (im == null) return null;
        for (int id : im.getInputDeviceIds()) {
            if (id < 0) continue;
            InputDevice dev = im.getInputDevice(id);
            // Saringan yang sama dengan remap UI + native (pad_filter.h):
            // fingerprint/sensor/keyboard/virtual bukan gamepad.
            if (GamepadUi.isRealGamepad(dev)) {
                String name = dev.getName();
                return name == null || name.trim().isEmpty() ? "Gamepad" : name.trim();
            }
        }
        return null;
    }
}
