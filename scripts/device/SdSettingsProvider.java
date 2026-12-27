import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.Bundle;
import android.provider.Settings;
import java.util.HashMap;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;

/** Runtime-local Android settings; never writes Sailfish system settings. */
public final class SdSettingsProvider extends ContentProvider {
    private final HashMap<String,String> values=new HashMap<String,String>();
    private final HashMap<String,String> persistedOverrides=new HashMap<String,String>();
    private boolean defaultsLoaded=false;
    private void putDefault(String key,String value){
        if(value!=null&&!values.containsKey(key))values.put(key,value);
    }
    private static File resolveAppSettingsOverrideFile(){
        String dataDir=System.getenv("SAILDROID_DATA_DIR");
        if(dataDir==null||dataDir.isEmpty())dataDir=System.getProperty("saidroid.data");
        if(dataDir==null||dataDir.isEmpty())return null;
        File base=new File(dataDir);
        if(!base.isDirectory()||!base.canWrite())return null;
        return new File(new File(base,".saildroid"),"settings-overrides.json");
    }
    private void loadPersistedOverridesLocked(){
        File f=resolveAppSettingsOverrideFile();
        if(f==null||!f.isFile()||f.length()>262144)return;
        try{
            byte[] raw=java.nio.file.Files.readAllBytes(f.toPath());
            org.json.JSONObject obj=new org.json.JSONObject(new String(raw,java.nio.charset.StandardCharsets.UTF_8));
            java.util.Iterator<String> keys=obj.keys();
            while(keys.hasNext()){
                String k=keys.next();
                if(k==null||k.startsWith("_"))continue;
                String v=obj.optString(k,null);
                if(v!=null){
                    values.put(k,v);
                    persistedOverrides.put(k,v);
                }
            }
        }catch(Throwable ignored){}
    }
    private void savePersistedOverridesLocked(){
        File f=resolveAppSettingsOverrideFile();
        if(f==null)return;
        try{
            File dir=f.getParentFile();
            if(dir!=null&&!dir.isDirectory())dir.mkdirs();
            org.json.JSONObject obj=new org.json.JSONObject();
            for(java.util.Map.Entry<String,String> e:persistedOverrides.entrySet()){
                if(e.getKey()!=null&&e.getValue()!=null)obj.put(e.getKey(),e.getValue());
            }
            byte[] payload=obj.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8);
            File tmp=new File(dir,".settings-overrides.tmp."+android.os.Process.myPid());
            try(FileOutputStream out=new FileOutputStream(tmp)){
                out.write(payload);
                out.getFD().sync();
            }
            if(!tmp.renameTo(f))tmp.delete();
        }catch(Throwable ignored){}
    }
    private synchronized void ensureDefaults(){
        if(defaultsLoaded)return;
        defaultsLoaded=true;
        String fontScale="1.0";
        try{
            if(getContext()!=null&&getContext().getResources()!=null){
                fontScale=Float.toString(getContext().getResources().getConfiguration().fontScale);
            }
        }catch(Throwable ignored){}
        String model="Android";
        try{
            String m=android.os.Build.MODEL;
            if(m!=null&&!m.isEmpty())model=m;
        }catch(Throwable ignored){}
        // System settings
        putDefault("system/font_scale",fontScale);
        putDefault("system/sound_effects_enabled","0");
        putDefault("system/screen_brightness","128");
        putDefault("system/screen_brightness_mode","0");
        putDefault("system/screen_off_timeout","60000");
        putDefault("system/accelerometer_rotation","1");
        putDefault("system/user_rotation","0");
        putDefault("system/time_12_24","24");
        putDefault("system/haptic_feedback_enabled","1");
        putDefault("system/auto_time","1");
        putDefault("system/auto_time_zone","1");
        putDefault("system/mode_ringer","2");
        putDefault("system/volume_music","11");
        putDefault("system/volume_ring","5");
        putDefault("system/volume_alarm","6");
        putDefault("system/volume_system","5");
        // Global settings
        putDefault("global/animator_duration_scale","1.0");
        putDefault("global/window_animation_scale","1.0");
        putDefault("global/transition_animation_scale","1.0");
        putDefault("global/adb_enabled","0");
        putDefault("global/development_settings_enabled","0");
        putDefault("global/device_provisioned","1");
        putDefault("global/device_name",model);
        putDefault("global/auto_time","1");
        putDefault("global/auto_time_zone","1");
        putDefault("global/airplane_mode_on","0");
        putDefault("global/stay_on_while_plugged_in","0");
        putDefault("global/boot_count","1");
        putDefault("global/mobile_data","1");
        putDefault("global/data_roaming","0");
        putDefault("global/wifi_on","1");
        putDefault("global/bluetooth_on","0");
        putDefault("global/usb_mass_storage_enabled","0");
        putDefault("global/http_proxy","");
        putDefault("global/webview_provider","android");
        // Secure settings
        putDefault("secure/accessibility_enabled","0");
        putDefault("secure/enabled_accessibility_services","");
        putDefault("secure/adb_enabled","0");
        putDefault("secure/development_settings_enabled","0");
        putDefault("secure/mock_location","0");
        putDefault("secure/user_setup_complete","1");
        putDefault("secure/install_non_market_apps","0");
        putDefault("secure/default_input_method","android/android.inputmethodservice.InputMethodService");
        putDefault("secure/enabled_input_methods","android/android.inputmethodservice.InputMethodService");
        putDefault("secure/location_mode","3");
        putDefault("secure/location_providers_allowed","gps,network");
        putDefault("secure/bluetooth_name",model);
        loadPersistedOverridesLocked();
    }
    @Override public boolean onCreate(){
        ensureDefaults();
        return true;
    }
    private String resolveAndroidIdScope(){
        String pkg=null;
        try{pkg=getCallingPackage();}catch(Throwable ignored){}
        if(pkg==null||pkg.isEmpty()||"android".equals(pkg)){
            try{pkg=android.app.ActivityThread.currentPackageName();}catch(Throwable ignored){}
        }
        if(pkg==null||pkg.isEmpty()||"android".equals(pkg))pkg=System.getProperty("saidroid.package");
        if(pkg==null||pkg.isEmpty()||"android".equals(pkg))pkg=System.getenv("SAILDROID_PACKAGE");
        if(pkg==null||pkg.isEmpty()||"android".equals(pkg))return null;
        return pkg;
    }
    private static String deriveScopedSsaid(String deviceSeed,String scopePackage){
        if(scopePackage==null||scopePackage.isEmpty())return deviceSeed;
        try{
            java.security.MessageDigest digest=java.security.MessageDigest.getInstance("SHA-256");
            digest.update("saildroid-ssaid-v1:".getBytes("UTF-8"));
            digest.update(deviceSeed.getBytes("US-ASCII"));
            digest.update((byte)':');
            digest.update(scopePackage.getBytes("UTF-8"));
            byte[] hash=digest.digest();
            StringBuilder hex=new StringBuilder(16);
            for(int i=0;i<8;i++)hex.append(String.format(java.util.Locale.US,"%02x",hash[i]&255));
            return hex.toString();
        }catch(Exception failure){throw new IllegalStateException("Cannot derive per-app Android SSAID",failure);}
    }
    private static String readHexSeedFile(File file){
        if(file==null||!file.isFile()||!file.canRead())return null;
        try(FileInputStream input=new FileInputStream(file)){
            byte[] raw=new byte[32];
            int off=0;
            while(off<raw.length){
                int n=input.read(raw,off,raw.length-off);
                if(n<=0)break;
                off+=n;
            }
            String s=new String(raw,0,Math.max(0,off),"US-ASCII").trim();
            if(s.length()>=16){
                String candidate=s.substring(0,16).toLowerCase(java.util.Locale.US);
                boolean hexOk=true;
                for(int i=0;i<16;i++){
                    char c=candidate.charAt(i);
                    if(!((c>='0'&&c<='9')||(c>='a'&&c<='f'))){hexOk=false;break;}
                }
                if(hexOk)return candidate;
            }
        }catch(Throwable ignored){}
        return null;
    }
    private String loadOrCreateDeviceSeed(){
        String seed=values.get("_seed/android_id");
        if(seed!=null)return seed;
        File dir=new File(System.getProperty("saidroid.settings.directory","/home/art/data/settings"));
        File file=new File(dir,"android-id");
        // Fast read-only path: under Landlock, /home/art/data/settings is exposed read-only
        // to untrusted apps and pre-populated by saildroid-host --session. Never open
        // android-id.lock "rw" when android-id is already readable on disk.
        seed=readHexSeedFile(file);
        if(seed!=null){
            values.put("_seed/android_id",seed);
            return seed;
        }
        File lockFile=new File(dir,"android-id.lock");
        try{
            dir.mkdirs();
            try(java.io.RandomAccessFile raf=new java.io.RandomAccessFile(lockFile,"rw");
                java.nio.channels.FileLock flock=raf.getChannel().lock()){
                seed=readHexSeedFile(file);
                if(seed==null){
                    byte[] random=new byte[8];
                    new java.security.SecureRandom().nextBytes(random);
                    StringBuilder text=new StringBuilder();
                    for(byte b:random)text.append(String.format(java.util.Locale.US,"%02x",b&255));
                    seed=text.toString();
                    File tmp=new File(dir,"android-id.tmp."+android.os.Process.myPid());
                    try(FileOutputStream output=new FileOutputStream(tmp)){
                        output.write(seed.getBytes("US-ASCII"));
                        output.getFD().sync();
                    }
                    if(!tmp.renameTo(file)){
                        try(FileOutputStream output=new FileOutputStream(file)){
                            output.write(seed.getBytes("US-ASCII"));
                            output.getFD().sync();
                        }
                        tmp.delete();
                    }
                }
            }
            values.put("_seed/android_id",seed);return seed;
        }catch(java.io.IOException readOnlySandbox){
            // Fallback to per-app persistent seed if /home/art/data/settings is read-only and unseeded.
            File overrideFile=resolveAppSettingsOverrideFile();
            if(overrideFile!=null){
                File appSeedFile=new File(overrideFile.getParentFile(),"android-id-seed");
                seed=readHexSeedFile(appSeedFile);
                if(seed==null){
                    try{
                        appSeedFile.getParentFile().mkdirs();
                        byte[] random=new byte[8];
                        new java.security.SecureRandom().nextBytes(random);
                        StringBuilder text=new StringBuilder();
                        for(byte b:random)text.append(String.format(java.util.Locale.US,"%02x",b&255));
                        seed=text.toString();
                        try(FileOutputStream output=new FileOutputStream(appSeedFile)){
                            output.write(seed.getBytes("US-ASCII"));
                            output.getFD().sync();
                        }
                    }catch(Throwable ignored){}
                }
                if(seed!=null){
                    values.put("_seed/android_id",seed);
                    return seed;
                }
            }
            throw new IllegalStateException("Cannot persist Android runtime identity",readOnlySandbox);
        }
    }
    private synchronized String get(String table,String name){
        ensureDefaults();
        if(table.equals("secure")&&name.equals("android_id")){
            String override=values.get("secure/android_id");if(override!=null)return override;
            String scope=resolveAndroidIdScope();
            String cacheKey="_ssaid/android_id/"+(scope==null?"":scope);
            String cached=values.get(cacheKey);if(cached!=null)return cached;
            String scoped=deriveScopedSsaid(loadOrCreateDeviceSeed(),scope);
            values.put(cacheKey,scoped);
            return scoped;
        }
        if(table.equals("global")&&name.equals("http_proxy")&&!persistedOverrides.containsKey("global/http_proxy")){
            try{
                String liveProxy=SdConnectivity.currentHttpProxyHostPort();
                if(liveProxy!=null&&!liveProxy.isEmpty())return liveProxy;
            }catch(Throwable ignored){}
        }
        return values.get(table+"/"+name);
    }
    private void enforceWrite(){getContext().enforceCallingOrSelfPermission("android.permission.WRITE_SETTINGS","Writing Android runtime settings requires authorization");}
    @Override public synchronized Bundle call(String method,String argument,Bundle extras){
        if(method.startsWith("GET_")){Bundle result=new Bundle();result.putString("value",get(method.substring(4),argument));return result;}
        if(method.startsWith("PUT_")){enforceWrite();ensureDefaults();String value=extras==null?null:extras.getString("value");String key=method.substring(4)+"/"+argument;String previous=value==null?values.remove(key):values.put(key,value);
            if(value==null)persistedOverrides.remove(key);else persistedOverrides.put(key,value);
            if(!java.util.Objects.equals(previous,value)){
                savePersistedOverridesLocked();
                getContext().getContentResolver().notifyChange(Uri.parse("content://settings/"+key),null,false);
            }
            return new Bundle();}
        throw new UnsupportedOperationException("Settings operation: "+method);
    }
    @Override public Cursor query(Uri uri,String[] projection,String selection,String[] args,String order){
        String table=uri.getPathSegments().isEmpty()?"system":uri.getPathSegments().get(0);
        String name=uri.getPathSegments().size()>1?uri.getLastPathSegment():(args!=null&&args.length>0?args[0]:null);
        String[] columns=projection==null?new String[]{"name","value"}:projection;MatrixCursor cursor=new MatrixCursor(columns);
        if(name!=null){String value=get(table,name);if(value!=null){Object[] row=new Object[columns.length];for(int i=0;i<columns.length;i++){if(columns[i].equals("name"))row[i]=name;else if(columns[i].equals("value"))row[i]=value;else if(columns[i].equals("_id"))row[i]=name.hashCode()&0x7fffffff;else throw new IllegalArgumentException("Unknown settings column");}cursor.addRow(row);}}
        return cursor;
    }
    @Override public String getType(Uri uri){return "vnd.android.cursor.item/name_value";}
    @Override public Uri insert(Uri uri,ContentValues values){enforceWrite();throw new UnsupportedOperationException("Use the settings call API");}
    @Override public int update(Uri uri,ContentValues values,String where,String[] args){enforceWrite();throw new UnsupportedOperationException("Use the settings call API");}
    @Override public int delete(Uri uri,String where,String[] args){enforceWrite();throw new UnsupportedOperationException("Use the settings call API");}
}
