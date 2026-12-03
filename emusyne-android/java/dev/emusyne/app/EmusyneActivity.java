package dev.emusyne.app;

import android.content.ContentUris;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.provider.MediaStore;
import android.provider.OpenableColumns;
import android.provider.Settings;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;

import org.libsdl.app.SDLActivity;

/**
 * Emusyne: SDL's activity running the GUI from libmain.so, which links SDL statically.
 *
 * Command-line arguments come from the launching intent's "args" string array:
 *   adb shell am start -n dev.emusyne.app/.EmusyneActivity --esa args --machine,/path/to.xmachine
 */
public class EmusyneActivity extends SDLActivity {
    private static final int PICK_REQUEST = 0x4501;
    private static final String STORAGE_AUTHORITY = "com.android.externalstorage.documents";
    private final Object pickLock = new Object();
    private String pickResult;
    private boolean pickDone;
    private int pickKind;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        // SDL's thread starts once the activity is resumed, so access granted here is in place before it reads
        // its home folder.
        if (Build.VERSION.SDK_INT >= 30 && !Environment.isExternalStorageManager()) {
            try {
                startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                                         Uri.parse("package:" + getPackageName())));
            } catch (Exception e) {
                try {
                    startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                } catch (Exception ignored) {
                }
            }
        }
    }

    @Override
    protected String[] getLibraries() {
        return new String[] { "main" };
    }

    @Override
    protected String[] getArguments() {
        String[] args = getIntent().getStringArrayExtra("args");
        return args != null ? args : new String[0];
    }

    /** The GUI's File, Open in Headset: the headset's activity (EmusyneXrActivity) with these arguments. */
    public void openHeadset(String[] args) {
        Intent intent = new Intent(this, EmusyneXrActivity.class);
        intent.putExtra("args", args);
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        startActivity(intent);
    }

    public boolean isHeadset() {
        // A Quest declares its own feature, not Android's head tracking.
        return getPackageManager().hasSystemFeature("android.hardware.vr.headtracking")
            || getPackageManager().hasSystemFeature("oculus.hardware.standalone_vr");
    }

    /**
     * The GUI's file and folder dialogs: kind 0 a folder, 1 a file to open, 2 a file to save. Called on SDL's
     * thread, which waits here while the system's picker is up; the picked file's path, or null.
     */
    public String pickPath(int kind, String start, String name) {
        synchronized (pickLock) {
            pickDone = false;
            pickResult = null;
            pickKind = kind;
        }
        runOnUiThread(() -> {
            Intent intent;
            if (kind == 0) {
                intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            } else {
                intent = new Intent(kind == 1 ? Intent.ACTION_OPEN_DOCUMENT : Intent.ACTION_CREATE_DOCUMENT);
                intent.addCategory(Intent.CATEGORY_OPENABLE);
                intent.setType(kind == 1 ? "*/*" : "application/octet-stream");
                if (kind == 2 && name != null && !name.isEmpty()) intent.putExtra(Intent.EXTRA_TITLE, name);
            }
            Uri initial = documentUri(start);
            if (initial != null) intent.putExtra(DocumentsContract.EXTRA_INITIAL_URI, initial);
            try {
                startActivityForResult(intent, PICK_REQUEST);
            } catch (Exception e) {
                finishPick(null);
            }
        });
        synchronized (pickLock) {
            while (!pickDone) {
                try {
                    pickLock.wait();
                } catch (InterruptedException e) {
                    return null;
                }
            }
            return pickResult;
        }
    }

    private void finishPick(String path) {
        synchronized (pickLock) {
            pickResult = path;
            pickDone = true;
            pickLock.notifyAll();
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (requestCode != PICK_REQUEST) {
            super.onActivityResult(requestCode, resultCode, data);
            return;
        }
        if (resultCode != RESULT_OK || data == null || data.getData() == null) {
            finishPick(null);
            return;
        }
        Uri uri = data.getData();
        String path = storagePath(uri, pickKind == 0);
        // ACTION_CREATE_DOCUMENT has already made the file, empty.
        if (path != null && pickKind == 2) {
            File made = new File(path);
            if (made.isFile() && made.length() == 0) made.delete();
        }
        if (pickKind != 1 || (path != null && new File(path).canRead())) {
            finishPick(path);
            return;
        }
        // A file with no path this app can read (a cloud drive's, or shared storage without all-files access):
        // a copy of it in the app's own folder, made off the UI thread.
        new Thread(() -> finishPick(copyToApp(uri)), "pick-copy").start();
    }

    private String copyToApp(Uri uri) {
        String name = null;
        try (Cursor c = getContentResolver().query(uri, new String[] { OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            if (c != null && c.moveToFirst()) name = c.getString(0);
        } catch (Exception ignored) {
        }
        if (name == null || name.isEmpty()) name = "picked";
        File folder = new File(getFilesDir(), "picked");
        if (!folder.isDirectory() && !folder.mkdirs()) return null;
        File copy = new File(folder, name.replace('/', '_'));
        try (InputStream in = getContentResolver().openInputStream(uri); OutputStream out = new FileOutputStream(copy)) {
            if (in == null) return null;
            byte[] buffer = new byte[1 << 16];
            for (int n; (n = in.read(buffer)) > 0; ) out.write(buffer, 0, n);
            return copy.getPath();
        } catch (Exception e) {
            copy.delete();
            return null;
        }
    }

    private String dataColumn(Uri uri) {
        try (Cursor c = getContentResolver().query(uri, new String[] { MediaStore.MediaColumns.DATA }, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                String path = c.getString(0);
                if (path != null && new File(path).exists()) return path;
            }
        } catch (Exception ignored) {
        }
        return null;
    }

    /** A picked document's path on the device's storage, which all-files access reads as files. */
    private String storagePath(Uri uri, boolean tree) {
        try {
            String id = tree ? DocumentsContract.getTreeDocumentId(uri) : DocumentsContract.getDocumentId(uri);
            String authority = uri.getAuthority();
            if (STORAGE_AUTHORITY.equals(authority)) {
                int colon = id.indexOf(':');
                String volume = colon < 0 ? id : id.substring(0, colon);
                String rest = colon < 0 ? "" : id.substring(colon + 1);
                String root = "primary".equalsIgnoreCase(volume)
                        ? Environment.getExternalStorageDirectory().getPath() : "/storage/" + volume;
                return rest.isEmpty() ? root : root + "/" + rest;
            }
            if ("com.android.providers.downloads.documents".equals(authority)) {
                if (id.startsWith("raw:")) return id.substring(4);
                if (tree && "downloads".equals(id))
                    return Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS).getPath();
                // Android 10 and later: a MediaStore row's id; before, the downloads provider's.
                if (id.startsWith("msf:"))
                    return dataColumn(ContentUris.withAppendedId(MediaStore.Files.getContentUri("external"), Long.parseLong(id.substring(4))));
                if (id.matches("[0-9]+"))
                    return dataColumn(ContentUris.withAppendedId(Uri.parse("content://downloads/public_downloads"), Long.parseLong(id)));
            }
            if ("com.android.providers.media.documents".equals(authority)) {
                int colon = id.indexOf(':');
                return dataColumn(ContentUris.withAppendedId(MediaStore.Files.getContentUri("external"), Long.parseLong(id.substring(colon + 1))));
            }
            if (!tree) return dataColumn(uri);
        } catch (Exception ignored) {
        }
        return null;
    }

    private static Uri documentUri(String path) {
        if (path == null || path.isEmpty()) return null;
        File file = new File(path);
        if (!file.isDirectory()) file = file.getParentFile();
        String root = Environment.getExternalStorageDirectory().getPath();
        if (file == null || !file.getPath().startsWith(root)) return null;
        String rest = file.getPath().substring(root.length());
        while (rest.startsWith("/")) rest = rest.substring(1);
        return DocumentsContract.buildDocumentUri(STORAGE_AUTHORITY, "primary:" + rest);
    }
}
