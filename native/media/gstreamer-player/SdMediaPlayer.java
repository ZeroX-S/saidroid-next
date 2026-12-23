/** Process-private Android MediaPlayer backend. No Android media-server dependency. */
public final class SdMediaPlayer {
    private static boolean installed;
    private static native void nativeInstall();
    public static synchronized void installBackend() {
        if (installed) return;
        try { Class.forName("android.media.MediaDrm", true, null); } catch (Throwable ignored) {}
        try { Class.forName("android.media.MediaCrypto", true, null); } catch (Throwable ignored) {}
        System.load(System.getenv("ANDROID_ROOT")+"/lib/libsdmediaplayer-host.so");
        nativeInstall();
        installed = true;
    }
    public static void install() {
        installBackend();
        SdCamera.install();SdSurfaceViews.install();
    }
}
