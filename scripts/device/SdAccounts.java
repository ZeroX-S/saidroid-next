import android.Manifest;
import android.accounts.Account;
import android.accounts.AccountManager;
import android.accounts.AuthenticatorDescription;
import android.accounts.IAccountAuthenticator;
import android.accounts.IAccountAuthenticatorResponse;
import android.accounts.IAccountManager;
import android.accounts.IAccountManagerResponse;
import android.app.ActivityThread;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.Process;
import android.os.RemoteException;
import android.os.UserHandle;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import org.json.JSONArray;
import org.json.JSONObject;

/**
 * Persistent API 28 AccountManager supporting authenticators (e.g. microG).
 *
 * Public account metadata (name, type, owner) is persisted in /home/art/data/accounts/accounts.json
 * (rw only for allowlisted GMS packages, ro for other apps). Private credentials (passwords,
 * userData, authTokens) remain strictly inside the owning package's private data directory.
 */
public final class SdAccounts implements InvocationHandler {
    private static final SdAccounts INSTANCE = new SdAccounts();
    private static final Object STORE_LOCK = new Object();
    private final Binder binder = new Binder();
    private final IAccountManager service;

    private SdAccounts() {
        service = (IAccountManager) Proxy.newProxyInstance(
                IAccountManager.class.getClassLoader(),
                new Class<?>[]{IAccountManager.class}, this);
        binder.attachInterface(service, "android.accounts.IAccountManager");
    }

    public static IBinder binder() { return INSTANCE.binder; }

    private static File sharedAccountsFile() {
        String dir = System.getProperty("saildroid.accounts.dir", "/home/art/data/accounts");
        return new File(dir, "accounts.json");
    }

    private static File privateSecretsFile() {
        if (SdApkPackage.DATA == null || SdApkPackage.DATA.isEmpty()) return null;
        return new File(SdApkPackage.DATA, "saildroid-account-secrets.json");
    }

    private static JSONObject readJsonFile(File file) {
        if (file == null || !file.isFile()) return new JSONObject();
        try (FileInputStream in = new FileInputStream(file);
             ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            return new JSONObject(new String(out.toByteArray(), "UTF-8"));
        } catch (Throwable ignored) {
            return new JSONObject();
        }
    }

    private static boolean writeJsonAtomic(File file, JSONObject obj, boolean worldReadable) {
        if (file == null) return false;
        try {
            File parent = file.getParentFile();
            if (parent != null && !parent.isDirectory()) parent.mkdirs();
            File tmp = File.createTempFile(".acct-", ".tmp", parent);
            boolean ok = false;
            try {
                byte[] data = obj.toString(2).getBytes("UTF-8");
                try (FileOutputStream out = new FileOutputStream(tmp)) {
                    out.write(data);
                    out.getFD().sync();
                }
                if (worldReadable) {
                    tmp.setReadable(true, false);
                } else {
                    tmp.setReadable(false, false);
                    tmp.setReadable(true, true);
                    tmp.setWritable(false, false);
                    tmp.setWritable(true, true);
                }
                if (tmp.renameTo(file)) ok = true;
            } finally {
                if (!ok) tmp.delete();
            }
            return ok;
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static String acctKey(Account a) {
        return a.type + "\u0000" + a.name;
    }

    private static boolean hasGetAccountsPermission() {
        if (SdGmsPolicy.isGmsPackage(SdApkPackage.NAME)) return true;
        try {
            return SdPackageManagerService.service().checkPermission(
                    Manifest.permission.GET_ACCOUNTS, SdApkPackage.NAME, Process.myUid() / 100000)
                    == PackageManager.PERMISSION_GRANTED;
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static void requireLocalUser(int userId) {
        if (userId != Process.myUid() / 100000) {
            throw new SecurityException("Cross-user account query unavailable");
        }
    }

    private static List<Account> listAccounts(String filterType, boolean includeShared) {
        LinkedHashMap<String, Account> found = new LinkedHashMap<String, Account>();
        synchronized (STORE_LOCK) {
            if (includeShared) {
                JSONObject shared = readJsonFile(sharedAccountsFile());
                JSONArray arr = shared.optJSONArray("accounts");
                if (arr != null) {
                    for (int i = 0; i < arr.length(); i++) {
                        JSONObject item = arr.optJSONObject(i);
                        if (item == null) continue;
                        String name = item.optString("name", "");
                        String type = item.optString("type", "");
                        String owner = item.optString("owner", "");
                        if (name.isEmpty() || type.isEmpty()) continue;
                        if (filterType != null && !filterType.equals(type)) continue;
                        if (SdApkPackage.NAME.equals(owner) || hasGetAccountsPermission()) {
                            Account acc = new Account(name, type);
                            found.put(acctKey(acc), acc);
                        }
                    }
                }
            }
            JSONObject priv = readJsonFile(privateSecretsFile());
            JSONObject entries = priv.optJSONObject("accounts");
            if (entries != null) {
                Iterator<String> it = entries.keys();
                while (it.hasNext()) {
                    JSONObject item = entries.optJSONObject(it.next());
                    if (item == null) continue;
                    String name = item.optString("name", "");
                    String type = item.optString("type", "");
                    if (name.isEmpty() || type.isEmpty()) continue;
                    if (filterType != null && !filterType.equals(type)) continue;
                    Account acc = new Account(name, type);
                    found.put(acctKey(acc), acc);
                }
            }
        }
        return new ArrayList<Account>(found.values());
    }

    private static boolean ownsAccount(Account account) {
        if (account == null) return false;
        synchronized (STORE_LOCK) {
            JSONObject priv = readJsonFile(privateSecretsFile());
            JSONObject entries = priv.optJSONObject("accounts");
            if (entries != null && entries.has(acctKey(account))) return true;
        }
        return false;
    }

    private static void requireOwner(Account account) {
        if (!ownsAccount(account)) {
            throw new SecurityException("Caller UID is not the authenticator owner");
        }
    }

    private static boolean addAccountExplicit(Account account, String password, Bundle userdata) {
        if (account == null || account.name == null || account.name.isEmpty()
                || account.type == null || account.type.isEmpty()) {
            return false;
        }
        synchronized (STORE_LOCK) {
            String key = acctKey(account);
            JSONObject priv = readJsonFile(privateSecretsFile());
            JSONObject entries = priv.optJSONObject("accounts");
            if (entries == null) {
                entries = new JSONObject();
                try { priv.put("accounts", entries); } catch (Throwable ignored) {}
            }
            if (entries.has(key)) return false;
            try {
                JSONObject rec = new JSONObject();
                rec.put("name", account.name);
                rec.put("type", account.type);
                if (password != null) rec.put("password", password);
                JSONObject ud = new JSONObject();
                if (userdata != null) {
                    for (String k : userdata.keySet()) {
                        String v = userdata.getString(k);
                        if (v != null) ud.put(k, v);
                    }
                }
                rec.put("userData", ud);
                rec.put("tokens", new JSONObject());
                entries.put(key, rec);
                writeJsonAtomic(privateSecretsFile(), priv, false);

                if (SdGmsPolicy.isGmsPackage(SdApkPackage.NAME) || "org.saildroid.manager".equals(SdApkPackage.NAME)) {
                    JSONObject shared = readJsonFile(sharedAccountsFile());
                    JSONArray arr = shared.optJSONArray("accounts");
                    if (arr == null) arr = new JSONArray();
                    boolean exists = false;
                    for (int i = 0; i < arr.length(); i++) {
                        JSONObject item = arr.optJSONObject(i);
                        if (item != null && account.name.equals(item.optString("name"))
                                && account.type.equals(item.optString("type"))) {
                            exists = true;
                            break;
                        }
                    }
                    if (!exists) {
                        JSONObject pub = new JSONObject();
                        pub.put("name", account.name);
                        pub.put("type", account.type);
                        pub.put("owner", SdApkPackage.NAME);
                        arr.put(pub);
                        shared.put("accounts", arr);
                        writeJsonAtomic(sharedAccountsFile(), shared, true);
                    }
                }
                return true;
            } catch (Throwable ignored) {
                return false;
            }
        }
    }

    private static boolean removeAccountExplicit(Account account) {
        if (account == null) return false;
        synchronized (STORE_LOCK) {
            boolean removed = false;
            String key = acctKey(account);
            JSONObject priv = readJsonFile(privateSecretsFile());
            JSONObject entries = priv.optJSONObject("accounts");
            if (entries != null && entries.remove(key) != null) {
                writeJsonAtomic(privateSecretsFile(), priv, false);
                removed = true;
            }
            if (SdGmsPolicy.isGmsPackage(SdApkPackage.NAME) || "org.saildroid.manager".equals(SdApkPackage.NAME)) {
                JSONObject shared = readJsonFile(sharedAccountsFile());
                JSONArray arr = shared.optJSONArray("accounts");
                if (arr != null) {
                    JSONArray next = new JSONArray();
                    for (int i = 0; i < arr.length(); i++) {
                        JSONObject item = arr.optJSONObject(i);
                        if (item != null && account.name.equals(item.optString("name"))
                                && account.type.equals(item.optString("type"))) {
                            removed = true;
                            continue;
                        }
                        if (item != null) next.put(item);
                    }
                    try {
                        shared.put("accounts", next);
                        writeJsonAtomic(sharedAccountsFile(), shared, true);
                    } catch (Throwable ignored) {
                    }
                }
            }
            return removed;
        }
    }

    private static AuthenticatorDescription[] allAuthenticators() {
        List<AuthenticatorDescription> list = SdIntentRegistry.queryAuthenticators();
        return list.toArray(new AuthenticatorDescription[list.size()]);
    }

    private static ComponentName findAuthenticatorService(String accountType) {
        if (accountType == null || accountType.isEmpty()) return null;
        Intent intent = new Intent("android.accounts.AccountAuthenticator");
        List<ResolveInfo> svcs = SdApkPackage.resolveServices(intent, null, 0);
        for (AuthenticatorDescription desc : allAuthenticators()) {
            if (accountType.equals(desc.type)) {
                for (ResolveInfo ri : svcs) {
                    if (ri.serviceInfo != null && desc.packageName.equals(ri.serviceInfo.packageName)) {
                        return new ComponentName(ri.serviceInfo.packageName, ri.serviceInfo.name);
                    }
                }
            }
        }
        return null;
    }

    private interface AuthCall {
        void call(IAccountAuthenticator auth, IAccountAuthenticatorResponse resp) throws RemoteException;
    }

    private static void dispatchToAuthenticator(String accountType,
                                                final IAccountManagerResponse response,
                                                final AuthCall work) {
        if (response == null) return;
        final ComponentName svc = findAuthenticatorService(accountType);
        final Context ctx = ActivityThread.currentApplication();
        if (svc == null || ctx == null) {
            try {
                response.onError(AccountManager.ERROR_CODE_UNSUPPORTED_OPERATION,
                        "No authenticator available for " + accountType);
            } catch (RemoteException ignored) {
            }
            return;
        }
        final IAccountAuthenticatorResponse bridge = new IAccountAuthenticatorResponse.Stub() {
            @Override public void onResult(Bundle value) throws RemoteException { response.onResult(value); }
            @Override public void onRequestContinued() throws RemoteException {}
            @Override public void onError(int errorCode, String errorMessage) throws RemoteException {
                response.onError(errorCode, errorMessage);
            }
        };
        final ServiceConnection conn = new ServiceConnection() {
            @Override public void onServiceConnected(ComponentName name, IBinder binder) {
                try {
                    IAccountAuthenticator auth = IAccountAuthenticator.Stub.asInterface(binder);
                    work.call(auth, bridge);
                } catch (Throwable err) {
                    try {
                        response.onError(AccountManager.ERROR_CODE_REMOTE_EXCEPTION, String.valueOf(err.getMessage()));
                    } catch (RemoteException ignored) {
                    }
                } finally {
                    try { ctx.unbindService(this); } catch (Throwable ignored) {}
                }
            }
            @Override public void onServiceDisconnected(ComponentName name) {}
        };
        Intent bindIntent = new Intent("android.accounts.AccountAuthenticator").setComponent(svc);
        if (!ctx.bindService(bindIntent, conn, Context.BIND_AUTO_CREATE)) {
            try {
                response.onError(AccountManager.ERROR_CODE_REMOTE_EXCEPTION, "Authenticator bind failed");
            } catch (RemoteException ignored) {
            }
        }
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if ("asBinder".equals(name)) return binder;
        if ("toString".equals(name)) return "SailDroid persistent AccountManager";
        if ("hashCode".equals(name)) return System.identityHashCode(proxy);
        if ("equals".equals(name)) return proxy == args[0];

        if ("getAccounts".equals(name) || "getAccountsByTypeForPackage".equals(name)) {
            String type = (args != null && args.length > 0 && args[0] instanceof String) ? (String) args[0] : null;
            List<Account> list = listAccounts(type, true);
            return list.toArray(new Account[list.size()]);
        }
        if ("getAccountsAsUser".equals(name)) {
            requireLocalUser((Integer) args[1]);
            String type = args[0] instanceof String ? (String) args[0] : null;
            List<Account> list = listAccounts(type, true);
            return list.toArray(new Account[list.size()]);
        }
        if ("getAccountsForPackage".equals(name)) {
            if ((Integer) args[1] != Process.myUid()) throw new SecurityException("Account UID mismatch");
            List<Account> list = listAccounts(null, true);
            return list.toArray(new Account[list.size()]);
        }
        if ("getSharedAccountsAsUser".equals(name)) {
            requireLocalUser((Integer) args[0]);
            List<Account> list = listAccounts(null, true);
            return list.toArray(new Account[list.size()]);
        }
        if ("getAuthenticatorTypes".equals(name)) {
            requireLocalUser((Integer) args[0]);
            return allAuthenticators();
        }
        if ("getAccountsByFeatures".equals(name)) {
            IAccountManagerResponse response = (IAccountManagerResponse) args[0];
            if (response == null) throw new IllegalArgumentException("Response is required");
            String type = args.length > 1 && args[1] instanceof String ? (String) args[1] : null;
            List<Account> list = listAccounts(type, true);
            Bundle result = new Bundle();
            result.putParcelableArray(AccountManager.KEY_ACCOUNTS, list.toArray(new Account[list.size()]));
            response.onResult(result);
            return null;
        }
        if ("hasFeatures".equals(name)) {
            IAccountManagerResponse response = (IAccountManagerResponse) args[0];
            if (response == null) throw new IllegalArgumentException("Response is required");
            String[] features = args.length > 2 && args[2] instanceof String[] ? (String[]) args[2] : null;
            Bundle result = new Bundle();
            result.putBoolean(AccountManager.KEY_BOOLEAN_RESULT, features == null || features.length == 0);
            response.onResult(result);
            return null;
        }
        if ("addAccountExplicitly".equals(name) || "addAccountExplicitlyWithVisibility".equals(name)) {
            Account account = (Account) args[0];
            String password = args.length > 1 && args[1] instanceof String ? (String) args[1] : null;
            Bundle userdata = args.length > 2 && args[2] instanceof Bundle ? (Bundle) args[2] : null;
            return addAccountExplicit(account, password, userdata);
        }
        if ("removeAccountExplicitly".equals(name)) {
            return removeAccountExplicit((Account) args[0]);
        }
        if ("removeAccount".equals(name) || "removeAccountAsUser".equals(name)) {
            IAccountManagerResponse response = (IAccountManagerResponse) args[0];
            Account account = (Account) args[1];
            boolean ok = removeAccountExplicit(account);
            if (response != null) {
                Bundle b = new Bundle();
                b.putBoolean(AccountManager.KEY_BOOLEAN_RESULT, ok);
                response.onResult(b);
            }
            return null;
        }
        if ("someUserHasAccount".equals(name)) {
            String accName = args.length > 0 && args[0] instanceof String ? (String) args[0] : null;
            String accType = args.length > 1 && args[1] instanceof String ? (String) args[1] : null;
            for (Account a : listAccounts(accType, true)) {
                if (accName == null || accName.equals(a.name)) return true;
            }
            return false;
        }
        if ("hasAccountAccess".equals(name)) {
            Account account = (Account) args[0];
            UserHandle user = (UserHandle) args[2];
            if (user != null) requireLocalUser(user.getIdentifier());
            return ownsAccount(account) || hasGetAccountsPermission();
        }
        if ("getPassword".equals(name)) {
            Account account = (Account) args[0];
            requireOwner(account);
            synchronized (STORE_LOCK) {
                JSONObject entries = readJsonFile(privateSecretsFile()).optJSONObject("accounts");
                JSONObject rec = entries != null ? entries.optJSONObject(acctKey(account)) : null;
                return rec != null && rec.has("password") ? rec.optString("password", null) : null;
            }
        }
        if ("setPassword".equals(name) || "clearPassword".equals(name)) {
            Account account = (Account) args[0];
            String password = "setPassword".equals(name) && args.length > 1 ? (String) args[1] : null;
            requireOwner(account);
            synchronized (STORE_LOCK) {
                JSONObject priv = readJsonFile(privateSecretsFile());
                JSONObject entries = priv.optJSONObject("accounts");
                JSONObject rec = entries != null ? entries.optJSONObject(acctKey(account)) : null;
                if (rec != null) {
                    if (password == null) rec.remove("password");
                    else rec.put("password", password);
                    writeJsonAtomic(privateSecretsFile(), priv, false);
                }
            }
            return null;
        }
        if ("getUserData".equals(name)) {
            Account account = (Account) args[0];
            String key = (String) args[1];
            requireOwner(account);
            if (key == null) return null;
            synchronized (STORE_LOCK) {
                JSONObject entries = readJsonFile(privateSecretsFile()).optJSONObject("accounts");
                JSONObject rec = entries != null ? entries.optJSONObject(acctKey(account)) : null;
                JSONObject ud = rec != null ? rec.optJSONObject("userData") : null;
                return ud != null && ud.has(key) ? ud.optString(key, null) : null;
            }
        }
        if ("setUserData".equals(name)) {
            Account account = (Account) args[0];
            String key = (String) args[1];
            String val = (String) args[2];
            requireOwner(account);
            if (key == null) return null;
            synchronized (STORE_LOCK) {
                JSONObject priv = readJsonFile(privateSecretsFile());
                JSONObject entries = priv.optJSONObject("accounts");
                JSONObject rec = entries != null ? entries.optJSONObject(acctKey(account)) : null;
                if (rec != null) {
                    JSONObject ud = rec.optJSONObject("userData");
                    if (ud == null) { ud = new JSONObject(); rec.put("userData", ud); }
                    if (val == null) ud.remove(key);
                    else ud.put(key, val);
                    writeJsonAtomic(privateSecretsFile(), priv, false);
                }
            }
            return null;
        }
        if ("peekAuthToken".equals(name)) {
            Account account = (Account) args[0];
            String tokenType = (String) args[1];
            requireOwner(account);
            if (tokenType == null) return null;
            synchronized (STORE_LOCK) {
                JSONObject entries = readJsonFile(privateSecretsFile()).optJSONObject("accounts");
                JSONObject rec = entries != null ? entries.optJSONObject(acctKey(account)) : null;
                JSONObject tokens = rec != null ? rec.optJSONObject("tokens") : null;
                return tokens != null && tokens.has(tokenType) ? tokens.optString(tokenType, null) : null;
            }
        }
        if ("setAuthToken".equals(name)) {
            Account account = (Account) args[0];
            String tokenType = (String) args[1];
            String token = (String) args[2];
            requireOwner(account);
            if (tokenType == null) return null;
            synchronized (STORE_LOCK) {
                JSONObject priv = readJsonFile(privateSecretsFile());
                JSONObject entries = priv.optJSONObject("accounts");
                JSONObject rec = entries != null ? entries.optJSONObject(acctKey(account)) : null;
                if (rec != null) {
                    JSONObject tokens = rec.optJSONObject("tokens");
                    if (tokens == null) { tokens = new JSONObject(); rec.put("tokens", tokens); }
                    if (token == null) tokens.remove(tokenType);
                    else tokens.put(tokenType, token);
                    writeJsonAtomic(privateSecretsFile(), priv, false);
                }
            }
            return null;
        }
        if ("invalidateAuthToken".equals(name)) {
            String accType = args.length > 0 && args[0] instanceof String ? (String) args[0] : null;
            String token = args.length > 1 && args[1] instanceof String ? (String) args[1] : null;
            if (token != null) {
                synchronized (STORE_LOCK) {
                    JSONObject priv = readJsonFile(privateSecretsFile());
                    JSONObject entries = priv.optJSONObject("accounts");
                    boolean dirty = false;
                    if (entries != null) {
                        Iterator<String> it = entries.keys();
                        while (it.hasNext()) {
                            JSONObject rec = entries.optJSONObject(it.next());
                            if (rec == null) continue;
                            if (accType != null && !accType.equals(rec.optString("type"))) continue;
                            JSONObject tokens = rec.optJSONObject("tokens");
                            if (tokens == null) continue;
                            ArrayList<String> toRemove = new ArrayList<String>();
                            Iterator<String> tk = tokens.keys();
                            while (tk.hasNext()) {
                                String k = tk.next();
                                if (token.equals(tokens.optString(k, null))) toRemove.add(k);
                            }
                            for (String k : toRemove) { tokens.remove(k); dirty = true; }
                        }
                    }
                    if (dirty) writeJsonAtomic(privateSecretsFile(), priv, false);
                }
            }
            return null;
        }
        if ("addAccount".equals(name) || "addAccountAsUser".equals(name)) {
            IAccountManagerResponse response = (IAccountManagerResponse) args[0];
            final String accountType = (String) args[1];
            final String authTokenType = (String) args[2];
            final String[] requiredFeatures = (String[]) args[3];
            final Bundle options = args.length > 5 && args[5] instanceof Bundle ? (Bundle) args[5] : new Bundle();
            dispatchToAuthenticator(accountType, response, new AuthCall() {
                @Override public void call(IAccountAuthenticator auth, IAccountAuthenticatorResponse resp) throws RemoteException {
                    auth.addAccount(resp, accountType, authTokenType, requiredFeatures, options);
                }
            });
            return null;
        }
        if ("getAuthToken".equals(name)) {
            IAccountManagerResponse response = (IAccountManagerResponse) args[0];
            final Account account = (Account) args[1];
            final String authTokenType = (String) args[2];
            final Bundle options = args.length > 5 && args[5] instanceof Bundle ? (Bundle) args[5] : new Bundle();
            if (account != null && ownsAccount(account) && authTokenType != null) {
                String cached = null;
                synchronized (STORE_LOCK) {
                    JSONObject entries = readJsonFile(privateSecretsFile()).optJSONObject("accounts");
                    JSONObject rec = entries != null ? entries.optJSONObject(acctKey(account)) : null;
                    JSONObject tokens = rec != null ? rec.optJSONObject("tokens") : null;
                    if (tokens != null && tokens.has(authTokenType)) cached = tokens.optString(authTokenType, null);
                }
                if (cached != null && !cached.isEmpty() && response != null) {
                    Bundle res = new Bundle();
                    res.putString(AccountManager.KEY_ACCOUNT_NAME, account.name);
                    res.putString(AccountManager.KEY_ACCOUNT_TYPE, account.type);
                    res.putString(AccountManager.KEY_AUTHTOKEN, cached);
                    response.onResult(res);
                    return null;
                }
            }
            if (account != null) {
                dispatchToAuthenticator(account.type, response, new AuthCall() {
                    @Override public void call(IAccountAuthenticator auth, IAccountAuthenticatorResponse resp) throws RemoteException {
                        auth.getAuthToken(resp, account, authTokenType, options);
                    }
                });
            }
            return null;
        }
        if ("getAccountsAndVisibilityForPackage".equals(name)) {
            String type = args.length > 1 && args[1] instanceof String ? (String) args[1] : null;
            Map<Account, Integer> map = new HashMap<Account, Integer>();
            for (Account a : listAccounts(type, true)) {
                map.put(a, Integer.valueOf(AccountManager.VISIBILITY_VISIBLE));
            }
            return map;
        }
        if ("getPackagesAndVisibilityForAccount".equals(name)) {
            return Collections.emptyMap();
        }
        if ("getAccountVisibility".equals(name)) {
            Account account = (Account) args[0];
            return (ownsAccount(account) || hasGetAccountsPermission())
                    ? AccountManager.VISIBILITY_VISIBLE : AccountManager.VISIBILITY_NOT_VISIBLE;
        }
        if ("setAccountVisibility".equals(name)) {
            return Boolean.TRUE;
        }
        if ("registerAccountListener".equals(name) || "unregisterAccountListener".equals(name)
                || "onAccountAccessed".equals(name)) {
            return null;
        }
        if ("getPreviousName".equals(name)) return null;
        throw SdRuntimeDiagnostics.unsupported("Account service", method);
    }
}
