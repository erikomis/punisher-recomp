package io.github.erikomis.punisher;

import android.os.Bundle;
import android.util.Log;
import android.view.Display;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.util.HashMap;
import java.util.Map;

import org.libsdl.app.SDLActivity;

/**
 * The game: SDL2's activity running the recompiled title in libmain.so.
 * Everything else -- where the disc image is, the log, the settings -- is
 * the native side's (game/src/host_android.c); this adds the on-screen
 * controls (TouchControls) above SDL's surface.
 */
public class PunisherActivity extends SDLActivity {
    private TouchControls touch;

    @Override
    protected String[] getLibraries() {
        return new String[] { "c++_shared", "SDL2", "main" };
    }

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        // A game played with a pad: the screen must not dim under it.
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        hideSystemBars();
        Map<String, String> env = readEnv();
        preferDisplayRate(env.get("PUNISHER_DISPLAY_HZ"));
        if (mLayout != null) {
            touch = new TouchControls(this, env);
            mLayout.addView(touch, new ViewGroup.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }
    }

    /* Start + Back held for two seconds (game/src/host_controllers.c): the
     * native side sends this, then ends the process. Close the task here so
     * the game leaves the screen and the recents list with it. */
    static final int COMMAND_QUIT = COMMAND_USER + 1;   /* PUNISHER_ANDROID_QUIT */

    @Override
    protected boolean onUnhandledMessage(int command, Object param) {
        if (command == COMMAND_QUIT) {
            finishAndRemoveTask();
            return true;
        }
        return super.onUnhandledMessage(command, param);
    }

    @Override
    protected void onDestroy() {
        if (touch != null)
            touch.release();
        super.onDestroy();
    }

    /* PUNISHER_DISPLAY_HZ=60 asks the display for its 60 Hz mode at the same
     * resolution while the game runs: the title presents 60 frames a second,
     * and a 120 Hz panel refreshing twice per frame costs the screen and the
     * compositor power, which on a tablet is heat. Off by default: below
     * 60 fps a 120 Hz panel shows each frame for 16.7 or 25 ms where a 60 Hz
     * one shows 16.7 or 33 ms, so it is the smoother of the two until the
     * game holds 60. Unset or 0 leaves the system's choice. */
    private void preferDisplayRate(String want) {
        float hz;
        try {
            hz = want == null ? 0f : Float.parseFloat(want.trim());
        } catch (NumberFormatException e) {
            hz = 0f;
        }
        if (hz <= 0f)
            return;
        Display d = getWindowManager().getDefaultDisplay();
        Display.Mode cur = d.getMode(), best = null;
        for (Display.Mode m : d.getSupportedModes()) {
            if (m.getPhysicalWidth() != cur.getPhysicalWidth()
                    || m.getPhysicalHeight() != cur.getPhysicalHeight())
                continue;
            if (best == null || Math.abs(m.getRefreshRate() - hz) < Math.abs(best.getRefreshRate() - hz))
                best = m;
        }
        if (best == null || Math.abs(best.getRefreshRate() - hz) > 1f) {
            Log.i("Punisher", "display: no " + hz + " Hz mode, staying at " + cur.getRefreshRate());
            return;
        }
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        lp.preferredDisplayModeId = best.getModeId();
        getWindow().setAttributes(lp);
        Log.i("Punisher", "display: asked for mode " + best.getModeId() + " ("
                + best.getRefreshRate() + " Hz), was " + cur.getRefreshRate() + " Hz");
    }

    /* env.txt in the files folder, the same file the native side reads:
     * NAME=value lines, # for a comment. */
    private Map<String, String> readEnv() {
        Map<String, String> env = new HashMap<>();
        File dir = getExternalFilesDir(null);
        if (dir == null)
            dir = getFilesDir();
        try (BufferedReader r = new BufferedReader(new FileReader(new File(dir, "env.txt")))) {
            String line;
            while ((line = r.readLine()) != null) {
                line = line.trim();
                int eq = line.indexOf('=');
                if (line.startsWith("#") || eq <= 0)
                    continue;
                env.put(line.substring(0, eq).trim(), line.substring(eq + 1).trim());
            }
        } catch (java.io.IOException ignored) {
            /* No env.txt: every default. */
        }
        return env;
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus)
            hideSystemBars();
    }

    /* Full screen, the bars back only for a swipe from the edge. */
    private void hideSystemBars() {
        getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                | View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
    }
}
