import android.os.Binder;
import android.os.IBinder;
import android.os.IDeviceIdentifiersPolicyService;

/** API 28 identifier access boundary for hosted ordinary applications. */
public final class SdDeviceIdentifiers extends IDeviceIdentifiersPolicyService.Stub {
    private static final SdDeviceIdentifiers INSTANCE = new SdDeviceIdentifiers();
    private SdDeviceIdentifiers() {}
    public static IBinder binder() { return INSTANCE; }
    private static String denied(String callingPackage) {
        int caller = Binder.getCallingUid();
        throw new SecurityException("getSerial: UID " + caller
                + " has no supported Android device-identifier access grant");
    }
    @Override public String getSerial() { return denied(null); }
    public String getSerialForPackage(String callingPackage) {
        return denied(callingPackage);
    }
}
