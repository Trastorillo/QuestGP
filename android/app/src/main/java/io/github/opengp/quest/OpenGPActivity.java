// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.opengp.quest;

import android.content.Intent;
import android.os.Bundle;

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
