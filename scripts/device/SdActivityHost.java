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
import java.util.concurrent.atomic.AtomicInteger;

/** Real API 28 ActivityThread lifecycle, hosted asynchronously behind Wayland. */
public final class SdActivityHost {
    // Process-local endpoint for PackageManager.buildRequestPermissionsIntent.
    static final String PERMISSION_CONTROLLER_PACKAGE="org.saildroid.permissioncontroller";
    static final long TRANSITION_DRAW_TIMEOUT_MS=5000L;
    private static final List<Entry> stack=Collections.synchronizedList(new ArrayList<Entry>());
    private static final ArrayList<Entry> pendingStops=new ArrayList<Entry>();
    private static final ArrayList<Entry> pendingDestroys=new ArrayList<Entry>();
    private static Handler transitionHandler;
    private static final Runnable transitionTimeoutRunnable=new Runnable(){
        public void run(){flushPendingTransitions("draw-timeout",false);}
    };
    private static boolean hostVisible=true;
    private static volatile boolean excludeFromRecents;
    private static Configuration currentDisplayConfiguration;
    private static int ident;
    private static boolean closeWhenReady;
    private static final AtomicInteger pendingStarts=new AtomicInteger();
    private static android.net.Uri pendingInstallerUri;
    private static final ArrayList<Remote> remoteActivities=new ArrayList<Remote>();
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
        Entry caller;ActivityInfo info;String who;int requestCode;IBinder callbackToken;boolean awaiting=true,ready,backgrounded;
    }
    private static boolean remoteLaunchPending(){for(Remote r:remoteActivities)if(r.awaiting)return true;return false;}
    private static volatile List<ActivityManager.RunningTaskInfo> taskSnapshot=Collections.emptyList();
    private static void refreshTask(){
        if(stack.isEmpty()){taskSnapshot=Collections.emptyList();return;}
        Entry base=stack.get(0),top=stack.get(stack.size()-1);
        ActivityManager.RunningTaskInfo task=new ActivityManager.RunningTaskInfo();
        task.id=1;
        task.baseActivity=new ComponentName(base.info.packageName,base.info.name);
        task.topActivity=new ComponentName(top.info.packageName,top.info.name);task.numActivities=stack.size();
        for(Remote remote:remoteActivities)if(remote.ready&&!remote.backgrounded){task.topActivity=new ComponentName(remote.info.packageName,remote.info.name);task.numActivities++;}
        task.lastActiveTime=android.os.SystemClock.elapsedRealtime();task.configuration.setTo(displayConfiguration());
        taskSnapshot=Collections.singletonList(task);
    }
    public static IBinder appTaskBinder(){return appTask;}
    private static ActivityManager.RecentTaskInfo recentTaskInfo(){
        ActivityManager.RecentTaskInfo info=new ActivityManager.RecentTaskInfo();
        info.userId=Process.myUid()/100000;
        info.configuration.setTo(displayConfiguration());
        if(stack.isEmpty()){
            info.id=-1;
            info.persistentId=-1;
            info.numActivities=0;
            return info;
        }
        Entry base=stack.get(0),top=stack.get(stack.size()-1);
        info.id=1;
        info.persistentId=1;
        info.baseIntent=base.intent!=null?new Intent(base.intent):new Intent().setComponent(new ComponentName(base.info.packageName,base.info.name));
        info.baseActivity=new ComponentName(base.info.packageName,base.info.name);
        info.realActivity=info.baseActivity;
        info.topActivity=new ComponentName(top.info.packageName,top.info.name);
        info.numActivities=stack.size();
        for(Remote remote:remoteActivities)if(remote.ready&&!remote.backgrounded){
            info.topActivity=new ComponentName(remote.info.packageName,remote.info.name);
            info.numActivities++;
        }
        info.lastActiveTime=SystemClock.elapsedRealtime();
        try{info.taskDescription=SdServices.getActivityTaskDescription(top.token);}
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
        for(Entry e:stack){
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
        Bundle savedState;
        Entry clearTopTarget;
        IBinder resultTo;String resultWho;int requestCode=-1;
        String crossAppToken;
        IBinder remoteResult;
        ComponentName remoteCaller;
        boolean remoteForResult;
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
        for(Entry e:stack)if(e.token==token)return e;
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
    public static boolean willActivityBeVisible(IBinder token){
        if(token==null||!hostVisible)return false;
        Entry target=findOrNull(token);
        if(target==null||(target.activity!=null&&target.activity.isFinishing()))return false;
        if(isTop(token))return true;
        int idx=stack.indexOf(target);
        if(idx<0)return false;
        for(int i=idx+1;i<stack.size();i++){
            Entry above=stack.get(i);
            if(above.activity!=null&&!above.activity.isFinishing()
                    &&SdWindowSession.isOpaqueFullscreenWindow(above.token)){
                return false;
            }
        }
        return true;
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
    public static boolean isTaskRootToken(IBinder token,java.util.Set<IBinder> fallbackOrderedTokens){
        if(token==null)return false;
        synchronized(stack){
            if(!stack.isEmpty()){
                for(int i=0;i<stack.size();i++){
                    Entry e=stack.get(i);
                    if(e.activity!=null&&e.activity.isFinishing())continue;
                    return e.token==token;
                }
                return stack.get(0).token==token;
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
        for(Entry caller:stack)if(caller.token==e.resultTo)return new ComponentName(caller.info.packageName,caller.info.name);
        return null;
    }
    public static String callingPackage(IBinder token){
        Entry e=findOrNull(token);
        if(e==null)return null;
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
    private static void pause(Entry e){
        if(!e.resumed)return;
        tracePhase("pause_begin",e.info.name);
        ActivityThread.currentActivityThread().handlePauseActivity(e.token,false,false,0,new PendingTransactionActions(),"SailDroid host background");
        e.resumed=false;
        tracePhase("pause_end",e.info.name);
    }
    private static void stop(Entry e){
        if(e.stopped)return;
        tracePhase("stop_begin",e.info.name);
        Bundle captured=SdRuntimeDiagnostics.captureActivityInstanceState(e.activity);
        if(captured!=null)e.savedState=captured;
        ActivityThread.currentActivityThread().handleStopActivity(e.token,false,0,new PendingTransactionActions(),false,"SailDroid host background");
        e.stopped=true;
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
        ActivityThread.currentActivityThread().handleResumeActivity(e.token,true,false,"SailDroid host foreground");
        e.resumed=true;e.stopped=false;
        tracePhase("resume_end",e.info.name);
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
        if(SdInstrumentation.requested()){System.err.println("SDINSTRUMENTATION=activity_stack_empty|process_retained=true");return;}
        if(lastFinished!=null&&lastFinished.remoteResult!=null){
            hostVisible=false;
            SdWindowHost.moveTaskToBack();
            System.err.println("SDACTIVITY=remote_stack_empty|process_retained=true");
            return;
        }
        try{SdServiceHost.closeAll();}catch(Exception failure){throw new IllegalStateException("Service cleanup failed",failure);}
        SdWindowHost.stop();System.exit(0);
    }
    static void flushPendingTransitions(String reason){
        flushPendingTransitions(reason,true);
    }
    static void flushPendingTransitions(String reason,boolean allowDestroyWhenUndrawn){
        if(transitionHandler!=null)transitionHandler.removeCallbacks(transitionTimeoutRunnable);
        if(pendingStops.isEmpty()&&pendingDestroys.isEmpty())return;
        Entry top=stack.isEmpty()?null:stack.get(stack.size()-1);
        boolean topOccludes=!hostVisible||(top!=null&&SdWindowSession.isOpaqueFullscreenWindow(top.token));
        ArrayList<Entry> stops=new ArrayList<Entry>(pendingStops);
        pendingStops.clear();
        int stoppedCount=0;
        for(Entry s:stops){
            if(!stack.contains(s))continue;
            if(hostVisible&&isTop(s.token))continue;
            pause(s);
            if(topOccludes){
                stop(s);
                stoppedCount++;
            }
        }
        boolean topDrawn=top!=null&&!awaitingClearTopFinish(top)&&SdWindowSession.hasDrawnWindow(top.token);
        boolean canDestroy=allowDestroyWhenUndrawn||topDrawn||!SdWindowSession.hasAnyDrawnWindow();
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
        if(pendingStops.isEmpty()&&pendingDestroys.isEmpty())return;
        if(stack.isEmpty())return;
        Entry top=stack.get(stack.size()-1);
        if(top.token!=activityToken||pendingStarts.get()>0)return;
        if(hasSettledDraw(top)){
            flushPendingTransitions("window-drawn-and-idle",true);
        }
    }
    public static void onWindowDrawn(final IBinder activityToken){
        if(activityToken==null)return;
        // finishDrawing still holds the WindowSession monitor. Deliver the
        // outgoing Activity's lifecycle callbacks after that draw returns.
        post(new Runnable(){public void run(){maybeFlushForTop(activityToken);}});
    }
    public static void onActivityIdle(final IBinder activityToken){
        if(activityToken==null)return;
        Runnable action=new Runnable(){public void run(){
            for(Entry entry:stack)if(entry.token==activityToken)entry.idle=true;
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
    public static void hostVisibility(boolean active){
        SdRuntimeDiagnostics.captureUncaught();
        if(hostVisible==active)return;hostVisible=active;
        try{Class.forName("SdLocationManager").getMethod("setHostForeground",boolean.class).invoke(null,Boolean.valueOf(active));}catch(Throwable ignored){}
        if(active){
            SdWindowHost.cancelCover();
            if(stack.isEmpty())return;
            Entry e=stack.get(stack.size()-1);
            if(e.activity!=null)resume(e);
            refreshTask();
            System.err.println("SDACTIVITY=host_visibility|foreground=true|activity="+e.info.name);
            return;
        }
        long started = android.os.SystemClock.uptimeMillis();
        long coverGeneration = SdWindowHost.commitCover(SdWindowHost.captureCover());
        long queued = android.os.SystemClock.uptimeMillis();
        try {
            flushPendingTransitions("host-background");
            if(stack.isEmpty())return;
            Entry e=stack.get(stack.size()-1);
            if(e.activity!=null){
                pause(e);if(!remoteLaunchPending())stop(e);
            }
            ArrayList<Intent> snapIntents=new ArrayList<Intent>();
            ArrayList<Bundle> snapBundles=new ArrayList<Bundle>();
            for(Entry item:stack){
                if(item.intent!=null&&(item.activity==null||!item.activity.isFinishing())){
                    snapIntents.add(item.intent);
                    snapBundles.add(item.savedState);
                }
            }
            SdRuntimeDiagnostics.saveTombstoneSnapshot(snapIntents,snapBundles);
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
        boolean reuseRemote=remoteResult!=null&&!hostVisible&&(info.launchMode!=ActivityInfo.LAUNCH_MULTIPLE||(request.getFlags()&Intent.FLAG_ACTIVITY_SINGLE_TOP)!=0);
        if(((remoteResult==null&&requestCode<0&&reuseTop)||reuseRemote)&&previous!=null&&(previous.activity==null||!previous.activity.isFinishing())&&previous.info.packageName.equals(info.packageName)&&previous.info.name.equals(info.name)){
            Intent delivered=new Intent(request).setComponent(new ComponentName(info.packageName,info.name));
            deliverNewIntent(previous,delivered,referrer);
            previous.intent=delivered;
            if(remoteResult!=null){
                previous.remoteObservers.add(remoteResult);
                if(previous.activity!=null)SdRemoteActivities.ready(remoteResult);
            }
            refreshTask();
            System.err.println("SDACTIVITY=reused|class="+info.name+"|reason=same-top-component");
            return;
        }
        final Entry e=new Entry();e.token=new Binder();e.info=info;e.intent=new Intent(request).setComponent(new ComponentName(info.packageName,info.name));
        e.remoteResult=remoteResult;
        e.remoteCaller=remoteCaller;
        e.remoteForResult=remoteForResult;
        if(requestCode>=0){find(resultTo);e.resultTo=resultTo;e.resultWho=resultWho;e.requestCode=requestCode;}
        info.applicationInfo=ActivityThread.currentApplication().getApplicationInfo();
        final ActivityThread thread=ActivityThread.currentActivityThread();
        // Android pauses the outgoing Activity before creating/resuming its
        // successor. Stop remains deferred until the new Activity draws Frame #1.
        // Reversing this order exposes two resumed Activities or a blank interval.
        if(previous!=null&&previous.activity!=null)pause(previous);
        SdServices.registerActivity(e.token,info,e.intent,SdDisplayShim.DISPLAY_ID);stack.add(e);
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
        if(target.activity==null||thread.getActivityClient(target.token)!=null){
            try{
                ClientTransaction t=ClientTransaction.obtain(thread.getApplicationThread(),target.token);
                t.addCallback(NewIntentItem.obtain(Collections.singletonList(new ReferrerIntent(intent,referrer)),false));
                t.schedule();
            }catch(android.os.RemoteException failure){
                throw new IllegalStateException("Cannot schedule activity new intent",failure);
            }
            return;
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
        Entry entry = find(token);
        verifyLaunch(ActivityThread.currentActivityThread(),entry,null,0);
        System.err.println("SDACTIVITY=relaunch_reported|class="+entry.info.name);
    }
    private static void verifyLaunch(final ActivityThread thread,final Entry e,final Entry old,final int attempt){
        transitionQueue().post(new Runnable(){public void run(){try{
            if(!stack.contains(e))return;
            e.record=ActivityThread.class.getMethod("getActivityClient",IBinder.class).invoke(thread,e.token);
            // Android 9 getActivity() dereferences an absent client record.
            // Launch and relaunch transactions can still be queued here.
            e.activity=e.record==null?null:thread.getActivity(e.token);
            if((e.activity==null||e.record==null)&&attempt<160){
                if(attempt>0&&(attempt==1||attempt%20==0))System.err.println("SDACTIVITY=transaction_pending|class="+e.info.name+"|attempt="+attempt);
                transitionQueue().postDelayed(new Runnable(){public void run(){verifyLaunch(thread,e,old,attempt+1);}},8);
                return;
            }
            if(e.activity==null||e.record==null)throw new IllegalStateException("Activity transaction did not create the requested Activity|class="+e.info.name+"|attempts="+attempt);
            Method state=e.record.getClass().getMethod("getLifecycleState");state.setAccessible(true);int lifecycle=(Integer)state.invoke(e.record);
            e.resumed=lifecycle==ActivityLifecycleItem.ON_RESUME;e.stopped=lifecycle==ActivityLifecycleItem.ON_STOP;
            tracePhase("launch_verified",e.info.name);
            if(!hostVisible){
                flushPendingTransitions("host-background");
                pause(e);stop(e);
                if(old!=null&&stack.contains(old)){pause(old);stop(old);}
            }else{
                if(old!=null&&stack.contains(old))deferStop(old);
                if((!pendingStops.isEmpty()||!pendingDestroys.isEmpty())&&isTop(e.token)&&pendingStarts.get()==0&&hasSettledDraw(e)){
                    flushPendingTransitions("window-already-drawn",true);
                }
            }
            refreshTask();
            System.err.println("SDACTIVITY=launched|class="+e.info.name+"|resumed="+e.resumed+"|stack="+stack.size()+"|dispatch=client-transaction");
            System.err.println("SDRUNTIME=activity_ready|package="+e.info.packageName);
            if(e.remoteResult!=null)SdRemoteActivities.ready(e.remoteResult);
            for(IBinder observer:e.remoteObservers)SdRemoteActivities.ready(observer);
            SdRuntimeDiagnostics.captureUncaught();
            if(pendingInstallerUri!=null){android.net.Uri uri=pendingInstallerUri;pendingInstallerUri=null;openInstallerFile(uri);}
            if(closeWhenReady)closeTask();
        }catch(Exception failure){throw new IllegalStateException("Activity transaction completion failed",failure);}}});
    }

    private static void startRemote(Intent intent,ActivityInfo info,IBinder resultTo,String who,int requestCode){
        final Remote remote=new Remote();remote.info=info;remote.who=who;remote.requestCode=requestCode;
        remote.caller=resultTo!=null?find(resultTo):stack.isEmpty()?null:stack.get(stack.size()-1);
        if(requestCode>=0&&remote.caller==null)throw new IllegalStateException("Remote Activity result requires a live caller");
        remoteActivities.add(remote);
        if(remote.caller!=null)pause(remote.caller);
        String callerClass=remote.caller!=null?remote.caller.info.name:null;
        remote.callbackToken=SdRemoteActivities.start(new Intent(intent),info,callerClass,requestCode>=0,new SdRemoteActivities.Lifecycle(){
            public void ready(){
                if(!remoteActivities.contains(remote)||remote.ready)return;
                remote.awaiting=false;remote.ready=true;
                flushPendingTransitions("remote-ready");
                if(remote.caller!=null&&stack.contains(remote.caller)){pause(remote.caller);stop(remote.caller);}
                refreshTask();System.err.println("SDACTIVITY=remote_ready|class="+remote.info.name+"|process="+remote.info.processName);
            }
            public void finished(int code,Intent value,boolean foreground){completeRemote(remote,code,value,foreground);}
            public void backgrounded(){
                if(!remoteActivities.contains(remote)||remote.backgrounded)return;
                remote.backgrounded=true;
                refreshTask();
                for(Remote active:remoteActivities)if(active.awaiting||active.ready&&!active.backgrounded)return;
                if(!stack.isEmpty()){
                    hostVisibility(true);
                    org.saildroid.host.HostApi.activateSelf();
                }
                System.err.println("SDACTIVITY=remote_backgrounded|class="+remote.info.name+"|process="+remote.info.processName);
            }
            public void failed(String type){System.err.println("SDACTIVITY=remote_failed|class="+remote.info.name+"|type="+type);completeRemote(remote,Activity.RESULT_CANCELED,null,!remote.ready&&hostVisible);}
        });
        System.err.println("SDACTIVITY=remote_requested|class="+info.name+"|process="+info.processName);
    }
    private static void completeRemote(Remote remote,int code,Intent value,boolean foreground){
        if(!remoteActivities.remove(remote))return;
        Entry caller=remote.caller;
        if(caller!=null&&stack.contains(caller)&&caller.activity!=null&&!caller.activity.isFinishing()&&remote.requestCode>=0){
            ArrayList<ResultInfo> results=new ArrayList<ResultInfo>();results.add(new ResultInfo(remote.who,remote.requestCode,code,value));
            ActivityThread.currentActivityThread().handleSendResult(caller.token,results,"SailDroid remote Activity finished");
            System.err.println("SDACTIVITY=remote_result_delivered|request_code="+remote.requestCode+"|result_code="+code);
        }
        refreshTask();
        if(foreground&&!stack.isEmpty()){
            hostVisible=true;resume(stack.get(stack.size()-1));org.saildroid.host.HostApi.activateSelf();
        }
    }
    public static void requestRemoteStart(final Intent intent,final IBinder callback){
        requestRemoteStart(intent,callback,SdApkPackage.NAME,null,false);
    }
    public static void requestRemoteStart(final Intent intent,final IBinder callback,final String callerPkg,final String callerClass,final boolean forResult){
        final Intent snapshot=new Intent(intent);
        final ComponentName remoteCaller=callerPkg!=null&&callerClass!=null?new ComponentName(callerPkg,callerClass):null;
        final String referrer=callerPkg!=null?callerPkg:SdApkPackage.NAME;
        post(new Runnable(){
            public void run(){
                try{
                    boolean idle=stack.isEmpty();
                    SdRuntime.ensureUiHost();
                    if(idle)hostVisibility(true);
                    launch(snapshot,null,null,-1,callback,referrer,remoteCaller,forResult);
                    // Complete the foreground handoff before the queued Activity launch runs.
                    hostVisibility(true);
                    org.saildroid.host.HostApi.activateSelf();
                }catch(Exception failure){
                    try{SdRemoteActivities.finish(callback,Activity.RESULT_CANCELED,null,false);}catch(RemoteException ignored){}
                    throw new IllegalStateException("Remote Activity launch failed",failure);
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
        post(new Runnable(){public void run(){
            if(!stack.contains(caller))return;
            ActivityThread thread=ActivityThread.currentActivityThread();
            if(thread.getActivityClient(caller.token)==null)return;
            Activity target=thread.getActivity(caller.token);
            if(target==null||target.isFinishing())return;
            if(settings){pause(caller);SdPermissionController.showSettings(target,caller.token,who,requestCode);}
            else SdPermissionController.request(target,caller.token,snapshot,who,requestCode);
        }});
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
    public static void launchCrossAppIntent(final Intent intent,final String callerPackage,final String token){
        if(intent==null)return;
        post(new Runnable(){public void run(){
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
                int before=stack.size();
                launch(intent,null,null,-1,null,callerPackage!=null&&!callerPackage.isEmpty()?callerPackage:SdApkPackage.NAME);
                if(token!=null&&!token.isEmpty()&&stack.size()>before){
                    stack.get(stack.size()-1).crossAppToken=token;
                }
            }catch(Exception failure){
                System.err.println("SDCROSS_INTENT=launch_failed|token="+token+"|error="+failure.getClass().getSimpleName());
                if(token!=null&&!token.isEmpty())SdExternalIntents.sendCrossAppResult(token,Activity.RESULT_CANCELED,null);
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
            if(revealed!=null&&hostVisible&&revealed.activity!=null)resume(revealed);
            refreshTask();
            boolean hasLocalSuccessor=!stack.isEmpty()||pendingStarts.get()>0;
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
            if(topAlreadyDrawn&&(!pendingStops.isEmpty()||!pendingDestroys.isEmpty())){
                flushPendingTransitions("window-already-drawn",true);
            }
            if(stack.isEmpty())checkEmptyStackExit(e);
        }});return true;
    }
    public static void closeTask(){
        ActivityThread thread=ActivityThread.currentActivityThread();
        for(Entry entry:stack)if(entry.activity==null){closeWhenReady=true;return;}
        flushPendingTransitions("task-close",true);
        SdRuntimeDiagnostics.clearTombstoneSnapshot();
        while(!stack.isEmpty()){
            Entry e=stack.get(stack.size()-1);SdPermissionController.cancel(e.token);pause(e);
            for(IBinder callback:remoteCallbacks(e))try{SdRemoteActivities.finish(callback,Activity.RESULT_CANCELED,null,false);}catch(RemoteException ignored){}
            destroyNow(e,"Sailfish task closed");stack.remove(e);
        }
        refreshTask();
        try{SdServiceHost.closeAll();}catch(Exception failure){throw new IllegalStateException("Service cleanup failed",failure);}
        SdWindowHost.stop();
        System.exit(0);
    }
    public static boolean requestMoveTaskToBack(IBinder token,boolean nonRoot){
        Entry caller=findOrNull(token);
        if(caller==null||stack.isEmpty())return false;
        if(!nonRoot&&caller!=stack.get(0))return false;
        final Entry root=stack.get(0);
        final boolean foreground=hostVisible;
        if(!SdWindowHost.moveTaskToBack())return false;
        post(new Runnable(){public void run(){
            if(!stack.contains(root))return;
            hostVisibility(false);
            if(foreground)for(IBinder callback:remoteCallbacks(root)){
                try{SdRemoteActivities.background(callback);}
                catch(RemoteException ended){System.err.println("SDACTIVITY=remote_caller_ended");}
            }
            System.err.println("SDACTIVITY=task_backgrounded|class="+root.info.name+"|retained=true");
        }});
        return true;
    }
}
