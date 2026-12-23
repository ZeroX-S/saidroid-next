import android.Manifest;
import android.content.pm.PackageManager;
import android.hardware.biometrics.IBiometricPromptReceiver;
import android.hardware.fingerprint.Fingerprint;
import android.hardware.fingerprint.FingerprintManager;
import android.hardware.fingerprint.IFingerprintClientActiveCallback;
import android.hardware.fingerprint.IFingerprintService;
import android.hardware.fingerprint.IFingerprintServiceLockoutResetCallback;
import android.hardware.fingerprint.IFingerprintServiceReceiver;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.Process;
import android.os.RemoteException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/**
 * Android API 28 IFingerprintService backed by Sailfish OS sailfish-fpd
 * (org.sailfishos.fingerprint1).
 *
 * Security boundary: Sailfish OS does not expose Android Gatekeeper / TEE
 * HardwareAuthToken (HAT), so getAuthenticatorId() intentionally returns 0L
 * rather than fabricating hardware-backed Keystore authentication tokens.
 * Active Identify() sessions are automatically aborted when the app moves
 * to background so background processes can never silently hold the sensor.
 */
public final class SdFingerprintService extends IFingerprintService.Stub {
    public static final long DEVICE_ID = 1L;
    public static final int EVT_IDENTIFIED = 1;
    public static final int EVT_VERIFICATION_FAILED = 2;
    public static final int EVT_ACQUIRED = 3;
    public static final int EVT_ERROR = 4;
    public static final int EVT_STATE_CHANGED = 5;

    public interface FingerprintBackend {
        boolean isHardwareDetected();
        String[] getEnrolledNames();
        boolean authenticate(long sessionId);
        void cancel(long sessionId);
    }

    public interface PermissionChecker {
        boolean hasPermission(String permission);
    }

    private static final FingerprintBackend DEFAULT_BACKEND = new FingerprintBackend() {
        @Override public boolean isHardwareDetected() {
            try {
                return org.saildroid.host.HostApi.fingerprintHardwareDetected();
            } catch (Throwable ignored) {
                return false;
            }
        }

        @Override public String[] getEnrolledNames() {
            try {
                String[] names = org.saildroid.host.HostApi.fingerprintEnrolledNames();
                return names != null ? names : new String[0];
            } catch (Throwable ignored) {
                return new String[0];
            }
        }

        @Override public boolean authenticate(long sessionId) {
            try {
                return org.saildroid.host.HostApi.fingerprintAuthenticate(sessionId);
            } catch (Throwable ignored) {
                return false;
            }
        }

        @Override public void cancel(long sessionId) {
            try {
                org.saildroid.host.HostApi.fingerprintCancel(sessionId);
            } catch (Throwable ignored) {
            }
        }
    };

    private static final PermissionChecker DEFAULT_PERMS = new PermissionChecker() {
        @Override public boolean hasPermission(String permission) {
            try {
                return SdPackageManagerService.service().checkPermission(
                        permission, SdApkPackage.NAME, Process.myUid() / 100000)
                        == PackageManager.PERMISSION_GRANTED;
            } catch (Throwable ignored) {
                return false;
            }
        }
    };

    private static final SdFingerprintService INSTANCE = new SdFingerprintService();

    private final Object lock = new Object();
    private volatile FingerprintBackend backend = DEFAULT_BACKEND;
    private volatile PermissionChecker permissionChecker = DEFAULT_PERMS;
    private volatile boolean hostForeground = true;

    private long nextSessionId = 1L;
    private long activeSessionId = 0L;
    private IBinder activeToken;
    private IFingerprintServiceReceiver activeReceiver;
    private int activeGroupId;
    private String activePackage;
    private final List<IFingerprintClientActiveCallback> activeCallbacks =
            new ArrayList<IFingerprintClientActiveCallback>();

    private SdFingerprintService() {}

    public static IBinder binder() {
        return INSTANCE;
    }

    public static SdFingerprintService instance() {
        return INSTANCE;
    }

    public static boolean hasHardware() {
        try {
            return INSTANCE.backend.isHardwareDetected();
        } catch (Throwable ignored) {
            return false;
        }
    }

    public static boolean hasEnrolledFingerprintsQuiet() {
        try {
            if (!INSTANCE.backend.isHardwareDetected()) return false;
            String[] enrolled = INSTANCE.backend.getEnrolledNames();
            return enrolled != null && enrolled.length > 0;
        } catch (Throwable ignored) {
            return false;
        }
    }

    static void setBackendForTesting(FingerprintBackend replacement) {
        INSTANCE.abortActiveInternal(FingerprintManager.FINGERPRINT_ERROR_CANCELED, false);
        INSTANCE.backend = replacement != null ? replacement : DEFAULT_BACKEND;
    }

    static void setPermissionCheckerForTesting(PermissionChecker replacement) {
        INSTANCE.permissionChecker = replacement != null ? replacement : DEFAULT_PERMS;
    }

    public static void setHostForeground(boolean active) {
        INSTANCE.onHostVisibilityChanged(active);
    }

    public static void onNativeEvent(long sessionId, int eventType, int code, String detail) {
        INSTANCE.handleNativeEvent(sessionId, eventType, code, detail);
    }

    private void onHostVisibilityChanged(boolean active) {
        hostForeground = active;
        if (!active) {
            abortActiveInternal(FingerprintManager.FINGERPRINT_ERROR_CANCELED, true);
        }
    }

    private void enforceFingerprintPermission() {
        PermissionChecker pc = permissionChecker;
        if (pc.hasPermission(Manifest.permission.USE_FINGERPRINT)
                || pc.hasPermission(Manifest.permission.USE_BIOMETRIC)) {
            return;
        }
        throw new SecurityException(
                "Missing android.permission.USE_FINGERPRINT or android.permission.USE_BIOMETRIC");
    }

    private static int stableFingerId(String name, int index) {
        int hash = name != null ? (name.hashCode() & 0x7fffffff) : (index + 1);
        return hash == 0 ? (index + 1) : hash;
    }

    private List<Fingerprint> buildEnrolledList(int groupId) {
        String[] names = backend.getEnrolledNames();
        if (names == null || names.length == 0) {
            return Collections.emptyList();
        }
        List<Fingerprint> out = new ArrayList<Fingerprint>(names.length);
        for (int i = 0; i < names.length; i++) {
            String label = names[i];
            if (label == null || label.isEmpty()) label = "Finger " + (i + 1);
            out.add(new Fingerprint(label, groupId, stableFingerId(label, i), DEVICE_ID));
        }
        return out;
    }

    private void notifyClientActiveChanged(boolean active) {
        List<IFingerprintClientActiveCallback> snapshot;
        synchronized (lock) {
            if (activeCallbacks.isEmpty()) return;
            snapshot = new ArrayList<IFingerprintClientActiveCallback>(activeCallbacks);
        }
        for (IFingerprintClientActiveCallback cb : snapshot) {
            try {
                cb.onClientActiveChanged(active);
            } catch (Throwable dead) {
                synchronized (lock) {
                    activeCallbacks.remove(cb);
                }
            }
        }
    }

    private void abortActiveInternal(int errorCode, boolean callBackendCancel) {
        long cancelId = 0L;
        IFingerprintServiceReceiver recv = null;
        synchronized (lock) {
            if (activeSessionId == 0L) return;
            cancelId = activeSessionId;
            recv = activeReceiver;
            activeSessionId = 0L;
            activeToken = null;
            activeReceiver = null;
            activePackage = null;
        }
        if (callBackendCancel) {
            try {
                backend.cancel(cancelId);
            } catch (Throwable ignored) {
            }
        }
        notifyClientActiveChanged(false);
        if (recv != null && errorCode > 0) {
            try {
                recv.onError(DEVICE_ID, errorCode, 0);
            } catch (Throwable ignored) {
            }
        }
    }

    private void handleNativeEvent(long sessionId, int eventType, int code, String detail) {
        IFingerprintServiceReceiver recv;
        int groupId;
        boolean clearSession = false;
        int mappedError = 0;

        synchronized (lock) {
            if (activeSessionId == 0L || activeSessionId != sessionId) {
                return;
            }
            recv = activeReceiver;
            groupId = activeGroupId;
            if (eventType == EVT_IDENTIFIED) {
                clearSession = true;
            } else if (eventType == EVT_ERROR) {
                clearSession = true;
                mappedError = code > 0 ? code : FingerprintManager.FINGERPRINT_ERROR_HW_UNAVAILABLE;
            } else if (eventType == EVT_STATE_CHANGED) {
                if ("FPSTATE_UNINITIALIZED".equals(detail) || "FPSTATE_TERMINATING".equals(detail)) {
                    clearSession = true;
                    mappedError = FingerprintManager.FINGERPRINT_ERROR_HW_UNAVAILABLE;
                } else if ("FPSTATE_ABORTING".equals(detail)) {
                    clearSession = true;
                    mappedError = FingerprintManager.FINGERPRINT_ERROR_CANCELED;
                } else {
                    return;
                }
            }
            if (clearSession) {
                activeSessionId = 0L;
                activeToken = null;
                activeReceiver = null;
                activePackage = null;
            }
        }

        if (clearSession) {
            notifyClientActiveChanged(false);
        }
        if (recv == null) return;

        try {
            if (eventType == EVT_IDENTIFIED) {
                String label = (detail != null && !detail.isEmpty()) ? detail : "Finger 1";
                int fid = stableFingerId(label, 0);
                List<Fingerprint> enrolled = buildEnrolledList(groupId);
                Fingerprint matched = null;
                for (Fingerprint fp : enrolled) {
                    if (label.contentEquals(fp.getName())) {
                        matched = fp;
                        break;
                    }
                }
                if (matched == null) {
                    matched = new Fingerprint(label, groupId, fid, DEVICE_ID);
                }
                recv.onAuthenticationSucceeded(DEVICE_ID, matched, groupId);
            } else if (eventType == EVT_VERIFICATION_FAILED) {
                recv.onAuthenticationFailed(DEVICE_ID);
            } else if (eventType == EVT_ACQUIRED) {
                recv.onAcquired(DEVICE_ID, code, 0);
            } else if (eventType == EVT_ERROR || eventType == EVT_STATE_CHANGED) {
                recv.onError(DEVICE_ID, mappedError, 0);
            }
        } catch (Throwable ignored) {
        }
    }

    @Override
    public void authenticate(IBinder token, long opId, int groupId,
                             IFingerprintServiceReceiver receiver, int flags,
                             String opPackageName, Bundle bundle,
                             IBiometricPromptReceiver promptReceiver) throws RemoteException {
        enforceFingerprintPermission();
        if (receiver == null) return;
        if (!hostForeground) {
            receiver.onError(DEVICE_ID, FingerprintManager.FINGERPRINT_ERROR_CANCELED, 0);
            return;
        }
        if (!backend.isHardwareDetected()) {
            receiver.onError(DEVICE_ID, FingerprintManager.FINGERPRINT_ERROR_HW_UNAVAILABLE, 0);
            return;
        }
        String[] enrolled = backend.getEnrolledNames();
        if (enrolled == null || enrolled.length == 0) {
            receiver.onError(DEVICE_ID, FingerprintManager.FINGERPRINT_ERROR_NO_FINGERPRINTS, 0);
            return;
        }

        // Replace any earlier active session cleanly before starting a new one.
        abortActiveInternal(FingerprintManager.FINGERPRINT_ERROR_CANCELED, true);

        final long sessionId;
        synchronized (lock) {
            sessionId = nextSessionId++;
            activeSessionId = sessionId;
            activeToken = token;
            activeReceiver = receiver;
            activeGroupId = groupId;
            activePackage = opPackageName;
        }
        notifyClientActiveChanged(true);

        boolean started = false;
        try {
            started = backend.authenticate(sessionId);
        } catch (Throwable ignored) {
        }
        if (!started) {
            synchronized (lock) {
                if (activeSessionId == sessionId) {
                    activeSessionId = 0L;
                    activeToken = null;
                    activeReceiver = null;
                    activePackage = null;
                }
            }
            notifyClientActiveChanged(false);
            receiver.onError(DEVICE_ID, FingerprintManager.FINGERPRINT_ERROR_HW_UNAVAILABLE, 0);
        }
    }

    @Override
    public void cancelAuthentication(IBinder token, String opPackageName) throws RemoteException {
        enforceFingerprintPermission();
        boolean matches;
        synchronized (lock) {
            matches = activeSessionId != 0L && (token == null || activeToken == null || activeToken == token);
        }
        if (matches) {
            abortActiveInternal(FingerprintManager.FINGERPRINT_ERROR_CANCELED, true);
        }
    }

    @Override
    public void enroll(IBinder token, byte[] cryptoToken, int groupId,
                       IFingerprintServiceReceiver receiver, int flags,
                       String opPackageName) throws RemoteException {
        if (receiver != null) {
            receiver.onError(DEVICE_ID, FingerprintManager.FINGERPRINT_ERROR_HW_UNAVAILABLE, 0);
        }
    }

    @Override
    public void cancelEnrollment(IBinder token) throws RemoteException {}

    @Override
    public void remove(IBinder token, int fingerId, int groupId, int userId,
                       IFingerprintServiceReceiver receiver) throws RemoteException {
        if (receiver != null) {
            receiver.onError(DEVICE_ID, FingerprintManager.FINGERPRINT_ERROR_UNABLE_TO_REMOVE, 0);
        }
    }

    @Override
    public void rename(int fingerId, int groupId, String name) throws RemoteException {}

    @Override
    public List<Fingerprint> getEnrolledFingerprints(int groupId, String opPackageName) throws RemoteException {
        enforceFingerprintPermission();
        if (!backend.isHardwareDetected()) return Collections.emptyList();
        return buildEnrolledList(groupId);
    }

    @Override
    public boolean isHardwareDetected(long deviceId, String opPackageName) throws RemoteException {
        enforceFingerprintPermission();
        return backend.isHardwareDetected();
    }

    @Override
    public long preEnroll(IBinder token) throws RemoteException {
        return 0L;
    }

    @Override
    public int postEnroll(IBinder token) throws RemoteException {
        return 0;
    }

    @Override
    public boolean hasEnrolledFingerprints(int groupId, String opPackageName) throws RemoteException {
        enforceFingerprintPermission();
        if (!backend.isHardwareDetected()) return false;
        String[] enrolled = backend.getEnrolledNames();
        return enrolled != null && enrolled.length > 0;
    }

    @Override
    public long getAuthenticatorId(String opPackageName) throws RemoteException {
        // Honest security boundary: no Android TEE/Gatekeeper HardwareAuthToken.
        return 0L;
    }

    @Override
    public void resetTimeout(byte[] token) throws RemoteException {}

    @Override
    public void addLockoutResetCallback(IFingerprintServiceLockoutResetCallback callback) throws RemoteException {}

    @Override
    public void setActiveUser(int uid) throws RemoteException {}

    @Override
    public void enumerate(IBinder token, int userId, IFingerprintServiceReceiver receiver) throws RemoteException {
        if (receiver != null) {
            receiver.onEnumerated(DEVICE_ID, 0, userId, 0);
        }
    }

    @Override
    public boolean isClientActive() throws RemoteException {
        synchronized (lock) {
            return activeSessionId != 0L;
        }
    }

    @Override
    public void addClientActiveCallback(IFingerprintClientActiveCallback callback) throws RemoteException {
        if (callback == null) return;
        synchronized (lock) {
            if (!activeCallbacks.contains(callback)) activeCallbacks.add(callback);
        }
    }

    @Override
    public void removeClientActiveCallback(IFingerprintClientActiveCallback callback) throws RemoteException {
        if (callback == null) return;
        synchronized (lock) {
            activeCallbacks.remove(callback);
        }
    }
}
