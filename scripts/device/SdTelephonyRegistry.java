import android.os.Binder;
import android.os.IBinder;
import android.os.RemoteException;
import android.telephony.PhoneStateListener;
import com.android.internal.telephony.IOnSubscriptionsChangedListener;
import com.android.internal.telephony.IPhoneStateListener;
import com.android.internal.telephony.ITelephonyRegistry;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.IdentityHashMap;
import java.util.Map;

/** Process-local API 28 telephony listener registry; records registrations without fake radio events. */
public final class SdTelephonyRegistry implements InvocationHandler {
    private static final SdTelephonyRegistry INSTANCE = new SdTelephonyRegistry();
    private final Binder binder = new Binder();
    private final ITelephonyRegistry service;
    private final Map<IBinder, PhoneEntry> phoneListeners = new IdentityHashMap<IBinder, PhoneEntry>();
    private final Map<IBinder, IBinder.DeathRecipient> subListeners = new IdentityHashMap<IBinder, IBinder.DeathRecipient>();

    private static final class PhoneEntry {
        final IBinder.DeathRecipient death;
        int events;
        PhoneEntry(IBinder.DeathRecipient death, int events) {
            this.death = death;
            this.events = events;
        }
    }

    private SdTelephonyRegistry() {
        service = (ITelephonyRegistry) Proxy.newProxyInstance(
                ITelephonyRegistry.class.getClassLoader(),
                new Class<?>[]{ITelephonyRegistry.class}, this);
        binder.attachInterface(service, "com.android.internal.telephony.ITelephonyRegistry");
    }

    public static IBinder binder() { return INSTANCE.binder; }

    private synchronized void updatePhoneListener(IPhoneStateListener listener, int events) throws RemoteException {
        if (listener == null) throw new NullPointerException("IPhoneStateListener is required");
        final IBinder token = listener.asBinder();
        if (events == PhoneStateListener.LISTEN_NONE) {
            PhoneEntry old = phoneListeners.remove(token);
            if (old != null) {
                try { token.unlinkToDeath(old.death, 0); } catch (RuntimeException ignored) {}
            }
            return;
        }
        PhoneEntry existing = phoneListeners.get(token);
        if (existing != null) {
            existing.events = events;
            return;
        }
        IBinder.DeathRecipient death = new IBinder.DeathRecipient() {
            @Override public void binderDied() {
                synchronized (SdTelephonyRegistry.this) { phoneListeners.remove(token); }
            }
        };
        token.linkToDeath(death, 0);
        phoneListeners.put(token, new PhoneEntry(death, events));
    }

    private synchronized void addSubscriptionListener(IOnSubscriptionsChangedListener listener) throws RemoteException {
        if (listener == null) throw new NullPointerException("IOnSubscriptionsChangedListener is required");
        final IBinder token = listener.asBinder();
        if (subListeners.containsKey(token)) return;
        IBinder.DeathRecipient death = new IBinder.DeathRecipient() {
            @Override public void binderDied() {
                synchronized (SdTelephonyRegistry.this) { subListeners.remove(token); }
            }
        };
        token.linkToDeath(death, 0);
        subListeners.put(token, death);
    }

    private synchronized void removeSubscriptionListener(IOnSubscriptionsChangedListener listener) {
        if (listener == null) return;
        IBinder token = listener.asBinder();
        IBinder.DeathRecipient death = subListeners.remove(token);
        if (death != null) {
            try { token.unlinkToDeath(death, 0); } catch (RuntimeException ignored) {}
        }
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if ("asBinder".equals(name)) return binder;
        if ("toString".equals(name)) return "SailDroid telephony listener registry";
        if ("hashCode".equals(name)) return System.identityHashCode(proxy);
        if ("equals".equals(name)) return proxy == args[0];
        if ("listen".equals(name)) {
            updatePhoneListener((IPhoneStateListener) args[1], (Integer) args[2]);
            return null;
        }
        if ("listenForSubscriber".equals(name)) {
            updatePhoneListener((IPhoneStateListener) args[2], (Integer) args[3]);
            return null;
        }
        if ("addOnSubscriptionsChangedListener".equals(name)) {
            addSubscriptionListener((IOnSubscriptionsChangedListener) args[1]);
            return null;
        }
        if ("removeOnSubscriptionsChangedListener".equals(name)) {
            removeSubscriptionListener((IOnSubscriptionsChangedListener) args[1]);
            return null;
        }
        throw SdRuntimeDiagnostics.unsupported("Telephony registry", method);
    }
}
