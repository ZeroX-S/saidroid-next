import android.app.*;
import android.app.servertransaction.*;
import android.content.*;
import android.content.pm.*;
import android.content.res.*;
import android.os.*;
import android.os.Process;
import com.android.internal.content.ReferrerIntent;
import java.lang.reflect.*;
import java.util.*;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.atomic.AtomicInteger;

/** Real API 28 ActivityThread lifecycle, hosted asynchronously behind Wayland. */
public final class SdActivityHost {
    // Process-local endpoint for PackageManager.buildRequestPermissionsIntent.
    static final String PERMISSION_CONTROLLER_PACKAGE="org.saildroid.permissioncontroller";
    static final long TRANSITION_DRAW_TIMEOUT_MS=5000L;
    // Matches AOSP ActivityStackSupervisor.IDLE_TIMEOUT for remote launch completion.
    static final long REMOTE_LAUNCH_TIMEOUT_MS=10000L;
    static final int REMOTE_MAIN_PROBE_TIMEOUT_MS=3500;
    static final int REMOTE_UNRESPONSIVE_STRIKES=3;
    static final int REMOTE_MAX_PROGRESS_EXTENSIONS=6;
    private static final List<Entry> stack=Collections.synchronizedList(new ArrayList<Entry>());
    private static final ArrayList<Entry> pendingStops=new ArrayList<Entry>();
    private static final CopyOnWriteArrayList<Entry> pendingDestroys=new CopyOnWriteArrayList<Entry>();
    private static Handler transitionHandler;
    private static final Runnable transitionTimeoutRunnable=new Runnable(){
        public void run(){flushPendingTransitions("draw-timeout",false);}
    };
    private static volatile boolean hostVisible=true;
    private static volatile boolean foregroundWindowDrawn;
    static boolean hasForegroundWindow(){return hostVisible&&foregroundWindowDrawn;}
    private static volatile boolean mainTaskClosed;
    private static volatile boolean embeddedHiddenByLocal;
    private static volatile boolean excludeFromRecents;
    private static long pendingCoverSeq;
    private static boolean pendingCoverActive;
    private static SdCoverSnapshot.Frame pendingCoverBase;
    private static SdCoverSnapshot.Frame recentEmbeddedCover;
    private static boolean recentEmbeddedCoverOpaque;
    private static long recentEmbeddedCoverMs;
    private static Configuration currentDisplayConfiguration;
    private static int ident;
    private static boolean closeWhenReady;
    private static final AtomicInteger pendingStarts=new AtomicInteger();
    private static android.net.Uri pendingInstallerUri;
    private static final CopyOnWriteArrayList<Remote> remoteActivities=new CopyOnWriteArrayList<Remote>();
    private static volatile Method cachedGetActivityClientMethod;
    private static volatile Method cachedGetLifecycleStateMethod;
    private static volatile Class<?> cachedLifecycleRecordClass;
    private static volatile Method cachedSetLocationForegroundMethod;
    private static volatile boolean locationForegroundResolved;
    private static final IBinder appTask=new IAppTask.Stub(){
        @Override public void finishAndRemoveTask(){
            if(Looper.myLooper()==Looper.getMainLooper())closeTask();
            else post(new Runnable(){public void run(){closeTask();}});
        }
        @Override public ActivityManager.RecentTaskInfo getTaskInfo(){
            return recentTaskInfo();
        }
        @Override public void moveToFront(){
            post(new Runnable(){public void run(){
                hostVisibility(true);
                org.saildroid.host.HostApi.activateSelf();
            }});
        }
        @Override public int startActivity(IBinder whoThread,String callingPackage,Intent intent,String resolvedType,Bundle bOptions){
            if(!SdApkPackage.NAME.equals(callingPackage))throw new SecurityException("AppTask caller package differs");
            if(intent==null)throw new IllegalArgumentException("Activity Intent required");
            Intent copy=new Intent(intent);
            if(resolvedType!=null)copy.setDataAndType(copy.getData(),resolvedType);
            requestStart(copy,null,null,-1);
            return ActivityManager.START_SUCCESS;
        }
        @Override public void setExcludeFromRecents(boolean exclude){
            excludeFromRecents=exclude;
        }
    };
    private static final class Remote {
        Entry caller;ActivityInfo info;String who;int requestCode;IBinder callbackToken;
        volatile boolean awaiting=true,ready,backgrounded,embedded,opaque=true,probing;
        int unresponsiveStrikes,progressExtensions;
        Runnable watchdog;
    }
    private static boolean remoteLaunchPending(){for(Remote r:remoteActivities)if(r.awaiting)return true;return false;}
    private static boolean hasLiveEmbeddedRemote(){
        for(Remote r:remoteActivities)if(r.embedded&&r.ready&&!r.backgrounded)return true;
        return false;
    }
    private static boolean hasAnyEmbeddedRemote(){
        for(Remote r:remoteActivities)if(r.embedded&&(r.awaiting||r.ready)&&!r.backgrounded)return true;
        return false;
    }
    public static boolean hasActiveEmbeddedRemote(){
        if(isMainProcess()&&embeddedHiddenByLocal)return false;
        return hasLiveEmbeddedRemote();
    }
    public static boolean hasPendingOrActiveEmbeddedRemote(){
        if(isMainProcess()&&embeddedHiddenByLocal)return false;
        return hasAnyEmbeddedRemote();
    }
    private static Remote topActiveEmbeddedRemote(){
        if(isMainProcess()&&embeddedHiddenByLocal)return null;
        for(int i=remoteActivities.size()-1;i>=0;i--){
            Remote r=remoteActivities.get(i);
            if(r.embedded&&r.ready&&!r.backgrounded)return r;
        }
        return null;
    }
    private static boolean hasRemainingAboveEmbedded(){
        for(Entry item:stack){
            if(item.aboveEmbedded&&(item.activity==null||!item.activity.isFinishing()))return true;
        }
        return false;
    }
    private static boolean hasLiveIndependentRemote(){
        for(Remote r:remoteActivities)if(!r.embedded&&(r.awaiting||r.ready))return true;
        return false;
    }
    private static boolean hasReadyRemoteForProcess(String processName){
        if(processName==null)return false;
        for(Remote r:remoteActivities)if(processName.equals(r.info.processName)&&r.ready&&!r.backgrounded)return true;
        return false;
    }
    private static void cancelRemoteWatchdog(Remote remote){
        if(remote==null||remote.watchdog==null)return;
        if(transitionHandler!=null)transitionHandler.removeCallbacks(remote.watchdog);
        remote.watchdog=null;
        remote.probing=false;
    }
    private static void scheduleRemoteWatchdog(final Remote remote){
        cancelRemoteWatchdog(remote);
        if(!remoteActivities.contains(remote)||!remote.awaiting||remote.ready||remote.backgrounded)return;
        final Runnable task=new Runnable(){
            public void run(){
                if(remote.watchdog!=this)return;
                remote.watchdog=null;
                if(!remoteActivities.contains(remote)||!remote.awaiting||remote.ready||remote.backgrounded||remote.probing)return;
                remote.probing=true;
                try{
                SdRemoteActivities.probeMainLooper(remote.callbackToken,REMOTE_MAIN_PROBE_TIMEOUT_MS,new SdRemoteActivities.ProbeCallback(){
                    public void onResult(boolean responsive,boolean transportTimeout){
                        onResult(responsive,transportTimeout,false);
                    }
                    public void onResult(boolean responsive,boolean transportTimeout,boolean progressed){
                        remote.probing=false;
                        if(!remoteActivities.contains(remote)||!remote.awaiting||remote.ready||remote.backgrounded)return;
                        if(responsive){
                            remote.unresponsiveStrikes=0;
                            remote.progressExtensions=0;
                            System.err.println("SDACTIVITY=remote_launch_slow|class="+remote.info.name
                                    +"|process="+remote.info.processName+"|main_responsive=true");
                            scheduleRemoteWatchdog(remote);
                            return;
                        }
                        if(progressed&&remote.progressExtensions<REMOTE_MAX_PROGRESS_EXTENSIONS){
                            remote.unresponsiveStrikes=0;
                            remote.progressExtensions++;
                            System.err.println("SDACTIVITY=remote_launch_slow|class="+remote.info.name
                                    +"|process="+remote.info.processName+"|main_responsive=false|progress=true"
                                    +"|ext="+remote.progressExtensions+"/"+REMOTE_MAX_PROGRESS_EXTENSIONS
                                    +"|transport_timeout="+transportTimeout);
                            scheduleRemoteWatchdog(remote);
                            return;
                        }
                        remote.unresponsiveStrikes++;
                        if(remote.unresponsiveStrikes<REMOTE_UNRESPONSIVE_STRIKES){
                            System.err.println("SDACTIVITY=remote_launch_slow|class="+remote.info.name
                                    +"|process="+remote.info.processName+"|main_responsive=false|progress="+progressed
                                    +"|strike="+remote.unresponsiveStrikes+"/"+REMOTE_UNRESPONSIVE_STRIKES
                                    +"|ext="+remote.progressExtensions
                                    +"|transport_timeout="+transportTimeout);
                            scheduleRemoteWatchdog(remote);
                            return;
                        }
                        boolean targetIsMain=SdApkPackage.NAME.equals(remote.info.processName);
                        boolean reap=!targetIsMain&&!hasReadyRemoteForProcess(remote.info.processName);
                        System.err.println("SDACTIVITY=remote_launch_unresponsive|class="+remote.info.name
                                +"|process="+remote.info.processName+"|embedded="+remote.embedded
                                +"|strikes="+remote.unresponsiveStrikes+"|ext="+remote.progressExtensions
                                +"|transport_timeout="+transportTimeout+"|reap="+reap);
                        if(reap)SdRemoteActivities.reapUnresponsive(remote.callbackToken,transportTimeout);
                        completeRemote(remote,Activity.RESULT_CANCELED,null,hostVisible);
                    }
                });
                }catch(RuntimeException probeFailure){
                    remote.probing=false;
                    scheduleRemoteWatchdog(remote);
                }
            }
        };
        remote.watchdog=task;
        transitionQueue().postDelayed(task,REMOTE_LAUNCH_TIMEOUT_MS);
    }
    private static boolean isMainProcess(){
        String proc=SdApkPackage.processName();
        return proc==null||proc.isEmpty()||SdApkPackage.NAME.equals(proc);
    }
    private static volatile List<ActivityManager.RunningTaskInfo> taskSnapshot=Collections.emptyList();
    private static void refreshTask(){
        Entry base,top;
        int size;
        synchronized(stack){
            size=stack.size();
            if(size==0){foregroundWindowDrawn=false;taskSnapshot=Collections.emptyList();return;}
            base=stack.get(0);top=stack.get(size-1);
        }
        ActivityManager.RunningTaskInfo task=new ActivityManager.RunningTaskInfo();
        task.id=1;
        task.baseActivity=new ComponentName(base.info.packageName,base.info.name);
        task.topActivity=new ComponentName(top.info.packageName,top.info.name);task.numActivities=size;
        for(Remote remote:remoteActivities)if(remote.ready&&!remote.backgrounded){task.topActivity=new ComponentName(remote.info.packageName,remote.info.name);task.numActivities++;}
        task.lastActiveTime=android.os.SystemClock.elapsedRealtime();task.configuration.setTo(displayConfiguration());
        taskSnapshot=Collections.singletonList(task);
    }
    public static IBinder appTaskBinder(){return appTask;}
    private static ActivityManager.RecentTaskInfo recentTaskInfo(){
        ActivityManager.RecentTaskInfo info=new ActivityManager.RecentTaskInfo();
        info.userId=Process.myUid()/100000;
        info.configuration.setTo(displayConfiguration());
        Entry base,top;
        int size;
        Intent baseIntentCopy;
        IBinder topToken;
        synchronized(stack){
            size=stack.size();
            if(size==0){
                info.id=-1;
                info.persistentId=-1;
                info.numActivities=0;
                return info;
            }
            base=stack.get(0);top=stack.get(size-1);
            baseIntentCopy=base.intent!=null?new Intent(base.intent):null;
            topToken=top.token;
        }
        info.id=1;
        info.persistentId=1;
        info.baseIntent=baseIntentCopy!=null?baseIntentCopy:new Intent().setComponent(new ComponentName(base.info.packageName,base.info.name));
        info.baseActivity=new ComponentName(base.info.packageName,base.info.name);
        info.realActivity=info.baseActivity;
        info.topActivity=new ComponentName(top.info.packageName,top.info.name);
        info.numActivities=size;
        for(Remote remote:remoteActivities)if(remote.ready&&!remote.backgrounded){
            info.topActivity=new ComponentName(remote.info.packageName,remote.info.name);
            info.numActivities++;
        }
        info.lastActiveTime=SystemClock.elapsedRealtime();
        try{info.taskDescription=SdServices.getActivityTaskDescription(topToken);}
        catch(RuntimeException unregistered){info.taskDescription=new ActivityManager.TaskDescription();}
        return info;
    }
    public static List<ActivityManager.RecentTaskInfo> recentTasks(int maximum,int flags){
        if(maximum<=0||stack.isEmpty())return new ArrayList<ActivityManager.RecentTaskInfo>();
        if(excludeFromRecents&&(flags&ActivityManager.RECENT_WITH_EXCLUDED)==0)return new ArrayList<ActivityManager.RecentTaskInfo>();
        ArrayList<ActivityManager.RecentTaskInfo> result=new ArrayList<ActivityManager.RecentTaskInfo>();
        Parcel parcel=Parcel.obtain();
        try{
            recentTaskInfo().writeToParcel(parcel,0);
            parcel.setDataPosition(0);
            result.add(ActivityManager.RecentTaskInfo.CREATOR.createFromParcel(parcel));
        }finally{parcel.recycle();}
        return result;
    }
    public static List<ActivityManager.RunningTaskInfo> runningTasks(int maximum){
        if(maximum<=0)return new ArrayList<ActivityManager.RunningTaskInfo>();
        ArrayList<ActivityManager.RunningTaskInfo> result=new ArrayList<ActivityManager.RunningTaskInfo>();
        for(ActivityManager.RunningTaskInfo task:taskSnapshot){android.os.Parcel parcel=android.os.Parcel.obtain();try{task.writeToParcel(parcel,0);parcel.setDataPosition(0);result.add(ActivityManager.RunningTaskInfo.CREATOR.createFromParcel(parcel));}finally{parcel.recycle();}if(result.size()>=maximum)break;}
        return result;
    }
    public static void dumpState(){
        ArrayList<Entry> snapshot;
        synchronized(stack){snapshot=new ArrayList<Entry>(stack);}
        for(Entry e:snapshot){
            if(e.activity==null){System.err.println("SDDIAGNOSTICS=activity_pending|class="+e.info.name);continue;}
            String winDiag="";
            try{
                Field fAdded=Activity.class.getDeclaredField("mWindowAdded");fAdded.setAccessible(true);
                Field fVisC=Activity.class.getDeclaredField("mVisibleFromClient");fVisC.setAccessible(true);
                Field fVisS=Activity.class.getDeclaredField("mVisibleFromServer");fVisS.setAccessible(true);
                Field fStarted=Activity.class.getDeclaredField("mStartedActivity");fStarted.setAccessible(true);
                Field fDecor=Activity.class.getDeclaredField("mDecor");fDecor.setAccessible(true);
                winDiag="|winAdded="+fAdded.getBoolean(e.activity)+"|visClient="+fVisC.getBoolean(e.activity)+"|visServer="+fVisS.getBoolean(e.activity)+"|startedAct="+fStarted.getBoolean(e.activity)+"|decor="+(fDecor.get(e.activity)!=null);
            }catch(Throwable ignored){}
            System.err.println("SDDIAGNOSTICS=activity|class="+e.info.name+"|resumed="+e.resumed+"|stopped="+e.stopped+"|window_focus="+e.activity.hasWindowFocus()+"|finishing="+e.activity.isFinishing()+winDiag);
            for(Class<?> type=e.activity.getClass();type!=null&&type!=Activity.class;type=type.getSuperclass())for(Field field:type.getDeclaredFields())if(field.getType()==boolean.class&&!Modifier.isStatic(field.getModifiers()))try{field.setAccessible(true);System.err.println("SDDIAGNOSTICS=activity_flag|class="+type.getName()+"|field="+field.getName()+"|value="+field.getBoolean(e.activity));}catch(Exception unavailable){}
        }
    }
    private static final class Entry {
        Binder token;Object record;ActivityInfo info;Intent intent;Activity activity;boolean resumed,stopped,idle;
        Boolean translucentTheme;
        Bundle savedState;
        Entry clearTopTarget;
        IBinder resultTo;String resultWho;int requestCode=-1;
        String crossAppToken;
        String crossAppCaller;
        IBinder remoteResult;
        ComponentName remoteCaller;
        boolean remoteForResult;
        boolean remoteHandoffDone;
        boolean aboveEmbedded;
        final ArrayList<IBinder> remoteObservers=new ArrayList<IBinder>();
    }
    private static List<IBinder> remoteCallbacks(Entry entry){
        ArrayList<IBinder> callbacks=new ArrayList<IBinder>(entry.remoteObservers);
        if(entry.remoteResult!=null)callbacks.add(entry.remoteResult);
        return callbacks;
    }
    private static void set(Object object,String name,Object value)throws Exception{Field f=object.getClass().getDeclaredField(name);f.setAccessible(true);f.set(object,value);}
    private static Entry findOrNull(IBinder token){
        if(token==null)return null;
        synchronized(stack){
            for(Entry e:stack)if(e.token==token)return e;
        }
        for(Entry e:pendingDestroys)if(e.token==token)return e;
        return null;
    }
    private static Entry find(IBinder token){
        Entry e=findOrNull(token);
        if(e!=null)return e;
        throw new IllegalArgumentException("Unknown Activity token");
    }
    public static void requireActivity(IBinder token){find(token);}
    public static boolean hasActivity(IBinder token){return findOrNull(token)!=null;}
    private static int[] cachedWindowStyleable;
    private static boolean windowStyleableResolved;
    private static int[] windowStyleable(){
        if(!windowStyleableResolved){
            windowStyleableResolved=true;
            try{
                cachedWindowStyleable=(int[])Class.forName("com.android.internal.R$styleable").getField("Window").get(null);
            }catch(Throwable ignored){}
        }
        return cachedWindowStyleable;
    }
    private static boolean isFinishing(Entry e){
        return e.activity!=null&&e.activity.isFinishing();
    }
    private static boolean isTranslucentOrFloating(Entry e){
        if(e==null)return false;
        if(SdWindowSession.isOpaqueFullscreenWindow(e.token))return false;
        if(SdWindowSession.hasNonOpaqueWindow(e.token))return true;
        if(e.activity!=null){
            if(e.translucentTheme!=null)return e.translucentTheme.booleanValue();
            boolean result=false;
            try{
                android.view.Window win=e.activity.getWindow();
                if(win!=null){
                    if(SdWindowSession.isNonOpaqueAttributes(win.getAttributes())){
                        result=true;
                    }else{
                        TypedArray ta=win.getWindowStyle();
                        if(ta!=null&&ActivityInfo.isTranslucentOrFloating(ta))result=true;
                    }
                }
            }catch(Throwable ignored){}
            e.translucentTheme=Boolean.valueOf(result);
            return result;
        }
        try{
            int themeRes=e.info!=null?e.info.getThemeResource():0;
            Application app=ActivityThread.currentApplication();
            int[] attrs=windowStyleable();
            if(themeRes!=0&&app!=null&&app.getResources()!=null&&attrs!=null){
                Resources.Theme theme=app.getResources().newTheme();
                theme.applyStyle(themeRes,true);
                TypedArray ta=theme.obtainStyledAttributes(attrs);
                try{
                    return ActivityInfo.isTranslucentOrFloating(ta);
                }finally{
                    ta.recycle();
                }
            }
        }catch(Throwable ignored){}
        return false;
    }
    private static boolean entryOccludesWhenReady(Entry e){
        if(e==null||isFinishing(e))return false;
        return SdWindowSession.isOpaqueFullscreenWindow(e.token)
                ||(!SdWindowSession.hasDrawnWindow(e.token)&&!isTranslucentOrFloating(e));
    }
    public static boolean isActivityUnoccluded(IBinder token){
        if(token==null)return false;
        ArrayList<Entry> snapshot;
        synchronized(stack){
            if(stack.isEmpty())return false;
            snapshot=new ArrayList<Entry>(stack);
        }
        int idx=-1;
        for(int i=0;i<snapshot.size();i++){
            if(snapshot.get(i).token==token){idx=i;break;}
        }
        if(idx<0||isFinishing(snapshot.get(idx)))return false;
        for(int i=idx+1;i<snapshot.size();i++){
            if(entryOccludesWhenReady(snapshot.get(i)))return false;
        }
        return true;
    }
    public static boolean willActivityBeVisible(IBinder token){
        return hostVisible&&isActivityUnoccluded(token);
    }
    public static boolean isTop(IBinder token){return !stack.isEmpty()&&stack.get(stack.size()-1).token==token;}
    public static IBinder topDrawnOrActiveToken(){
        synchronized(stack){
            for(int i=stack.size()-1;i>=0;i--){
                Entry e=stack.get(i);
                if(e.activity!=null&&e.activity.isFinishing())continue;
                if(SdWindowSession.hasDrawnWindow(e.token))return e.token;
            }
            for(int i=stack.size()-1;i>=0;i--){
                Entry e=stack.get(i);
                if(e.activity==null||!e.activity.isFinishing())return e.token;
            }
            return null;
        }
    }
    public static int stackIndexOf(IBinder token){
        if(token==null)return -1;
        synchronized(stack){
            for(int i=0;i<stack.size();i++){
                if(stack.get(i).token==token)return i;
            }
        }
        return -1;
    }
    public static boolean isTaskRootToken(IBinder token,java.util.Set<IBinder> fallbackOrderedTokens){
        if(token==null)return false;
        synchronized(stack){
            if(!stack.isEmpty()){
                for(int i=0;i<stack.size();i++){
                    Entry e=stack.get(i);
                    if(e.activity!=null&&e.activity.isFinishing())continue;
                    if(e.remoteCaller!=null&&(e.remoteForResult||SdWindowHost.isEmbedded()||SdWindowHost.isDialogWindow()))return false;
                    return e.token==token;
                }
                Entry first=stack.get(0);
                if(first.remoteCaller!=null&&(first.remoteForResult||SdWindowHost.isEmbedded()||SdWindowHost.isDialogWindow()))return false;
                return first.token==token;
            }
        }
        return fallbackOrderedTokens!=null&&!fallbackOrderedTokens.isEmpty()
                &&fallbackOrderedTokens.iterator().next()==token;
    }
    public static ComponentName component(IBinder token){Entry e=findOrNull(token);return e==null?null:new ComponentName(e.info.packageName,e.info.name);}
    public static String packageNameForToken(IBinder token){Entry e=findOrNull(token);return e==null?null:e.info.packageName;}
    public static ComponentName callingActivity(IBinder token){
        Entry e=findOrNull(token);
        if(e==null)return null;
        if(e.remoteForResult&&e.remoteCaller!=null)return e.remoteCaller;
        if(e.requestCode<0||e.resultTo==null)return null;
        synchronized(stack){
            for(Entry caller:stack)if(caller.token==e.resultTo)return new ComponentName(caller.info.packageName,caller.info.name);
        }
        return null;
    }
    public static String callingPackage(IBinder token){
        Entry e=findOrNull(token);
        if(e==null)return null;
        if(e.crossAppToken!=null&&e.crossAppCaller!=null&&!e.crossAppCaller.isEmpty())return e.crossAppCaller;
        if(e.remoteForResult)return e.remoteCaller!=null?e.remoteCaller.getPackageName():SdApkPackage.NAME;
        ComponentName caller=callingActivity(token);
        return caller==null?null:caller.getPackageName();
    }
    public static int requestedOrientation(IBinder token){
        Entry e=findOrNull(token);
        return e==null?ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED:e.info.screenOrientation;
    }
    static int targetRotationForOrientation(int requested){
        switch(requested){
            case ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE:
                return android.view.Surface.ROTATION_90;
            case ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE:
            case ActivityInfo.SCREEN_ORIENTATION_USER_LANDSCAPE:
                return SdDisplayShim.ROTATION==android.view.Surface.ROTATION_270
                        ?android.view.Surface.ROTATION_270
                        :android.view.Surface.ROTATION_90;
            case ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE:
                return android.view.Surface.ROTATION_270;
            case ActivityInfo.SCREEN_ORIENTATION_PORTRAIT:
            case ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT:
            case ActivityInfo.SCREEN_ORIENTATION_REVERSE_PORTRAIT:
            case ActivityInfo.SCREEN_ORIENTATION_USER_PORTRAIT:
                return android.view.Surface.ROTATION_0;
            case ActivityInfo.SCREEN_ORIENTATION_BEHIND:
            case ActivityInfo.SCREEN_ORIENTATION_LOCKED:
                return -1;
            default:
                return android.view.Surface.ROTATION_0;
        }
    }
    private static void applyDisplayOrientation(int targetRotation){
        if(targetRotation<0)return;
        if(!SdDisplayShim.setRotation(targetRotation))return;
        ActivityThread thread=ActivityThread.currentActivityThread();
        if(thread!=null){
            try{
                applyDisplayConfiguration(thread);
            }catch(Exception failure){
                System.err.println("SDACTIVITY=orientation_config_failed|error="+failure.getClass().getSimpleName());
            }
        }
        SdWindowSession.onDisplayRotationChanged();
        refreshTask();
    }
    private static void applyOrientationForEntry(Entry e){
        if(e==null||e.info==null)return;
        int rot=targetRotationForOrientation(e.info.screenOrientation);
        if(rot>=0)applyDisplayOrientation(rot);
    }
    public static void requestOrientation(IBinder token,int requested){
        if(requested<ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED||requested>ActivityInfo.SCREEN_ORIENTATION_LOCKED)throw new IllegalArgumentException("Unknown orientation request");
        Entry e=findOrNull(token);
        if(e==null)return;
        e.info.screenOrientation=requested;
        final int targetRot=targetRotationForOrientation(requested);
        if(isTop(token)&&targetRot>=0&&targetRot!=SdDisplayShim.ROTATION){
            if(Looper.myLooper()==Looper.getMainLooper()){
                applyDisplayOrientation(targetRot);
            }else{
                post(new Runnable(){public void run(){
                    if(!stack.isEmpty()&&stack.get(stack.size()-1)==e)applyDisplayOrientation(targetRot);
                }});
            }
        }
        String cfg=SdDisplayShim.isLandscape()?"landscape":"portrait";
        System.err.println("SDACTIVITY=orientation_requested|value="+requested+"|configuration="+cfg+"|rotation="+SdDisplayShim.ROTATION+"|activity="+e.info.name);
    }
    public static synchronized Configuration displayConfiguration(){
        Configuration c=new Configuration();c.setToDefaults();c.setLocale(Locale.getDefault());c.densityDpi=SdDisplayShim.DENSITY;
        c.uiMode=SdUiModeManager.effectiveUiMode();
        float density=SdDisplayShim.DENSITY/160f;c.screenWidthDp=(int)(SdDisplayShim.WIDTH/density);c.screenHeightDp=(int)(SdDisplayShim.HEIGHT/density);c.smallestScreenWidthDp=Math.min(c.screenWidthDp,c.screenHeightDp);
        c.orientation=SdDisplayShim.WIDTH>SdDisplayShim.HEIGHT?Configuration.ORIENTATION_LANDSCAPE:Configuration.ORIENTATION_PORTRAIT;
        c.screenLayout=Configuration.reduceScreenLayout(Configuration.resetScreenLayout(0),Math.max(c.screenWidthDp,c.screenHeightDp),c.smallestScreenWidthDp);
        c.windowConfiguration.setBounds(new android.graphics.Rect(0,0,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT));
        c.windowConfiguration.setAppBounds(0,0,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT);
        c.windowConfiguration.setWindowingMode(android.app.WindowConfiguration.WINDOWING_MODE_FULLSCREEN);
        c.windowConfiguration.setActivityType(android.app.WindowConfiguration.ACTIVITY_TYPE_STANDARD);
        // ActivityThread treats an unset sequence as a new global configuration,
        // which can rebroadcast an unchanged display configuration at every launch.
        Configuration previous=currentDisplayConfiguration;
        if(previous!=null&&c.equals(previous)){
            c.seq=previous.seq;
        }else{
            int sequence=previous==null?1:previous.seq+1;
            c.seq=sequence==0?1:sequence;
            currentDisplayConfiguration=new Configuration(c);
        }
        return c;
    }
    public static void applyDisplayConfiguration(ActivityThread thread)throws Exception{
        Configuration c=displayConfiguration();
        Method changed=ActivityThread.class.getDeclaredMethod("handleConfigurationChanged",Configuration.class,CompatibilityInfo.class);changed.setAccessible(true);changed.invoke(thread,c,null);
        System.err.println("SDACTIVITY=display_configured|api=29|width_dp="+c.screenWidthDp);
    }
    private static volatile Handler mainHandler;
    private static Handler mainQueue(){
        Handler h=mainHandler;
        if(h==null){h=new Handler(Looper.getMainLooper());mainHandler=h;}
        return h;
    }
    private static void post(Runnable runnable){Handler h=mainQueue();Message message=Message.obtain(h,runnable);message.setAsynchronous(true);h.sendMessage(message);}
    private static Handler transitionQueue(){
        if(transitionHandler==null)transitionHandler=mainQueue();
        return transitionHandler;
    }
    private static void scheduleTransitionTimeout(){
        Handler h=transitionQueue();
        h.removeCallbacks(transitionTimeoutRunnable);
        if(!pendingStops.isEmpty()||!pendingDestroys.isEmpty()){
            h.postDelayed(transitionTimeoutRunnable,TRANSITION_DRAW_TIMEOUT_MS);
        }
    }
    private static void cancelTransitionTimeoutIfIdle(){
        if(pendingStops.isEmpty()&&pendingDestroys.isEmpty()&&transitionHandler!=null){
            transitionHandler.removeCallbacks(transitionTimeoutRunnable);
        }
    }
    private static void markFinishing(Entry e){
        if(e.activity==null)return;
        try{
            Field f=Activity.class.getDeclaredField("mFinished");
            f.setAccessible(true);
            f.setBoolean(e.activity,true);
        }catch(Exception ignored){}
    }
    private static void tracePhase(String phase, String activity) {
        if (!SdWindowHost.activityTimingEnabled()) return;
        SdRuntimeDiagnostics.write("SDACTIVITY_PHASE=" + phase + "|time_ns=" + System.nanoTime()
                + "|tid=" + Process.myTid() + "|thread_cpu_ms=" + SystemClock.currentThreadTimeMillis()
                + "|class=" + (activity == null ? "implicit" : activity));
    }
    /** The ApplicationThread here belongs to this process. Keep the stock
        launch item so the ActivityThread still drives creation and lifecycle. */
    private static final class LaunchPhaseMarker extends ClientTransactionItem {
        private final String phase;
        private final String activity;

        LaunchPhaseMarker(String phase, String activity) {
            this.phase=phase;
            this.activity=activity;
        }

        @Override public void execute(ClientTransactionHandler client, IBinder token,
                                      PendingTransactionActions actions) {
            if ("client_enter".equals(phase) && SdWindowHost.activityTimingEnabled())
                SdRuntimeDiagnostics.sampleNextActivityIfRequested(activity);
            tracePhase(phase,activity);
        }
        @Override public void recycle() {}
        @Override public void writeToParcel(Parcel parcel,int flags) {
            throw new IllegalStateException("Local Activity timing marker cannot be marshalled");
        }
    }
    private static boolean awaitingClearTopFinish(Entry e){
        return e.clearTopTarget!=null&&stack.contains(e.clearTopTarget);
    }
    private static boolean hasSettledDraw(Entry e){
        return e.idle&&!awaitingClearTopFinish(e)&&SdWindowSession.hasDrawnWindow(e.token);
    }
    private static void pause(Entry e){pause(e,false);}
    private static void pause(Entry e,boolean deferLifecycleReport){
        if(!e.resumed)return;
        tracePhase("pause_begin",e.info.name);
        try{
            ActivityThread.currentActivityThread().handlePauseActivity(e.token,false,false,0,new PendingTransactionActions(),"SailDroid host background");
        }finally{
            e.resumed=false;
            if(!deferLifecycleReport)SdServices.reportActivityResumed(e.token,false);
        }
        tracePhase("pause_end",e.info.name);
    }
    private static void stop(Entry e){
        if(e.stopped)return;
        tracePhase("stop_begin",e.info.name);
        Bundle captured=SdRuntimeDiagnostics.captureActivityInstanceState(e.activity);
        if(captured!=null)e.savedState=captured;
        try{
            ActivityThread.currentActivityThread().handleStopActivity(e.token,false,0,new PendingTransactionActions(),false,"SailDroid host background");
        }finally{
            e.stopped=true;e.resumed=false;
            SdServices.reportActivityResumed(e.token,false);
        }
        tracePhase("stop_end",e.info.name);
    }
    private static void resume(Entry e){
        if(awaitingClearTopFinish(e)){
            SdWindowSession.markActivityExiting(e.token);
            return;
        }
        pendingStops.remove(e);
        cancelTransitionTimeoutIfIdle();
        if(e.resumed)return;
        applyOrientationForEntry(e);
        e.idle=false;
        e.savedState=null;
        tracePhase("resume_begin",e.info.name);
        // Match AOSP AMS: publish PROCESS_STATE_TOP / IMPORTANCE_FOREGROUND before onStart/onResume run.
        SdServices.reportActivityResumed(e.token,true);
        try{
            ActivityThread.currentActivityThread().handleResumeActivity(e.token,true,false,"SailDroid host foreground");
        }catch(RuntimeException | Error failure){
            SdServices.reportActivityResumed(e.token,false);
            throw failure;
        }
        e.resumed=true;e.stopped=false;
        tracePhase("resume_end",e.info.name);
    }
    private static void ensureVisibleStarted(Entry e){
        if(e==null||e.activity==null||!e.stopped)return;
        pendingStops.remove(e);
        cancelTransitionTimeoutIfIdle();
        e.savedState=null;
        tracePhase("restart_visible_begin",e.info.name);
        ActivityThread.currentActivityThread().handleWindowVisibility(e.token,true);
        e.stopped=false;
        tracePhase("restart_visible_end",e.info.name);
    }
    private static void ensureVisibleActivitiesBehindTop(){
        if(!hostVisible)return;
        ArrayList<Entry> snapshot;
        synchronized(stack){
            if(stack.size()<=1)return;
            snapshot=new ArrayList<Entry>(stack);
        }
        if(entryOccludesWhenReady(snapshot.get(snapshot.size()-1)))return;
        ArrayList<Entry> toReveal=new ArrayList<Entry>();
        for(int i=snapshot.size()-2;i>=0;i--){
            Entry cur=snapshot.get(i);
            if(isFinishing(cur))continue;
            toReveal.add(cur);
            if(entryOccludesWhenReady(cur))break;
        }
        for(int i=toReveal.size()-1;i>=0;i--){
            Entry cur=toReveal.get(i);
            pendingStops.remove(cur);
            if(cur.activity!=null&&cur.stopped)ensureVisibleStarted(cur);
        }
        cancelTransitionTimeoutIfIdle();
    }
    private static void deferStop(Entry e){
        if(e==null||e.stopped||!stack.contains(e)||isTop(e.token))return;
        pause(e);
        if(!hostVisible){stop(e);return;}
        if(!pendingStops.contains(e)){
            pendingStops.add(e);
            scheduleTransitionTimeout();
        }
    }
    private static void destroyNow(Entry e,String reason){
        try{
            if(e.activity!=null||ActivityThread.currentActivityThread().getActivityClient(e.token)!=null){
                tracePhase("teardown_begin",e.info.name);
                stop(e);
                ActivityThread.currentActivityThread().handleDestroyActivity(e.token,true,0,false,reason);
                tracePhase("teardown_end",e.info.name);
            }
        }finally{
            SdWindowSession.clearActivityExiting(e.token);
        }
    }
    private static void checkEmptyStackExit(Entry lastFinished){
        if(!stack.isEmpty()||!pendingDestroys.isEmpty())return;
        if(pendingStarts.get()>0){System.err.println("SDACTIVITY=activity_stack_empty|pending_starts="+pendingStarts.get());return;}
        if(remoteLaunchPending())return;
        if(isMainProcess()&&hasAnyEmbeddedRemote())return;
        if(SdInstrumentation.requested()){System.err.println("SDINSTRUMENTATION=activity_stack_empty|process_retained=true");return;}
        if(lastFinished!=null&&lastFinished.remoteResult!=null){
            hostVisible=false;
            if(SdWindowHost.isEmbedded()||SdWindowHost.isDialogWindow()){
                SdWindowHost.unmapIdle();
                System.err.println("SDACTIVITY=remote_stack_empty|process_retained=true|unmapped=immediate-"
                        +(SdWindowHost.isEmbedded()?"embedded":"dialog"));
                return;
            }
            // Defer Wayland unmap slightly so the parent window raises cleanly
            // above this child first, eliminating any Sailfish Homescreen flash
            // while completely removing the idle child card from the switcher.
            transitionQueue().postDelayed(new Runnable(){
                public void run(){
                    if(stack.isEmpty()&&pendingStarts.get()==0){
                        SdWindowHost.unmapIdle();
                    }
                }
            },40L);
            System.err.println("SDACTIVITY=remote_stack_empty|process_retained=true|unmapped=deferred");
            return;
        }
        if(SdGmsPolicy.isGmsPackage(SdApkPackage.NAME)&&(SdServiceHost.hasLiveServices()||Boolean.getBoolean("saidroid.headless"))){
            hostVisible=false;
            foregroundWindowDrawn=false;
            SdWindowHost.unmapIdle();
            System.err.println("SDACTIVITY=gms_stack_empty|process_retained=true|unmapped=idle");
            return;
        }
        try{SdServiceHost.closeAll();}catch(Exception failure){throw new IllegalStateException("Service cleanup failed",failure);}
        SdRuntime.flushPendingPersistenceBeforeExit();
        SdWindowHost.stop();System.exit(0);
    }
    private static boolean hasUnstoppedOccludedActivity(){
        ArrayList<Entry> snapshot;
        synchronized(stack){
            if(stack.size()<=1)return false;
            snapshot=new ArrayList<Entry>(stack);
        }
        boolean occluded=!hostVisible;
        for(int i=snapshot.size()-1;i>=0;i--){
            Entry cur=snapshot.get(i);
            if(occluded){
                if(i<snapshot.size()-1&&cur.activity!=null&&!cur.stopped)return true;
            }else if(!isFinishing(cur)&&SdWindowSession.isOpaqueFullscreenWindow(cur.token)){
                occluded=true;
            }
        }
        return false;
    }
    private static boolean hasLiveDrawnStackActivity(){
        ArrayList<Entry> snapshot;
        synchronized(stack){snapshot=new ArrayList<Entry>(stack);}
        for(Entry e:snapshot){
            if(!isFinishing(e)&&!awaitingClearTopFinish(e)&&SdWindowSession.hasDrawnWindow(e.token))return true;
        }
        return false;
    }
    static void flushPendingTransitions(String reason){
        flushPendingTransitions(reason,true);
    }
    static void flushPendingTransitions(String reason,boolean allowDestroyWhenUndrawn){
        if(transitionHandler!=null)transitionHandler.removeCallbacks(transitionTimeoutRunnable);
        if(pendingStops.isEmpty()&&pendingDestroys.isEmpty()&&!hasUnstoppedOccludedActivity())return;
        ArrayList<Entry> snapshot;
        synchronized(stack){snapshot=new ArrayList<Entry>(stack);}
        Entry top=snapshot.isEmpty()?null:snapshot.get(snapshot.size()-1);
        boolean occluded=!hostVisible;
        boolean isTimeout="draw-timeout".equals(reason);
        pendingStops.clear();
        int stoppedCount=0;
        for(int i=snapshot.size()-1;i>=0;i--){
            Entry cur=snapshot.get(i);
            if(!stack.contains(cur))continue;
            boolean curIsTop=isTop(cur.token);
            if(occluded){
                if(cur.activity!=null&&!cur.stopped&&!curIsTop){
                    pause(cur);
                    stop(cur);
                    stoppedCount++;
                }
            }else{
                if(cur.activity!=null&&!curIsTop&&cur.resumed){
                    pause(cur);
                }
                if(!isFinishing(cur)&&(SdWindowSession.isOpaqueFullscreenWindow(cur.token)
                        ||(isTimeout&&!SdWindowSession.hasDrawnWindow(cur.token)&&!isTranslucentOrFloating(cur)))){
                    occluded=true;
                }
            }
        }
        boolean topDrawn=top!=null&&!awaitingClearTopFinish(top)&&SdWindowSession.hasDrawnWindow(top.token);
        boolean canDestroy=allowDestroyWhenUndrawn||topDrawn||hasLiveDrawnStackActivity()||!SdWindowSession.hasAnyDrawnWindow();
        int destroyedCount=0;
        Entry lastFinished=null;
        if(canDestroy&&!pendingDestroys.isEmpty()){
            ArrayList<Entry> destroys=new ArrayList<Entry>(pendingDestroys);
            lastFinished=destroys.get(destroys.size()-1);
            for(Entry d:destroys){
                try{
                    destroyNow(d,"SailDroid Activity finish ("+reason+")");
                }finally{
                    pendingDestroys.remove(d);
                }
                destroyedCount++;
            }
        }
        System.err.println("SDACTIVITY=transitions_flushed|reason="+reason+"|stopped="+stoppedCount+"|destroyed="+destroyedCount+"|retained_destroys="+pendingDestroys.size());
        if(stack.isEmpty()&&lastFinished!=null)checkEmptyStackExit(lastFinished);
    }
    private static void maybeFlushForTop(IBinder activityToken){
        if(pendingStops.isEmpty()&&pendingDestroys.isEmpty()&&!hasUnstoppedOccludedActivity())return;
        if(stack.isEmpty())return;
        Entry top=stack.get(stack.size()-1);
        if(top.token!=activityToken||pendingStarts.get()>0)return;
        if(hasSettledDraw(top)){
            flushPendingTransitions("window-drawn-and-idle",true);
        }
    }
    private static void completeRemoteHandoffIfNeeded(Entry e){
        if(e==null||e.remoteHandoffDone)return;
        if(e.remoteResult==null&&e.remoteObservers.isEmpty())return;
        e.remoteHandoffDone=true;
        boolean visible=hostVisible;
        if(visible)hostVisibility(true);
        boolean embedded=SdWindowHost.isEmbedded();
        boolean opaque=true;
        if(embedded){
            opaque=SdWindowSession.isOpaqueFullscreenWindow(e.token);
            if(visible&&(SdWindowSession.hasSubstantiveDrawnWindow(e.token)||!SdWindowHost.hardware())){
                SdWindowHost.raiseEmbedded();
            }
        }else if(visible){
            try{org.saildroid.host.HostApi.activateSelf();}catch(Throwable ignored){}
        }
        if(e.remoteResult!=null){
            try{SdRemoteActivities.ready(e.remoteResult,opaque,embedded);}catch(RemoteException ignored){}
        }
        for(IBinder observer:e.remoteObservers){
            try{SdRemoteActivities.ready(observer,opaque,embedded);}catch(RemoteException ignored){}
        }
    }
    public static void onWindowDrawn(final IBinder activityToken){
        if(activityToken==null)return;
        // finishDrawing still holds the WindowSession monitor. Deliver the
        // outgoing Activity's lifecycle callbacks after that draw returns.
        post(new Runnable(){public void run(){
            Entry drawn=findOrNull(activityToken);
            if(drawn!=null){
                if(!SdWindowHost.isEmbedded()&&isMainProcess()&&isTop(drawn.token)&&(drawn.aboveEmbedded||drawn.remoteResult!=null)){
                    if(hasAnyEmbeddedRemote()||SdWindowHost.isEmbeddedActive()){
                        embeddedHiddenByLocal=true;
                        SdWindowHost.setEmbeddedAbove(false);
                    }
                }
                completeRemoteHandoffIfNeeded(drawn);
                if(hostVisible&&isTop(drawn.token)&&SdWindowSession.hasSubstantiveDrawnWindow(drawn.token)){
                    foregroundWindowDrawn=true;
                }
            }
            maybeFlushForTop(activityToken);
        }});
    }
    public static void onActivityIdle(final IBinder activityToken){
        if(activityToken==null)return;
        Runnable action=new Runnable(){public void run(){
            synchronized(stack){
                for(Entry entry:stack)if(entry.token==activityToken)entry.idle=true;
            }
            maybeFlushForTop(activityToken);
        }};
        if(Looper.myLooper()==Looper.getMainLooper())action.run();
        else post(action);
    }
    public static boolean isHostVisible(){return hostVisible;}
    public static void dispatchTrimMemory(int level){
        ArrayList<Activity> targets=new ArrayList<Activity>();
        synchronized(stack){
            for(Entry e:stack){
                if(e.activity!=null&&!e.activity.isFinishing()){
                    targets.add(e.activity);
                }
            }
        }
        for(Activity a:targets){
            try{a.onTrimMemory(level);}catch(Throwable ignored){}
            if(level==ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL
                    ||level>=ComponentCallbacks2.TRIM_MEMORY_COMPLETE){
                try{a.onLowMemory();}catch(Throwable ignored){}
            }
        }
    }
    private static volatile Method cachedSetFingerprintForegroundMethod;
    private static volatile boolean fingerprintForegroundResolved;
    private static void notifyLocationForeground(boolean active){
        try{
            Method locMethod=cachedSetLocationForegroundMethod;
            if(!locationForegroundResolved){
                locationForegroundResolved=true;
                locMethod=Class.forName("SdLocationManager").getMethod("setHostForeground",boolean.class);
                cachedSetLocationForegroundMethod=locMethod;
            }
            if(locMethod!=null)locMethod.invoke(null,Boolean.valueOf(active));
        }catch(Throwable ignored){}
        try{
            Method fpMethod=cachedSetFingerprintForegroundMethod;
            if(!fingerprintForegroundResolved){
                fingerprintForegroundResolved=true;
                fpMethod=Class.forName("SdFingerprintService").getMethod("setHostForeground",boolean.class);
                cachedSetFingerprintForegroundMethod=fpMethod;
            }
            if(fpMethod!=null)fpMethod.invoke(null,Boolean.valueOf(active));
        }catch(Throwable ignored){}
    }
    private static void prepareHostForegroundForLaunch(){
        if(hostVisible)return;
        hostVisible=true;
        notifyLocationForeground(true);
        pendingCoverSeq++;
        pendingCoverActive=false;
        pendingCoverBase=null;
        recentEmbeddedCover=null;
        SdWindowHost.cancelCover();
    }
    private static volatile Method cachedProcessVisibilityMethod;
    private static volatile boolean processVisibilityResolved;
    private static void notifyProcessVisibility(boolean active){
        try{
            Method m=cachedProcessVisibilityMethod;
            if(!processVisibilityResolved){
                processVisibilityResolved=true;
                m=Class.forName("SdServices").getMethod("onProcessVisibilityChanged",boolean.class);
                cachedProcessVisibilityMethod=m;
            }
            if(m!=null)m.invoke(null,Boolean.valueOf(active));
        }catch(Throwable ignored){}
    }
    public static void hostVisibility(boolean active){hostVisibility(active,true);}
    public static void hostVisibility(boolean active,boolean captureCover){
        SdRuntimeDiagnostics.captureUncaught();
        if(!active&&SdUiModeManager.isCarMode()){
            return;
        }
        if(!active&&SdPermissionController.isPromptActive()){
            // Native SFOS permission prompt behaves like Android's translucent
            // GrantPermissionsActivity: pause top Activity without Cover readback or onStop.
            if(!stack.isEmpty()){
                Entry top=stack.get(stack.size()-1);
                if(top.activity!=null)pause(top);
            }
            return;
        }
        if(hostVisible==active){
            if(active&&!stack.isEmpty()&&!hasActiveEmbeddedRemote()){
                Entry top=stack.get(stack.size()-1);
                if(top.activity!=null&&!top.resumed)resume(top);
            }
            return;
        }
        hostVisible=active;
        if(!active)foregroundWindowDrawn=false;
        notifyLocationForeground(active);
        if(active){
            pendingCoverSeq++;
            pendingCoverActive=false;
            pendingCoverBase=null;
            recentEmbeddedCover=null;
            SdWindowHost.cancelCover();
            notifyProcessVisibility(true);
            if(hasActiveEmbeddedRemote()){
                refreshTask();
                System.err.println("SDACTIVITY=host_visibility|foreground=true|delegated=embedded");
                return;
            }
            if(stack.isEmpty())return;
            Entry e=stack.get(stack.size()-1);
            ensureVisibleActivitiesBehindTop();
            if(e.activity!=null){
                resume(e);
                foregroundWindowDrawn=SdWindowSession.hasSubstantiveDrawnWindow(e.token);
            }
            refreshTask();
            System.err.println("SDACTIVITY=host_visibility|foreground=true|activity="+e.info.name);
            return;
        }
        long started = android.os.SystemClock.uptimeMillis();
        long coverGeneration = -1;
        if(captureCover){
            if(SdWindowHost.isEmbedded()){
                forwardEmbeddedCoverToParent();
            }else{
                Remote activeEmb=topActiveEmbeddedRemote();
                if(activeEmb!=null){
                    coverGeneration=beginHostEmbeddedCover(activeEmb);
                }else{
                    coverGeneration = commitOrRetainCover(SdWindowHost.captureCover(false));
                }
            }
        }
        long queued = android.os.SystemClock.uptimeMillis();
        try {
            flushPendingTransitions("host-background");
            if(stack.isEmpty()){notifyProcessVisibility(false);return;}
            Entry e=stack.get(stack.size()-1);
            ArrayList<Entry> toStop;
            synchronized(stack){toStop=new ArrayList<Entry>(stack);}
            boolean skipTopStop=remoteLaunchPending();
            for(int i=toStop.size()-1;i>=0;i--){
                Entry item=toStop.get(i);
                if(item.activity==null)continue;
                pause(item);
                if(!(item==e&&skipTopStop))stop(item);
            }
            notifyProcessVisibility(false);
            ArrayList<Intent> snapIntents=new ArrayList<Intent>();
            ArrayList<Bundle> snapBundles=new ArrayList<Bundle>();
            synchronized(stack){
                for(Entry item:stack){
                    if(item.intent!=null&&(item.activity==null||!item.activity.isFinishing())){
                        snapIntents.add(item.intent);
                        snapBundles.add(item.savedState);
                    }
                }
            }
            SdRuntimeDiagnostics.saveTombstoneSnapshot(snapIntents,snapBundles);
            SdRuntime.flushPendingPersistenceBeforeExit();
            SdRuntimeDiagnostics.trimMemory(20);
            refreshTask();
            System.err.println("SDACTIVITY=host_visibility|foreground=false|activity="+e.info.name
                    +"|cover_queue_ms="+(queued-started)
                    +"|lifecycle_ms="+(android.os.SystemClock.uptimeMillis()-queued));
        } finally {
            SdWindowHost.completeCoverLifecycle(coverGeneration);
        }
    }
    private static void launch(Intent request)throws Exception{launch(request,null,null,-1,null,null);}
    private static void launch(Intent request,IBinder resultTo,String resultWho,int requestCode)throws Exception{
        String referrer=resultTo==null?SdApkPackage.NAME:find(resultTo).info.packageName;
        launch(request,resultTo,resultWho,requestCode,null,referrer);
    }
    private static void launch(Intent request,IBinder resultTo,String resultWho,int requestCode,IBinder remoteResult,String referrer)throws Exception{
        launch(request,resultTo,resultWho,requestCode,remoteResult,referrer,null,false);
    }
    private static void launch(Intent request,IBinder resultTo,String resultWho,int requestCode,IBinder remoteResult,String referrer,ComponentName remoteCaller,boolean remoteForResult)throws Exception{
        launch(request,resultTo,resultWho,requestCode,remoteResult,referrer,remoteCaller,remoteForResult,null);
    }
    private static void launch(Intent request,IBinder resultTo,String resultWho,int requestCode,IBinder remoteResult,String referrer,ComponentName remoteCaller,boolean remoteForResult,Bundle initialSavedState)throws Exception{
        if(Looper.myLooper()!=Looper.getMainLooper())throw new IllegalStateException("Activity launch must use main Looper");
        List<ResolveInfo> candidates=SdApkPackage.resolveActivities(request,request.getType(),0);
        if(candidates.isEmpty())throw new ActivityNotFoundException(request.toString());
        ActivityInfo info=candidates.get(0).activityInfo;
        tracePhase("dispatch_resolved",info.name);
        if(info.processName!=null&&!info.processName.equals(SdApkPackage.processName())){
            if(!info.packageName.equals(SdApkPackage.NAME))throw new UnsupportedOperationException("Separate-process Activity: "+info.processName);
            if(remoteResult!=null)throw new SecurityException("Remote Activity reached the wrong process");
            startRemote(request,info,resultTo,resultWho,requestCode);return;
        }
        if(!SdWindowHost.isStarted())SdRuntime.ensureUiHost();
        if(reuseClearTop(request,info,requestCode,remoteResult,referrer))return;
        Entry previous=stack.isEmpty()?null:stack.get(stack.size()-1);
        boolean singleTop=info.launchMode==ActivityInfo.LAUNCH_SINGLE_TOP||(request.getFlags()&Intent.FLAG_ACTIVITY_SINGLE_TOP)!=0;
        boolean reuseTop=singleTop||info.launchMode==ActivityInfo.LAUNCH_SINGLE_TASK||info.launchMode==ActivityInfo.LAUNCH_SINGLE_INSTANCE;
        // Remote starts targeting a singleTop/singleTask/singleInstance top Activity
        // must reuse it and deliver onNewIntent() even when hostVisible is true
        // (requestRemoteStart marks the host visible before launch(), and embedded
        // child windows keep the host visible while active).
        boolean reuseRemote=remoteResult!=null&&reuseTop;
        if(((remoteResult==null&&requestCode<0&&reuseTop)||reuseRemote)&&previous!=null&&(previous.activity==null||!previous.activity.isFinishing())&&previous.info.packageName.equals(info.packageName)&&previous.info.name.equals(info.name)){
            Intent delivered=new Intent(request).setComponent(new ComponentName(info.packageName,info.name));
            deliverNewIntent(previous,delivered,referrer);
            previous.intent=delivered;
            if(hostVisible&&previous.activity!=null&&!previous.resumed&&!hasActiveEmbeddedRemote()){
                resume(previous);
            }
            if(isMainProcess()&&hasAnyEmbeddedRemote()){
                previous.aboveEmbedded=true;
                if(previous.activity!=null&&SdWindowSession.hasDrawnWindow(previous.token)&&!embeddedHiddenByLocal){
                    embeddedHiddenByLocal=true;
                    SdWindowHost.setEmbeddedAbove(false);
                }
            }
            if(remoteResult!=null){
                if(previous.remoteResult!=remoteResult&&!previous.remoteObservers.contains(remoteResult)){
                    previous.remoteObservers.add(remoteResult);
                }
                previous.remoteHandoffDone=false;
                if(previous.activity!=null&&!previous.activity.isFinishing()&&SdWindowSession.hasDrawnWindow(previous.token)){
                    completeRemoteHandoffIfNeeded(previous);
                }else{
                    transitionQueue().postDelayed(new Runnable(){
                        public void run(){if(stack.contains(previous))completeRemoteHandoffIfNeeded(previous);}
                    },120L);
                }
            }
            refreshTask();
            System.err.println("SDACTIVITY=reused|class="+info.name+"|reason=same-top-component");
            return;
        }
        final Entry e=new Entry();e.token=new Binder();e.info=info;e.intent=new Intent(request).setComponent(new ComponentName(info.packageName,info.name));
        e.remoteResult=remoteResult;
        e.remoteCaller=remoteCaller;
        e.remoteForResult=remoteForResult;
        e.aboveEmbedded=isMainProcess()&&hasAnyEmbeddedRemote();
        if(requestCode>=0){find(resultTo);e.resultTo=resultTo;e.resultWho=resultWho;e.requestCode=requestCode;}
        Application boundApp=ActivityThread.currentApplication();
        if(boundApp!=null)info.applicationInfo=boundApp.getApplicationInfo();
        final ActivityThread thread=ActivityThread.currentActivityThread();
        // Android pauses the outgoing Activity before creating/resuming its
        // successor. Stop remains deferred until the new Activity draws Frame #1.
        // Reversing this order exposes two resumed Activities or a blank interval.
        boolean keepFg=hostVisible&&previous!=null&&previous.activity!=null;
        if(previous!=null&&previous.activity!=null)pause(previous,keepFg);
        SdServices.registerActivity(e.token,info,e.intent,SdDisplayShim.DISPLAY_ID);stack.add(e);
        if(hostVisible)SdServices.reportActivityResumed(e.token,true);
        if(keepFg)SdServices.reportActivityResumed(previous.token,false);
        applyOrientationForEntry(e);
        refreshTask();
        if(previous!=null&&previous.activity!=null)deferStop(previous);
        else if(!pendingStops.isEmpty()||!pendingDestroys.isEmpty())scheduleTransitionTimeout();
        IApplicationThread applicationThread=thread.getApplicationThread();
        ClientTransaction transaction=ClientTransaction.obtain(applicationThread,e.token);
        boolean traceLaunch=SdWindowHost.activityTimingEnabled()&&applicationThread.asBinder() instanceof Binder;
        if(traceLaunch)transaction.addCallback(new LaunchPhaseMarker("client_enter",info.name));
        // Activity.getReferrer() falls back to the launch caller's package when
        // the Intent has no explicit referrer. Result callbacks are optional,
        // so ordinary startActivity calls must retain their caller too.
        transaction.addCallback(LaunchActivityItem.obtain(e.intent,++ident,info,displayConfiguration(),new Configuration(),CompatibilityInfo.DEFAULT_COMPATIBILITY_INFO,referrer,null,hostVisible?ActivityManager.PROCESS_STATE_TOP:ActivityManager.PROCESS_STATE_IMPORTANT_BACKGROUND,initialSavedState,null,null,null,true,null));
        if(traceLaunch)transaction.addCallback(new LaunchPhaseMarker("client_create_return",info.name));
        transaction.setLifecycleStateRequest(ResumeActivityItem.obtain(true));
        tracePhase("transaction_queue_begin",info.name);
        transaction.schedule();
        tracePhase("transaction_queued",info.name);
        final Entry old=previous;
        System.err.println("SDACTIVITY=transaction_scheduled|class="+info.name+"|stack="+stack.size()+"|referrer="+referrer);
        verifyLaunch(thread,e,old,0);
    }
    private static void deliverNewIntent(Entry target,Intent intent,String referrer){
        ActivityThread thread=ActivityThread.currentActivityThread();
        if(target.activity==null){
            try{
                ClientTransaction t=ClientTransaction.obtain(thread.getApplicationThread(),target.token);
                t.addCallback(NewIntentItem.obtain(Collections.singletonList(new ReferrerIntent(intent,referrer)),false));
                t.schedule();
            }catch(android.os.RemoteException failure){
                throw new IllegalStateException("Cannot schedule activity new intent",failure);
            }
            return;
        }
        // Deliver synchronously once the Activity exists so onNewIntent() runs
        // before synchronous resume() during remote handoff or clear-top return.
        if(referrer!=null){
            try{java.lang.reflect.Field f=Activity.class.getDeclaredField("mReferrer");f.setAccessible(true);f.set(target.activity,referrer);}catch(Throwable ignored){}
        }
        intent.setExtrasClassLoader(target.activity.getClassLoader());
        thread.getInstrumentation().callActivityOnNewIntent(target.activity,intent);
    }
    private static boolean reuseClearTop(Intent request,ActivityInfo info,int requestCode,IBinder remoteResult){
        return reuseClearTop(request,info,requestCode,remoteResult,SdApkPackage.NAME);
    }
    private static boolean reuseClearTop(Intent request,ActivityInfo info,int requestCode,IBinder remoteResult,String referrer){
        int flags=request.getFlags();
        boolean implicitClearTop=info.launchMode==ActivityInfo.LAUNCH_SINGLE_TASK||info.launchMode==ActivityInfo.LAUNCH_SINGLE_INSTANCE;
        if(remoteResult!=null||requestCode>=0||((flags&Intent.FLAG_ACTIVITY_CLEAR_TOP)==0&&!implicitClearTop))return false;
        if(info.launchMode==ActivityInfo.LAUNCH_MULTIPLE&&(flags&Intent.FLAG_ACTIVITY_SINGLE_TOP)==0)return false;
        for(int index=stack.size()-2;index>=0;index--){
            Entry target=stack.get(index);
            if(!target.info.packageName.equals(info.packageName)||!target.info.name.equals(info.name))continue;
            if(target.activity==null&&ActivityThread.currentActivityThread().getActivityClient(target.token)==null)return false;
            Intent delivered=new Intent(request).setComponent(new ComponentName(info.packageName,info.name));
            deliverNewIntent(target,delivered,referrer);
            target.intent=delivered;
            if(isMainProcess()&&hasAnyEmbeddedRemote()){
                target.aboveEmbedded=true;
                if(!embeddedHiddenByLocal){
                    embeddedHiddenByLocal=true;
                    SdWindowHost.setEmbeddedAbove(false);
                }
            }
            int children=stack.size()-index-1;
            for(int child=stack.size()-1;child>index;child--){
                Entry closing=stack.get(child);
                // An explicit finish can already be queued ahead of these
                // requests. It should deliver its result without revealing a
                // child that this clear-top will also finish.
                closing.clearTopTarget=target;
                requestFinish(closing.token,Activity.RESULT_CANCELED,null);
            }
            refreshTask();
            System.err.println("SDACTIVITY=reused|class="+info.name+"|reason=clear-top-single-top|children="+children);
            return true;
        }
        return false;
    }
    public static void activityRelaunched(IBinder token){
        Entry entry = findOrNull(token);
        if(entry==null)return;
        verifyLaunch(ActivityThread.currentActivityThread(),entry,null,0);
        System.err.println("SDACTIVITY=relaunch_reported|class="+entry.info.name);
    }
    private static void verifyLaunch(final ActivityThread thread,final Entry e,final Entry old,final int attempt){
        transitionQueue().post(new Runnable(){public void run(){try{
            if(!stack.contains(e))return;
            Method getClient=cachedGetActivityClientMethod;
            if(getClient==null){
                getClient=ActivityThread.class.getMethod("getActivityClient",IBinder.class);
                cachedGetActivityClientMethod=getClient;
            }
            e.record=getClient.invoke(thread,e.token);
            // Android 9 getActivity() dereferences an absent client record.
            // Launch and relaunch transactions can still be queued here.
            e.activity=e.record==null?null:thread.getActivity(e.token);
            if((e.activity==null||e.record==null)&&attempt<160){
                if(attempt>0&&(attempt==1||attempt%20==0))System.err.println("SDACTIVITY=transaction_pending|class="+e.info.name+"|attempt="+attempt);
                transitionQueue().postDelayed(new Runnable(){public void run(){verifyLaunch(thread,e,old,attempt+1);}},8);
                return;
            }
            if(e.activity==null||e.record==null)throw new IllegalStateException("Activity transaction did not create the requested Activity|class="+e.info.name+"|attempts="+attempt);
            Method state=cachedGetLifecycleStateMethod;
            if(state==null||cachedLifecycleRecordClass!=e.record.getClass()){
                state=e.record.getClass().getMethod("getLifecycleState");
                state.setAccessible(true);
                cachedLifecycleRecordClass=e.record.getClass();
                cachedGetLifecycleStateMethod=state;
            }
            int lifecycle=(Integer)state.invoke(e.record);
            e.resumed=lifecycle==ActivityLifecycleItem.ON_RESUME;e.stopped=lifecycle==ActivityLifecycleItem.ON_STOP;
            SdServices.reportActivityResumed(e.token,e.resumed);
            tracePhase("launch_verified",e.info.name);
            if(!hostVisible){
                flushPendingTransitions("host-background");
                pause(e);stop(e);
                if(old!=null&&stack.contains(old)&&old.activity!=null){pause(old);stop(old);}
            }else if(!isTop(e.token)){
                pause(e);
                if(old!=null&&stack.contains(old)&&old.activity!=null)deferStop(old);
                deferStop(e);
                Entry top=stack.isEmpty()?null:stack.get(stack.size()-1);
                if(top!=null&&pendingStarts.get()==0&&hasSettledDraw(top)){
                    flushPendingTransitions("superseded-launch",true);
                }
            }else{
                if(old!=null&&stack.contains(old)&&old.activity!=null)deferStop(old);
                if(isTranslucentOrFloating(e))ensureVisibleActivitiesBehindTop();
                if((!pendingStops.isEmpty()||!pendingDestroys.isEmpty()||hasUnstoppedOccludedActivity())&&isTop(e.token)&&pendingStarts.get()==0&&hasSettledDraw(e)){
                    flushPendingTransitions("window-already-drawn",true);
                }
            }
            refreshTask();
            System.err.println("SDACTIVITY=launched|class="+e.info.name+"|resumed="+e.resumed+"|stack="+stack.size()+"|dispatch=client-transaction");
            System.err.println("SDRUNTIME=activity_ready|package="+e.info.packageName);
            if(e.remoteResult!=null||!e.remoteObservers.isEmpty()){
                if(SdWindowSession.hasDrawnWindow(e.token)||!SdWindowHost.hardware()){
                    completeRemoteHandoffIfNeeded(e);
                }else{
                    // Wait for Frame #1 (onWindowDrawn) so we never flash blank #101820,
                    // with a bounded fallback for translucent/no-window shim Activities.
                    transitionQueue().postDelayed(new Runnable(){
                        public void run(){if(stack.contains(e))completeRemoteHandoffIfNeeded(e);}
                    },420L);
                }
            }
            SdRuntimeDiagnostics.captureUncaught();
            if(pendingInstallerUri!=null){android.net.Uri uri=pendingInstallerUri;pendingInstallerUri=null;openInstallerFile(uri);}
            if(closeWhenReady)closeTask();
        }catch(Exception failure){throw new IllegalStateException("Activity transaction completion failed",failure);}}});
    }

    private static IBinder activeRemoteResultBinder(){
        synchronized(stack){
            for(int i=stack.size()-1;i>=0;i--){
                Entry item=stack.get(i);
                if(item.remoteResult!=null)return item.remoteResult;
            }
        }
        return null;
    }
    private static void forwardEmbeddedCoverToParent(){
        IBinder cb=activeRemoteResultBinder();
        if(cb==null||!SdWindowHost.hardware())return;
        boolean opaque=!stack.isEmpty()&&SdWindowSession.isOpaqueFullscreenWindow(stack.get(stack.size()-1).token);
        SdCoverSnapshot.Frame frame=SdWindowHost.captureCover(!opaque);
        if(frame==null||frame.pixels==null||frame.width<1||frame.height<1)return;
        int fd=SdWindowHost.packCoverFd(frame.pixels);
        if(fd<0)return;
        ParcelFileDescriptor pfd=ParcelFileDescriptor.adoptFd(fd);
        try{
            SdRemoteActivities.sendCover(cb,frame.width,frame.height,opaque,pfd);
        }catch(RemoteException ignored){
        }finally{
            try{pfd.close();}catch(Exception ignored){}
        }
    }
    private static long commitOrRetainCover(SdCoverSnapshot.Frame frame){
        if(frame!=null)return SdWindowHost.commitCover(frame);
        if(SdCoverSnapshot.wasLastCaptureSecure()){
            SdWindowHost.clearRetainedCover();
            return -1;
        }
        return SdWindowHost.restoreRetainedCover();
    }
    private static long beginHostEmbeddedCover(Remote activeEmb){
        SdCoverSnapshot.Frame base=activeEmb.opaque?null:SdWindowHost.captureCover(false);
        long now=android.os.SystemClock.uptimeMillis();
        if(recentEmbeddedCover!=null&&(now-recentEmbeddedCoverMs)<1000L){
            SdCoverSnapshot.Frame overlay=recentEmbeddedCover;
            boolean opaque=recentEmbeddedCoverOpaque;
            recentEmbeddedCover=null;
            SdCoverSnapshot.Frame merged=(!opaque&&base!=null)?SdCoverSnapshot.compositeOver(base,overlay):overlay;
            return commitOrRetainCover(merged);
        }
        final long seq=++pendingCoverSeq;
        pendingCoverActive=true;
        pendingCoverBase=base;
        transitionQueue().postDelayed(new Runnable(){
            public void run(){
                if(!pendingCoverActive||pendingCoverSeq!=seq||hostVisible)return;
                pendingCoverActive=false;
                SdCoverSnapshot.Frame fallback=pendingCoverBase!=null?pendingCoverBase:SdWindowHost.captureCover(false);
                pendingCoverBase=null;
                long gen=commitOrRetainCover(fallback);
                SdWindowHost.completeCoverLifecycle(gen);
            }
        },350L);
        return -1;
    }
    private static void handleEmbeddedCover(int width,int height,boolean opaque,ParcelFileDescriptor pfd){
        if(pfd==null||width<1||height<1)return;
        long total=(long)width*(long)height;
        if(total<1||total>2160L*4096L)return;
        if(SdWindowHost.isEmbedded()){
            IBinder cb=activeRemoteResultBinder();
            if(cb!=null){
                try{SdRemoteActivities.sendCover(cb,width,height,opaque,pfd);}catch(RemoteException ignored){}
            }
            return;
        }
        int[] pixels=SdWindowHost.unpackCoverFd(pfd.getFd(),(int)total);
        if(pixels==null||pixels.length!=(int)total)return;
        SdCoverSnapshot.Frame overlay=new SdCoverSnapshot.Frame(pixels,width,height,"embedded-remote");
        if(hostVisible){
            recentEmbeddedCover=overlay;
            recentEmbeddedCoverOpaque=opaque;
            recentEmbeddedCoverMs=android.os.SystemClock.uptimeMillis();
            return;
        }
        SdCoverSnapshot.Frame base=pendingCoverBase;
        pendingCoverActive=false;
        pendingCoverBase=null;
        pendingCoverSeq++;
        SdCoverSnapshot.Frame merged=(!opaque&&base!=null)?SdCoverSnapshot.compositeOver(base,overlay):overlay;
        long gen=SdWindowHost.commitCover(merged);
        SdWindowHost.completeCoverLifecycle(gen);
    }
    private static void startRemote(Intent intent,ActivityInfo info,IBinder resultTo,String who,int requestCode){
        final Remote remote=new Remote();remote.info=info;remote.who=who;remote.requestCode=requestCode;
        remote.caller=resultTo!=null?find(resultTo):stack.isEmpty()?null:stack.get(stack.size()-1);
        if(requestCode>=0&&remote.caller==null)throw new IllegalStateException("Remote Activity result requires a live caller");
        boolean targetIsMain=SdApkPackage.NAME.equals(info.processName);
        boolean canEmbed=!targetIsMain&&(isMainProcess()||SdWindowHost.isEmbedded());
        boolean callerHasStack=!stack.isEmpty()||remote.caller!=null;
        String callerAffinity=remote.caller!=null?taskAffinityOf(remote.caller):SdApkPackage.NAME;
        boolean independent=targetIsMain||SdTaskPolicy.shouldLaunchIndependent(
                intent,info,SdApkPackage.NAME,callerAffinity,callerHasStack,requestCode>=0);
        remote.embedded=canEmbed&&!independent;
        remoteActivities.add(remote);
        if(remote.embedded&&isMainProcess()){
            embeddedHiddenByLocal=false;
            SdWindowHost.setEmbeddedAbove(true);
        }
        if(remote.caller!=null)pause(remote.caller);
        String callerClass=remote.caller!=null?remote.caller.info.name:null;
        boolean started=false;
        try{
        remote.callbackToken=SdRemoteActivities.start(new Intent(intent),info,callerClass,requestCode>=0,remote.embedded,new SdRemoteActivities.Lifecycle(){
            public void dispatched(){scheduleRemoteWatchdog(remote);}
            public void ready(boolean opaque,boolean actualEmbedded){
                if(!remoteActivities.contains(remote)||remote.ready||remote.backgrounded)return;
                if(remote.embedded!=actualEmbedded){
                    remote.embedded=actualEmbedded;
                    if(isMainProcess()){
                        if(actualEmbedded){
                            if(!embeddedHiddenByLocal||!hasRemainingAboveEmbedded()){
                                embeddedHiddenByLocal=false;
                                SdWindowHost.setEmbeddedAbove(true);
                            }
                        }else if(!hasAnyEmbeddedRemote()){
                            embeddedHiddenByLocal=false;
                            SdWindowHost.setEmbeddedAbove(false);
                        }
                    }
                }
                ready(opaque);
            }
            public void ready(boolean opaque){
                if(!remoteActivities.contains(remote)||remote.ready||remote.backgrounded)return;
                remote.awaiting=false;remote.ready=true;remote.opaque=opaque;
                cancelRemoteWatchdog(remote);
                flushPendingTransitions("remote-ready");
                if(remote.caller!=null&&stack.contains(remote.caller)&&(!remote.embedded||!embeddedHiddenByLocal)){
                    pause(remote.caller);
                    if(!remote.embedded||opaque)stop(remote.caller);
                }
                refreshTask();
                System.err.println("SDACTIVITY=remote_ready|class="+remote.info.name
                        +"|process="+remote.info.processName+"|embedded="+remote.embedded+"|opaque="+opaque);
                if(stack.isEmpty()&&pendingDestroys.isEmpty()&&pendingStarts.get()==0&&!remoteLaunchPending()
                        &&!SdInstrumentation.requested()&&(SdWindowHost.isEmbedded()||SdWindowHost.isDialogWindow()||!isMainProcess())){
                    hostVisible=false;
                    foregroundWindowDrawn=false;
                    SdWindowHost.unmapIdle();
                    System.err.println("SDACTIVITY=remote_stack_empty|process_retained=true|unmapped=after-remote-ready");
                }
            }
            public void finished(int code,Intent value,boolean foreground){completeRemote(remote,code,value,foreground);}
            public void backgrounded(){
                if(!remoteActivities.contains(remote)||remote.backgrounded)return;
                remote.awaiting=false;remote.backgrounded=true;
                cancelRemoteWatchdog(remote);
                refreshTask();
                if(remote.embedded){
                    if(isMainProcess()&&!hasAnyEmbeddedRemote()){
                        embeddedHiddenByLocal=false;
                        SdWindowHost.setEmbeddedAbove(false);
                    }
                    if(!hasActiveEmbeddedRemote()){
                        if(isMainProcess()&&!hasPendingOrActiveEmbeddedRemote()){
                            SdWindowHost.setEmbeddedAbove(false);
                        }
                        if(hostVisible&&!stack.isEmpty()&&!mainTaskClosed){
                            resume(stack.get(stack.size()-1));
                        }else if(isMainProcess()&&(stack.isEmpty()||mainTaskClosed)&&!hasPendingOrActiveEmbeddedRemote()){
                            SdWindowHost.moveTaskToBack();
                        }
                    }
                    System.err.println("SDACTIVITY=remote_backgrounded|class="+remote.info.name+"|process="+remote.info.processName+"|embedded=true");
                    return;
                }
                for(Remote active:remoteActivities)if(active.awaiting||active.ready&&!active.backgrounded)return;
                if(!stack.isEmpty()&&!mainTaskClosed){
                    hostVisibility(true);
                    if(SdWindowHost.isEmbedded())SdWindowHost.raiseEmbedded();
                    else org.saildroid.host.HostApi.activateSelf();
                }
                System.err.println("SDACTIVITY=remote_backgrounded|class="+remote.info.name+"|process="+remote.info.processName);
            }
            public void failed(String type){System.err.println("SDACTIVITY=remote_failed|class="+remote.info.name+"|type="+type);completeRemote(remote,Activity.RESULT_CANCELED,null,!remote.ready&&hostVisible);}
            public void cover(int width,int height,boolean opaque,ParcelFileDescriptor pfd){
                if(remote.embedded)handleEmbeddedCover(width,height,opaque,pfd);
            }
            public void moveTaskToBack(){
                if(!remote.embedded)return;
                if(!stack.isEmpty()&&!mainTaskClosed){
                    backgrounded();
                    return;
                }
                if(SdWindowHost.isEmbedded()){
                    IBinder cb=activeRemoteResultBinder();
                    if(cb!=null){try{SdRemoteActivities.moveTaskToBack(cb);}catch(RemoteException ignored){}}
                }else{
                    SdWindowHost.moveTaskToBack();
                }
            }
        });
        started=true;
        }finally{
            if(!started){
                remote.awaiting=false;
                remoteActivities.remove(remote);
                if(remote.embedded&&isMainProcess()&&!hasAnyEmbeddedRemote()){
                    embeddedHiddenByLocal=false;
                    SdWindowHost.setEmbeddedAbove(false);
                }
            }
        }
        System.err.println("SDACTIVITY=remote_requested|class="+info.name+"|process="+info.processName
                +"|embedded="+remote.embedded+"|independent="+independent);
    }
    private static void completeRemote(Remote remote,int code,Intent value,boolean foreground){
        if(!remoteActivities.remove(remote))return;
        cancelRemoteWatchdog(remote);
        SdRemoteActivities.cancel(remote.callbackToken);
        Entry caller=remote.caller;
        if(caller!=null&&stack.contains(caller)&&caller.activity!=null&&!caller.activity.isFinishing()&&remote.requestCode>=0){
            ArrayList<ResultInfo> results=new ArrayList<ResultInfo>();results.add(new ResultInfo(remote.who,remote.requestCode,code,value));
            ActivityThread.currentActivityThread().handleSendResult(caller.token,results,"SailDroid remote Activity finished");
            System.err.println("SDACTIVITY=remote_result_delivered|request_code="+remote.requestCode+"|result_code="+code);
        }
        refreshTask();
        if(remote.embedded){
            if(isMainProcess()&&!hasAnyEmbeddedRemote()){
                embeddedHiddenByLocal=false;
                SdWindowHost.setEmbeddedAbove(false);
            }
            if(!hasActiveEmbeddedRemote()){
                if(isMainProcess()&&!hasPendingOrActiveEmbeddedRemote()){
                    SdWindowHost.setEmbeddedAbove(false);
                }
                if(!stack.isEmpty()){
                    if(hostVisible)resume(stack.get(stack.size()-1));
                }else if(isMainProcess()&&!remoteLaunchPending()&&pendingStarts.get()==0&&!SdInstrumentation.requested()){
                    transitionQueue().postDelayed(new Runnable(){
                        public void run(){
                            if(stack.isEmpty()&&pendingStarts.get()==0&&!remoteLaunchPending()
                                    &&!hasActiveEmbeddedRemote()&&!hasLiveIndependentRemote()&&!SdInstrumentation.requested()){
                                try{SdServiceHost.closeAll();}catch(Exception ignored){}
                                SdRuntime.flushPendingPersistenceBeforeExit();
                                SdWindowHost.stop();
                                System.exit(0);
                            }
                        }
                    },200L);
                }
            }
            return;
        }
        if(foreground&&!stack.isEmpty()&&!mainTaskClosed){
            hostVisibility(true);
            if(SdWindowHost.isEmbedded())SdWindowHost.raiseEmbedded();
            else org.saildroid.host.HostApi.activateSelf();
        }
        if(mainTaskClosed&&stack.isEmpty()&&!hasLiveIndependentRemote()&&pendingStarts.get()==0){
            try{SdServiceHost.closeAll();}catch(Exception ignored){}
            SdRuntime.flushPendingPersistenceBeforeExit();
            SdWindowHost.stop();
            System.exit(0);
        }
    }
    public static void requestRemoteStart(final Intent intent,final IBinder callback){
        requestRemoteStart(intent,callback,SdApkPackage.NAME,null,false,false);
    }
    public static void requestRemoteStart(final Intent intent,final IBinder callback,final String callerPkg,final String callerClass,final boolean forResult){
        requestRemoteStart(intent,callback,callerPkg,callerClass,forResult,false);
    }
    public static void requestRemoteStart(final Intent intent,final IBinder callback,final String callerPkg,final String callerClass,final boolean forResult,final boolean embedded){
        final Intent snapshot=new Intent(intent);
        final ComponentName remoteCaller=callerPkg!=null&&callerClass!=null?new ComponentName(callerPkg,callerClass):null;
        final String referrer=callerPkg!=null?callerPkg:SdApkPackage.NAME;
        post(new Runnable(){
            public void run(){
                try{
                    mainTaskClosed=false;
                    SdRuntime.ensureUiHost(embedded);
                    hostVisible=true;
                    launch(snapshot,null,null,-1,callback,referrer,remoteCaller,forResult);
                }catch(Exception failure){
                    try{SdRemoteActivities.finish(callback,Activity.RESULT_CANCELED,null,false);}catch(RemoteException ignored){}
                    System.err.println("SDACTIVITY=remote_start_failed|type="+failure.getClass().getName());
                    failure.printStackTrace();
                }
            }
        });
    }
    public static void requestRemoteFinish(final IBinder callback){
        if(callback==null)return;
        post(new Runnable(){
            public void run(){
                ArrayList<Entry> matched=new ArrayList<Entry>();
                for(int i=stack.size()-1;i>=0;i--){
                    Entry candidate=stack.get(i);
                    if(candidate.remoteResult==callback||candidate.remoteObservers.contains(callback))matched.add(candidate);
                }
                for(Entry candidate:matched)requestFinish(candidate.token,Activity.RESULT_CANCELED,null);
            }
        });
    }

    public static void promoteHeadlessToUi(){
        post(new Runnable(){public void run(){
            try{
                SdRuntime.ensureUiHost(false);
                mainTaskClosed=false;
                prepareHostForegroundForLaunch();
                if(stack.isEmpty()){
                    launchMainActivity(SdApkPackage.APK);
                }else if(SdWindowHost.isStarted()){
                    SdWindowHost.requestFrame();
                }
            }catch(Throwable failure){
                System.err.println("SDACTIVITY=promote_headless_failed|type="+failure.getClass().getName());
            }
        }});
    }

    public static void launchMainActivity(String apk)throws Exception{
        if(!apk.equals(SdApkPackage.APK))throw new SecurityException("Application APK identity mismatch");
        ArrayList<Intent> restoredIntents=new ArrayList<Intent>();
        ArrayList<Bundle> restoredBundles=new ArrayList<Bundle>();
        if(SdRuntimeDiagnostics.consumeTombstoneSnapshot(restoredIntents,restoredBundles)&&!restoredIntents.isEmpty()){
            try{
                for(int i=0;i<restoredIntents.size();i++){
                    Bundle b=i<restoredBundles.size()?restoredBundles.get(i):null;
                    launch(restoredIntents.get(i),null,null,-1,null,SdApkPackage.NAME,null,false,b);
                }
                return;
            }catch(Exception restoreFailure){
                System.err.println("SDTOMBSTONE=launch_fallback|cause="+restoreFailure.getClass().getSimpleName());
            }
        }
        if(SdUiModeManager.isCarMode()){
            Intent[] carIntents=new Intent[]{
                new Intent("com.ucar.intent.action.UCAR").addCategory("com.ucar.intent.category.UCAR").setPackage(SdApkPackage.NAME),
                new Intent("com.ucar.intent.action.UCAR").setPackage(SdApkPackage.NAME),
                new Intent("huawei.intent.action.hicar.MAP").addCategory("huawei.intent.category.hicar.MAP").setPackage(SdApkPackage.NAME),
                new Intent("huawei.intent.action.hicar.MAP").setPackage(SdApkPackage.NAME),
                new Intent(Intent.ACTION_MAIN).addCategory("android.intent.category.CAR_MODE").setPackage(SdApkPackage.NAME),
                new Intent("com.baidu.carlife.action.MAIN").setPackage(SdApkPackage.NAME),
            };
            for(Intent ci:carIntents){
                List<ResolveInfo> resolved=SdApkPackage.resolveActivities(ci,null,0);
                if(resolved!=null&&!resolved.isEmpty()){
                    String cls=resolved.get(0).activityInfo.name;
                    ci.setComponent(new ComponentName(SdApkPackage.NAME,cls));
                    ci.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                    System.err.println("SDCAR=launch|action="+ci.getAction()+"|activity="+cls);
                    launch(ci);
                    return;
                }
            }
            System.err.println("SDCAR=launch_fallback|reason=no_car_activity_matched");
        }
        Intent intent=new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER).setPackage(SdApkPackage.NAME).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);launch(intent);
    }
    public static void requestStart(final Intent intent){
        requestStart(intent,null,null,-1);
    }
    public static void requestStart(final Intent intent,final IBinder resultTo,final String resultWho,final int requestCode){
        final boolean timing=SdWindowHost.activityTimingEnabled();
        if(timing){
            ComponentName component=intent.getComponent();
            tracePhase("start_request",component==null?null:component.getClassName());
        }
        Intent unwrapped=SdExternalIntents.unwrapChooser(intent);
        if(SdPermissionController.accepts(intent)||SdPermissionController.acceptsSettings(unwrapped)){
            requestPermissions(unwrapped,resultTo,resultWho,requestCode);return;
        }
        List<ResolveInfo> candidates=SdApkPackage.resolveActivities(intent,intent.getType(),0);
        if(candidates.isEmpty()){
            if(SdExternalIntents.dispatch(intent,resultTo,resultWho,requestCode))return;
            throw new ActivityNotFoundException(intent.toString());
        }
        if(SdExternalIntents.PACKAGE.equals(candidates.get(0).activityInfo.packageName)
                ||!SdApkPackage.NAME.equals(candidates.get(0).activityInfo.packageName)){
            if(SdExternalIntents.dispatch(intent,resultTo,resultWho,requestCode))return;
            throw new ActivityNotFoundException(intent.toString());
        }
        final String resolved=timing?candidates.get(0).activityInfo.name:null;
        if(timing)tracePhase("start_resolved",resolved);
        final Entry caller=resultTo!=null||requestCode>=0?find(resultTo):null;
        final String referrer=caller==null?SdApkPackage.NAME:caller.info.packageName;
        final Intent snapshot=new Intent(intent);
        pendingStarts.incrementAndGet();
        post(new Runnable(){public void run(){try{
            if(timing)tracePhase("start_dispatch",resolved);
            // The caller can finish between accepting this request and dispatch.
            // Retain its referrer, but detach results from a destroyed Activity.
            boolean callerAlive=caller!=null&&stack.contains(caller);
            if(caller!=null&&!callerAlive)System.err.println("SDACTIVITY=launch_caller_finished|class="+caller.info.name+"|request_code="+requestCode);
            launch(snapshot,callerAlive?caller.token:null,resultWho,callerAlive?requestCode:-1,null,referrer);
        }catch(Exception e){throw new IllegalStateException("Activity launch failed",e);}
        finally{
            if(pendingStarts.decrementAndGet()==0){
                if(stack.isEmpty()&&!pendingDestroys.isEmpty()&&!remoteLaunchPending()){
                    flushPendingTransitions("no-local-successor",true);
                }else if(!stack.isEmpty()&&(!pendingStops.isEmpty()||!pendingDestroys.isEmpty())){
                    Entry top=stack.get(stack.size()-1);
                    if(hasSettledDraw(top)){
                        flushPendingTransitions("window-already-drawn",true);
                    }
                }
            }
        }}});
    }
    private static void requestPermissions(Intent intent,final IBinder token,final String who,final int requestCode){
        final boolean settings=SdPermissionController.acceptsSettings(intent);
        final Entry caller=token!=null?findOrNull(token):settings&&!stack.isEmpty()?stack.get(stack.size()-1):null;
        if(caller==null){
            if(settings){SdExternalIntents.dispatch(new Intent(android.provider.Settings.ACTION_SETTINGS),null,null,-1);return;}
            throw new SecurityException("Permission dialog requires a hosted Activity");
        }
        if(!settings&&(requestCode<0||who==null||!who.startsWith("@android:requestPermissions:")))throw new SecurityException("Permission request requires an Activity result owner");
        final Intent snapshot=new Intent(intent);
        Runnable action=new Runnable(){public void run(){
            if(!stack.contains(caller))return;
            ActivityThread thread=ActivityThread.currentActivityThread();
            if(thread.getActivityClient(caller.token)==null)return;
            Activity target=thread.getActivity(caller.token);
            if(target==null||target.isFinishing())return;
            if(settings){SdPermissionController.showSettings(target,caller.token,who,requestCode);}
            else SdPermissionController.request(target,caller.token,snapshot,who,requestCode);
        }};
        if(Looper.myLooper()==Looper.getMainLooper())action.run();
        else post(action);
    }
    public static void deliverExternalResult(final IBinder token,final String who,final int requestCode,final int resultCode){
        deliverExternalResult(token,who,requestCode,resultCode,null);
    }
    public static void deliverExternalResult(final IBinder token,final String who,final int requestCode,final int resultCode,final Intent data){
        if(token==null||requestCode<0)return;
        post(new Runnable(){public void run(){
            Entry caller=findOrNull(token);
            if(caller==null||caller.activity==null||caller.activity.isFinishing())return;
            ArrayList<ResultInfo> results=new ArrayList<ResultInfo>();
            results.add(new ResultInfo(who,requestCode,resultCode,data==null?null:new Intent(data)));
            ActivityThread.currentActivityThread().handleSendResult(token,results,"SailDroid external intent completed");
        }});
    }
    public static boolean launchCrossAppIntentNow(final Intent intent,final String callerPackage,final String token){
        if(intent==null)return false;
        pendingStarts.incrementAndGet();
        try{
            if(callerPackage==null||!SdApkPackage.NAME.equals(callerPackage)){
                List<ResolveInfo> resolved=SdApkPackage.resolveActivities(intent,intent.getType(),0);
                if(resolved.isEmpty()||resolved.get(0)==null||resolved.get(0).activityInfo==null){
                    throw new SecurityException("Cross-app target Activity not found");
                }
                ActivityInfo target=resolved.get(0).activityInfo;
                if(!target.enabled||!target.exported||(target.permission!=null&&!target.permission.isEmpty())){
                    throw new SecurityException("Cross-app target Activity is not exported or requires permission: "+target.name);
                }
            }
            mainTaskClosed=false;
            // HostManager has already requested window activation before dispatching
            // cross_intent:; transition hostVisible now so verifyLaunch does not
            // pause/stop a freshly launched trampoline Activity before Wayland visibility arrives.
            prepareHostForegroundForLaunch();
            int before=stack.size();
            String effectiveCaller=callerPackage!=null&&!callerPackage.isEmpty()?callerPackage:SdApkPackage.NAME;
            launch(intent,null,null,-1,null,effectiveCaller);
            if(token!=null&&!token.isEmpty()&&stack.size()>before){
                Entry launched=stack.get(stack.size()-1);
                launched.crossAppToken=token;
                launched.crossAppCaller=effectiveCaller;
            }
            return true;
        }catch(Exception failure){
            String msg=failure.getMessage();
            SdRuntimeDiagnostics.write("SDCROSS_INTENT=launch_failed|token="+token+"|error="+failure.getClass().getSimpleName()+(msg!=null?"|msg="+msg:""));
            if(token!=null&&!token.isEmpty())SdExternalIntents.sendCrossAppResult(token,Activity.RESULT_CANCELED,null);
            return false;
        }finally{
            pendingStarts.decrementAndGet();
        }
    }
    public static void launchCrossAppIntent(final Intent intent,final String callerPackage,final String token){
        if(intent==null)return;
        pendingStarts.incrementAndGet();
        post(new Runnable(){public void run(){
            try{
                launchCrossAppIntentNow(intent,callerPackage,token);
            }finally{
                pendingStarts.decrementAndGet();
            }
        }});
    }
    public static void permissionSettingsClosed(IBinder token,String who,int requestCode){
        Entry caller=null;for(Entry entry:stack)if(entry.token==token)caller=entry;
        if(caller==null||caller.activity==null||caller.activity.isFinishing())return;
        if(requestCode>=0){
            ArrayList<ResultInfo> results=new ArrayList<ResultInfo>();results.add(new ResultInfo(who,requestCode,Activity.RESULT_OK,null));
            ActivityThread.currentActivityThread().handleSendResult(token,results,"SailDroid application permissions closed");
        }
        if(hostVisible&&isTop(token))resume(caller);
    }
    public static void openInstallerFile(android.net.Uri uri){
        if(!"org.saildroid.manager".equals(SdApkPackage.NAME))throw new IllegalStateException("Installer Activity unavailable");
        if(stack.isEmpty()||stack.get(stack.size()-1).activity==null){pendingInstallerUri=uri;return;}
        Entry e=stack.get(stack.size()-1);
        Intent intent=new Intent(Intent.ACTION_VIEW).setDataAndType(uri,"application/vnd.android.package-archive");
        ActivityThread.currentActivityThread().getInstrumentation().callActivityOnNewIntent(e.activity,intent);
        System.err.println("SDACTIVITY=new_intent|class="+e.info.name);
    }
    public static void requestFinishSubActivities(final IBinder token,final String who,final int requestCode){
        final Entry caller=findOrNull(token);
        if(caller==null)return;
        for(Remote remote:new ArrayList<Remote>(remoteActivities)){
            if(remote.caller==caller&&remote.requestCode==requestCode&&Objects.equals(remote.who,who)){
                SdRemoteActivities.requestFinish(remote.info,remote.callbackToken);
            }
        }
        post(new Runnable(){public void run(){
            if(!stack.contains(caller))return;
            ArrayList<Entry> matched=new ArrayList<Entry>();
            for(int i=stack.size()-1;i>=0;i--){Entry child=stack.get(i);if(child.resultTo==token&&child.requestCode==requestCode&&Objects.equals(child.resultWho,who))matched.add(child);}
            for(Entry child:matched)requestFinish(child.token,Activity.RESULT_CANCELED,null);
        }});
    }
    private static String taskAffinityOf(Entry entry){
        if(entry==null||entry.info==null)return null;
        String affinity=entry.info.taskAffinity;
        return (affinity!=null&&!affinity.isEmpty())?affinity:entry.info.packageName;
    }
    public static boolean shouldUpRecreateTask(IBinder token,String destAffinity){
        Entry source=findOrNull(token);
        if(source==null)return false;
        if(destAffinity==null||destAffinity.isEmpty())return false;
        Entry root=stack.isEmpty()?source:stack.get(0);
        String rootAffinity=taskAffinityOf(root);
        return rootAffinity!=null&&!rootAffinity.equals(destAffinity);
    }
    public static boolean requestFinishAffinity(IBinder token){
        Entry source=findOrNull(token);
        if(source==null)return false;
        int startIndex=stack.indexOf(source);
        if(startIndex<0)return false;
        String affinity=taskAffinityOf(source);
        ArrayList<Entry> targets=new ArrayList<Entry>();
        for(int i=startIndex;i>=0;i--){
            Entry entry=stack.get(i);
            if(affinity!=null&&!affinity.equals(taskAffinityOf(entry)))break;
            targets.add(entry);
        }
        if(targets.isEmpty())return false;
        for(int i=0;i<targets.size();i++){
            Entry target=targets.get(i);
            requestFinish(target.token,Activity.RESULT_CANCELED,null,i==targets.size()-1);
        }
        return true;
    }
    public static boolean requestNavigateUp(IBinder token,Intent destination,final int resultCode,Intent result){
        final Entry source=findOrNull(token);
        if(source==null)return false;
        final Intent intent=new Intent(Objects.requireNonNull(destination));
        List<ResolveInfo> candidates=SdApkPackage.resolveActivities(intent,intent.getType(),0);
        if(candidates.isEmpty())return false;
        ActivityInfo info=candidates.get(0).activityInfo;
        Entry selected=null;
        for(int index=stack.indexOf(source)-1;index>=0;index--){
            Entry entry=stack.get(index);
            if(entry.info.packageName.equals(info.packageName)&&entry.info.name.equals(info.name)){selected=entry;break;}
        }
        if(selected==null||selected.activity==null)return false;
        final Entry parent=selected;
        final boolean reuseParent=info.launchMode==ActivityInfo.LAUNCH_SINGLE_TOP
                ||info.launchMode==ActivityInfo.LAUNCH_SINGLE_TASK
                ||info.launchMode==ActivityInfo.LAUNCH_SINGLE_INSTANCE
                ||(intent.getFlags()&Intent.FLAG_ACTIVITY_CLEAR_TOP)!=0;
        final Intent resultData=result==null?null:new Intent(result);
        final ArrayList<Entry> children=new ArrayList<Entry>(stack.subList(stack.indexOf(parent)+(reuseParent?1:0),stack.indexOf(source)+1));
        Collections.reverse(children);
        post(new Runnable(){public void run(){
            if(!stack.contains(source)||!stack.contains(parent))return;
            pause(stack.get(stack.size()-1));
            if(reuseParent){
                intent.setExtrasClassLoader(parent.activity.getClassLoader());
                ActivityThread.currentActivityThread().getInstrumentation().callActivityOnNewIntent(parent.activity,intent);
            }else try{launch(intent,source.token,null,-1);}catch(Exception failure){throw new IllegalStateException("Up Activity launch failed",failure);}
            Entry last=children.get(children.size()-1);
            for(Entry child:children){
                if(!stack.contains(child))continue;
                int code=child==source?resultCode:Activity.RESULT_CANCELED;
                Intent data=child==source?resultData:null;
                requestFinish(child.token,code,data,reuseParent&&child==last);
            }
            System.err.println("SDACTIVITY=up_requested|from="+source.info.name+"|to="+parent.info.name+"|children="+children.size());
        }});
        return true;
    }
    public static boolean requestFinish(final IBinder token,final int resultCode,final Intent result){
        return requestFinish(token,resultCode,result,true);
    }
    private static boolean requestFinish(final IBinder token,final int resultCode,final Intent result,final boolean revealPrevious){
        final Entry e=findOrNull(token);
        if(e==null)return false;
        tracePhase("finish_request",e.info.name);
        if(System.getenv("SAILDROID_ANDROID_LOG_STDERR")!=null)new Throwable("SDACTIVITY=finish_requested|class="+e.info.name).printStackTrace();
        post(new Runnable(){public void run(){
            if(!stack.contains(e))return;
            tracePhase("finish_dispatch",e.info.name);
            boolean top=isTop(token);SdPermissionController.cancel(token);
            markFinishing(e);
            pause(e);
            Entry revealed=null;
            if(top&&revealPrevious&&stack.size()>1)revealed=stack.get(stack.size()-2);
            // The revealed Activity must start/resume and draw its first frame
            // before the finishing one stops/destroys, as in Android's
            // pause -> resume -> finishDrawing -> stop/destroy sequence.
            // Otherwise an in-app transition briefly has zero visible surfaces.
            if(e.resultTo!=null){
                Entry target=null;for(Entry candidate:stack)if(candidate.token==e.resultTo)target=candidate;
                if(target!=null&&target.activity!=null&&!target.activity.isFinishing()){
                    ArrayList<ResultInfo> results=new ArrayList<ResultInfo>();
                    results.add(new ResultInfo(e.resultWho,e.requestCode,resultCode,result==null?null:new Intent(result)));
                    tracePhase("finish_result_begin",target.info.name);
                    ActivityThread.currentActivityThread().handleSendResult(target.token,results,"SailDroid child Activity finished");
                    tracePhase("finish_result_end",target.info.name);
                    System.err.println("SDACTIVITY=result_delivered|request_code="+e.requestCode+"|result_code="+resultCode+"|target="+target.info.name);
                }
            }
            if(e.crossAppToken!=null){
                String crossToken=e.crossAppToken;
                e.crossAppToken=null;
                SdExternalIntents.sendCrossAppResult(crossToken,resultCode,result==null?null:new Intent(result));
            }
            for(IBinder callback:remoteCallbacks(e))try{SdRemoteActivities.finish(callback,resultCode,result,hostVisible);}catch(RemoteException failure){System.err.println("SDACTIVITY=remote_caller_ended");}
            pendingStops.remove(e);
            stack.remove(e);
            boolean revealedEmbedded=false;
            if(top&&isMainProcess()&&embeddedHiddenByLocal&&!hasRemainingAboveEmbedded()&&hasAnyEmbeddedRemote()){
                embeddedHiddenByLocal=false;
                SdWindowHost.setEmbeddedAbove(true);
                revealedEmbedded=true;
            }
            boolean occludedByEmbedded=isMainProcess()&&!embeddedHiddenByLocal&&hasActiveEmbeddedRemote();
            if(occludedByEmbedded){
                SdWindowHost.setEmbeddedAbove(true);
            }
            if(!revealedEmbedded&&!occludedByEmbedded&&revealed!=null&&hostVisible){
                ensureVisibleActivitiesBehindTop();
                if(revealed.activity!=null)resume(revealed);
            }
            refreshTask();
            boolean hasLocalSuccessor=!revealedEmbedded&&!occludedByEmbedded&&(!stack.isEmpty()||pendingStarts.get()>0);
            boolean topAlreadyDrawn=pendingStarts.get()==0&&!stack.isEmpty()
                    &&hasSettledDraw(stack.get(stack.size()-1));
            if(hostVisible&&hasLocalSuccessor&&e.activity!=null&&!topAlreadyDrawn){
                SdWindowSession.markActivityExiting(token);
                if(!pendingDestroys.contains(e))pendingDestroys.add(e);
                scheduleTransitionTimeout();
                System.err.println("SDACTIVITY=finish_deferred|class="+e.info.name+"|awaiting="+(stack.isEmpty()?"pending-start":stack.get(stack.size()-1).info.name));
                return;
            }
            destroyNow(e,"SailDroid Activity finish");
            if(topAlreadyDrawn&&(!pendingStops.isEmpty()||!pendingDestroys.isEmpty()||hasUnstoppedOccludedActivity())){
                flushPendingTransitions("window-already-drawn",true);
            }
            if(stack.isEmpty())checkEmptyStackExit(e);
        }});return true;
    }
    public static void onHostActivated(){
        if(mainTaskClosed&&stack.isEmpty()&&isMainProcess()){
            mainTaskClosed=false;
            embeddedHiddenByLocal=false;
            hostVisible=true;
            try{
                launchMainActivity(SdApkPackage.APK);
            }catch(Exception failure){
                System.err.println("SDACTIVITY=relaunch_after_close_failed|error="+failure.getClass().getSimpleName());
            }
        }
    }
    public static void closeTask(){
        ActivityThread thread=ActivityThread.currentActivityThread();
        for(Entry entry:stack)if(entry.activity==null){closeWhenReady=true;return;}
        final boolean retainForIndependent=isMainProcess()&&hasLiveIndependentRemote();
        final boolean retainForGms=SdGmsPolicy.isGmsPackage(SdApkPackage.NAME)&&(SdServiceHost.hasLiveServices()||Boolean.getBoolean("saidroid.headless"));
        final boolean willExit=!retainForIndependent&&!retainForGms;
        if(willExit){
            try{SdRuntime.flushPendingPersistenceBeforeExit();}catch(Throwable ignored){}
            Thread watchdog=new Thread(new Runnable(){
                @Override public void run(){
                    try{Thread.sleep(2000L);}catch(InterruptedException ignored){}
                    System.err.println("SDACTIVITY=close_watchdog_halt|package="+SdApkPackage.NAME);
                    Runtime.getRuntime().halt(0);
                }
            },"sd-close-watchdog");
            watchdog.setDaemon(true);
            watchdog.start();
        }
        try{
            for(Remote r:new ArrayList<Remote>(remoteActivities)){
                if(r.embedded&&r.callbackToken!=null){
                    try{SdRemoteActivities.requestFinish(r.info,r.callbackToken);}catch(Throwable ignored){}
                }
            }
            try{flushPendingTransitions("task-close",true);}catch(Throwable ignored){}
            try{SdRuntimeDiagnostics.clearTombstoneSnapshot();}catch(Throwable ignored){}
            while(!stack.isEmpty()){
                Entry e=stack.get(stack.size()-1);
                try{SdPermissionController.cancel(e.token);}catch(Throwable ignored){}
                try{pause(e);}catch(Throwable ignored){}
                for(IBinder callback:remoteCallbacks(e))try{SdRemoteActivities.finish(callback,Activity.RESULT_CANCELED,null,false);}catch(Throwable ignored){}
                try{destroyNow(e,"Sailfish task closed");}catch(Throwable failure){
                    System.err.println("SDACTIVITY=close_destroy_error|class="+(e.info!=null?e.info.name:"")+"|type="+failure.getClass().getSimpleName());
                }
                stack.remove(e);
            }
            try{refreshTask();}catch(Throwable ignored){}
            if(isMainProcess()&&hasLiveIndependentRemote()){
                // Keep main process alive (unmapped from Switcher) while an independent
                // multi-window task (e.g. a mini-app) is still open so its services stay up.
                mainTaskClosed=true;
                embeddedHiddenByLocal=false;
                hostVisible=false;
                foregroundWindowDrawn=false;
                SdWindowHost.setEmbeddedAbove(false);
                SdWindowHost.unmapIdle();
                System.err.println("SDACTIVITY=main_task_closed|retained_for_independent_tasks=true");
                return;
            }
            if(SdGmsPolicy.isGmsPackage(SdApkPackage.NAME)&&(SdServiceHost.hasLiveServices()||Boolean.getBoolean("saidroid.headless"))){
                mainTaskClosed=true;
                hostVisible=false;
                foregroundWindowDrawn=false;
                SdWindowHost.unmapIdle();
                System.err.println("SDACTIVITY=gms_main_closed|retained_for_services=true");
                return;
            }
            try{SdServiceHost.closeAll();}catch(Throwable failure){
                System.err.println("SDACTIVITY=close_services_error|type="+failure.getClass().getSimpleName());
            }
            try{SdRuntime.flushPendingPersistenceBeforeExit();}catch(Throwable ignored){}
            try{SdWindowHost.stop();}catch(Throwable ignored){}
        }finally{
            if(willExit){
                System.exit(0);
            }
        }
    }
    public static boolean requestMoveTaskToBack(IBinder token,boolean nonRoot){
        Entry caller=findOrNull(token);
        if(caller==null||stack.isEmpty())return false;
        if(!nonRoot&&!isTaskRootToken(token,null))return false;
        final Entry root=stack.get(0);
        final Entry targetCaller=caller;
        final boolean foreground=hostVisible;
        final boolean embedded=SdWindowHost.isEmbedded();
        if(embedded){
            // Unmap only the embedded child surface and notify the parent so it
            // restores its own stack (or minimizes itself only if its stack is empty).
            SdWindowHost.unmapIdle();
        }else if(SdWindowHost.isDialogWindow()){
            // Secondary helper processes calling moveTaskToBack must unmap
            // completely instead of leaving a ghost window.
            SdWindowHost.unmapIdle();
        } else if(!SdWindowHost.moveTaskToBack()){
            return false;
        }
        post(new Runnable(){public void run(){
            if(!stack.contains(root))return;
            hostVisibility(false);
            if(foreground||embedded){
                java.util.LinkedHashSet<IBinder> callbacks=new java.util.LinkedHashSet<IBinder>(remoteCallbacks(root));
                if(targetCaller!=null&&targetCaller!=root)callbacks.addAll(remoteCallbacks(targetCaller));
                for(IBinder callback:callbacks){
                    try{SdRemoteActivities.background(callback);}
                    catch(RemoteException ended){System.err.println("SDACTIVITY=remote_caller_ended");}
                }
            }
            System.err.println("SDACTIVITY=task_backgrounded|class="+root.info.name+"|retained=true");
        }});
        return true;
    }
}
