#!/usr/bin/env python3
"""Verify M5 Sailfish OS hardware service bridges (Geoclue, NGFD, BlueZ, sensorfw)."""
import argparse
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile


PROBE = r'''
import android.Manifest;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.IBluetooth;
import android.bluetooth.IBluetoothManager;
import android.location.Criteria;
import android.location.ILocationListener;
import android.location.ILocationManager;
import android.location.Location;
import android.location.LocationManager;
import android.location.LocationRequest;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.IVibratorService;
import android.os.VibrationEffect;
import com.android.internal.location.ProviderProperties;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

public final class HardwareBridgesProbe {
    private static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Exception {
        testLocation();
        testVibrator();
        testBluetooth();
        testSensors();
        System.out.println("HARDWARE_BRIDGES=PASS|geoclue=true|ngfd=true|bluez=true|sensorfw=true");
    }

    private static void testLocation() throws Exception {
        ILocationManager loc = ILocationManager.Stub.asInterface(SdLocationManager.binder());
        require(loc.getAllProviders().isEmpty(), "Default providers should be empty without host Geoclue");
        require(!loc.isProviderEnabledForUser(LocationManager.GPS_PROVIDER, 0), "GPS disabled without host");

        final AtomicInteger polls = new AtomicInteger(0);
        SdLocationManager.setMinPollIntervalForTesting(25L);
        SdLocationManager.setBackendForTesting(new SdLocationManager.LocationBackend() {
            @Override public boolean available() { return true; }
            @Override public double[] getPosition(boolean fine) {
                polls.incrementAndGet();
                return new double[]{7.0, 1700000000.0, 31.2304, 121.4737, 12.5, fine ? 8.0 : 45.0};
            }
        });

        try {
            List<String> all = loc.getAllProviders();
            require(all.contains(LocationManager.GPS_PROVIDER)
                    && all.contains(LocationManager.NETWORK_PROVIDER)
                    && all.contains(LocationManager.PASSIVE_PROVIDER), "Missing providers: " + all);
            require(loc.isProviderEnabledForUser(LocationManager.GPS_PROVIDER, 0), "GPS enabled");
            require(loc.isLocationEnabledForUser(0), "Location enabled");

            ProviderProperties gpsProps = loc.getProviderProperties(LocationManager.GPS_PROVIDER);
            require(gpsProps != null && gpsProps.mRequiresSatellite, "GPS properties mismatch");
            Criteria fineCriteria = new Criteria();
            fineCriteria.setAccuracy(Criteria.ACCURACY_FINE);
            require(LocationManager.GPS_PROVIDER.equals(loc.getBestProvider(fineCriteria, true)), "Best provider GPS");

            // Permission gate check
            SdLocationManager.setPermissionCheckerForTesting(new SdLocationManager.PermissionChecker() {
                @Override public boolean hasPermission(String p) { return false; }
            });
            try {
                loc.getLastLocation(null, "com.example.map");
                throw new AssertionError("Expected SecurityException without location permission");
            } catch (SecurityException expected) { }

            // Grant fine location and verify fix
            SdLocationManager.setPermissionCheckerForTesting(new SdLocationManager.PermissionChecker() {
                @Override public boolean hasPermission(String p) {
                    return Manifest.permission.ACCESS_FINE_LOCATION.equals(p);
                }
            });
            Location fix = loc.getLastLocation(null, "com.example.map");
            require(fix != null, "Expected non-null location fix");
            require(Math.abs(fix.getLatitude() - 31.2304) < 1e-4, "Lat mismatch: " + fix.getLatitude());
            require(Math.abs(fix.getLongitude() - 121.4737) < 1e-4, "Lon mismatch: " + fix.getLongitude());
            require(Math.abs(fix.getAltitude() - 12.5) < 1e-2, "Alt mismatch: " + fix.getAltitude());
            require(Math.abs(fix.getAccuracy() - 8.0f) < 0.1f, "Acc mismatch: " + fix.getAccuracy());

            // Live listener delivery + background pause
            final CountDownLatch first = new CountDownLatch(1);
            final AtomicInteger received = new AtomicInteger(0);
            final AtomicReference<Location> lastDelivered = new AtomicReference<Location>();
            ILocationListener listener = new ILocationListener.Stub() {
                @Override public void onLocationChanged(Location l) {
                    lastDelivered.set(l);
                    received.incrementAndGet();
                    first.countDown();
                }
                @Override public void onStatusChanged(String provider, int status, Bundle extras) {}
                @Override public void onProviderEnabled(String provider) {}
                @Override public void onProviderDisabled(String provider) {}
            };
            LocationRequest req = LocationRequest.createFromDeprecatedProvider(
                    LocationManager.GPS_PROVIDER, 30L, 0f, false);
            loc.requestLocationUpdates(req, listener, null, "com.example.map");
            require(first.await(2, TimeUnit.SECONDS), "Location listener did not receive update");
            require(lastDelivered.get() != null && LocationManager.GPS_PROVIDER.equals(lastDelivered.get().getProvider()),
                    "Delivered provider mismatch");

            // Background pause stops polling
            SdLocationManager.setHostForeground(false);
            Thread.sleep(70L);
            int pausedCount = received.get();
            Thread.sleep(120L);
            require(received.get() == pausedCount, "Background poller did not pause");

            // Foreground resumes polling
            SdLocationManager.setHostForeground(true);
            long deadline = System.currentTimeMillis() + 1500L;
            while (received.get() <= pausedCount && System.currentTimeMillis() < deadline) {
                Thread.sleep(25L);
            }
            require(received.get() > pausedCount, "Foreground poller did not resume");
            loc.removeUpdates(listener, null, "com.example.map");
        } finally {
            SdLocationManager.setHostForeground(true);
            SdLocationManager.setPermissionCheckerForTesting(null);
            SdLocationManager.setBackendForTesting(null);
        }
    }

    private static void testVibrator() throws Exception {
        IVibratorService vib = IVibratorService.Stub.asInterface(SdVibratorService.binder());
        require(!vib.hasVibrator(), "Default vibrator should be unavailable without host NGFD");
        require(!SdVibratorService.performHapticFeedback(0), "Haptics should be false without host NGFD");

        final List<String> events = new ArrayList<String>();
        final List<Integer> stopped = new ArrayList<Integer>();
        final AtomicInteger nextId = new AtomicInteger(40);
        SdVibratorService.setBackendForTesting(new SdVibratorService.VibratorBackend() {
            @Override public boolean available() { return true; }
            @Override public int play(String eventName, int durationMs) {
                events.add(eventName + ":" + durationMs);
                return nextId.incrementAndGet();
            }
            @Override public void stop(int eventId) {
                stopped.add(Integer.valueOf(eventId));
            }
        });

        try {
            require(vib.hasVibrator(), "Vibrator should be available");
            require(!vib.hasAmplitudeControl(), "NGFD amplitude control should be false");

            Binder token = new Binder();
            vib.vibrate(10000, "com.example.app", VibrationEffect.createOneShot(120L, -1), 0, token);
            require(events.equals(Arrays.asList("short_vibra:120")), "Unexpected oneShot event: " + events);
            vib.cancelVibrate(token);
            require(stopped.equals(Arrays.asList(Integer.valueOf(41))), "Unexpected cancel stop: " + stopped);

            require(SdVibratorService.performHapticFeedback(0), "LONG_PRESS haptic failed");
            require(SdVibratorService.performHapticFeedback(1), "VIRTUAL_KEY haptic failed");
            require(SdVibratorService.performHapticFeedback(6), "CONTEXT_CLICK haptic failed");
            require(events.get(1).equals("short_vibra:35"), "LONG_PRESS mapping: " + events.get(1));
            require(events.get(2).equals("touch_weak:18"), "VIRTUAL_KEY mapping: " + events.get(2));
            require(events.get(3).equals("pulldown_highlight:15"), "CONTEXT_CLICK mapping: " + events.get(3));
        } finally {
            SdVibratorService.setBackendForTesting(null);
        }
    }

    private static void testBluetooth() throws Exception {
        IBluetoothManager mgr = IBluetoothManager.Stub.asInterface(SdBluetoothService.binder());
        require(!mgr.isEnabled(), "Default BT should be disabled without host BlueZ");

        SdBluetoothService.setBackendForTesting(new SdBluetoothService.BluetoothBackend() {
            @Override public String snapshotJson() {
                return "{\"available\":true,\"powered\":true,\"discovering\":false,"
                        + "\"address\":\"AA:BB:CC:DD:EE:FF\",\"name\":\"Pixel3a-SFOS\","
                        + "\"devices\":["
                        + "{\"address\":\"11:22:33:44:55:66\",\"name\":\"WH-1000XM5\",\"paired\":true,\"connected\":true,\"deviceClass\":2360324},"
                        + "{\"address\":\"66:55:44:33:22:11\",\"name\":\"Beacon\",\"paired\":false,\"connected\":false,\"deviceClass\":0}"
                        + "]}";
            }
        });

        try {
            require(mgr.isEnabled(), "BT manager should report enabled");
            require(mgr.getState() == BluetoothAdapter.STATE_ON, "BT state should be ON");
            require("02:00:00:00:00:00".equals(mgr.getAddress()), "BT address mismatch: expected API 28 placeholder MAC");
            require("Pixel3a-SFOS".equals(mgr.getName()), "BT name mismatch");

            IBluetooth adapter = mgr.registerAdapter(null);
            require(adapter != null, "registerAdapter returned null");
            require(adapter.isEnabled(), "IBluetooth isEnabled");
            BluetoothDevice[] bonded = adapter.getBondedDevices();
            require(bonded != null && bonded.length == 1, "Expected 1 bonded device");
            require("11:22:33:44:55:66".equals(bonded[0].getAddress()), "Bonded address mismatch");
            require("WH-1000XM5".equals(adapter.getRemoteName(bonded[0])), "Remote name mismatch");
            require(adapter.getBondState(bonded[0]) == BluetoothDevice.BOND_BONDED, "Bond state mismatch");
            require(adapter.getConnectionState(bonded[0]) == BluetoothAdapter.STATE_CONNECTED, "Connection state mismatch");
            require(adapter.getProfileConnectionState(2) == BluetoothAdapter.STATE_CONNECTED, "A2DP profile connected");
            require(SdBluetoothService.summaryStatus().contains("配对 1 / 已连 1"), "Summary status mismatch");
        } finally {
            SdBluetoothService.setBackendForTesting(null);
        }
    }

    private static void testSensors() {
        require(SdSensorService.availableHostSensors().isEmpty(), "Default sensors empty without host sensorfw");
        SdSensorService.setBackendForTesting(new SdSensorService.SensorBackend() {
            @Override public String[] availablePlugins() {
                return new String[]{"accelerometeradaptor", "gyroscopeadaptor", "alsadaptor"};
            }
        });
        try {
            List<String> plugins = SdSensorService.availableHostSensors();
            require(plugins.equals(Arrays.asList("accelerometeradaptor", "gyroscopeadaptor", "alsadaptor")),
                    "Sensor plugins mismatch: " + plugins);
        } finally {
            SdSensorService.setBackendForTesting(null);
        }
    }
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', type=Path, required=True)
    parser.add_argument('--classes', type=Path, required=True, action='append')
    args = parser.parse_args()

    spec = importlib.util.spec_from_file_location('fixture', Path(__file__).with_name('check-text-services.py'))
    fixture = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fixture)

    with tempfile.TemporaryDirectory(prefix='saildroid-hw-bridges-') as tmp:
        work = Path(tmp)
        stubs = work / 'stubs'
        (stubs / 'android/os').mkdir(parents=True)
        (stubs / 'android/os/Binder.java').write_text(
            fixture.BINDER.replace(
                'public void linkToDeath(DeathRecipient recipient, int flags)',
                'public void linkToDeath(DeathRecipient recipient, int flags) throws RemoteException',
            ).replace(
                '\n}\n',
                '\n    public static int getCallingUid() { return 10000; }\n'
                '    public static int getCallingPid() { return 1234; }\n}\n',
            ),
            encoding='utf-8',
        )
        (stubs / 'android/os/Process.java').write_text(
            'package android.os;\n'
            'public class Process { public static int myUid() { return 10000; } public static int myPid() { return 1234; } }\n',
            encoding='utf-8',
        )
        (stubs / 'android/os/SystemClock.java').write_text(
            'package android.os;\n'
            'public class SystemClock {\n'
            '    public static long elapsedRealtime() { return System.nanoTime() / 1000000L; }\n'
            '    public static long elapsedRealtimeNanos() { return System.nanoTime(); }\n'
            '    public static long uptimeMillis() { return elapsedRealtime(); }\n'
            '}\n',
            encoding='utf-8',
        )
        probe_src = work / 'HardwareBridgesProbe.java'
        probe_src.write_text(PROBE, encoding='utf-8')
        out = work / 'out'
        out.mkdir()
        cp = os.pathsep.join(map(str, [*args.classes, args.framework]))
        subprocess.run([
            'javac', '--release', '8', '-encoding', 'UTF-8', '-nowarn',
            '-classpath', cp, '-d', str(out),
            *[str(p) for p in sorted(stubs.rglob('*.java'))],
            str(probe_src),
        ], check=True)
        subprocess.run([
            'java', '-classpath', str(out) + os.pathsep + cp,
            'HardwareBridgesProbe',
        ], check=True, timeout=30)


if __name__ == '__main__':
    main()
