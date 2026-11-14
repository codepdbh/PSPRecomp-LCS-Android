package com.psprecomp.vcs;

import android.content.Context;
import android.net.Uri;
import android.os.ParcelFileDescriptor;

import java.io.Closeable;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.zip.DataFormatException;
import java.util.zip.Inflater;

/**
 * Sets the game up from the user's own disc image (ISO or CSO): copies its
 * PSP_GAME folder into the app's own storage and decrypts the executable
 * (PspEbootDecrypter), so the app needs no file-access permission and no
 * executable dumped through an emulator.
 *
 * The copy goes to a ".partial" folder first and is renamed into place once
 * complete, so an interrupted install never looks like a finished one.
 */
final class GameInstaller {
    private static final int SECTOR = 2048;

    interface Progress {
        /** Called from the installing thread; done and total are in bytes. */
        void update(long done, long total);
    }

    static final class InstallException extends Exception {
        InstallException(String message) { super(message); }
    }

    private final Context context;
    private final String gameId;
    private final String elfSha256;

    GameInstaller(Context context, String gameId, String elfSha256) {
        this.context = context;
        this.gameId = gameId;
        this.elfSha256 = elfSha256 == null ? "" : elfSha256.toLowerCase(Locale.ROOT);
    }

    /** Where an installed copy lives: <root>/PSP_GAME/... */
    static File installedRoot(Context context) {
        File base = context.getExternalFilesDir(null);
        if (base == null) base = context.getFilesDir();
        return new File(base, "game");
    }

    static boolean isInstalled(Context context) {
        return new File(installedRoot(context), "PSP_GAME/SYSDIR/EBOOT_DECRYPTED.ELF").isFile();
    }

    void install(Uri image, Progress progress) throws IOException, InstallException {
        try (ParcelFileDescriptor descriptor = context.getContentResolver().openFileDescriptor(image, "r")) {
            if (descriptor == null) throw new IOException("cannot open the file");
            try (FileInputStream stream = new FileInputStream(descriptor.getFileDescriptor());
                 Disc disc = Disc.open(stream.getChannel())) {
                install(disc, progress);
            }
        }
    }

    private void install(Disc disc, Progress progress) throws IOException, InstallException {
        Iso iso = new Iso(disc);
        Iso.Entry psp = iso.find(iso.root(), "PSP_GAME");
        if (psp == null || !psp.directory)
            throw new InstallException(context.getString(R.string.rom_not_psp));
        Iso.Entry sfo = iso.find(psp, "PARAM.SFO");
        String discId = sfo == null ? "" : discId(iso.read(sfo));
        if (!gameId.equalsIgnoreCase(discId))
            throw new InstallException(context.getString(R.string.rom_wrong_game,
                discId.isEmpty() ? "?" : discId, gameId));
        Iso.Entry sysdir = iso.find(psp, "SYSDIR");
        Iso.Entry eboot = sysdir == null ? null : iso.find(sysdir, "EBOOT.BIN");
        if (eboot == null) throw new InstallException(context.getString(R.string.rom_not_psp));

        // The executable first: it fails fast on an image this build cannot run.
        byte[] elf;
        try {
            elf = PspEbootDecrypter.decrypt(iso.read(eboot));
        } catch (PspEbootDecrypter.UnsupportedEbootException e) {
            throw new InstallException(context.getString(R.string.rom_decrypt_failed, e.getMessage()));
        }
        if (!elfSha256.isEmpty() && !elfSha256.equals(sha256(elf)))
            throw new InstallException(context.getString(R.string.rom_wrong_version, gameId));

        // Everything under PSP_GAME except the encrypted executables and the
        // firmware update, which the app has no use for.
        List<Iso.Entry> files = new ArrayList<>();
        List<String> paths = new ArrayList<>();
        collect(iso, psp, "PSP_GAME", files, paths);
        long total = elf.length;
        for (Iso.Entry file : files) total += file.size;

        File root = installedRoot(context);
        File partial = new File(root.getParentFile(), root.getName() + ".partial");
        deleteRecursively(partial);
        File parent = root.getParentFile();
        if (parent != null && parent.getUsableSpace() < total + (64L << 20))
            throw new InstallException(context.getString(R.string.rom_no_space,
                (total >> 20) + 64, parent.getUsableSpace() >> 20));

        long done = 0;
        byte[] buffer = new byte[1 << 20];
        for (int i = 0; i < files.size(); ++i) {
            Iso.Entry file = files.get(i);
            File target = new File(partial, paths.get(i));
            File folder = target.getParentFile();
            if (folder != null && !folder.isDirectory() && !folder.mkdirs())
                throw new IOException("cannot create " + folder);
            try (OutputStream out = new FileOutputStream(target)) {
                long offset = (long) file.lba * SECTOR;
                long left = file.size;
                while (left > 0) {
                    int n = (int) Math.min(buffer.length, left);
                    disc.readFully(offset, buffer, n);
                    out.write(buffer, 0, n);
                    offset += n;
                    left -= n;
                    done += n;
                    progress.update(done, total);
                }
            }
        }
        File elfFile = new File(partial, "PSP_GAME/SYSDIR/EBOOT_DECRYPTED.ELF");
        File elfFolder = elfFile.getParentFile();
        if (elfFolder != null && !elfFolder.isDirectory() && !elfFolder.mkdirs())
            throw new IOException("cannot create " + elfFolder);
        try (OutputStream out = new FileOutputStream(elfFile)) {
            out.write(elf);
        }
        progress.update(total, total);

        deleteRecursively(root);
        if (!partial.renameTo(root)) throw new IOException("cannot move the game into place");
    }

    private static void collect(Iso iso, Iso.Entry folder, String path,
                                List<Iso.Entry> files, List<String> paths) throws IOException {
        for (Iso.Entry entry : iso.list(folder)) {
            String child = path + "/" + entry.name;
            String upper = child.toUpperCase(Locale.ROOT);
            if (upper.equals("PSP_GAME/SYSDIR/UPDATE") || upper.equals("PSP_GAME/SYSDIR/EBOOT.BIN") ||
                upper.equals("PSP_GAME/SYSDIR/BOOT.BIN")) continue;
            if (entry.directory) collect(iso, entry, child, files, paths);
            else {
                files.add(entry);
                paths.add(child);
            }
        }
    }

    /** DISC_ID from PARAM.SFO, or "" when absent. */
    static String discId(byte[] sfo) {
        if (sfo.length < 20 || sfo[0] != 0 || sfo[1] != 'P' || sfo[2] != 'S' || sfo[3] != 'F') return "";
        int keyTable = le32(sfo, 8), dataTable = le32(sfo, 12), count = le32(sfo, 16);
        for (int i = 0; i < count && 20 + 16 * i + 16 <= sfo.length; i++) {
            int entry = 20 + 16 * i;
            int keyOffset = (sfo[entry] & 0xFF) | (sfo[entry + 1] & 0xFF) << 8;
            int length = le32(sfo, entry + 4);
            int value = dataTable + le32(sfo, entry + 12);
            if (!"DISC_ID".equals(cString(sfo, keyTable + keyOffset, sfo.length))) continue;
            if (value < 0 || value + length > sfo.length) return "";
            return cString(sfo, value, value + length).trim();
        }
        return "";
    }

    private static String sha256(byte[] data) {
        try {
            byte[] digest = MessageDigest.getInstance("SHA-256").digest(data);
            StringBuilder hex = new StringBuilder();
            for (byte b : digest) hex.append(String.format(Locale.ROOT, "%02x", b & 0xFF));
            return hex.toString();
        } catch (NoSuchAlgorithmException e) {
            return "";
        }
    }

    static void deleteRecursively(File file) {
        File[] children = file.listFiles();
        if (children != null) for (File child : children) deleteRecursively(child);
        //noinspection ResultOfMethodCallIgnored
        file.delete();
    }

    private static int le32(byte[] d, int o) {
        return (d[o] & 0xFF) | (d[o + 1] & 0xFF) << 8 | (d[o + 2] & 0xFF) << 16 | (d[o + 3] & 0xFF) << 24;
    }

    private static String cString(byte[] d, int start, int limit) {
        int end = start;
        while (end < limit && end < d.length && d[end] != 0) end++;
        return new String(d, start, Math.max(0, end - start), StandardCharsets.UTF_8);
    }

    // --- Disc images ----------------------------------------------------------------------

    /** A disc image as a flat run of bytes: a plain ISO, or a CSO decompressed on the fly. */
    abstract static class Disc implements Closeable {
        abstract void readFully(long offset, byte[] out, int length) throws IOException;
        @Override public void close() throws IOException {}

        static Disc open(FileChannel channel) throws IOException {
            ByteBuffer magic = ByteBuffer.allocate(4);
            channel.read(magic, 0);
            byte[] m = magic.array();
            if (m[0] == 'C' && m[1] == 'I' && m[2] == 'S' && m[3] == 'O') return new Cso(channel);
            return new Plain(channel);
        }
    }

    static final class Plain extends Disc {
        private final FileChannel channel;
        Plain(FileChannel channel) { this.channel = channel; }

        @Override void readFully(long offset, byte[] out, int length) throws IOException {
            ByteBuffer target = ByteBuffer.wrap(out, 0, length);
            while (target.hasRemaining()) {
                int n = channel.read(target, offset + target.position());
                if (n < 0) throw new IOException("unexpected end of the disc image");
            }
        }
    }

    /** CISO v1: deflate-compressed blocks behind an offset table. */
    static final class Cso extends Disc {
        private final FileChannel channel;
        private final long totalBytes;
        private final int blockSize;
        private final int align;
        private final long[] index;
        private final byte[] block;
        private byte[] compressed = new byte[0];
        private long cachedBlock = -1;
        private final Inflater inflater = new Inflater(true);

        Cso(FileChannel channel) throws IOException {
            this.channel = channel;
            ByteBuffer header = ByteBuffer.allocate(24).order(java.nio.ByteOrder.LITTLE_ENDIAN);
            read(header, 0);
            int headerSize = header.getInt(4);
            totalBytes = header.getLong(8);
            blockSize = header.getInt(16);
            align = header.get(21) & 0xFF;
            if (blockSize <= 0 || blockSize > (1 << 20) || totalBytes <= 0)
                throw new IOException("unsupported CSO file");
            int blocks = (int) ((totalBytes + blockSize - 1) / blockSize);
            ByteBuffer table = ByteBuffer.allocate(4 * (blocks + 1)).order(java.nio.ByteOrder.LITTLE_ENDIAN);
            read(table, Math.max(24, headerSize));
            index = new long[blocks + 1];
            for (int i = 0; i <= blocks; ++i) index[i] = table.getInt(4 * i) & 0xFFFFFFFFL;
            block = new byte[blockSize];
        }

        private void read(ByteBuffer target, long offset) throws IOException {
            while (target.hasRemaining()) {
                int n = channel.read(target, offset + target.position());
                if (n < 0) throw new IOException("unexpected end of the CSO file");
            }
            target.flip();
        }

        private void load(long number) throws IOException {
            if (number == cachedBlock) return;
            long start = (index[(int) number] & 0x7FFFFFFFL) << align;
            long end = (index[(int) number + 1] & 0x7FFFFFFFL) << align;
            boolean stored = (index[(int) number] & 0x80000000L) != 0;
            int length = (int) Math.min(end - start, blockSize + 1024L);
            if (compressed.length < length) compressed = new byte[length];
            read(ByteBuffer.wrap(compressed, 0, length), start);
            if (stored) {
                System.arraycopy(compressed, 0, block, 0, Math.min(length, blockSize));
            } else {
                inflater.reset();
                inflater.setInput(compressed, 0, length);
                try {
                    int produced = 0;
                    while (produced < blockSize && !inflater.finished()) {
                        int n = inflater.inflate(block, produced, blockSize - produced);
                        if (n == 0 && (inflater.needsInput() || inflater.needsDictionary())) break;
                        produced += n;
                    }
                } catch (DataFormatException e) {
                    throw new IOException("damaged CSO block " + number);
                }
            }
            cachedBlock = number;
        }

        @Override void readFully(long offset, byte[] out, int length) throws IOException {
            if (offset + length > totalBytes) throw new IOException("read past the end of the CSO image");
            int written = 0;
            while (written < length) {
                long position = offset + written;
                long number = position / blockSize;
                int within = (int) (position % blockSize);
                load(number);
                int n = Math.min(blockSize - within, length - written);
                System.arraycopy(block, within, out, written, n);
                written += n;
            }
        }

        @Override public void close() { inflater.end(); }
    }

    /** Just enough ISO 9660 to walk directories and read files. */
    static final class Iso {
        static final class Entry {
            final String name;
            final int lba;
            final long size;
            final boolean directory;
            Entry(String name, int lba, long size, boolean directory) {
                this.name = name; this.lba = lba; this.size = size; this.directory = directory;
            }
        }

        private final Disc disc;
        private final Entry root;

        Iso(Disc disc) throws IOException, InstallException {
            this.disc = disc;
            byte[] pvd = new byte[SECTOR];
            disc.readFully(16L * SECTOR, pvd, SECTOR);
            if (pvd[0] != 1 || pvd[1] != 'C' || pvd[2] != 'D' || pvd[3] != '0' || pvd[4] != '0' || pvd[5] != '1')
                throw new InstallException("not an ISO 9660 disc image");
            root = record(pvd, 156);
        }

        Entry root() { return root; }

        private static Entry record(byte[] data, int at) {
            int nameLength = data[at + 32] & 0xFF;
            String name = new String(data, at + 33, nameLength, StandardCharsets.ISO_8859_1);
            int semicolon = name.indexOf(';');
            if (semicolon >= 0) name = name.substring(0, semicolon);
            return new Entry(name, le32(data, at + 2), le32(data, at + 10) & 0xFFFFFFFFL,
                (data[at + 25] & 2) != 0);
        }

        List<Entry> list(Entry folder) throws IOException {
            List<Entry> out = new ArrayList<>();
            if (folder.size <= 0 || folder.size > (16L << 20)) return out;
            byte[] data = new byte[(int) folder.size];
            disc.readFully((long) folder.lba * SECTOR, data, data.length);
            int at = 0;
            while (at < data.length) {
                int length = data[at] & 0xFF;
                if (length == 0) {
                    // Records never cross a sector; the rest of this one is padding.
                    at = (at / SECTOR + 1) * SECTOR;
                    continue;
                }
                if (at + 33 > data.length) break;
                int nameLength = data[at + 32] & 0xFF;
                // Skip "." and ".." (a single 0x00 or 0x01 byte as the name).
                if (!(nameLength == 1 && (data[at + 33] == 0 || data[at + 33] == 1)))
                    out.add(record(data, at));
                at += length;
            }
            return out;
        }

        Entry find(Entry folder, String name) throws IOException {
            for (Entry entry : list(folder)) if (entry.name.equalsIgnoreCase(name)) return entry;
            return null;
        }

        byte[] read(Entry file) throws IOException {
            if (file.size > (64L << 20)) throw new IOException(file.name + " is too large");
            byte[] data = new byte[(int) file.size];
            disc.readFully((long) file.lba * SECTOR, data, data.length);
            return data;
        }
    }
}
