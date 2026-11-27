import android.app.AlarmManager;
import android.app.IAlarmCompleteListener;
import android.app.IAlarmListener;
import android.app.IAlarmManager;
import android.app.PendingIntent;
import android.content.Intent;
import android.os.Binder;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Process;
import android.os.RemoteException;
import android.os.SystemClock;
import android.os.WorkSource;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.Objects;

/** Process-local API 28 AlarmManager backed by a dedicated HandlerThread. */
public final class SdAlarmManager implements InvocationHandler {
    private static final SdAlarmManager INSTANCE = new SdAlarmManager();
    private final Binder binder = new Binder();
    private final IAlarmManager service;
    private final Object lock = new Object();
    private final ArrayList<ScheduledAlarm> alarms = new ArrayList<ScheduledAlarm>();
    private HandlerThread workerThread;
    private Handler workerHandler;

    private final class ScheduledAlarm implements Runnable {
        final int type;
        long triggerElapsed;
        final long interval;
        final PendingIntent operation;
        final IAlarmListener listener;
        final IBinder listenerBinder;
        final String listenerTag;
        final AlarmManager.AlarmClockInfo alarmClock;
        boolean canceled;

        ScheduledAlarm(int type, long triggerElapsed, long interval, PendingIntent operation,
                       IAlarmListener listener, String listenerTag, AlarmManager.AlarmClockInfo alarmClock) {
            this.type = type;
            this.triggerElapsed = triggerElapsed;
            this.interval = interval;
            this.operation = operation;
            this.listener = listener;
            this.listenerBinder = listener == null ? null : listener.asBinder();
            this.listenerTag = listenerTag;
            this.alarmClock = alarmClock;
        }

        boolean matches(PendingIntent op, IAlarmListener direct) {
            if (op != null && operation != null && operation.equals(op)) return true;
            if (direct != null && listenerBinder != null && listenerBinder == direct.asBinder()) return true;
            return false;
        }

        @Override public void run() {
            fire(this);
        }
    }

    private SdAlarmManager() {
        service = (IAlarmManager) Proxy.newProxyInstance(
                IAlarmManager.class.getClassLoader(),
                new Class<?>[]{IAlarmManager.class}, this);
        binder.attachInterface(service, "android.app.IAlarmManager");
    }

    public static IBinder binder() { return INSTANCE.binder; }

    private Handler ensureHandlerLocked() {
        if (workerHandler == null) {
            workerThread = new HandlerThread("SailDroid-alarm-manager");
            workerThread.setDaemon(true);
            workerThread.start();
            workerHandler = new Handler(workerThread.getLooper());
        }
        return workerHandler;
    }

    private static long toElapsed(int type, long triggerAtTime) {
        if (type == AlarmManager.RTC_WAKEUP || type == AlarmManager.RTC) {
            long nowWall = System.currentTimeMillis();
            long nowElapsed = SystemClock.elapsedRealtime();
            long delta = triggerAtTime - nowWall;
            if (delta <= 0) return nowElapsed;
            return Long.MAX_VALUE - nowElapsed < delta ? Long.MAX_VALUE : nowElapsed + delta;
        }
        if (type == AlarmManager.ELAPSED_REALTIME_WAKEUP || type == AlarmManager.ELAPSED_REALTIME) {
            return Math.max(0L, triggerAtTime);
        }
        throw new IllegalArgumentException("Invalid alarm type: " + type);
    }

    private void setAlarm(String callingPackage, int type, long triggerAtTime, long windowLength,
                          long interval, int flags, PendingIntent operation, IAlarmListener directReceiver,
                          String listenerTag, WorkSource workSource, AlarmManager.AlarmClockInfo alarmClock) {
        if (callingPackage != null && !SdApkPackage.NAME.equals(callingPackage)) {
            throw new SecurityException("Alarm caller package differs: " + callingPackage);
        }
        if ((operation == null) == (directReceiver == null)) {
            throw new IllegalArgumentException("Alarm requires exactly one of PendingIntent or IAlarmListener");
        }
        if (interval < 0) throw new IllegalArgumentException("Negative alarm repeat interval");
        long triggerElapsed = toElapsed(type, triggerAtTime);
        synchronized (lock) {
            removeMatchingLocked(operation, directReceiver);
            ScheduledAlarm alarm = new ScheduledAlarm(
                    type, triggerElapsed, operation != null ? interval : 0L,
                    operation, directReceiver, listenerTag, alarmClock);
            alarms.add(alarm);
            scheduleLocked(alarm);
        }
    }

    private void scheduleLocked(ScheduledAlarm alarm) {
        Handler handler = ensureHandlerLocked();
        long now = SystemClock.elapsedRealtime();
        long delay = alarm.triggerElapsed <= now ? 0L : alarm.triggerElapsed - now;
        handler.postDelayed(alarm, delay);
    }

    private void removeMatchingLocked(PendingIntent operation, IAlarmListener directReceiver) {
        Iterator<ScheduledAlarm> it = alarms.iterator();
        while (it.hasNext()) {
            ScheduledAlarm existing = it.next();
            if (existing.matches(operation, directReceiver)) {
                existing.canceled = true;
                if (workerHandler != null) workerHandler.removeCallbacks(existing);
                it.remove();
            }
        }
    }

    private void fire(ScheduledAlarm alarm) {
        synchronized (lock) {
            if (alarm.canceled || !alarms.contains(alarm)) return;
            long now = SystemClock.elapsedRealtime();
            if (alarm.triggerElapsed > now) {
                scheduleLocked(alarm);
                return;
            }
            if (alarm.interval > 0 && alarm.operation != null) {
                long next = alarm.triggerElapsed;
                do {
                    next = Long.MAX_VALUE - next < alarm.interval ? Long.MAX_VALUE : next + alarm.interval;
                } while (next <= now && next < Long.MAX_VALUE);
                alarm.triggerElapsed = next;
                scheduleLocked(alarm);
            } else {
                alarm.canceled = true;
                alarms.remove(alarm);
            }
        }
        try {
            if (alarm.operation != null) {
                Intent fill = new Intent().putExtra(Intent.EXTRA_ALARM_COUNT, 1);
                alarm.operation.getTarget().send(0, fill, null, null, null, null, null);
            } else if (alarm.listener != null) {
                alarm.listener.doAlarm(new IAlarmCompleteListener.Stub() {
                    @Override public void alarmComplete(IBinder who) {}
                });
            }
        } catch (RemoteException | RuntimeException failure) {
            synchronized (lock) {
                alarm.canceled = true;
                if (workerHandler != null) workerHandler.removeCallbacks(alarm);
                alarms.remove(alarm);
            }
            System.err.println("SDALARM=delivery_failed|tag=" + Objects.toString(alarm.listenerTag, "")
                    + "|type=" + failure.getClass().getName());
        }
    }

    private AlarmManager.AlarmClockInfo nextAlarmClock(int userId) {
        if (userId != Process.myUid() / 100000) {
            throw new SecurityException("Cross-user alarm clock query unavailable");
        }
        synchronized (lock) {
            AlarmManager.AlarmClockInfo earliest = null;
            for (ScheduledAlarm alarm : alarms) {
                if (alarm.canceled || alarm.alarmClock == null) continue;
                if (earliest == null || alarm.alarmClock.getTriggerTime() < earliest.getTriggerTime()) {
                    earliest = alarm.alarmClock;
                }
            }
            return earliest;
        }
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if ("asBinder".equals(name)) return binder;
        if ("toString".equals(name)) return "SailDroid process-local AlarmManager";
        if ("hashCode".equals(name)) return System.identityHashCode(proxy);
        if ("equals".equals(name)) return proxy == args[0];
        if ("set".equals(name)) {
            setAlarm((String) args[0], (Integer) args[1], (Long) args[2], (Long) args[3],
                    (Long) args[4], (Integer) args[5], (PendingIntent) args[6],
                    (IAlarmListener) args[7], (String) args[8], (WorkSource) args[9],
                    (AlarmManager.AlarmClockInfo) args[10]);
            return null;
        }
        if ("remove".equals(name)) {
            synchronized (lock) {
                removeMatchingLocked((PendingIntent) args[0], (IAlarmListener) args[1]);
            }
            return null;
        }
        if ("getNextAlarmClock".equals(name)) return nextAlarmClock((Integer) args[0]);
        if ("getNextWakeFromIdleTime".equals(name)) return Long.MAX_VALUE;
        if ("currentNetworkTimeMillis".equals(name)) return System.currentTimeMillis();
        if ("setTime".equals(name) || "setTimeZone".equals(name)) {
            throw new SecurityException("Host clock policy is read-only: missing SET_TIME");
        }
        throw SdRuntimeDiagnostics.unsupported("Alarm service", method);
    }
}
