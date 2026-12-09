import android.app.IServiceConnection;
import android.app.job.IJobCallback;
import android.app.job.IJobScheduler;
import android.app.job.IJobService;
import android.app.job.JobInfo;
import android.app.job.JobParameters;
import android.app.job.JobScheduler;
import android.app.job.JobWorkItem;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.os.Binder;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Parcel;
import android.os.Process;
import android.os.RemoteException;
import android.os.StatFs;
import android.os.SystemClock;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;

/** Process-local API 28 JobScheduler that validates, constrains, and binds real JobServices. */
public final class SdJobScheduler implements InvocationHandler {
    private static final SdJobScheduler INSTANCE = new SdJobScheduler();
    private static final long EXECUTION_TIMEOUT_MS = 10L * 60L * 1000L;
    private static final long CONSTRAINT_RECHECK_MS = 2000L;
    private static final long STORAGE_LOW_FLOOR_BYTES = 64L * 1024L * 1024L;
    private final Binder binder = new Binder();
    private final IJobScheduler service;
    private final Object lock = new Object();
    private final LinkedHashMap<Integer, TrackedJob> jobs = new LinkedHashMap<Integer, TrackedJob>();
    private static final int PERSIST_MAGIC = 0x53444A31; // "SDJ1"
    private static final int MAX_PERSISTED_JOBS = 128;
    private HandlerThread workerThread;
    private Handler workerHandler;
    private int nextWorkId = 1;
    private boolean persistedLoaded = false;
    private final Runnable evaluateTask = new Runnable() {
        @Override public void run() { evaluateJobs(); }
    };

    private final class TrackedJob {
        JobInfo info;
        long earliestElapsed;
        long latestElapsed;
        int backoffAttempts;
        boolean running;
        boolean stopping;
        IServiceConnection connection;
        IJobService serviceBinder;
        JobParameters activeParams;
        Runnable timeoutTask;
        final ArrayDeque<JobWorkItem> pendingWork = new ArrayDeque<JobWorkItem>();
        final ArrayList<JobWorkItem> executingWork = new ArrayList<JobWorkItem>();

        TrackedJob(JobInfo info, long now) {
            applyTiming(info, now);
        }

        void applyTiming(JobInfo next, long now) {
            this.info = cloneJob(next);
            if (next.isPeriodic()) {
                long interval = Math.max(1L, next.getIntervalMillis());
                long flex = Math.max(1L, Math.min(interval, next.getFlexMillis()));
                long lead = Math.max(0L, interval - flex);
                this.earliestElapsed = now + lead;
                this.latestElapsed = now + interval;
            } else {
                long minLatency = Math.max(0L, next.getMinLatencyMillis());
                this.earliestElapsed = Long.MAX_VALUE - now < minLatency ? Long.MAX_VALUE : now + minLatency;
                if (next.hasLateConstraint()) {
                    long maxDelay = Math.max(0L, next.getMaxExecutionDelayMillis());
                    this.latestElapsed = Long.MAX_VALUE - now < maxDelay ? Long.MAX_VALUE : now + maxDelay;
                } else {
                    this.latestElapsed = Long.MAX_VALUE;
                }
            }
        }
    }

    private SdJobScheduler() {
        service = (IJobScheduler) Proxy.newProxyInstance(
                IJobScheduler.class.getClassLoader(),
                new Class<?>[]{IJobScheduler.class}, this);
        binder.attachInterface(service, "android.app.job.IJobScheduler");
    }

    public static IBinder binder() { return INSTANCE.binder; }

    private static java.io.File persistFile() {
        String data = SdApkPackage.DATA;
        if (data == null || data.isEmpty()) return null;
        java.io.File dir = new java.io.File(data);
        if (!dir.isDirectory()) return null;
        return new java.io.File(dir, "saildroid-persisted-jobs.bin");
    }

    private void ensurePersistedLoadedLocked() {
        if (persistedLoaded) return;
        persistedLoaded = true;
        java.io.File file = persistFile();
        if (file == null) return;
        try {
            java.nio.file.Path p = file.toPath();
            if (!java.nio.file.Files.exists(p, java.nio.file.LinkOption.NOFOLLOW_LINKS)
                    || !java.nio.file.Files.isRegularFile(p, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                return;
            }
            byte[] raw = java.nio.file.Files.readAllBytes(p);
            if (raw.length < 8 || raw.length > 4 * 1024 * 1024) return;
            java.io.DataInputStream in = new java.io.DataInputStream(new java.io.ByteArrayInputStream(raw));
            if (in.readInt() != PERSIST_MAGIC) return;
            int count = in.readInt();
            if (count <= 0 || count > MAX_PERSISTED_JOBS) return;
            long now = SystemClock.elapsedRealtime();
            int restored = 0;
            for (int i = 0; i < count; i++) {
                long remEarliest = in.readLong();
                long remLatest = in.readLong();
                int len = in.readInt();
                if (len <= 0 || len > 512 * 1024) break;
                byte[] blob = new byte[len];
                in.readFully(blob);
                Parcel parcel = Parcel.obtain();
                JobInfo info = null;
                try {
                    parcel.unmarshall(blob, 0, blob.length);
                    parcel.setDataPosition(0);
                    info = JobInfo.CREATOR.createFromParcel(parcel);
                } finally {
                    parcel.recycle();
                }
                if (info == null) continue;
                try {
                    validateJob(info);
                } catch (RuntimeException invalid) {
                    continue;
                }
                if (jobs.containsKey(info.getId())) continue;
                TrackedJob tj = new TrackedJob(info, now);
                tj.earliestElapsed = remEarliest <= 0 ? now
                        : (Long.MAX_VALUE - now < remEarliest ? Long.MAX_VALUE : now + remEarliest);
                tj.latestElapsed = remLatest < 0 ? Long.MAX_VALUE
                        : (Long.MAX_VALUE - now < remLatest ? Long.MAX_VALUE : now + remLatest);
                jobs.put(info.getId(), tj);
                restored++;
            }
            if (restored > 0) {
                kickEvaluatorLocked(500L);
                System.err.println("SDJOB=persisted_restored|count=" + restored);
            }
        } catch (Throwable ignored) {
        }
    }

    private void savePersistedJobsLocked() {
        java.io.File file = persistFile();
        if (file == null) return;
        try {
            ArrayList<TrackedJob> persisted = new ArrayList<TrackedJob>();
            for (TrackedJob tj : jobs.values()) {
                if (tj.info != null && tj.info.isPersisted() && persisted.size() < MAX_PERSISTED_JOBS) {
                    persisted.add(tj);
                }
            }
            java.nio.file.Path target = file.toPath();
            if (java.nio.file.Files.isSymbolicLink(target)) return;
            if (persisted.isEmpty()) {
                java.nio.file.Files.deleteIfExists(target);
                return;
            }
            long now = SystemClock.elapsedRealtime();
            java.io.ByteArrayOutputStream baos = new java.io.ByteArrayOutputStream(2048);
            java.io.DataOutputStream out = new java.io.DataOutputStream(baos);
            out.writeInt(PERSIST_MAGIC);
            out.writeInt(persisted.size());
            for (TrackedJob tj : persisted) {
                long remEarliest = tj.earliestElapsed == Long.MAX_VALUE ? Long.MAX_VALUE
                        : Math.max(0L, tj.earliestElapsed - now);
                long remLatest = tj.latestElapsed == Long.MAX_VALUE ? -1L
                        : Math.max(0L, tj.latestElapsed - now);
                Parcel parcel = Parcel.obtain();
                byte[] blob;
                try {
                    tj.info.writeToParcel(parcel, 0);
                    blob = parcel.marshall();
                } finally {
                    parcel.recycle();
                }
                out.writeLong(remEarliest);
                out.writeLong(remLatest);
                out.writeInt(blob.length);
                out.write(blob);
            }
            out.flush();
            java.io.File tmp = java.io.File.createTempFile(".saildroid-jobs-", ".tmp", file.getParentFile());
            boolean renamed = false;
            try {
                try (java.io.FileOutputStream fos = new java.io.FileOutputStream(tmp)) {
                    fos.write(baos.toByteArray());
                    fos.getFD().sync();
                }
                renamed = tmp.renameTo(file);
            } finally {
                if (!renamed && tmp.exists()) tmp.delete();
            }
        } catch (Throwable ignored) {
        }
    }

    private static JobInfo cloneJob(JobInfo job) {
        Parcel p = Parcel.obtain();
        try {
            job.writeToParcel(p, 0);
            p.setDataPosition(0);
            return JobInfo.CREATOR.createFromParcel(p);
        } finally {
            p.recycle();
        }
    }

    private static JobWorkItem cloneWork(JobWorkItem item) {
        Parcel p = Parcel.obtain();
        try {
            item.writeToParcel(p, 0);
            p.setDataPosition(0);
            return JobWorkItem.CREATOR.createFromParcel(p);
        } finally {
            p.recycle();
        }
    }

    private Handler ensureHandlerLocked() {
        if (workerHandler == null) {
            workerThread = new HandlerThread("SailDroid-job-scheduler");
            workerThread.setDaemon(true);
            workerThread.start();
            workerHandler = new Handler(workerThread.getLooper());
        }
        return workerHandler;
    }

    private static void validateJob(JobInfo job) {
        if (job == null || job.getService() == null) {
            throw new IllegalArgumentException("JobInfo and target service component are required");
        }
        ComponentName target = job.getService();
        if (!SdApkPackage.NAME.equals(target.getPackageName())) {
            throw new IllegalArgumentException("Scheduled service package differs: " + target);
        }
        ServiceInfo info = SdApkPackage.serviceInfo(target, 0);
        if (info == null) {
            throw new IllegalArgumentException("No such service " + target);
        }
        if (!"android.permission.BIND_JOB_SERVICE".equals(info.permission)) {
            throw new IllegalArgumentException("Scheduled service " + target
                    + " does not require android.permission.BIND_JOB_SERVICE");
        }
    }

    private int scheduleInternal(JobInfo job, JobWorkItem workItem) {
        validateJob(job);
        if (workItem != null && job.isPeriodic()) {
            throw new IllegalArgumentException("Cannot enqueue work for a periodic job");
        }
        long now = SystemClock.elapsedRealtime();
        synchronized (lock) {
            ensurePersistedLoadedLocked();
            TrackedJob existing = jobs.get(job.getId());
            if (workItem == null) {
                if (existing != null) stopAndUnbindLocked(existing, JobParameters.REASON_CANCELED);
                TrackedJob created = new TrackedJob(job, now);
                jobs.put(job.getId(), created);
            } else {
                JobWorkItem copy = cloneWork(workItem);
                copy.setWorkId(nextWorkId++);
                if (existing == null) {
                    existing = new TrackedJob(job, now);
                    jobs.put(job.getId(), existing);
                } else {
                    existing.info = cloneJob(job);
                }
                existing.pendingWork.addLast(copy);
            }
            savePersistedJobsLocked();
            kickEvaluatorLocked(0L);
        }
        return JobScheduler.RESULT_SUCCESS;
    }

    private void kickEvaluatorLocked(long delayMs) {
        if (jobs.isEmpty()) return;
        Handler h = ensureHandlerLocked();
        h.removeCallbacks(evaluateTask);
        h.postDelayed(evaluateTask, Math.max(0L, delayMs));
    }

    private static boolean storageNotLow() {
        try {
            StatFs stat = new StatFs(SdApkPackage.DATA);
            return stat.getAvailableBytes() >= STORAGE_LOW_FLOOR_BYTES;
        } catch (RuntimeException unavailable) {
            return true;
        }
    }

    private static Network matchNetwork(JobInfo info, boolean[] satisfiedOut) {
        int netType = info.getNetworkType();
        NetworkRequest req = info.getRequiredNetwork();
        if (netType == JobInfo.NETWORK_TYPE_NONE && req == null) {
            satisfiedOut[0] = true;
            return null;
        }
        Network active = SdConnectivity.activeNetwork();
        NetworkCapabilities caps = SdConnectivity.activeCapabilities();
        if (active == null || caps == null || !caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) {
            satisfiedOut[0] = false;
            return null;
        }
        if (netType == JobInfo.NETWORK_TYPE_UNMETERED
                && !caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED)) {
            satisfiedOut[0] = false;
            return null;
        }
        if (netType == JobInfo.NETWORK_TYPE_CELLULAR
                && !caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) {
            satisfiedOut[0] = false;
            return null;
        }
        if (netType == JobInfo.NETWORK_TYPE_METERED
                && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED)) {
            satisfiedOut[0] = false;
            return null;
        }
        if (req != null && req.networkCapabilities != null) {
            NetworkCapabilities wanted = new NetworkCapabilities(req.networkCapabilities);
            wanted.setUids(null);
            if (!wanted.satisfiedByNetworkCapabilities(caps)) {
                satisfiedOut[0] = false;
                return null;
            }
        }
        satisfiedOut[0] = true;
        return active;
    }

    private void evaluateJobs() {
        ArrayList<Runnable> launches = new ArrayList<Runnable>();
        synchronized (lock) {
            if (jobs.isEmpty()) return;
            long now = SystemClock.elapsedRealtime();
            long nextWake = Long.MAX_VALUE;
            for (final TrackedJob job : jobs.values()) {
                if (job.running) continue;
                boolean deadlineExpired = now >= job.latestElapsed;
                if (!deadlineExpired && now < job.earliestElapsed) {
                    nextWake = Math.min(nextWake, job.earliestElapsed - now);
                    continue;
                }
                boolean[] netOk = new boolean[]{true};
                final Network matchedNet = matchNetwork(job.info, netOk);
                boolean constraintsMet = deadlineExpired;
                if (!constraintsMet) {
                    constraintsMet = netOk[0]
                            && (!job.info.isRequireCharging() || SdBattery.charging())
                            && (!job.info.isRequireBatteryNotLow() || SdBattery.batteryNotLow())
                            && (!job.info.isRequireStorageNotLow() || storageNotLow())
                            && (!job.info.isRequireDeviceIdle() || !SdActivityHost.isHostVisible());
                }
                if (!constraintsMet) {
                    long untilDeadline = job.latestElapsed == Long.MAX_VALUE
                            ? CONSTRAINT_RECHECK_MS : Math.min(CONSTRAINT_RECHECK_MS, Math.max(1L, job.latestElapsed - now));
                    nextWake = Math.min(nextWake, untilDeadline);
                    continue;
                }
                final boolean expired = deadlineExpired;
                job.running = true;
                job.stopping = false;
                launches.add(new Runnable() {
                    @Override public void run() { startJobExecution(job, expired, matchedNet); }
                });
            }
            if (nextWake < Long.MAX_VALUE) {
                kickEvaluatorLocked(nextWake);
            }
        }
        for (Runnable r : launches) r.run();
    }

    private void startJobExecution(final TrackedJob job, final boolean deadlineExpired, final Network network) {
        final Intent bindIntent = new Intent("android.app.job.JobService").setComponent(job.info.getService());
        final int user = Process.myUid() / 100000;
        final IJobCallback.Stub callback = new IJobCallback.Stub() {
            @Override public void acknowledgeStartMessage(int jobId, boolean ongoing) {
                if (!ongoing) {
                    boolean hasQueuedWork;
                    synchronized (lock) {
                        hasQueuedWork = !job.pendingWork.isEmpty() || !job.executingWork.isEmpty();
                    }
                    if (!hasQueuedWork) finishJobInternal(job, false);
                }
            }
            @Override public void acknowledgeStopMessage(int jobId, boolean reschedule) {
                finishJobInternal(job, reschedule);
            }
            @Override public JobWorkItem dequeueWork(int jobId) {
                synchronized (lock) {
                    if (jobs.get(jobId) != job || job.stopping) return null;
                    JobWorkItem next = job.pendingWork.pollFirst();
                    if (next != null) {
                        next.bumpDeliveryCount();
                        job.executingWork.add(next);
                        return next;
                    }
                }
                finishJobInternal(job, false);
                return null;
            }
            @Override public boolean completeWork(int jobId, int workId) {
                synchronized (lock) {
                    Iterator<JobWorkItem> it = job.executingWork.iterator();
                    while (it.hasNext()) {
                        if (it.next().getWorkId() == workId) {
                            it.remove();
                            return true;
                        }
                    }
                    return false;
                }
            }
            @Override public void jobFinished(int jobId, boolean reschedule) {
                finishJobInternal(job, reschedule);
            }
        };
        final IServiceConnection connection = new IServiceConnection.Stub() {
            @Override public void connected(ComponentName name, IBinder serviceBinder, boolean dead) {
                if (dead || serviceBinder == null) {
                    finishJobInternal(job, false);
                    return;
                }
                IJobService target = IJobService.Stub.asInterface(serviceBinder);
                JobParameters params = new JobParameters(
                        callback.asBinder(), job.info.getId(), job.info.getExtras(),
                        job.info.getTransientExtras(), job.info.getClipData(),
                        job.info.getClipGrantFlags(), deadlineExpired, null, null, network);
                synchronized (lock) {
                    if (jobs.get(job.info.getId()) != job || !job.running) {
                        unbindQuietly(this);
                        return;
                    }
                    job.serviceBinder = target;
                    job.activeParams = params;
                    Handler h = ensureHandlerLocked();
                    job.timeoutTask = new Runnable() {
                        @Override public void run() { timeoutJob(job); }
                    };
                    h.postDelayed(job.timeoutTask, EXECUTION_TIMEOUT_MS);
                }
                try {
                    target.startJob(params);
                } catch (RemoteException | RuntimeException failure) {
                    System.err.println("SDJOB=start_failed|job=" + job.info.getId()
                            + "|type=" + failure.getClass().getName());
                    finishJobInternal(job, false);
                }
            }
        };
        synchronized (lock) {
            if (jobs.get(job.info.getId()) != job) return;
            job.connection = connection;
        }
        int bound;
        try {
            if (SdKernelServices.enabled() && SdRemoteServices.isRemote(bindIntent, null)) {
                bound = SdRemoteServices.bind(bindIntent, null, connection, Context.BIND_AUTO_CREATE, SdApkPackage.NAME, user);
            } else {
                bound = SdServiceHost.bind(bindIntent, null, connection, Context.BIND_AUTO_CREATE, SdApkPackage.NAME, user);
            }
        } catch (RuntimeException failure) {
            bound = 0;
        }
        if (bound == 0) {
            finishJobInternal(job, false);
        }
    }

    private void timeoutJob(TrackedJob job) {
        IJobService target;
        JobParameters params;
        synchronized (lock) {
            if (jobs.get(job.info.getId()) != job || !job.running) return;
            job.stopping = true;
            target = job.serviceBinder;
            params = job.activeParams;
        }
        if (target != null && params != null) {
            params.setStopReason(JobParameters.REASON_TIMEOUT, "SailDroid 10m job timeout");
            try { target.stopJob(params); } catch (RemoteException ignored) {}
        }
        finishJobInternal(job, false);
    }

    private static void unbindQuietly(IServiceConnection conn) {
        if (conn == null) return;
        try { SdServiceHost.unbind(conn); } catch (RuntimeException ignored) {}
        if (SdKernelServices.enabled()) {
            try { SdRemoteServices.unbind(conn); } catch (RuntimeException ignored) {}
        }
    }

    private void stopAndUnbindLocked(TrackedJob job, int reason) {
        if (workerHandler != null && job.timeoutTask != null) {
            workerHandler.removeCallbacks(job.timeoutTask);
            job.timeoutTask = null;
        }
        IJobService target = job.serviceBinder;
        JobParameters params = job.activeParams;
        IServiceConnection conn = job.connection;
        job.running = false;
        job.stopping = true;
        job.serviceBinder = null;
        job.activeParams = null;
        job.connection = null;
        if (target != null && params != null) {
            params.setStopReason(reason, "Job canceled");
            try { target.stopJob(params); } catch (RemoteException ignored) {}
        }
        unbindQuietly(conn);
    }

    private void finishJobInternal(TrackedJob job, boolean reschedule) {
        IServiceConnection conn;
        synchronized (lock) {
            if (workerHandler != null && job.timeoutTask != null) {
                workerHandler.removeCallbacks(job.timeoutTask);
                job.timeoutTask = null;
            }
            conn = job.connection;
            job.running = false;
            job.stopping = false;
            job.serviceBinder = null;
            job.activeParams = null;
            job.connection = null;
            if (jobs.get(job.info.getId()) == job) {
                long now = SystemClock.elapsedRealtime();
                if (reschedule && !job.info.isPeriodic()) {
                    job.pendingWork.addAll(job.executingWork);
                    job.executingWork.clear();
                    job.backoffAttempts++;
                    long base = Math.max(JobInfo.MIN_BACKOFF_MILLIS, job.info.getInitialBackoffMillis());
                    long delay = job.info.getBackoffPolicy() == JobInfo.BACKOFF_POLICY_LINEAR
                            ? Math.min(JobInfo.MAX_BACKOFF_DELAY_MILLIS, base * job.backoffAttempts)
                            : Math.min(JobInfo.MAX_BACKOFF_DELAY_MILLIS, base << Math.min(20, job.backoffAttempts - 1));
                    job.earliestElapsed = now + delay;
                    job.latestElapsed = Long.MAX_VALUE;
                    kickEvaluatorLocked(delay);
                } else if (job.info.isPeriodic()) {
                    job.executingWork.clear();
                    job.backoffAttempts = 0;
                    long interval = Math.max(1L, job.info.getIntervalMillis());
                    job.earliestElapsed = now + interval;
                    job.latestElapsed = now + interval + Math.max(1L, job.info.getFlexMillis());
                    kickEvaluatorLocked(interval);
                } else if (!job.pendingWork.isEmpty()) {
                    job.executingWork.clear();
                    job.earliestElapsed = now;
                    kickEvaluatorLocked(0L);
                } else {
                    job.executingWork.clear();
                    jobs.remove(job.info.getId());
                }
                savePersistedJobsLocked();
            }
        }
        unbindQuietly(conn);
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if ("asBinder".equals(name)) return binder;
        if ("toString".equals(name)) return "SailDroid process-local JobScheduler";
        if ("hashCode".equals(name)) return System.identityHashCode(proxy);
        if ("equals".equals(name)) return proxy == args[0];
        if ("schedule".equals(name)) return scheduleInternal((JobInfo) args[0], null);
        if ("scheduleAsPackage".equals(name)) {
            if (!SdApkPackage.NAME.equals(args[1]) || (Integer) args[2] != Process.myUid() / 100000) {
                throw new SecurityException("Cross-package or cross-user job schedule unavailable");
            }
            return scheduleInternal((JobInfo) args[0], null);
        }
        if ("enqueue".equals(name)) {
            if (args[1] == null) throw new IllegalArgumentException("JobWorkItem is required");
            return scheduleInternal((JobInfo) args[0], (JobWorkItem) args[1]);
        }
        if ("cancel".equals(name)) {
            synchronized (lock) {
                ensurePersistedLoadedLocked();
                TrackedJob removed = jobs.remove((Integer) args[0]);
                if (removed != null) {
                    stopAndUnbindLocked(removed, JobParameters.REASON_CANCELED);
                    savePersistedJobsLocked();
                }
            }
            return null;
        }
        if ("cancelAll".equals(name)) {
            synchronized (lock) {
                ensurePersistedLoadedLocked();
                ArrayList<TrackedJob> all = new ArrayList<TrackedJob>(jobs.values());
                jobs.clear();
                for (TrackedJob job : all) stopAndUnbindLocked(job, JobParameters.REASON_CANCELED);
                savePersistedJobsLocked();
            }
            return null;
        }
        if ("getAllPendingJobs".equals(name)) {
            synchronized (lock) {
                ensurePersistedLoadedLocked();
                ArrayList<JobInfo> list = new ArrayList<JobInfo>(jobs.size());
                for (TrackedJob job : jobs.values()) list.add(cloneJob(job.info));
                return list;
            }
        }
        if ("getPendingJob".equals(name)) {
            synchronized (lock) {
                ensurePersistedLoadedLocked();
                TrackedJob job = jobs.get((Integer) args[0]);
                return job == null ? null : cloneJob(job.info);
            }
        }
        throw SdRuntimeDiagnostics.unsupported("Job scheduler", method);
    }
}
