package com.zuher.wots2;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/**
 * Log viewer: device/app info + wots2.log + logcat tail.
 * Refresh / Copy / Share / Export / Clear.  Copy and file export are the
 * reliable fallbacks; Share sends plain text (no FileProvider needed).
 */
public final class LogsActivity extends Activity {
    private static final int REQ_EXPORT = 2001;
    private TextView text;
    private SettingsStore settings;
    private String content = "";
    private final Handler handler = new Handler(Looper.getMainLooper());

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        settings = new SettingsStore(this);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Ui.BG);
        int pad = Ui.dp(this, 16);
        root.setPadding(pad, pad, pad, pad);

        TextView title = Ui.title(this, "Log");
        title.setTextSize(22);
        title.setLayoutParams(Ui.matchWidth(this, 2));
        root.addView(title);
        TextView sub = Ui.caption(this, "WOTS2 1.0");
        sub.setLayoutParams(Ui.matchWidth(this, 12));
        root.addView(sub);

        root.addView(Ui.buttonRow(this,
                Ui.smallButton(this, Lang.t(settings, "Muat ulang", "Reload"), false, v -> refresh()),
                Ui.smallButton(this, Lang.t(settings, "Salin", "Copy"), false, v -> copy()),
                Ui.smallButton(this, Lang.t(settings, "Bagikan", "Share"), false, v -> share()),
                Ui.smallButton(this, Lang.t(settings, "Ekspor…", "Export…"), false, v -> exportLog()),
                Ui.smallButton(this, Lang.t(settings, "Bersihkan", "Clear"), true, v -> clearLog())));

        text = new TextView(this);
        text.setTextSize(11);
        text.setTextColor(Ui.TEXT);
        text.setTypeface(android.graphics.Typeface.MONOSPACE);
        text.setTextIsSelectable(true);
        int textPad = Ui.dp(this, 12);
        text.setPadding(textPad, textPad, textPad, textPad);
        ScrollView scroll = new ScrollView(this);
        scroll.setBackground(Ui.rounded(this, Ui.SURFACE, Ui.BORDER, 12));
        scroll.addView(text);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f);
        scroll.setLayoutParams(lp);
        root.addView(scroll);
        setContentView(root);
        refresh();
    }

    private void refresh() {
        text.setText(Lang.t(settings, "Memuat log…", "Loading log…"));
        new Thread(() -> {
            String built = buildContent();
            handler.post(() -> {
                content = built;
                text.setText(built);
            });
        }, "log-load").start();
    }

    private String buildContent() {
        StringBuilder sb = new StringBuilder();
        sb.append("=== WOTS2 log (1.0) ===\n");
        try {
            PackageInfo pi = getPackageManager().getPackageInfo(getPackageName(), 0);
            sb.append("App: ").append(pi.versionName).append(" (").append(pi.versionCode).append(")\n");
        } catch (Exception ignored) {
        }
        sb.append("Device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
                .append(" hardware=").append(Build.HARDWARE)
                .append(" board=").append(Build.BOARD)
                .append(" Android ").append(Build.VERSION.RELEASE)
                .append(" (API ").append(Build.VERSION.SDK_INT).append(")\n");
        sb.append("ABIs: ").append(String.join(",", Build.SUPPORTED_ABIS)).append("\n");
        SettingsStore s = new SettingsStore(this);
        sb.append("Settings: ").append(s.resMult()).append("x fps=").append(s.fps)
                .append(" widescreen=").append(s.widescreen)
                .append(" lighting=").append(s.lighting)
                .append(" volume=").append(s.volume).append("\n");
        sb.append(Lang.t(settings, "Data game siap: ", "Game data ready: ")).append(MainActivity.gameReady(this)).append("\n\n");

        sb.append("----- wots2.log -----\n");
        File log = new File(getFilesDir(), "wots2.log");
        sb.append(readTail(log, 256 * 1024));
        sb.append("\n----- logcat (tail) -----\n");
        sb.append(readLogcat());
        return sb.toString();
    }

    private String readTail(File f, int maxBytes) {
        if (!f.isFile()) return Lang.t(settings, "(belum ada log — game belum pernah jalan)\\n", "(no log yet — the game has never run)\\n");
        try (FileInputStream in = new FileInputStream(f)) {
            long skip = Math.max(0, f.length() - maxBytes);
            long skipped = in.skip(skip);
            byte[] data = new byte[(int) Math.min(maxBytes, f.length() - skipped)];
            int got = 0;
            while (got < data.length) {
                int n = in.read(data, got, data.length - got);
                if (n < 0) break;
                got += n;
            }
            return new String(data, 0, got, StandardCharsets.UTF_8);
        } catch (Exception e) {
            return Lang.t(settings, "(gagal baca log: ", "(failed to read log: ") + e.getMessage() + ")\n";
        }
    }

    private String readLogcat() {
        try {
            Process p = Runtime.getRuntime().exec(new String[]{"logcat", "-d", "-t", "400"});
            StringBuilder sb = new StringBuilder();
            try (BufferedReader r = new BufferedReader(
                    new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                while ((line = r.readLine()) != null) sb.append(line).append('\n');
            }
            p.waitFor();
            return sb.length() == 0 ? Lang.t(settings, "(logcat kosong)\n", "(logcat empty)\n") : sb.toString();
        } catch (Exception e) {
            return Lang.t(settings, "(logcat tidak bisa dibaca: ", "(logcat unreadable: ") + e.getMessage() + ")\n";
        }
    }

    private void copy() {
        ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        if (cm != null) {
            cm.setPrimaryClip(ClipData.newPlainText("WOTS2 log", content));
            toast(Lang.t(settings, "Log disalin (", "Log copied (") + content.length() + Lang.t(settings, " karakter).", " characters)."));
        }
    }

    private void share() {
        Intent intent = new Intent(Intent.ACTION_SEND);
        intent.setType("text/plain");
        intent.putExtra(Intent.EXTRA_SUBJECT, "WOTS2 Android log");
        // Share targets choke on huge text; send the tail, Copy/Export have it all.
        String tail = content.length() > 60000
                ? content.substring(content.length() - 60000) : content;
        intent.putExtra(Intent.EXTRA_TEXT, tail);
        startActivity(Intent.createChooser(intent, Lang.t(settings, "Bagikan log", "Share log")));
    }

    private void exportLog() {
        Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("text/plain");
        intent.putExtra(Intent.EXTRA_TITLE, "wots2-log.txt");
        startActivityForResult(intent, REQ_EXPORT);
    }

    private void clearLog() {
        File log = new File(getFilesDir(), "wots2.log");
        try (FileOutputStream out = new FileOutputStream(log, false)) {
            out.write(new byte[0]);
        } catch (Exception ignored) {
        }
        refresh();
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode != REQ_EXPORT || resultCode != RESULT_OK
                || data == null || data.getData() == null) return;
        Uri uri = data.getData();
        String snapshot = content;
        new Thread(() -> {
            try (OutputStream os = getContentResolver().openOutputStream(uri)) {
                if (os != null) os.write(snapshot.getBytes(StandardCharsets.UTF_8));
                handler.post(() -> toast(Lang.t(settings, "Log diekspor.", "Log exported.")));
            } catch (Exception e) {
                handler.post(() -> toast(Lang.t(settings, "Ekspor gagal: ", "Export failed: ") + e.getMessage()));
            }
        }, "log-export").start();
    }

    private void toast(String msg) {
        Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
    }
}
