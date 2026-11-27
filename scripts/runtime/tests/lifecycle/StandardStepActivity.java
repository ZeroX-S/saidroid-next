package org.example.saildroid.lifecycle;

import android.app.Activity;
import android.app.ActivityManager;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.widget.TextView;
import java.util.ArrayList;
import java.util.List;

public final class StandardStepActivity extends Activity {
    static final List<StandardStepActivity> instances = new ArrayList<StandardStepActivity>();
    static int newIntents;
    private int step;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        instances.add(this);
        step = getIntent().getIntExtra("step", 0);
        TextView text = new TextView(this);
        text.setText("StandardStepActivity step=" + step);
        setContentView(text);
    }

    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        newIntents++;
    }

    @Override public void onResume() {
        super.onResume();
        if (step == 1 && instances.size() == 1) {
            new Handler().postDelayed(new Runnable() {
                public void run() {
                    LifecycleApplication.transition = true;
                    startActivity(new Intent(StandardStepActivity.this, StandardStepActivity.class)
                            .putExtra("step", 2));
                }
            }, 100);
        } else if (step == 2) {
            new Handler().postDelayed(new Runnable() {
                public void run() {
                    ActivityManager am = (ActivityManager) getSystemService(ACTIVITY_SERVICE);
                    List<ActivityManager.RunningTaskInfo> tasks = am.getRunningTasks(1);
                    int depth = tasks.isEmpty() ? 0 : tasks.get(0).numActivities;
                    LifecycleApplication.require(instances.size() == 2, "standard-same-component-instances=" + instances.size());
                    LifecycleApplication.require(newIntents == 0, "standard-unexpected-new-intent=" + newIntents);
                    LifecycleApplication.require(depth == LifecycleApplication.baseStackDepth + 2,
                            "standard-stack-depth=" + depth + "-expected=" + (LifecycleApplication.baseStackDepth + 2));
                    LifecycleApplication.standardStackChecked = true;
                    System.err.println("LIFECYCLE=standard_stack_checked|instances=" + instances.size() + "|stack=" + depth);
                    for (int i = instances.size() - 1; i >= 0; i--) {
                        instances.get(i).finish();
                    }
                }
            }, 100);
        }
    }
}
