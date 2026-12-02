import android.content.*;
import android.content.pm.*;
import android.os.*;
import android.os.Process;
import java.lang.reflect.*;
import java.util.*;

/** API 28 package service. Answers derive from the real selected APK. */
public final class SdPackageManagerService implements InvocationHandler {
    private static final SdPackageManagerService instance=new SdPackageManagerService();
    private final Binder binder=new Binder();private final IPackageManager service;
    private SdAppPermissions permissions;
    private final HashMap<Integer,Long> useTimes=new HashMap<Integer,Long>();
    private final ArrayList<String> loadedDex=new ArrayList<String>();
    private SdPackageManagerService(){service=(IPackageManager)Proxy.newProxyInstance(IPackageManager.class.getClassLoader(),new Class<?>[]{IPackageManager.class},this);binder.attachInterface(service,"android.content.pm.IPackageManager");}
    public static IBinder binder(){return instance.binder;}public static IPackageManager service(){return instance.service;}
    private ApplicationInfo app(String name){
        if(SdApkPackage.NAME.equals(name))return SdApkPackage.applicationInfo();if(!"android".equals(name))return SdInstrumentation.applicationInfo(name);
        ApplicationInfo value=new ApplicationInfo();value.packageName="android";value.name=value.className="android.app.Application";value.processName="android";value.uid=Process.SYSTEM_UID;value.sourceDir=value.publicSourceDir=System.getenv("ANDROID_ROOT")+"/framework/framework-res.apk";value.flags=ApplicationInfo.FLAG_SYSTEM;value.targetSdkVersion=28;value.enabled=true;return value;
    }
    private PackageInfo info(String name,int flags){if(SdApkPackage.NAME.equals(name))return SdApkPackage.packageInfo(flags);if(SdInstrumentation.applicationInfo(name)!=null)return SdInstrumentation.packageInfo(name);ApplicationInfo app=app(name);if(app==null)return null;PackageInfo result=new PackageInfo();result.packageName=name;result.applicationInfo=app;result.versionCode=28;result.versionName="9";return result;}
    private synchronized int permission(String name,String owner)throws Exception{
        if(SdApkPackage.NAME.equals(owner)){
            if(permissions==null)permissions=new SdAppPermissions(SdApkPackage.APK,SdApkPackage.NAME);
            return permissions.holds(name)?PackageManager.PERMISSION_GRANTED:PackageManager.PERMISSION_DENIED;
        }
        ApplicationInfo runner=SdInstrumentation.applicationInfo(owner);
        if(runner==null)return PackageManager.PERMISSION_DENIED;
        return new SdAppPermissions(runner.sourceDir,owner).holds(name)?PackageManager.PERMISSION_GRANTED:PackageManager.PERMISSION_DENIED;
    }
    private static ProviderInfo provider(String authority,int flags){
        if(SdDocumentsProvider.AUTHORITY.equals(authority))return SdDocumentsProvider.info();
        boolean disabled=(flags&(PackageManager.GET_DISABLED_COMPONENTS|PackageManager.MATCH_DISABLED_COMPONENTS))!=0;
        for(PackageParser.Provider p:SdApkPackage.parsed().providers){
            if(p.info.authority==null||!Arrays.asList(p.info.authority.split(";")).contains(authority))continue;
            ComponentName cn=new ComponentName(SdApkPackage.NAME,p.info.name);
            boolean enabled=SdComponentState.enabled(cn,p.info.enabled);
            if(!enabled&&!disabled)return null;
            ProviderInfo result=new ProviderInfo(p.info);
            result.enabled=enabled;
            result.applicationInfo=SdApkPackage.applicationInfo();
            result.metaData=p.metaData;
            return result;
        }
        return null;
    }
    private static final Set<String> CORE_FEATURES = new LinkedHashSet<String>(Arrays.asList(
            "android.hardware.touchscreen",
            "android.hardware.touchscreen.multitouch",
            "android.hardware.touchscreen.multitouch.distinct",
            "android.hardware.faketouch",
            "android.hardware.wifi",
            "android.hardware.screen.portrait",
            "android.hardware.screen.landscape",
            "android.software.webview"
    ));
    private static FeatureInfo featureInfo(String name){
        FeatureInfo fi=new FeatureInfo();fi.name=name;return fi;
    }
    private static PackageParser.Package platform;
    private static synchronized PermissionInfo permissionInfo(String name,int flags)throws Exception{
        if(name==null)throw new IllegalArgumentException("Permission name required");
        for(PackageParser.Permission p:SdApkPackage.parsed().permissions)if(name.equals(p.info.name)){PermissionInfo out=new PermissionInfo(p.info);if((flags&PackageManager.GET_META_DATA)!=0)out.metaData=p.metaData;return out;}
        if(platform==null){platform=new PackageParser().parsePackage(new java.io.File(System.getenv("ANDROID_ROOT")+"/framework/framework-res.apk"),0);if(!"android".equals(platform.packageName))throw new SecurityException("Platform permission manifest identity differs");}
        for(PackageParser.Permission p:platform.permissions)if(name.equals(p.info.name)){PermissionInfo out=new PermissionInfo(p.info);if((flags&PackageManager.GET_META_DATA)!=0)out.metaData=p.metaData;return out;}
        return null;
    }
    private static volatile int[] cachedProcessGids;
    private static int[] readProcessGids()throws java.io.IOException{
        int[] existing=cachedProcessGids;
        if(existing!=null)return existing.clone();
        try(java.io.BufferedReader reader=new java.io.BufferedReader(new java.io.FileReader("/proc/self/status"))){
            String line;
            while((line=reader.readLine())!=null){
                if(!line.startsWith("Groups:"))continue;
                int len=line.length(),i=7;
                int count=0;
                while(i<len){
                    while(i<len&&line.charAt(i)<=' ')i++;
                    if(i>=len)break;
                    count++;
                    while(i<len&&line.charAt(i)>' ')i++;
                }
                if(count==0){cachedProcessGids=new int[0];return new int[0];}
                int[] ids=new int[count];
                int idx=0;
                i=7;
                while(i<len&&idx<count){
                    while(i<len&&line.charAt(i)<=' ')i++;
                    if(i>=len)break;
                    int start=i;
                    while(i<len&&line.charAt(i)>' ')i++;
                    ids[idx++]=Integer.parseInt(line.substring(start,i));
                }
                cachedProcessGids=ids;
                return ids.clone();
            }
        }
        throw new IllegalStateException("Process group information unavailable");
    }
    @Override public Object invoke(Object proxy,Method method,Object[] a)throws Throwable{
        String n=method.getName();if(n.equals("asBinder"))return binder;if(n.equals("toString"))return "SailDroid APK package service";if(n.equals("hashCode"))return System.identityHashCode(proxy);if(n.equals("equals"))return proxy==a[0];
        // This runtime starts installed APKs in normal mode and has no
        // Android system-server safe-mode boot transition.
        if(n.equals("isSafeMode"))return false;
        if(n.equals("getApplicationInfo"))return app((String)a[0]);if(n.equals("getPackageInfo"))return info((String)a[0],(Integer)a[1]);
        if(n.equals("notifyPackageUse")){
            if(!SdApkPackage.NAME.equals(a[0])&&SdInstrumentation.applicationInfo((String)a[0])==null)throw new SecurityException("Usage package mismatch");
            synchronized(useTimes){useTimes.put((Integer)a[1],SystemClock.elapsedRealtime());}return null;
        }
        if(n.equals("notifyDexLoad")){
            if(!SdApkPackage.NAME.equals(a[0])&&SdInstrumentation.applicationInfo((String)a[0])==null)throw new SecurityException("DEX owner mismatch");
            synchronized(loadedDex){loadedDex.add(String.valueOf(a[1])+"|"+String.valueOf(a[2])+"|"+String.valueOf(a[3]));}return null;
        }
        if(n.equals("getPackageUid")){ApplicationInfo app=app((String)a[0]);return app==null?-1:app.uid;}
        if(n.equals("getPackagesForUid"))return (Integer)a[0]==Process.myUid()?new String[]{SdApkPackage.NAME}:(Integer)a[0]==Process.SYSTEM_UID?new String[]{"android"}:null;
        if(n.equals("getNameForUid"))return (Integer)a[0]==Process.myUid()?SdApkPackage.NAME:null;
        if(n.equals("getPackageGids")){if(app((String)a[0])==null)return null;return readProcessGids();}
        if(n.equals("checkPermission"))return permission((String)a[0],(String)a[1]);
        if(n.equals("checkUidPermission"))return (Integer)a[1]==Process.myUid()?permission((String)a[0],SdApkPackage.NAME):PackageManager.PERMISSION_DENIED;
        if(n.equals("shouldShowRequestPermissionRationale")){
            if((Integer)a[2]!=Process.myUid()/100000)throw new SecurityException("Cross-user permission rationale query unavailable");
            if(!SdApkPackage.NAME.equals(a[1])&&SdInstrumentation.applicationInfo((String)a[1])==null)throw new SecurityException("Permission rationale package mismatch");
            if(!SdApkPackage.NAME.equals(a[1]))return false;
            if(permissions==null)permissions=new SdAppPermissions(SdApkPackage.APK,SdApkPackage.NAME);
            boolean result=permissions.shouldShowRationale((String)a[0]);
            System.err.println("SDPERMISSION=rationale|permission="+a[0]+"|result="+result);return result;
        }
        if(n.equals("isPermissionRevokedByPolicy")){
            if((Integer)a[2]!=Process.myUid()/100000)throw new SecurityException("Cross-user permission policy query unavailable");
            return false;
        }
        if(n.equals("isPackageAvailable"))return app((String)a[0])!=null;
        if(n.equals("isInstantApp")){
            if((Integer)a[1]!=Process.myUid()/100000)throw new SecurityException("Cross-user instant application query unavailable");
            ApplicationInfo value=app((String)a[0]);
            // This installation store deploys full APKs only. Read the real
            // parsed ApplicationInfo flag; do not advertise an instant installer.
            return value!=null&&value.isInstantApp();
        }
        if(n.equals("getPermissionInfo"))return permissionInfo((String)a[0],(Integer)a[2]);
        if(n.equals("getInstrumentationInfo"))return SdInstrumentation.info((ComponentName)a[0]);
        if(n.equals("getActivityInfo"))return SdApkPackage.activityInfo((ComponentName)a[0],(Integer)a[1]);
        if(n.equals("getServiceInfo"))return SdApkPackage.serviceInfo((ComponentName)a[0],(Integer)a[1]);
        if(n.equals("queryIntentServices"))return new ParceledListSlice<ResolveInfo>(SdApkPackage.resolveServices((Intent)a[0],(String)a[1],(Integer)a[2]));
        if(n.equals("resolveService")){List<ResolveInfo> results=SdApkPackage.resolveServices((Intent)a[0],(String)a[1],(Integer)a[2]);return results.isEmpty()?null:results.get(0);}
        if(n.equals("getReceiverInfo"))return SdApkPackage.receiverInfo((ComponentName)a[0],(Integer)a[1]);
        if(n.equals("queryIntentReceivers")){
            if((Integer)a[3]!=Process.myUid()/100000)throw new SecurityException("Cross-user receiver query unavailable");
            return new ParceledListSlice<ResolveInfo>(SdApkPackage.resolveReceivers((Intent)a[0],(String)a[1],(Integer)a[2]));
        }
        if(n.equals("getProviderInfo"))return SdApkPackage.providerInfo((ComponentName)a[0],(Integer)a[1]);
        if(n.equals("queryIntentContentProviders")){
            if((Integer)a[3]!=Process.myUid()/100000)throw new SecurityException("Cross-user provider query unavailable");
            return new ParceledListSlice<ResolveInfo>(SdApkPackage.resolveProviders((Intent)a[0],(String)a[1],(Integer)a[2]));
        }
        if(n.equals("queryContentProviders")){
            String proc=(String)a[0];int uid=(Integer)a[1];int flags=(Integer)a[2];
            if(proc!=null&&uid!=Process.myUid())return new ParceledListSlice<ProviderInfo>(Collections.<ProviderInfo>emptyList());
            PackageInfo pkg=SdApkPackage.packageInfo(PackageManager.GET_PROVIDERS|flags);
            ArrayList<ProviderInfo> list=new ArrayList<ProviderInfo>();
            if(pkg.providers!=null)for(ProviderInfo p:pkg.providers)if(proc==null||proc.equals(SdApkPackage.providerProcess(p)))list.add(p);
            return new ParceledListSlice<ProviderInfo>(list);
        }
        if(n.equals("queryIntentActivities"))return new ParceledListSlice<ResolveInfo>(SdApkPackage.resolveActivities((Intent)a[0],(String)a[1],(Integer)a[2]));
        if(n.equals("resolveIntent")){List<ResolveInfo> results=SdApkPackage.resolveActivities((Intent)a[0],(String)a[1],(Integer)a[2]);return results.isEmpty()?null:results.get(0);}
        if(n.equals("resolveContentProvider"))return provider((String)a[0],a.length>1?(Integer)a[1]:0);
        if(n.equals("getInstalledPackages"))return new ParceledListSlice<PackageInfo>(Arrays.asList(info(SdApkPackage.NAME,(Integer)a[0]),info("android",(Integer)a[0])));
        if(n.equals("getPackagesHoldingPermissions")){
            if((Integer)a[2]!=Process.myUid()/100000)throw new SecurityException("Cross-user permission inventory unavailable");
            ArrayList<PackageInfo> result=new ArrayList<PackageInfo>();
            for(String name:(String[])a[0])if(permission(name,SdApkPackage.NAME)==PackageManager.PERMISSION_GRANTED){result.add(info(SdApkPackage.NAME,(Integer)a[1]));break;}
            return new ParceledListSlice<PackageInfo>(result);
        }
        if(n.equals("getInstalledApplications"))return new ParceledListSlice<ApplicationInfo>(Arrays.asList(app(SdApkPackage.NAME),app("android")));
        if(n.equals("getApplicationEnabledSetting")){ApplicationInfo app=app((String)a[0]);if(app==null)throw new IllegalArgumentException("Unknown package");return app.enabled?PackageManager.COMPONENT_ENABLED_STATE_DEFAULT:PackageManager.COMPONENT_ENABLED_STATE_DISABLED;}
        if(n.equals("getComponentEnabledSetting")){
            return SdComponentState.get((ComponentName)a[0],(Integer)a[1]);
        }
        if(n.equals("setComponentEnabledSetting")){
            SdComponentState.set((ComponentName)a[0],(Integer)a[1],(Integer)a[2],(Integer)a[3]);
            return null;
        }
        if(n.equals("canRequestPackageInstalls")){
            if((Integer)a[1]!=Process.myUid()/100000)throw new SecurityException("Cross-user install policy query unavailable");
            if(app((String)a[0])==null)throw new IllegalArgumentException("Unknown package: "+a[0]);
            return "org.saildroid.manager".equals(a[0]);
        }
        if(n.equals("hasSystemFeature")){
            String feature=(String)a[0];
            int reqVersion=(Integer)a[1];
            if (CORE_FEATURES.contains(feature)) return reqVersion <= 0;
            if (PackageManager.FEATURE_SIP.equals(feature)) return reqVersion == 0 && Build.VERSION.SDK_INT == 28 && SdSipService.available();
            if (PackageManager.FEATURE_SIP_VOIP.equals(feature)) return reqVersion == 0 && SdRtp.available();
            if ("android.hardware.microphone".equals(feature)) return reqVersion == 0 && SdAudio.recordingAvailable();
            if(reqVersion!=0||!("android.hardware.camera".equals(feature)||"android.hardware.camera.any".equals(feature)||"android.hardware.camera.front".equals(feature))||!SdCamera.available())return false;
            if("android.hardware.camera.any".equals(feature))return true;
            int facing="android.hardware.camera.front".equals(feature)?android.hardware.Camera.CameraInfo.CAMERA_FACING_FRONT:android.hardware.Camera.CameraInfo.CAMERA_FACING_BACK;
            for(int index=0;index<android.hardware.Camera.getNumberOfCameras();index++){
                android.hardware.Camera.CameraInfo info=new android.hardware.Camera.CameraInfo();android.hardware.Camera.getCameraInfo(index,info);
                if(info.facing==facing)return true;
            }
            return false;
        }
        if(n.equals("getSystemAvailableFeatures")){
            ArrayList<FeatureInfo> list=new ArrayList<FeatureInfo>();
            for(String f:CORE_FEATURES)list.add(featureInfo(f));
            try{if(Build.VERSION.SDK_INT==28&&SdSipService.available())list.add(featureInfo(PackageManager.FEATURE_SIP));}catch(Throwable ignored){}
            try{if(SdRtp.available())list.add(featureInfo(PackageManager.FEATURE_SIP_VOIP));}catch(Throwable ignored){}
            try{if(SdAudio.recordingAvailable())list.add(featureInfo("android.hardware.microphone"));}catch(Throwable ignored){}
            try{if(SdCamera.available())list.add(featureInfo("android.hardware.camera.any"));}catch(Throwable ignored){}
            return new ParceledListSlice<FeatureInfo>(list);
        }
        if(n.equals("checkSignatures")){
            String p1=(String)a[0],p2=(String)a[1];
            if(app(p1)==null||app(p2)==null)return PackageManager.SIGNATURE_UNKNOWN_PACKAGE;
            return p1.equals(p2)?PackageManager.SIGNATURE_MATCH:PackageManager.SIGNATURE_NO_MATCH;
        }
        if(n.equals("checkUidSignatures")){
            int u1=(Integer)a[0],u2=(Integer)a[1];
            if((u1!=Process.myUid()&&u1!=Process.SYSTEM_UID)||(u2!=Process.myUid()&&u2!=Process.SYSTEM_UID))
                return PackageManager.SIGNATURE_UNKNOWN_PACKAGE;
            return u1==u2?PackageManager.SIGNATURE_MATCH:PackageManager.SIGNATURE_NO_MATCH;
        }
        if(n.equals("getTargetSdkVersion")){
            ApplicationInfo ai=app((String)a[0]);
            if(ai==null)throw new RemoteException("Unknown package: "+a[0]);
            return ai.targetSdkVersion;
        }
        if(n.equals("hasSystemUidErrors"))return false;
        if(n.equals("getInstallerPackageName"))return app((String)a[0])==null?null:"org.saildroid.manager";
        if(n.equals("getPermissionControllerPackageName"))return SdActivityHost.PERMISSION_CONTROLLER_PACKAGE;
        if(n.equals("isPackageSuspendedForUser")){if(app((String)a[0])==null)throw new IllegalArgumentException("Unknown package");return false;}
        throw SdRuntimeDiagnostics.unsupported("APK package service",method);
    }
}
