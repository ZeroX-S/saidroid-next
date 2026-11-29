/** AudioTrack playback uses the host's PulseAudio output. */
public final class SdAudioTrack {
    private SdAudioTrack() {}

    private static native void nativeInstall();

    public static void install() {
        if (android.os.Build.VERSION.SDK_INT == 28) nativeInstall();
    }
}
