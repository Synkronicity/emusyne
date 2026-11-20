package dev.emusyne.app;

/**
 * Emusyne in a headset: the GUI drawn through OpenXR (--xr), a game's Xbox display in stereo, in a process
 * of its own. Its arguments are the launching intent's "args", as EmusyneActivity's:
 *   adb shell am start -n dev.emusyne.app/.EmusyneXrActivity --esa args --load,xbox:/path/to/disc.iso
 */
public class EmusyneXrActivity extends EmusyneActivity {
    @Override
    protected String[] getArguments() {
        String[] args = super.getArguments();
        String[] all = new String[args.length + 1];
        all[0] = "--xr";
        System.arraycopy(args, 0, all, 1, args.length);
        return all;
    }
}
