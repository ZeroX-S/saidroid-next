import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.PackageParser;
import android.content.pm.ResolveInfo;
import android.content.pm.ServiceInfo;
import android.content.pm.ProviderInfo;
import android.os.Process;
import java.io.File;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/** Package metadata is parsed from the selected installed APK, never guessed. */
public final class SdApkPackage {
    public static final String NAME=System.getProperty("saidroid.package","");
    public static final String APK=System.getProperty("saidroid.apk","");
    public static final String NATIVE=System.getProperty("saidroid.native","");
    static final String INSTALLED_ABI="arm64-v8a";
    public static final String DATA=System.getProperty("saidroid.data","");
    public static final String[] SPLIT_APKS=parseColonList(System.getProperty("saidroid.split.apks",""));
    public static final String[] SPLIT_NAMES=parseColonList(System.getProperty("saidroid.split.names",""));
    private static String[] parseColonList(String raw){
        if(raw==null||raw.isEmpty())return null;
        String[] parts=raw.split(":");
        ArrayList<String> out=new ArrayList<String>(parts.length);
        for(String p:parts)if(p!=null&&!p.isEmpty())out.add(p);
        return out.isEmpty()?null:out.toArray(new String[out.size()]);
    }
    private static PackageParser.Package parsed;
    private static ApplicationInfo baseAppInfo;
    private static Map<String,PackageParser.Activity> activityIndex;
    private static Map<String,PackageParser.Service> serviceIndex;
    private static Map<String,PackageParser.Activity> receiverIndex;
    private static Map<String,PackageParser.Provider> providerIndex;
    private static Set<String> declaredClassNames;

    public static synchronized PackageParser.Package parsed(){
        if(parsed==null)try{
            if(NAME.isEmpty()||APK.isEmpty())throw new IllegalStateException("saidroid.package and saidroid.apk properties are required");
            File parseTarget=new File(APK);
            if(SPLIT_APKS!=null&&SPLIT_APKS.length>0){
                File canonicalBase=parseTarget.getCanonicalFile();
                if(canonicalBase.getParentFile()!=null&&canonicalBase.getParentFile().isDirectory()){
                    parseTarget=canonicalBase.getParentFile();
                }
            }
            PackageParser.Package pkg=new PackageParser().parsePackage(parseTarget,0);
            if(!NAME.equals(pkg.packageName))throw new SecurityException("APK package differs from its installation record");
            // API28 leaves the implicit application/component process unset.
            // Components without android:process belong to the application's process.
            if(pkg.applicationInfo.processName==null)pkg.applicationInfo.processName=NAME;
            String defaultProcess=pkg.applicationInfo.processName;
            for(PackageParser.Activity activity:pkg.activities)
                if(activity.info.processName==null)activity.info.processName=defaultProcess;
            for(PackageParser.Service service:pkg.services)
                if(service.info.processName==null)service.info.processName=defaultProcess;
            for(PackageParser.Activity receiver:pkg.receivers)
                if(receiver.info.processName==null)receiver.info.processName=defaultProcess;
            for(PackageParser.Provider provider:pkg.providers)
                if(provider.info.processName==null)provider.info.processName=defaultProcess;

            Map<String,PackageParser.Activity> actMap=new HashMap<String,PackageParser.Activity>(pkg.activities.size()*2+1);
            Map<String,PackageParser.Service> svcMap=new HashMap<String,PackageParser.Service>(pkg.services.size()*2+1);
            Map<String,PackageParser.Activity> rcvMap=new HashMap<String,PackageParser.Activity>(pkg.receivers.size()*2+1);
            Map<String,PackageParser.Provider> prvMap=new HashMap<String,PackageParser.Provider>(pkg.providers.size()*2+1);
            Set<String> allNames=new HashSet<String>((pkg.activities.size()+pkg.services.size()+pkg.receivers.size()+pkg.providers.size())*2+1);
            for(PackageParser.Activity a:pkg.activities){if(!actMap.containsKey(a.info.name))actMap.put(a.info.name,a);allNames.add(a.info.name);}
            for(PackageParser.Service s:pkg.services){if(!svcMap.containsKey(s.info.name))svcMap.put(s.info.name,s);allNames.add(s.info.name);}
            for(PackageParser.Activity r:pkg.receivers){if(!rcvMap.containsKey(r.info.name))rcvMap.put(r.info.name,r);allNames.add(r.info.name);}
            for(PackageParser.Provider p:pkg.providers){if(!prvMap.containsKey(p.info.name))prvMap.put(p.info.name,p);allNames.add(p.info.name);}

            ApplicationInfo proto=new ApplicationInfo(pkg.applicationInfo);
            proto.uid=Process.myUid();
            proto.deviceProtectedDataDir=DATA+"/device-protected";
            proto.credentialProtectedDataDir=DATA;
            proto.sourceDir=proto.publicSourceDir=APK;
            if(SPLIT_APKS!=null&&SPLIT_APKS.length>0){
                proto.splitSourceDirs=SPLIT_APKS.clone();
                proto.splitPublicSourceDirs=SPLIT_APKS.clone();
                if(pkg.splitNames!=null&&pkg.splitNames.length==SPLIT_APKS.length){
                    proto.splitNames=pkg.splitNames.clone();
                }else if(SPLIT_NAMES!=null&&SPLIT_NAMES.length==SPLIT_APKS.length){
                    proto.splitNames=SPLIT_NAMES.clone();
                }
                if(pkg.applicationInfo!=null){
                    proto.splitDependencies=pkg.applicationInfo.splitDependencies;
                    proto.splitClassLoaderNames=pkg.applicationInfo.splitClassLoaderNames!=null
                            ?pkg.applicationInfo.splitClassLoaderNames.clone():null;
                }
            }
            proto.nativeLibraryDir=NATIVE;
            proto.primaryCpuAbi=INSTALLED_ABI;
            proto.dataDir=DATA;
            if(proto.className==null)proto.className="android.app.Application";
            if(proto.processName==null)proto.processName=NAME;
            proto.metaData=pkg.mAppMetaData;
            proto.flags|=ApplicationInfo.FLAG_INSTALLED|SdGmsPolicy.extraAppFlags(NAME);
            SdSharedLibraries.apply(proto,pkg);

            activityIndex=actMap;
            serviceIndex=svcMap;
            receiverIndex=rcvMap;
            providerIndex=prvMap;
            declaredClassNames=allNames;
            baseAppInfo=proto;
            parsed=pkg;
        }catch(Exception failure){throw new IllegalStateException("Cannot read installed APK metadata",failure);}
        return parsed;
    }

    public static ApplicationInfo applicationInfo(){
        parsed();
        ApplicationInfo result=new ApplicationInfo(baseAppInfo);
        result.metaData=baseAppInfo.metaData;
        result.sharedLibraryFiles=baseAppInfo.sharedLibraryFiles!=null?baseAppInfo.sharedLibraryFiles.clone():null;
        result.splitNames=baseAppInfo.splitNames!=null?baseAppInfo.splitNames.clone():null;
        result.splitSourceDirs=baseAppInfo.splitSourceDirs!=null?baseAppInfo.splitSourceDirs.clone():null;
        result.splitPublicSourceDirs=baseAppInfo.splitPublicSourceDirs!=null?baseAppInfo.splitPublicSourceDirs.clone():null;
        result.splitClassLoaderNames=baseAppInfo.splitClassLoaderNames!=null?baseAppInfo.splitClassLoaderNames.clone():null;
        result.splitDependencies=baseAppInfo.splitDependencies;
        return result;
    }

    public static String processName(){
        PackageParser.Package pkg=parsed();
        String main=pkg.applicationInfo.processName;if(main==null)main=NAME;
        String requested=System.getProperty("saidroid.process"),service=System.getProperty("saidroid.service"),activity=System.getProperty("saidroid.activity"),provider=System.getProperty("saidroid.provider"),receiver=System.getProperty("saidroid.receiver");
        if(requested==null)return main;
        boolean declared=false;
        if(service!=null){PackageParser.Service s=serviceIndex.get(service);if(s!=null&&requested.equals(s.info.processName))declared=true;}
        if(!declared&&activity!=null){PackageParser.Activity a=activityIndex.get(activity);if(a!=null&&requested.equals(a.info.processName))declared=true;}
        if(!declared&&provider!=null){PackageParser.Provider p=providerIndex.get(provider);if(p!=null&&requested.equals(providerProcess(p.info)))declared=true;}
        if(!declared&&receiver!=null){PackageParser.Activity r=receiverIndex.get(receiver);if(r!=null&&requested.equals(r.info.processName))declared=true;}
        boolean headless=Boolean.getBoolean("saidroid.headless");
        if(!declared||(!headless&&requested.equals(main)))throw new SecurityException("Secondary process differs from its declared component");
        return requested;
    }

    public static String providerProcess(ProviderInfo info){
        if(info.processName!=null)return info.processName;
        parsed();
        return baseAppInfo.processName;
    }

    private static boolean includeDisabled(int flags){
        return (flags&(PackageManager.GET_DISABLED_COMPONENTS|PackageManager.MATCH_DISABLED_COMPONENTS))!=0;
    }

    public static boolean hasDeclaredComponent(ComponentName component){
        if(component==null||!NAME.equals(component.getPackageName()))return false;
        String cls=component.getClassName();
        if(SdDocumentPicker.class.getName().equals(cls)||SdCameraCapture.class.getName().equals(cls))return true;
        parsed();
        return declaredClassNames.contains(cls);
    }

    private static ActivityInfo activity(PackageParser.Activity source,ApplicationInfo sharedAppInfo,boolean enabled){
        ActivityInfo result=new ActivityInfo(source.info);
        result.enabled=enabled;
        result.applicationInfo=sharedAppInfo!=null?sharedAppInfo:applicationInfo();
        if(result.processName==null)result.processName=result.applicationInfo.processName!=null?result.applicationInfo.processName:NAME;
        result.metaData=source.metaData;
        return result;
    }

    private static ServiceInfo service(PackageParser.Service source,ApplicationInfo sharedAppInfo,boolean enabled){
        ServiceInfo result=new ServiceInfo(source.info);
        result.enabled=enabled;
        result.applicationInfo=sharedAppInfo!=null?sharedAppInfo:applicationInfo();
        if(result.processName==null)result.processName=result.applicationInfo.processName!=null?result.applicationInfo.processName:NAME;
        result.metaData=source.metaData;
        return result;
    }

    private static ProviderInfo provider(PackageParser.Provider source,ApplicationInfo sharedAppInfo,boolean enabled){
        ProviderInfo result=new ProviderInfo(source.info);
        result.enabled=enabled;
        result.applicationInfo=sharedAppInfo!=null?sharedAppInfo:applicationInfo();
        if(result.processName==null)result.processName=result.applicationInfo.processName!=null?result.applicationInfo.processName:NAME;
        result.metaData=source.metaData;
        return result;
    }

    public static ActivityInfo activityInfo(ComponentName component,int flags){
        if(component!=null&&NAME.equals(component.getPackageName())&&SdDocumentPicker.class.getName().equals(component.getClassName()))return SdDocumentPicker.activityInfo();
        if(component!=null&&NAME.equals(component.getPackageName())&&SdCameraCapture.class.getName().equals(component.getClassName()))return SdCameraCapture.activityInfo();
        if(component!=null&&SdPermissionController.PACKAGE.equals(component.getPackageName())&&SdPermissionController.class.getName().equals(component.getClassName()))return SdPermissionController.settingsActivityInfo();
        if(component!=null&&SdExternalIntents.PACKAGE.equals(component.getPackageName())){
            if(SdExternalIntents.URL_CLASS.equals(component.getClassName()))return SdExternalIntents.activityInfo(SdExternalIntents.URL_CLASS,"Sailfish 浏览器");
            if(SdExternalIntents.SETTINGS_CLASS.equals(component.getClassName()))return SdExternalIntents.activityInfo(SdExternalIntents.SETTINGS_CLASS,"系统设置");
            if(SdExternalIntents.SHARE_CLASS.equals(component.getClassName()))return SdExternalIntents.activityInfo(SdExternalIntents.SHARE_CLASS,"Sailfish 分享");
            if(SdExternalIntents.INSTALLER_CLASS.equals(component.getClassName()))return SdExternalIntents.activityInfo(SdExternalIntents.INSTALLER_CLASS,"SailDroid 应用安装器");
            if(SdExternalIntents.HOME_CLASS.equals(component.getClassName()))return SdExternalIntents.activityInfo(SdExternalIntents.HOME_CLASS,"Android System");
        }
        if(component==null||!NAME.equals(component.getPackageName()))return null;
        parsed();
        PackageParser.Activity candidate=activityIndex.get(component.getClassName());
        if(candidate!=null){
            boolean enabled=SdComponentState.enabled(component,candidate.info.enabled);
            return enabled||includeDisabled(flags)?activity(candidate,null,enabled):null;
        }
        return null;
    }

    public static ServiceInfo serviceInfo(ComponentName component,int flags){
        if(component==null)return null;
        if(!NAME.equals(component.getPackageName()))return SdIntentRegistry.resolveServiceInfo(component,NAME);
        parsed();
        PackageParser.Service source=serviceIndex.get(component.getClassName());
        if(source!=null){
            boolean enabled=SdComponentState.enabled(component,source.info.enabled);
            return enabled||includeDisabled(flags)?service(source,null,enabled):null;
        }
        return null;
    }

    public static List<ResolveInfo> resolveServices(Intent intent,String type,int flags){
        ArrayList<ResolveInfo> result=new ArrayList<ResolveInfo>();
        if(intent.getComponent()!=null){ServiceInfo info=serviceInfo(intent.getComponent(),flags);if(info!=null){ResolveInfo item=new ResolveInfo();item.serviceInfo=info;result.add(item);}return result;}
        if(intent.getPackage()!=null&&!NAME.equals(intent.getPackage())){
            result.addAll(SdIntentRegistry.queryServices(intent,type,NAME,flags));
            return result;
        }
        SdComponentState.Snapshot states=new SdComponentState.Snapshot();
        for(PackageParser.Service source:parsed().services){
            boolean enabled=states.enabled(source.info.name,source.info.enabled);
            if(!enabled&&!includeDisabled(flags))continue;
            for(PackageParser.ServiceIntentInfo filter:source.intents){
                int match=filter.match(intent.getAction(),type,intent.getScheme(),intent.getData(),intent.getCategories(),"SailDroidService");
                if(match>=0){
                    ResolveInfo item=new ResolveInfo();
                    item.serviceInfo=service(source,null,enabled);
                    item.filter=filter;
                    item.match=match;
                    item.priority=filter.getPriority();
                    result.add(item);
                    break;
                }
            }
        }
        if(intent.getPackage()==null){
            result.addAll(SdIntentRegistry.queryServices(intent,type,NAME,flags));
        }
        return result;
    }

    public static ActivityInfo receiverInfo(ComponentName component,int flags){
        if(component==null)return null;
        if(!NAME.equals(component.getPackageName()))return SdIntentRegistry.resolveReceiverInfo(component,NAME);
        parsed();
        PackageParser.Activity source=receiverIndex.get(component.getClassName());
        if(source!=null){
            boolean enabled=SdComponentState.enabled(component,source.info.enabled);
            return enabled||includeDisabled(flags)?activity(source,null,enabled):null;
        }
        return null;
    }

    public static List<ResolveInfo> resolveReceivers(Intent intent,String type,int flags){
        ArrayList<ResolveInfo> result=new ArrayList<ResolveInfo>();
        if(intent.getComponent()!=null){
            ActivityInfo info=receiverInfo(intent.getComponent(),flags);
            if(info!=null){ResolveInfo item=new ResolveInfo();item.activityInfo=info;result.add(item);}
            return result;
        }
        if(intent.getPackage()!=null&&!NAME.equals(intent.getPackage())){
            result.addAll(SdIntentRegistry.queryReceivers(intent,type,NAME,flags));
            return result;
        }
        SdComponentState.Snapshot states=new SdComponentState.Snapshot();
        for(PackageParser.Activity source:parsed().receivers){
            boolean enabled=states.enabled(source.info.name,source.info.enabled);
            if(!enabled&&!includeDisabled(flags))continue;
            for(PackageParser.ActivityIntentInfo filter:source.intents){
                int match=filter.match(intent.getAction(),type,intent.getScheme(),intent.getData(),intent.getCategories(),"SailDroidReceiver");
                if(match>=0){
                    ResolveInfo item=new ResolveInfo();
                    item.activityInfo=activity(source,null,enabled);
                    item.filter=filter;
                    item.match=match;
                    item.priority=filter.getPriority();
                    result.add(item);
                    break;
                }
            }
        }
        if(intent.getPackage()==null){
            result.addAll(SdIntentRegistry.queryReceivers(intent,type,NAME,flags));
        }
        return result;
    }

    public static ProviderInfo providerInfo(ComponentName component,int flags){
        if(component==null)return null;
        if(!NAME.equals(component.getPackageName()))return SdIntentRegistry.resolveProviderInfo(component,NAME);
        parsed();
        PackageParser.Provider source=providerIndex.get(component.getClassName());
        if(source!=null){
            boolean enabled=SdComponentState.enabled(component,source.info.enabled);
            return enabled||includeDisabled(flags)?provider(source,null,enabled):null;
        }
        return null;
    }

    public static List<ResolveInfo> resolveProviders(Intent intent,String type,int flags){
        ArrayList<ResolveInfo> result=new ArrayList<ResolveInfo>();
        if(intent.getComponent()!=null){
            ProviderInfo info=providerInfo(intent.getComponent(),flags);
            if(info!=null){ResolveInfo item=new ResolveInfo();item.providerInfo=info;result.add(item);}
            return result;
        }
        if(intent.getPackage()!=null&&!NAME.equals(intent.getPackage()))return result;
        SdComponentState.Snapshot states=new SdComponentState.Snapshot();
        for(PackageParser.Provider source:parsed().providers){
            boolean enabled=states.enabled(source.info.name,source.info.enabled);
            if(!enabled&&!includeDisabled(flags))continue;
            for(PackageParser.ProviderIntentInfo filter:source.intents){
                int match=filter.match(intent.getAction(),type,intent.getScheme(),intent.getData(),intent.getCategories(),"SailDroidProvider");
                if(match>=0){
                    ResolveInfo item=new ResolveInfo();
                    item.providerInfo=provider(source,null,enabled);
                    item.filter=filter;
                    item.match=match;
                    item.priority=filter.getPriority();
                    result.add(item);
                    break;
                }
            }
        }
        return result;
    }

    public static List<ResolveInfo> resolveActivities(Intent intent,String type,int flags){
        List<ResolveInfo> result=new ArrayList<ResolveInfo>();
        Intent unwrapped=SdExternalIntents.unwrapChooser(intent);
        ResolveInfo settings=SdPermissionController.resolveSettings(unwrapped);if(settings!=null){result.add(settings);return result;}
        if(intent.getComponent()==null&&(intent.getPackage()==null||!NAME.equals(intent.getPackage()))
                &&SdExternalIntents.isInstallPackageIntent(unwrapped,type)){
            ResolveInfo installer=SdExternalIntents.resolve(unwrapped,type);
            if(installer!=null){result.add(installer);return result;}
        }
        if(intent.getComponent()!=null){
            ActivityInfo info=activityInfo(intent.getComponent(),flags);
            if(info!=null){ResolveInfo resolved=new ResolveInfo();resolved.activityInfo=info;result.add(resolved);return result;}
            List<ResolveInfo> cross=SdIntentRegistry.query(intent,type,NAME,flags);
            if(!cross.isEmpty()){result.addAll(cross);return result;}
            ResolveInfo external=SdExternalIntents.resolve(intent,type);
            if(external!=null)result.add(external);
            return result;
        }
        if(intent.getPackage()!=null&&!NAME.equals(intent.getPackage())){
            List<ResolveInfo> cross=SdIntentRegistry.query(intent,type,NAME,flags);
            if(!cross.isEmpty()){result.addAll(cross);return result;}
            ResolveInfo external=SdExternalIntents.resolve(intent,type);
            if(external!=null)result.add(external);
            return result;
        }
        SdComponentState.Snapshot states=new SdComponentState.Snapshot();
        for(PackageParser.Activity candidate:parsed().activities){
            boolean enabled=states.enabled(candidate.info.name,candidate.info.enabled);
            if(!enabled&&!includeDisabled(flags))continue;
            for(PackageParser.ActivityIntentInfo filter:candidate.intents){
                if((flags&PackageManager.MATCH_DEFAULT_ONLY)!=0&&!filter.hasCategory(Intent.CATEGORY_DEFAULT))continue;
                int match=filter.match(intent.getAction(),type,intent.getScheme(),intent.getData(),intent.getCategories(),"SailDroidIntent");
                if(match>=0){
                    ResolveInfo resolved=new ResolveInfo();
                    resolved.activityInfo=activity(candidate,null,enabled);
                    resolved.match=match;
                    resolved.priority=filter.getPriority();
                    resolved.filter=filter;
                    result.add(resolved);
                    break;
                }
            }
        }
        if(result.isEmpty()){ResolveInfo document=SdDocumentPicker.resolve(intent,type);if(document!=null)result.add(document);}
        if(result.isEmpty()){ResolveInfo capture=SdCameraCapture.resolve(intent,type);if(capture!=null)result.add(capture);}
        if(result.isEmpty()){
            List<ResolveInfo> cross=SdIntentRegistry.query(unwrapped,type,NAME,flags);
            if(!cross.isEmpty())result.addAll(cross);
        }
        if(result.isEmpty()){ResolveInfo external=SdExternalIntents.resolve(intent,type);if(external!=null)result.add(external);}
        return result;
    }

    private static SdAppPermissions cachedPermissions;
    private static synchronized SdAppPermissions permissions()throws Exception{
        if(cachedPermissions==null)cachedPermissions=new SdAppPermissions(APK,NAME);
        return cachedPermissions;
    }

    public static PackageInfo packageInfo(int flags){
        PackageParser.Package source=parsed();
        ApplicationInfo app=applicationInfo();
        PackageInfo result=new PackageInfo();
        result.packageName=NAME;result.versionCode=source.mVersionCode;result.versionName=source.mVersionName;result.applicationInfo=app;result.installLocation=source.installLocation;
        long installTs=SdGmsPolicy.installTimestamp(APK);
        result.firstInstallTime=installTs;
        result.lastUpdateTime=installTs;
        if(app.splitNames!=null&&app.splitNames.length>0){
            result.splitNames=app.splitNames.clone();
            if(source.splitRevisionCodes!=null&&source.splitRevisionCodes.length==app.splitNames.length){
                result.splitRevisionCodes=source.splitRevisionCodes.clone();
            }
        }
        if((flags&PackageManager.GET_INSTRUMENTATION)!=0){java.util.ArrayList<android.content.pm.InstrumentationInfo> entries=new java.util.ArrayList<android.content.pm.InstrumentationInfo>();for(PackageParser.Instrumentation item:source.instrumentation)entries.add(SdInstrumentation.info(new ComponentName(NAME,item.info.name)));result.instrumentation=entries.toArray(new android.content.pm.InstrumentationInfo[entries.size()]);}
        SdComponentState.Snapshot states=new SdComponentState.Snapshot();
        boolean includeDisabled=includeDisabled(flags);
        if((flags&PackageManager.GET_ACTIVITIES)!=0){
            ArrayList<ActivityInfo> entries=new ArrayList<ActivityInfo>(source.activities.size());
            for(PackageParser.Activity entry:source.activities){
                boolean enabled=states.enabled(entry.info.name,entry.info.enabled);
                if(enabled||includeDisabled)entries.add(activity(entry,app,enabled));
            }
            result.activities=entries.toArray(new ActivityInfo[entries.size()]);
        }
        if((flags&PackageManager.GET_RECEIVERS)!=0){
            ArrayList<ActivityInfo> entries=new ArrayList<ActivityInfo>(source.receivers.size());
            for(PackageParser.Activity entry:source.receivers){
                boolean enabled=states.enabled(entry.info.name,entry.info.enabled);
                if(enabled||includeDisabled)entries.add(activity(entry,app,enabled));
            }
            result.receivers=entries.toArray(new ActivityInfo[entries.size()]);
        }
        if((flags&PackageManager.GET_SERVICES)!=0){
            ArrayList<ServiceInfo> entries=new ArrayList<ServiceInfo>(source.services.size());
            for(PackageParser.Service entry:source.services){
                boolean enabled=states.enabled(entry.info.name,entry.info.enabled);
                if(enabled||includeDisabled)entries.add(service(entry,app,enabled));
            }
            result.services=entries.toArray(new ServiceInfo[entries.size()]);
        }
        if((flags&PackageManager.GET_PROVIDERS)!=0){
            ArrayList<ProviderInfo> entries=new ArrayList<ProviderInfo>(source.providers.size());
            for(PackageParser.Provider entry:source.providers){
                boolean enabled=states.enabled(entry.info.name,entry.info.enabled);
                if(enabled||includeDisabled)entries.add(provider(entry,app,enabled));
            }
            result.providers=entries.toArray(new ProviderInfo[entries.size()]);
        }
        if((flags&PackageManager.GET_PERMISSIONS)!=0){
            result.requestedPermissions=source.requestedPermissions.toArray(new String[source.requestedPermissions.size()]);
            result.requestedPermissionsFlags=new int[result.requestedPermissions.length];
            try{
                SdAppPermissions permissions=permissions();
                for(int index=0;index<result.requestedPermissions.length;index++)result.requestedPermissionsFlags[index]=PackageInfo.REQUESTED_PERMISSION_REQUIRED|(permissions.holds(result.requestedPermissions[index])?PackageInfo.REQUESTED_PERMISSION_GRANTED:0);
            }catch(Exception failure){throw new IllegalStateException("Cannot read package permission flags",failure);}
        }
        if((flags&(PackageManager.GET_SIGNATURES|PackageManager.GET_SIGNING_CERTIFICATES))!=0){
            synchronized(SdApkPackage.class){
                android.content.pm.Signature[] spoofed=SdGmsPolicy.isFakeSignatureAllowed(NAME)
                        ?SdGmsPolicy.resolveSpoofedSignatures(NAME,source.mAppMetaData,APK):null;
                if(spoofed!=null&&spoofed.length>0){
                    if((flags&PackageManager.GET_SIGNATURES)!=0)result.signatures=spoofed.clone();
                    if((flags&PackageManager.GET_SIGNING_CERTIFICATES)!=0){
                        try{result.signingInfo=new android.content.pm.SigningInfo(new PackageParser.SigningDetails(spoofed,2));}
                        catch(Throwable ignored){result.signingInfo=new android.content.pm.SigningInfo(new PackageParser.SigningDetails(spoofed,2,new android.util.ArraySet<java.security.PublicKey>(),null,null));}
                    }
                }else{
                    try{if(source.mSigningDetails==PackageParser.SigningDetails.UNKNOWN)PackageParser.collectCertificates(source,false);}
                    catch(Exception failure){throw new IllegalStateException("Cannot verify application signing certificates",failure);}
                    if((flags&PackageManager.GET_SIGNATURES)!=0){
                        if(source.mSigningDetails.hasPastSigningCertificates()&&source.mSigningDetails.pastSigningCertificates!=null&&source.mSigningDetails.pastSigningCertificates.length>0){
                            result.signatures=new android.content.pm.Signature[]{source.mSigningDetails.pastSigningCertificates[0]};
                        }else if(source.mSigningDetails.signatures!=null){
                            result.signatures=source.mSigningDetails.signatures.clone();
                        }
                    }
                    if((flags&PackageManager.GET_SIGNING_CERTIFICATES)!=0)result.signingInfo=new android.content.pm.SigningInfo(source.mSigningDetails);
                }
            }
        }
        return result;
    }
}
