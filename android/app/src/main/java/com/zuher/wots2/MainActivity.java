package com.zuher.wots2;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.channels.FileChannel;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

/**
 * Launcher dua state (Beta 4, rancangan §4):
 *  - belum ada ISO: satu CTA dominan Lang.t(settings, "Pilih ISO game…", "Choose game ISO…");
 *  - ISO siap: tombol MAIN dominan, status ringkas, Pengaturan dan
 *    Save &amp; Backup sejajar, sisanya di seksi Lanjutan dengan tombol
 *    destruktif terpisah visual.
 * Ekstrak ISO sekali ke storage app, lalu MAIN.  Juga Logs, pengaturan,
 * ekspor/impor save, dan slot backup.
 */
public final class MainActivity extends Activity {
    private static final int REQ_ISO = 1001;
    private static final int REQ_EXPORT_SAVE = 1002;
    private static final int REQ_IMPORT_SAVE = 1003;

    private SettingsStore settings;
    private View emptySection;
    private View readySection;
    private Button playButton;
    private TextView readyStatus;
    private TextView settingsSummary;
    private AlertDialog backupDialog;
    private final Handler handler = new Handler(Looper.getMainLooper());

    private void setLanguage(int lang) {
        if (settings.language == lang) return;
        settings.language = lang;
        settings.save();
        recreate();
    }

    static File gameDir(Activity a) {
        return new File(a.getFilesDir(), "game");
    }

    static boolean gameReady(Activity a) {
        File dir = gameDir(a);
        return new File(dir, "SLUS_208.93").isFile() && new File(dir, "VOLUME.DAT").isFile();
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        settings = new SettingsStore(this);
        settings.writeNativeFile();
        NativeBridge.setContext(this);

        // Kolom tengah dibatasi lebarnya supaya tidak melebar penuh di
        // landscape; di layar sempit ia selebar layar.
        LinearLayout column = new LinearLayout(this);
        column.setOrientation(LinearLayout.VERTICAL);
        int screenDp = (int) (getResources().getDisplayMetrics().widthPixels
                / getResources().getDisplayMetrics().density);
        int columnDp = Math.min(screenDp - 32, 720);
        LinearLayout.LayoutParams columnLp = new LinearLayout.LayoutParams(
                Ui.dp(this, Math.max(columnDp, 280)),
                LinearLayout.LayoutParams.WRAP_CONTENT);
        columnLp.gravity = Gravity.CENTER_HORIZONTAL;
        column.setLayoutParams(columnLp);
        column.setPadding(0, Ui.dp(this, 24), 0, Ui.dp(this, 24));

        // ── Kepala ──
        TextView overline = Ui.overline(this, "WAY OF THE SAMURAI 2");
        overline.setLayoutParams(Ui.matchWidth(this, 4));
        column.addView(overline);
        TextView title = Ui.title(this, "WOTS2");
        title.setLayoutParams(Ui.matchWidth(this, 6));
        column.addView(title);
        column.addView(Ui.caption(this, Lang.t(settings,
                "Butuh ISO PS2 NTSC-U milikmu sendiri (SLUS-208.93).",
                "Requires your own PS2 NTSC-U ISO (SLUS-208.93).")));

        // ── State 1: belum ada ISO ──
        emptySection = buildEmptySection();
        column.addView(emptySection);

        // ── State 2: ISO siap ──
        readySection = buildReadySection();
        column.addView(readySection);

        // ── Pengaturan + Save & Backup sejajar ──
        column.addView(Ui.buttonRow(this,
                Ui.secondaryButton(this, Lang.t(settings, "Pengaturan", "Settings"), v ->
                        SettingsDialog.show(this, settings, () -> refreshStatus())),
                Ui.secondaryButton(this, "Save & Backup", v -> showSaveBackups())));

        // Bahasa / Language (Beta 7)
        column.addView(Ui.buttonRow(this,
                Ui.secondaryButton(this, "Indonesia", v -> setLanguage(0)),
                Ui.secondaryButton(this, "English", v -> setLanguage(1))));
        Button aboutBtn = Ui.secondaryButton(this,
                Lang.t(settings, "Tentang", "About"),
                v -> SettingsDialog.showAbout(this, settings));
        aboutBtn.setLayoutParams(Ui.matchWidth(this, 10));
        column.addView(aboutBtn);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(Gravity.CENTER_HORIZONTAL);
        root.setBackgroundColor(Ui.BG);
        root.addView(column);

        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Ui.BG);
        scroll.setFillViewport(true);
        scroll.addView(root);
        setContentView(scroll);
        refreshStatus();
    }

    private View buildEmptySection() {
        LinearLayout card = Ui.card(this);
        TextView step = Ui.label(this, Lang.t(settings, "Siapkan data game", "Prepare game data"));
        step.setTypeface(Typeface.DEFAULT_BOLD);
        step.setTextSize(17);
        card.addView(step);
        card.addView(Ui.caption(this,
Lang.t(settings,
                        "Pilih file ISO sekali saja; isinya diekstrak otomatis.",
                        "Choose the ISO once; it is extracted automatically.")));
        Button pick = Ui.primaryButton(this, Lang.t(settings, "Pilih ISO game…", "Choose game ISO…"), v -> pickIso());
        pick.setLayoutParams(Ui.matchWidth(this, 2));
        card.addView(pick);
        return card;
    }

    private View buildReadySection() {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setLayoutParams(Ui.matchWidth(this, 0));

        readyStatus = Ui.body(this, "");
        readyStatus.setLayoutParams(Ui.matchWidth(this, 10));
        box.addView(readyStatus);

        playButton = Ui.primaryButton(this, Lang.t(settings, "▶  MAIN", "▶  PLAY"), v -> play());
        playButton.setTextSize(24);
        playButton.setMinHeight(Ui.dp(this, 76));
        playButton.setLayoutParams(Ui.matchWidth(this, 10));
        box.addView(playButton);

        settingsSummary = Ui.caption(this, "");
        settingsSummary.setGravity(Gravity.CENTER);
        settingsSummary.setLayoutParams(Ui.matchWidth(this, 12));
        box.addView(settingsSummary);
        return box;
    }

    @Override
    protected void onResume() {
        super.onResume();
        // The game runs in a separate ":game" process and may have changed
        // settings (gear menu) while we were paused; our cached copy would
        // silently revert them on the next Play.  Reload from disk.
        settings = new SettingsStore(this);
        refreshStatus();
    }

    private void refreshStatus() {
        if (emptySection == null || readySection == null) return;
        boolean ready = gameReady(this);
        emptySection.setVisibility(ready ? View.GONE : View.VISIBLE);
        readySection.setVisibility(ready ? View.VISIBLE : View.GONE);
        playButton.setEnabled(ready);
        if (!ready) return;

        File card = new File(getFilesDir(), "wots2_card");
        String save = card.isDirectory() && dirSize(card) > 0
                ? "Save: " + human(dirSize(card))
                : Lang.t(settings, "Save: belum ada", "Save: none yet");
        readyStatus.setText(Lang.t(settings, "● Data game siap (", "● Game data ready (") + human(dirSize(gameDir(this))) + ")  ·  " + save);
        readyStatus.setTextColor(Ui.SUCCESS);

        StringBuilder sb = new StringBuilder();
        sb.append(formatMult(settings.resMult())).append("×  ·  ")
                .append(settings.fps).append(" fps  ·  DRS ")
                .append(settings.drs ? Lang.t(settings, "nyala", "on") : Lang.t(settings, "mati", "off"))
                .append("  ·  Widescreen ").append(settings.widescreen ? Lang.t(settings, "nyala", "on") : Lang.t(settings, "mati", "off"));
        String pad = Ui.connectedGamepadName(this);
        sb.append("\n").append(pad != null
                ? Lang.t(settings, "Gamepad terhubung: ", "Gamepad connected: ") + pad
                : Lang.t(settings, "Gamepad: tidak terdeteksi", "Gamepad: not detected"));
        settingsSummary.setText(sb.toString());
    }

    /** 1.0 → "1,0", 1.10 → "1,10", 1.25 → "1,25" (koma desimal Indonesia). */
    private static String formatMult(float mult) {
        String s = String.format(Locale.US, "%.2f", mult);
        if (s.endsWith("0") && !s.endsWith(".00")) s = s.substring(0, s.length() - 1);
        if (s.endsWith(".00")) s = s.substring(0, s.length() - 1);
        return s.replace('.', ',');
    }

    private void play() {
        if (!gameReady(this)) {
            toast("Data game belum ada. Pilih ISO dulu.");
            return;
        }
        // GameActivity lives in its own ":game" process (manifest), which
        // exits when the game screen is destroyed, so every Play starts
        // with a fresh address space for the guest memory reservation —
        // no app restart needed between sessions (0.1 required one).
        settings = new SettingsStore(this);
        settings.writeNativeFile();
        startActivity(new Intent(this, GameActivity.class));
    }

    private void pickIso() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        intent.putExtra(Intent.EXTRA_MIME_TYPES, new String[]{
                "application/octet-stream", "application/x-iso9660-image", "*/*"});
        startActivityForResult(intent, REQ_ISO);
    }

    private void exportSave() {
        File card = new File(getFilesDir(), "wots2_card");
        if (!card.isDirectory() || dirSize(card) == 0) {
            toast("Belum ada save untuk diekspor.");
            return;
        }
        Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("application/zip");
        intent.putExtra(Intent.EXTRA_TITLE, "wots2-save.zip");
        startActivityForResult(intent, REQ_EXPORT_SAVE);
    }

    private void importSave() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("application/zip");
        startActivityForResult(intent, REQ_IMPORT_SAVE);
    }

    // ── Save backup slots (0.9) ──────────────────────────────────────────
    // For retest points: snapshot the active card before a big cutscene,
    // restore it afterwards.  Restore snapshots the active card into the
    // "auto" slot first, so a restore can itself be undone.
    private File activeCard() {
        return new File(getFilesDir(), "wots2_card");
    }

    private File backupsRoot() {
        return new File(getFilesDir(), "save_backups");
    }

    private void showSaveBackups() {
        if (backupDialog != null && backupDialog.isShowing()) backupDialog.dismiss();
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Ui.BG);
        int pad = Ui.dp(this, 18);
        root.setPadding(pad, Ui.dp(this, 14), pad, Ui.dp(this, 6));
        for (int i = 1; i <= SaveBackup.SLOT_COUNT; i++) {
            addSlotRow(root, "slot" + i, "Slot " + i);
        }
        addSlotRow(root, SaveBackup.AUTO, "Auto (sebelum restore terakhir)");
        root.addView(Ui.buttonRow(this,
                Ui.secondaryButton(this, Lang.t(settings, "Ekspor save (zip)…", "Export save (zip)…"),
                        v -> { if (backupDialog != null) backupDialog.dismiss(); exportSave(); }),
                Ui.secondaryButton(this, Lang.t(settings, "Impor save (zip)…", "Import save (zip)…"),
                        v -> { if (backupDialog != null) backupDialog.dismiss(); importSave(); })));
        Button replace = Ui.secondaryButton(this,
                Lang.t(settings, "Ganti ISO…", "Replace ISO…"),
                v -> { if (backupDialog != null) backupDialog.dismiss(); pickIso(); });
        replace.setLayoutParams(Ui.matchWidth(this, 8));
        root.addView(replace);
        Button delete = Ui.destructiveButton(this,
                Lang.t(settings, "Hapus data game hasil ekstrak", "Delete extracted game data"),
                v -> { if (backupDialog != null) backupDialog.dismiss(); confirmDeleteGame(); });
        delete.setLayoutParams(Ui.matchWidth(this, 4));
        root.addView(delete);
        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Ui.BG);
        scroll.addView(root);
        backupDialog = new AlertDialog.Builder(this)
                .setTitle("Save & Backup")
                .setView(scroll)
                .setNegativeButton(Lang.t(settings, "Tutup", "Close"), null)
                .create();
        backupDialog.show();
        sizeDialog(backupDialog);
    }

    private void addSlotRow(LinearLayout root, String slot, String title) {
        String info = SaveBackup.describe(backupsRoot(), slot);
        LinearLayout card = Ui.card(this);
        TextView label = Ui.label(this, title);
        label.setTypeface(Typeface.DEFAULT_BOLD);
        label.setLayoutParams(Ui.matchWidth(this, 2));
        card.addView(label);
        TextView detail = Ui.caption(this, info == null ? "(kosong)" : info);
        detail.setLayoutParams(Ui.matchWidth(this, 8));
        card.addView(detail);

        java.util.List<Button> buttons = new java.util.ArrayList<>();
        if (!SaveBackup.AUTO.equals(slot)) {
            buttons.add(Ui.smallButton(this, "Backup ke sini", false,
                    v -> confirmBackup(slot, title)));
        }
        if (info != null) {
            buttons.add(Ui.smallButton(this, "Restore", false,
                    v -> confirmRestore(slot, title, info)));
            buttons.add(Ui.smallButton(this, "Hapus", true, v -> {
                SaveBackup.delete(backupsRoot(), slot);
                toast("Slot " + title + " dihapus.");
                showSaveBackups();
            }));
        }
        if (!buttons.isEmpty()) {
            LinearLayout row = Ui.buttonRow(this,
                    buttons.toArray(new Button[0]));
            row.setLayoutParams(Ui.matchWidth(this, 0));
            card.addView(row);
        }
        root.addView(card);
    }

    /** Dialog tidak melebar penuh di landscape, tapi cukup lega dibaca. */
    private void sizeDialog(AlertDialog dialog) {
        if (dialog.getWindow() == null) return;
        int screenPx = getResources().getDisplayMetrics().widthPixels;
        int width = Math.min(Ui.dp(this, 640), (int) (screenPx * 0.94f));
        dialog.getWindow().setLayout(width,
                android.view.WindowManager.LayoutParams.WRAP_CONTENT);
        dialog.getWindow().setBackgroundDrawable(Ui.rounded(this, Ui.BG, Ui.BORDER, 16));
    }

    private void confirmBackup(String slot, String title) {
        if (!activeCard().isDirectory() || dirSize(activeCard()) == 0) {
            toast("Belum ada save aktif untuk di-backup.");
            return;
        }
        EditText name = new EditText(this);
        name.setHint("Nama backup (mis. sebelum cutscene Genan)");
        String existing = SaveBackup.describe(backupsRoot(), slot);
        new AlertDialog.Builder(this)
                .setTitle("Backup ke " + title + "?")
                .setMessage(existing == null
                        ? "Save aktif disalin ke slot ini."
                        : "Slot ini berisi: " + existing + "\nIsinya ditimpa.")
                .setView(name)
                .setPositiveButton("Backup", (d, w) -> runBackup(slot, name.getText().toString()))
                .setNegativeButton("Batal", null)
                .show();
    }

    private void runBackup(String slot, String name) {
        new Thread(() -> {
            try {
                SaveBackup.backup(activeCard(), backupsRoot(), slot, name);
                handler.post(() -> {
                    toast("Save di-backup ke " + slot + ".");
                    refreshStatus();
                    showSaveBackups();
                });
            } catch (Exception e) {
                handler.post(() -> toast("Backup gagal: " + e.getMessage()));
            }
        }, "save-backup").start();
    }

    private void confirmRestore(String slot, String title, String info) {
        new AlertDialog.Builder(this)
                .setTitle("Restore " + title + "?")
                .setMessage("Save aktif DITIMPA oleh:\n" + info + "\n\n"
                        + "Save aktif sekarang otomatis di-backup ke slot auto "
                        + "dulu, jadi restore ini bisa dibatalkan dari slot auto. "
                        + "Jangan restore saat game sedang jalan.")
                .setPositiveButton("Restore", (d, w) -> runRestore(slot))
                .setNegativeButton("Batal", null)
                .show();
    }

    private void runRestore(String slot) {
        new Thread(() -> {
            try {
                SaveBackup.restore(activeCard(), backupsRoot(), slot);
                handler.post(() -> {
                    toast("Save di-restore dari " + slot + ".");
                    refreshStatus();
                    showSaveBackups();
                });
            } catch (Exception e) {
                handler.post(() -> toast("Restore gagal: " + e.getMessage()));
            }
        }, "save-restore").start();
    }

    private void confirmDeleteGame() {
        new AlertDialog.Builder(this)
                .setTitle("Hapus data game?")
                .setMessage("Folder hasil ekstrak ISO dihapus (save TIDAK ikut terhapus). "
                        + "Kamu harus pilih ISO lagi untuk main.")
                .setPositiveButton("Hapus", (d, w) -> {
                    deleteTree(gameDir(this));
                    refreshStatus();
                })
                .setNegativeButton("Batal", null)
                .show();
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (resultCode != RESULT_OK || data == null || data.getData() == null) return;
        Uri uri = data.getData();
        if (requestCode == REQ_ISO) importIso(uri);
        else if (requestCode == REQ_EXPORT_SAVE) writeSaveZip(uri);
        else if (requestCode == REQ_IMPORT_SAVE) readSaveZip(uri);
    }

    private void importIso(Uri uri) {
        ProgressBar bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        TextView label = Ui.body(this, "Membaca ISO…");
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad = Ui.dp(this, 20);
        box.setPadding(pad, pad, pad, pad);
        box.addView(label);
        box.addView(bar);
        AlertDialog dialog = new AlertDialog.Builder(this)
                .setTitle("Ekstrak ISO")
                .setView(box)
                .setCancelable(false)
                .create();
        dialog.show();

        new Thread(() -> {
            File partial = new File(getFilesDir(), "game.partial");
            try {
                deleteTree(partial);
                if (!partial.mkdirs()) throw new IOException("Tidak bisa membuat " + partial);
                IsoExtractor.Progress progress = (file, done, tot) -> {
                    int pct = tot > 0 ? (int) (done * 1000 / tot) : 0;
                    handler.post(() -> {
                        bar.setProgress(pct);
                        label.setText(file + "\n" + human(done) + " / " + human(tot)
                                + " (" + (pct / 10) + "%)");
                    });
                };
                long total;
                try {
                    total = extractFromUri(uri, partial, progress);
                } catch (IOException seekFailure) {
                    // Some SAF providers hand out a non-seekable pipe.  Copy
                    // the ISO to cache once, then extract from the copy.
                    handler.post(() -> label.setText(
                            "File tidak bisa di-seek, menyalin ISO ke cache dulu…"));
                    deleteTree(partial);
                    if (!partial.mkdirs()) throw new IOException("Tidak bisa membuat " + partial);
                    File tmp = new File(getCacheDir(), "import.iso");
                    try (InputStream in = getContentResolver().openInputStream(uri);
                         FileOutputStream out = new FileOutputStream(tmp)) {
                        if (in == null) throw seekFailure;
                        byte[] buf = new byte[256 * 1024];
                        int n;
                        while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                    }
                    try (FileInputStream fis = new FileInputStream(tmp);
                         FileChannel channel = fis.getChannel()) {
                        total = new IsoExtractor(channel).extract(partial, progress);
                    } finally {
                        //noinspection ResultOfMethodCallIgnored
                        tmp.delete();
                    }
                }
                File dest = gameDir(this);
                deleteTree(dest);
                if (!partial.renameTo(dest)) {
                    throw new IOException("Ekstrak selesai tapi folder tidak bisa dipindah ke " + dest);
                }
                long extracted = total;
                handler.post(() -> {
                    dialog.dismiss();
                    toast("ISO beres diekstrak (" + human(extracted) + "). Tekan MAIN.");
                    refreshStatus();
                });
            } catch (Exception e) {
                deleteTree(partial);
                handler.post(() -> {
                    dialog.dismiss();
                    new AlertDialog.Builder(this)
                            .setTitle("ISO gagal diekstrak")
                            .setMessage(String.valueOf(e.getMessage()))
                            .setPositiveButton("OK", null)
                            .show();
                    refreshStatus();
                });
            }
        }, "iso-import").start();
    }

    private long extractFromUri(Uri uri, File partial, IsoExtractor.Progress progress)
            throws Exception {
        try (ParcelFileDescriptor pfd = getContentResolver().openFileDescriptor(uri, "r")) {
            if (pfd == null) throw new IOException("File tidak bisa dibuka.");
            try (FileInputStream fis = new FileInputStream(pfd.getFileDescriptor());
                 FileChannel channel = fis.getChannel()) {
                return new IsoExtractor(channel).extract(partial, progress);
            }
        }
    }

    private void readSaveZip(Uri uri) {
        new Thread(() -> {
            try (InputStream in = getContentResolver().openInputStream(uri);
                 ZipInputStream zip = new ZipInputStream(in)) {
                File card = new File(getFilesDir(), "wots2_card");
                String cardPath = card.getCanonicalPath();
                ZipEntry entry;
                int count = 0;
                byte[] buf = new byte[64 * 1024];
                while ((entry = zip.getNextEntry()) != null) {
                    File out = new File(card, entry.getName());
                    if (!out.getCanonicalPath().startsWith(cardPath + File.separator)) {
                        throw new IOException("Entri zip di luar folder save: " + entry.getName());
                    }
                    if (entry.isDirectory()) {
                        //noinspection ResultOfMethodCallIgnored
                        out.mkdirs();
                        continue;
                    }
                    File parent = out.getParentFile();
                    if (parent != null) {
                        //noinspection ResultOfMethodCallIgnored
                        parent.mkdirs();
                    }
                    try (FileOutputStream fos = new FileOutputStream(out)) {
                        int n;
                        while ((n = zip.read(buf)) > 0) fos.write(buf, 0, n);
                    }
                    count++;
                }
                int done = count;
                handler.post(() -> {
                    toast("Save diimpor (" + done + " file).");
                    refreshStatus();
                });
            } catch (Exception e) {
                handler.post(() -> toast("Impor save gagal: " + e.getMessage()));
            }
        }, "save-import").start();
    }

    private void writeSaveZip(Uri uri) {
        new Thread(() -> {
            try (OutputStream os = getContentResolver().openOutputStream(uri);
                 ZipOutputStream zip = new ZipOutputStream(os)) {
                File card = new File(getFilesDir(), "wots2_card");
                zipTree(card, card, zip);
                handler.post(() -> toast("Save diekspor."));
            } catch (Exception e) {
                handler.post(() -> toast("Ekspor gagal: " + e.getMessage()));
            }
        }, "save-export").start();
    }

    private static void zipTree(File root, File file, ZipOutputStream zip) throws IOException {
        if (file.isDirectory()) {
            File[] kids = file.listFiles();
            if (kids != null) for (File k : kids) zipTree(root, k, zip);
            return;
        }
        String name = root.toURI().relativize(file.toURI()).getPath();
        zip.putNextEntry(new ZipEntry(name));
        try (FileInputStream in = new FileInputStream(file)) {
            byte[] buf = new byte[64 * 1024];
            int n;
            while ((n = in.read(buf)) > 0) zip.write(buf, 0, n);
        }
        zip.closeEntry();
    }

    private void toast(String msg) {
        Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
    }

    static long dirSize(File f) {
        if (f == null || !f.exists()) return 0;
        if (f.isFile()) return f.length();
        long sum = 0;
        File[] kids = f.listFiles();
        if (kids != null) for (File k : kids) sum += dirSize(k);
        return sum;
    }

    static void deleteTree(File f) {
        if (f == null || !f.exists()) return;
        if (f.isDirectory()) {
            File[] kids = f.listFiles();
            if (kids != null) for (File k : kids) deleteTree(k);
        }
        //noinspection ResultOfMethodCallIgnored
        f.delete();
    }

    static String human(long bytes) {
        if (bytes < 1024) return bytes + " B";
        double v = bytes;
        String[] units = {"KB", "MB", "GB"};
        int i = -1;
        while (v >= 1024 && i < units.length - 1) {
            v /= 1024;
            i++;
        }
        return String.format(Locale.US, "%.1f %s", v, units[i]);
    }
}
