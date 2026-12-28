package io.github.erikomis.punisher;

import android.app.AlertDialog;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.BufferedWriter;
import java.io.File;
import java.io.FileReader;
import java.io.FileWriter;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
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

    /* Whether an activity already started the game in this process. The game
     * runs once a process (its memory, its threads and the emulated kernel
     * are set up for good), and quitting ends the process; but if a new
     * activity arrives while an old process is still alive -- started again
     * while the last one was still closing, or a process the system kept --
     * SDL would run the game a second time inside it: a black screen. Such a
     * start is passed on to a fresh process instead. */
    private static boolean sGameStarted;

    @Override
    protected String[] getLibraries() {
        return new String[] { "c++_shared", "SDL2", "main" };
    }

    @Override
    protected void onCreate(Bundle state) {
        if (sGameStarted) {
            super.onCreate(state);
            Log.w("Punisher", "the game already ran in this process: starting a fresh one");
            Intent i = getPackageManager().getLaunchIntentForPackage(getPackageName());
            if (i != null) {
                i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
                startActivity(i);
            }
            finish();
            Runtime.getRuntime().exit(0);
            return;
        }
        sGameStarted = true;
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
            addLanguageButton(env);
        }
    }

    /* Discreet top-right language pill (PT / EN) so the player can toggle
     * between Brazilian Portuguese and original English without touching files. */
    private void addLanguageButton(Map<String, String> env) {
        float dp = getResources().getDisplayMetrics().density;
        String lang = env.get("PUNISHER_LANG");
        boolean isEn = lang != null && lang.equalsIgnoreCase("en");
        TextView btn = new TextView(this);
        btn.setText(isEn ? "EN" : "PT");
        btn.setTextColor(0xCCFFFFFF);
        btn.setTextSize(11f);
        btn.setGravity(Gravity.CENTER);
        int padH = (int) (10 * dp), padV = (int) (4 * dp);
        btn.setPadding(padH, padV, padH, padV);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0x55000000);
        bg.setStroke((int) Math.max(1, dp), 0x66FFFFFF);
        bg.setCornerRadius(14 * dp);
        btn.setBackground(bg);
        btn.setOnClickListener(v -> showLanguageDialog());
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.gravity = Gravity.TOP | Gravity.END;
        lp.topMargin = (int) (10 * dp);
        lp.rightMargin = (int) (58 * dp);
        mLayout.addView(btn, lp);
    }

    private void showLanguageDialog() {
        File dir = getExternalFilesDir(null);
        if (dir == null) dir = getFilesDir();
        final File baseDir = dir;
        boolean hasPtBr = new File(baseDir, "data/tables.vpp").exists()
                || new File(baseDir, "data.ptbr_off/tables.vpp").exists();
        String cur = readEnv().get("PUNISHER_LANG");
        int checked = (cur != null && cur.equalsIgnoreCase("en")) ? 1 : 0;
        String[] items = new String[] {
                hasPtBr ? "Português (Brasil)" : "Português (Brasil) [mod não instalado]",
                "English (Original)"
        };
        new AlertDialog.Builder(this)
                .setTitle("Idioma / Language")
                .setSingleChoiceItems(items, checked, (dlg, which) -> {
                    dlg.dismiss();
                    if (which == 0 && !hasPtBr) {
                        Toast.makeText(this,
                                "Instale o pacote PT-BR via build_ptbr_mod.py --push-android",
                                Toast.LENGTH_LONG).show();
                        return;
                    }
                    String target = (which == 1) ? "en" : "pt-br";
                    saveEnvKey(baseDir, "PUNISHER_LANG", target);
                    Toast.makeText(this,
                            which == 1 ? "Switching to English..." : "Mudando para Português (BR)...",
                            Toast.LENGTH_SHORT).show();
                    Intent i = getPackageManager().getLaunchIntentForPackage(getPackageName());
                    if (i != null) {
                        i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
                        startActivity(i);
                    }
                    finish();
                    Runtime.getRuntime().exit(0);
                })
                .setNegativeButton("Cancelar", (dlg, w) -> hideSystemBars())
                .setOnDismissListener(d -> hideSystemBars())
                .show();
    }

    private void saveEnvKey(File dir, String key, String value) {
        File f = new File(dir, "env.txt");
        List<String> lines = new ArrayList<>();
        boolean replaced = false;
        if (f.exists()) {
            try (BufferedReader r = new BufferedReader(new FileReader(f))) {
                String line;
                while ((line = r.readLine()) != null) {
                    String t = line.trim();
                    if (!t.startsWith("#") && t.startsWith(key + "=")) {
                        lines.add(key + "=" + value);
                        replaced = true;
                    } else {
                        lines.add(line);
                    }
                }
            } catch (java.io.IOException ignored) {}
        }
        if (!replaced) lines.add(key + "=" + value);
        try (BufferedWriter w = new BufferedWriter(new FileWriter(f, false))) {
            for (String l : lines) {
                w.write(l);
                w.newLine();
            }
        } catch (java.io.IOException e) {
            Log.e("Punisher", "failed to write env.txt", e);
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
