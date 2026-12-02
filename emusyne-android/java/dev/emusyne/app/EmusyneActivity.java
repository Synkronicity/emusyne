package dev.emusyne.app;

import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.provider.Settings;

import java.io.File;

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
        String path = null;
        if (resultCode == RESULT_OK && data != null && data.getData() != null) {
            path = storagePath(data.getData(), pickKind == 0);
            // ACTION_CREATE_DOCUMENT has already made the file, empty.
            if (path != null && pickKind == 2) {
                File made = new File(path);
                if (made.isFile() && made.length() == 0) made.delete();
            }
        }
        finishPick(path);
    }

    /** A picked document's path on the device's storage, which all-files access reads as files. */
    private static String storagePath(Uri uri, boolean tree) {
        try {
            String id = tree ? DocumentsContract.getTreeDocumentId(uri) : DocumentsContract.getDocumentId(uri);
            if (STORAGE_AUTHORITY.equals(uri.getAuthority())) {
                int colon = id.indexOf(':');
                String volume = colon < 0 ? id : id.substring(0, colon);
                String rest = colon < 0 ? "" : id.substring(colon + 1);
                String root = "primary".equalsIgnoreCase(volume)
                        ? Environment.getExternalStorageDirectory().getPath() : "/storage/" + volume;
                return rest.isEmpty() ? root : root + "/" + rest;
            }
            if ("com.android.providers.downloads.documents".equals(uri.getAuthority()) && id.startsWith("raw:"))
                return id.substring(4);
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
