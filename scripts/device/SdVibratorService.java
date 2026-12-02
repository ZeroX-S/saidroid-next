import android.os.Binder;
import android.os.IBinder;
import android.os.IVibratorService;
import android.os.VibrationEffect;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.LinkedHashMap;
import java.util.Map;

/** API 28 Vibrator & Haptics service bridged to Sailfish OS NGFD (com.nokia.NonGraphicFeedback1.Backend). */
public final class SdVibratorService implements InvocationHandler {
    public interface VibratorBackend {
        boolean available();
        int play(String eventName, int durationMs);
        void stop(int eventId);
    }

    private static final long AVAILABILITY_TTL_NS = 5_000_000_000L;

    private static final VibratorBackend DEFAULT_BACKEND = new VibratorBackend() {
        private volatile int cachedAvailable = -1;
        private volatile long cachedAtNs = 0L;

        @Override public boolean available() {
            long now = System.nanoTime();
            int state = cachedAvailable;
            if (state >= 0 && (now - cachedAtNs) < AVAILABILITY_TTL_NS) {
                return state == 1;
            }
            boolean ok = false;
            try {
                Class<?> hostApi = Class.forName("org.saildroid.host.HostApi");
                Object res = hostApi.getMethod("ngfAvailable").invoke(null);
                ok = Boolean.TRUE.equals(res);
            } catch (Throwable ignored) {
                ok = false;
            }
            cachedAvailable = ok ? 1 : 0;
            cachedAtNs = now;
            return ok;
        }

        @Override public int play(String eventName, int durationMs) {
            try {
                Class<?> hostApi = Class.forName("org.saildroid.host.HostApi");
                Object res = hostApi.getMethod("ngfPlay", String.class, int.class)
                        .invoke(null, eventName, Integer.valueOf(durationMs));
                return res instanceof Integer ? ((Integer) res).intValue() : 0;
            } catch (Throwable ignored) {
                return 0;
            }
        }

        @Override public void stop(int eventId) {
            if (eventId <= 0) return;
            try {
                Class<?> hostApi = Class.forName("org.saildroid.host.HostApi");
                hostApi.getMethod("ngfStop", int.class).invoke(null, Integer.valueOf(eventId));
            } catch (Throwable ignored) {
            }
        }
    };

    private static final SdVibratorService INSTANCE = new SdVibratorService();

    private final Binder binder = new Binder();
    private final IVibratorService service;
    private final Map<IBinder, Integer> activeEvents = new LinkedHashMap<IBinder, Integer>();
    private volatile VibratorBackend backend = DEFAULT_BACKEND;

    private SdVibratorService() {
        service = (IVibratorService) Proxy.newProxyInstance(
                IVibratorService.class.getClassLoader(),
                new Class<?>[]{IVibratorService.class}, this);
        binder.attachInterface(service, "android.os.IVibratorService");
    }

    public static IBinder binder() { return INSTANCE.binder; }

    public static boolean isAvailable() {
        return INSTANCE.backend.available();
    }

    static void setBackendForTesting(VibratorBackend testBackend) {
        synchronized (INSTANCE.activeEvents) {
            INSTANCE.activeEvents.clear();
        }
        INSTANCE.backend = testBackend == null ? DEFAULT_BACKEND : testBackend;
    }

    /** Trigger a Sailfish OS NGFD tactile event for HapticFeedbackConstants. */
    public static boolean performHapticFeedback(int effectId) {
        VibratorBackend b = INSTANCE.backend;
        if (!b.available()) return false;
        String event;
        int durationMs;
        switch (effectId) {
            case 0: // LONG_PRESS
            case 4: // CLOCK_TICK
                event = "short_vibra";
                durationMs = 35;
                break;
            case 6: // CONTEXT_CLICK
            case 8: // KEYBOARD_RELEASE
            case 9: // TEXT_HANDLE_MOVE
                event = "pulldown_highlight";
                durationMs = 15;
                break;
            case 1: // VIRTUAL_KEY
            case 3: // KEYBOARD_TAP
            case 7: // KEYBOARD_PRESS
            default:
                event = "touch_weak";
                durationMs = 18;
                break;
        }
        return b.play(event, durationMs) > 0;
    }

    private static int extractDurationMs(VibrationEffect effect) {
        if (effect == null) return 0;
        if (effect instanceof VibrationEffect.OneShot) {
            long ms = ((VibrationEffect.OneShot) effect).getDuration();
            return (int) Math.max(10L, Math.min(5000L, ms));
        }
        if (effect instanceof VibrationEffect.Waveform) {
            VibrationEffect.Waveform wf = (VibrationEffect.Waveform) effect;
            long total = wf.getDuration();
            if (total > 0L) {
                return (int) Math.max(10L, Math.min(5000L, total));
            }
            long[] timings = wf.getTimings();
            if (timings != null && timings.length > 0) {
                long sum = 0L;
                for (int i = 0; i < timings.length; i++) {
                    if (timings[i] > 0L) sum += timings[i];
                }
                if (sum > 0L) return (int) Math.max(10L, Math.min(5000L, sum));
            }
            return 80;
        }
        long dur = effect.getDuration();
        if (dur > 0L) return (int) Math.max(10L, Math.min(5000L, dur));
        return 30;
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if ("asBinder".equals(name)) return binder;
        if ("toString".equals(name)) return "SailDroid NGFD VibratorService";
        if ("hashCode".equals(name)) return System.identityHashCode(proxy);
        if ("equals".equals(name)) return proxy == args[0];

        if ("hasVibrator".equals(name)) {
            return backend.available();
        }
        if ("hasAmplitudeControl".equals(name)) {
            return false;
        }
        if ("vibrate".equals(name)) {
            if (!backend.available()) return null;
            VibrationEffect effect = args != null && args.length > 2 ? (VibrationEffect) args[2] : null;
            IBinder token = args != null && args.length > 4 ? (IBinder) args[4] : null;
            int durationMs = extractDurationMs(effect);
            if (durationMs <= 0) return null;
            String eventName = durationMs <= 35 ? "touch_weak" : "short_vibra";
            int id = backend.play(eventName, durationMs);
            if (token != null && id > 0) {
                synchronized (activeEvents) {
                    if (activeEvents.size() >= 64) {
                        activeEvents.remove(activeEvents.keySet().iterator().next());
                    }
                    activeEvents.put(token, Integer.valueOf(id));
                }
            }
            return null;
        }
        if ("cancelVibrate".equals(name)) {
            IBinder token = args != null && args.length > 0 ? (IBinder) args[0] : null;
            Integer prev = null;
            if (token != null) {
                synchronized (activeEvents) {
                    prev = activeEvents.remove(token);
                }
            }
            if (prev != null && prev.intValue() > 0) {
                backend.stop(prev.intValue());
            }
            return null;
        }
        throw SdRuntimeDiagnostics.unsupported("Vibrator service", method);
    }
}
