import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.PrintStream;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.StandardCopyOption;
import java.util.*;

/** Explicit, one-shot diagnostics on the authenticated application control socket. */
public final class SdRuntimeDiagnostics {
    private static final Set<String> unsupported=new HashSet<String>();
    private static final class DiagnosticOutput {
        // The app is free to redirect its Java streams. Runtime diagnostics
        // continue to use the launcher-owned standard error descriptor.
        static final PrintStream stream = new PrintStream(new FileOutputStream(FileDescriptor.err), true);
    }
    static void write(String message) {
        DiagnosticOutput.stream.println(message);
    }
    // Called on the main looper only for a local transaction with frame timing enabled.
    static void sampleNextActivityIfRequested(String activity) {
        if (mainSampling) return;
        try {
            File request = new File(SdApkPackage.DATA, "cache/.saildroid-sample-next-activity");
            if (!request.isFile() || request.length() != 0 || !request.delete()) return;
            final Thread main = Thread.currentThread();
            final int tid = android.os.Process.myTid();
            final long start = System.nanoTime();
            Thread worker = new Thread(() -> {
                try {
                    sampleMainActivity(main, tid, activity, start);
                } catch (RuntimeException | OutOfMemoryError failure) {
                    write("SDMAIN_STACK=failed|series=" + start + "|error=" + failure.getClass().getName());
                } finally {
                    mainSampling = false;
                }
            }, "SailDroid activity sampler");
            worker.setDaemon(true);
            mainSampling = true;
            worker.start();
        } catch (RuntimeException | OutOfMemoryError failure) {
            mainSampling = false;
            write("SDMAIN_STACK=failed|error=" + failure.getClass().getName());
        }
    }
    private static volatile boolean mainSampling;

    private static void sampleMainActivity(Thread main, int tid, String activity, long start) {
        final int limit = 120;
        final long deadline = start + 2_500_000_000L;
        long[] before = new long[limit];
        long[] after = new long[limit];
        StackTraceElement[][] stacks = new StackTraceElement[limit][];
        int count = 0;
        while (count < limit && SdWindowHost.activityTimingEnabled()) {
            before[count] = System.nanoTime();
            if (before[count] >= deadline) break;
            stacks[count] = main.getStackTrace();
            after[count] = System.nanoTime();
            count++;
            try {
                Thread.sleep(20);
            } catch (InterruptedException interrupted) {
                Thread.currentThread().interrupt();
                break;
            }
        }
        // Emit after collection. A capture can wait for an ART safepoint, so both
        // ends of every acquisition are recorded alongside the sampled frames.
        write("SDMAIN_STACK=begin|series=" + start + "|tid=" + tid + "|class=" + activity
                + "|time_ns=" + start + "|count=" + count);
        Map<StackTraceElement,Integer> dictionary = new LinkedHashMap<>();
        for (int i = 0; i < count; i++) {
            StringBuilder ids = new StringBuilder();
            StackTraceElement[] frames = stacks[i];
            for (int j = 0; j < frames.length; j++) {
                if (j == 96 && frames.length > 128) {
                    ids.append(",...");
                    j = frames.length - 32;
                }
                StackTraceElement frame = frames[j];
                Integer id = dictionary.get(frame);
                if (id == null) {
                    id = dictionary.size();
                    dictionary.put(frame, id);
                    write("SDMAIN_STACK=frame|series=" + start + "|id=" + id + "|method=" + frame);
                }
                if (ids.length() > 0) ids.append(',');
                ids.append(id);
            }
            write("SDMAIN_STACK=sample|series=" + start + "|i=" + i + "|from_ns=" + before[i]
                    + "|time_ns=" + after[i] + "|depth=" + frames.length + "|stack=" + ids);
        }
        write("SDMAIN_STACK=end|series=" + start + "|samples=" + count + "|frames=" + dictionary.size());
    }
    private static final class ReportingHandler implements Thread.UncaughtExceptionHandler {
        final Thread.UncaughtExceptionHandler delegate;
        ReportingHandler(Thread.UncaughtExceptionHandler delegate){this.delegate=delegate;}
        public void uncaughtException(Thread thread,Throwable failure){System.err.println("SDRUNTIME=uncaught|thread="+thread.getName()+"|type="+failure.getClass().getName());failure.printStackTrace();try{SdViewDump.dump();}catch(Throwable ignored){}if(delegate!=null)delegate.uncaughtException(thread,failure);else Runtime.getRuntime().halt(10);}
    }
    private static final class ReportingPreHandler implements Thread.UncaughtExceptionHandler {
        final Thread.UncaughtExceptionHandler delegate;
        ReportingPreHandler(Thread.UncaughtExceptionHandler delegate){this.delegate=delegate;}
        public void uncaughtException(Thread thread,Throwable failure){System.err.println("SDRUNTIME=uncaught_pre|thread="+thread.getName()+"|type="+failure.getClass().getName());failure.printStackTrace();try{SdViewDump.dump();}catch(Throwable ignored){}if(delegate!=null)delegate.uncaughtException(thread,failure);}
    }
    public static synchronized void captureUncaught(){
        if(System.getenv("SAILDROID_ANDROID_LOG_STDERR")==null)return;
        try{
            java.lang.reflect.Method get=Thread.class.getDeclaredMethod("getUncaughtExceptionPreHandler");
            java.lang.reflect.Method set=Thread.class.getDeclaredMethod("setUncaughtExceptionPreHandler",Thread.UncaughtExceptionHandler.class);
            Thread.UncaughtExceptionHandler handler=(Thread.UncaughtExceptionHandler)get.invoke(null);
            if(!(handler instanceof ReportingPreHandler))set.invoke(null,new ReportingPreHandler(handler));
            return;
        }catch(ReflectiveOperationException unavailable){/* Older cores retain the default-handler diagnostic. */}
        Thread.UncaughtExceptionHandler handler=Thread.getDefaultUncaughtExceptionHandler();if(!(handler instanceof ReportingHandler))Thread.setDefaultUncaughtExceptionHandler(new ReportingHandler(handler));
    }
    public static UnsupportedOperationException unsupported(String owner,java.lang.reflect.Method method){
        String message=owner+": "+method.toGenericString();
        if(System.getenv("SAILDROID_ANDROID_LOG_STDERR")!=null)synchronized(unsupported){if(unsupported.add(message))System.err.println("SDUNSUPPORTED="+message);}
        return new UnsupportedOperationException(message);
    }
    public static void dumpThreads(){
        long memoryStart=android.os.SystemClock.uptimeMillis();long[] memoryParts=new long[3],memtrack=new long[1];
        long pss=android.os.Debug.getPss(android.os.Process.myPid(),memoryParts,memtrack);
        android.os.Debug.MemoryInfo memory=new android.os.Debug.MemoryInfo();android.os.Debug.getMemoryInfo(memory);
        write("SDMEMORY=measured|pid="+android.os.Process.myPid()+"|pss_kb="+pss+"|uss_kb="+memoryParts[0]+"|swap_pss_kb="+memoryParts[1]+"|rss_kb="+memoryParts[2]+"|info_pss_kb="+memory.getTotalPss()+"|elapsed_ms="+(android.os.SystemClock.uptimeMillis()-memoryStart)+"|source=linux-smaps|memtrack=unavailable");
        write("SDDIAGNOSTICS=threads_begin|pid="+android.os.Process.myPid());
        Map<Thread,StackTraceElement[]> traces=Thread.getAllStackTraces();
        ArrayList<Thread> threads=new ArrayList<Thread>(traces.keySet());
        Collections.sort(threads,new Comparator<Thread>(){public int compare(Thread a,Thread b){return a.getName().compareTo(b.getName());}});
        for(Thread thread:threads){write("SDTHREAD=name:"+thread.getName()+"|id="+thread.getId()+"|state="+thread.getState());for(StackTraceElement frame:traces.get(thread))write("\tat "+frame);}
        write("SDDIAGNOSTICS=threads_end|count="+threads.size());
        final android.os.Looper main=android.os.Looper.getMainLooper();
        if(main!=null){
            main.dump(new android.util.Printer(){public void println(String text){write("SDDIAGNOSTICS=looper|"+text);}},"");
            android.os.Message message=android.os.Message.obtain(new android.os.Handler(main),new Runnable(){public void run(){SdActivityHost.dumpState();SdDisplayFrames.dumpState();SdViewDump.dump();write("SDDIAGNOSTICS=main_complete");}});message.setAsynchronous(true);message.getTarget().sendMessage(message);
        }
        try{SdServices.activityManager().dumpBroadcasts();}catch(IllegalStateException notApplication){}
        if(System.getProperty("saidroid.apk")!=null)for(android.content.pm.PackageParser.Activity receiver:SdApkPackage.parsed().receivers)for(android.content.pm.PackageParser.ActivityIntentInfo filter:receiver.intents)for(int i=0;i<filter.countActions();i++)write("SDDIAGNOSTICS=manifest_receiver|class="+receiver.info.name+"|process="+receiver.info.processName+"|action="+filter.getAction(i));
    }

    private static final int TOMBSTONE_MAGIC = 0x53445442; // "SDTB"
    private static final int TOMBSTONE_VERSION = 1;
    private static final int MAX_TOMBSTONE_ENTRIES = 6;
    private static final int MAX_PARCEL_BYTES = 512 * 1024;
    private static final int MAX_SNAPSHOT_BYTES = MAX_TOMBSTONE_ENTRIES * (2 * MAX_PARCEL_BYTES + 16) + 1024;

    private static File tombstoneDir() {
        if (SdApkPackage.DATA == null || SdApkPackage.DATA.isEmpty()) return null;
        File cache = new File(SdApkPackage.DATA, "cache");
        if (!cache.isDirectory() && !cache.mkdirs()) return null;
        if (Files.isSymbolicLink(cache.toPath())) return null;
        return cache;
    }

    public static android.os.Bundle captureActivityInstanceState(android.app.Activity activity) {
        if (activity == null || activity.isFinishing() || activity.isDestroyed()) return null;
        try {
            android.app.ActivityThread thread = android.app.ActivityThread.currentActivityThread();
            if (thread == null || thread.getInstrumentation() == null) return null;
            android.os.Bundle state = new android.os.Bundle();
            thread.getInstrumentation().callActivityOnSaveInstanceState(activity, state);
            return state.isEmpty() ? null : state;
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static byte[] marshallSafe(android.os.Parcelable value) {
        if (value == null) return new byte[0];
        android.os.Parcel parcel = android.os.Parcel.obtain();
        try {
            value.writeToParcel(parcel, 0);
            if (parcel.hasFileDescriptors()) return new byte[0];
            byte[] bytes = parcel.marshall();
            return (bytes != null && bytes.length <= MAX_PARCEL_BYTES) ? bytes : new byte[0];
        } catch (Throwable ignored) {
            return new byte[0];
        } finally {
            parcel.recycle();
        }
    }

    public static void saveTombstoneSnapshot(List<android.content.Intent> intents,
                                             List<android.os.Bundle> bundles) {
        try {
            if ("org.saildroid.manager".equals(SdApkPackage.NAME) || intents == null || intents.isEmpty()) return;
            File cache = tombstoneDir();
            if (cache == null) return;
            File apk = new File(SdApkPackage.APK);
            if (!apk.isFile()) return;
            int total = intents.size();
            int startIdx = Math.max(0, total - MAX_TOMBSTONE_ENTRIES);
            ArrayList<byte[]> encodedIntents = new ArrayList<byte[]>(total - startIdx);
            ArrayList<byte[]> encodedBundles = new ArrayList<byte[]>(total - startIdx);
            for (int i = startIdx; i < total; i++) {
                byte[] intentBytes = marshallSafe(intents.get(i));
                if (intentBytes.length == 0) continue;
                byte[] bundleBytes = (bundles != null && i < bundles.size())
                        ? marshallSafe(bundles.get(i)) : new byte[0];
                encodedIntents.add(intentBytes);
                encodedBundles.add(bundleBytes);
            }
            int count = encodedIntents.size();
            if (count == 0) return;
            File tmp = File.createTempFile(".saildroid-tombstone-", ".tmp", cache);
            boolean moved = false;
            try {
                try (DataOutputStream out = new DataOutputStream(new BufferedOutputStream(new FileOutputStream(tmp), 8192))) {
                    out.writeInt(TOMBSTONE_MAGIC);
                    out.writeInt(TOMBSTONE_VERSION);
                    out.writeLong(apk.length());
                    out.writeLong(apk.lastModified());
                    out.writeInt(count);
                    for (int i = 0; i < count; i++) {
                        byte[] intentBytes = encodedIntents.get(i);
                        byte[] bundleBytes = encodedBundles.get(i);
                        out.writeInt(intentBytes.length);
                        out.write(intentBytes);
                        out.writeInt(bundleBytes.length);
                        if (bundleBytes.length > 0) out.write(bundleBytes);
                    }
                    out.flush();
                }
                File target = new File(cache, ".saildroid-tombstone-v1.bin");
                try {
                    Files.move(tmp.toPath(), target.toPath(),
                            StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                } catch (AtomicMoveNotSupportedException fallback) {
                    Files.move(tmp.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING);
                }
                moved = true;
                write("SDTOMBSTONE=saved|package=" + SdApkPackage.NAME + "|activities=" + count);
            } finally {
                if (!moved) tmp.delete();
            }
        } catch (Throwable ignored) {
        }
    }

    public static boolean isTombstoneArmed() {
        try {
            File cache = tombstoneDir();
            if (cache == null) return false;
            return Files.exists(new File(cache, ".saildroid-tombstone-armed").toPath(), LinkOption.NOFOLLOW_LINKS);
        } catch (Throwable ignored) {
            return false;
        }
    }

    public static boolean consumeTombstoneSnapshot(List<android.content.Intent> outIntents,
                                                   List<android.os.Bundle> outBundles) {
        try {
            File cache = tombstoneDir();
            if (cache == null) return false;
            File armed = new File(cache, ".saildroid-tombstone-armed");
            File snap = new File(cache, ".saildroid-tombstone-v1.bin");
            if (!Files.exists(armed.toPath(), LinkOption.NOFOLLOW_LINKS)) return false;
            Files.deleteIfExists(armed.toPath());
            java.nio.file.Path snapPath = snap.toPath();
            byte[] rawSnapshot;
            try {
                if (!Files.isRegularFile(snapPath, LinkOption.NOFOLLOW_LINKS)) return false;
                if (Files.size(snapPath) > MAX_SNAPSHOT_BYTES) return false;
                try (java.io.InputStream is = Files.newInputStream(snapPath, LinkOption.NOFOLLOW_LINKS);
                     java.io.ByteArrayOutputStream baos = new java.io.ByteArrayOutputStream()) {
                    byte[] buf = new byte[8192];
                    int read;
                    int totalRead = 0;
                    while ((read = is.read(buf)) >= 0) {
                        totalRead += read;
                        if (totalRead > MAX_SNAPSHOT_BYTES) return false;
                        baos.write(buf, 0, read);
                    }
                    rawSnapshot = baos.toByteArray();
                }
            } finally {
                Files.deleteIfExists(snapPath);
            }
            File apk = new File(SdApkPackage.APK);
            if (!apk.isFile()) return false;
            ClassLoader appLoader = SdRuntimeDiagnostics.class.getClassLoader();
            try {
                android.app.Application app = android.app.ActivityThread.currentApplication();
                if (app != null && app.getClassLoader() != null) appLoader = app.getClassLoader();
            } catch (Throwable ignored) {}
            ArrayList<android.content.Intent> parsedIntents = new ArrayList<android.content.Intent>();
            ArrayList<android.os.Bundle> parsedBundles = new ArrayList<android.os.Bundle>();
            try (DataInputStream in = new DataInputStream(
                    new BufferedInputStream(new java.io.ByteArrayInputStream(rawSnapshot)))) {
                if (in.readInt() != TOMBSTONE_MAGIC || in.readInt() != TOMBSTONE_VERSION) return false;
                if (in.readLong() != apk.length() || in.readLong() != apk.lastModified()) return false;
                int count = in.readInt();
                if (count <= 0 || count > MAX_TOMBSTONE_ENTRIES) return false;
                for (int i = 0; i < count; i++) {
                    int ilen = in.readInt();
                    if (ilen <= 0 || ilen > MAX_PARCEL_BYTES) return false;
                    byte[] ibytes = new byte[ilen];
                    in.readFully(ibytes);
                    android.os.Parcel ip = android.os.Parcel.obtain();
                    android.content.Intent intent;
                    try {
                        ip.unmarshall(ibytes, 0, ilen);
                        ip.setDataPosition(0);
                        intent = android.content.Intent.CREATOR.createFromParcel(ip);
                    } finally {
                        ip.recycle();
                    }
                    if (intent == null) return false;
                    intent.setExtrasClassLoader(appLoader);
                    int blen = in.readInt();
                    if (blen < 0 || blen > MAX_PARCEL_BYTES) return false;
                    android.os.Bundle bundle = null;
                    if (blen > 0) {
                        byte[] bbytes = new byte[blen];
                        in.readFully(bbytes);
                        android.os.Parcel bp = android.os.Parcel.obtain();
                        try {
                            bp.unmarshall(bbytes, 0, blen);
                            bp.setDataPosition(0);
                            bundle = android.os.Bundle.CREATOR.createFromParcel(bp);
                            if (bundle != null) bundle.setClassLoader(appLoader);
                        } catch (Throwable ignored) {
                            bundle = null;
                        } finally {
                            bp.recycle();
                        }
                    }
                    parsedIntents.add(intent);
                    parsedBundles.add(bundle);
                }
                if (in.read() != -1) return false;
            }
            if (parsedIntents.isEmpty()) return false;
            outIntents.addAll(parsedIntents);
            outBundles.addAll(parsedBundles);
            write("SDTOMBSTONE=restored|package=" + SdApkPackage.NAME + "|activities=" + parsedIntents.size());
            return true;
        } catch (Throwable failure) {
            outIntents.clear();
            outBundles.clear();
            write("SDTOMBSTONE=restore_skipped|cause=" + failure.getClass().getSimpleName());
            return false;
        }
    }

    public static void clearTombstoneSnapshot() {
        try {
            File cache = tombstoneDir();
            if (cache == null) return;
            File armed = new File(cache, ".saildroid-tombstone-armed");
            if (Files.exists(armed.toPath(), LinkOption.NOFOLLOW_LINKS)) {
                write("SDTOMBSTONE=armed_preserved|package=" + SdApkPackage.NAME);
                return;
            }
            Files.deleteIfExists(new File(cache, ".saildroid-tombstone-v1.bin").toPath());
        } catch (Throwable ignored) {
        }
    }

    private static volatile android.os.Handler mainHandler;

    public static void trimMemory(final int level) {
        final android.os.Looper main = android.os.Looper.getMainLooper();
        if (main == null) return;
        Runnable task = new Runnable() {
            @Override public void run() {
                try {
                    android.app.Application app = android.app.ActivityThread.currentApplication();
                    if (app != null) {
                        try { app.onTrimMemory(level); } catch (Throwable ignored) {}
                        if (level == android.content.ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL
                                || level >= android.content.ComponentCallbacks2.TRIM_MEMORY_COMPLETE) {
                            try { app.onLowMemory(); } catch (Throwable ignored) {}
                        }
                    }
                    try {
                        SdActivityHost.dispatchTrimMemory(level);
                    } catch (Throwable ignored) {
                    }
                    try {
                        android.view.WindowManagerGlobal.getInstance().trimMemory(level);
                    } catch (Throwable ignored) {
                    }
                    if (level >= 60
                            || level == android.content.ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL) {
                        try {
                            dalvik.system.VMRuntime.getRuntime().requestConcurrentGC();
                        } catch (Throwable ignored) {
                        }
                    }
                    write("SDMEMORY=trimmed|pid=" + android.os.Process.myPid() + "|level=" + level);
                } catch (Throwable ignored) {
                }
            }
        };
        if (android.os.Looper.myLooper() == main) {
            task.run();
        } else {
            android.os.Handler h = mainHandler;
            if (h == null) {
                h = new android.os.Handler(main);
                mainHandler = h;
            }
            android.os.Message msg = android.os.Message.obtain(h, task);
            msg.setAsynchronous(true);
            msg.getTarget().sendMessage(msg);
        }
    }

    public static void onHostEvent(final String payload) {
        if (payload == null || payload.isEmpty()) return;
        if (payload.startsWith("cross_intent:")) {
            String token = payload.substring("cross_intent:".length());
            try {
                Class<?> cls = Class.forName("SdExternalIntents");
                Boolean buffered = (Boolean) cls.getMethod("tryBufferEarlyCrossAppIntent", String.class)
                        .invoke(null, token);
                if (Boolean.TRUE.equals(buffered)) {
                    write("SDCROSS_INTENT=buffered_cold|token=" + token);
                    return;
                }
            } catch (Throwable failure) {
                write("SDHOST_EVENT=error|payload=" + payload + "|error=" + failure);
            }
        }
        final android.os.Looper main = android.os.Looper.getMainLooper();
        if (main == null) return;
        Runnable task = new Runnable() {
            @Override public void run() {
                try {
                    if ("open_main".equals(payload)) {
                        Class<?> cls = Class.forName("SdActivityHost");
                        cls.getMethod("promoteHeadlessToUi").invoke(null);
                    } else if (payload.startsWith("notif_click:")) {
                        String key = payload.substring("notif_click:".length());
                        Class<?> cls = Class.forName("SdNotificationPolicy");
                        cls.getMethod("onHostNotificationClicked", String.class).invoke(null, key);
                    } else if (payload.startsWith("notif_dismissed:")) {
                        String key = payload.substring("notif_dismissed:".length());
                        Class<?> cls = Class.forName("SdNotificationPolicy");
                        cls.getMethod("onHostNotificationDismissed", String.class).invoke(null, key);
                    } else if (payload.startsWith("cross_intent:")) {
                        String token = payload.substring("cross_intent:".length());
                        Class<?> cls = Class.forName("SdExternalIntents");
                        cls.getMethod("onHostCrossAppIntent", String.class).invoke(null, token);
                    } else if (payload.startsWith("cross_result:")) {
                        String token = payload.substring("cross_result:".length());
                        Class<?> cls = Class.forName("SdExternalIntents");
                        cls.getMethod("onHostCrossAppResult", String.class).invoke(null, token);
                    } else if (payload.startsWith("pkg_changed:")) {
                        String rest = payload.substring("pkg_changed:".length());
                        int c1 = rest.indexOf(':');
                        int c2 = c1 >= 0 ? rest.indexOf(':', c1 + 1) : -1;
                        if (c1 > 0 && c2 > c1 + 1 && c2 + 1 < rest.length()) {
                            String action = rest.substring(0, c1);
                            boolean replacing = "1".equals(rest.substring(c1 + 1, c2));
                            String pkg = rest.substring(c2 + 1);
                            Class<?> cls = Class.forName("SdActivityManagerService");
                            cls.getMethod("onHostPackageChanged", String.class, String.class, boolean.class)
                                    .invoke(null, action, pkg, replacing);
                        }
                    } else if (payload.startsWith("media_cmd:")) {
                        String cmd = payload.substring("media_cmd:".length());
                        Class<?> cls = Class.forName("SdServices");
                        cls.getMethod("onHostMediaCommand", String.class).invoke(null, cmd);
                    } else if (payload.startsWith("host_power:") || payload.startsWith("host_resume:")) {
                        boolean isResume = payload.startsWith("host_resume:");
                        String rest = payload.substring(isResume ? "host_resume:".length() : "host_power:".length());
                        int c1 = rest.indexOf(':');
                        int c2 = c1 >= 0 ? rest.indexOf(':', c1 + 1) : -1;
                        if (c1 > 0 && c2 > c1 + 1 && c2 + 1 < rest.length()) {
                            long seq = Long.parseLong(rest.substring(0, c1));
                            boolean interactive = "1".equals(rest.substring(c1 + 1, c2));
                            boolean locked = "1".equals(rest.substring(c2 + 1));
                            Class<?> cls = Class.forName("SdServices");
                            cls.getMethod("onHostPowerState", long.class, boolean.class, boolean.class, boolean.class)
                                    .invoke(null, Long.valueOf(seq), Boolean.valueOf(interactive),
                                            Boolean.valueOf(locked), Boolean.valueOf(isResume));
                        }
                    }
                } catch (Throwable failure) {
                    write("SDHOST_EVENT=error|payload=" + payload + "|error=" + failure);
                }
            }
        };
        if (android.os.Looper.myLooper() == main) {
            task.run();
        } else {
            android.os.Handler h = mainHandler;
            if (h == null) {
                h = new android.os.Handler(main);
                mainHandler = h;
            }
            android.os.Message msg = android.os.Message.obtain(h, task);
            msg.setAsynchronous(true);
            msg.getTarget().sendMessage(msg);
        }
    }
}
