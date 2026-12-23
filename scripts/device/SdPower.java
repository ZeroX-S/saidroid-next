import android.os.*;
import java.lang.reflect.*;
import java.util.IdentityHashMap;
import java.util.Map;

/** Sailfish power queries and MCE-owned CPU/display wake locks. */
public final class SdPower implements InvocationHandler {
    private static final SdPower instance=new SdPower();
    private static final long SCREEN_PAUSE_MAX_RENEWAL_MS = 25_000L;
    private final Binder binder=new Binder();private final IPowerManager service;
    private final Map<IBinder, Boolean> wakeLocks = new IdentityHashMap<IBinder, Boolean>();
    private final Object windowLock = new Object();
    private boolean windowDesired;
    private long windowDesiredSeq;
    private long windowProcessedSeq;
    private Thread windowWorker;
    private boolean windowApplied;
    private SdAppPermissions permissions;
    private long serial;
    private int cpuCount;
    private int screenCount;
    private String cpuSession;
    private String screenSession;
    private long cpuNextRenewNs = Long.MAX_VALUE;
    private long screenNextRenewNs = Long.MAX_VALUE;
    private long cpuRetryMillis = 5000;
    private long screenRetryMillis = 5000;
    private Thread renewalThread;
    private SdPower(){service=(IPowerManager)Proxy.newProxyInstance(IPowerManager.class.getClassLoader(),new Class<?>[]{IPowerManager.class},this);binder.attachInterface(service,"android.os.IPowerManager");}
    public static IBinder binder(){return instance.binder;}
    public static boolean interactive(){String state=SdHostState.string("get_display_status");if(state.equals("on")||state.equals("dim")||state.equals("power up"))return true;if(state.equals("off")||state.equals("lpm_on")||state.equals("lpm_off")||state.equals("power down"))return false;throw new IllegalStateException("Unknown MCE display state: "+state);}
    public static boolean powerSave(){return SdHostState.bool("get_psm_state");}
    public static void setWindowKeepScreenOn(boolean active) {
        instance.requestWindowKeepScreenOn(active);
    }
    static void awaitWindowKeepScreenOnForTest() throws InterruptedException {
        synchronized (instance.windowLock) {
            while (instance.windowProcessedSeq < instance.windowDesiredSeq) {
                instance.windowLock.wait();
            }
        }
    }
    private static long cpuIntervalMs(int period) {
        return Math.max(500L, period * 500L);
    }
    private static long screenIntervalMs(int period) {
        // MCE req_display_blanking_pause expires after 60s independently of CPU keepalive period.
        return Math.min(SCREEN_PAUSE_MAX_RENEWAL_MS, Math.max(500L, period * 500L));
    }
    private void requireWakeLockPermission() throws Exception {
        if (permissions == null) permissions = new SdAppPermissions(SdApkPackage.APK, SdApkPackage.NAME);
        if (!permissions.holds("android.permission.WAKE_LOCK")) throw new SecurityException("Wake lock permission required");
    }
    private void requireAttribution(WorkSource source) {
        if (source != null && !source.isEmpty()) {
            if (!permissions.holds("android.permission.UPDATE_DEVICE_STATS")) throw new SecurityException("Wake lock attribution permission required");
            throw new UnsupportedOperationException("Host wake lock attribution unavailable");
        }
    }
    private static boolean supportedLevel(int level) {
        return level == PowerManager.PARTIAL_WAKE_LOCK
                || level == PowerManager.SCREEN_DIM_WAKE_LOCK
                || level == PowerManager.SCREEN_BRIGHT_WAKE_LOCK
                || level == PowerManager.FULL_WAKE_LOCK;
    }
    private static void notifyWakeLockFlag(boolean active) {
        try { org.saildroid.host.HostApi.setProcessFlag("wake-lock", active); }
        catch (LinkageError | RuntimeException ignored) {}
    }
    private void ensureRenewalThreadLocked() {
        if (renewalThread != null) return;
        renewalThread = new Thread(new Runnable() {
            public void run() {
                for (;;) synchronized (SdPower.this) {
                    try {
                        while (cpuSession == null && screenSession == null) SdPower.this.wait();
                        long now = System.nanoTime();
                        long remainingNs = Long.MAX_VALUE;
                        if (cpuSession != null) remainingNs = Math.min(remainingNs, cpuNextRenewNs - now);
                        if (screenSession != null) remainingNs = Math.min(remainingNs, screenNextRenewNs - now);
                        if (remainingNs > 0L) {
                            SdPower.this.wait((remainingNs + 999_999L) / 1_000_000L);
                            continue;
                        }
                        if (cpuSession != null && now - cpuNextRenewNs >= 0L) {
                            try {
                                int period = org.saildroid.host.HostApi.acquireWakeLock(cpuSession, false, true);
                                long interval = cpuIntervalMs(period);
                                cpuRetryMillis = interval;
                                cpuNextRenewNs = System.nanoTime() + interval * 1_000_000L;
                            } catch (RuntimeException failure) {
                                cpuNextRenewNs = System.nanoTime() + Math.max(500L, cpuRetryMillis) * 1_000_000L;
                                System.err.println("SDPOWER=wake_lock_renew_failed|type=" + failure.getClass().getName());
                            }
                        }
                        if (screenSession != null && now - screenNextRenewNs >= 0L) {
                            try {
                                int period = org.saildroid.host.HostApi.acquireWakeLock(screenSession, true, true);
                                long interval = screenIntervalMs(period);
                                screenRetryMillis = interval;
                                screenNextRenewNs = System.nanoTime() + interval * 1_000_000L;
                            } catch (RuntimeException failure) {
                                screenNextRenewNs = System.nanoTime() + Math.max(500L, screenRetryMillis) * 1_000_000L;
                                System.err.println("SDPOWER=wake_lock_renew_failed|type=" + failure.getClass().getName());
                            }
                        }
                    } catch (InterruptedException interrupted) {}
                }
            }
        }, "SailDroid-wake-locks");
        renewalThread.setDaemon(true);
        renewalThread.start();
    }
    private boolean acquireScreenLocked() {
        boolean nativeStarted = false;
        if (screenCount == 0) {
            String session = "saildroid-" + android.os.Process.myPid() + "-screen-" + (++serial);
            int period = org.saildroid.host.HostApi.acquireWakeLock(session, true, false);
            long interval = screenIntervalMs(period);
            screenSession = session;
            screenRetryMillis = interval;
            screenNextRenewNs = System.nanoTime() + interval * 1_000_000L;
            nativeStarted = true;
        }
        screenCount++;
        if (nativeStarted) {
            ensureRenewalThreadLocked();
            notifyAll();
        }
        return nativeStarted;
    }
    private boolean releaseScreenLocked() {
        boolean nativeStopped = false;
        if (screenCount == 1) {
            org.saildroid.host.HostApi.releaseWakeLock(screenSession, true);
            screenSession = null;
            screenRetryMillis = 5000;
            screenNextRenewNs = Long.MAX_VALUE;
            nativeStopped = true;
        }
        screenCount--;
        if (nativeStopped) notifyAll();
        return nativeStopped;
    }
    private void requestWindowKeepScreenOn(boolean active) {
        synchronized (windowLock) {
            if (windowDesiredSeq == 0 && !active) return;
            if (windowDesiredSeq > 0 && windowDesired == active) return;
            windowDesired = active;
            windowDesiredSeq++;
            if (windowWorker == null) {
                windowWorker = new Thread(new Runnable() {
                    public void run() { runWindowKeepScreenOnLoop(); }
                }, "SailDroid-screen-keepalive");
                windowWorker.setDaemon(true);
                windowWorker.start();
            }
            windowLock.notifyAll();
        }
    }
    private void runWindowKeepScreenOnLoop() {
        for (;;) {
            final boolean target;
            final long seq;
            synchronized (windowLock) {
                while (windowProcessedSeq == windowDesiredSeq) {
                    try { windowLock.wait(); } catch (InterruptedException ignored) {}
                }
                target = windowDesired;
                seq = windowDesiredSeq;
            }
            applyWindowKeepScreenOn(target);
            synchronized (windowLock) {
                windowProcessedSeq = seq;
                windowLock.notifyAll();
            }
        }
    }
    private synchronized void applyWindowKeepScreenOn(boolean target) {
        if (target == windowApplied) return;
        try {
            if (target) {
                acquireScreenLocked();
                windowApplied = true;
            } else {
                releaseScreenLocked();
                windowApplied = false;
            }
            System.err.println("SDPOWER=window_keep_screen_on|active=" + target
                    + "|screen_owners=" + screenCount + "|backend=mce");
        } catch (LinkageError | RuntimeException failure) {
            System.err.println("SDPOWER=window_keep_screen_on_failed|active=" + target
                    + "|type=" + failure.getClass().getName());
        }
    }
    private void acquire(IBinder token, int flags, String tag, String owner, WorkSource source) throws Exception {
        requireWakeLockPermission();
        if (token == null || tag == null) throw new IllegalArgumentException("Wake lock token and tag required");
        if (!SdApkPackage.NAME.equals(owner)) throw new SecurityException("Wake lock package differs");
        requireAttribution(source);
        int level = flags & PowerManager.WAKE_LOCK_LEVEL_MASK;
        if (!supportedLevel(level) || (flags & PowerManager.ACQUIRE_CAUSES_WAKEUP) != 0) {
            throw new UnsupportedOperationException("Host wake lock level or display transition unavailable");
        }
        boolean screen = level != PowerManager.PARTIAL_WAKE_LOCK;
        Boolean previous = wakeLocks.get(token);
        if (previous != null) {
            if (previous.booleanValue() != screen) throw new IllegalArgumentException("Held wake lock level differs");
            return;
        }
        boolean nativeStarted = false;
        if (screen) {
            nativeStarted = acquireScreenLocked();
        } else {
            if (cpuCount == 0) {
                String session = "saildroid-" + android.os.Process.myPid() + "-cpu-" + (++serial);
                int period = org.saildroid.host.HostApi.acquireWakeLock(session, false, false);
                long interval = cpuIntervalMs(period);
                cpuSession = session;
                cpuRetryMillis = interval;
                cpuNextRenewNs = System.nanoTime() + interval * 1_000_000L;
                nativeStarted = true;
            }
            cpuCount++;
            if (nativeStarted) {
                ensureRenewalThreadLocked();
                notifyAll();
            }
        }
        boolean wasEmpty = wakeLocks.isEmpty();
        wakeLocks.put(token, screen ? Boolean.TRUE : Boolean.FALSE);
        if (wasEmpty) notifyWakeLockFlag(true);
        if (nativeStarted) {
            System.err.println("SDPOWER=wake_lock_acquired|level=" + level + "|screen=" + screen + "|owners=" + wakeLocks.size() + "|backend=mce");
        }
    }
    private void release(IBinder token) throws Exception {
        requireWakeLockPermission();
        if (token == null) throw new IllegalArgumentException("Wake lock token required");
        Boolean screenObj = wakeLocks.get(token);
        if (screenObj == null) return;
        boolean screen = screenObj.booleanValue();
        boolean nativeStopped = false;
        if (screen) {
            nativeStopped = releaseScreenLocked();
        } else {
            if (cpuCount == 1) {
                org.saildroid.host.HostApi.releaseWakeLock(cpuSession, false);
                cpuSession = null;
                cpuRetryMillis = 5000;
                cpuNextRenewNs = Long.MAX_VALUE;
                nativeStopped = true;
            }
            cpuCount--;
            if (nativeStopped) notifyAll();
        }
        wakeLocks.remove(token);
        if (wakeLocks.isEmpty()) {
            notifyWakeLockFlag(false);
        }
        if (nativeStopped) {
            System.err.println("SDPOWER=wake_lock_released|owners=" + wakeLocks.size() + "|backend=mce");
        }
    }
    @Override public synchronized Object invoke(Object proxy,Method method,Object[] args)throws Throwable{
        String name=method.getName();if(name.equals("asBinder"))return binder;if(name.equals("toString"))return "Sailfish display and power state";if(name.equals("hashCode"))return System.identityHashCode(proxy);if(name.equals("equals"))return proxy==args[0];
        if(name.equals("isInteractive"))return interactive();
        if(name.equals("isPowerSaveMode"))return powerSave();
        if(name.equals("getPowerSaveState"))return new PowerSaveState.Builder().setGlobalBatterySaverEnabled(powerSave()).setBatterySaverEnabled(false).build();
        if(name.equals("isWakeLockLevelSupported"))return supportedLevel((Integer) args[0]);
        if(name.equals("acquireWakeLock")){acquire((IBinder)args[0],(Integer)args[1],(String)args[2],(String)args[3],(WorkSource)args[4]);return null;}
        if(name.equals("acquireWakeLockWithUid")){
            int uid=(Integer)args[4];if(uid!=-1&&uid!=android.os.Process.myUid())throw new SecurityException("Wake lock UID differs");
            acquire((IBinder)args[0],(Integer)args[1],(String)args[2],(String)args[3],null);return null;
        }
        if(name.equals("releaseWakeLock")){release((IBinder)args[0]);return null;}
        if(name.equals("updateWakeLockWorkSource")){
            requireWakeLockPermission();requireAttribution((WorkSource)args[1]);
            if(!wakeLocks.containsKey((IBinder)args[0]))throw new IllegalArgumentException("Unknown wake lock token");return null;
        }
        if(name.equals("isDeviceIdleMode")||name.equals("isLightDeviceIdleMode"))return false; // This runtime owns no Android Doze policy engine.
        throw SdRuntimeDiagnostics.unsupported("Host power service",method);
    }
}
