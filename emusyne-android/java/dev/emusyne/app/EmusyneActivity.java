package dev.emusyne.app;

import android.content.Intent;

import org.libsdl.app.SDLActivity;

/**
 * Emusyne: SDL's activity running the GUI from libmain.so, which links SDL statically.
 *
 * Command-line arguments come from the launching intent's "args" string array:
 *   adb shell am start -n dev.emusyne.app/.EmusyneActivity --esa args --machine,/path/to.xmachine
 */
public class EmusyneActivity extends SDLActivity {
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
}
