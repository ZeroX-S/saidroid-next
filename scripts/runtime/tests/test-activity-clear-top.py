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


if __name__ == '__main__':
    unittest.main()
