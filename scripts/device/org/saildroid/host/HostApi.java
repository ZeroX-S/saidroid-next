package org.saildroid.host;

/** Native host-session APIs. No shell parsing or runtime interpreter. */
public final class HostApi {
    static { System.load(System.getenv("ANDROID_ROOT")+"/lib/libsdhostapi.so"); }
    private HostApi(){}
    public static native void ready();
    public static native void releaseHeavy();
    public static native void setProcessFlag(String flag, boolean active);
    /** Blocks until the session's private Binder registry is ready. */
    public static native void awaitBroker();
    public static native String audioSnapshot();
    public static native long awaitAudioRouteChange(long generation, long timeoutMs);
    public static native int ringerMode();
    public static native boolean audioFocusAcquire(int usage);
    public static native void audioFocusRelease();
    public static native boolean setAudioEarpiece(boolean earpiece);
    public static native String networkSnapshot();
    public static native int wifiEnabledState();
    public static native String wifiConnectionInfo(boolean includeName);
    public static native String wifiScanResults();
    public static native int wifiSupportedFeatures();
    public static native void openApplication(String packageName);
    public static native void openExternalUrl(String url);
    public static native void openHostSettings(String page);
    public static native void openInstaller(String apkPath);
    public static native void notifyPackageChanged(String packageName, String action, boolean replacing);
    public static native int forceStopPackage(String packageName);
    public static native void updateMediaSession(String packageName, String appName,
            String title, String artist, String album, int playbackState,
            long durationUs, long positionUs, long actionsMask, String artUrl);
    public static native void startService(String packageName,String service,String process);
    public static native void startActivityProcess(String packageName,String activity,String process);
    public static native void startProviderProcess(String packageName,String provider,String process);
    public static native void startReceiverProcess(String packageName,String receiver,String process);
    public static native void activateSelf();
    public static native String state(String packageName);
    public static native String mceString(String method);
    public static native String thermalState();
    public static native boolean mceBoolean(String method);
    public static native int acquireWakeLock(String sessionId, boolean screen, boolean renewing);
    public static native void releaseWakeLock(String sessionId, boolean cancelScreenPause);
    public static native void clipboardPut(long seq, String originPackage, String text, String html);
    public static native String[] clipboardGet();
    public static native void clipboardPutMedia(long seq, String originPackage, String mime, byte[] data);
    public static native Object[] clipboardGetMedia();
    public static native int reclaimMemory(int targetFreeMb);
    public static native String kernelCaps();
    public static native String getApiPolicy();
    public static native String setGlobalApiPolicy(String mode, int api);
    public static native String setAppApiOverride(String packageName, String modeOrApi);
    public static native String controlRuntimeSlot(String slotId, String action);
    public static native String containerControl(String slotId, String requestJson);
    public static native boolean notificationsAvailable();
    public static native int postNotification(String packageName, String key, String tag,
            int androidId, String appName, String title, String body, String iconPath,
            String channelId, int priority, int progress, int progressMax, boolean ongoing);
    public static native void cancelNotification(String packageName, String key);
    public static native void cancelAllNotifications(String packageName);
    public static native String startCrossAppIntent(String callerPackage, String targetPackage,
            String targetClass, String intentJson, String requestToken);
    public static native String fetchCrossAppPayload(String token);
    public static native boolean deliverCrossAppResult(String token, int resultCode, String resultJson);
    public static native boolean shareToHost(String title, String mimeType, String text, String filesJson);
    public static native boolean notifyMediaFile(String filePath);
    public static native boolean locationAvailable();
    public static native double[] locationGetPosition(boolean fine);
    public static native void locationRelease();
    public static native String[] sensorsAvailable();
    public static native String bluetoothSnapshot();
    public static native boolean ngfAvailable();
    public static native int ngfPlay(String eventName, int durationMs);
    public static native void ngfStop(int eventId);
    public static native int hostColorScheme();
    public static native String telephonySnapshot();
    public static native boolean fingerprintHardwareDetected();
    public static native String[] fingerprintEnrolledNames();
    public static native boolean fingerprintAuthenticate(long sessionId);
    public static native void fingerprintCancel(long sessionId);
}
