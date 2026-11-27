package org.example.saildroid.lifecycle;

import android.app.Activity;
import android.app.ActivityManager;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.widget.TextView;
import java.util.List;

public final class SingleTopTargetActivity extends Activity {
    static int instances;
    static int newIntents;
    static int lastSeq;
    private boolean settled;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        instances++;
        lastSeq = getIntent().getIntExtra("seq", 0);
        TextView text = new TextView(this);
        text.setText("SingleTopTargetActivity seq=" + lastSeq);
        setContentView(text);
    }

    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        newIntents++;
        lastSeq = intent.getIntExtra("seq", 0);
    }

    @Override public void onResume() {
        super.onResume();
        if (settled || newIntents < 1) return;
        settled = true;
        new Handler().postDelayed(new Runnable() {
            public void run() {
                ActivityManager am = (ActivityManager) getSystemService(ACTIVITY_SERVICE);
                List<ActivityManager.RunningTaskInfo> tasks = am.getRunningTasks(1);
                int depth = tasks.isEmpty() ? 0 : tasks.get(0).numActivities;
                LifecycleApplication.require(instances == 1, "pending-single-top-instances=" + instances);
                LifecycleApplication.require(newIntents == 1, "pending-single-top-new-intents=" + newIntents);
                LifecycleApplication.require(lastSeq == 2, "pending-single-top-seq=" + lastSeq);
                LifecycleApplication.require(depth == LifecycleApplication.baseStackDepth + 1,
                        "pending-single-top-stack=" + depth);
                LifecycleApplication.singleTopChecked = true;
                System.err.println("LIFECYCLE=single_top_checked|instances=" + instances + "|new_intents=" + newIntents + "|stack=" + depth);
                finish();
            }
        }, 100);
    }
}
