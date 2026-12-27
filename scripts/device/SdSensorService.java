import android.os.*;
import android.system.*;
import java.io.*;
import java.util.*;

/** API 28 native sensor protocol + Sailfish OS sensorfw (com.nokia.SensorService) probe bridge. */
public final class SdSensorService extends Binder {
    public interface SensorBackend {
        String[] availablePlugins();
    }

    private static final String SERVER="android.gui.SensorServer",EVENT="android.gui.SensorEventConnection";
    private static final long PROBE_TTL_NS=10_000_000_000L;
    private static final SensorBackend DEFAULT_BACKEND=new SensorBackend(){
        @Override public String[] availablePlugins(){
            try{
                Class<?> hostApi=Class.forName("org.saildroid.host.HostApi");
                Object res=hostApi.getMethod("sensorsAvailable").invoke(null);
                if(res instanceof String[])return (String[])res;
            }catch(Throwable ignored){}
            return new String[0];
        }
    };
    private static volatile SensorBackend sensorBackend=DEFAULT_BACKEND;
    private static volatile List<String> cachedPlugins;
    private static volatile long cachedPluginsAtNs;

    private final SdBinderRegistry registry;
    private final HashSet<Connection> connections=new HashSet<Connection>();
    SdSensorService(SdBinderRegistry registry){this.registry=registry;attachInterface(null,SERVER);}

    static void setBackendForTesting(SensorBackend backend){
        sensorBackend=backend==null?DEFAULT_BACKEND:backend;
        cachedPlugins=null;
        cachedPluginsAtNs=0L;
    }

    /** Returns live Sailfish OS sensorfw plugin inventory (e.g. accelerometeradaptor, gyroscopeadaptor). */
    public static List<String> availableHostSensors(){
        long now=System.nanoTime();
        List<String> cached=cachedPlugins;
        if(cached!=null&&(now-cachedPluginsAtNs)<PROBE_TTL_NS)return cached;
        String[] raw=sensorBackend.availablePlugins();
        List<String> out=new ArrayList<String>();
        if(raw!=null){
            for(String item:raw){
                if(item!=null&&!item.isEmpty())out.add(item);
            }
        }
        List<String> unmodifiable=Collections.unmodifiableList(out);
        cachedPlugins=unmodifiable;
        cachedPluginsAtNs=now;
        return unmodifiable;
    }

    public static final class HostSensorDescriptor {
        public final int handle;
        public final int type;
        public final String name;
        public final String stringType;
        public final float maxRange;
        public final float resolution;
        public final float powerMa;
        public final int minDelayUs;
        public final int maxDelayUs;
        public final int flags;

        HostSensorDescriptor(int handle, int type, String name, String stringType,
                             float maxRange, float resolution, float powerMa,
                             int minDelayUs, int maxDelayUs, int flags) {
            this.handle = handle;
            this.type = type;
            this.name = name;
            this.stringType = stringType;
            this.maxRange = maxRange;
            this.resolution = resolution;
            this.powerMa = powerMa;
            this.minDelayUs = minDelayUs;
            this.maxDelayUs = maxDelayUs;
            this.flags = flags;
        }
    }

    /** Map live Sailfish OS sensorfw plugin inventory to Android API 28 Sensor descriptors. */
    public static List<HostSensorDescriptor> advertisedSensors() {
        List<String> plugins = availableHostSensors();
        if (plugins.isEmpty()) return Collections.emptyList();
        List<HostSensorDescriptor> list = new ArrayList<HostSensorDescriptor>();
        boolean hasAccel = false;
        for (String raw : plugins) {
            String p = raw.toLowerCase(Locale.US);
            if (p.contains("accelerometer")) {
                hasAccel = true;
                list.add(new HostSensorDescriptor(1, 1, "Accelerometer Sensor", "android.sensor.accelerometer",
                        39.24f, 0.001f, 0.25f, 10000, 1000000, 0));
            } else if (p.contains("magnetometer")) {
                list.add(new HostSensorDescriptor(2, 2, "Magnetometer Sensor", "android.sensor.magnetic_field",
                        4900.0f, 0.1f, 0.5f, 20000, 1000000, 0));
            } else if (p.contains("gyroscope")) {
                list.add(new HostSensorDescriptor(4, 4, "Gyroscope Sensor", "android.sensor.gyroscope",
                        34.906f, 0.001f, 0.6f, 10000, 1000000, 0));
            } else if (p.contains("als") || p.contains("light")) {
                list.add(new HostSensorDescriptor(5, 5, "Light Sensor", "android.sensor.light",
                        65535.0f, 1.0f, 0.1f, 0, 0, 2 /* REPORTING_MODE_ON_CHANGE */));
            } else if (p.contains("proximity")) {
                list.add(new HostSensorDescriptor(8, 8, "Proximity Sensor", "android.sensor.proximity",
                        5.0f, 5.0f, 0.2f, 0, 0, 3 /* WAKE_UP | ON_CHANGE */));
            } else if (p.contains("orientation")) {
                list.add(new HostSensorDescriptor(3, 3, "Orientation Sensor", "android.sensor.orientation",
                        360.0f, 0.1f, 0.5f, 20000, 1000000, 0));
            } else if (p.contains("stepcounter")) {
                list.add(new HostSensorDescriptor(19, 19, "Step Counter Sensor", "android.sensor.step_counter",
                        1000000.0f, 1.0f, 0.1f, 0, 0, 2 /* ON_CHANGE */));
            }
        }
        if (hasAccel) {
            list.add(new HostSensorDescriptor(9, 9, "Gravity Sensor", "android.sensor.gravity",
                    19.6133f, 0.001f, 0.25f, 10000, 1000000, 0));
        }
        return Collections.unmodifiableList(list);
    }

    private static void putIntLE(ByteArrayOutputStream out, int v) {
        out.write(v & 0xff);
        out.write((v >>> 8) & 0xff);
        out.write((v >>> 16) & 0xff);
        out.write((v >>> 24) & 0xff);
    }

    private static void putFloatLE(ByteArrayOutputStream out, float f) {
        putIntLE(out, Float.floatToRawIntBits(f));
    }

    private static void flattenString8(ByteArrayOutputStream out, String s) {
        byte[] bytes = s == null ? new byte[0] : s.getBytes(java.nio.charset.StandardCharsets.UTF_8);
        putIntLE(out, bytes.length);
        out.write(bytes, 0, bytes.length);
        int pad = (4 - (bytes.length & 3)) & 3;
        for (int i = 0; i < pad; i++) out.write(0);
    }

    private static byte[] flattenedSensor(HostSensorDescriptor s) {
        ByteArrayOutputStream buf = new ByteArrayOutputStream(192);
        flattenString8(buf, s.name);
        flattenString8(buf, "Android");
        putIntLE(buf, 1); // mVersion
        putIntLE(buf, s.handle);
        putIntLE(buf, s.type);
        putFloatLE(buf, 0.0f); // mMinValue
        putFloatLE(buf, s.maxRange);
        putFloatLE(buf, s.resolution);
        putFloatLE(buf, s.powerMa);
        putIntLE(buf, s.minDelayUs);
        putIntLE(buf, 0); // mFifoReservedEventCount
        putIntLE(buf, 0); // mFifoMaxEventCount
        flattenString8(buf, s.stringType);
        flattenString8(buf, ""); // mRequiredPermission
        // API 28 Sensor::unflatten expects a 29-byte unaligned tail after mRequiredPermission:
        // u8 runtimeOp (0), i32 appOp (-1), i32 maxDelayUs, u32 flags, u8 uuid[16].
        buf.write(0);
        putIntLE(buf, -1);
        putIntLE(buf, s.maxDelayUs);
        putIntLE(buf, s.flags);
        for (int i = 0; i < 16; i++) buf.write(0);
        return buf.toByteArray();
    }

    private static void writeFlattenedSensor(Parcel reply, HostSensorDescriptor s) {
        // Parcel::write(LightFlattenable) writes byte size followed by 4-byte-aligned payload.
        reply.writeByteArray(flattenedSensor(s));
    }

    private static boolean hasAdvertisedHandle(int handle) {
        for (HostSensorDescriptor s : advertisedSensors()) {
            if (s.handle == handle) return true;
        }
        return false;
    }

    private static void checkUid(){if(Binder.getCallingUid()!=android.os.Process.myUid())throw new SecurityException("Sensor caller UID differs");}
    private static void skipString8(Parcel data){
        int length=data.readInt();long end=(long)data.dataPosition()+(((long)length+1+3)&~3L);
        if(length<0||length>65536||end>data.dataSize())throw new IllegalArgumentException("Invalid native sensor package name");
        data.setDataPosition((int)end);
    }
    @Override protected boolean onTransact(int code,Parcel data,Parcel reply,int flags)throws RemoteException{
        if(code==INTERFACE_TRANSACTION){reply.writeString(SERVER);return true;}
        if(code<1||code>6)return super.onTransact(code,data,reply,flags);
        checkUid();data.enforceInterface(SERVER);
        // These native interfaces use raw replies, without a Java exception header.
        if(code==1){
            data.readString();
            List<HostSensorDescriptor> sensors=advertisedSensors();
            reply.writeInt(sensors.size());
            for(HostSensorDescriptor s:sensors){
                writeFlattenedSensor(reply,s);
            }
            return true;
        }
        if(code==4){data.readString();reply.writeInt(0);return true;}
        if(code==2){
            skipString8(data);int mode=data.readInt();data.readString();
            IBinder endpoint=registry.endpointForPid(Binder.getCallingPid());
            if(mode!=0||endpoint==null){reply.writeStrongBinder(null);return true;}
            Connection connection;
            try{connection=new Connection(Binder.getCallingPid(),endpoint);}
            catch(IOException failure){throw new IllegalStateException("Sensor channel unavailable",failure);}
            reply.writeStrongBinder(connection);return true;
        }
        if(code==3){reply.writeInt(0);return true;}
        if(code==5){reply.writeStrongBinder(null);return true;}
        reply.writeInt(-38);return true; // INVALID_OPERATION: no operation parameters.
    }
    private final class Connection extends Binder implements IBinder.DeathRecipient {
        final int pid;final IBinder endpoint;
        final FileDescriptor receive=new FileDescriptor(),send=new FileDescriptor();
        final Set<Integer> enabledHandles=new HashSet<Integer>();
        boolean closed;
        Connection(int pid,IBinder endpoint)throws IOException,RemoteException{
            this.pid=pid;this.endpoint=endpoint;attachInterface(null,EVENT);
            synchronized(connections){
                int count=0;for(Connection item:connections)if(item.pid==pid)count++;
                if(count>=32)throw new IOException("Sensor connection limit reached");
                try{
                    Os.socketpair(OsConstants.AF_UNIX,OsConstants.SOCK_SEQPACKET,0,receive,send);
                    for(FileDescriptor descriptor:new FileDescriptor[]{receive,send}){
                        Os.fcntlInt(descriptor,OsConstants.F_SETFL,OsConstants.O_NONBLOCK);
                        Os.fcntlInt(descriptor,OsConstants.F_SETFD,OsConstants.FD_CLOEXEC);
                    }
                }catch(ErrnoException failure){
                    for(FileDescriptor descriptor:new FileDescriptor[]{receive,send})if(descriptor.valid())try{Os.close(descriptor);}catch(ErrnoException ignored){}
                    throw new IOException(failure);
                }
                connections.add(this);
            }
            try{endpoint.linkToDeath(this,0);}catch(RemoteException failure){close();throw failure;}
        }
        public void binderDied(){close();}
        private synchronized void close(){
            if(closed)return;closed=true;
            enabledHandles.clear();
            endpoint.unlinkToDeath(this,0);
            for(FileDescriptor descriptor:new FileDescriptor[]{receive,send})try{Os.close(descriptor);}catch(ErrnoException ignored){}
            synchronized(connections){connections.remove(this);}
        }
        @Override protected synchronized boolean onTransact(int code,Parcel data,Parcel reply,int flags)throws RemoteException{
            if(code==INTERFACE_TRANSACTION){reply.writeString(EVENT);return true;}
            if(code<1||code>6)return super.onTransact(code,data,reply,flags);
            checkUid();if(Binder.getCallingPid()!=pid)throw new SecurityException("Sensor channel owner differs");
            // AOSP's BpSensorEventConnection sends DESTROY without an interface token.
            if(code==6){close();return true;}
            data.enforceInterface(EVENT);
            if(code==1){if(closed)throw new IllegalStateException("Sensor channel closed");reply.writeFileDescriptor(receive);return true;}
            if(code==2){
                int handle=data.readInt();
                int enabled=data.readInt();
                if(data.dataAvail()>=20){
                    data.readLong(); // samplingPeriodNs
                    data.readLong(); // maxBatchReportLatencyNs
                    data.readInt();  // reservedFlags
                }
                if(!hasAdvertisedHandle(handle)){reply.writeInt(-22);return true;}
                if(enabled!=0)enabledHandles.add(Integer.valueOf(handle));
                else enabledHandles.remove(Integer.valueOf(handle));
                reply.writeInt(0);return true;
            }
            if(code==3){
                int handle=data.readInt();
                if(data.dataAvail()>=8)data.readLong(); // samplingPeriodNs
                reply.writeInt(hasAdvertisedHandle(handle)?0:-22);return true;
            }
            if(code==4){
                reply.writeInt(enabledHandles.isEmpty()?-22:0);return true;
            }
            reply.writeInt(-22);return true;
        }
    }
}
