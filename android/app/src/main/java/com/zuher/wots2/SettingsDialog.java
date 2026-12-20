package com.zuher.wots2;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.graphics.Typeface;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;
import android.widget.Toast;

/**
 * Desain final: sheet melayang satu tema gelap arang + aksen merah,
 * minimalis. Grafis / Kontrol (submenu Tombol Layar + Gamepad) / Audio.
 * Menu Indonesia/English.
 */
public final class SettingsDialog {
    public interface Listener {
        void onSettingsChanged();
        default void onEditLayout() {}
        default void onExitGame() {}
        default boolean onEditLayoutSupported() { return false; }
        default boolean onExitSupported() { return false; }
        /** Preview transparansi langsung saat slider digeser. */
        default void onOpacityPreview(int opacity) {}
        default void onTouchPreview() {}
    }

    private SettingsDialog() {}

    private static String t(SettingsStore s, String id, String en) {
        return Lang.t(s, id, en);
    }

    /** Baris chip pilihan tunggal; mengembalikan holder indeks terpilih. */
    private static final class Chips {
        int selected;
        final LinearLayout view;
        Chips(Activity a, String[] labels, int sel) {
            selected = sel;
            view = new LinearLayout(a);
            view.setOrientation(LinearLayout.HORIZONTAL);
            view.setLayoutParams(Ui.matchWidth(a, 8));
            Button[] btns = new Button[labels.length];
            for (int i = 0; i < labels.length; i++) {
                final int idx = i;
                Button b = new Button(a);
                b.setText(labels[i]);
                b.setAllCaps(false);
                b.setTextSize(13);
                b.setMinHeight(Ui.dp(a, 48));
                b.setPadding(Ui.dp(a, 4), 0, Ui.dp(a, 4), 0);
                LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                        0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
                if (i > 0) lp.leftMargin = Ui.dp(a, 6);
                b.setLayoutParams(lp);
                b.setOnClickListener(v -> { selected = idx; paint(btns); });
                btns[i] = b;
                view.addView(b);
            }
            paint(btns);
        }
        private void paint(Button[] btns) {
            for (int i = 0; i < btns.length; i++) {
                boolean on = i == selected;
                btns[i].setTextColor(on ? 0xFFFFFFFF : Ui.TEXT);
                btns[i].setTypeface(on ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
                btns[i].setBackground(Ui.rounded(btns[i].getContext(),
                        on ? Ui.GOLD : Ui.SURFACE_2, on ? 0 : Ui.BORDER, 999));
            }
        }
    }

    private static Button navRow(Activity a, String title, String value,
                                 View.OnClickListener onClick) {
        Button b = Ui.secondaryButton(a, value == null ? title + "  ›"
                : title + "   ·   " + value + "  ›", onClick);
        b.setGravity(Gravity.CENTER_VERTICAL | Gravity.START);
        b.setLayoutParams(Ui.matchWidth(a, 8));
        return b;
    }

    public static AlertDialog show(Activity activity, SettingsStore s, Listener listener) {
        LinearLayout root = new LinearLayout(activity);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Ui.BG);
        int pad = Ui.dp(activity, 18);
        root.setPadding(pad, Ui.dp(activity, 8), pad, Ui.dp(activity, 10));
        final AlertDialog[] dialogRef = new AlertDialog[1];

        // Umum (hanya dalam game): jeda atau tetap jalan saat panel
        // pengaturan/editor terbuka. Bahasa tidak di sini — hanya di
        // menu launcher.
        final Chips pauseChips;
        if (listener != null && listener.onExitSupported()) {
            root.addView(Ui.header(activity, t(s, "UMUM", "GENERAL")));
            LinearLayout umum = Ui.card(activity);
            umum.addView(Ui.label(activity,
                    t(s, "Saat pengaturan dibuka", "When settings open")));
            pauseChips = new Chips(activity, new String[]{
                    t(s, "Jeda game", "Pause game"),
                    t(s, "Tetap jalan", "Keep running")},
                    s.pauseOnSettings ? 0 : 1);
            umum.addView(pauseChips.view);
            root.addView(umum);
        } else {
            pauseChips = null;
        }

        // Grafis
        root.addView(Ui.header(activity, t(s, "GRAFIS", "GRAPHICS")));
        LinearLayout grafis = Ui.card(activity);
        grafis.addView(Ui.label(activity, t(s, "Resolusi", "Resolution")));
        Chips res = new Chips(activity, SettingsStore.RES_LABELS, s.resIndex);
        grafis.addView(res.view);
        Ui.SwitchRow drs = Ui.switchRow(activity,
                t(s, "Resolusi dinamis (DRS)", "Dynamic resolution (DRS)"), null, s.drs);
        grafis.addView(drs.view);
        Ui.SwitchRow drsIndicator = Ui.switchRow(activity,
                t(s, "Indikator DRS", "DRS indicator"), null, s.drsIndicator);
        drsIndicator.view.setPadding(Ui.dp(activity, 18), 0, 0, 0);
        grafis.addView(drsIndicator.view);
        grafis.addView(Ui.label(activity, t(s, "Target FPS", "Frame rate")));
        Chips fps = new Chips(activity, new String[]{"30", "60"}, s.fps >= 60 ? 1 : 0);
        grafis.addView(fps.view);
        Ui.SwitchRow fpsOverlay = Ui.switchRow(activity,
                t(s, "Tampilkan FPS", "Show FPS"), null, s.fpsOverlay);
        grafis.addView(fpsOverlay.view);
        Ui.SwitchRow wide = Ui.switchRow(activity, t(s, "Layar lebar", "Widescreen"), null, s.widescreen);
        grafis.addView(wide.view);
        root.addView(grafis);

        // Kontrol
        root.addView(Ui.header(activity, t(s, "KONTROL", "CONTROLS")));
        LinearLayout kontrol = Ui.card(activity);
        kontrol.addView(navRow(activity, t(s, "Tombol layar", "On-screen buttons"),
                s.touchEnabled ? t(s, "Aktif", "On") : t(s, "Mati", "Off"),
                v -> showTouch(activity, s, listener, dialogRef[0])));
        String padName = Ui.connectedGamepadName(activity);
        kontrol.addView(navRow(activity, "Gamepad",
                padName != null ? padName : t(s, "Tidak terdeteksi", "Not detected"),
                v -> GamepadUi.show(activity, s)));
        root.addView(kontrol);

        // Audio
        root.addView(Ui.header(activity, "AUDIO"));
        LinearLayout audio = Ui.card(activity);
        Ui.SeekRow volume = Ui.seekRow(activity, "Volume", 0, 100, s.volume, v -> v + "%");
        audio.addView(volume.view);
        root.addView(audio);

        ScrollView scroll = new ScrollView(activity);
        scroll.setBackgroundColor(Ui.BG);
        scroll.addView(root);

        AlertDialog.Builder builder = new AlertDialog.Builder(activity)
                .setTitle(t(s, "Pengaturan", "Settings"))
                .setView(scroll)
                .setPositiveButton(t(s, "Simpan & terapkan", "Save & apply"), (d, w) -> {
                    if (pauseChips != null)
                        s.pauseOnSettings = pauseChips.selected == 0;
                    s.resIndex = res.selected;
                    s.fps = fps.selected == 1 ? 60 : 30;
                    s.fpsOverlay = fpsOverlay.isChecked();
                    s.drs = drs.isChecked();
                    s.drsIndicator = drsIndicator.isChecked();
                    s.widescreen = wide.isChecked();
                    s.volume = volume.value();
                    s.save();
                    s.applyLive();
                    if (listener != null) listener.onSettingsChanged();
                })
                .setNegativeButton(t(s, "Batal", "Cancel"), null);
        if (listener != null && listener.onExitSupported()) {
            builder.setNeutralButton(t(s, "Keluar dari game", "Exit game"),
                    (d, w) -> listener.onExitGame());
        }
        AlertDialog dialog = builder.create();
        dialogRef[0] = dialog;
        showSheet(activity, dialog);
        return dialog;
    }

    /** Submenu Tombol Layar ala emulator. */
    private static void showTouch(Activity a, SettingsStore s, Listener listener,
                                  AlertDialog parent) {
        LinearLayout root = new LinearLayout(a);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Ui.BG);
        int pad = Ui.dp(a, 18);
        root.setPadding(pad, Ui.dp(a, 8), pad, Ui.dp(a, 10));
        LinearLayout card = Ui.card(a);

        Ui.SwitchRow enabled = Ui.switchRow(a,
                t(s, "Tampilkan tombol", "Show buttons"), null, s.touchEnabled);
        card.addView(enabled.view);

        Ui.SeekRow opacity = Ui.seekRow(a, t(s, "Transparansi", "Transparency"),
                10, 100, s.opacity, v -> v + "%");
        card.addView(opacity.view);
        LinearLayout prev = new LinearLayout(a);
        prev.setOrientation(LinearLayout.HORIZONTAL);
        prev.setGravity(Gravity.CENTER);
        prev.setLayoutParams(Ui.matchWidth(a, 8));
        TextView[] dots = new TextView[3];
        String[] glyphs = {"△", "○", "✚"};
        for (int i = 0; i < 3; i++) {
            TextView d = new TextView(a);
            d.setText(glyphs[i]);
            d.setTextSize(20);
            d.setTextColor(0xFFFFFFFF);
            d.setGravity(Gravity.CENTER);
            d.setBackground(Ui.rounded(a, 0xFF1C1C22, Ui.BORDER, 999));
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    Ui.dp(a, 48), Ui.dp(a, 48));
            if (i > 0) lp.leftMargin = Ui.dp(a, 12);
            d.setLayoutParams(lp);
            dots[i] = d;
            prev.addView(d);
        }
        Runnable paintPrev = () -> {
            float f = opacity.value() / 100f;
            dots[0].setAlpha(Math.max(0.1f, f));
            dots[1].setAlpha(Math.max(0.1f, Math.min(1f, f + 0.3f)));
            dots[2].setAlpha(1f);
        };
        paintPrev.run();
        opacity.seek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar sb, int p, boolean fromUser) {
                paintPrev.run();
                if (listener != null) listener.onOpacityPreview(p);
            }
            @Override public void onStartTrackingTouch(SeekBar sb) {}
            @Override public void onStopTrackingTouch(SeekBar sb) {}
        });
        card.addView(prev);

        Ui.SwitchRow gear = Ui.switchRow(a, t(s, "Tampilkan gear", "Show gear"),
                null, s.gearVisible);
        card.addView(gear.view);

        final AlertDialog[] ref = new AlertDialog[1];
        Button edit = Ui.secondaryButton(a,
                t(s, "Atur tata letak", "Edit layout"), v -> {
                    // Simpan toggle yang sedang terlihat sebelum editor dibuka.
                    s.touchEnabled = enabled.isChecked();
                    s.opacity = opacity.value();
                    s.gearVisible = gear.isChecked();
                    s.save();
                    if (ref[0] != null) ref[0].dismiss();
                    if (parent != null) parent.dismiss();
                    if (listener != null && listener.onEditLayoutSupported()) {
                        listener.onEditLayout();
                    } else {
                        showLayoutEditor(a, s, listener);
                    }
                });
        edit.setLayoutParams(Ui.matchWidth(a, 8));
        card.addView(edit);

        card.addView(Ui.label(a, "Preset"));
        card.addView(Ui.buttonRow(a,
                Ui.secondaryButton(a, t(s, "Standar", "Standard"), v -> {
                    s.gearVisible = gear.isChecked();
                    new TouchOverlayView(a, s).applyPreset(TouchOverlayView.PRESET_STANDAR);
                    if (listener != null) listener.onSettingsChanged();
                }),
                Ui.secondaryButton(a, t(s, "Ringkas", "Compact"), v -> {
                    s.gearVisible = gear.isChecked();
                    new TouchOverlayView(a, s).applyPreset(TouchOverlayView.PRESET_RINGKAS);
                    if (listener != null) listener.onSettingsChanged();
                })));
        Button reset = Ui.secondaryButton(a, t(s, "Reset tata letak", "Reset layout"), v -> {
            new TouchOverlayView(a, s).resetLayoutAll();
            if (listener != null) listener.onSettingsChanged();
            Toast.makeText(a, t(s, "Tata letak direset.", "Layout reset."),
                    Toast.LENGTH_SHORT).show();
        });
        reset.setLayoutParams(Ui.matchWidth(a, 2));
        card.addView(reset);
        root.addView(card);

        ScrollView scroll = new ScrollView(a);
        scroll.setBackgroundColor(Ui.BG);
        scroll.addView(root);
        AlertDialog dialog = new AlertDialog.Builder(a)
                .setTitle(t(s, "Tombol Layar", "On-screen Buttons"))
                .setView(scroll)
                .setPositiveButton(t(s, "Simpan", "Save"), (d, w) -> {
                    s.touchEnabled = enabled.isChecked();
                    s.opacity = opacity.value();
                    s.gearVisible = gear.isChecked();
                    s.save();
                    if (listener != null) listener.onSettingsChanged();
                })
                .setNegativeButton(t(s, "Batal", "Cancel"), (d, w) -> {
                    if (listener != null) listener.onOpacityPreview(s.opacity);
                })
                .create();
        ref[0] = dialog;
        showSheet(a, dialog);
    }

    /** Editor tata letak layar penuh (dari launcher). */
    private static void showLayoutEditor(Activity a, SettingsStore s, Listener listener) {
        FrameLayout root = new FrameLayout(a);
        root.setBackgroundColor(0xFF141418);
        TouchOverlayView overlay = new TouchOverlayView(a, s);
        overlay.setEditMode(true);
        root.addView(overlay, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        // Panel editor kecil dua baris di tengah atas, sama persis
        // editor in-game (mockup final).
        final AlertDialog[] ref = new AlertDialog[1];
        LinearLayout panel = Ui.editorPanel(a, s, overlay, () -> {
            if (ref[0] != null) ref[0].dismiss();
            if (listener != null) listener.onSettingsChanged();
        });
        int screenPx = a.getResources().getDisplayMetrics().widthPixels;
        int width = Math.min(Ui.dp(a, 560), (int) (screenPx * 0.72f));
        FrameLayout.LayoutParams panelLp = new FrameLayout.LayoutParams(
                width, FrameLayout.LayoutParams.WRAP_CONTENT);
        panelLp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
        panelLp.topMargin = Ui.dp(a, 38);
        root.addView(panel, panelLp);

        AlertDialog dialog = new AlertDialog.Builder(a)
                .setView(root)
                .setOnDismissListener(d -> {
                    if (listener != null) listener.onSettingsChanged();
                })
                .create();
        ref[0] = dialog;
        dialog.show();
        if (dialog.getWindow() != null) {
            dialog.getWindow().setLayout(
                    WindowManager.LayoutParams.MATCH_PARENT,
                    WindowManager.LayoutParams.MATCH_PARENT);
            dialog.getWindow().setBackgroundDrawable(Ui.rounded(a, Ui.BG, 0, 0));
        }
    }

    /** Tentang: versi aplikasi + log. */
    public static void showAbout(Activity a, SettingsStore s) {
        LinearLayout root = new LinearLayout(a);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Ui.BG);
        int pad = Ui.dp(a, 18);
        root.setPadding(pad, Ui.dp(a, 8), pad, Ui.dp(a, 10));
        LinearLayout card = Ui.card(a);
        String version = "1.1";
        try {
            version = a.getPackageManager()
                    .getPackageInfo(a.getPackageName(), 0).versionName;
        } catch (Exception ignored) {
        }
        card.addView(Ui.body(a, t(s, "Versi aplikasi", "App version")
                + "   ·   " + version));
        Button logs = Ui.secondaryButton(a, "Log",
                v -> a.startActivity(new Intent(a, LogsActivity.class)));
        logs.setLayoutParams(Ui.matchWidth(a, 2));
        card.addView(logs);
        root.addView(card);

        AlertDialog dialog = new AlertDialog.Builder(a)
                .setTitle(t(s, "Tentang", "About"))
                .setView(root)
                .setNegativeButton(t(s, "Tutup", "Close"), null)
                .create();
        showSheet(a, dialog);
    }

    private static void showSheet(Activity a, AlertDialog dialog) {
        dialog.show();
        if (dialog.getWindow() != null) {
            int screenPx = a.getResources().getDisplayMetrics().widthPixels;
            int width = Math.min(Ui.dp(a, 560), (int) (screenPx * 0.92f));
            dialog.getWindow().setLayout(width, WindowManager.LayoutParams.WRAP_CONTENT);
            dialog.getWindow().setBackgroundDrawable(Ui.rounded(a, Ui.BG, Ui.BORDER, 18));
            dialog.getWindow().setDimAmount(0.45f);
            dialog.getWindow().setGravity(Gravity.CENTER);
        }
    }

}
