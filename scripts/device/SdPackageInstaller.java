import android.content.Intent;
import android.content.IntentSender;
import android.content.pm.IPackageInstaller;
import android.content.pm.IPackageInstallerSession;
import android.content.pm.PackageInstaller;
import android.content.pm.ParceledListSlice;
import android.os.Binder;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * In-process API 28 IPackageInstaller bridge that stages session APK writes to disk
 * and hands the committed APK off to org.saildroid.manager for explicit user confirmation.
 */
public final class SdPackageInstaller {
    private static final AtomicInteger NEXT_SESSION_ID = new AtomicInteger(1000);
    private static final Object LOCK = new Object();
    private static final HashMap<Integer, SessionRecord> SESSIONS = new HashMap<Integer, SessionRecord>();
    private static volatile IPackageInstaller INSTANCE;

    private static final class SessionRecord {
        final int sessionId;
        final String installerPackage;
        final File dir;
        final Binder binder = new Binder();
        String appLabel;
        float progress;
        boolean sealed;
        boolean abandoned;

        SessionRecord(int sessionId, String installerPackage, File dir, String appLabel) {
            this.sessionId = sessionId;
            this.installerPackage = installerPackage;
            this.dir = dir;
            this.appLabel = appLabel;
        }

        PackageInstaller.SessionInfo toSessionInfo() {
            PackageInstaller.SessionInfo info = new PackageInstaller.SessionInfo();
            info.sessionId = sessionId;
            info.installerPackageName = installerPackage;
            info.appLabel = appLabel;
            info.progress = progress;
            info.sealed = sealed;
            info.active = !abandoned;
            info.mode = PackageInstaller.SessionParams.MODE_FULL_INSTALL;
            return info;
        }
    }

    private SdPackageInstaller() {}

    public static IPackageInstaller service() {
        IPackageInstaller cached = INSTANCE;
        if (cached != null) return cached;
        synchronized (LOCK) {
            if (INSTANCE == null) {
                InstallerHandler handler = new InstallerHandler();
                IPackageInstaller proxy = (IPackageInstaller) Proxy.newProxyInstance(
                        IPackageInstaller.class.getClassLoader(),
                        new Class<?>[]{IPackageInstaller.class},
                        handler);
                handler.binder.attachInterface(proxy, "android.content.pm.IPackageInstaller");
                INSTANCE = proxy;
            }
            return INSTANCE;
        }
    }

    private static String safeSplitName(String raw) {
        String base = raw == null ? "" : raw;
        int slash = base.lastIndexOf('/');
        if (slash >= 0) base = base.substring(slash + 1);
        base = base.replaceAll("[^A-Za-z0-9._-]", "_");
        while (base.startsWith(".")) base = base.substring(1);
        if (base.isEmpty()) base = "base.apk";
        if (base.length() > 96) base = base.substring(base.length() - 96);
        return base;
    }

    private static void deleteTree(File f) {
        if (f == null || !f.exists()) return;
        if (f.isDirectory()) {
            File[] kids = f.listFiles();
            if (kids != null) {
                for (File k : kids) deleteTree(k);
            }
        }
        f.delete();
    }

    private static File pickPrimaryApk(File dir) {
        File[] files = dir.listFiles();
        if (files == null || files.length == 0) return null;
        File best = null;
        for (File f : files) {
            if (!f.isFile() || f.length() < 64) continue;
            String lower = f.getName().toLowerCase(Locale.US);
            if ("base.apk".equals(lower)) return f;
            if (best == null) {
                best = f;
            } else {
                boolean fApk = lower.endsWith(".apk");
                boolean bApk = best.getName().toLowerCase(Locale.US).endsWith(".apk");
                if ((fApk && !bApk) || (fApk == bApk && f.length() > best.length())) {
                    best = f;
                }
            }
        }
        return best;
    }

    private static IPackageInstallerSession createSessionProxy(final SessionRecord rec) {
        IPackageInstallerSession session = (IPackageInstallerSession) Proxy.newProxyInstance(
                IPackageInstallerSession.class.getClassLoader(),
                new Class<?>[]{IPackageInstallerSession.class},
                new InvocationHandler() {
                    @Override
                    public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
                        String n = method.getName();
                        if ("asBinder".equals(n)) return rec.binder;
                        if ("toString".equals(n)) return "SdPackageInstallerSession#" + rec.sessionId;
                        if ("hashCode".equals(n)) return rec.sessionId;
                        if ("equals".equals(n)) return proxy == args[0];
                        if ("setClientProgress".equals(n)) {
                            rec.progress = (Float) args[0];
                            return null;
                        }
                        if ("addClientProgress".equals(n)) {
                            rec.progress = Math.min(1.0f, rec.progress + (Float) args[0]);
                            return null;
                        }
                        if ("getNames".equals(n)) {
                            String[] list = rec.dir.list();
                            return list == null ? new String[0] : list;
                        }
                        if ("openWrite".equals(n)) {
                            String name = safeSplitName((String) args[0]);
                            long offset = (Long) args[1];
                            long length = (Long) args[2];
                            if (!rec.dir.isDirectory()) rec.dir.mkdirs();
                            File target = new File(rec.dir, name);
                            if (offset > 0 || length > 0) {
                                try (RandomAccessFile raf = new RandomAccessFile(target, "rw")) {
                                    if (length > 0 && raf.length() < offset + length) {
                                        raf.setLength(offset + length);
                                    }
                                    if (offset > 0) raf.seek(offset);
                                }
                            } else if (!target.exists()) {
                                target.createNewFile();
                            }
                            target.setReadable(true, false);
                            ParcelFileDescriptor pfd = ParcelFileDescriptor.open(
                                    target,
                                    ParcelFileDescriptor.MODE_READ_WRITE
                                            | ParcelFileDescriptor.MODE_CREATE);
                            return pfd;
                        }
                        if ("openRead".equals(n)) {
                            String name = safeSplitName((String) args[0]);
                            File target = new File(rec.dir, name);
                            return ParcelFileDescriptor.open(target, ParcelFileDescriptor.MODE_READ_ONLY);
                        }
                        if ("write".equals(n)) {
                            String name = safeSplitName((String) args[0]);
                            long offset = (Long) args[1];
                            long length = (Long) args[2];
                            ParcelFileDescriptor inPfd = (ParcelFileDescriptor) args[3];
                            if (!rec.dir.isDirectory()) rec.dir.mkdirs();
                            File target = new File(rec.dir, name);
                            try (FileInputStream in = new FileInputStream(inPfd.getFileDescriptor());
                                 RandomAccessFile raf = new RandomAccessFile(target, "rw")) {
                                if (offset > 0) raf.seek(offset);
                                byte[] buf = new byte[131072];
                                long remaining = length > 0 ? length : Long.MAX_VALUE;
                                while (remaining > 0) {
                                    int want = (int) Math.min(buf.length, remaining);
                                    int got = in.read(buf, 0, want);
                                    if (got <= 0) break;
                                    raf.write(buf, 0, got);
                                    if (length > 0) remaining -= got;
                                }
                            }
                            target.setReadable(true, false);
                            return null;
                        }
                        if ("removeSplit".equals(n)) {
                            String name = safeSplitName((String) args[0]);
                            new File(rec.dir, name).delete();
                            return null;
                        }
                        if ("close".equals(n)) {
                            return null;
                        }
                        if ("abandon".equals(n)) {
                            rec.abandoned = true;
                            synchronized (LOCK) {
                                SESSIONS.remove(rec.sessionId);
                            }
                            deleteTree(rec.dir);
                            System.err.println("SDPACKAGE_INSTALLER=abandoned|session=" + rec.sessionId);
                            return null;
                        }
                        if ("commit".equals(n)) {
                            final IntentSender statusReceiver = (IntentSender) args[0];
                            rec.sealed = true;
                            File[] dirFiles = rec.dir.listFiles();
                            ArrayList<File> validApks = new ArrayList<File>();
                            if (dirFiles != null) {
                                for (File f : dirFiles) {
                                    if (f.isFile() && f.length() >= 64) {
                                        f.setReadable(true, false);
                                        validApks.add(f);
                                    }
                                }
                            }
                            final File apk = pickPrimaryApk(rec.dir);
                            if (apk == null || validApks.isEmpty()) {
                                System.err.println("SDPACKAGE_INSTALLER=commit_empty|session=" + rec.sessionId);
                                if (statusReceiver != null) {
                                    try {
                                        Intent result = new Intent();
                                        result.putExtra(PackageInstaller.EXTRA_SESSION_ID, rec.sessionId);
                                        result.putExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE_INVALID);
                                        result.putExtra(PackageInstaller.EXTRA_STATUS_MESSAGE, "No APK written to session");
                                        statusReceiver.sendIntent(
                                                android.app.ActivityThread.currentApplication(), 0, result, null, null);
                                    } catch (Throwable ignored) {
                                    }
                                }
                                return null;
                            }
                            rec.dir.setReadable(true, false);
                            rec.dir.setExecutable(true, false);
                            final String installPath = validApks.size() > 1
                                    ? rec.dir.getAbsolutePath() : apk.getAbsolutePath();
                            System.err.println("SDPACKAGE_INSTALLER=commit|session=" + rec.sessionId
                                    + "|count=" + validApks.size() + "|path=" + installPath);
                            Thread worker = new Thread(new Runnable() {
                                @Override
                                public void run() {
                                    try {
                                        org.saildroid.host.HostApi.openInstaller(installPath);
                                    } catch (Throwable failure) {
                                        System.err.println("SDPACKAGE_INSTALLER=open_failed|session=" + rec.sessionId
                                                + "|error=" + failure.getClass().getSimpleName() + ":" + failure.getMessage());
                                        if (statusReceiver != null) {
                                            try {
                                                Intent result = new Intent();
                                                result.putExtra(PackageInstaller.EXTRA_SESSION_ID, rec.sessionId);
                                                result.putExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
                                                result.putExtra(PackageInstaller.EXTRA_STATUS_MESSAGE, String.valueOf(failure.getMessage()));
                                                statusReceiver.sendIntent(
                                                        android.app.ActivityThread.currentApplication(), 0, result, null, null);
                                            } catch (Throwable ignored) {
                                            }
                                        }
                                    }
                                }
                            }, "SailDroid package installer commit");
                            worker.setDaemon(true);
                            worker.start();
                            return null;
                        }
                        if ("transfer".equals(n)) {
                            return null;
                        }
                        throw SdRuntimeDiagnostics.unsupported("SailDroid PackageInstallerSession", method);
                    }
                });
        rec.binder.attachInterface(session, "android.content.pm.IPackageInstallerSession");
        return session;
    }

    private static final class InstallerHandler implements InvocationHandler {
        private final Binder binder = new Binder();

        @Override
        public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
            String n = method.getName();
            if ("asBinder".equals(n)) return binder;
            if ("toString".equals(n)) return "SdPackageInstaller";
            if ("hashCode".equals(n)) return System.identityHashCode(this);
            if ("equals".equals(n)) return proxy == args[0];

            if ("createSession".equals(n)) {
                PackageInstaller.SessionParams params = (PackageInstaller.SessionParams) args[0];
                String installerPkg = (String) args[1];
                int userId = (Integer) args[2];
                if (userId != Process.myUid() / 100000) {
                    throw new SecurityException("Cross-user PackageInstaller session unavailable");
                }
                int id = NEXT_SESSION_ID.getAndIncrement();
                File root = SdExternalIntents.installStagingDir();
                File sessionDir = new File(root, "session-" + id + "-" + Long.toHexString(System.nanoTime()));
                if (!sessionDir.mkdirs() && !sessionDir.isDirectory()) {
                    throw new IOException("Cannot create PackageInstaller staging directory");
                }
                sessionDir.setReadable(true, false);
                sessionDir.setExecutable(true, false);
                String label = params != null ? params.appLabel : null;
                SessionRecord rec = new SessionRecord(
                        id,
                        installerPkg != null ? installerPkg : SdApkPackage.NAME,
                        sessionDir,
                        label);
                synchronized (LOCK) {
                    SESSIONS.put(id, rec);
                }
                System.err.println("SDPACKAGE_INSTALLER=session_created|session=" + id + "|caller=" + rec.installerPackage);
                return id;
            }
            if ("openSession".equals(n)) {
                int id = (Integer) args[0];
                SessionRecord rec;
                synchronized (LOCK) {
                    rec = SESSIONS.get(id);
                }
                if (rec == null || rec.abandoned) {
                    throw new SecurityException("Unknown PackageInstaller session: " + id);
                }
                return createSessionProxy(rec);
            }
            if ("getSessionInfo".equals(n)) {
                int id = (Integer) args[0];
                synchronized (LOCK) {
                    SessionRecord rec = SESSIONS.get(id);
                    return rec == null ? null : rec.toSessionInfo();
                }
            }
            if ("getAllSessions".equals(n) || "getMySessions".equals(n)) {
                ArrayList<PackageInstaller.SessionInfo> list = new ArrayList<PackageInstaller.SessionInfo>();
                synchronized (LOCK) {
                    for (SessionRecord rec : SESSIONS.values()) {
                        if (!rec.abandoned) list.add(rec.toSessionInfo());
                    }
                }
                return new ParceledListSlice<PackageInstaller.SessionInfo>(list);
            }
            if ("abandonSession".equals(n)) {
                int id = (Integer) args[0];
                SessionRecord rec;
                synchronized (LOCK) {
                    rec = SESSIONS.remove(id);
                }
                if (rec != null) {
                    rec.abandoned = true;
                    deleteTree(rec.dir);
                }
                return null;
            }
            if ("updateSessionAppLabel".equals(n)) {
                int id = (Integer) args[0];
                String label = (String) args[1];
                synchronized (LOCK) {
                    SessionRecord rec = SESSIONS.get(id);
                    if (rec != null) rec.appLabel = label;
                }
                return null;
            }
            if ("updateSessionAppIcon".equals(n)
                    || "registerCallback".equals(n)
                    || "unregisterCallback".equals(n)
                    || "setPermissionsResult".equals(n)) {
                return null;
            }
            if ("uninstall".equals(n)) {
                System.err.println("SDPACKAGE_INSTALLER=uninstall_unsupported");
                return null;
            }
            throw SdRuntimeDiagnostics.unsupported("SailDroid PackageInstaller", method);
        }
    }
}
