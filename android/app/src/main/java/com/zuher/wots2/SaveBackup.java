package com.zuher.wots2;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/**
 * Save backup slots (0.9): copies of the active PS2 memory-card folder
 * (files/wots2_card — the same folder export/import zip already uses),
 * kept under files/save_backups/.  Pure java.io so the slot logic can be
 * host-tested; the launcher supplies the directories.
 *
 * Layout: save_backups/slot1..slot4 and save_backups/auto, each holding
 * card/ (the copied tree) and meta.txt ("name\n<epoch millis>").
 * Restore always snapshots the active card into "auto" first, so a
 * restore can itself be undone.  Copies go to a .partial sibling and are
 * renamed into place, so a failed copy never leaves a half slot.
 */
final class SaveBackup {
    static final int SLOT_COUNT = 4;
    static final String AUTO = "auto";
    static boolean english;
    private static String m(String id, String en) { return english ? en : id; }

    private SaveBackup() {}

    static File slotDir(File backupsRoot, String slot) {
        return new File(backupsRoot, slot);
    }

    static boolean exists(File backupsRoot, String slot) {
        return new File(slotDir(backupsRoot, slot), "card").isDirectory();
    }

    /** "name · 2026-12-14 16:40 · 1.2 MB", or null when the slot is empty. */
    static String describe(File backupsRoot, String slot) {
        File dir = slotDir(backupsRoot, slot);
        File card = new File(dir, "card");
        if (!card.isDirectory()) return null;
        String name = slot;
        long when = card.lastModified();
        try {
            String meta = new String(Files.readAllBytes(
                    new File(dir, "meta.txt").toPath()), StandardCharsets.UTF_8);
            String[] lines = meta.split("\n");
            if (lines.length > 0 && !lines[0].trim().isEmpty()) name = lines[0].trim();
            if (lines.length > 1) when = Long.parseLong(lines[1].trim());
        } catch (Exception ignored) {
            // Meta is decoration; the card tree is the backup.
        }
        String date = new SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.US)
                .format(new Date(when));
        return name + " · " + date + " · " + MainActivity.human(MainActivity.dirSize(card));
    }

    /** Copy the active card into a slot (replacing whatever was there). */
    static void backup(File activeCard, File backupsRoot, String slot, String name)
            throws IOException {
        if (!activeCard.isDirectory() || MainActivity.dirSize(activeCard) == 0) {
            throw new IOException(m("Belum ada save aktif untuk dicadangkan.", "No active save to back up yet."));
        }
        File dir = slotDir(backupsRoot, slot);
        File partial = new File(backupsRoot, slot + ".partial");
        MainActivity.deleteTree(partial);
        File partialCard = new File(partial, "card");
        copyTree(activeCard, partialCard);
        String meta = (name == null || name.trim().isEmpty() ? slot : name.trim())
                + "\n" + System.currentTimeMillis() + "\n";
        Files.write(new File(partial, "meta.txt").toPath(),
                meta.getBytes(StandardCharsets.UTF_8));
        MainActivity.deleteTree(dir);
        if (!partial.renameTo(dir)) {
            throw new IOException(m("Pencadangan selesai tapi slot tidak bisa dipindah ke ", "Backup finished but the slot cannot be moved to ") + dir);
        }
    }

    /**
     * Restore a slot over the active card.  The current active card is
     * snapshotted into the auto slot first (when there is one), so the
     * restore itself can be undone from "auto".
     */
    static void restore(File activeCard, File backupsRoot, String slot)
            throws IOException {
        File card = new File(slotDir(backupsRoot, slot), "card");
        if (!card.isDirectory()) {
            throw new IOException(m("Slot ", "Slot ") + slot + m(" kosong.", " is empty."));
        }
        if (!AUTO.equals(slot) && activeCard.isDirectory()
                && MainActivity.dirSize(activeCard) > 0) {
            backup(activeCard, backupsRoot, AUTO, m("otomatis (sebelum pemulihan)", "auto (before restore)"));
        }
        File partial = new File(activeCard.getParentFile(), "wots2_card.partial");
        MainActivity.deleteTree(partial);
        copyTree(card, partial);
        MainActivity.deleteTree(activeCard);
        if (!partial.renameTo(activeCard)) {
            throw new IOException(m("Pemulihan selesai tapi save tidak bisa dipindah ke ", "Restore finished but the save cannot be moved to ")
                    + activeCard);
        }
    }

    static void delete(File backupsRoot, String slot) {
        MainActivity.deleteTree(slotDir(backupsRoot, slot));
    }

    private static void copyTree(File from, File to) throws IOException {
        if (from.isDirectory()) {
            if (!to.mkdirs() && !to.isDirectory()) {
                throw new IOException(m("Tidak bisa membuat ", "Cannot create ") + to);
            }
            File[] kids = from.listFiles();
            if (kids != null) {
                for (File kid : kids) copyTree(kid, new File(to, kid.getName()));
            }
            return;
        }
        File parent = to.getParentFile();
        if (parent != null && !parent.mkdirs() && !parent.isDirectory()) {
            throw new IOException(m("Tidak bisa membuat ", "Cannot create ") + parent);
        }
        try (FileInputStream in = new FileInputStream(from);
             FileOutputStream out = new FileOutputStream(to)) {
            byte[] buf = new byte[64 * 1024];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        }
    }
}
