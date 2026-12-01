import java.io.File;
import java.io.FileDescriptor;
import java.io.FileOutputStream;
import java.io.PrintStream;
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
}
