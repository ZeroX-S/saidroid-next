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
    public static void ready(IBinder callback) throws android.os.RemoteException {}
    public static void ready(IBinder callback, boolean opaque) throws android.os.RemoteException {}
    public static void ready(IBinder callback, boolean opaque, boolean embedded) throws android.os.RemoteException {}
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
    static boolean embeddedHiddenByLocal=false;
    static boolean isMainProcess() { return true; }
    static boolean hasAnyEmbeddedRemote() { return false; }
    static boolean hasActiveEmbeddedRemote() { return false; }
    static void resume(Entry e) { if (e != null) e.resumed = true; }
    static class SdWindowHost { static void setEmbeddedAbove(boolean v) {} }
    static final class Entry {
        ActivityInfo info=new ActivityInfo();
        Activity activity=new Activity();
        IBinder token=new IBinder(){};
        IBinder remoteResult;
        Intent intent;
        Entry clearTopTarget;
        boolean resumed;
        boolean remoteHandoffDone;
        boolean aboveEmbedded;
        final ArrayList<IBinder> remoteObservers=new ArrayList<IBinder>();
        Entry(String name) { info.name=name; }
    }
    static final class FakeQueue {
        void postDelayed(Runnable r, long delay) { queue.add(r); }
    }
    static FakeQueue transitionQueue() { return new FakeQueue(); }
    static class SdWindowSession {
        static boolean hasDrawnWindow(IBinder token) { return true; }
    }
    static void completeRemoteHandoffIfNeeded(Entry e) {
        if (e.activity != null) {
            ActivityThread.events.add("handoff-ready");
            for (IBinder obs : e.remoteObservers) {
                try { SdRemoteActivities.ready(obs); } catch (RemoteException ignored) {}
            }
        }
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
        if(scenario.equals("remote-single-top-while-visible")) {
            Entry top = new Entry("SplashActivity");
            top.info.launchMode = ActivityInfo.LAUNCH_SINGLE_TOP;
            stack.add(top);
            ActivityThread.clients.put(top.token, new Object());
            hostVisible = true;
            Intent req = new Intent();
            req.album = new Object();
            IBinder cb = new IBinder(){};
            require(simulateTopLaunch(req, top.info, -1, cb, "fixture"), "remote singleTop must reuse visible top Activity");
            require(stack.size() == 1 && stack.get(0) == top, "remote singleTop must not push duplicate Activity");
            require(top.activity.delivered != null && top.activity.delivered.album == req.album, "remote Intent payload preserved");
            require(ActivityThread.scheduled.isEmpty(), "live Activity must receive onNewIntent synchronously before handoff");
            require(ActivityThread.events.indexOf("new-intent") >= 0
                    && ActivityThread.events.indexOf("new-intent") < ActivityThread.events.indexOf("handoff-ready"),
                    "onNewIntent must precede remote handoff/resume");
            require(top.remoteObservers.contains(cb), "remote observer registered");
            System.out.println("ACTIVITY_CLEAR_TOP=PASS|case="+scenario);
            return;
        }
        if(scenario.equals("remote-standard-not-reused")) {
            Entry top = new Entry("StandardActivity");
            top.info.launchMode = ActivityInfo.LAUNCH_MULTIPLE;
            stack.add(top);
            hostVisible = true;
            Intent req = new Intent();
            IBinder cb = new IBinder(){};
            require(!simulateTopLaunch(req, top.info, -1, cb, "fixture"), "remote standard Activity without SINGLE_TOP must not reuse");
            require(stack.size() == 2, "remote standard launch pushes new instance");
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
            r'        Entry previous=stack\.isEmpty\(\)\?null:stack\.get\(stack\.size\(\)-1\);\n.*?System\.err\.println\("SDACTIVITY=reused\|class="\+info\.name\+"\|reason=same-top-component"\);\n            return;\n        \}',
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
                     'two-standard-starts', 'pending-single-top-starts',
                     'remote-single-top-while-visible', 'remote-standard-not-reused']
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
    public static final int ROTATION_0 = 0, ROTATION_90 = 1, ROTATION_180 = 2, ROTATION_270 = 3;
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
    public final class Theme {
        public void applyStyle(int resId, boolean force) {}
        public TypedArray obtainStyledAttributes(int[] attrs) { return null; }
    }
    public Theme newTheme() { return new Theme(); }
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
        if (ActivityThread.deferTransactions) {
            ActivityThread.deferredTransactions.add(self);
            return;
        }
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
    'android/app/Instrumentation.java': r'''
package android.app;
import android.content.Intent;
public class Instrumentation {
    public void callActivityOnNewIntent(Activity target, Intent intent) {}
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
    public android.view.Window getWindow() { return null; }
    public void onTrimMemory(int level) {}
    public void onLowMemory() {}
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
    public static final ArrayList<String> appVisibilityEvents = new ArrayList<String>();
    public static final ArrayList<String> resizedEvents = new ArrayList<String>();
    public static IBinder resultRecipient;
    public static android.app.ResultInfo lastResult;
    public static final LinkedHashMap<IBinder, ClientRecord> records = new LinkedHashMap<IBinder, ClientRecord>();
    public static final LinkedHashMap<IWindow, Boolean> windowFocus = new LinkedHashMap<IWindow, Boolean>();
    public static final HashSet<String> noWindowClasses = new HashSet<String>();
    public static final HashSet<String> translucentClasses = new HashSet<String>();
    public static final HashMap<String, Integer> extraFlags = new HashMap<String, Integer>();
    public static final HashMap<String, Integer> extraUiVis = new HashMap<String, Integer>();
    public static final HashMap<String, Float> extraDim = new HashMap<String, Float>();
    public static boolean deferTransactions = false;
    public static final ArrayList<ClientTransaction> deferredTransactions = new ArrayList<ClientTransaction>();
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
                        if ("dispatchAppVisibility".equals(method.getName())) {
                            appVisibilityEvents.add(title + ":" + args[0]);
                            return null;
                        }
                        if ("resized".equals(method.getName())) {
                            resizedEvents.add(title);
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
            if (translucentClasses.contains(r.info.name)) {
                lp.format = android.graphics.PixelFormat.TRANSLUCENT;
                lp.flags = WindowManager.LayoutParams.FLAG_DIM_BEHIND;
            }
            if (extraFlags.containsKey(r.info.name)) lp.flags = extraFlags.get(r.info.name);
            if (extraUiVis.containsKey(r.info.name)) lp.subtreeSystemUiVisibility = extraUiVis.get(r.info.name);
            if (extraDim.containsKey(r.info.name)) lp.dimAmount = extraDim.get(r.info.name);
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
                        if (translucentClasses.contains(launch.info.name)) {
                            lp.format = android.graphics.PixelFormat.TRANSLUCENT;
                            lp.flags = WindowManager.LayoutParams.FLAG_DIM_BEHIND;
                        }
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
    public void handleWindowVisibility(IBinder token, boolean show) {
        ClientRecord r = records.get(token);
        if (r != null) {
            if (show) {
                r.state = ActivityLifecycleItem.ON_START;
                relayoutWindow(token, View.VISIBLE);
                events.add("restart-visible:" + shortName(r.info));
            } else {
                relayoutWindow(token, View.GONE);
            }
        }
    }
    public static boolean reportedResumed = false;
    public static boolean resumedAtLastResume = false;
    public void handleResumeActivity(IBinder token, boolean finalStateRequest, boolean isForward, String reason) {
        resumedAtLastResume = reportedResumed;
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
    public static String currentProcess = NAME;
    public static final HashMap<String, String> processOverrides = new HashMap<String, String>();
    public static String processName() { return currentProcess; }
    public static List<ResolveInfo> resolveActivities(Intent intent, String resolvedType, int flags) {
        String cls = intent.getComponent() != null ? intent.getComponent().getClassName() : "fixture.LauncherActivity";
        ResolveInfo ri = new ResolveInfo();
        ri.activityInfo = new ActivityInfo();
        ri.activityInfo.packageName = NAME;
        ri.activityInfo.processName = processOverrides.containsKey(cls) ? processOverrides.get(cls) : NAME;
        ri.activityInfo.taskAffinity = NAME;
        ri.activityInfo.name = cls;
        ri.activityInfo.launchMode = ActivityInfo.LAUNCH_MULTIPLE;
        return Collections.singletonList(ri);
    }
}
class SdServices {
    private static final java.util.IdentityHashMap<IBinder, Boolean> resumedTokens = new java.util.IdentityHashMap<IBinder, Boolean>();
    public static boolean lastResumed = false;
    public static final java.util.List<Boolean> resumedTransitions = new java.util.ArrayList<Boolean>();
    public static final java.util.List<Boolean> visibilityNotifications = new java.util.ArrayList<Boolean>();
    public static void reportActivityResumed(IBinder token, boolean resumed) {
        if (token == null) return;
        resumedTokens.put(token, Boolean.valueOf(resumed));
        boolean any = false;
        for (Boolean v : resumedTokens.values()) if (Boolean.TRUE.equals(v)) { any = true; break; }
        if (lastResumed != any || resumedTransitions.isEmpty()) resumedTransitions.add(Boolean.valueOf(any));
        lastResumed = any;
        android.app.ActivityThread.reportedResumed = any;
    }
    public static void onProcessVisibilityChanged(boolean foreground) {
        visibilityNotifications.add(Boolean.valueOf(foreground));
    }
    public static ActivityManager.TaskDescription getActivityTaskDescription(IBinder token) {
        return new ActivityManager.TaskDescription();
    }
    public static void registerActivity(IBinder token, ActivityInfo info, Intent intent, int displayId) {}
}
class SdDisplayShim {
    public static int WIDTH = 1080, HEIGHT = 1920, ROTATION = 0;
    public static final int DENSITY = 480, DISPLAY_ID = 0;
    public static boolean setRotation(int r) { boolean c = (ROTATION != r); ROTATION = r; return c; }
    public static boolean isLandscape() { return ROTATION == 1 || ROTATION == 3; }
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
class SdCoverSnapshot {
    public static boolean lastSecure = false;
    static boolean wasLastCaptureSecure() { return lastSecure; }
    static final class Frame {
        int[] pixels;
        int width;
        int height;
        Frame() {}
        Frame(int[] pixels, int width, int height, String source) {
            this.pixels = pixels;
            this.width = width;
            this.height = height;
        }
    }
    static Frame compositeOver(Frame base, Frame overlay) { return overlay != null ? overlay : base; }
}
class SdWindowHost {
    public static boolean activityTimingEnabled() { return false; }
    public static boolean isStarted() { return true; }
    public static boolean hardware() { return true; }
    public static void cancelCover() {}
    public static boolean returnNullCover = false;
    public static SdCoverSnapshot.Frame captureCover() { return captureCover(false); }
    public static SdCoverSnapshot.Frame captureCover(boolean transparent) { return returnNullCover ? null : new SdCoverSnapshot.Frame(); }
    public static boolean embedded = false;
    public static boolean embeddedAbove = false;
    public static int unmapIdleCount = 0;
    public static int commitCoverCount = 0;
    public static int restoreRetainedCount = 0;
    public static int clearRetainedCount = 0;
    public static int raiseEmbeddedCount = 0;
    public static long commitCover(SdCoverSnapshot.Frame cover) { commitCoverCount++; return commitCoverCount; }
    public static long restoreRetainedCover() { restoreRetainedCount++; return restoreRetainedCount; }
    public static void clearRetainedCover() { clearRetainedCount++; }
    public static void completeCoverLifecycle(long generation) {}
    public static void markAppWindow(long id) {}
    public static void updateBackIndicator(int side, int y, float progress, boolean armed) {}
    public static boolean sbVisible;
    public static int sbWidth, sbHeight, sbBgColor, sbUpdates;
    public static boolean sbLightIcons;
    public static void updateStatusBar(boolean visible, int width, int height, boolean lightIcons, int bgColor) {
        sbVisible = visible; sbWidth = width; sbHeight = height; sbLightIcons = lightIcons; sbBgColor = bgColor; sbUpdates++;
    }
    public static void updateStatusBar(boolean visible, int width, int height, boolean lightIcons, int bgColor,
                                       android.view.View controllerRoot, float dimAbove) {
        updateStatusBar(visible, width, height, lightIcons, bgColor);
    }
    public static void setDimLayer(int belowZ, float dimAmount) {}
    public static void requestFrame() {}
    public static void stop() {}
    public static boolean moveTaskToBack() { return true; }
    public static void unmapIdle() { unmapIdleCount++; }
    public static boolean isDialogWindow() { return false; }
    public static boolean isEmbedded() { return embedded; }
    public static void raiseEmbedded() { raiseEmbeddedCount++; }
    public static void setEmbeddedAbove(boolean above) { embeddedAbove = above; }
    public static Boolean embeddedActiveOverride = null;
    public static boolean isEmbeddedActive() { return embeddedActiveOverride != null ? embeddedActiveOverride.booleanValue() : embeddedAbove; }
    public static int packCoverFd(int[] pixels) { return -1; }
    public static int[] unpackCoverFd(int fd, int count) { return null; }
}
class SdUiModeManager {
    public static boolean isCarMode() { return false; }
    public static int effectiveUiMode() { return android.content.res.Configuration.UI_MODE_TYPE_NORMAL | android.content.res.Configuration.UI_MODE_NIGHT_NO; }
}
class SdRuntime {
    public static void ensureUiHost() {}
    public static void ensureUiHost(boolean embedded) {}
    public static void flushPendingPersistenceBeforeExit() {}
}
class SdGmsPolicy {
    public static boolean isGmsPackage(String pkg) { return false; }
}
class SdRemoteActivities {
    interface Lifecycle {
        void ready(boolean opaque);
        default void ready(boolean opaque, boolean embedded) { ready(opaque); }
        default void dispatched() {}
        void finished(int code, Intent value, boolean foreground);
        void backgrounded();
        void failed(String type);
        void cover(int width, int height, boolean opaque, android.os.ParcelFileDescriptor pfd);
        void moveTaskToBack();
    }
    interface ProbeCallback {
        void onResult(boolean responsive, boolean transportTimeout);
        default void onResult(boolean responsive, boolean transportTimeout, boolean progressed) {
            onResult(responsive, transportTimeout);
        }
    }
    public static Lifecycle lastLifecycle;
    public static boolean lastEmbedded;
    public static int probeCount;
    public static ProbeCallback lastProbeCallback;
    public static int reapCount;
    public static boolean lastReapAllowSignal;
    public static int cancelCount;
    public static IBinder start(Intent intent, ActivityInfo info, String callerClass, boolean forResult, boolean embedded, Lifecycle cb) {
        lastLifecycle = cb;
        lastEmbedded = embedded;
        return new android.os.Binder();
    }
    public static IBinder start(Intent intent, ActivityInfo info, String callerClass, boolean forResult, Lifecycle cb) { return null; }
    public static void start(Intent intent, ActivityInfo info, Lifecycle cb) {}
    public static void requestFinish(ActivityInfo info, IBinder callbackToken) {}
    public static void cancel(IBinder callbackToken) { cancelCount++; }
    public static void probeMainLooper(IBinder callbackToken, int timeoutMs, ProbeCallback cb) {
        probeCount++;
        lastProbeCallback = cb;
    }
    public static void reapUnresponsive(IBinder callbackToken, boolean allowSignalFallback) {
        reapCount++;
        lastReapAllowSignal = allowSignalFallback;
    }
    public static void ready(IBinder callback) throws android.os.RemoteException {}
    public static void ready(IBinder callback, boolean opaque) throws android.os.RemoteException {}
    public static void ready(IBinder callback, boolean opaque, boolean embedded) throws android.os.RemoteException {}
    public static void finish(IBinder callback, int code, Intent data, boolean fg) throws android.os.RemoteException {}
    public static void background(IBinder callback) throws android.os.RemoteException {}
    public static void sendCover(IBinder callback, int w, int h, boolean opaque, android.os.ParcelFileDescriptor pfd) throws android.os.RemoteException {}
    public static void moveTaskToBack(IBinder callback) throws android.os.RemoteException {}
}
class SdPermissionController {
    public static boolean isPromptActive() { return false; }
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
    public static boolean active = true;
    public static boolean requested() { return active; }
}
class SdServiceHost {
    public static void closeAll() {}
    public static boolean hasLiveServices() { return false; }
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
    public static void detach(Surface surface) {
        attached.remove(surface);
    }
    public static void remove(long id) { visibleMap.remove(id); }
}
class SdViewRepair {
    public static void markDirty() {}
}
class SdInputMethods {
    public static void hostFocus(boolean active) {}
    public static boolean dismissIfVisible() { return false; }
}
class SdSurfaceViews {
    public static void syncChildren(long id) {}
}
class SdViewDump {
    public static void dump() {}
    public static android.view.View windowView(Object client) { return null; }
}
class SdPower {
    public static volatile boolean lastWindowKeepScreenOn;
    public static void setWindowKeepScreenOn(boolean active) { lastWindowKeepScreenOn = active; }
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
import android.content.pm.ActivityInfo;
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
            require((ActivityThread.relayoutWindow(token, View.VISIBLE) & (firstDraw | replaced)) == (firstDraw | replaced),
                    "Showing a previously detached surface must report surface changed and request a draw report");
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
            require(Arrays.asList("new-intent", "pause:ActivityC(finishing)", "result:ActivityB", "resume:ActivityA")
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

        if ("task-policy-matrix".equals(scenario)) {
            // Helper to construct ActivityInfo
            String mm = "com.tencent.mm";
            String qq = "com.tencent.mobileqq";
            String ali = "com.eg.android.AlipayGphone";
            String bili = "tv.danmaku.bili";
            String yyb = "com.tencent.android.qqdownloader";

            // 1. WeChat :tools (same affinity) -> embedded
            ActivityInfo a = new ActivityInfo();
            a.packageName = mm; a.processName = mm + ":tools"; a.taskAffinity = mm;
            require(!SdTaskPolicy.shouldLaunchIndependent(new Intent(), a, mm, mm, true, false),
                    "WeChat :tools must be embedded");
            // Even with FLAG_ACTIVITY_NEW_TASK from Application/Service context if same affinity!
            require(!SdTaskPolicy.shouldLaunchIndependent(new Intent().addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), a, mm, mm, true, false),
                    "Same affinity + NEW_TASK must stay embedded");
            // Unless NEW_TASK | MULTIPLE_TASK
            require(SdTaskPolicy.shouldLaunchIndependent(
                    new Intent().addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK),
                    a, mm, mm, true, false),
                    "NEW_TASK | MULTIPLE_TASK must launch independent");

            // 2. WeChat :appbrand0 AppBrandUI (distinct affinity + singleTask) -> independent
            a = new ActivityInfo();
            a.packageName = mm; a.processName = mm + ":appbrand0"; a.taskAffinity = ".AppBrandUI";
            a.launchMode = ActivityInfo.LAUNCH_SINGLE_TASK;
            require(SdTaskPolicy.shouldLaunchIndependent(new Intent(), a, mm, mm, true, false),
                    "WeChat AppBrandUI must launch independent");

            // 3. WeChat :appbrand0 AppBrandPluginUI (same affinity) -> embedded
            a = new ActivityInfo();
            a.packageName = mm; a.processName = mm + ":appbrand0"; a.taskAffinity = mm;
            require(!SdTaskPolicy.shouldLaunchIndependent(new Intent(), a, mm, mm, true, false),
                    "WeChat AppBrandPluginUI must stay embedded");

            // 4. QQ :tool QQBrowserActivity (same affinity, excludeFromRecents) -> embedded
            a = new ActivityInfo();
            a.packageName = qq; a.processName = qq + ":tool"; a.taskAffinity = qq;
            a.flags = ActivityInfo.FLAG_EXCLUDE_FROM_RECENTS;
            require(!SdTaskPolicy.shouldLaunchIndependent(new Intent().addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), a, qq, qq, true, false),
                    "QQBrowserActivity must stay embedded");

            // 5. QQ :mini1 AppBrandUI1 -> independent; WxaContainerActivity0 -> embedded; MultiTask0 -> independent
            a = new ActivityInfo();
            a.packageName = qq; a.processName = qq + ":mini1"; a.taskAffinity = ".mini1";
            a.launchMode = ActivityInfo.LAUNCH_SINGLE_TASK;
            require(SdTaskPolicy.shouldLaunchIndependent(new Intent(), a, qq, qq, true, false),
                    "QQ AppBrandUI1 must launch independent");
            a = new ActivityInfo();
            a.packageName = qq; a.processName = qq + ":wxa_container0"; a.taskAffinity = qq;
            require(!SdTaskPolicy.shouldLaunchIndependent(new Intent(), a, qq, qq, true, false),
                    "QQ WxaContainerActivity0 must stay embedded");
            a = new ActivityInfo();
            a.packageName = qq; a.processName = qq + ":wxa_container0"; a.taskAffinity = ":wxa_container0";
            a.launchMode = ActivityInfo.LAUNCH_SINGLE_TASK;
            require(SdTaskPolicy.shouldLaunchIndependent(new Intent(), a, qq, qq, true, false),
                    "QQ WxaContainerMultiTaskActivity0 must launch independent");

            // 6. Alipay :lite1 XRiverLite1 (standard + distinct affinity): NEW_TASK -> independent, else embedded
            a = new ActivityInfo();
            a.packageName = ali; a.processName = ali + ":lite1"; a.taskAffinity = ":lite1";
            require(!SdTaskPolicy.shouldLaunchIndependent(new Intent(), a, ali, ali, true, false),
                    "Alipay XRiverLite1 without NEW_TASK stays embedded");
            require(SdTaskPolicy.shouldLaunchIndependent(new Intent().addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), a, ali, ali, true, false),
                    "Alipay XRiverLite1 with NEW_TASK launches independent");

            // 7. Bilibili :web -> embedded, :AppContainer0 + NEW_TASK -> independent
            a = new ActivityInfo();
            a.packageName = bili; a.processName = bili + ":web"; a.taskAffinity = bili;
            require(!SdTaskPolicy.shouldLaunchIndependent(new Intent(), a, bili, bili, true, false),
                    "Bilibili :web must stay embedded");
            a.taskAffinity = ":AppContainer0";
            require(SdTaskPolicy.shouldLaunchIndependent(new Intent().addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), a, bili, bili, true, false),
                    "Bilibili AppContainer0 + NEW_TASK must launch independent");

            // 8. excludeFromRecents suppresses distinct affinity
            a = new ActivityInfo();
            a.packageName = ali; a.processName = ali + ":push8"; a.taskAffinity = "com.alipay.lockscreen";
            a.launchMode = ActivityInfo.LAUNCH_SINGLE_INSTANCE;
            a.flags = ActivityInfo.FLAG_EXCLUDE_FROM_RECENTS;
            require(!SdTaskPolicy.shouldLaunchIndependent(new Intent().addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), a, ali, ali, true, false),
                    "excludeFromRecents must never spawn independent card");

            // 9. Explicit empty taskAffinity (null from PackageParser or "") stays embedded
            a = new ActivityInfo();
            a.packageName = ali; a.processName = ali + ":push"; a.taskAffinity = null;
            a.launchMode = ActivityInfo.LAUNCH_SINGLE_TASK;
            require(!SdTaskPolicy.shouldLaunchIndependent(new Intent().addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), a, ali, ali, true, false),
                    "Empty taskAffinity must stay embedded");

            // 10. Cold-start redirect from empty stack (Yingyongbao :daemon SplashActivity) -> embedded
            a = new ActivityInfo();
            a.packageName = yyb; a.processName = yyb + ":daemon"; a.taskAffinity = ".Splash";
            a.launchMode = ActivityInfo.LAUNCH_SINGLE_TASK;
            require(!SdTaskPolicy.shouldLaunchIndependent(new Intent().addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), a, yyb, yyb, false, false),
                    "Empty caller stack redirect must stay embedded");

            // 11. Document launch mode & FLAG_ACTIVITY_NEW_DOCUMENT & FLAG_ACTIVITY_LAUNCH_ADJACENT
            a = new ActivityInfo();
            a.packageName = "com.phoenix.read"; a.processName = "com.phoenix.read:minigame200";
            a.taskAffinity = "com.phoenix.read"; a.documentLaunchMode = ActivityInfo.DOCUMENT_LAUNCH_INTO_EXISTING;
            require(SdTaskPolicy.shouldLaunchIndependent(new Intent(), a, "com.phoenix.read", "com.phoenix.read", true, false),
                    "DOCUMENT_LAUNCH_INTO_EXISTING must launch independent");
            a.documentLaunchMode = ActivityInfo.DOCUMENT_LAUNCH_NEVER;
            require(!SdTaskPolicy.shouldLaunchIndependent(new Intent().addFlags(Intent.FLAG_ACTIVITY_NEW_DOCUMENT), a, "com.phoenix.read", "com.phoenix.read", true, false),
                    "DOCUMENT_LAUNCH_NEVER must suppress NEW_DOCUMENT");
            require(SdTaskPolicy.shouldLaunchIndependent(new Intent().addFlags(Intent.FLAG_ACTIVITY_LAUNCH_ADJACENT), a, "com.phoenix.read", "com.phoenix.read", true, false),
                    "LAUNCH_ADJACENT must launch independent");

            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("remote-launch-watchdog-and-actual-embedded".equals(scenario)) {
            SdApkPackage.processOverrides.put("fixture.SubEmbedded", "fixture:sub0");
            SdApkPackage.processOverrides.put("fixture.SubDoc", "fixture:sub1");
            SdActivityHost.requestStart(intentFor("Launcher"));
            Handler.advanceBy(30);
            IBinder tokL = tokens().get(0);
            ActivityThread.finishDrawWindow(tokL);
            SdActivityHost.onActivityIdle(tokL);
            Handler.drainReady();

            // 1. Watchdog must NOT arm before START_ACTIVITY is dispatched to the target endpoint
            ActivityThread.events.clear();
            SdRemoteActivities.probeCount = 0;
            SdRemoteActivities.reapCount = 0;
            SdRemoteActivities.cancelCount = 0;
            SdActivityHost.requestStart(intentFor("SubEmbedded"));
            Handler.drainReady();
            require(SdRemoteActivities.lastEmbedded && SdWindowHost.embeddedAbove,
                    "SubEmbedded should request embedded=true and raise embeddedAbove");
            require(ActivityThread.events.contains("pause:Launcher"),
                    "Launcher should pause when launching remote Activity");
            SdRemoteActivities.Lifecycle subCb = SdRemoteActivities.lastLifecycle;

            Handler.advanceBy(SdActivityHost.REMOTE_LAUNCH_TIMEOUT_MS + 5000L);
            require(SdRemoteActivities.probeCount == 0 && SdWindowHost.embeddedAbove,
                    "Watchdog must not fire before dispatched()");

            // 2. Once dispatched(), watchdog fires after REMOTE_LAUNCH_TIMEOUT_MS and probes main Looper
            subCb.dispatched();
            Handler.advanceBy(SdActivityHost.REMOTE_LAUNCH_TIMEOUT_MS - 10L);
            require(SdRemoteActivities.probeCount == 0, "Watchdog must not fire early");
            Handler.advanceBy(20L);
            require(SdRemoteActivities.probeCount == 1 && SdRemoteActivities.lastProbeCallback != null,
                    "Watchdog must probe target main Looper at REMOTE_LAUNCH_TIMEOUT_MS");

            // 3. Responsive main Looper (slow launch) keeps waiting without bouncing caller or reaping
            ActivityThread.events.clear();
            SdRemoteActivities.ProbeCallback probe1 = SdRemoteActivities.lastProbeCallback;
            SdRemoteActivities.lastProbeCallback = null;
            probe1.onResult(true, false);
            Handler.drainReady();
            require(SdRemoteActivities.reapCount == 0 && SdWindowHost.embeddedAbove
                    && !ActivityThread.events.contains("resume:Launcher"),
                    "Responsive probe must not reap or spuriously resume caller");

            // Re-armed watchdog fires again after another REMOTE_LAUNCH_TIMEOUT_MS
            Handler.advanceBy(SdActivityHost.REMOTE_LAUNCH_TIMEOUT_MS + 10L);
            require(SdRemoteActivities.probeCount == 2 && SdRemoteActivities.lastProbeCallback != null,
                    "Responsive probe must re-arm launch watchdog");

            // 4. Unresponsive probe while process is actively making progress does NOT reap
            //    (up to REMOTE_MAX_PROGRESS_EXTENSIONS), nor do fewer than REMOTE_UNRESPONSIVE_STRIKES
            //    stalled probes; a responsive probe resets strikes/extensions.
            int expectedProbes = 2;
            ActivityThread.events.clear();
            for (int ext = 0; ext < SdActivityHost.REMOTE_MAX_PROGRESS_EXTENSIONS; ext++) {
                SdRemoteActivities.ProbeCallback p = SdRemoteActivities.lastProbeCallback;
                SdRemoteActivities.lastProbeCallback = null;
                p.onResult(false, false, true);
                Handler.drainReady();
                require(SdRemoteActivities.reapCount == 0 && SdWindowHost.embeddedAbove
                        && !ActivityThread.events.contains("resume:Launcher"),
                        "Progressing unresponsive probe must not reap (ext=" + ext + ")");
                Handler.advanceBy(SdActivityHost.REMOTE_LAUNCH_TIMEOUT_MS + 10L);
                expectedProbes++;
                require(SdRemoteActivities.probeCount == expectedProbes && SdRemoteActivities.lastProbeCallback != null,
                        "Progressing probe must re-arm watchdog (ext=" + ext + ")");
            }
            // Once max progress extensions are exhausted, stalled strikes begin counting;
            // fewer than REMOTE_UNRESPONSIVE_STRIKES still keeps waiting.
            for (int s = 1; s < SdActivityHost.REMOTE_UNRESPONSIVE_STRIKES; s++) {
                SdRemoteActivities.ProbeCallback p = SdRemoteActivities.lastProbeCallback;
                SdRemoteActivities.lastProbeCallback = null;
                p.onResult(false, false, true);
                Handler.drainReady();
                require(SdRemoteActivities.reapCount == 0,
                        "Must not reap before REMOTE_UNRESPONSIVE_STRIKES (strike=" + s + ")");
                Handler.advanceBy(SdActivityHost.REMOTE_LAUNCH_TIMEOUT_MS + 10L);
                expectedProbes++;
                require(SdRemoteActivities.probeCount == expectedProbes,
                        "Sub-threshold strike must re-arm watchdog");
            }
            // A responsive probe resets strikes back to zero.
            SdRemoteActivities.ProbeCallback resetProbe = SdRemoteActivities.lastProbeCallback;
            SdRemoteActivities.lastProbeCallback = null;
            resetProbe.onResult(true, false, false);
            Handler.drainReady();
            Handler.advanceBy(SdActivityHost.REMOTE_LAUNCH_TIMEOUT_MS + 10L);
            expectedProbes++;
            require(SdRemoteActivities.probeCount == expectedProbes && SdRemoteActivities.reapCount == 0,
                    "Responsive probe must reset strike counter");

            // Consecutive stalled probes reaching REMOTE_UNRESPONSIVE_STRIKES reap secondary process,
            // remove remote, cancel callback, and resume caller.
            for (int s = 1; s <= SdActivityHost.REMOTE_UNRESPONSIVE_STRIKES; s++) {
                ActivityThread.events.clear();
                SdRemoteActivities.ProbeCallback p = SdRemoteActivities.lastProbeCallback;
                SdRemoteActivities.lastProbeCallback = null;
                p.onResult(false, false, false);
                Handler.drainReady();
                if (s < SdActivityHost.REMOTE_UNRESPONSIVE_STRIKES) {
                    require(SdRemoteActivities.reapCount == 0,
                            "Stalled probe " + s + " must not reap yet");
                    Handler.advanceBy(SdActivityHost.REMOTE_LAUNCH_TIMEOUT_MS + 10L);
                    expectedProbes++;
                    require(SdRemoteActivities.probeCount == expectedProbes,
                            "Stalled probe " + s + " must re-arm watchdog");
                }
            }
            require(SdRemoteActivities.reapCount == 1 && !SdRemoteActivities.lastReapAllowSignal,
                    "Unresponsive secondary process with live Binder must be reaped via endpoint without SIGKILL fallback");
            require(SdRemoteActivities.cancelCount >= 1 && !SdWindowHost.embeddedAbove
                    && !SdActivityHost.hasActiveEmbeddedRemote()
                    && ActivityThread.events.contains("resume:Launcher"),
                    "Unresponsive probe must complete remote cleanly, lower embeddedAbove, and resume caller");

            // 5. Requested independent (NEW_DOCUMENT) but pre-warmed child reports actualEmbedded=true;
            // before ready() arrives, focus(false) handoff while SdWindowHost.isEmbeddedActive() is true
            // must NOT trigger false hostVisibility(false) / cover commit; ready() cancels watchdog.
            SdActivityHost.requestStart(intentFor("SubDoc").addFlags(Intent.FLAG_ACTIVITY_NEW_DOCUMENT));
            Handler.drainReady();
            require(!SdRemoteActivities.lastEmbedded && !SdWindowHost.embeddedAbove,
                    "SubDoc with NEW_DOCUMENT should initially request independent mode");
            int coverBeforeFocus = SdWindowHost.commitCoverCount;
            ActivityThread.events.clear();
            SdWindowHost.embeddedActiveOverride = Boolean.TRUE;
            SdWindowSession.focus(false);
            Handler.drainReady();
            SdWindowHost.embeddedActiveOverride = null;
            require(SdWindowHost.commitCoverCount == coverBeforeFocus
                    && !ActivityThread.events.contains("stop:Launcher"),
                    "focus(false) during active embedded child handoff must not commit cover or stop host before ready()");
            SdRemoteActivities.Lifecycle docCb = SdRemoteActivities.lastLifecycle;
            docCb.dispatched();
            docCb.ready(true, true);
            Handler.drainReady();
            require(SdWindowHost.embeddedAbove && SdActivityHost.hasActiveEmbeddedRemote(),
                    "actualEmbedded=true must reconcile remote to embedded and raise embeddedAbove");
            Handler.advanceBy(SdActivityHost.REMOTE_LAUNCH_TIMEOUT_MS * 2L);
            require(SdRemoteActivities.probeCount == expectedProbes,
                    "ready() must cancel armed launch watchdog");
            ActivityThread.events.clear();
            docCb.backgrounded();
            Handler.drainReady();
            require(!SdWindowHost.embeddedAbove && ActivityThread.events.contains("resume:Launcher"),
                    "Backgrounding reconciled embedded remote must lower embeddedAbove and resume caller");

            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("embedded-hidden-by-local".equals(scenario)) {
            // Main launches embedded :daemon SplashActivity; :daemon launches MainActivity back
            // in main WITHOUT finishing SplashActivity. MainActivity must hide :daemon, commit
            // its own cover immediately on background, resume on foreground, and reveal :daemon
            // again if MainActivity finishes while :daemon is still alive.
            SdApkPackage.processOverrides.put("fixture.DaemonSplash", "fixture:daemon");
            SdActivityHost.requestStart(intentFor("DaemonSplash"));
            Handler.drainReady();
            require(SdRemoteActivities.lastEmbedded && SdWindowHost.embeddedAbove,
                    "DaemonSplash must start embedded with embeddedAbove=true");
            SdRemoteActivities.Lifecycle daemonCb = SdRemoteActivities.lastLifecycle;
            daemonCb.ready(false);
            require(SdActivityHost.hasActiveEmbeddedRemote(), "DaemonSplash should be active embedded remote");

            // :daemon pushes MainActivity onto main stack while staying alive
            IBinder remoteToken = new android.os.Binder();
            SdActivityHost.requestRemoteStart(
                    intentFor("MainActivity"),
                    remoteToken, "fixture", "fixture.DaemonSplash", false, false);
            Handler.advanceBy(30);
            IBinder mainTok = tokens().get(0);
            ActivityThread.finishDrawWindow(mainTok);
            Handler.drainReady();
            require(!SdWindowHost.embeddedAbove, "MainActivity draw must lower embedded child");
            require(!SdActivityHost.hasActiveEmbeddedRemote(), "Hidden embedded child must not report active");

            // Background must commit cover immediately (no 350ms wait)
            int coversBefore = SdWindowHost.commitCoverCount;
            SdActivityHost.hostVisibility(false);
            require(SdWindowHost.commitCoverCount == coversBefore + 1,
                    "MainActivity above hidden embedded child must commit cover immediately");

            // Foreground must resume MainActivity (not skip via delegated=embedded)
            ActivityThread.events.clear();
            SdActivityHost.hostVisibility(true);
            require(ActivityThread.events.contains("resume:MainActivity"),
                    "Foreground must resume MainActivity when embedded child is hidden");

            // Finishing MainActivity while DaemonSplash is still alive reveals DaemonSplash
            SdActivityHost.requestFinish(mainTok, Activity.RESULT_CANCELED, null);
            Handler.drainReady();
            require(SdWindowHost.embeddedAbove, "Finishing MainActivity over live embedded child must re-raise it");
            require(SdActivityHost.hasActiveEmbeddedRemote(), "DaemonSplash should be active again");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("embedded-unmap-after-remote-ready".equals(scenario)) {
            // Embedded :daemon launches MainActivity in main and finishes SplashActivity BEFORE
            // MainActivity sends ready(). Once ready() arrives, :daemon must unmapIdle().
            SdInstrumentation.active = false;
            SdApkPackage.currentProcess = "fixture:daemon";
            SdApkPackage.processOverrides.put("fixture.DaemonSplash", "fixture:daemon");
            SdWindowHost.embedded = true;
            SdActivityHost.requestRemoteStart(
                    intentFor("DaemonSplash"),
                    new android.os.Binder(), "fixture", null, false, true);
            Handler.advanceBy(30);
            IBinder splashTok = tokens().get(0);
            require(SdActivityHost.isTaskRootToken(splashTok, null),
                    "Cold-start embedded DaemonSplash without remoteCaller must remain task root");
            SdActivityHost.requestStart(intentFor("MainActivity"));
            Handler.drainReady();
            SdRemoteActivities.Lifecycle mainCb = SdRemoteActivities.lastLifecycle;
            SdActivityHost.requestFinish(splashTok, Activity.RESULT_CANCELED, null);
            Handler.drainReady();
            int unmapsBefore = SdWindowHost.unmapIdleCount;
            mainCb.ready(true);
            Handler.drainReady();
            require(SdWindowHost.unmapIdleCount == unmapsBefore + 1,
                    "Embedded child with empty stack must unmapIdle once pending remote reports ready");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("draw-timeout-preserves-under-translucent".equals(scenario)) {
            ActivityThread.translucentClasses.add("fixture.TranslucentLogin");
            SdActivityHost.requestStart(intentFor("Launcher"));
            Handler.advanceBy(30);
            IBinder tokL = tokens().get(0);
            ActivityThread.finishDrawWindow(tokL);
            SdActivityHost.onActivityIdle(tokL);
            Handler.drainReady();

            SdActivityHost.requestStart(intentFor("ActivityA"));
            Handler.advanceBy(30);
            IBinder tokA = tokens().get(1);
            ActivityThread.finishDrawWindow(tokA);
            Handler.drainReady();

            SdActivityHost.requestStart(intentFor("ActivityB"));
            Handler.advanceBy(30);
            IBinder tokB = tokens().get(2);
            ActivityThread.finishDrawWindow(tokB);
            Handler.drainReady();
            // Finish Launcher while ActivityB is drawn (not idle yet) and before TranslucentLogin starts.
            SdActivityHost.requestFinish(tokL, Activity.RESULT_CANCELED, null);
            Handler.drainReady();
            require(ActivityThread.records.containsKey(tokL),
                    "Launcher finish should be deferred while ActivityB is not yet idle");

            // Launch translucent T without drawing it, then trigger 5000ms draw-timeout.
            SdActivityHost.requestStart(intentFor("TranslucentLogin"));
            Handler.advanceBy(30);
            ActivityThread.events.clear();
            Handler.advanceBy(SdActivityHost.TRANSITION_DRAW_TIMEOUT_MS + 50);
            require(!ActivityThread.events.contains("stop:ActivityB"),
                    "draw-timeout must not stop opaque ActivityB under undrawn translucent Activity");
            require(ActivityThread.events.contains("stop:ActivityA"),
                    "draw-timeout must still stop ActivityA occluded by opaque ActivityB");
            require(ActivityThread.events.contains("destroy:Launcher"),
                    "draw-timeout must destroy pendingDestroy Launcher when live stack ActivityB is drawn");
            require(SdSurfaceStore.visibleMap.get(3L) == Boolean.TRUE,
                    "ActivityB surface must stay visible under undrawn translucent Activity");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("opaque-over-translucent-stops-base".equals(scenario)) {
            ActivityThread.translucentClasses.add("fixture.TranslucentLogin");
            SdActivityHost.requestStart(intentFor("ActivityA"));
            Handler.advanceBy(30);
            IBinder tokA = tokens().get(0);
            ActivityThread.finishDrawWindow(tokA);
            SdActivityHost.onActivityIdle(tokA);
            Handler.drainReady();

            SdActivityHost.requestStart(intentFor("TranslucentLogin"));
            Handler.advanceBy(30);
            IBinder tokT = tokens().get(1);
            ActivityThread.finishDrawWindow(tokT);
            SdActivityHost.onActivityIdle(tokT);
            Handler.drainReady();
            require(!ActivityThread.events.contains("stop:ActivityA"),
                    "Translucent Activity must leave ActivityA visible and unstopped");

            SdActivityHost.requestStart(intentFor("ActivityC"));
            Handler.advanceBy(30);
            IBinder tokC = tokens().get(2);
            ActivityThread.finishDrawWindow(tokC);
            SdActivityHost.onActivityIdle(tokC);
            Handler.drainReady();
            require(ActivityThread.events.contains("stop:TranslucentLogin"),
                    "Opaque ActivityC must stop TranslucentLogin");
            require(ActivityThread.events.contains("stop:ActivityA"),
                    "Opaque ActivityC over TranslucentLogin must also stop ActivityA");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("translucent-restarts-stopped-base".equals(scenario)) {
            ActivityThread.translucentClasses.add("fixture.TranslucentLogin");
            SdActivityHost.requestStart(intentFor("ActivityA"));
            Handler.advanceBy(30);
            IBinder tokA = tokens().get(0);
            ActivityThread.finishDrawWindow(tokA);
            SdActivityHost.onActivityIdle(tokA);
            Handler.drainReady();

            SdActivityHost.requestStart(intentFor("TranslucentLogin"));
            Handler.advanceBy(30);
            IBinder tokT = tokens().get(1);
            ActivityThread.finishDrawWindow(tokT);
            SdActivityHost.onActivityIdle(tokT);
            Handler.drainReady();

            SdActivityHost.requestStart(intentFor("OpaqueOauth"));
            Handler.advanceBy(30);
            IBinder tokO = tokens().get(2);
            ActivityThread.finishDrawWindow(tokO);
            SdActivityHost.onActivityIdle(tokO);
            Handler.drainReady();
            require(ActivityThread.records.get(tokA).state == android.app.servertransaction.ActivityLifecycleItem.ON_STOP,
                    "ActivityA must be stopped under OpaqueOauth");

            ActivityThread.events.clear();
            SdActivityHost.requestFinish(tokO, Activity.RESULT_CANCELED, null);
            Handler.drainReady();
            require(ActivityThread.events.contains("restart-visible:ActivityA"),
                    "Revealing TranslucentLogin must restart stopped ActivityA underneath");
            require(ActivityThread.events.indexOf("restart-visible:ActivityA")
                    < ActivityThread.events.indexOf("resume:TranslucentLogin"),
                    "ActivityA must restart before TranslucentLogin resumes");
            require(ActivityThread.records.get(tokA).state == android.app.servertransaction.ActivityLifecycleItem.ON_START,
                    "ActivityA must restart to ON_START (not ON_RESUME)");

            // Backgrounding must stop both ActivityA and TranslucentLogin; foregrounding must restart ActivityA.
            ActivityThread.events.clear();
            SdActivityHost.hostVisibility(false);
            require(ActivityThread.events.contains("stop:TranslucentLogin")
                    && ActivityThread.events.contains("stop:ActivityA"),
                    "hostVisibility(false) must stop both translucent top and underlying base Activity");
            ActivityThread.events.clear();
            SdActivityHost.hostVisibility(true);
            require(ActivityThread.events.contains("restart-visible:ActivityA")
                    && ActivityThread.events.contains("resume:TranslucentLogin"),
                    "hostVisibility(true) must restart stopped ActivityA under translucent top");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("rapid-launch-pauses-superseded".equals(scenario)) {
            ActivityThread.deferTransactions = true;
            SdActivityHost.requestStart(intentFor("ActivityA"));
            Handler.drainReady();
            require(ActivityThread.deferredTransactions.size() == 1 && ActivityThread.records.isEmpty(),
                    "ActivityA ClientTransaction must be deferred before ActivityB launches");
            ActivityThread.deferTransactions = false;
            SdActivityHost.requestStart(intentFor("ActivityB"));
            Handler.advanceBy(30);
            IBinder tokB = tokens().get(0);
            require("fixture.ActivityB".equals(ActivityThread.records.get(tokB).info.name),
                    "ActivityB must launch first while ActivityA transaction is deferred");
            ActivityThread.finishDrawWindow(tokB);
            SdActivityHost.onActivityIdle(tokB);
            Handler.drainReady();

            // Now execute A's delayed launch transaction after B is already top and settled.
            ArrayList<android.app.servertransaction.ClientTransaction> pending =
                    new ArrayList<android.app.servertransaction.ClientTransaction>(ActivityThread.deferredTransactions);
            ActivityThread.deferredTransactions.clear();
            for (android.app.servertransaction.ClientTransaction tx : pending) {
                ActivityThread.currentActivityThread().executeTransaction(tx);
            }
            Handler.advanceBy(30);
            IBinder tokA = null;
            for (IBinder t : ActivityThread.records.keySet()) {
                if ("fixture.ActivityA".equals(ActivityThread.records.get(t).info.name)) tokA = t;
            }
            require(tokA != null, "Delayed ActivityA must have been created");
            require(ActivityThread.records.get(tokA).state == android.app.servertransaction.ActivityLifecycleItem.ON_STOP,
                    "Superseded ActivityA must be paused and stopped once top ActivityB is settled");
            require(ActivityThread.records.get(tokB).state == android.app.servertransaction.ActivityLifecycleItem.ON_RESUME,
                    "Top ActivityB must remain resumed");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("cover-clients-include-base-under-translucent".equals(scenario)) {
            ActivityThread.translucentClasses.add("fixture.TranslucentLogin");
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

            SdActivityHost.requestStart(intentFor("TranslucentLogin"));
            Handler.advanceBy(30);
            IBinder tokT = tokens().get(2);
            ActivityThread.finishDrawWindow(tokT);
            SdActivityHost.onActivityIdle(tokT);
            Handler.drainReady();

            List<Object> clients = Arrays.asList(SdWindowSession.coverWindowClients());
            require(clients.contains(ActivityThread.records.get(tokB).window),
                    "Cover clients must include opaque ActivityB under translucent top");
            require(clients.contains(ActivityThread.records.get(tokT).window),
                    "Cover clients must include translucent top Activity");
            require(!clients.contains(ActivityThread.records.get(tokA).window),
                    "Cover clients must exclude occluded ActivityA");

            // Reset drawn=false on visible windows (e.g. mid-transition relayout): fallback must still return them.
            ActivityThread.relayoutWindow(tokB, View.GONE);
            ActivityThread.relayoutWindow(tokB, View.VISIBLE);
            ActivityThread.relayoutWindow(tokT, View.GONE);
            ActivityThread.relayoutWindow(tokT, View.VISIBLE);
            List<Object> fallbackClients = Arrays.asList(SdWindowSession.coverWindowClients());
            require(fallbackClients.contains(ActivityThread.records.get(tokB).window)
                    && fallbackClients.contains(ActivityThread.records.get(tokT).window),
                    "Undrawn visible windows must still be returned by cover fallback pass");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("visibility-true-skips-occluded-and-ime-skips-hidden".equals(scenario)) {
            ActivityThread.translucentClasses.add("fixture.TranslucentLogin");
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

            SdActivityHost.requestStart(intentFor("TranslucentLogin"));
            Handler.advanceBy(30);
            IBinder tokT = tokens().get(2);
            ActivityThread.finishDrawWindow(tokT);
            SdActivityHost.onActivityIdle(tokT);
            Handler.drainReady();

            ActivityThread.resizedEvents.clear();
            SdWindowSession.imeHeight(600);
            require(!ActivityThread.resizedEvents.contains("ActivityA"),
                    "imeHeight must not resize hidden stopped ActivityA");
            require(ActivityThread.resizedEvents.contains("ActivityB")
                    && ActivityThread.resizedEvents.contains("TranslucentLogin"),
                    "imeHeight must resize visible windows");

            SdWindowSession.visibility(SdWindowSession.VISIBILITY_MINIMIZED);
            ActivityThread.appVisibilityEvents.clear();
            SdWindowSession.visibility(5);
            require(!ActivityThread.appVisibilityEvents.contains("ActivityA:true"),
                    "visibility(true) must skip occluded ActivityA: " + ActivityThread.appVisibilityEvents);
            require(ActivityThread.appVisibilityEvents.contains("ActivityB:true")
                    && ActivityThread.appVisibilityEvents.contains("TranslucentLogin:true"),
                    "visibility(true) must notify unoccluded windows: " + ActivityThread.appVisibilityEvents);
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("retained-cover-fallback-and-secure-clear".equals(scenario)) {
            SdActivityHost.requestStart(intentFor("ActivityA"));
            Handler.advanceBy(30);
            SdWindowHost.returnNullCover = true;
            SdCoverSnapshot.lastSecure = false;
            SdActivityHost.hostVisibility(false);
            require(SdWindowHost.restoreRetainedCount == 1 && SdWindowHost.clearRetainedCount == 0,
                    "Non-secure null cover must call restoreRetainedCover");

            SdActivityHost.hostVisibility(true);
            SdCoverSnapshot.lastSecure = true;
            SdActivityHost.hostVisibility(false);
            require(SdWindowHost.clearRetainedCount == 1 && SdWindowHost.restoreRetainedCount == 1,
                    "FLAG_SECURE null cover must call clearRetainedCover without restoring prior cover");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("status-bar-appearance-policy".equals(scenario)) {
            ActivityThread.extraFlags.put("fixture.LightApp",
                    android.view.WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
            ActivityThread.extraUiVis.put("fixture.LightApp", View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR);
            SdActivityHost.requestStart(intentFor("LightApp"));
            Handler.advanceBy(30);
            IBinder tokLight = tokens().get(0);
            require(SdWindowHost.sbVisible && SdWindowHost.sbHeight == 63 && SdWindowHost.sbLightIcons
                    && SdWindowHost.sbBgColor == 0,
                    "Light status bar with DRAWS_SYSTEM_BAR_BACKGROUNDS must be transparent with dark icons: vis="
                            + SdWindowHost.sbVisible + " light=" + SdWindowHost.sbLightIcons + " bg=" + SdWindowHost.sbBgColor);

            // Translucent non-dimmed shell over LightApp preserves dark icons.
            ActivityThread.translucentClasses.add("fixture.ClearOverlay");
            ActivityThread.extraFlags.put("fixture.ClearOverlay", 0);
            SdActivityHost.requestStart(intentFor("ClearOverlay"));
            Handler.advanceBy(30);
            IBinder tokClear = tokens().get(1);
            require(SdWindowHost.sbVisible && SdWindowHost.sbLightIcons,
                    "Undimmed translucent overlay must preserve underlying dark status bar icons");

            // Dimmed overlay flips dark icons to light icons for contrast.
            ActivityThread.extraFlags.put("fixture.ClearOverlay",
                    android.view.WindowManager.LayoutParams.FLAG_DIM_BEHIND);
            ActivityThread.extraDim.put("fixture.ClearOverlay", 0.5f);
            ActivityThread.relayoutWindow(tokClear, View.VISIBLE);
            require(SdWindowHost.sbVisible && !SdWindowHost.sbLightIcons,
                    "Dimmed overlay (dimAmount>=0.35) must switch status bar icons to light");

            // Fullscreen flag hides status bar even on translucent top window.
            ActivityThread.extraFlags.put("fixture.ClearOverlay",
                    android.view.WindowManager.LayoutParams.FLAG_FULLSCREEN);
            ActivityThread.relayoutWindow(tokClear, View.VISIBLE);
            require(!SdWindowHost.sbVisible, "FLAG_FULLSCREEN must hide status bar");

            // SYSTEM_UI_FLAG_FULLSCREEN hides status bar on base window too.
            ActivityThread.extraFlags.put("fixture.ClearOverlay", 0);
            ActivityThread.relayoutWindow(tokClear, View.GONE);
            ActivityThread.extraUiVis.put("fixture.LightApp", View.SYSTEM_UI_FLAG_FULLSCREEN);
            ActivityThread.relayoutWindow(tokLight, View.VISIBLE);
            require(!SdWindowHost.sbVisible, "SYSTEM_UI_FLAG_FULLSCREEN must hide status bar");

            // Legacy app without DRAWS_SYSTEM_BAR_BACKGROUNDS gets opaque black; translucent gets scrim.
            ActivityThread.extraFlags.put("fixture.LightApp", 0);
            ActivityThread.extraUiVis.put("fixture.LightApp", 0);
            ActivityThread.relayoutWindow(tokLight, View.VISIBLE);
            require(SdWindowHost.sbVisible && !SdWindowHost.sbLightIcons && SdWindowHost.sbBgColor == 0xFF000000,
                    "Legacy window must receive opaque black status bar background");
            ActivityThread.extraFlags.put("fixture.LightApp",
                    android.view.WindowManager.LayoutParams.FLAG_TRANSLUCENT_STATUS);
            ActivityThread.relayoutWindow(tokLight, View.VISIBLE);
            require(SdWindowHost.sbVisible && !SdWindowHost.sbLightIcons && SdWindowHost.sbBgColor == 0x66000000,
                    "FLAG_TRANSLUCENT_STATUS must receive translucent scrim");

            // Combined DRAWS_SYSTEM_BAR_BACKGROUNDS | TRANSLUCENT_STATUS | LIGHT_STATUS_BAR keeps
            // transparent overlay (DecorView draws its own color) without forcing light icons to white.
            ActivityThread.extraFlags.put("fixture.LightApp",
                    android.view.WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS
                            | android.view.WindowManager.LayoutParams.FLAG_TRANSLUCENT_STATUS);
            ActivityThread.extraUiVis.put("fixture.LightApp", View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR);
            ActivityThread.relayoutWindow(tokLight, View.VISIBLE);
            require(SdWindowHost.sbVisible && SdWindowHost.sbBgColor == 0 && SdWindowHost.sbLightIcons,
                    "DRAWS_SYSTEM_BAR_BACKGROUNDS|TRANSLUCENT_STATUS|LIGHT_STATUS_BAR must preserve light bar flag");

            // Opaque fullscreen light window with FLAG_DIM_BEHIND must NOT dim its own status bar icons.
            ActivityThread.extraFlags.put("fixture.LightApp",
                    android.view.WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS
                            | android.view.WindowManager.LayoutParams.FLAG_DIM_BEHIND);
            ActivityThread.extraDim.put("fixture.LightApp", 0.6f);
            ActivityThread.relayoutWindow(tokLight, View.VISIBLE);
            require(SdWindowHost.sbVisible && SdWindowHost.sbLightIcons,
                    "Opaque fullscreen window must not dim its own status bar icons");
            ActivityThread.extraDim.remove("fixture.LightApp");

            // FLAG_FORCE_NOT_FULLSCREEN overrides FLAG_FULLSCREEN.
            ActivityThread.extraFlags.put("fixture.LightApp",
                    android.view.WindowManager.LayoutParams.FLAG_FULLSCREEN
                            | android.view.WindowManager.LayoutParams.FLAG_FORCE_NOT_FULLSCREEN);
            ActivityThread.relayoutWindow(tokLight, View.VISIBLE);
            require(SdWindowHost.sbVisible, "FLAG_FORCE_NOT_FULLSCREEN must override FLAG_FULLSCREEN");

            // Background and landscape hide status bar.
            SdWindowSession.visibility(SdWindowSession.VISIBILITY_MINIMIZED);
            require(!SdWindowHost.sbVisible, "Minimized host must hide status bar");
            SdWindowSession.visibility(5);
            require(SdWindowHost.sbVisible, "Foreground host must restore status bar");
            SdDisplayShim.setRotation(android.view.Surface.ROTATION_90);
            SdWindowSession.onDisplayRotationChanged();
            require(!SdWindowHost.sbVisible, "Landscape rotation must hide status bar");
            System.out.println("ACTIVITY_TRANSITION=PASS|case=" + scenario);
            return;
        }

        if ("process-resumed-and-screen-state".equals(scenario)) {
            SdActivityHost.requestStart(intentFor("MainUI"));
            Handler.advanceBy(30);
            IBinder tokMain = tokens().get(0);
            SdActivityHost.onActivityIdle(tokMain);
            Handler.advanceBy(30);
            require(SdServices.lastResumed, "Launched foreground Activity must report resumed=true");

            // Intra-app foreground transition must never dip lastResumed to false during previous.onPause().
            SdServices.resumedTransitions.clear();
            SdActivityHost.requestStart(intentFor("DetailUI"));
            Handler.advanceBy(30);
            require(SdServices.lastResumed, "Foreground Activity transition must keep resumed=true");
            require(!SdServices.resumedTransitions.contains(Boolean.FALSE),
                    "Intra-app foreground transition must not report resumed=false: " + SdServices.resumedTransitions);

            // Background via Wayland visibility clears resumed=false and notifies siblings.
            SdServices.visibilityNotifications.clear();
            SdWindowSession.visibility(SdWindowSession.VISIBILITY_MINIMIZED);
            Handler.advanceBy(30);
            require(!SdServices.lastResumed, "Minimized host must report resumed=false");
            require(SdServices.visibilityNotifications.contains(Boolean.FALSE),
                    "Background transition must notify visibility=false");

            // Resume via Wayland visibility restores resumed=true BEFORE handleResumeActivity runs.
            ActivityThread.resumedAtLastResume = false;
            SdServices.visibilityNotifications.clear();
            SdWindowSession.visibility(5);
            Handler.advanceBy(30);
            require(SdServices.lastResumed, "Foreground resume must report resumed=true");
            require(ActivityThread.resumedAtLastResume,
                    "resumed=true must be published before handleResumeActivity (onStart/onResume)");
            require(SdServices.visibilityNotifications.contains(Boolean.TRUE),
                    "Foreground transition must notify visibility=true");

            // Screen off + lock pauses/stops without capturing a Wayland cover.
            int coversBefore = SdWindowHost.commitCoverCount;
            SdWindowSession.hostScreenState(false, true);
            Handler.advanceBy(30);
            require(!SdServices.lastResumed, "Screen-off must report resumed=false");
            require(SdWindowHost.commitCoverCount == coversBefore,
                    "Screen-off must not trigger a Wayland cover snapshot");

            // Screen on while still locked must remain paused/stopped.
            SdWindowSession.hostScreenState(true, true);
            Handler.advanceBy(30);
            require(!SdServices.lastResumed, "Screen-on while locked must stay resumed=false");

            // Unlock resumes Activity and restores resumed=true before handleResumeActivity.
            ActivityThread.resumedAtLastResume = false;
            SdWindowSession.hostScreenState(true, false);
            Handler.advanceBy(30);
            require(SdServices.lastResumed && ActivityThread.resumedAtLastResume,
                    "Unlock must resume Activity with resumed=true before handleResumeActivity");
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
            str(REPO / 'scripts/device/SdTaskPolicy.java'),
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
            'task-policy-matrix',
            'embedded-hidden-by-local',
            'remote-launch-watchdog-and-actual-embedded',
            'embedded-unmap-after-remote-ready',
            'draw-timeout-preserves-under-translucent',
            'opaque-over-translucent-stops-base',
            'translucent-restarts-stopped-base',
            'rapid-launch-pauses-superseded',
            'cover-clients-include-base-under-translucent',
            'visibility-true-skips-occluded-and-ime-skips-hidden',
            'retained-cover-fallback-and-secure-clear',
            'status-bar-appearance-policy',
            'process-resumed-and-screen-state',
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

    def test_proc_stat_progress_parser(self):
        stubs = {
            'SdApkPackage.java': 'public class SdApkPackage { public static final String NAME = "fixture"; }\n',
            'SdKernelServices.java': 'import android.os.*; public class SdKernelServices { public static boolean enabled(){return false;} public static String processName(String a,String b){return a;} public static IServiceManager registry(){return null;} }\n',
            'SdServiceEndpoint.java': 'public class SdServiceEndpoint { public static final String DESCRIPTOR="d"; public static final int START_ACTIVITY=8,FINISH_ACTIVITY=10,PING_MAIN=11,REAP_UNRESPONSIVE=12; }\n',
            'SdProcessStartup.java': 'import android.os.IBinder; import java.util.concurrent.atomic.AtomicBoolean; public class SdProcessStartup { public static IBinder awaitEndpoint(String n,String m){return null;} public static IBinder awaitEndpoint(String n,String m,AtomicBoolean c){return null;} }\n',
            'org/saildroid/host/HostApi.java': 'package org.saildroid.host; public class HostApi { public static void startActivityProcess(String a,String b,String c){} }\n',
            'StatProbeRunner.java': r'''
public class StatProbeRunner {
    private static void req(boolean ok, String m) { if (!ok) throw new AssertionError(m); }
    public static void main(String[] args) {
        // fields after (comm): 0:state 1:ppid 2:pgrp 3:sess 4:tty 5:tpgid 6:flags 7:minflt 8:cminflt 9:majflt 10:cmajflt 11:utime 12:stime
        String normal = "1234 (app:proc) R 1 1 1 0 -1 4194304 500 0 12 0 34 56 0 0 20 0";
        req(SdRemoteActivities.parseProcStatProgress(normal) == 12L + 34L + 56L, "normal parse failed");
        String tricky = "9999 (worker (1) a b) D 1 1 1 0 -1 0 0 0 7 0 0 3 0 0";
        req(SdRemoteActivities.parseProcStatProgress(tricky) == 10L, "tricky comm parse failed");
        req(SdRemoteActivities.parseProcStatProgress(null) == -1L, "null");
        req(SdRemoteActivities.parseProcStatProgress("123 (no-close R 1 2 3") == -1L, "no rparen");
        req(SdRemoteActivities.parseProcStatProgress("123 (short) R 1 2 3") == -1L, "too short");
        req(SdRemoteActivities.parseProcStatProgress("123 (bad) R 1 2 3 0 0 0 0 0 x 0 1 2") == -1L, "nan");
        req(SdRemoteActivities.parseProcStatProgress("123 (neg) R 1 2 3 0 0 0 0 0 -1 0 1 2") == -1L, "neg");
        req(SdRemoteActivities.readProcessProgress(0) == -1L, "pid 0");
        System.out.println("PROC_STAT_PROGRESS=PASS");
    }
}
''',
        }
        with tempfile.TemporaryDirectory(prefix='saildroid-stat-probe-') as tmp:
            td = Path(tmp)
            files = [str(REPO / 'scripts/device/SdRemoteActivities.java')]
            for rel, body in stubs.items():
                fp = td / rel
                fp.parent.mkdir(parents=True, exist_ok=True)
                fp.write_text(body)
                files.append(str(fp))
            out = td / 'classes'
            out.mkdir()
            subprocess.run(
                [JAVAC, '--release', '8', '-nowarn', '-cp', str(self.framework), '-d', str(out), *files],
                check=True, timeout=45,
            )
            cp = os.pathsep.join([str(out), str(self.framework)])
            res = subprocess.run([JAVA, '-cp', cp, 'StatProbeRunner'], capture_output=True, text=True, timeout=10)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn('PROC_STAT_PROGRESS=PASS', res.stdout)


if __name__ == '__main__':
    unittest.main()
