import android.media.*;
import android.os.*;
import java.lang.reflect.*;
import java.util.*;
import org.json.*;

/** Query host audio routes and install the API28 PulseAudio capture bridge. */
public final class SdAudio implements InvocationHandler {
    private final Binder binder=new Binder();
    private final IAudioService service;
    private static final SdAudio instance=new SdAudio();
    private static JSONObject snapshot;private static boolean snapshotValid;private static long sampled;private static String lastSnapshotRaw;private static int lastLoggedVolume=-1;private static int lastLoggedBluetoothSco=-1;private static Boolean cachedBluetoothSco;private static volatile int portGeneration=1;
    private static native void nativeInstall(Class<?> channelOwner);
    private SdAudio(){service=(IAudioService)Proxy.newProxyInstance(IAudioService.class.getClassLoader(),new Class<?>[]{IAudioService.class},this);binder.attachInterface(service,"android.media.IAudioService");}
    public static IBinder binder(){return instance.binder;}
    private static volatile boolean coreInstalled;
    public static synchronized void installCore(){
        if(coreInstalled)return;
        System.load(System.getenv("ANDROID_ROOT")+"/lib/libsdhostapi.so");
        try{
            // Android 9 moved this constant getter to AudioTrack. Resolve the
            // class without running its initializer before JNI is registered.
            String owner=Build.VERSION.SDK_INT>=29?"android.media.AudioSystem":"android.media.AudioTrack";
            nativeInstall(Class.forName(owner,false,SdAudio.class.getClassLoader()));
        }catch(ClassNotFoundException failure){throw new IllegalStateException("Audio channel constant owner unavailable",failure);}
        coreInstalled=true;
    }
    private static volatile boolean fullInstalled;
    public static synchronized void install(){
        if(fullInstalled)return;
        installCore();
        SdCamera.install();
        SdAudioRecord.install();
        SdAudioTrack.install();
        SdRtp.install();
        fullInstalled=true;
    }
    private static synchronized JSONObject snapshot()throws Exception{
        long now=System.nanoTime();
        if(!snapshotValid||snapshot==null||now-sampled>500_000_000L){
            String raw=org.saildroid.host.HostApi.audioSnapshot();
            if(snapshot==null||!raw.equals(lastSnapshotRaw)){
                snapshot=new JSONObject(raw);
                lastSnapshotRaw=raw;
                cachedBluetoothSco=null;
            }
            sampled=now;
            snapshotValid=true;
        }
        return snapshot;
    }
    private static JSONObject output()throws Exception{
        JSONArray outputs=snapshot().getJSONArray("outputs");for(int i=0;i<outputs.length();i++)if(outputs.getJSONObject(i).getBoolean("default"))return outputs.getJSONObject(i);throw new IllegalStateException("Host default audio output unavailable");
    }
    static JSONObject recordingInput() throws Exception {
        JSONArray inputs = snapshot().getJSONArray("inputs");
        JSONObject fallback = null;
        for (int index = 0; index < inputs.length(); index++) {
            JSONObject input = inputs.getJSONObject(index);
            if (!input.optBoolean("physical")) continue;
            if (input.getBoolean("default")) return input;
            if (fallback == null) fallback = input;
        }
        if (fallback == null) throw new IllegalStateException("Physical host microphone unavailable");
        return fallback;
    }
    public static boolean recordingAvailable() {
        if (Build.VERSION.SDK_INT != 28) return false;
        try { recordingInput(); return true; }
        catch (Exception unavailable) { return false; }
    }
    public static int primaryOutputSamplingRate()throws Exception{
        int rate=output().getInt("rate");
        if(rate<=0)throw new IllegalStateException("Host default output has no sampling rate");
        System.err.println("SDAUDIO=primary_output_rate|hz="+rate+"|source=pulseaudio-default-sink");
        return rate;
    }
    public static int primaryOutputFrameCount(){
        System.err.println("SDAUDIO=primary_output_frames|value=unavailable|android_property=null");
        return 0;
    }
    static int volume()throws Exception{return output().getBoolean("muted")?0:Math.max(0,Math.min(100,(int)Math.round(output().getDouble("volume")*100)));}
    public static boolean bluetoothScoRoute(JSONObject output)throws Exception{
        String api=output.getString("device_api");
        String protocol=output.getString("bluetooth_protocol").toLowerCase(Locale.ROOT);
        String profile=output.getString("bluez5_profile").toLowerCase(Locale.ROOT);
        boolean bluetooth=api.equals("bluez")||api.equals("bluez5");
        boolean sco=protocol.equals("sco")||protocol.equals("headset_head_unit")
                ||protocol.equals("handsfree_head_unit")||protocol.equals("headset_audio_gateway")
                ||protocol.equals("handsfree_audio_gateway")||protocol.equals("hsp")||protocol.equals("hfp");
        sco=sco||profile.equals("headset-head-unit")||profile.equals("handsfree-head-unit")
                ||profile.equals("headset-audio-gateway")||profile.equals("handsfree-audio-gateway")
                ||profile.equals("hsp_hs")||profile.equals("hfp_hf")||profile.equals("hsp_ag")||profile.equals("hfp_ag");
        return bluetooth&&sco;
    }
    public static synchronized boolean bluetoothScoOn()throws Exception{
        snapshot();
        Boolean cached=cachedBluetoothSco;
        boolean on;
        if(cached!=null){
            on=cached.booleanValue();
        }else{
            on=bluetoothScoRoute(output());
            cachedBluetoothSco=Boolean.valueOf(on);
        }
        int state=on?1:0;
        if(state!=lastLoggedBluetoothSco){
            lastLoggedBluetoothSco=state;
            System.err.println("SDAUDIO=bluetooth_sco|on="+on+"|source=pulseaudio-default-sink");
        }
        return on;
    }
    public static boolean bluetoothA2dpRoute(JSONObject output)throws Exception{
        String api=output.optString("device_api","");
        String protocol=output.optString("bluetooth_protocol","").toLowerCase(Locale.ROOT);
        String profile=output.optString("bluez5_profile","").toLowerCase(Locale.ROOT);
        boolean bluetooth=api.equals("bluez")||api.equals("bluez5");
        boolean a2dp=protocol.contains("a2dp")||profile.contains("a2dp");
        return bluetooth&&a2dp;
    }
    public static boolean bluetoothA2dpOn()throws Exception{
        return bluetoothA2dpRoute(output());
    }
    public static AudioRoutesInfo currentAudioRoutesInfo(){
        AudioRoutesInfo info=new AudioRoutesInfo();
        info.mainType=AudioRoutesInfo.MAIN_SPEAKER;
        try{
            JSONObject route=output();
            if(bluetoothA2dpRoute(route)){
                String desc=route.optString("description","");
                info.bluetoothName=desc.isEmpty()?route.optString("name","Bluetooth"):desc;
            }
            String name=route.optString("name","").toLowerCase(Locale.ROOT);
            String desc=route.optString("description","").toLowerCase(Locale.ROOT);
            if(name.contains("hdmi")||desc.contains("hdmi"))info.mainType=AudioRoutesInfo.MAIN_HDMI;
            else if(name.contains("usb")||desc.contains("usb"))info.mainType=AudioRoutesInfo.MAIN_USB;
            else if(name.contains("headset")||desc.contains("headset"))info.mainType=AudioRoutesInfo.MAIN_HEADSET;
            else if(name.contains("headphone")||desc.contains("headphone"))info.mainType=AudioRoutesInfo.MAIN_HEADPHONES;
        }catch(Exception ignored){}
        return info;
    }
    public static boolean streamActive(int stream,int lookback)throws Exception{
        JSONArray outputs=snapshot().getJSONArray("outputs");for(int i=0;i<outputs.length();i++)if(outputs.getJSONObject(i).getBoolean("active"))return true;return false;
    }
    public static boolean microphoneMuted()throws Exception{
        if (!recordingAvailable()) return true;
        return recordingInput().getBoolean("muted");
    }
    public static int listPorts(ArrayList<Object> ports,int[] generation)throws Exception{
        if(ports==null||generation==null||generation.length!=1)throw new IllegalArgumentException("Audio port list arguments");
        JSONObject data=snapshot();int serial=1;
        Class<?> handle=Class.forName("android.media.AudioHandle"),gain=Class.forName("android.media.AudioGain"),port=Class.forName("android.media.AudioDevicePort");Constructor<?> hc=handle.getDeclaredConstructor(int.class);hc.setAccessible(true);Object gains=Array.newInstance(gain,0);
        Constructor<?> pc=port.getDeclaredConstructor(handle,String.class,int[].class,int[].class,int[].class,int[].class,gains.getClass(),int.class,String.class);pc.setAccessible(true);
        for(String direction:new String[]{"outputs","inputs"}){
            JSONArray rows=data.getJSONArray(direction);
            for(int i=0;i<rows.length();i++){
                JSONObject row=rows.getJSONObject(i);boolean input=direction.equals("inputs");int id=row.getInt("id")+(input?0x10000:1);
                if (input && !row.optBoolean("physical")) continue;
                String name=row.getString("name");int channels=row.getInt("channels");int type=input?0x80000004:2;
                // The host route is a physical PulseAudio sink/source, not an
                // Android mixer port. Profiles expose their actual channel count.
                Object value=pc.newInstance(hc.newInstance(id),row.getString("description"),new int[]{row.getInt("rate")},new int[0],new int[]{(1<<channels)-1},new int[]{AudioFormat.ENCODING_PCM_16BIT},gains,type,name);ports.add(value);serial=31*serial+name.hashCode()+channels;
            }
        }
        portGeneration=serial==0?1:serial;generation[0]=portGeneration;return 0;
    }
    public static int listPatches(ArrayList<Object> patches,int[] generation){if(patches==null||generation==null||generation.length!=1)return -22;generation[0]=portGeneration;return 0;}
    public static void setupEvents(final Object reference){
        // Android supplies a WeakReference. Subscribe to actual PulseAudio events
        // and notify the framework only when its routes change, with zero idle polling.
        final java.lang.ref.WeakReference<?> owner=(java.lang.ref.WeakReference<?>)reference;
        Thread thread=new Thread(new Runnable(){public void run(){String previous=null;long generation=0;try{
            Method post=Class.forName("android.media.AudioPortEventHandler").getDeclaredMethod("postEventFromNative",Object.class,int.class,int.class,int.class,Object.class);post.setAccessible(true);
            while(owner.get()!=null){
                synchronized(SdAudio.class){snapshotValid=false;}
                String now=snapshot().toString();
                if(previous!=null&&!previous.equals(now))post.invoke(null,reference,1,0,0,null);
                previous=now;
                generation=org.saildroid.host.HostApi.awaitAudioRouteChange(generation,30000L);
            }
        }catch(Exception failure){System.err.println("SDAUDIO=route_monitor_unavailable|type="+failure.getClass().getName());}}},"SailDroid-audio-routes");thread.setDaemon(true);thread.start();
    }
    private static final int APPLIED_ANDROID_MODE=AudioManager.MODE_NORMAL;
    private static final Map<IBinder, IBinder.DeathRecipient> communicationOwners = new IdentityHashMap<IBinder, IBinder.DeathRecipient>();
    private static final Map<IBinder, IBinder.DeathRecipient> playbackCallbacks = new IdentityHashMap<IBinder, IBinder.DeathRecipient>();
    private static final Map<IBinder, IBinder.DeathRecipient> recordingCallbacks = new IdentityHashMap<IBinder, IBinder.DeathRecipient>();
    private static final Map<IBinder, IBinder.DeathRecipient> routeObservers = new IdentityHashMap<IBinder, IBinder.DeathRecipient>();
    private static SdAppPermissions modePermissions;
    private static synchronized void registerCallbackBinder(final Map<IBinder, IBinder.DeathRecipient> map, IInterface dispatcher) throws RemoteException {
        if (dispatcher == null) throw new IllegalArgumentException("Audio configuration dispatcher is required");
        final IBinder token = dispatcher.asBinder();
        if (map.containsKey(token)) return;
        IBinder.DeathRecipient death = new IBinder.DeathRecipient() {
            public void binderDied() { synchronized (SdAudio.class) { map.remove(token); } }
        };
        token.linkToDeath(death, 0);
        map.put(token, death);
    }
    private static synchronized void unregisterCallbackBinder(Map<IBinder, IBinder.DeathRecipient> map, IInterface dispatcher) {
        if (dispatcher == null) return;
        IBinder token = dispatcher.asBinder();
        IBinder.DeathRecipient death = map.remove(token);
        if (death != null) token.unlinkToDeath(death, 0);
    }
    private static synchronized int appliedMode() {
        return communicationOwners.isEmpty() ? APPLIED_ANDROID_MODE : AudioManager.MODE_IN_COMMUNICATION;
    }
    private static synchronized void setMode(int mode, final IBinder token, String owner) throws Exception {
        if (!SdApkPackage.NAME.equals(owner) || Binder.getCallingUid() != android.os.Process.myUid()) {
            throw new SecurityException("Audio mode owner differs");
        }
        if (modePermissions == null) modePermissions = new SdAppPermissions(SdApkPackage.APK, SdApkPackage.NAME);
        if (!modePermissions.holds("android.permission.MODIFY_AUDIO_SETTINGS")) throw new SecurityException("Audio settings permission required");
        if (token == null) throw new IllegalArgumentException("Audio mode owner token required");
        if (mode != AudioManager.MODE_NORMAL && mode != AudioManager.MODE_IN_COMMUNICATION) {
            throw new UnsupportedOperationException("Audio mode requires an unavailable host call policy");
        }
        if (mode == AudioManager.MODE_NORMAL) {
            IBinder.DeathRecipient recipient = communicationOwners.remove(token);
            if (recipient != null) token.unlinkToDeath(recipient, 0);
        } else if (!communicationOwners.containsKey(token)) {
            IBinder.DeathRecipient recipient = new IBinder.DeathRecipient() {
                public void binderDied() { synchronized (SdAudio.class) { communicationOwners.remove(token); } }
            };
            token.linkToDeath(recipient, 0);
            communicationOwners.put(token, recipient);
        }
        System.err.println("SDAUDIO=mode_applied|mode=" + appliedMode() + "|backend=pulseaudio-voip-role");
    }
    @Override public Object invoke(Object proxy,Method method,Object[] args)throws Throwable{
        String name=method.getName();if(name.equals("asBinder"))return binder;if(name.equals("toString"))return "PulseAudio read-only Android audio service";if(name.equals("hashCode"))return System.identityHashCode(proxy);if(name.equals("equals"))return proxy==args[0];
        if(name.equals("getMode")&&method.getDeclaringClass()==IAudioService.class
                &&method.getReturnType()==Integer.TYPE&&method.getParameterTypes().length==0){
            return appliedMode();
        }
        if (name.equals("setMode") && method.getDeclaringClass() == IAudioService.class && Build.VERSION.SDK_INT == 28) {
            setMode((Integer) args[0], (IBinder) args[1], (String) args[2]);
            return null;
        }
        if(name.equals("isSpeakerphoneOn")&&method.getDeclaringClass()==IAudioService.class
                &&method.getReturnType()==Boolean.TYPE&&method.getParameterTypes().length==0){
            // Android queries the applied communication force-use override.
            System.err.println("SDAUDIO=speakerphone|on=false|source=android-applied-communication-policy|supported_transitions=none");
            return false;
        }
        if(name.equals("getStreamVolume")||name.equals("getLastAudibleStreamVolume")){int value=volume();if(value!=lastLoggedVolume){lastLoggedVolume=value;System.err.println("SDAUDIO=volume|index="+value+"|source=pulseaudio|range=0-100");}return value;}
        if(name.equals("getStreamMaxVolume"))return 100;
        if(name.equals("getStreamMinVolume"))return 0;
        if(name.equals("isStreamMute")||name.equals("isMasterMute"))return output().getBoolean("muted");
        if(name.equals("isMusicActive"))return streamActive(3,0);
        if(name.equals("getRingerModeExternal")||name.equals("getRingerModeInternal"))return org.saildroid.host.HostApi.ringerMode();
        if(name.equals("isMicrophoneMuted"))return microphoneMuted();
        if(name.equals("isCameraSoundForced")){
            android.content.res.Resources resources=android.content.res.Resources.getSystem();int id=resources.getIdentifier("config_camera_sound_forced","bool","android");
            boolean forced=(id!=0&&resources.getBoolean(id))||SystemProperties.getBoolean("audio.camerasound.force",false);
            System.err.println("SDAUDIO=camera_sound_forced|value="+forced+"|source=android-resource-and-property|host_policy=unchanged");return forced;
        }
        if(name.equals("isBluetoothScoOn"))return bluetoothScoOn();
        if(name.equals("isBluetoothA2dpOn"))return bluetoothA2dpOn();
        if(name.equals("startWatchingRoutes")){
            if(args!=null&&args.length>0&&args[0] instanceof IAudioRoutesObserver){
                registerCallbackBinder(routeObservers,(IAudioRoutesObserver)args[0]);
            }
            return currentAudioRoutesInfo();
        }
        if(name.equals("requestAudioFocus")){
            if(args==null||args.length!=9||!SdApkPackage.NAME.equals(args[5]))throw new SecurityException("Audio focus caller differs from application");
            // PulseAudio playback does not implement Android's focus arbitration.
            // Return a real denial, never claim that host audio focus was acquired.
            System.err.println("SDAUDIO=focus_request|owners=0|host_focus=unchanged|result=0|reason=android-focus-unavailable");
            return AudioManager.AUDIOFOCUS_REQUEST_FAILED;
        }
        if(name.equals("abandonAudioFocus")){
            if(args==null||args.length!=4||!SdApkPackage.NAME.equals(args[3]))throw new SecurityException("Audio focus caller differs from application");
            // This backend cannot grant Android focus requests, so there is
            // no accepted Android owner to remove. Match Android's successful
            // abandon of an absent client; do not acquire/change host focus.
            System.err.println("SDAUDIO=focus_abandon|owners=0|host_focus=unchanged|result=1");
            return AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
        }
        if(name.equals("registerPlaybackCallback")){registerCallbackBinder(playbackCallbacks,(IPlaybackConfigDispatcher)args[0]);return null;}
        if(name.equals("unregisterPlaybackCallback")){unregisterCallbackBinder(playbackCallbacks,(IPlaybackConfigDispatcher)args[0]);return null;}
        if(name.equals("registerRecordingCallback")){registerCallbackBinder(recordingCallbacks,(IRecordingConfigDispatcher)args[0]);return null;}
        if(name.equals("unregisterRecordingCallback")){unregisterCallbackBinder(recordingCallbacks,(IRecordingConfigDispatcher)args[0]);return null;}
        if(name.equals("getActiveRecordingConfigurations"))return Collections.<AudioRecordingConfiguration>emptyList();
        if(name.equals("getRingtonePlayer"))return null;
        if(name.equals("setStreamVolume")||name.equals("adjustStreamVolume")||name.equals("adjustSuggestedStreamVolume")
                ||name.equals("setMasterMute")||name.equals("setRingerModeExternal")||name.equals("setRingerModeInternal")
                ||name.equals("startBluetoothSco")||name.equals("stopBluetoothSco")||name.equals("stopBluetoothScoVirtualCall")
                ||name.equals("setBluetoothA2dpOn")
                ||name.equals("playSoundEffect")||name.equals("playSoundEffectVolume")
                ||name.equals("loadSoundEffects")||name.equals("unloadSoundEffects")
                ||name.equals("avrcpSupportsAbsoluteVolume")||name.equals("disableSafeMediaVolume")){
            return method.getReturnType()==Boolean.TYPE?Boolean.FALSE:method.getReturnType()==Integer.TYPE?Integer.valueOf(0):null;
        }
        if(name.equals("trackPlayer")||name.equals("playerAttributes")||name.equals("playerEvent")||name.equals("releasePlayer")||name.equals("getActivePlaybackConfigurations"))return SdMediaPlayerAudio.invoke(name,args);
        throw SdRuntimeDiagnostics.unsupported("Host audio service",method);
    }
}
