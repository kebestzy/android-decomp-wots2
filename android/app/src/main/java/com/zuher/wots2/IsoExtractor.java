package com.zuher.wots2;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Minimal ISO9660 reader for the user's own PS2 disc image.
 *
 * Extracts only what the game needs (SLUS_208.93, VOLUME.DAT, SYSTEM.CNF,
 * BGM/, MOVIE/, MODULES/) from a seekable SAF file descriptor, with
 * progress and clear errors.  No game data ships with the app.
 */
public final class IsoExtractor {
    public interface Progress {
        void onProgress(String file, long doneBytes, long totalBytes);
    }

    public static final class IsoException extends Exception {
        public IsoException(String msg) { super(msg); }
    }

    private static final String[] WANTED = {
            "SLUS_208.93", "VOLUME.DAT", "SYSTEM.CNF", "BGM", "MOVIE", "MODULES"
    };

    private static final class Entry {
        String path;
        long extent;   // logical block
        long size;
        boolean dir;
    }

    private final FileChannel channel;
    private int blockSize = 2048;

    public IsoExtractor(FileChannel channel) {
        this.channel = channel;
    }

    /** Validate + extract into destDir (created). Returns total bytes written. */
    public long extract(File destDir, Progress progress) throws IOException, IsoException {
        List<Entry> all = readDirectoryTree();
        List<Entry> wanted = new ArrayList<>();
        List<String> topLevel = new ArrayList<>();
        boolean hasSlus = false, hasVolume = false;
        for (Entry e : all) {
            String top = e.path.contains("/") ? e.path.substring(0, e.path.indexOf('/')) : e.path;
            if (!topLevel.contains(top)) topLevel.add(top);
            for (String w : WANTED) {
                if (top.equals(w)) {
                    if (!e.dir) wanted.add(e);
                    break;
                }
            }
            if (e.path.equals("SLUS_208.93")) hasSlus = true;
            if (e.path.equals("VOLUME.DAT")) hasVolume = true;
        }
        if (!hasSlus || !hasVolume) {
            throw new IsoException(
                    "Ini bukan disc Way of the Samurai 2 NTSC-U (SLUS-208.93).\n"
                            + "SLUS_208.93: " + (hasSlus ? "ada" : "TIDAK ADA")
                            + ", VOLUME.DAT: " + (hasVolume ? "ada" : "TIDAK ADA") + ".\n"
                            + "Isi ISO di level atas: " + String.join(", ", topLevel));
        }
        // SYSTEM.CNF should name the boot executable.
        for (Entry e : all) {
            if (e.path.equals("SYSTEM.CNF") && e.size < 65536) {
                String cnf = new String(readBytes(e.extent, (int) e.size), StandardCharsets.US_ASCII);
                if (!cnf.toUpperCase(Locale.US).contains("SLUS_208.93")) {
                    throw new IsoException("SYSTEM.CNF tidak menunjuk SLUS_208.93:\n" + cnf.trim());
                }
            }
            if (e.path.equals("SLUS_208.93")) {
                byte[] magic = readBytes(e.extent, 4);
                if (magic.length < 4 || magic[0] != 0x7f || magic[1] != 'E'
                        || magic[2] != 'L' || magic[3] != 'F') {
                    throw new IsoException("SLUS_208.93 di ISO ini bukan file ELF yang valid.");
                }
            }
        }

        long total = 0;
        for (Entry e : wanted) total += e.size;
        long done = 0;
        byte[] buf = new byte[256 * 1024];
        for (Entry e : wanted) {
            File out = new File(destDir, e.path);
            File parent = out.getParentFile();
            if (parent != null && !parent.exists() && !parent.mkdirs()) {
                throw new IOException("Tidak bisa membuat folder " + parent);
            }
            if (progress != null) progress.onProgress(e.path, done, total);
            try (FileOutputStream fos = new FileOutputStream(out)) {
                long remaining = e.size;
                long pos = e.extent * (long) blockSize;
                ByteBuffer bb = ByteBuffer.wrap(buf);
                while (remaining > 0) {
                    bb.clear();
                    bb.limit((int) Math.min(buf.length, remaining));
                    int n = channel.read(bb, pos);
                    if (n < 0) throw new IOException("ISO terpotong saat membaca " + e.path);
                    fos.write(buf, 0, n);
                    pos += n;
                    remaining -= n;
                    done += n;
                    if (progress != null) progress.onProgress(e.path, done, total);
                }
                fos.getFD().sync();
            }
        }
        return done;
    }

    private List<Entry> readDirectoryTree() throws IOException, IsoException {
        // Primary Volume Descriptor at sector 16.
        byte[] pvd = readBytes(16, 2048);
        if (pvd.length < 2048 || pvd[0] != 1
                || pvd[1] != 'C' || pvd[2] != 'D' || pvd[3] != '0' || pvd[4] != '0' || pvd[5] != '1') {
            throw new IsoException("File ini bukan image ISO9660 (tidak ada CD001 di sektor 16). "
                    + "Pilih file .iso hasil dump disc PS2 kamu, bukan .zip/.7z/.bin.");
        }
        blockSize = u16le(pvd, 128);
        if (blockSize != 2048 && blockSize != 1024 && blockSize != 512) blockSize = 2048;
        // Root directory record at offset 156.
        Entry root = parseRecord(pvd, 156, "");
        if (root == null) throw new IsoException("Root directory ISO tidak terbaca.");
        List<Entry> out = new ArrayList<>();
        walk(root, "", out, 0);
        return out;
    }

    private void walk(Entry dir, String prefix, List<Entry> out, int depth)
            throws IOException, IsoException {
        if (depth > 8) return;
        long pos = dir.extent * (long) blockSize;
        long end = pos + dir.size;
        byte[] sector = new byte[blockSize];
        while (pos < end) {
            readFully(pos, sector);
            int off = 0;
            while (off < blockSize) {
                int len = sector[off] & 0xff;
                if (len == 0) break;  // padding to next sector
                Entry e = parseRecord(sector, off, prefix);
                if (e != null && !e.path.isEmpty()) {
                    out.add(e);
                    if (e.dir) walk(e, e.path + "/", out, depth + 1);
                }
                off += len;
            }
            pos += blockSize;
        }
    }

    private Entry parseRecord(byte[] b, int off, String prefix) {
        int len = b[off] & 0xff;
        if (len < 34 || off + len > b.length) return null;
        Entry e = new Entry();
        e.extent = u32le(b, off + 2);
        e.size = u32le(b, off + 10);
        int flags = b[off + 25] & 0xff;
        e.dir = (flags & 2) != 0;
        int nameLen = b[off + 32] & 0xff;
        if (off + 33 + nameLen > b.length) return null;
        if (nameLen == 1 && (b[off + 33] == 0 || b[off + 33] == 1)) {
            e.path = "";  // "." and ".."
            return e;
        }
        String name = new String(b, off + 33, nameLen, StandardCharsets.US_ASCII);
        int semi = name.indexOf(';');
        if (semi >= 0) name = name.substring(0, semi);       // strip ;1 version
        if (name.endsWith(".")) name = name.substring(0, name.length() - 1);
        e.path = prefix + name.toUpperCase(Locale.US);
        return e;
    }

    private byte[] readBytes(long block, int size) throws IOException {
        byte[] data = new byte[size];
        readFully(block * (long) blockSize, data);
        return data;
    }

    private void readFully(long pos, byte[] data) throws IOException {
        ByteBuffer bb = ByteBuffer.wrap(data);
        int got = 0;
        while (got < data.length) {
            int n = channel.read(bb, pos + got);
            if (n < 0) break;
            got += n;
        }
        if (got < data.length) {
            // Zero-fill the tail; validation above decides if that is fatal.
            for (int i = got; i < data.length; i++) data[i] = 0;
        }
    }

    private static int u16le(byte[] b, int off) {
        return (b[off] & 0xff) | ((b[off + 1] & 0xff) << 8);
    }

    private static long u32le(byte[] b, int off) {
        return (b[off] & 0xffL) | ((b[off + 1] & 0xffL) << 8)
                | ((b[off + 2] & 0xffL) << 16) | ((b[off + 3] & 0xffL) << 24);
    }
}
