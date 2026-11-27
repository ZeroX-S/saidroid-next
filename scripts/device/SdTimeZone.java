import android.os.SystemProperties;
import java.util.TimeZone;
import org.apache.harmony.luni.internal.util.TimezoneGetter;

/** Supplies Android's default timezone from Sailfish's selected IANA zone. */
public final class SdTimeZone extends TimezoneGetter implements Runnable {
    private static volatile String current;
    private static final SdTimeZone instance = new SdTimeZone();

    private static native String refreshNative();
    private static native boolean subscribeHostSignalNative();
    private static native int waitHostChangeNative(int timeoutMs);

    public static synchronized void install() {
        if (current != null) return;
        String identifier = refreshNative();
        if (identifier == null) {
            identifier = SystemProperties.get("persist.sys.timezone", "UTC");
            System.err.println("SDTIMEZONE=unavailable|source=host-localtime|fallback=" + identifier);
        }
        current = identifier;
        if (TimezoneGetter.getInstance() == null) TimezoneGetter.setInstance(instance);
        System.setProperty("user.timezone", identifier);
        TimeZone.setDefault(null);
        boolean subscribed = false;
        String hostInstance = System.getenv("SAILDROID_HOST_INSTANCE");
        if (hostInstance != null && !hostInstance.isEmpty()) {
            try {
                subscribed = subscribeHostSignalNative();
            } catch (UnsatisfiedLinkError ignored) {
                subscribed = false;
            }
            if (subscribed) {
                syncFromNative();
            }
        }
        if (!subscribed) {
            try {
                waitHostChangeNative(0);
            } catch (UnsatisfiedLinkError ignored) {
            }
            Thread watcher = new Thread(instance, "Saildroid timezone");
            watcher.setDaemon(true);
            watcher.start();
        }
        TimeZone zone = TimeZone.getDefault();
        System.err.println("SDTIMEZONE=ready|id=" + current + "|java_id=" + zone.getID()
                + "|offset_ms=" + zone.getOffset(System.currentTimeMillis())
                + "|source=" + (subscribed ? "host-dbus" : "host-localtime"));
    }

    public static void onHostTimeZoneChanged(String identifier) {
        if (identifier == null || identifier.isEmpty() || identifier.equals(current)) {
            return;
        }
        synchronized (SdTimeZone.class) {
            if (identifier.equals(current)) return;
            current = identifier;
            System.setProperty("user.timezone", identifier);
            TimeZone.setDefault(null);
        }
        try {
            SdServices.notifyTimeZoneChanged(identifier);
            System.err.println("SDTIMEZONE=changed|id=" + identifier);
        } catch (Exception failure) {
            System.err.println("SDTIMEZONE=refresh_failed|type=" + failure.getClass().getName());
        }
    }

    public static void syncFromNative() {
        try {
            String identifier = refreshNative();
            if (identifier != null && !identifier.equals(current)) {
                onHostTimeZoneChanged(identifier);
            }
        } catch (Exception failure) {
            System.err.println("SDTIMEZONE=refresh_failed|type=" + failure.getClass().getName());
        }
    }

    @Override
    public String getId() {
        return current;
    }

    @Override
    public void run() {
        while (!Thread.currentThread().isInterrupted()) {
            int changed;
            try {
                changed = waitHostChangeNative(250);
            } catch (Exception failure) {
                System.err.println("SDTIMEZONE=watch_failed|type=" + failure.getClass().getName());
                return;
            }
            if (Thread.currentThread().isInterrupted()) {
                return;
            }
            if (changed > 0) {
                syncFromNative();
            } else if (changed < 0) {
                return;
            }
        }
    }
}
