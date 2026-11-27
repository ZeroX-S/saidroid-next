import android.location.ILocationManager;
import android.location.LocationRequest;
import android.os.Binder;
import android.os.IBinder;
import android.os.Process;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.Collections;

/** API 28 LocationManager backend for a host with no Android location providers. */
public final class SdLocationManager implements InvocationHandler {
    private static final SdLocationManager INSTANCE = new SdLocationManager();
    private final Binder binder = new Binder();
    private final ILocationManager service;

    private SdLocationManager() {
        service = (ILocationManager) Proxy.newProxyInstance(
                ILocationManager.class.getClassLoader(),
                new Class<?>[]{ILocationManager.class}, this);
        binder.attachInterface(service, "android.location.ILocationManager");
    }

    public static IBinder binder() { return INSTANCE.binder; }

    private static void requireLocalUser(int userId) {
        if (userId != Process.myUid() / 100000) {
            throw new SecurityException("Cross-user location query unavailable");
        }
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if ("asBinder".equals(name)) return binder;
        if ("toString".equals(name)) return "SailDroid no-provider LocationManager";
        if ("hashCode".equals(name)) return System.identityHashCode(proxy);
        if ("equals".equals(name)) return proxy == args[0];
        if ("getAllProviders".equals(name) || "getProviders".equals(name)) {
            return Collections.<String>emptyList();
        }
        if ("getBestProvider".equals(name) || "getLastLocation".equals(name)
                || "getProviderProperties".equals(name) || "getNetworkProviderPackage".equals(name)
                || "getGnssHardwareModelName".equals(name)) {
            return null;
        }
        if ("isProviderEnabledForUser".equals(name)) {
            requireLocalUser((Integer) args[1]);
            return false;
        }
        if ("isLocationEnabledForUser".equals(name)) {
            requireLocalUser((Integer) args[0]);
            return false;
        }
        if ("requestLocationUpdates".equals(name) || "requestGeofence".equals(name)) {
            LocationRequest request = (LocationRequest) args[0];
            String provider = request == null ? null : request.getProvider();
            throw new IllegalArgumentException("provider doesn't exist: " + provider);
        }
        if ("requestSingleUpdate".equals(name)) {
            String provider = args != null && args.length > 0 ? String.valueOf(args[0]) : null;
            throw new IllegalArgumentException("provider doesn't exist: " + provider);
        }
        if ("providerMeetsCriteria".equals(name)) {
            throw new IllegalArgumentException("provider doesn't exist: " + args[0]);
        }
        if ("removeUpdates".equals(name) || "removeGeofence".equals(name)
                || "unregisterGnssStatusCallback".equals(name)
                || "removeGnssMeasurementsListener".equals(name)
                || "removeGnssNavigationMessageListener".equals(name)
                || "removeGnssBatchingCallback".equals(name)
                || "locationCallbackFinished".equals(name)) {
            return null;
        }
        if ("registerGnssStatusCallback".equals(name)
                || "addGnssMeasurementsListener".equals(name)
                || "addGnssNavigationMessageListener".equals(name)
                || "addGnssBatchingCallback".equals(name)
                || "geocoderIsPresent".equals(name)
                || "sendExtraCommand".equals(name)) {
            return false;
        }
        if ("getGnssYearOfHardware".equals(name) || "getGnssBatchSize".equals(name)) return 0;
        if ("getBackgroundThrottlingWhitelist".equals(name)) return new String[0];
        throw SdRuntimeDiagnostics.unsupported("Location service", method);
    }
}
