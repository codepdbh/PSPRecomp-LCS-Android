package com.psprecomp.vcs;

import android.content.Context;
import android.content.SharedPreferences;
import android.net.Uri;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Custom Vulkan driver packages, in the format the Adreno driver community
 * publishes them (a .zip with the driver .so and a meta.json naming it, as used
 * by Skyline, Yuzu and their successors). Each one is unpacked into its own
 * folder under files/gpu_drivers, which is private to the app: the linker only
 * loads a driver from there, never from shared storage.
 */
final class GpuDrivers {
    /** One installed package. */
    static final class Driver {
        final File folder;
        final String name, version, libraryName;
        Driver(File folder, String name, String version, String libraryName) {
            this.folder = folder; this.name = name; this.version = version; this.libraryName = libraryName;
        }
        String label() {
            return version.isEmpty() ? name : name + " — " + version;
        }
    }

    private static final String PREFS = "gpu_driver";
    private static final String KEY_SELECTED = "selected";
    private static final String META = "meta.json";
    // Driver packages are a few tens of MB; anything far bigger is not one.
    private static final long MAX_PACKAGE_BYTES = 256L * 1024 * 1024;

    private final Context context;

    GpuDrivers(Context context) {
        this.context = context;
    }

    private File root() {
        return new File(context.getFilesDir(), "gpu_drivers");
    }

    List<Driver> installed() {
        List<Driver> drivers = new ArrayList<>();
        File[] folders = root().listFiles(File::isDirectory);
        if (folders == null) return drivers;
        for (File folder : folders) {
            Driver driver = read(folder);
            if (driver != null) drivers.add(driver);
        }
        Collections.sort(drivers, (a, b) -> a.label().compareToIgnoreCase(b.label()));
        return drivers;
    }

    /** The chosen driver, or null for the system one (also when the chosen one is gone). */
    Driver selected() {
        String folder = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(KEY_SELECTED, null);
        return folder == null ? null : read(new File(root(), folder));
    }

    /** Null selects the system driver. */
    void select(Driver driver) {
        SharedPreferences.Editor editor = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit();
        if (driver == null) editor.remove(KEY_SELECTED);
        else editor.putString(KEY_SELECTED, driver.folder.getName());
        editor.apply();
    }

    void remove(Driver driver) {
        Driver current = selected();
        if (current != null && current.folder.equals(driver.folder)) select(null);
        deleteTree(driver.folder);
    }

    /**
     * Unpacks a driver package. Returns the installed driver; throws with a
     * message for the player when the file is not a usable package.
     */
    Driver install(Uri uri) throws IOException {
        File root = root();
        if (!root.isDirectory() && !root.mkdirs()) throw new IOException("cannot create " + root);
        File staging = new File(root, ".staging-" + System.nanoTime());
        if (!staging.mkdirs()) throw new IOException("cannot create " + staging);
        try {
            long total = 0;
            try (InputStream raw = context.getContentResolver().openInputStream(uri)) {
                if (raw == null) throw new IOException("cannot open the file");
                ZipInputStream zip = new ZipInputStream(raw);
                byte[] buffer = new byte[64 * 1024];
                for (ZipEntry entry; (entry = zip.getNextEntry()) != null; ) {
                    if (entry.isDirectory()) continue;
                    // Packages are flat; keep only the file name so no entry
                    // can write outside the staging folder.
                    String name = new File(entry.getName()).getName();
                    if (name.isEmpty() || name.startsWith(".")) continue;
                    try (OutputStream out = new FileOutputStream(new File(staging, name))) {
                        for (int n; (n = zip.read(buffer)) > 0; ) {
                            total += n;
                            if (total > MAX_PACKAGE_BYTES) throw new IOException("the package is too large");
                            out.write(buffer, 0, n);
                        }
                    }
                }
            }
            Driver driver = read(staging);
            if (driver == null)
                throw new IOException("not a driver package (needs meta.json and the driver .so it names)");
            File target = new File(root, folderName(driver.name, driver.version));
            if (target.exists()) deleteTree(target);
            if (!staging.renameTo(target)) throw new IOException("cannot move the driver into place");
            return read(target);
        } finally {
            if (staging.exists()) deleteTree(staging);
        }
    }

    private static Driver read(File folder) {
        File meta = new File(folder, META);
        if (!meta.isFile()) return null;
        try {
            JSONObject json = new JSONObject(new String(Files.readAllBytes(meta.toPath()), StandardCharsets.UTF_8));
            String library = new File(json.optString("libraryName", "")).getName();
            if (library.isEmpty() || !new File(folder, library).isFile()) return null;
            String name = json.optString("name", "").trim();
            if (name.isEmpty()) name = library;
            return new Driver(folder, name, json.optString("driverVersion", "").trim(), library);
        } catch (IOException | JSONException e) {
            return null;
        }
    }

    private static String folderName(String name, String version) {
        String raw = (name + "-" + version).replaceAll("[^A-Za-z0-9._-]+", "_");
        if (raw.length() > 80) raw = raw.substring(0, 80);
        return raw.isEmpty() || raw.startsWith(".") ? "driver_" + System.currentTimeMillis() : raw;
    }

    private static void deleteTree(File file) {
        File[] children = file.listFiles();
        if (children != null) for (File child : children) deleteTree(child);
        //noinspection ResultOfMethodCallIgnored
        file.delete();
    }
}
