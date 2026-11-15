package com.psprecomp.vcs;

import android.content.ContentResolver;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.provider.DocumentsContract;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Date;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * Imports the game's own saves (PSP SAVEDATA folders, as written by a PSP or by
 * PPSSPP) into this app's SAVEDATA folder.
 *
 * The user picks a folder: a single save folder (ULUS10041S0), the SAVEDATA
 * folder holding them, or anything up to three levels above it (PSP, the memory
 * stick root). Encrypted data files are decrypted with the game's key, because
 * this app keeps its saves unencrypted; PARAM.SFO is not copied, since it would
 * still describe the file as encrypted. A save that already exists here is
 * moved to files/savedata_backup/ first, never overwritten in place.
 */
final class SaveImporter {
    private static final long MAX_FILE_BYTES = 16L * 1024 * 1024;
    private static final int SEARCH_DEPTH = 3;
    private static final String[] AUXILIARY = {"ICON0.PNG", "ICON1.PMF", "PIC1.PNG", "SND0.AT3"};

    /** What happened, for the message shown afterwards. */
    static final class Result {
        final List<String> imported = new ArrayList<>();
        final List<String> failed = new ArrayList<>();
    }

    private final Context context;
    private final ContentResolver resolver;
    private final String gameId;
    private final byte[] gameKey;

    SaveImporter(Context context, String gameId, String gameKeyHex) {
        this.context = context;
        this.resolver = context.getContentResolver();
        this.gameId = gameId.toUpperCase(Locale.ROOT);
        this.gameKey = gameKeyHex == null || gameKeyHex.isEmpty() ? null : PspSaveCrypto.hex(gameKeyHex);
    }

    static File saveRoot(Context context) {
        return new File(context.getFilesDir(), "SAVEDATA");
    }

    Result importTree(Uri tree) throws IOException {
        Result result = new Result();
        Doc root = new Doc(DocumentsContract.getTreeDocumentId(tree), "", true);
        List<Doc> saves = findSaveFolders(tree, root);
        String stamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date());
        for (Doc save : saves) {
            String name = canonicalName(save.name);
            try {
                importSave(tree, save, name, stamp);
                result.imported.add(name.substring(gameId.length()));
            } catch (IOException | PspSaveCrypto.BadSaveException e) {
                result.failed.add(name + ": " + e.getMessage());
            }
        }
        return result;
    }

    private static final class Doc {
        final String id;
        final String name;
        final boolean directory;
        final long lastModified; // ms since the epoch, 0 when unknown

        Doc(String id, String name, boolean directory) {
            this(id, name, directory, 0);
        }

        Doc(String id, String name, boolean directory, long lastModified) {
            this.id = id;
            this.name = name;
            this.directory = directory;
            this.lastModified = lastModified;
        }
    }

    private List<Doc> children(Uri tree, String parentId) {
        List<Doc> out = new ArrayList<>();
        Uri uri = DocumentsContract.buildChildDocumentsUriUsingTree(tree, parentId);
        String[] columns = {DocumentsContract.Document.COLUMN_DOCUMENT_ID,
            DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE,
            DocumentsContract.Document.COLUMN_LAST_MODIFIED};
        try (Cursor cursor = resolver.query(uri, columns, null, null, null)) {
            while (cursor != null && cursor.moveToNext()) {
                out.add(new Doc(cursor.getString(0), cursor.getString(1),
                    DocumentsContract.Document.MIME_TYPE_DIR.equals(cursor.getString(2)),
                    cursor.isNull(3) ? 0 : cursor.getLong(3)));
            }
        }
        return out;
    }

    private boolean isSaveFolder(String name) {
        return name != null && name.toUpperCase(Locale.ROOT).startsWith(gameId)
            && name.length() > gameId.length() && name.length() <= gameId.length() + 20
            && !name.contains("/") && !name.contains("..");
    }

    private List<Doc> findSaveFolders(Uri tree, Doc root) {
        List<Doc> found = new ArrayList<>();
        // The picked folder may itself be one save. Its display name comes from
        // the provider, not from the tree id, so ask for it.
        String rootName = displayName(tree, root.id);
        if (isSaveFolder(rootName)) {
            found.add(new Doc(root.id, rootName, true));
            return found;
        }
        ArrayDeque<Doc> level = new ArrayDeque<>();
        level.add(root);
        for (int depth = 0; depth < SEARCH_DEPTH && !level.isEmpty(); depth++) {
            ArrayDeque<Doc> next = new ArrayDeque<>();
            for (Doc folder : level) {
                for (Doc child : children(tree, folder.id)) {
                    if (!child.directory) continue;
                    if (isSaveFolder(child.name)) found.add(child);
                    else next.add(child);
                }
            }
            if (!found.isEmpty()) break; // the shallowest level with saves wins
            level = next;
        }
        return found;
    }

    private String displayName(Uri tree, String documentId) {
        Uri uri = DocumentsContract.buildDocumentUriUsingTree(tree, documentId);
        try (Cursor cursor = resolver.query(uri,
                new String[]{DocumentsContract.Document.COLUMN_DISPLAY_NAME}, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) return cursor.getString(0);
        } catch (RuntimeException ignored) {
            // Providers may refuse a query on the root; it is then not a save.
        }
        return null;
    }

    /** ULUS10041S1 whatever case the folder was given in; the rest as it was. */
    private String canonicalName(String name) {
        return gameId + name.substring(gameId.length());
    }

    private byte[] read(Uri tree, Doc file) throws IOException {
        Uri uri = DocumentsContract.buildDocumentUriUsingTree(tree, file.id);
        try (InputStream in = resolver.openInputStream(uri)) {
            if (in == null) throw new IOException("cannot open " + file.name);
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buffer = new byte[64 * 1024];
            long total = 0;
            for (int n; (n = in.read(buffer)) > 0; ) {
                total += n;
                if (total > MAX_FILE_BYTES) throw new IOException(file.name + " is too large");
                out.write(buffer, 0, n);
            }
            return out.toByteArray();
        }
    }

    private void importSave(Uri tree, Doc save, String name, String stamp)
            throws IOException, PspSaveCrypto.BadSaveException {
        Map<String, Doc> files = new HashMap<>();
        for (Doc child : children(tree, save.id))
            if (!child.directory) files.put(child.name.toUpperCase(Locale.ROOT), child);

        ParamSfo sfo = files.containsKey("PARAM.SFO")
            ? ParamSfo.parse(read(tree, files.get("PARAM.SFO"))) : new ParamSfo();
        int mode = PspSaveCrypto.modeFromParams(sfo.paramsFlag);

        // Data files: those PARAM.SFO lists, else the usual DATA.BIN.
        List<String> dataFiles = new ArrayList<>(sfo.fileHashes.keySet());
        if (dataFiles.isEmpty() && files.containsKey("DATA.BIN")) dataFiles.add("DATA.BIN");
        if (dataFiles.isEmpty()) throw new IOException("no save data in this folder");

        File root = saveRoot(context);
        File staging = new File(context.getFilesDir(), "savedata_import");
        deleteRecursively(staging);
        File target = new File(staging, name);
        if (!target.mkdirs()) throw new IOException("cannot create " + target);

        // Keep the save's own dates: the game loads the newest save at boot,
        // judged by the folder's modification time.
        long newest = save.lastModified;
        for (String dataName : dataFiles) {
            Doc doc = files.get(dataName.toUpperCase(Locale.ROOT));
            if (doc == null) throw new IOException(dataName + " is missing");
            byte[] bytes = read(tree, doc);
            if (mode != 0) bytes = PspSaveCrypto.decrypt(bytes, mode, gameKey, sfo.fileHashes.get(dataName));
            File out = new File(target, dataName.toUpperCase(Locale.ROOT));
            write(out, bytes);
            keepDate(out, doc.lastModified);
            newest = Math.max(newest, doc.lastModified);
        }
        for (String aux : AUXILIARY) {
            Doc doc = files.get(aux);
            if (doc == null) continue;
            File out = new File(target, aux);
            write(out, read(tree, doc));
            keepDate(out, doc.lastModified);
        }

        File existing = new File(root, name);
        if (existing.exists()) {
            File backup = new File(new File(new File(context.getFilesDir(), "savedata_backup"), stamp), name);
            backup.getParentFile().mkdirs();
            if (!existing.renameTo(backup)) throw new IOException("cannot back up the existing " + name);
        }
        root.mkdirs();
        if (!target.renameTo(existing)) throw new IOException("cannot move " + name + " into place");
        keepDate(existing, newest);
        deleteRecursively(staging);
    }

    private static void keepDate(File file, long lastModified) {
        //noinspection ResultOfMethodCallIgnored
        if (lastModified > 0) file.setLastModified(lastModified);
    }

    private static void write(File file, byte[] bytes) throws IOException {
        try (OutputStream out = new FileOutputStream(file)) {
            out.write(bytes);
        }
    }

    private static void deleteRecursively(File file) {
        File[] children = file.listFiles();
        if (children != null) for (File child : children) deleteRecursively(child);
        //noinspection ResultOfMethodCallIgnored
        file.delete();
    }

    /** The two PARAM.SFO entries that matter here. */
    static final class ParamSfo {
        int paramsFlag;                               // SAVEDATA_PARAMS[0]
        final Map<String, byte[]> fileHashes = new HashMap<>(); // SAVEDATA_FILE_LIST

        static ParamSfo parse(byte[] data) {
            ParamSfo sfo = new ParamSfo();
            if (data.length < 20 || data[0] != 0 || data[1] != 'P' || data[2] != 'S' || data[3] != 'F')
                return sfo;
            int keyTable = le32(data, 8), dataTable = le32(data, 12), count = le32(data, 16);
            for (int i = 0; i < count && 20 + 16 * i + 16 <= data.length; i++) {
                int entry = 20 + 16 * i;
                int keyOffset = le16(data, entry), length = le32(data, entry + 4);
                int valueOffset = dataTable + le32(data, entry + 12);
                String key = cString(data, keyTable + keyOffset);
                if (valueOffset < 0 || valueOffset + length > data.length) continue;
                if ("SAVEDATA_PARAMS".equals(key) && length > 0) {
                    sfo.paramsFlag = data[valueOffset] & 0xFF;
                } else if ("SAVEDATA_FILE_LIST".equals(key)) {
                    // 32-byte entries: name[13], hash[16], padding[3].
                    for (int at = valueOffset; at + 32 <= valueOffset + length; at += 32) {
                        String name = cString(data, at);
                        if (name.isEmpty() || name.length() > 12) continue;
                        byte[] hash = new byte[16];
                        System.arraycopy(data, at + 13, hash, 0, 16);
                        boolean blank = true;
                        for (byte b : hash) blank &= b == 0;
                        sfo.fileHashes.put(name, blank ? null : hash);
                    }
                }
            }
            return sfo;
        }

        private static int le16(byte[] d, int o) { return (d[o] & 0xFF) | (d[o + 1] & 0xFF) << 8; }

        private static int le32(byte[] d, int o) {
            return (d[o] & 0xFF) | (d[o + 1] & 0xFF) << 8 | (d[o + 2] & 0xFF) << 16 | (d[o + 3] & 0xFF) << 24;
        }

        private static String cString(byte[] d, int o) {
            int end = o;
            while (end < d.length && d[end] != 0) end++;
            return new String(d, o, Math.max(0, end - o), StandardCharsets.UTF_8);
        }
    }
}
