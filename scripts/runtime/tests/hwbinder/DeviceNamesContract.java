import android.view.InputDevice;
import android.view.KeyCharacterMap;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.List;

/** Exercise the packaged input service and API 28 Sensor::flatten strings. */
public final class DeviceNamesContract {
    private static void expect(String actual, String expected) {
        if (!expected.equals(actual)) throw new AssertionError(actual + " != " + expected);
    }

    private static String string8(ByteBuffer data) {
        byte[] bytes = new byte[data.getInt()];
        data.get(bytes);
        data.position((data.position() + 3) & ~3);
        return new String(bytes, StandardCharsets.UTF_8);
    }

    private static Object field(Object devices, String name) throws Exception {
        Field f = devices.getClass().getDeclaredField(name);
        f.setAccessible(true);
        return f.get(devices);
    }

    public static void main(String[] args) throws Exception {
        Method set = SdSensorService.class.getDeclaredMethod("setBackendForTesting", SdSensorService.SensorBackend.class);
        set.setAccessible(true);
        Method write = SdSensorService.class.getDeclaredMethod("flattenedSensor",
                SdSensorService.HostSensorDescriptor.class);
        write.setAccessible(true);
        SdSensorService.SensorBackend backend = () -> new String[]{"accelerometer", "magnetometer",
                "orientation", "gyroscope", "als", "proximity", "stepcounter"};
        set.invoke(null, backend);
        try {
            String[] names = {"Accelerometer Sensor", "Magnetometer Sensor", "Orientation Sensor",
                    "Gyroscope Sensor", "Light Sensor", "Proximity Sensor", "Step Counter Sensor",
                    "Gravity Sensor"};
            List<SdSensorService.HostSensorDescriptor> sensors = SdSensorService.advertisedSensors();
            if (sensors.size() != names.length) throw new AssertionError("sensor inventory");
            for (int i = 0; i < names.length; ++i) {
                byte[] raw = (byte[])write.invoke(null, sensors.get(i));
                ByteBuffer bytes = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN);
                expect(string8(bytes), names[i]);
                expect(string8(bytes), "Android");
            }
        } finally {
            set.invoke(null, new Object[]{null});
        }
        // Native Parcel cleanup requires a kernel Binder driver. Construct the
        // production descriptors without a keyboard map in this driverless VM.
        Class<?> type = Class.forName("SdInputManager$Devices");
        java.lang.reflect.Constructor<?> ctor = type.getDeclaredConstructor(KeyCharacterMap.class);
        ctor.setAccessible(true);
        Object devices = ctor.newInstance(new Object[]{null});
        expect((String)field(devices, "DESCRIPTION"), "Android input devices");
        InputDevice keyboard = (InputDevice)field(devices, "keyboard");
        expect(keyboard.getName(), "Virtual");
        expect(keyboard.getDescriptor(), "virtual-keyboard");
        InputDevice touch = (InputDevice)field(devices, "touch");
        expect(touch.getName(), "touchscreen");
        expect(touch.getDescriptor(), "touchscreen-0");
        verifyAospBinderStubs();
        System.out.println("DEVICE_NAMES=PASS|inputs=2|sensors=8|vendor=Android");
    }

    private static boolean hasKernelBinderDriver() {
        try {
            android.system.StructStat st = android.system.Os.stat("/dev/binder");
            return st != null && android.system.OsConstants.S_ISCHR(st.st_mode)
                    && android.system.Os.access("/dev/binder",
                            android.system.OsConstants.R_OK | android.system.OsConstants.W_OK);
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static void verifyAospBinderStubs() throws Exception {
        boolean hasDriver = hasKernelBinderDriver();
        android.os.IBinder pmBinder = SdPackageManagerService.binder();
        android.content.pm.IPackageManager pmIface = SdPackageManagerService.service();
        if (java.lang.reflect.Proxy.isProxyClass(pmIface.getClass())) {
            throw new AssertionError("ART IPackageManager exposed dynamic Proxy");
        }
        expect(pmBinder.getInterfaceDescriptor(), "android.content.pm.IPackageManager");
        expect(pmIface.getClass().getName(),
                hasDriver ? "android.content.pm.IPackageManager$Stub$Proxy"
                        : "SdPackageManagerService$PackageManagerStub");
        if (pmIface.asBinder() != pmBinder) {
            throw new AssertionError("ART IPackageManager asBinder mismatch");
        }
        android.content.pm.PackageInfo apiPi =
                pmIface.getPackageInfo("android", android.content.pm.PackageManager.GET_SIGNATURES, 0);
        if (apiPi == null || apiPi.signatures == null || apiPi.signatures.length == 0) {
            throw new AssertionError("ART getPackageInfo(android) missing signatures");
        }
        byte[] rawCert = apiPi.signatures[0].toByteArray();
        byte[] shaCert = java.security.MessageDigest.getInstance("SHA-256").digest(rawCert);
        if (!pmIface.hasSigningCertificate("android", rawCert, android.content.pm.PackageManager.CERT_INPUT_RAW_X509)
                || !pmIface.hasSigningCertificate("android", shaCert, android.content.pm.PackageManager.CERT_INPUT_SHA256)) {
            throw new AssertionError("ART hasSigningCertificate check failed");
        }

        android.os.IBinder locBinder = SdLocationManager.binder();
        android.location.ILocationManager locIface =
                android.location.ILocationManager.Stub.asInterface(locBinder);
        if (java.lang.reflect.Proxy.isProxyClass(locIface.getClass())) {
            throw new AssertionError("ART ILocationManager exposed dynamic Proxy");
        }
        expect(locBinder.getInterfaceDescriptor(), "android.location.ILocationManager");
        expect(locIface.getClass().getName(),
                hasDriver ? "android.location.ILocationManager$Stub$Proxy"
                        : "SdLocationManager$LocationManagerStub");
        if (locIface.getAllProviders() == null) {
            throw new AssertionError("ART ILocationManager.getAllProviders returned null");
        }

        if (hasDriver) {
            Field txGetPkg = android.content.pm.IPackageManager.Stub.class.getDeclaredField("TRANSACTION_getPackageInfo");
            txGetPkg.setAccessible(true);
            android.os.Parcel data = android.os.Parcel.obtain();
            android.os.Parcel reply = android.os.Parcel.obtain();
            try {
                data.writeInterfaceToken("android.content.pm.IPackageManager");
                data.writeString("android");
                data.writeInt(android.content.pm.PackageManager.GET_SIGNATURES);
                data.writeInt(0);
                if (!pmBinder.transact(txGetPkg.getInt(null), data, reply, 0)) {
                    throw new AssertionError("raw IPackageManager.transact returned false");
                }
                reply.readException();
                if (reply.readInt() == 0) {
                    throw new AssertionError("raw IPackageManager.transact returned null PackageInfo");
                }
                android.content.pm.PackageInfo rawPi = android.content.pm.PackageInfo.CREATOR.createFromParcel(reply);
                expect(rawPi.packageName, "android");
                if (rawPi.signatures == null || !java.util.Arrays.equals(rawPi.signatures, apiPi.signatures)) {
                    throw new AssertionError("raw Binder vs Java PackageInfo signature mismatch");
                }
            } finally {
                reply.recycle();
                data.recycle();
            }
        }
    }
}
