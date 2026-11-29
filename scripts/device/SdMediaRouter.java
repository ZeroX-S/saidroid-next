import android.media.IMediaRouterClient;
import android.media.IMediaRouterService;
import android.media.MediaRouterClientState;
import android.os.Binder;
import android.os.IBinder;
import android.os.RemoteException;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.IdentityHashMap;
import java.util.Map;

/** In-process Android API 28 MediaRouter service (local system routes only, no Cast/remote routes). */
public final class SdMediaRouter implements InvocationHandler {
    private static final SdMediaRouter INSTANCE = new SdMediaRouter();
    private final Binder binder = new Binder();
    private final IMediaRouterService service;
    private final Map<IBinder, IBinder.DeathRecipient> clients = new IdentityHashMap<IBinder, IBinder.DeathRecipient>();

    private SdMediaRouter() {
        service = (IMediaRouterService) Proxy.newProxyInstance(
                IMediaRouterService.class.getClassLoader(),
                new Class<?>[]{IMediaRouterService.class},
                this);
        binder.attachInterface(service, "android.media.IMediaRouterService");
    }

    public static IBinder binder() {
        return INSTANCE.binder;
    }

    private synchronized void registerClient(IMediaRouterClient client) throws RemoteException {
        if (client == null) return;
        final IBinder token = client.asBinder();
        if (token == null || clients.containsKey(token)) return;
        IBinder.DeathRecipient death = new IBinder.DeathRecipient() {
            @Override public void binderDied() {
                synchronized (SdMediaRouter.this) {
                    clients.remove(token);
                }
            }
        };
        token.linkToDeath(death, 0);
        clients.put(token, death);
    }

    private synchronized void unregisterClient(IMediaRouterClient client) {
        if (client == null) return;
        IBinder token = client.asBinder();
        if (token == null) return;
        IBinder.DeathRecipient death = clients.remove(token);
        if (death != null) token.unlinkToDeath(death, 0);
    }

    @Override
    public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if (name.equals("asBinder")) return binder;
        if (name.equals("toString")) return "SailDroid MediaRouter service";
        if (name.equals("hashCode")) return System.identityHashCode(proxy);
        if (name.equals("equals")) return proxy == args[0];
        if (name.equals("registerClientAsUser")) {
            if (args != null && args.length > 0 && args[0] instanceof IMediaRouterClient) {
                registerClient((IMediaRouterClient) args[0]);
            }
            return null;
        }
        if (name.equals("unregisterClient")) {
            if (args != null && args.length > 0 && args[0] instanceof IMediaRouterClient) {
                unregisterClient((IMediaRouterClient) args[0]);
            }
            return null;
        }
        if (name.equals("getState")) {
            return new MediaRouterClientState();
        }
        if (name.equals("isPlaybackActive")) {
            try {
                return SdAudio.streamActive(3, 0);
            } catch (Exception ignored) {
                return Boolean.FALSE;
            }
        }
        if (name.equals("setDiscoveryRequest") || name.equals("setSelectedRoute")
                || name.equals("requestSetVolume") || name.equals("requestUpdateVolume")) {
            return null;
        }
        throw SdRuntimeDiagnostics.unsupported("MediaRouter service", method);
    }
}
