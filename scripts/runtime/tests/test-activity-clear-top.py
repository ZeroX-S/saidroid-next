from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[3]
JAVA_HOME = os.environ.get('JAVA_HOME')
JAVA = str(Path(JAVA_HOME) / 'bin/java') if JAVA_HOME else shutil.which('java')
JAVAC = str(Path(JAVA_HOME) / 'bin/javac') if JAVA_HOME else shutil.which('javac')
STUBS = {
    'android/content/ComponentName.java': '''
package android.content;
public class ComponentName {
    public final String packageName, name;
    public ComponentName(String packageName, String name) { this.packageName=packageName; this.name=name; }
}
''',
    'android/content/Intent.java': '''
package android.content;
public class Intent {
    public static final int FLAG_ACTIVITY_CLEAR_TOP=0x04000000, FLAG_ACTIVITY_SINGLE_TOP=0x20000000;
    public int flags;
    public Object album;
    public ComponentName component;
    public ClassLoader extrasClassLoader;
    public Intent() {}
    public Intent(Intent original) {
        flags=original.flags; album=original.album; component=original.component;
        extrasClassLoader=original.extrasClassLoader;
    }
    public int getFlags() { return flags; }
    public Intent setComponent(ComponentName value) { component=value; return this; }
    public void setExtrasClassLoader(ClassLoader loader) { extrasClassLoader=loader; }
}
''',
    'com/android/internal/content/ReferrerIntent.java': '''
package com.android.internal.content;
import android.content.Intent;
public class ReferrerIntent extends Intent {
    public final String mReferrer;
    public ReferrerIntent(Intent baseIntent, String referrer) {
        super(baseIntent);
        mReferrer = referrer;
    }
}
''',
    'android/content/pm/ActivityInfo.java': '''
package android.content.pm;
public class ActivityInfo {
    public static final int LAUNCH_MULTIPLE=0, LAUNCH_SINGLE_TOP=1, LAUNCH_SINGLE_TASK=2, LAUNCH_SINGLE_INSTANCE=3;
    public String packageName="fixture", name;
    public int launchMode;
}
''',
    'android/os/IBinder.java': '''
package android.os;
public interface IBinder {}
''',
    'android/os/RemoteException.java': '''
package android.os;
public class RemoteException extends Exception {}
''',
    'android/app/IApplicationThread.java': '''
package android.app;
public interface IApplicationThread {}
''',
    'android/app/Activity.java': '''
package android.app;
public class Activity {
    public static final int RESULT_CANCELED=0;
    public android.content.Intent delivered;
    public boolean finishing;
    public boolean isFinishing() { return finishing; }
    public ClassLoader getClassLoader() { return Activity.class.getClassLoader(); }
}
''',
    'android/app/servertransaction/ClientTransactionItem.java': '''
package android.app.servertransaction;
public abstract class ClientTransactionItem {}
''',
    'android/app/servertransaction/NewIntentItem.java': '''
package android.app.servertransaction;
import com.android.internal.content.ReferrerIntent;
import java.util.List;
public class NewIntentItem extends ClientTransactionItem {
    public final List<ReferrerIntent> intents;
    public final boolean resume;
    private NewIntentItem(List<ReferrerIntent> intents, boolean resume) {
        this.intents = intents;
        this.resume = resume;
    }
    public static NewIntentItem obtain(List<ReferrerIntent> intents, boolean resume) {
        return new NewIntentItem(intents, resume);
    }
}
''',
    'android/app/servertransaction/ClientTransaction.java': '''
package android.app.servertransaction;
import android.app.ActivityThread;
import android.app.IApplicationThread;
import android.os.IBinder;
import java.util.ArrayList;
import java.util.List;
public class ClientTransaction {
    public final IBinder activityToken;
    public final List<ClientTransactionItem> callbacks = new ArrayList<ClientTransactionItem>();
    private ClientTransaction(IBinder token) { this.activityToken = token; }
    public static ClientTransaction obtain(IApplicationThread client, IBinder token) {
        return new ClientTransaction(token);
    }
    public void addCallback(ClientTransactionItem item) { callbacks.add(item); }
    public void schedule() throws android.os.RemoteException { ActivityThread.scheduled.add(this); }
}
''',
    'android/app/ActivityThread.java': '''
package android.app;
import android.app.servertransaction.ClientTransaction;
import android.os.IBinder;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.Map;
public class ActivityThread {
    public static final ActivityThread INSTANCE=new ActivityThread();
    public static final ArrayList<String> events=new ArrayList<String>();
    public static final ArrayList<ClientTransaction> scheduled=new ArrayList<ClientTransaction>();
    public static final Map<IBinder, Object> clients=new HashMap<IBinder, Object>();
    public static ActivityThread currentActivityThread() { return INSTANCE; }
    public IApplicationThread getApplicationThread() { return new IApplicationThread(){}; }
    public Object getActivityClient(IBinder token) { return clients.get(token); }
    public Instrumentation getInstrumentation() { return new Instrumentation(); }
    public static class Instrumentation {
        public void callActivityOnNewIntent(Activity activity, android.content.Intent intent) {
            activity.delivered=intent;
            events.add("new-intent");
        }
    }
}
''',
    'SdApkPackage.java': '''
public class SdApkPackage {
    public static final String NAME = "fixture";
}
''',
    'SdRemoteActivities.java': '''
import android.os.IBinder;
public class SdRemoteActivities {
    public static void ready(IBinder callback) {}
}
''',
}
HARNESS = '''
import android.app.*;
import android.app.servertransaction.*;
import android.content.*;
import android.content.pm.*;
import android.os.*;
import com.android.internal.content.ReferrerIntent;
import java.util.*;
public class SdActivityHost {
    static final ArrayList<Entry> stack=new ArrayList<Entry>();
    static final ArrayList<Runnable> queue=new ArrayList<Runnable>();
    static boolean hostVisible=true;
    static final class Entry {
        ActivityInfo info=new ActivityInfo();
        Activity activity=new Activity();
        IBinder token=new IBinder(){};
        Intent intent;
        Entry clearTopTarget;
        final ArrayList<IBinder> remoteObservers=new ArrayList<IBinder>();
        Entry(String name) { info.name=name; }
    }
    static void refreshTask() {}
    static boolean requestFinish(IBinder token,int code,Intent result) {
        Entry selected=null;
        for(Entry entry:stack)if(entry.token==token)selected=entry;
        final Entry captured=selected;
        queue.add(() -> {
            if(!stack.contains(captured))return;
            stack.remove(captured);
            ActivityThread.events.add("canceled");
            ActivityThread.events.add("resume");
        });
        return true;
    }
    METHODS
    static boolean simulateTopLaunch(Intent request, ActivityInfo info, int requestCode, IBinder remoteResult, String referrer) {
        TOP_REUSE
        Entry created = new Entry(info.name);
        created.info = info;
        created.activity = null;
        created.intent = new Intent(request).setComponent(new ComponentName(info.packageName, info.name));
        stack.add(created);
        return false;
    }
    static void require(boolean value,String message) { if(!value)throw new AssertionError(message); }
    public static void main(String[] arguments) {
        String scenario=arguments[0];
        if(scenario.equals("two-standard-starts")) {
            ActivityInfo info = new ActivityInfo();
            info.name = "MobileInputUI";
            info.launchMode = ActivityInfo.LAUNCH_MULTIPLE;
            Intent first = new Intent(), second = new Intent();
            require(!simulateTopLaunch(first, info, -1, null, "fixture"), "first standard launch");
            stack.get(0).activity = new Activity();
            require(!simulateTopLaunch(second, info, -1, null, "fixture"), "second standard launch must not reuse");
            require(stack.size() == 2, "two standard starts must produce stack +2");
            require(ActivityThread.scheduled.isEmpty(), "standard launch must not schedule NewIntentItem");
            System.out.println("ACTIVITY_CLEAR_TOP=PASS|case="+scenario);
            return;
        }
        if(scenario.equals("pending-single-top-starts")) {
            ActivityInfo info = new ActivityInfo();
            info.name = "WelcomeActivity";
            info.launchMode = ActivityInfo.LAUNCH_MULTIPLE;
            Intent first = new Intent(); first.flags = Intent.FLAG_ACTIVITY_SINGLE_TOP;
            Intent second = new Intent(); second.flags = Intent.FLAG_ACTIVITY_SINGLE_TOP; second.album = new Object();
            require(!simulateTopLaunch(first, info, -1, null, "fixture"), "first single-top launch creates pending entry");
            require(stack.get(0).activity == null, "entry remains pending before ClientTransaction executes");
            require(simulateTopLaunch(second, info, -1, null, "fixture"), "second single-top launch must reuse pending top");
            require(stack.size() == 1, "pending single-top must keep 1 instance");
            require(ActivityThread.scheduled.size() == 1, "exactly one NewIntentItem transaction scheduled");
            NewIntentItem item = (NewIntentItem) ActivityThread.scheduled.get(0).callbacks.get(0);
            require(item.intents.size() == 1 && item.intents.get(0).album == second.album, "scheduled NewIntentItem payload preserved");
            System.out.println("ACTIVITY_CLEAR_TOP=PASS|case="+scenario);
            return;
        }
        Entry root=new Entry("Chat"), child=new Entry("Album");
        stack.add(root);stack.add(child);
        Intent request=new Intent();request.flags=0x24000000;request.album=new Object();
        ActivityInfo info=root.info;
        int requestCode=-1;
        IBinder remote=null;
        boolean expected=true;
        if(scenario.equals("single-top-mode")) { request.flags=0x04000000;info.launchMode=1; }
        if(scenario.equals("single-task-mode")) { request.flags=0x04000000;info.launchMode=2; }
        if(scenario.equals("implicit-single-task")) { request.flags=0;info.launchMode=2; }
        if(scenario.equals("implicit-single-instance")) { request.flags=0;info.launchMode=3; }
        if(scenario.equals("standard-clear-only")) { request.flags=0x04000000;expected=false; }
        if(scenario.equals("no-clear")) { request.flags=0x20000000;expected=false; }
        if(scenario.equals("for-result")) { requestCode=42;expected=false; }
        if(scenario.equals("remote")) { remote=new IBinder(){};expected=false; }
        if(scenario.equals("absent")) { info=new ActivityInfo();info.name="Missing";expected=false; }
        if(scenario.equals("unready")) { root.activity=null;expected=false; }
        if(scenario.equals("same-top")) { info=child.info;expected=false; }
        if(scenario.equals("nested")) stack.add(new Entry("Preview"));
        if(scenario.equals("already-finishing")) requestFinish(child.token,0,null);
        int originalSize=stack.size();
        boolean reused=reuseClearTop(request,info,requestCode,remote);
        require(reused==expected,"Reuse policy: "+scenario);
        if(expected) {
            require(root.activity.delivered!=request,"Intent was not copied");
            require(root.activity.delivered.album==request.album,"Photo payload was lost");
            require(request.component==null,"Original request was changed");
            for(int index=0;index<queue.size();index++)queue.get(index).run();
            require(stack.size()==1&&stack.get(0)==root,"Chat instance was replaced");
            require(ActivityThread.events.indexOf("new-intent")<ActivityThread.events.indexOf("resume"),"Intent arrived after resume");
            require(Collections.frequency(ActivityThread.events,"canceled")==originalSize-1,"Child result delivered twice");
        } else {
            require(stack.size()==originalSize&&queue.isEmpty(),"Rejected reuse changed stack");
            require(root.activity==null||root.activity.delivered==null,"Rejected reuse delivered intent");
        }
        System.out.println("ACTIVITY_CLEAR_TOP=PASS|case="+scenario);
    }
}
'''


@unittest.skipUnless(JAVA and JAVAC, 'JDK is required')
class ActivityClearTopTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workspace = tempfile.TemporaryDirectory(prefix='saildroid-clear-top-')
        cls.root = Path(cls.workspace.name)
        source = (REPO / 'scripts/device/SdActivityHost.java').read_text()
        if 'if(reuseClearTop(request,info,requestCode,remoteResult,referrer))return;' not in source:
            raise AssertionError('Clear-top handling is not wired into Activity launch')
        methods_match = re.search(
            r'    private static void deliverNewIntent\(.*?\n    private static boolean reuseClearTop\(Intent request,ActivityInfo info,int requestCode,IBinder remoteResult,String referrer\)\{\n.*?^    \}',
            source, re.S | re.M)
        top_match = re.search(
            r'        Entry previous=stack\.isEmpty\(\)\?null:stack\.get\(stack\.size\(\)-1\);\n.*?return;\n        \}',
            source, re.S | re.M)
        if methods_match is None or top_match is None:
            raise AssertionError('Clear-top or top-reuse block is missing')
        top_code = top_match.group(0).replace('return;', 'return true;')
        sources = dict(STUBS)
        sources['SdActivityHost.java'] = (HARNESS
                                          .replace('    METHODS', methods_match.group(0))
                                          .replace('        TOP_REUSE', top_code))
        files = []
        for name, content in sources.items():
            path = cls.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content)
            files.append(str(path))
        cls.classes = cls.root / 'classes'
        cls.classes.mkdir()
        subprocess.run([JAVAC, '--release', '8', '-d', str(cls.classes), *files],
                       check=True, capture_output=True, timeout=30)

    @classmethod
    def tearDownClass(cls):
        cls.workspace.cleanup()

    def test_clear_top_delivery(self):
        scenarios = ['combined-flags', 'single-top-mode', 'single-task-mode',
                     'implicit-single-task', 'implicit-single-instance',
                     'standard-clear-only', 'no-clear', 'for-result', 'remote',
                     'absent', 'unready', 'same-top', 'nested', 'already-finishing',
                     'two-standard-starts', 'pending-single-top-starts']
        for scenario in scenarios:
            with self.subTest(scenario=scenario):
                result = subprocess.run([JAVA, '-cp', str(self.classes), 'SdActivityHost', scenario],
                                        check=True, capture_output=True, text=True, timeout=10)
                self.assertIn('ACTIVITY_CLEAR_TOP=PASS', result.stdout)


def find_framework_jar() -> Path | None:
    candidates = []
    if os.environ.get('SAILDROID_INPUTS'):
        candidates.append(Path(os.environ['SAILDROID_INPUTS']) / 'android-all-9-robolectric-4913185-2.jar')
    candidates.append(REPO / 'build/inputs/android-all-9-robolectric-4913185-2.jar')
    candidates.append(Path.home() / '.cache/saidroid-inputs/android-all-9-robolectric-4913185-2.jar')
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


TRANSITION_STUBS = {
    'android/os/SystemProperties.java': r'''
package android.os;
public final class SystemProperties {
    public static boolean getBoolean(String key, boolean def) { return def; }
    public static int getInt(String key, int def) { return def; }
    public static long getLong(String key, long def) { return def; }
    public static String get(String key) { return ""; }
    public static String get(String key, String def) { return def; }
}
''',
    'android/os/SystemClock.java': r'''
package android.os;
public final class SystemClock {
    public static long elapsedRealtime() { return Handler.nowMs; }
    public static long uptimeMillis() { return Handler.nowMs; }
    public static long currentThreadTimeMillis() { return Handler.nowMs; }
}
''',
    'android/graphics/Region.java': r'''
package android.graphics;
public class Region {
    public Region() {}
    public boolean set(Region region) { return true; }
}
''',
    'android/view/Surface.java': r'''
package android.view;
public class Surface {
    public Surface() {}
}
''',
    'android/content/res/Resources.java': r'''
package android.content.res;
public class Resources {
    private static final Resources SYSTEM = new Resources(null, null, new Configuration());
    private final Configuration config = new Configuration();
    public Resources(AssetManager assets, android.util.DisplayMetrics metrics, Configuration config) {
        if (config != null) this.config.setTo(config);
    }
    public static Resources getSystem() { return SYSTEM; }
    public int getIdentifier(String name, String defType, String defPackage) {
        return "status_bar_height".equals(name) && "dimen".equals(defType) && "android".equals(defPackage) ? 1 : 0;
    }
    public int getDimensionPixelSize(int id) { return id == 1 ? 63 : 0; }
    public Configuration getConfiguration() { return config; }
}
''',
    'android/os/Looper.java': r'''
package android.os;
public final class Looper {
    private static final Looper MAIN = new Looper();
    public static Looper getMainLooper() { return MAIN; }
    public static Looper myLooper() { return MAIN; }
}
''',
    'android/os/Message.java': r'''
package android.os;
public final class Message {
    public Runnable callback;
    public Handler target;
    public boolean asynchronous;
    public static Message obtain(Handler h, Runnable r) {
        Message m = new Message();
        m.target = h;
        m.callback = r;
        return m;
    }
    public Handler getTarget() { return target; }
    public void setAsynchronous(boolean async) { asynchronous = async; }
}
''',
    'android/os/Handler.java': r'''
package android.os;
import java.util.*;
public class Handler {
    public static final class Scheduled {
        final long dueMs;
        final long seq;
        final Runnable callback;
        Scheduled(long dueMs, long seq, Runnable callback) {
            this.dueMs = dueMs;
            this.seq = seq;
            this.callback = callback;
        }
    }
    public static long nowMs = 0;
    private static long nextSeq = 1;
    private static final ArrayList<Scheduled> queue = new ArrayList<Scheduled>();
    public Handler() {}
    public Handler(Looper looper) {}
    public boolean sendMessage(Message msg) {
        if (msg != null && msg.callback != null) post(msg.callback);
        return true;
    }
    public boolean post(Runnable r) { return postDelayed(r, 0); }
    public boolean postDelayed(Runnable r, long delayMillis) {
        queue.add(new Scheduled(nowMs + Math.max(0, delayMillis), nextSeq++, r));
        return true;
    }
    public void removeCallbacks(Runnable r) {
        Iterator<Scheduled> it = queue.iterator();
        while (it.hasNext()) {
            if (it.next().callback == r) it.remove();
        }
    }
    public static void drainReady() {
        while (true) {
            Scheduled next = null;
            for (Scheduled item : queue) {
                if (item.dueMs <= nowMs) {
                    if (next == null || item.dueMs < next.dueMs || (item.dueMs == next.dueMs && item.seq < next.seq)) {
                        next = item;
                    }
                }
            }
            if (next == null) break;
            queue.remove(next);
            next.callback.run();
        }
    }
    public static void advanceBy(long deltaMs) {
        long target = nowMs + deltaMs;
        while (true) {
            Scheduled next = null;
            for (Scheduled item : queue) {
                if (item.dueMs <= target) {
                    if (next == null || item.dueMs < next.dueMs || (item.dueMs == next.dueMs && item.seq < next.seq)) {
                        next = item;
                    }
                }
            }
            if (next == null) break;
            if (next.dueMs > nowMs) nowMs = next.dueMs;
            queue.remove(next);
            next.callback.run();
        }
        nowMs = target;
    }
}
''',
    'android/os/Binder.java': r'''
package android.os;
public class Binder implements IBinder {
    private IInterface owner;
    private String descriptor;
    public void attachInterface(IInterface owner, String descriptor) {
        this.owner = owner;
        this.descriptor = descriptor;
    }
    public String getInterfaceDescriptor() { return descriptor; }
    public boolean pingBinder() { return true; }
    public boolean isBinderAlive() { return true; }
    public IInterface queryLocalInterface(String descriptor) {
        return descriptor != null && descriptor.equals(this.descriptor) ? owner : null;
    }
    public void dump(java.io.FileDescriptor fd, String[] args) {}
    public void dumpAsync(java.io.FileDescriptor fd, String[] args) {}
    public void shellCommand(java.io.FileDescriptor in, java.io.FileDescriptor out,
                             java.io.FileDescriptor err, String[] args, ShellCallback cb,
                             ResultReceiver resultReceiver) {}
    public boolean transact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        return false;
    }
    public void linkToDeath(DeathRecipient recipient, int flags) {}
    public boolean unlinkToDeath(DeathRecipient recipient, int flags) { return true; }
}
''',
    'android/app/servertransaction/ClientTransaction.java': r'''
package android.app.servertransaction;
import android.app.ActivityThread;
import android.app.IApplicationThread;
import android.os.Handler;
import android.os.IBinder;
import java.util.ArrayList;
import java.util.List;
public class ClientTransaction {
    public final IBinder activityToken;
    public final List<ClientTransactionItem> callbacks = new ArrayList<ClientTransactionItem>();
    public ActivityLifecycleItem lifecycleRequest;
    private ClientTransaction(IBinder token) { this.activityToken = token; }
    public static ClientTransaction obtain(IApplicationThread client, IBinder token) {
        return new ClientTransaction(token);
    }
    public void addCallback(ClientTransactionItem item) { callbacks.add(item); }
    public void setLifecycleStateRequest(ActivityLifecycleItem stateRequest) { lifecycleRequest = stateRequest; }
    public void schedule() throws android.os.RemoteException {
        final ClientTransaction self = this;
        new Handler().post(new Runnable() {
            public void run() { ActivityThread.currentActivityThread().executeTransaction(self); }
        });
    }
}
''',
    'android/app/servertransaction/LaunchActivityItem.java': r'''
package android.app.servertransaction;
import android.app.ProfilerInfo;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.res.CompatibilityInfo;
import android.content.res.Configuration;
import android.os.Bundle;
import android.os.Parcel;
import android.os.PersistableBundle;
import com.android.internal.app.IVoiceInteractor;
import java.util.List;
public class LaunchActivityItem extends ClientTransactionItem {
    public final Intent intent;
    public final ActivityInfo info;
    private LaunchActivityItem(Intent intent, ActivityInfo info) {
        this.intent = intent;
        this.info = info;
    }
    public static LaunchActivityItem obtain(Intent intent, int ident, ActivityInfo info,
            Configuration curConfig, Configuration overrideConfig, CompatibilityInfo compatInfo,
            String referrer, IVoiceInteractor voiceInteractor, int procState, Bundle state,
            PersistableBundle persistentState, List pendingResults, List pendingNewIntents,
            boolean isForward, ProfilerInfo profilerInfo) {
        return new LaunchActivityItem(intent, info);
    }
    public void execute(android.app.ClientTransactionHandler client, android.os.IBinder token,
                        PendingTransactionActions pendingActions) {}
    public void recycle() {}
    public int describeContents() { return 0; }
    public void writeToParcel(Parcel dest, int flags) {}
}
''',
    'android/app/servertransaction/ResumeActivityItem.java': r'''
package android.app.servertransaction;
import android.os.Parcel;
public class ResumeActivityItem extends ActivityLifecycleItem {
    public static ResumeActivityItem obtain(boolean isForward) { return new ResumeActivityItem(); }
    public int getTargetState() { return ON_RESUME; }
    public void execute(android.app.ClientTransactionHandler client, android.os.IBinder token,
                        PendingTransactionActions pendingActions) {}
    public void recycle() {}
    public int describeContents() { return 0; }
    public void writeToParcel(Parcel dest, int flags) {}
}
''',
    'android/app/servertransaction/NewIntentItem.java': r'''
package android.app.servertransaction;
import android.os.Parcel;
import com.android.internal.content.ReferrerIntent;
import java.util.List;
public class NewIntentItem extends ClientTransactionItem {
    public final List<ReferrerIntent> intents;
    private NewIntentItem(List<ReferrerIntent> intents) { this.intents = intents; }
    public static NewIntentItem obtain(List<ReferrerIntent> intents, boolean resume) {
        return new NewIntentItem(intents);
    }
    public void execute(android.app.ClientTransactionHandler client, android.os.IBinder token,
                        PendingTransactionActions pendingActions) {}
    public void recycle() {}
    public int describeContents() { return 0; }
    public void writeToParcel(Parcel dest, int flags) {}
}
''',
    'android/app/Activity.java': r'''
package android.app;
public class Activity {
    public static final int RESULT_CANCELED = 0;
    public static final int RESULT_OK = -1;
    boolean mFinished;
    public boolean isFinishing() { return mFinished; }
    public boolean hasWindowFocus() { return false; }
    public ClassLoader getClassLoader() { return Activity.class.getClassLoader(); }
}
''',
    'android/app/ActivityThread.java': r'''
package android.app;
import android.app.servertransaction.*;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.res.CompatibilityInfo;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.graphics.Rect;
import android.graphics.Region;
import android.os.Binder;
import android.os.IBinder;
import android.util.MergedConfiguration;
import android.view.DisplayCutout;
import android.view.IWindow;
import android.view.Surface;
import android.view.View;
import android.view.WindowManager;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.*;
public class ActivityThread {
    public static final class ClientRecord {
        public int state = ActivityLifecycleItem.ON_RESUME;
        public final Activity activity = new Activity();
        public final ActivityInfo info;
        public final Surface surface = new Surface();
        public IWindow window;
        public int lastRelayoutResult;
        public boolean autoAttachWindow = true;
        ClientRecord(ActivityInfo info) { this.info = info; }
        public int getLifecycleState() { return state; }
    }
    private static final ActivityThread INSTANCE = new ActivityThread();
    public static final ArrayList<String> events = new ArrayList<String>();
    public static IBinder resultRecipient;
    public static android.app.ResultInfo lastResult;
    public static final LinkedHashMap<IBinder, ClientRecord> records = new LinkedHashMap<IBinder, ClientRecord>();
    public static final LinkedHashMap<IWindow, Boolean> windowFocus = new LinkedHashMap<IWindow, Boolean>();
    public static final HashSet<String> noWindowClasses = new HashSet<String>();
    private static final Application APP = new Application() {
        private final ApplicationInfo appInfo = new ApplicationInfo();
        private final Resources res = new Resources(null, null, new Configuration());
        { appInfo.packageName = "fixture"; }
        @Override public ApplicationInfo getApplicationInfo() { return appInfo; }
        @Override public Resources getResources() { return res; }
    };
    public static ActivityThread currentActivityThread() { return INSTANCE; }
    public static Application currentApplication() { return APP; }
    public static boolean isSystem() { return false; }
    public IApplicationThread getApplicationThread() { return null; }
    public Object getActivityClient(IBinder token) { return records.get(token); }
    public Activity getActivity(IBinder token) {
        ClientRecord r = records.get(token);
        return r == null ? null : r.activity;
    }
    public Instrumentation getInstrumentation() {
        return new Instrumentation() {
            @Override public void callActivityOnNewIntent(Activity target, Intent intent) {
                events.add("new-intent");
            }
        };
    }
    private static String shortName(ActivityInfo info) {
        int dot = info.name.lastIndexOf('.');
        return dot >= 0 ? info.name.substring(dot + 1) : info.name;
    }
    private static IWindow makeWindow(final String title) {
        final Binder binder = new Binder();
        return (IWindow) Proxy.newProxyInstance(IWindow.class.getClassLoader(), new Class<?>[]{IWindow.class},
                new InvocationHandler() {
                    public Object invoke(Object proxy, Method method, Object[] args) {
                        if ("asBinder".equals(method.getName())) return binder;
                        if ("windowFocusChanged".equals(method.getName())) {
                            windowFocus.put((IWindow) proxy, (Boolean) args[0]);
                            return null;
                        }
                        if ("toString".equals(method.getName())) return "Window{" + title + "}";
                        if ("hashCode".equals(method.getName())) return System.identityHashCode(proxy);
                        if ("equals".equals(method.getName())) return proxy == args[0];
                        return null;
                    }
                });
    }
    public static int relayoutWindow(IBinder token, int visibility) {
        ClientRecord r = records.get(token);
        if (r == null || r.window == null) return 0;
        try {
            WindowManager.LayoutParams lp = new WindowManager.LayoutParams();
            lp.type = WindowManager.LayoutParams.TYPE_BASE_APPLICATION;
            lp.token = token;
            lp.width = WindowManager.LayoutParams.MATCH_PARENT;
            lp.height = WindowManager.LayoutParams.MATCH_PARENT;
            lp.setTitle(shortName(r.info));
            Class<?> sessionCls = Class.forName("SdWindowSession");
            android.view.IWindowSession ws = (android.view.IWindowSession)
                    sessionCls.getMethod("service").invoke(null);
            r.lastRelayoutResult = ws.relayout(r.window, 0, lp, 1080, 1920, visibility, 0, -1L,
                    new Rect(), new Rect(), new Rect(), new Rect(), new Rect(), new Rect(), new Rect(),
                    new DisplayCutout.ParcelableWrapper(), new MergedConfiguration(), r.surface);
            return r.lastRelayoutResult;
        } catch (Exception e) {
            throw new RuntimeException(e);
        }
    }
    public static void finishDrawWindow(IBinder token) {
        ClientRecord r = records.get(token);
        if (r == null || r.window == null) throw new IllegalStateException("No window for " + token);
        events.add("drawn:" + shortName(r.info));
        try {
            Class<?> sessionCls = Class.forName("SdWindowSession");
            android.view.IWindowSession ws = (android.view.IWindowSession)
                    sessionCls.getMethod("service").invoke(null);
            ws.finishDrawing(r.window);
        } catch (Exception e) {
            throw new RuntimeException(e);
        }
    }
    public void executeTransaction(ClientTransaction tx) {
        for (ClientTransactionItem item : tx.callbacks) {
            if (item instanceof LaunchActivityItem) {
                LaunchActivityItem launch = (LaunchActivityItem) item;
                ClientRecord r = new ClientRecord(launch.info);
                records.put(tx.activityToken, r);
                events.add("launch:" + shortName(launch.info));
                events.add("resume:" + shortName(launch.info));
                if (!noWindowClasses.contains(launch.info.name)) {
                    try {
                        r.window = makeWindow(shortName(launch.info));
                        WindowManager.LayoutParams lp = new WindowManager.LayoutParams();
                        lp.type = WindowManager.LayoutParams.TYPE_BASE_APPLICATION;
                        lp.token = tx.activityToken;
                        lp.width = WindowManager.LayoutParams.MATCH_PARENT;
                        lp.height = WindowManager.LayoutParams.MATCH_PARENT;
                        lp.setTitle(shortName(launch.info));
                        Class<?> sessionCls = Class.forName("SdWindowSession");
                        android.view.IWindowSession ws = (android.view.IWindowSession)
                                sessionCls.getMethod("service").invoke(null);
                        ws.addToDisplayWithoutInputChannel(r.window, 0, lp, View.GONE, 0, new Rect(), new Rect());
                        relayoutWindow(tx.activityToken, View.VISIBLE);
                    } catch (Exception e) {
                        throw new RuntimeException(e);
                    }
                }
            }
        }
    }
    public void handlePauseActivity(IBinder token, boolean finished, boolean userLeaving, int configChanges,
                                    PendingTransactionActions pendingActions, String reason) {
        ClientRecord r = records.get(token);
        if (r != null) {
            r.state = ActivityLifecycleItem.ON_PAUSE;
            events.add("pause:" + shortName(r.info) + (r.activity.isFinishing() ? "(finishing)" : ""));
        }
    }
    public void handleStopActivity(IBinder token, boolean show, int configChanges,
                                   PendingTransactionActions pendingActions, boolean finalStateRequest, String reason) {
        ClientRecord r = records.get(token);
        if (r != null) {
            r.state = ActivityLifecycleItem.ON_STOP;
            relayoutWindow(token, View.GONE);
            events.add("stop:" + shortName(r.info));
        }
    }
    public void handleResumeActivity(IBinder token, boolean finalStateRequest, boolean isForward, String reason) {
        ClientRecord r = records.get(token);
        if (r != null) {
            r.state = ActivityLifecycleItem.ON_RESUME;
            relayoutWindow(token, View.VISIBLE);
            events.add("resume:" + shortName(r.info));
        }
    }
    public void handleDestroyActivity(IBinder token, boolean finishing, int configChanges,
                                      boolean getNonConfigInstance, String reason) {
        ClientRecord r = records.remove(token);
        if (r != null) {
            if (r.window != null) {
                try {
                    Class<?> sessionCls = Class.forName("SdWindowSession");
                    android.view.IWindowSession ws = (android.view.IWindowSession)
                            sessionCls.getMethod("service").invoke(null);
                    ws.remove(r.window);
                } catch (Exception e) {
                    throw new RuntimeException(e);
                }
            }
            events.add("destroy:" + shortName(r.info));
        }
    }
    public void handleSendResult(IBinder token, List<android.app.ResultInfo> results, String reason) {
        ClientRecord r = records.get(token);
        if (r != null) {
            events.add("result:" + shortName(r.info));
            resultRecipient = token;
            lastResult = results.get(0);
        }
    }
    private void handleConfigurationChanged(Configuration config, CompatibilityInfo compat) {}
}
''',
    'SdTransitionSupportStubs.java': r'''
import android.app.Activity;
import android.app.ActivityManager;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.ResolveInfo;
import android.graphics.Rect;
import android.os.IBinder;
import android.view.Surface;
import java.lang.reflect.Method;
import java.util.*;

class SdApkPackage {
    public static final String NAME = "fixture";
    public static final String APK = "/tmp/fixture.apk";
    public static String processName() { return NAME; }
    public static List<ResolveInfo> resolveActivities(Intent intent, String resolvedType, int flags) {
        String cls = intent.getComponent() != null ? intent.getComponent().getClassName() : "fixture.LauncherActivity";
        ResolveInfo ri = new ResolveInfo();
        ri.activityInfo = new ActivityInfo();
        ri.activityInfo.packageName = NAME;
        ri.activityInfo.processName = NAME;
        ri.activityInfo.name = cls;
        ri.activityInfo.launchMode = ActivityInfo.LAUNCH_MULTIPLE;
        return Collections.singletonList(ri);
    }
}
class SdServices {
    public static ActivityManager.TaskDescription getActivityTaskDescription(IBinder token) {
        return new ActivityManager.TaskDescription();
    }
    public static void registerActivity(IBinder token, ActivityInfo info, Intent intent, int displayId) {}
}
class SdDisplayShim {
    public static int WIDTH = 1080, HEIGHT = 1920;
    public static final int DENSITY = 480, DISPLAY_ID = 0;
}
class SdRuntimeDiagnostics {
    public static void captureUncaught() {}
    static void sampleNextActivityIfRequested(String activity) {}
    public static void write(String line) {}
    public static android.os.Bundle captureActivityInstanceState(Activity activity) { return null; }
    public static void saveTombstoneSnapshot(List<Intent> intents, List<android.os.Bundle> bundles) {}
    public static boolean consumeTombstoneSnapshot(List<Intent> intents, List<android.os.Bundle> bundles) { return false; }
    public static void clearTombstoneSnapshot() {}
    public static void trimMemory(int level) {}
    public static UnsupportedOperationException unsupported(String owner, Method m) {
        return new UnsupportedOperationException(owner + ":" + m);
    }
}
class SdQqListPrefetch {
    static void afterDrawing(android.view.View root) {}
}
class SdCoverSnapshot {
    static final class Frame {}
}
class SdWindowHost {
    public static boolean activityTimingEnabled() { return false; }
    public static boolean isStarted() { return true; }
    public static void cancelCover() {}
    public static SdCoverSnapshot.Frame captureCover() { return new SdCoverSnapshot.Frame(); }
    public static long commitCover(SdCoverSnapshot.Frame cover) { return 1L; }
    public static void completeCoverLifecycle(long generation) {}
    public static void stop() {}
    public static boolean moveTaskToBack() { return true; }
}
class SdRuntime {
    public static void ensureUiHost() {}
}
class SdRemoteActivities {
    interface Lifecycle {
        void ready();
        void finished(int code, Intent value, boolean foreground);
        void backgrounded();
        void failed(String type);
    }
    public static IBinder start(Intent intent, ActivityInfo info, String callerClass, boolean forResult, Lifecycle cb) { return null; }
    public static void start(Intent intent, ActivityInfo info, Lifecycle cb) {}
    public static void requestFinish(ActivityInfo info, IBinder callbackToken) {}
    public static void ready(IBinder callback) {}
    public static void finish(IBinder callback, int code, Intent data, boolean fg) throws android.os.RemoteException {}
    public static void background(IBinder callback) throws android.os.RemoteException {}
}
class SdPermissionController {
    public static boolean accepts(Intent i) { return false; }
    public static boolean acceptsSettings(Intent i) { return false; }
    public static void showSettings(Activity a, IBinder t, String w, int c) {}
    public static void request(Activity a, IBinder t, Intent i, String w, int c) {}
    public static void cancel(IBinder t) {}
}
class SdExternalIntents {
    public static final String PACKAGE = "org.saildroid.external";
    public static Intent unwrapChooser(Intent i) { return i; }
    public static boolean dispatch(Intent i, IBinder t, String w, int c) { return false; }
    public static void sendCrossAppResult(String tok, int code, Intent data) {}
}
class SdInstrumentation {
    public static boolean requested() { return true; }
}
class SdServiceHost {
    public static void closeAll() {}
}
class SdSurfaceStore {
    private static long nextId = 1;
    public static final LinkedHashMap<Long, Boolean> visibleMap = new LinkedHashMap<Long, Boolean>();
    private static final IdentityHashMap<Surface, Long> attached = new IdentityHashMap<Surface, Long>();
    public static long create() {
        long id = nextId++;
        visibleMap.put(id, false);
        return id;
    }
    public static void z(long id, int z) {}
    public static void layout(long id, Rect frame, boolean visible) { visibleMap.put(id, visible); }
    public static void dim(long id, float amount) {}
    public static boolean attach(Surface surface, long id) {
        return !Long.valueOf(id).equals(attached.put(surface, id));
    }
    public static void remove(long id) { visibleMap.remove(id); }
}
class SdViewRepair {
    public static void markDirty() {}
}
class SdInputMethods {
    public static void hostFocus(boolean active) {}
}
class SdViewDump {
    public static void dump() {}
    public static android.view.View windowView(Object client) { return null; }
}
''',
    'org/saildroid/host/HostApi.java': r'''
package org.saildroid.host;
public final class HostApi {
    public static void activateSelf() {}
}
''',
    'TransitionOrderRunner.java': r'''
import android.app.Activity;
import android.app.ActivityThread;
import android.content.ComponentName;
import android.content.Intent;
import android.content.res.Configuration;
import android.os.Handler;
import android.os.IBinder;
import android.view.View;
import android.view.WindowManagerGlobal;
import java.util.*;

public final class TransitionOrderRunner {
    private static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg + " | events=" + ActivityThread.events);
    }

    private static List<IBinder> tokens() {
        return new ArrayList<IBinder>(ActivityThread.records.keySet());
    }

    private static Intent intentFor(String shortClass) {
        return new Intent().setComponent(new ComponentName("fixture", "fixture." + shortClass));
    }

    public static void main(String[] args) throws Exception {
        String scenario = args[0];
        SdWindowSession.focus(true);
        Handler.drainReady();
        ActivityThread.events.clear();

        if ("display-configuration-sequence".equals(scenario)) {
            Configuration first = SdActivityHost.displayConfiguration();
            Configuration repeat = SdActivityHost.displayConfiguration();
            require(first.seq > 0 && !first.isOtherSeqNewer(repeat), "Repeated display state looked newer");
            require(first.windowConfiguration.getAppBounds() != null
                    && first.windowConfiguration.getAppBounds().width() == SdDisplayShim.WIDTH
                    && first.windowConfiguration.getAppBounds().height() == SdDisplayShim.HEIGHT,
                    "displayConfiguration must populate windowConfiguration.appBounds for API 28 WindowMetrics");
            repeat.seq = 0;
            require(SdActivityHost.displayConfiguration().seq == first.seq, "Caller changed the stored sequence");

            SdDisplayShim.WIDTH += 120;
            Configuration resized = SdActivityHost.displayConfiguration();
            require(first.isOtherSeqNewer(resized) && resized.screenWidthDp > first.screenWidthDp,
                    "Real display resize must publish a new configuration");
            require(resized.windowConfiguration.getAppBounds() != null
                    && resized.windowConfiguration.getAppBounds().width() == SdDisplayShim.WIDTH,
                    "displayConfiguration resize must update windowConfiguration.appBounds");

            Locale previousLocale = Locale.getDefault();
            Locale nextLocale = Locale.JAPAN.equals(previousLocale) ? Locale.FRANCE : Locale.JAPAN;
            try {
                Locale.setDefault(nextLocale);
                Configuration localized = SdActivityHost.displayConfiguration();
                require(resized.isOtherSeqNewer(localized) && nextLocale.equals(localized.getLocales().get(0)),
                        "Real locale change must publish a new configuration");
                require(!localized.isOtherSeqNewer(SdActivityHost.displayConfiguration()), "Locale was rebroadcast");
            } finally {
                Locale.setDefault(previousLocale);
            }
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("relayout-draw-report".equals(scenario)) {
            SdActivityHost.requestStart(intentFor("ActivityA"));
            Handler.advanceBy(30);
            IBinder token = tokens().get(0);
            int firstDraw = WindowManagerGlobal.RELAYOUT_RES_FIRST_TIME;
            int replaced = WindowManagerGlobal.RELAYOUT_RES_SURFACE_CHANGED;
            int initial = ActivityThread.records.get(token).lastRelayoutResult;
            require((initial & (firstDraw | replaced)) == (firstDraw | replaced),
                    "New visible surface must request a draw report");
            require((ActivityThread.relayoutWindow(token, View.VISIBLE) & (firstDraw | replaced)) == 0,
                    "Unchanged surface requested another draw report");
            require((ActivityThread.relayoutWindow(token, View.GONE) & (firstDraw | replaced)) == 0,
                    "Hidden window requested a draw report");
            require((ActivityThread.relayoutWindow(token, View.VISIBLE) & (firstDraw | replaced)) == firstDraw,
                    "Showing the retained surface must request a fresh draw report");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("forward-draw-order".equals(scenario)) {
            SdActivityHost.requestStart(intentFor("ActivityA"));
            Handler.advanceBy(30);
            IBinder tokA = tokens().get(0);
            ActivityThread.finishDrawWindow(tokA);
            SdActivityHost.onActivityIdle(tokA);
            Handler.drainReady();
            ActivityThread.events.clear();

            // Launch B over A: A must pause immediately, B launches & resumes,
            // and A MUST NOT stop until B calls BOTH finishDrawing and activityIdle!
            SdActivityHost.requestStart(intentFor("ActivityB"));
            Handler.advanceBy(50);
            IBinder tokB = tokens().get(1);
            require(Arrays.asList("pause:ActivityA", "launch:ActivityB", "resume:ActivityB")
                    .equals(ActivityThread.events),
                    "Outgoing ActivityA stopped prematurely before ActivityB drew");
            require(SdSurfaceStore.visibleMap.get(1L) == Boolean.TRUE,
                    "ActivityA surface was hidden before ActivityB drew");

            ActivityThread.finishDrawWindow(tokB);
            Handler.drainReady();
            require(!ActivityThread.events.contains("stop:ActivityA"),
                    "ActivityA stopped before ActivityB reported activityIdle");

            SdActivityHost.onActivityIdle(tokB);
            Handler.drainReady();
            require(Arrays.asList("pause:ActivityA", "launch:ActivityB", "resume:ActivityB",
                    "drawn:ActivityB", "stop:ActivityA").equals(ActivityThread.events),
                    "Unexpected forward transition ordering");
            require(SdSurfaceStore.visibleMap.get(1L) == Boolean.FALSE,
                    "ActivityA surface remained visible after ActivityB drew and went idle");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("draw-report-defers-stop".equals(scenario)) {
            SdActivityHost.requestStart(intentFor("ActivityA"));
            Handler.advanceBy(30);
            IBinder first = tokens().get(0);
            ActivityThread.finishDrawWindow(first);
            SdActivityHost.onActivityIdle(first);
            Handler.drainReady();
            SdActivityHost.requestStart(intentFor("ActivityB"));
            Handler.advanceBy(30);
            IBinder second = tokens().get(1);
            SdActivityHost.onActivityIdle(second);
            Handler.drainReady();
            ActivityThread.finishDrawWindow(second);
            require(!ActivityThread.events.contains("stop:ActivityA"),
                    "finishDrawing ran outgoing lifecycle callbacks inline");
            Handler.drainReady();
            require(ActivityThread.events.contains("stop:ActivityA"),
                    "Outgoing stop was not delivered after the draw report");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("finish-reveal-draw-order".equals(scenario)) {
            SdActivityHost.requestStart(intentFor("MainActivity"));
            Handler.advanceBy(30);
            IBinder tokMain = tokens().get(0);
            ActivityThread.finishDrawWindow(tokMain);
            SdActivityHost.onActivityIdle(tokMain);
            Handler.drainReady();

            SdActivityHost.requestStart(intentFor("LaunchAdActivity"));
            Handler.advanceBy(30);
            IBinder tokAd = tokens().get(1);
            ActivityThread.finishDrawWindow(tokAd);
            SdActivityHost.onActivityIdle(tokAd);
            Handler.drainReady();
            ActivityThread.events.clear();

            // Finish LaunchAdActivity back to MainActivity:
            // LaunchAdActivity pauses (with isFinishing() == true), MainActivity resumes and gains focus,
            // while LaunchAdActivity stays alive/visible until MainActivity calls finishDrawing + activityIdle!
            SdActivityHost.requestFinish(tokAd, Activity.RESULT_OK, null);
            Handler.advanceBy(50);
            require(SdActivityHost.isTop(tokMain), "MainActivity must become top of stack immediately");
            require(Arrays.asList("pause:LaunchAdActivity(finishing)", "resume:MainActivity")
                    .equals(ActivityThread.events),
                    "Finishing LaunchAdActivity tore down before MainActivity drew");
            require(SdSurfaceStore.visibleMap.containsKey(2L),
                    "LaunchAdActivity surface removed before MainActivity drew");
            require(ActivityThread.windowFocus.get(ActivityThread.records.get(tokMain).window) == Boolean.TRUE,
                    "MainActivity did not immediately receive focus");
            require(ActivityThread.windowFocus.get(ActivityThread.records.get(tokAd).window) == Boolean.FALSE,
                    "Exiting LaunchAdActivity retained focus");

            ActivityThread.finishDrawWindow(tokMain);
            SdActivityHost.onActivityIdle(tokMain);
            Handler.drainReady();
            require(Arrays.asList("pause:LaunchAdActivity(finishing)", "resume:MainActivity",
                    "drawn:MainActivity", "stop:LaunchAdActivity", "destroy:LaunchAdActivity")
                    .equals(ActivityThread.events),
                    "Unexpected finish transition ordering");
            require(!SdSurfaceStore.visibleMap.containsKey(2L),
                    "LaunchAdActivity surface was not removed after MainActivity drew");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("clear-top-skips-intermediate-resume".equals(scenario)) {
            SdActivityHost.requestStart(intentFor("ActivityA"));
            Handler.advanceBy(30);
            IBinder tokA = tokens().get(0);
            ActivityThread.finishDrawWindow(tokA);
            SdActivityHost.onActivityIdle(tokA);
            Handler.drainReady();

            SdActivityHost.requestStart(intentFor("ActivityB"));
            Handler.advanceBy(30);
            IBinder tokB = tokens().get(1);
            ActivityThread.finishDrawWindow(tokB);
            SdActivityHost.onActivityIdle(tokB);
            Handler.drainReady();

            SdActivityHost.requestStart(intentFor("ActivityC"), tokB, "child", 666);
            Handler.advanceBy(30);
            IBinder tokC = tokens().get(2);
            ActivityThread.finishDrawWindow(tokC);
            Handler.drainReady();
            require(SdSurfaceStore.visibleMap.get(2L) == Boolean.TRUE,
                    "Paused intermediate must still have its old drawn surface");
            ActivityThread.events.clear();

            Intent clearTop = intentFor("ActivityA").addFlags(
                    Intent.FLAG_ACTIVITY_CLEAR_TOP | Intent.FLAG_ACTIVITY_SINGLE_TOP);
            SdActivityHost.requestStart(clearTop);
            // The app's explicit result is queued ahead of the clear-top's
            // synthetic finish requests.
            SdActivityHost.requestFinish(tokC, Activity.RESULT_OK, new Intent("fixture.RESULT"));
            Handler.drainReady();
            require(Arrays.asList("pause:ActivityC(finishing)", "result:ActivityB", "resume:ActivityA")
                    .equals(ActivityThread.events), "Clear-top resumed or tore down an intermediate");
            require(ActivityThread.resultRecipient == tokB, "Explicit result delivered to the wrong Activity");
            require(ActivityThread.lastResult.mRequestCode == 666
                    && ActivityThread.lastResult.mResultCode == Activity.RESULT_OK
                    && "fixture.RESULT".equals(ActivityThread.lastResult.mData.getAction()),
                    "Explicit result changed during clear-top");
            require(SdActivityHost.isTop(tokA), "Clear-top did not keep the original target");
            require(ActivityThread.windowFocus.get(ActivityThread.records.get(tokB).window) == Boolean.FALSE,
                    "Closing intermediate retained window focus");

            ActivityThread.finishDrawWindow(tokA);
            Handler.drainReady();
            require(!ActivityThread.events.contains("destroy:ActivityC")
                    && !ActivityThread.events.contains("destroy:ActivityB"),
                    "Clear-top tore down children before target idle");
            SdActivityHost.onActivityIdle(tokA);
            Handler.drainReady();
            require(tokens().equals(Collections.singletonList(tokA)),
                    "Clear-top did not destroy both children after the target drew and went idle");
            require(Collections.frequency(ActivityThread.events, "result:ActivityB") == 1
                    && Collections.frequency(ActivityThread.events, "destroy:ActivityB") == 1
                    && Collections.frequency(ActivityThread.events, "destroy:ActivityC") == 1,
                    "Clear-top delivered a result or destruction twice");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("chained-splash-ad-transitions".equals(scenario)) {
            // LauncherActivity draws splash, then starts MainActivity AND finishes itself;
            // MainActivity immediately starts LaunchAdActivity before MainActivity draws!
            SdActivityHost.requestStart(intentFor("LauncherActivity"));
            Handler.advanceBy(30);
            IBinder tokLauncher = tokens().get(0);
            ActivityThread.finishDrawWindow(tokLauncher);
            SdActivityHost.onActivityIdle(tokLauncher);
            Handler.drainReady();
            ActivityThread.events.clear();

            SdActivityHost.requestStart(intentFor("MainActivity"));
            SdActivityHost.requestFinish(tokLauncher, Activity.RESULT_CANCELED, null);
            Handler.advanceBy(30);
            IBinder tokMain = tokens().get(1);
            // Before MainActivity draws, it starts LaunchAdActivity:
            SdActivityHost.requestStart(intentFor("LaunchAdActivity"));
            Handler.advanceBy(30);
            IBinder tokAd = tokens().get(2);

            require(!ActivityThread.events.contains("destroy:LauncherActivity"),
                    "LauncherActivity splash destroyed before LaunchAdActivity drew");
            require(!ActivityThread.events.contains("stop:MainActivity"),
                    "MainActivity stopped before LaunchAdActivity drew");
            require(SdSurfaceStore.visibleMap.containsKey(1L),
                    "LauncherActivity splash surface disappeared during chained transition");

            ActivityThread.finishDrawWindow(tokAd);
            SdActivityHost.onActivityIdle(tokAd);
            Handler.drainReady();
            require(ActivityThread.events.contains("drawn:LaunchAdActivity"), "LaunchAdActivity draw missing");
            int drawnIdx = ActivityThread.events.indexOf("drawn:LaunchAdActivity");
            require(ActivityThread.events.indexOf("stop:MainActivity") > drawnIdx,
                    "MainActivity stopped before LaunchAdActivity finished drawing");
            require(ActivityThread.events.indexOf("destroy:LauncherActivity") > drawnIdx,
                    "LauncherActivity destroyed before LaunchAdActivity finished drawing");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("draw-timeout-fallback".equals(scenario)) {
            require(SdActivityHost.TRANSITION_DRAW_TIMEOUT_MS == 5000L,
                    "Expected Android-parity 5000ms draw timeout");
            ActivityThread.noWindowClasses.add("fixture.NoDrawActivity");
            SdActivityHost.requestStart(intentFor("ActivityA"));
            Handler.advanceBy(30);
            IBinder tokA = tokens().get(0);
            ActivityThread.finishDrawWindow(tokA);
            SdActivityHost.onActivityIdle(tokA);
            Handler.drainReady();
            ActivityThread.events.clear();

            SdActivityHost.requestStart(intentFor("NoDrawActivity"));
            Handler.advanceBy(30);
            // Advance to 1ms before the 5000ms safety timeout from launch:
            Handler.advanceBy(SdActivityHost.TRANSITION_DRAW_TIMEOUT_MS - 31);
            require(!ActivityThread.events.contains("stop:ActivityA"),
                    "ActivityA stopped before 5000ms safety timeout elapsed");
            Handler.advanceBy(2);
            require(Arrays.asList("pause:ActivityA", "launch:NoDrawActivity", "resume:NoDrawActivity",
                    "stop:ActivityA").equals(ActivityThread.events),
                    "5000ms draw-timeout did not flush pending stop:ActivityA");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("draw-timeout-preserves-only-drawn-finishing".equals(scenario)) {
            ActivityThread.noWindowClasses.add("fixture.NoDrawActivity");
            SdActivityHost.requestStart(intentFor("LauncherActivity"));
            Handler.advanceBy(30);
            IBinder tokLauncher = tokens().get(0);
            ActivityThread.finishDrawWindow(tokLauncher);
            SdActivityHost.onActivityIdle(tokLauncher);
            Handler.drainReady();
            ActivityThread.events.clear();

            SdActivityHost.requestStart(intentFor("NoDrawActivity"));
            SdActivityHost.requestFinish(tokLauncher, Activity.RESULT_CANCELED, null);
            Handler.advanceBy(SdActivityHost.TRANSITION_DRAW_TIMEOUT_MS + 50);
            require(!ActivityThread.events.contains("destroy:LauncherActivity"),
                    "draw-timeout destroyed the only visible drawn window while successor had not drawn");
            require(SdSurfaceStore.visibleMap.containsKey(1L),
                    "Only drawn surface disappeared on draw-timeout");
            // Host backgrounding must still flush cleanly:
            SdActivityHost.hostVisibility(false);
            require(ActivityThread.events.contains("destroy:LauncherActivity"),
                    "hostVisibility(false) did not destroy retained pendingDestroy");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("host-background-immediate-flush".equals(scenario)) {
            SdActivityHost.requestStart(intentFor("ActivityA"));
            Handler.advanceBy(30);
            IBinder tokA = tokens().get(0);
            ActivityThread.finishDrawWindow(tokA);
            Handler.drainReady();
            ActivityThread.events.clear();

            SdActivityHost.requestStart(intentFor("ActivityB"));
            Handler.advanceBy(30);
            require(!ActivityThread.events.contains("stop:ActivityA"),
                    "ActivityA stopped before ActivityB drew");

            // Backgrounding the host must immediately flush pending transitions without waiting 450ms:
            SdActivityHost.hostVisibility(false);
            require(ActivityThread.events.contains("stop:ActivityA"),
                    "hostVisibility(false) did not immediately flush pending stop:ActivityA");
            require(ActivityThread.events.contains("stop:ActivityB"),
                    "hostVisibility(false) did not stop top ActivityB");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        throw new IllegalArgumentException("Unknown scenario: " + scenario);
    }
}
''',
}


@unittest.skipUnless(JAVA and JAVAC and find_framework_jar() is not None, 'JDK and API 28 framework jar are required')
class ActivityTransitionOrderTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workspace = tempfile.TemporaryDirectory(prefix='saildroid-transition-order-')
        cls.root = Path(cls.workspace.name)
        cls.framework = find_framework_jar()
        assert cls.framework is not None
        files = [
            str(REPO / 'scripts/device/SdActivityHost.java'),
            str(REPO / 'scripts/device/SdWindowSession.java'),
        ]
        for name, content in TRANSITION_STUBS.items():
            path = cls.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content.lstrip())
            files.append(str(path))
        cls.classes = cls.root / 'classes'
        cls.classes.mkdir()
        subprocess.run(
            [JAVAC, '--release', '8', '-nowarn', '-cp', str(cls.framework), '-d', str(cls.classes), *files],
            check=True, timeout=45,
        )

    @classmethod
    def tearDownClass(cls):
        cls.workspace.cleanup()

    def test_transition_draw_ordering(self):
        scenarios = [
            'display-configuration-sequence',
            'relayout-draw-report',
            'forward-draw-order',
            'draw-report-defers-stop',
            'finish-reveal-draw-order',
            'clear-top-skips-intermediate-resume',
            'chained-splash-ad-transitions',
            'draw-timeout-fallback',
            'draw-timeout-preserves-only-drawn-finishing',
            'host-background-immediate-flush',
        ]
        for scenario in scenarios:
            with self.subTest(scenario=scenario):
                cp = os.pathsep.join([str(self.classes), str(self.framework)])
                result = subprocess.run(
                    [JAVA, '-cp', cp, 'TransitionOrderRunner', scenario],
                    capture_output=True, text=True, timeout=10,
                )
                if result.returncode != 0:
                    self.fail(f'{scenario} failed (rc={result.returncode}):\nSTDOUT:\n{result.stdout}\nSTDERR:\n{result.stderr}')
                self.assertIn('ACTIVITY_TRANSITION=PASS|case=' + scenario, result.stdout)


if __name__ == '__main__':
    unittest.main()
