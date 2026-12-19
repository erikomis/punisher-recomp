package io.github.erikomis.punisher;

import android.os.Bundle;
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
        if (mLayout != null) {
            touch = new TouchControls(this, readEnv());
            mLayout.addView(touch, new ViewGroup.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }
    }

    @Override
    protected void onDestroy() {
        if (touch != null)
            touch.release();
        super.onDestroy();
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
