// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.opengp.quest;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;

import java.io.File;

// Starts the game again after its process has ended (OpenGPActivity.restartGame).
public class RestartActivity extends Activity {
    private int tries = 0;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        final int pid = getIntent().getIntExtra("pid", -1);
        final Handler handler = new Handler(Looper.getMainLooper());
        handler.post(new Runnable() {
            @Override
            public void run() {
                boolean alive = pid > 0 && new File("/proc/" + pid).exists();
                if (alive && ++tries < 50) {
                    handler.postDelayed(this, 100);
                    return;
                }
                Intent intent = new Intent(RestartActivity.this, OpenGPActivity.class);
                intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
                startActivity(intent);
                finish();
            }
        });
    }
}
