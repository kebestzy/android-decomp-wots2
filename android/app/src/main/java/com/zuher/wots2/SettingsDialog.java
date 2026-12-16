package com.zuher.wots2;

import android.app.Activity;
import android.app.AlertDialog;
import android.view.View;
import android.view.WindowManager;
import android.widget.AdapterView;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Spinner;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;

/**
 * Menu pengaturan (tombol gir).  Dialog yang sama di launcher dan di dalam
 * game; di dalam game ia tampil di atas permukaan SDL dan perubahan berlaku
 * langsung (sisi native menerapkannya di thread game pada poll pad berikut).
 *
 * Beta 1: berkelompok jelas — Grafis &amp; Performa, Kontrol, Audio,
 * Save &amp; Info, Diagnostik — memakai design system {@link Ui}.
 */
public final class SettingsDialog {
    public interface Listener {
        void onSettingsChanged();
        default void onEditLayout() {}
        default void onExitGame() {}
        default boolean onEditLayoutSupported() { return false; }
        default boolean onExitSupported() { return false; }
    }

    private SettingsDialog() {}

    /** Nilai debugMapTile per posisi spinner Diagnostik. */
    private static final int[] MAP_TILE_VALUES = {0, 16, 32, 64};

    public static void show(Activity activity, SettingsStore s, Listener listener) {
        LinearLayout root = new LinearLayout(activity);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Ui.BG);
        int pad = Ui.dp(activity, 18);
        root.setPadding(pad, Ui.dp(activity, 6), pad, Ui.dp(activity, 10));

        // Diisi setelah dialog dibuat; tombol Edit layout membutuhkannya
        // untuk menutup dialog sebelum editor dibuka.
        final AlertDialog[] dialogRef = new AlertDialog[1];

        // ── Grafis & Performa ────────────────────────────────────────────
        root.addView(Ui.header(activity, "GRAFIS & PERFORMA"));
        LinearLayout grafis = Ui.card(activity);
        grafis.addView(Ui.label(activity, "Resolusi internal"));
        grafis.addView(Ui.caption(activity,
                "Multiplier dari 448 baris native PS2. Makin tinggi makin tajam, "
                        + "makin berat di GPU."));
        Spinner res = Ui.spinner(activity, SettingsStore.RES_LABELS, s.resIndex);
        grafis.addView(res);
        grafis.addView(Ui.label(activity, "Target FPS"));
        Spinner fps = Ui.spinner(activity,
                new String[]{"30 FPS (native, paling stabil di SD680)",
                        "60 FPS (interpolasi, lebih berat)"},
                s.fps >= 60 ? 1 : 0);
        grafis.addView(fps);

        Ui.SwitchRow drs = Ui.switchRow(activity, "Resolusi dinamis (DRS)",
                "Turun sesaat mengikuti tangga resolusi kalau frame mulai berat, "
                        + "naik lagi saat ringan. Resolusi tetap (DRS mati) lebih tajam.",
                s.drs);
        grafis.addView(drs.view);
        Ui.SwitchRow drsIndicator = Ui.switchRow(activity, "Indikator DRS",
                "Tampilkan chip kecil di layar setiap DRS mengubah resolusi.",
                s.drsIndicator);
        grafis.addView(drsIndicator.view);
        TextView drsWarning = Ui.warning(activity,
                "⚠ Resolusi 1,0× + DRS nyala: tidak ada ruang turun — 1,0× adalah "
                        + "lantai tangga, jadi DRS tidak akan menurunkan resolusi. "
                        + "Naikkan resolusi (mis. 1,25×) kalau mau DRS bekerja.");
        grafis.addView(drsWarning);
        Runnable updateDrsWarning = () -> drsWarning.setVisibility(
                drs.isChecked() && res.getSelectedItemPosition() == 0
                        ? View.VISIBLE : View.GONE);
        drs.toggle.setOnCheckedChangeListener((b, checked) -> updateDrsWarning.run());
        res.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int pos, long id) {
                updateDrsWarning.run();
            }

            @Override
            public void onNothingSelected(AdapterView<?> parent) {}
        });
        updateDrsWarning.run();

        Ui.SwitchRow wide = Ui.switchRow(activity, "Widescreen",
                "Buka pandangan ke samping mengikuti layar lebar.", s.widescreen);
        grafis.addView(wide.view);
        Ui.SwitchRow lighting = Ui.switchRow(activity, "Modern lighting (eksperimental)",
                "Bayangan matahari, AO, dan bloom. Berat di SD680.", s.lighting);
        grafis.addView(lighting.view);
        Ui.SwitchRow mipmap = Ui.switchRow(activity, "Mipmap tekstur 3D",
                "Lebih ringan di GPU; tekstur jauh terlihat lebih halus.", s.mipmap);
        grafis.addView(mipmap.view);
        Ui.SwitchRow fpsOverlay = Ui.switchRow(activity, "Tampilkan FPS di layar",
                "Angka FPS kecil di pojok layar saat bermain.", s.fpsOverlay);
        grafis.addView(fpsOverlay.view);
        root.addView(grafis);

        // ── Kontrol ──────────────────────────────────────────────────────
        root.addView(Ui.header(activity, "KONTROL"));
        LinearLayout kontrol = Ui.card(activity);
        kontrol.addView(Ui.label(activity, "Mode kamera"));
        Spinner camera = Ui.spinner(activity,
                new String[]{"Stick kanan virtual", "Swipe layar (geser area kosong)"},
                s.cameraMode);
        kontrol.addView(camera);
        kontrol.addView(Ui.label(activity, "Kontrol kiri"));
        Spinner left = Ui.spinner(activity,
                new String[]{"Analog stick kiri", "D-Pad digital"}, s.leftMode);
        kontrol.addView(left);

        Ui.SwitchRow sticky = Ui.switchRow(activity, "Sticky stick",
                "Stick mengikuti jari yang bergerak.", s.stickyStick);
        kontrol.addView(sticky.view);
        Ui.SwitchRow extra = Ui.switchRow(activity, "Tombol ekstra",
                "Tampilkan L2/R2/Select/L3/R3 di overlay touch.", s.extraButtons);
        kontrol.addView(extra.view);
        Ui.SwitchRow touchHaptic = Ui.switchRow(activity, "Getaran tombol touch",
                "Getar ringan setiap tombol touch ditekan.", s.touchHaptic);
        kontrol.addView(touchHaptic.view);

        Ui.SeekRow deadzone = Ui.seekRow(activity, "Deadzone stick",
                0, 40, s.stickDeadzone, v -> v + "%");
        kontrol.addView(deadzone.view);
        kontrol.addView(Ui.caption(activity,
                "Area tengah stick yang diabaikan. Naikkan kalau karakter/kamera "
                        + "bergerak sendiri."));
        Ui.SeekRow opacity = Ui.seekRow(activity, "Opacity tombol",
                10, 100, s.opacity, v -> v + "%");
        kontrol.addView(opacity.view);
        Ui.SeekRow scale = Ui.seekRow(activity, "Ukuran tombol",
                70, 160, s.touchScale, v -> v + "%");
        kontrol.addView(scale.view);

        Ui.SwitchRow hideTouch = Ui.switchRow(activity,
                "Sembunyikan kontrol touch saat gamepad terhubung",
                "Overlay touch disembunyikan selama gamepad Bluetooth/USB aktif.",
                s.hideTouchOnPad);
        kontrol.addView(hideTouch.view);

        kontrol.addView(Ui.divider(activity));
        String padName = Ui.connectedGamepadName(activity);
        TextView padStatus = Ui.body(activity, padName != null
                ? "● Gamepad terhubung: " + padName
                : "Gamepad: tidak terdeteksi. Hubungkan lewat Bluetooth atau USB-OTG, "
                        + "lalu buka lagi menu ini.");
        padStatus.setTextColor(padName != null ? Ui.SUCCESS : Ui.MUTED);
        kontrol.addView(padStatus);
        Button remap = Ui.secondaryButton(activity, "Remapping gamepad", v ->
                GamepadUi.show(activity, s));
        remap.setLayoutParams(Ui.matchWidth(activity, 10));
        kontrol.addView(remap);

        if (listener != null && listener.onEditLayoutSupported()) {
            Button edit = Ui.secondaryButton(activity, "Edit posisi tombol (drag)", v -> {
                // Dialog harus tertutup dulu: editor layout ada di belakangnya
                // dan tidak bisa disentuh selama dialog terbuka.
                if (dialogRef[0] != null) dialogRef[0].dismiss();
                listener.onEditLayout();
            });
            edit.setLayoutParams(Ui.matchWidth(activity, 10));
            kontrol.addView(edit);
        }
        Button resetLayout = Ui.secondaryButton(activity,
                "Reset posisi tombol ke default", v -> {
                    s.resetLayout();
                    if (listener != null) listener.onSettingsChanged();
                    Toast.makeText(activity, "Posisi tombol direset ke default.",
                            Toast.LENGTH_SHORT).show();
                });
        resetLayout.setLayoutParams(Ui.matchWidth(activity, 2));
        kontrol.addView(resetLayout);
        root.addView(kontrol);

        // ── Audio ────────────────────────────────────────────────────────
        root.addView(Ui.header(activity, "AUDIO"));
        LinearLayout audio = Ui.card(activity);
        Ui.SeekRow volume = Ui.seekRow(activity, "Volume master",
                0, 100, s.volume, v -> v + "%");
        audio.addView(volume.view);
        Ui.SwitchRow vibration = Ui.switchRow(activity, "Getaran HP",
                "Vibrator HP untuk efek getaran game.", s.vibration);
        audio.addView(vibration.view);
        audio.addView(Ui.label(activity, "Rumble gamepad"));
        Spinner rumble = Ui.spinner(activity,
                new String[]{"Mati", "Gamepad", "HP (vibrator)"}, s.rumblePad);
        audio.addView(rumble);
        audio.addView(Ui.caption(activity,
                "Ke mana getaran game dikirim saat memakai gamepad."));
        root.addView(audio);

        // ── Save & Info ──────────────────────────────────────────────────
        root.addView(Ui.header(activity, "SAVE & INFO"));
        LinearLayout info = Ui.card(activity);
        File card = new File(activity.getFilesDir(), "wots2_card");
        TextView infoText = Ui.caption(activity,
                "Save game (format memory card PS2 asli) tersimpan di:\n"
                        + card.getAbsolutePath()
                        + "\n\nBackup slot, ekspor, dan impor save ada di launcher "
                        + "(Save & Backup dan seksi Lanjutan). "
                        + "Movie opening/ending di-skip di build ini (belum ada decoder).");
        infoText.setLayoutParams(Ui.matchWidth(activity, 2));
        info.addView(infoText);
        root.addView(info);

        // ── Diagnostik ───────────────────────────────────────────────────
        root.addView(Ui.header(activity, "DIAGNOSTIK"));
        LinearLayout diag = Ui.card(activity);
        diag.addView(Ui.caption(activity,
                "Untuk uji A/B performa. Perubahan di seksi ini berlaku mulai "
                        + "start game berikutnya, bukan langsung."));
        Ui.SwitchRow debugNoCull = Ui.switchRow(activity, "Matikan culling map (debug)",
                "Gambar semua batch map tanpa penyaringan jarak pandang.",
                s.debugNoCull);
        diag.addView(debugNoCull.view);
        diag.addView(Ui.label(activity, "Ukuran tile batch map (debug)"));
        Spinner mapTile = Ui.spinner(activity,
                new String[]{"Default (32)", "16", "32", "64"},
                mapTileIndex(s.debugMapTile));
        diag.addView(mapTile);
        Ui.SwitchRow debugNoBlendOff = Ui.switchRow(activity, "Matikan blend-off opaque (debug)",
                "A/B Beta 2: kembalikan blend+discard untuk semua draw opaque.",
                s.debugNoBlendOff);
        diag.addView(debugNoBlendOff.view);
        Ui.SwitchRow debugNoTexBudget = Ui.switchRow(activity, "Matikan budget tekstur (debug)",
                "A/B Beta 3: ekspansi tekstur besar langsung semua, tanpa antrean anti-stall.",
                s.debugNoTexBudget);
        diag.addView(debugNoTexBudget.view);
        Ui.SwitchRow debugNoPresentQuad = Ui.switchRow(activity, "Present blit lama (debug)",
                "A/B Beta 4: tampilkan frame pakai glBlitFramebuffer lama, bukan quad present.",
                s.debugNoPresentQuad);
        diag.addView(debugNoPresentQuad.view);
        root.addView(diag);

        ScrollView scroll = new ScrollView(activity);
        scroll.setBackgroundColor(Ui.BG);
        scroll.addView(root);

        AlertDialog.Builder builder = new AlertDialog.Builder(activity)
                .setTitle("Pengaturan")
                .setView(scroll)
                .setPositiveButton("Simpan & terapkan", (d, w) -> {
                    s.resIndex = res.getSelectedItemPosition();
                    s.fps = fps.getSelectedItemPosition() == 1 ? 60 : 30;
                    s.drs = drs.isChecked();
                    s.drsIndicator = drsIndicator.isChecked();
                    s.widescreen = wide.isChecked();
                    s.lighting = lighting.isChecked();
                    s.mipmap = mipmap.isChecked();
                    s.fpsOverlay = fpsOverlay.isChecked();
                    s.cameraMode = camera.getSelectedItemPosition();
                    s.leftMode = left.getSelectedItemPosition();
                    s.stickyStick = sticky.isChecked();
                    s.extraButtons = extra.isChecked();
                    s.touchHaptic = touchHaptic.isChecked();
                    s.stickDeadzone = deadzone.value();
                    s.opacity = opacity.value();
                    s.touchScale = scale.value();
                    s.hideTouchOnPad = hideTouch.isChecked();
                    s.volume = volume.value();
                    s.vibration = vibration.isChecked();
                    s.rumblePad = rumble.getSelectedItemPosition();
                    s.debugNoCull = debugNoCull.isChecked();
                    s.debugMapTile = MAP_TILE_VALUES[mapTile.getSelectedItemPosition()];
                    s.debugNoBlendOff = debugNoBlendOff.isChecked();
                    s.debugNoTexBudget = debugNoTexBudget.isChecked();
                    s.debugNoPresentQuad = debugNoPresentQuad.isChecked();
                    s.save();
                    s.applyLive();
                    if (listener != null) listener.onSettingsChanged();
                })
                .setNegativeButton("Batal", null);
        if (listener != null && listener.onExitSupported()) {
            builder.setNeutralButton("Keluar dari game", (d, w) -> listener.onExitGame());
        }
        AlertDialog dialog = builder.create();
        dialogRef[0] = dialog;
        dialog.show();
        if (dialog.getWindow() != null) {
            int screenPx = activity.getResources().getDisplayMetrics().widthPixels;
            int width = Math.min(Ui.dp(activity, 680), (int) (screenPx * 0.94f));
            dialog.getWindow().setLayout(width, WindowManager.LayoutParams.WRAP_CONTENT);
            dialog.getWindow().setBackgroundDrawable(
                    Ui.rounded(activity, Ui.BG, Ui.BORDER, 16));
        }
    }

    private static int mapTileIndex(int value) {
        for (int i = 0; i < MAP_TILE_VALUES.length; i++) {
            if (MAP_TILE_VALUES[i] == value) return i;
        }
        return 0;
    }
}
