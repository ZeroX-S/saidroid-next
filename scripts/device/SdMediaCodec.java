/** Live runtime-probed hardware/software MediaCodec bridge backed by Sailfish GStreamer (gst-droid -> v4l2 -> software). */
public final class SdMediaCodec {
    private static volatile boolean loaded;

    private SdMediaCodec() {}

    private static native String nativeProbeSummary();

    private static synchronized void ensureLoaded() {
        if (loaded) return;
        String root = System.getenv("ANDROID_ROOT");
        if (root != null && !root.isEmpty()) {
            System.load(root + "/lib/libsdmediaplayer-host.so");
            loaded = true;
        }
    }

    public static String probeSummary() {
        try {
            ensureLoaded();
            if (!loaded) return "";
            String out = nativeProbeSummary();
            return out != null ? out : "";
        } catch (Throwable ignored) {
            return "";
        }
    }
}
