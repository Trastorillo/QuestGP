// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.opengp.quest;

import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.provider.Settings;

import org.libsdl.app.SDLActivity;

// SDL's activity around libmain.so (the game, cpp/android_main.cpp). The game reads its disc
// image from Android/data/io.github.opengp.quest/files/ISO and keeps user/ next to it.
public class OpenGPActivity extends SDLActivity {
    @Override
    protected String[] getLibraries() {
        // The games (libmkgp2.so, libmkgp1.so) are loaded by libmain once chosen.
        return new String[] { "SDL3", "opengp_xr", "main" };
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        // Make sure the folders exist (and the system created Android/data/<package>/files).
        java.io.File files = getExternalFilesDir(null);
        if (files != null) {
            new java.io.File(files, "ISO").mkdirs();
            new java.io.File(files, "user").mkdirs();
        }
        super.onCreate(savedInstanceState);
        // The disc images may be in the headset's Downloads folder: that needs
        // "all files access". Asked for once, only when the app's own ISO
        // folder holds no image (it can also be given with adb: appops set
        // io.github.opengp.quest MANAGE_EXTERNAL_STORAGE allow).
        if (Build.VERSION.SDK_INT >= 30 && !Environment.isExternalStorageManager() && !hasOwnImage(files)
                && !getPreferences(MODE_PRIVATE).getBoolean("asked_all_files", false)) {
            getPreferences(MODE_PRIVATE).edit().putBoolean("asked_all_files", true).apply();
            try {
                startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                        Uri.parse("package:" + getPackageName())));
            } catch (Exception e) {
                // No such screen: the images go in Android/data/io.github.opengp.quest/files/ISO.
            }
        }
    }

    private static boolean hasOwnImage(java.io.File files) {
        if (files == null) return false;
        java.io.File[] list = new java.io.File(files, "ISO").listFiles();
        if (list == null) return false;
        for (java.io.File f : list) {
            String n = f.getName().toLowerCase();
            if (n.endsWith(".iso") || n.endsWith(".gcm")) return true;
        }
        return false;
    }

    // The native side's restart (os::restart_process): the arguments are already written; this
    // starts RestartActivity, which waits for this process to end and starts the game again.
    // The caller exits right after.
    public void restartGame() {
        Intent intent = new Intent(this, RestartActivity.class);
        intent.putExtra("pid", android.os.Process.myPid());
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        startActivity(intent);
    }
}
