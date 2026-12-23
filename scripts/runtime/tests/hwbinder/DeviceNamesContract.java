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
                    "Gyroscope Sensor", "Light Sensor", "Proximity Sensor", "Step Counter Sensor"};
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
        System.out.println("DEVICE_NAMES=PASS|inputs=2|sensors=7|vendor=Android");
    }
}
