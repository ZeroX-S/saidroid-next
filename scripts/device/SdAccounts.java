import android.accounts.Account;
import android.accounts.AccountManager;
import android.accounts.AuthenticatorDescription;
import android.accounts.IAccountManager;
import android.accounts.IAccountManagerResponse;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.Process;
import android.os.UserHandle;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.Collections;

/** Empty API 28 AccountManager store with no provisioned authenticators. */
public final class SdAccounts implements InvocationHandler {
    private static final SdAccounts INSTANCE = new SdAccounts();
    private final Binder binder = new Binder();
    private final IAccountManager service;

    private SdAccounts() {
        service = (IAccountManager) Proxy.newProxyInstance(
                IAccountManager.class.getClassLoader(),
                new Class<?>[]{IAccountManager.class}, this);
        binder.attachInterface(service, "android.accounts.IAccountManager");
    }

    public static IBinder binder() { return INSTANCE.binder; }

    private static void requireLocalUser(int userId) {
        if (userId != Process.myUid() / 100000) {
            throw new SecurityException("Cross-user account query unavailable");
        }
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if ("asBinder".equals(name)) return binder;
        if ("toString".equals(name)) return "SailDroid empty AccountManager";
        if ("hashCode".equals(name)) return System.identityHashCode(proxy);
        if ("equals".equals(name)) return proxy == args[0];
        if ("getAccounts".equals(name) || "getAccountsByTypeForPackage".equals(name)) {
            return new Account[0];
        }
        if ("getAccountsAsUser".equals(name)) {
            requireLocalUser((Integer) args[1]);
            return new Account[0];
        }
        if ("getAccountsForPackage".equals(name)) {
            if ((Integer) args[1] != Process.myUid()) throw new SecurityException("Account UID mismatch");
            return new Account[0];
        }
        if ("getSharedAccountsAsUser".equals(name)) {
            requireLocalUser((Integer) args[0]);
            return new Account[0];
        }
        if ("getAuthenticatorTypes".equals(name)) {
            requireLocalUser((Integer) args[0]);
            return new AuthenticatorDescription[0];
        }
        if ("getAccountsByFeatures".equals(name)) {
            IAccountManagerResponse response = (IAccountManagerResponse) args[0];
            if (response == null) throw new IllegalArgumentException("Response is required");
            Bundle result = new Bundle();
            result.putParcelableArray(AccountManager.KEY_ACCOUNTS, new Account[0]);
            response.onResult(result);
            return null;
        }
        if ("hasFeatures".equals(name)) {
            IAccountManagerResponse response = (IAccountManagerResponse) args[0];
            if (response == null) throw new IllegalArgumentException("Response is required");
            Bundle result = new Bundle();
            result.putBoolean(AccountManager.KEY_BOOLEAN_RESULT, false);
            response.onResult(result);
            return null;
        }
        if ("addAccountExplicitly".equals(name) || "addAccountExplicitlyWithVisibility".equals(name)
                || "removeAccountExplicitly".equals(name) || "someUserHasAccount".equals(name)) {
            return false;
        }
        if ("hasAccountAccess".equals(name)) {
            UserHandle user = (UserHandle) args[2];
            if (user != null) requireLocalUser(user.getIdentifier());
            return false;
        }
        if ("getPassword".equals(name) || "getUserData".equals(name)
                || "peekAuthToken".equals(name) || "setPassword".equals(name)
                || "clearPassword".equals(name) || "setUserData".equals(name)
                || "setAuthToken".equals(name)) {
            throw new SecurityException("Caller UID is not the authenticator owner");
        }
        if ("getAccountsAndVisibilityForPackage".equals(name)
                || "getPackagesAndVisibilityForAccount".equals(name)) {
            return Collections.emptyMap();
        }
        if ("getAccountVisibility".equals(name)) return AccountManager.VISIBILITY_NOT_VISIBLE;
        if ("registerAccountListener".equals(name) || "unregisterAccountListener".equals(name)
                || "invalidateAuthToken".equals(name) || "onAccountAccessed".equals(name)) {
            return null;
        }
        if ("getPreviousName".equals(name)) return null;
        throw SdRuntimeDiagnostics.unsupported("Account service", method);
    }
}
