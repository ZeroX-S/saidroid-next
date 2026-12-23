import android.content.res.Configuration;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.Region;
import android.os.Binder;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;
import android.view.Gravity;
import android.view.IWindow;
import android.view.IWindowId;
import android.view.IWindowFocusObserver;
import android.view.IWindowSession;
import android.view.InputChannel;
import android.view.InputDevice;
import android.view.InputEventSender;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.View;
import android.view.ViewTreeObserver;
import android.view.WindowManager;
import android.view.WindowManagerGlobal;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.LinkedHashMap;

/** Local windows own native GPU surfaces (or software diagnostic buffers) and kernel InputChannels. */
public final class SdWindowSession implements InvocationHandler {
    private static final SdWindowSession instance=new SdWindowSession();
    // Qt 5 QWindow::Visibility values reported over qt_extended_surface.
    static final int VISIBILITY_HIDDEN=0;
    static final int VISIBILITY_MINIMIZED=3;
    private static final int MIN_COVER_WINDOW_PX=16;
    private static final int FULLSCREEN_TOLERANCE_PX=2;
    private static final int MAX_SUBWINDOW_PARENT_DEPTH=4;
    private static final float DIM_LIGHT_STATUS_BAR_THRESHOLD=0.35f;
    private static final int STATUS_BAR_BG_OPAQUE=0xFF000000;
    private static final int STATUS_BAR_BG_TRANSLUCENT=0x66000000;
    static boolean isBackgroundVisibility(int value){return value==VISIBILITY_HIDDEN||value==VISIBILITY_MINIMIZED;}
    private final Binder binder=new Binder();
    private final IWindowSession service;
    private final LinkedHashMap<IBinder,Window> windows=new LinkedHashMap<IBinder,Window>();
    private volatile boolean touchMode=true;
    private boolean focused,everFocused;
    private boolean everVisible,hostSurfaceVisible=true;
    private boolean hostInteractive=true,hostLocked;
    private boolean keepScreenOnActive;
    private boolean hasShowWhenLockedLocked(){
        for(Window w:windows.values()){
            if(w.visibility==View.VISIBLE&&(w.attributes.flags&WindowManager.LayoutParams.FLAG_SHOW_WHEN_LOCKED)!=0)return true;
        }
        return false;
    }
    private boolean isScreenAwakeLocked(){return hostInteractive&&(!hostLocked||hasShowWhenLockedLocked());}
    private boolean isEffectiveVisibleLocked(){return hostSurfaceVisible&&isScreenAwakeLocked();}
    private boolean computeKeepScreenOnLocked(){
        if(!isEffectiveVisibleLocked()||windows.isEmpty())return false;
        ArrayList<Window> ordered=orderedWindows();
        int minW=Math.max(1,SdDisplayShim.WIDTH-FULLSCREEN_TOLERANCE_PX);
        int minH=Math.max(1,SdDisplayShim.HEIGHT-FULLSCREEN_TOLERANCE_PX);
        int opaqueRank=Integer.MIN_VALUE;
        for(int i=ordered.size()-1;i>=0;i--){
            Window w=ordered.get(i);
            if(w.visibility!=View.VISIBLE)continue;
            IBinder tok=globalWindowBand(w)>0?null:owningActivityToken(w);
            if(tok!=null&&exitingActivities.contains(tok))continue;
            int rank=globalWindowBand(w)>0?Integer.MAX_VALUE:activityStackRank(w);
            if(opaqueRank!=Integer.MIN_VALUE&&rank<opaqueRank)break;
            if((w.attributes.flags&WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)!=0)return true;
            if(globalWindowBand(w)==0&&opaqueRank==Integer.MIN_VALUE&&isOpaqueFullscreen(w,minW,minH)){
                opaqueRank=rank;
            }
        }
        return false;
    }
    private void syncKeepScreenOnLocked(){
        boolean want=computeKeepScreenOnLocked();
        if(want==keepScreenOnActive)return;
        keepScreenOnActive=want;
        System.err.println("SDWINDOW=keep_screen_on|active="+want);
        SdPower.setWindowKeepScreenOn(want);
    }
    private Window gesture;
    private boolean deferredEdgeDown;
    private long deferredEdgeDownSeq;
    private float deferredDownX,deferredDownY;
    private static final long EDGE_DOWN_DEFER_TIMEOUT_MS=140L;
    private static volatile Method cachedHapticMethod;
    private static volatile boolean hapticMethodResolved;
    private long downTime;
    private int sequence;
    private int windowOrder;
    private int keyboardHeight;
    private final LinkedHashMap<Integer,Touch> touches=new LinkedHashMap<Integer,Touch>();
    private final java.util.HashSet<IBinder> exitingActivities=new java.util.HashSet<IBinder>();
    private ArrayList<Window> cachedOrderedWindows;
    private Object[] cachedClientArray;
    private final Rect displayBounds=new Rect();
    private final Rect tempBufferFrame=new Rect();
    private final Configuration emptyConfiguration=new Configuration();
    private final MotionEvent.PointerProperties[][] pointerPropertiesPool=new MotionEvent.PointerProperties[33][];
    private final MotionEvent.PointerCoords[][] pointerCoordsPool=new MotionEvent.PointerCoords[33][];
    private static final boolean traceInput=Boolean.getBoolean("saidroid.diagnostics.input")||System.getenv("SAILDROID_TRACE_INPUT")!=null;
    /* 环境变量门控（sdtool --env 能直接给）：触摸从 native 进来之后，Java 这一层
       在哪一步被丢掉，必须能一眼看出来——是没找到目标窗口、还是 InputChannel 拒收。
       系统属性走不通（launcher 不转发 -D），所以这里用 getenv。 */
    private static final boolean diagInput=System.getenv("SAILDROID_DIAG_INPUT")!=null;
    private static final boolean backGestureEnabled=System.getenv("SAILDROID_DISABLE_BACK_GESTURE")==null;
    private static final boolean statusBarEnabled=System.getenv("SAILDROID_DISABLE_STATUS_BAR")==null;
    private boolean sbInitialized,sbLightIcons;
    private volatile boolean sbVisible;
    private int sbWidth,sbHeight;
    private volatile int sbBgColor;
    private float sbDimAbove;
    private Window sbController;
    private static final long SB_RESAMPLE_DEBOUNCE_MS=350L;
    private static volatile long lastSbDrawPostMs;
    private static final Runnable sbResampleRunnable=new Runnable(){
        @Override public void run(){
            synchronized(instance){
                if(instance.sbVisible&&instance.sbBgColor==0&&instance.isEffectiveVisibleLocked()){
                    instance.syncStatusBar(true);
                }
            }
        }
    };
    private static boolean diagDumped;
    private final BackGesture backGesture=new BackGesture();
    /**
     * Edge-swipe Back gesture recognizer for Sailfish OS.
     * Starts inside either left/right edge strip (52dp wide, covering touches just inside
     * Sailfish Lipstick's ~20px minimize-to-Cover bezel as well as full edge touches) below
     * the top status/toolbar strip, and triggers KEYCODE_BACK when swiped horizontally inward
     * without excessive vertical drift.
     */
    static final class BackGesture {
        static final int SIDE_NONE=0,SIDE_LEFT=1,SIDE_RIGHT=2;
        static final int ACTION_PASS=0,ACTION_ARMED=1,ACTION_CONSUME=2,ACTION_FIRE=3,ACTION_CANCELED=4;
        private static final int STATE_IDLE=0,STATE_TRACKING=1,STATE_ARMED=2,STATE_REJECTED=3;
        private static final long MAX_ARM_MS=800L;
        private static final float HORIZONTAL_RATIO=1.8f;

        private int state=STATE_IDLE;
        private int side=SIDE_NONE;
        private int pointerId=-1;
        private float startX,startY,lastInwardDx,lastAbsDy;
        private long startTimeMs;
        private float triggerPx,cancelSlopPx,outwardSlopPx,retractPx;

        int side(){return side;}
        float lastInwardDx(){return lastInwardDx;}
        float lastAbsDy(){return lastAbsDy;}
        boolean isArmed(){return state==STATE_ARMED;}
        boolean isActive(){return state==STATE_TRACKING||state==STATE_ARMED;}
        float progress(){
            if(triggerPx<=0f)return 0f;
            float p=lastInwardDx/triggerPx;
            return p<0f?0f:(p>1f?1f:p);
        }

        void reset(){
            state=STATE_IDLE;
            side=SIDE_NONE;
            pointerId=-1;
            lastInwardDx=0f;
            lastAbsDy=0f;
        }

        int onDown(int id,boolean firstPointer,float x,float y,long timeMs,
                   int displayWidth,int topExclusionPx,float density){
            if(!firstPointer){
                if(state==STATE_TRACKING||state==STATE_ARMED)state=STATE_REJECTED;
                return ACTION_PASS;
            }
            reset();
            if(displayWidth<=0)return ACTION_PASS;
            float d=density>0f?density:1f;
            int edgePx=Math.min(Math.round(52f*d),displayWidth/5);
            int topPx=Math.max(topExclusionPx,Math.round(48f*d));
            if(y<topPx)return ACTION_PASS;
            if(x<=edgePx)side=SIDE_LEFT;
            else if(x>=displayWidth-edgePx)side=SIDE_RIGHT;
            else return ACTION_PASS;
            state=STATE_TRACKING;
            pointerId=id;
            startX=x;
            startY=y;
            startTimeMs=timeMs;
            triggerPx=Math.round(52f*d);
            cancelSlopPx=Math.round(24f*d);
            outwardSlopPx=Math.round(12f*d);
            retractPx=Math.round(28f*d);
            return ACTION_PASS;
        }

        int onMove(int id,float x,float y,long timeMs){
            if(state==STATE_IDLE||state==STATE_REJECTED||id!=pointerId)return ACTION_PASS;
            float inwardDx=side==SIDE_LEFT?(x-startX):(startX-x);
            float absDy=Math.abs(y-startY);
            lastInwardDx=inwardDx;
            lastAbsDy=absDy;
            if(state==STATE_TRACKING){
                if((timeMs-startTimeMs)>MAX_ARM_MS||absDy>cancelSlopPx||inwardDx<-outwardSlopPx){
                    state=STATE_REJECTED;
                    return ACTION_PASS;
                }
                if(inwardDx>=triggerPx&&inwardDx>=absDy*HORIZONTAL_RATIO){
                    state=STATE_ARMED;
                    return ACTION_ARMED;
                }
                return ACTION_PASS;
            }
            return ACTION_CONSUME;
        }

        int onUp(int id){
            if(state==STATE_IDLE)return ACTION_PASS;
            if(id!=pointerId)return state==STATE_ARMED?ACTION_CONSUME:ACTION_PASS;
            boolean armed=(state==STATE_ARMED);
            boolean commit=armed&&lastInwardDx>=retractPx;
            int savedSide=side;
            float savedDx=lastInwardDx;
            float savedDy=lastAbsDy;
            reset();
            side=savedSide;
            lastInwardDx=savedDx;
            lastAbsDy=savedDy;
            if(!armed)return ACTION_PASS;
            return commit?ACTION_FIRE:ACTION_CANCELED;
        }

        void onCancel(){reset();}
    }
    private static final class Touch { final int pointerId;float x,y;Touch(int id,float x,float y){pointerId=id;this.x=x;this.y=y;} }
    private static final class Window {
        final IWindow client;
        final WindowManager.LayoutParams attributes=new WindowManager.LayoutParams();
        final Rect baseFrame=new Rect(),frame=new Rect(),displayFrame=new Rect(),contentInsets=new Rect(),visibleInsets=new Rect();
        final Region transparent=new Region(),touchable=new Region();
        final ArrayList<IWindowFocusObserver> observers=new ArrayList<IWindowFocusObserver>();
        long surface;
        InputChannel channel;
        InputEventSender sender;
        IWindowId id;
        int visibility;
        int order;
        int z;
        int touchableInsets;
        int lastWidth,lastHeight;
        boolean drawn;
        boolean traversalTraceArmed;
        boolean drawRequested;
        boolean hasFocus;
        boolean sbDrawListenerArmed;
        Window(IWindow client){this.client=client;}
    }
    private SdWindowSession(){service=(IWindowSession)Proxy.newProxyInstance(IWindowSession.class.getClassLoader(),new Class<?>[]{IWindowSession.class},this);binder.attachInterface(service,"android.view.IWindowSession");}
    public static IWindowSession service(){return instance.service;}
    public static boolean hasDrawnWindow(IBinder activityToken){
        synchronized(instance){
            if(activityToken==null||instance.exitingActivities.contains(activityToken))return false;
            for(Window w:instance.windows.values()){
                if(w.attributes.token==activityToken&&w.visibility==View.VISIBLE&&w.drawn)return true;
            }
            return false;
        }
    }
    private static boolean isAppWindowType(int type){
        return type>=WindowManager.LayoutParams.FIRST_APPLICATION_WINDOW
                &&type<=WindowManager.LayoutParams.LAST_APPLICATION_WINDOW;
    }
    static boolean isNonOpaqueAttributes(WindowManager.LayoutParams lp){
        if(lp==null)return false;
        int fmt=lp.format;
        if(fmt==PixelFormat.TRANSLUCENT||fmt==PixelFormat.TRANSPARENT)return true;
        if((lp.flags&(WindowManager.LayoutParams.FLAG_DIM_BEHIND|WindowManager.LayoutParams.FLAG_SHOW_WALLPAPER))!=0)return true;
        return lp.alpha>=0f&&lp.alpha<1f;
    }
    private static boolean isOpaqueFullscreen(Window w,int minW,int minH){
        if(!isAppWindowType(w.attributes.type)||isNonOpaqueAttributes(w.attributes))return false;
        int effW=w.baseFrame.isEmpty()?w.lastWidth:Math.max(w.lastWidth,w.baseFrame.width());
        int effH=w.baseFrame.isEmpty()?w.lastHeight:Math.max(w.lastHeight,w.baseFrame.height());
        boolean fullW=effW>=minW||(effW==0&&w.attributes.width==WindowManager.LayoutParams.MATCH_PARENT);
        boolean fullH=effH>=minH||(effH==0&&w.attributes.height==WindowManager.LayoutParams.MATCH_PARENT);
        return fullW&&fullH;
    }
    /** True only when the activity has a visible full-screen opaque window that fully occludes activities below it. */
    public static boolean isOpaqueFullscreenWindow(IBinder activityToken){
        synchronized(instance){
            if(activityToken==null||instance.exitingActivities.contains(activityToken))return false;
            int minW=Math.max(1,SdDisplayShim.WIDTH-FULLSCREEN_TOLERANCE_PX);
            int minH=Math.max(1,SdDisplayShim.HEIGHT-FULLSCREEN_TOLERANCE_PX);
            for(Window w:instance.windows.values()){
                if(w.attributes.token!=activityToken||w.visibility!=View.VISIBLE||!w.drawn)continue;
                if(!isAppWindowType(w.attributes.type)||isNonOpaqueAttributes(w.attributes))continue;
                if(w.lastWidth<minW||w.lastHeight<minH)continue;
                return true;
            }
            return false;
        }
    }
    /** True when the non-exiting activity has at least one app window and none is opaque full-screen. */
    public static boolean hasNonOpaqueWindow(IBinder activityToken){
        synchronized(instance){
            if(activityToken==null||instance.exitingActivities.contains(activityToken))return false;
            int minW=Math.max(1,SdDisplayShim.WIDTH-FULLSCREEN_TOLERANCE_PX);
            int minH=Math.max(1,SdDisplayShim.HEIGHT-FULLSCREEN_TOLERANCE_PX);
            boolean sawAppWindow=false;
            for(Window w:instance.windows.values()){
                if(w.attributes.token!=activityToken||!isAppWindowType(w.attributes.type))continue;
                sawAppWindow=true;
                if(isOpaqueFullscreen(w,minW,minH))return false;
            }
            return sawAppWindow;
        }
    }
    public static boolean hasSubstantiveDrawnWindow(IBinder activityToken){
        synchronized(instance){
            if(activityToken==null||instance.exitingActivities.contains(activityToken))return false;
            for(Window w:instance.windows.values()){
                if(w.attributes.token!=activityToken||w.visibility!=View.VISIBLE||!w.drawn)continue;
                if(w.lastWidth>2&&w.lastHeight>2)return true;
            }
            return false;
        }
    }
    public static boolean hasAnyDrawnWindow(){
        synchronized(instance){
            for(Window w:instance.windows.values()){
                if(w.visibility==View.VISIBLE&&w.drawn)return true;
            }
            return false;
        }
    }
    public static void markActivityExiting(IBinder activityToken){
        if(activityToken==null)return;
        synchronized(instance){
            instance.exitingActivities.add(activityToken);
            java.util.HashSet<IBinder> clientBinders=new java.util.HashSet<IBinder>();
            for(Window w:instance.windows.values()){
                if(w.attributes.token==activityToken){
                    w.attributes.flags|=WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE|WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE;
                    clientBinders.add(w.client.asBinder());
                }
            }
            if(!clientBinders.isEmpty()){
                for(Window w:instance.windows.values()){
                    if(clientBinders.contains(w.attributes.token)){
                        w.attributes.flags|=WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE|WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE;
                    }
                }
            }
            instance.cachedOrderedWindows=null;
            instance.updateLayers();
            try{instance.updateFocus();}
            catch(android.os.RemoteException failure){throw new IllegalStateException(failure);}
            instance.syncStatusBar();
            instance.syncKeepScreenOnLocked();
        }
    }
    public static void clearActivityExiting(IBinder activityToken){
        if(activityToken!=null)synchronized(instance){
            if(instance.exitingActivities.remove(activityToken)){
                instance.cachedOrderedWindows=null;
                instance.syncStatusBar();
                instance.syncKeepScreenOnLocked();
            }
        }
    }
    private static volatile android.os.Handler mainHandler;
    private static android.os.Handler mainQueue(){
        android.os.Handler h=mainHandler;
        if(h==null){
            Looper looper=Looper.getMainLooper();
            if(looper!=null){h=new android.os.Handler(looper);mainHandler=h;}
        }
        return h;
    }
    /** One actual touch-mode state is shared by WindowManager and all local
     * window sessions; the host compositor remains outside this process scope. */
    public static void setInTouchMode(final boolean value){
        if(instance.touchMode==value)return;
        instance.touchMode=value;
        android.os.Handler h=mainQueue();
        if(h==null)return;
        h.post(new Runnable(){public void run(){
            synchronized(instance){
                try{for(Window window:instance.windows.values())window.client.windowFocusChanged(window.hasFocus,instance.touchMode);}
                catch(android.os.RemoteException failure){throw new IllegalStateException("Touch mode window notification failed",failure);}
            }
        }});
    }
    /** Crash-time diagnostics: the client side of every registered window, in attach order. */
    static Object[] windowClients(){
        synchronized(instance){
            if(instance.cachedClientArray!=null)return instance.cachedClientArray;
            Object[] clients=new Object[instance.windows.size()];
            int index=0;
            for(Window window:instance.windows.values())clients[index++]=window.client;
            instance.cachedClientArray=clients;
            return clients;
        }
    }
    /**
     * Cover-snapshot candidates from the topmost opaque full-screen Activity upward,
     * preserving underlying visible Activities behind translucent/floating top windows.
     * Falls back to visible laid-out windows if none currently report drawn.
     */
    private Object[] collectCoverClients(boolean requireDrawn){
        ArrayList<Window> ordered=orderedWindows();
        int minW=Math.max(1,SdDisplayShim.WIDTH-FULLSCREEN_TOLERANCE_PX);
        int minH=Math.max(1,SdDisplayShim.HEIGHT-FULLSCREEN_TOLERANCE_PX);
        int opaqueRank=Integer.MIN_VALUE;
        for(int i=ordered.size()-1;i>=0;i--){
            Window w=ordered.get(i);
            if(w.visibility!=View.VISIBLE)continue;
            if(requireDrawn?!w.drawn:(w.lastWidth<MIN_COVER_WINDOW_PX||w.lastHeight<MIN_COVER_WINDOW_PX))continue;
            IBinder actToken=owningActivityToken(w);
            if(actToken!=null&&exitingActivities.contains(actToken))continue;
            if(globalWindowBand(w)==0&&isOpaqueFullscreen(w,minW,minH)){
                opaqueRank=activityStackRank(w);
                break;
            }
        }
        ArrayList<Object> active=new ArrayList<Object>(ordered.size());
        for(Window w:ordered){
            if(w.visibility!=View.VISIBLE)continue;
            if(requireDrawn?!w.drawn:(w.lastWidth<MIN_COVER_WINDOW_PX||w.lastHeight<MIN_COVER_WINDOW_PX))continue;
            IBinder actToken=owningActivityToken(w);
            if(actToken!=null&&exitingActivities.contains(actToken))continue;
            if(globalWindowBand(w)>0||activityStackRank(w)>=opaqueRank){
                active.add(w.client);
            }
        }
        return active.toArray();
    }
    static Object[] coverWindowClients(){
        synchronized(instance){
            Object[] drawn=instance.collectCoverClients(true);
            return drawn.length>0?drawn:instance.collectCoverClients(false);
        }
    }
    static int coverWindowZ(Object client){
        synchronized(instance){
            Window w=instance.windowOrNull(client);
            return w!=null?w.z:0;
        }
    }
    private Window window(Object client){if(!(client instanceof IWindow))throw new IllegalArgumentException("Unregistered window");Window result=windows.get(((IWindow)client).asBinder());if(result==null)throw new IllegalArgumentException("Unregistered window");return result;}
    private Window windowOrNull(Object client){return client instanceof IWindow?windows.get(((IWindow)client).asBinder()):null;}
    private int add(Object[] args,boolean display,boolean input)throws Exception{
        IWindow client=(IWindow)args[0];if(windows.containsKey(client.asBinder()))throw new IllegalStateException("Window already added");
        Window w=new Window(client);w.attributes.copyFrom((WindowManager.LayoutParams)args[2]);w.visibility=(Integer)args[3];
        if(exitingActivities.contains(w.attributes.token))
            w.attributes.flags|=WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE|WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE;
        if(display&&(Integer)args[4]!=SdDisplayShim.DISPLAY_ID)throw new IllegalArgumentException("Unknown display");
        w.surface=SdSurfaceStore.create();w.order=++windowOrder;
        SdWindowHost.markAppWindow(w.surface);
        w.displayFrame.set(0,0,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT);
        int topInset=computeTopStatusInset(w);
        int rectIndex=0;
        for(Object argument:args){
            if(argument instanceof Rect){
                Rect rect=(Rect)argument;
                rect.setEmpty();
                // ViewRoot measures WRAP_CONTENT against the initial display frame (rect 0).
                // Populate outContentInsets (rect 1) and outStableInsets (rect 2) immediately
                // to avoid an initial top=0 inset jump before the first relayout().
                if(rectIndex==0)rect.set(0,0,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT);
                else if((rectIndex==1||rectIndex==2)&&topInset>0)rect.top=topInset;
                rectIndex++;
            }
        }
        for(Object argument:args){
            if(argument instanceof android.view.DisplayCutout.ParcelableWrapper)((android.view.DisplayCutout.ParcelableWrapper)argument).set(android.view.DisplayCutout.NO_CUTOUT);
        }
        if(input){
            Looper looper=Looper.myLooper();
            InputChannel destination=null;for(Object arg:args)if(arg instanceof InputChannel)destination=(InputChannel)arg;
            if(looper==null||destination==null){
                SdSurfaceStore.remove(w.surface);
                throw new IllegalArgumentException(destination==null?"InputChannel output required":"Looper required for InputChannel");
            }
            InputChannel[] pair=null;
            InputChannel mine=null,theirs=null;
            boolean ok=false;
            try{
                pair=InputChannel.openInputChannelPair("SailDroid:"+w.attributes.getTitle());
                /* 哪一端给 InputEventSender、哪一端 transfer 给应用，决定了事件到底流向谁。
                   正常应是 pair[0] 留作 publisher、pair[1] 交给 ViewRootImpl；SAILDROID_INPUT_SWAP
                   只是把两端调换的对照实验开关（默认关）。 */
                boolean swap=System.getenv("SAILDROID_INPUT_SWAP")!=null;
                mine=swap?pair[1]:pair[0];theirs=swap?pair[0]:pair[1];
                w.channel=mine;w.sender=new InputEventSender(w.channel,looper){
                    @Override public void onInputEventFinished(int seq,boolean handled){if(traceInput||diagInput)System.err.println("SDINPUT=finished|sequence="+seq+"|handled="+handled);}
                };
                theirs.transferTo(destination);
                ok=true;
            }finally{
                if(!ok){
                    if(w.sender!=null){w.sender.dispose();w.sender=null;}
                    if(mine!=null)mine.dispose();
                    if(theirs!=null)theirs.dispose();
                    w.channel=null;
                    SdSurfaceStore.remove(w.surface);
                }
            }
        }
        w.id=createId(w);windows.put(client.asBinder(),w);cachedOrderedWindows=null;cachedClientArray=null;updateLayers();
        updateFocus();
        syncStatusBar();
        syncKeepScreenOnLocked();
        SdViewRepair.markDirty();
        System.err.println("SDWINDOW_SESSION=added|title="+w.attributes.getTitle());
        return 2|(touchMode?1:0); // ADD_FLAG_APP_VISIBLE and actual touch-mode state.
    }
    private IWindowId createId(final Window window){
        final Binder token=new Binder();
        IWindowId result=(IWindowId)Proxy.newProxyInstance(IWindowId.class.getClassLoader(),new Class<?>[]{IWindowId.class},new InvocationHandler(){
            @Override public Object invoke(Object p,Method m,Object[] a){
                switch(m.getName()){
                    case "asBinder":return token;
                    case "isFocused":return instance.focused&&top()==window;
                    case "registerFocusObserver":{window.observers.add((IWindowFocusObserver)a[0]);return null;}
                    case "unregisterFocusObserver":{window.observers.remove(a[0]);return null;}
                    default:throw new UnsupportedOperationException(m.toString());
                }
            }
        });token.attachInterface(result,"android.view.IWindowId");return result;
    }
    private static int globalWindowBand(Window w){
        return w.attributes.type>=WindowManager.LayoutParams.FIRST_SYSTEM_WINDOW?1:0;
    }
    private Window parentSubWindow(Window w){
        int t=w.attributes.type;
        if(t>=WindowManager.LayoutParams.FIRST_SUB_WINDOW&&t<=WindowManager.LayoutParams.LAST_SUB_WINDOW){
            IBinder tok=w.attributes.token;
            return tok!=null?windows.get(tok):null;
        }
        return null;
    }
    private IBinder owningActivityToken(Window w){
        Window cur=w;
        for(int depth=0;depth<MAX_SUBWINDOW_PARENT_DEPTH;depth++){
            Window parent=parentSubWindow(cur);
            if(parent==null)break;
            cur=parent;
        }
        return cur.attributes.token;
    }
    private int activityStackRank(Window w){
        if(globalWindowBand(w)>0)return Integer.MAX_VALUE;
        Window parent=parentSubWindow(w);
        IBinder actToken=parent!=null?parent.attributes.token:w.attributes.token;
        if(actToken==null)return Integer.MAX_VALUE-1;
        if(exitingActivities.contains(actToken))return -1;
        int idx=SdActivityHost.stackIndexOf(actToken);
        return idx>=0?idx:(Integer.MAX_VALUE-2);
    }
    private static int intraActivityRole(Window w){
        switch(w.attributes.type){
            case WindowManager.LayoutParams.TYPE_APPLICATION_MEDIA:return -2;
            case WindowManager.LayoutParams.TYPE_APPLICATION_MEDIA_OVERLAY:return -1;
            case WindowManager.LayoutParams.TYPE_BASE_APPLICATION:return 0;
            default:return 1;
        }
    }
    private static int layerType(Window w){
        return (globalWindowBand(w)<<8)|(intraActivityRole(w)+4);
    }
    private final java.util.Comparator<Window> windowOrderComparator=new java.util.Comparator<Window>(){
        public int compare(Window a,Window b){
            if(a==b)return 0;
            int band=Integer.compare(globalWindowBand(a),globalWindowBand(b));
            if(band!=0)return band;
            int act=Integer.compare(activityStackRank(a),activityStackRank(b));
            if(act!=0)return act;
            int roleA=intraActivityRole(a),roleB=intraActivityRole(b);
            if(roleA!=roleB)return Integer.compare(roleA,roleB);
            Window parentA=parentSubWindow(a),parentB=parentSubWindow(b);
            if(parentA==b)return roleA<0?-1:1;
            if(parentB==a)return roleB<0?1:-1;
            return Integer.compare(a.order,b.order);
        }
    };
    private ArrayList<Window> orderedWindows(){
        if(cachedOrderedWindows!=null)return cachedOrderedWindows;
        ArrayList<Window> ordered=new ArrayList<Window>(windows.values());
        java.util.Collections.sort(ordered,windowOrderComparator);
        cachedOrderedWindows=ordered;
        return ordered;
    }
    private static final int WINDOW_Z_STEP=10000;
    private void updateLayers(){
        int z=WINDOW_Z_STEP;
        for(Window w:orderedWindows()){
            w.z=z;
            SdSurfaceStore.z(w.surface,z);
            SdSurfaceViews.syncChildren(w.surface);
            z+=WINDOW_Z_STEP;
        }
        notifyWebViewStackChanged();
    }
    private static void notifyWebViewStackChanged(){
        try{
            Class<?> cls=Class.forName("SdWebViewProvider");
            cls.getMethod("notifyWindowStackChanged").invoke(null);
        }catch(Throwable ignored){}
    }
    /** True if any other visible window (Dialog, PopupWindow, IME, Toast, sub-window)
     *  is stacked above the window containing {@code view}, or if Maliit IME is open. */
    static boolean hasOverlayAbove(android.view.View view){
        if(view==null)return false;
        if(imeVisible())return true;
        android.view.View root=view.getRootView();
        if(root==null)return false;
        SdWindowSession inst=instance;
        if(inst==null)return false;
        synchronized(inst){
            if(inst.windows.size()<=1)return false;
            ArrayList<Window> ordered=inst.orderedWindows();
            int hostIdx=-1;
            for(int i=0;i<ordered.size();i++){
                Window w=ordered.get(i);
                android.view.View wRoot=SdViewDump.windowView(w.client);
                if(wRoot==root){hostIdx=i;break;}
            }
            if(hostIdx<0)return false;
            for(int i=hostIdx+1;i<ordered.size();i++){
                Window above=ordered.get(i);
                if(above.visibility==View.VISIBLE)return true;
            }
            return false;
        }
    }
    private static boolean imeVisible(){
        SdWindowSession inst=instance;
        if(inst==null)return false;
        synchronized(inst){
            return inst.keyboardHeight>0;
        }
    }
    private Window top(){Window result=null;for(Window w:orderedWindows())if(w.visibility==View.VISIBLE&&(w.attributes.flags&WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE)==0)result=w;return result;}
    private Window touchTarget(float x,float y){
        ArrayList<Window> ordered=orderedWindows();
        for(int index=ordered.size()-1;index>=0;index--){
            Window window=ordered.get(index);int flags=window.attributes.flags;
            if(window.visibility!=View.VISIBLE||window.sender==null||(flags&WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE)!=0)continue;
            boolean inside=x>=window.frame.left&&x<window.frame.right&&y>=window.frame.top&&y<window.frame.bottom;
            boolean modal=(flags&(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE|WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL))==0;
            if(inside||modal){
                if((flags&WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE)!=0)System.err.println("SDINPUT=nonfocusable_touch_target");
                return window;
            }
        }
        return null;
    }
    private void updateFocus()throws android.os.RemoteException{
        Window selected=top();
        for(Window w:windows.values()){
            boolean active=focused&&isScreenAwakeLocked()&&w==selected;if(w.hasFocus==active)continue;w.hasFocus=active;w.client.windowFocusChanged(active,touchMode);
            System.err.println("SDWINDOW_SESSION=focus|active="+active+"|title="+w.attributes.getTitle());
            for(IWindowFocusObserver observer:w.observers){if(active)observer.focusGained(w.id.asBinder());else observer.focusLost(w.id.asBinder());}
        }
    }
    private static void traceTraversal(String phase,Window window){
        SdRuntimeDiagnostics.write("SDWINDOW_PHASE="+phase+"|time_ns="+System.nanoTime()
                +"|tid="+android.os.Process.myTid()
                +"|thread_cpu_ms="+SystemClock.currentThreadTimeMillis()
                +"|queue="+window.surface+"|title="+window.attributes.getTitle());
    }
    private static void armTraversalTrace(final Window window){
        if(window.traversalTraceArmed)return;
        View root=SdViewDump.windowView(window.client);
        if(root==null)return;
        final ViewTreeObserver observer=root.getViewTreeObserver();
        if(!observer.isAlive())return;
        window.traversalTraceArmed=true;
        observer.addOnGlobalLayoutListener(new ViewTreeObserver.OnGlobalLayoutListener(){
            @Override public void onGlobalLayout(){
                if(observer.isAlive())observer.removeOnGlobalLayoutListener(this);
                if(SdWindowHost.activityTimingEnabled())traceTraversal("layout_complete",window);
            }
        });
        observer.addOnPreDrawListener(new ViewTreeObserver.OnPreDrawListener(){
            @Override public boolean onPreDraw(){
                if(observer.isAlive())observer.removeOnPreDrawListener(this);
                if(SdWindowHost.activityTimingEnabled())traceTraversal("pre_draw",window);
                return true;
            }
        });
    }
    private static volatile int cachedStatusBarHeight=-1;
    private static volatile int cachedStatusBarDensity=-1;
    private static int statusBarHeightPx(){
        int dpi=SdDisplayShim.DENSITY;
        int h=cachedStatusBarHeight;
        if(h>=0&&cachedStatusBarDensity==dpi)return h;
        int computed=0;
        try{
            android.content.res.Resources sys=android.content.res.Resources.getSystem();
            if(sys!=null){
                int id=sys.getIdentifier("status_bar_height","dimen","android");
                if(id!=0)computed=sys.getDimensionPixelSize(id);
            }
        }catch(Throwable ignored){}
        if(computed<=0)computed=Math.round(24f*dpi/160f);
        cachedStatusBarHeight=computed;
        cachedStatusBarDensity=dpi;
        return computed;
    }
    private static int computeTopStatusInset(Window w){
        if(SdDisplayShim.isLandscape()||SdUiModeManager.isCarMode())return 0;
        int type=w.attributes.type;
        if(type!=WindowManager.LayoutParams.TYPE_BASE_APPLICATION
                &&type!=WindowManager.LayoutParams.TYPE_APPLICATION
                &&type!=WindowManager.LayoutParams.TYPE_APPLICATION_STARTING
                &&type!=WindowManager.LayoutParams.TYPE_DRAWN_APPLICATION){
            return 0;
        }
        int flags=w.attributes.flags;
        boolean forceNotFull=(flags&WindowManager.LayoutParams.FLAG_FORCE_NOT_FULLSCREEN)!=0;
        if((!forceNotFull&&(flags&WindowManager.LayoutParams.FLAG_FULLSCREEN)!=0)
                ||(flags&WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS)!=0){
            return 0;
        }
        int vis=w.attributes.systemUiVisibility|w.attributes.subtreeSystemUiVisibility;
        if(!forceNotFull&&(vis&View.SYSTEM_UI_FLAG_FULLSCREEN)!=0){
            return 0;
        }
        int bar=statusBarHeightPx();
        if(bar<=0)return 0;
        Rect ref=(w.baseFrame!=null&&!w.baseFrame.isEmpty())?w.baseFrame:w.frame;
        if(ref.bottom>0&&ref.top>=bar)return 0;
        return Math.max(0,bar-Math.max(0,ref.top));
    }
    private void syncStatusBar(){syncStatusBar(false);}
    private void syncStatusBar(boolean resample){
        if(!statusBarEnabled)return;
        boolean visible=false;
        boolean lightIcons=false;
        int bgColor=0;
        float maxDimAbove=0f;
        View controllerView=null;
        Window activeController=null;
        int barW=SdDisplayShim.WIDTH;
        int barH=(SdDisplayShim.isLandscape()||SdUiModeManager.isCarMode())?0:statusBarHeightPx();
        if(isEffectiveVisibleLocked()&&!SdDisplayShim.isLandscape()&&!SdUiModeManager.isCarMode()&&barW>0&&barH>0){
            ArrayList<Window> ordered=orderedWindows();
            int minW=Math.max(1,SdDisplayShim.WIDTH-FULLSCREEN_TOLERANCE_PX);
            int minH=(SdDisplayShim.HEIGHT*3)/4;
            boolean runningDimmedAbove=false;
            float runningDimAbove=0f;
            boolean controllerDimmedAbove=false;
            float controllerDimAbove=0f;
            Window controller=null;
            for(int i=ordered.size()-1;i>=0;i--){
                Window w=ordered.get(i);
                if(w.visibility!=View.VISIBLE)continue;
                IBinder tok=globalWindowBand(w)>0?null:owningActivityToken(w);
                if(tok!=null&&exitingActivities.contains(tok))continue;
                boolean dims=(w.attributes.flags&WindowManager.LayoutParams.FLAG_DIM_BEHIND)!=0;
                if(isAppWindowType(w.attributes.type)){
                    Rect ref=(w.baseFrame!=null&&!w.baseFrame.isEmpty())?w.baseFrame:w.frame;
                    if(ref.top<=0&&ref.width()>=minW&&ref.height()>=minH){
                        boolean forceNotFull=(w.attributes.flags&WindowManager.LayoutParams.FLAG_FORCE_NOT_FULLSCREEN)!=0;
                        boolean fullFlags=(!forceNotFull&&(w.attributes.flags&WindowManager.LayoutParams.FLAG_FULLSCREEN)!=0)
                                ||(w.attributes.flags&WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS)!=0
                                ||(!forceNotFull&&((w.attributes.systemUiVisibility|w.attributes.subtreeSystemUiVisibility)
                                    &View.SYSTEM_UI_FLAG_FULLSCREEN)!=0);
                        if(fullFlags||isOpaqueFullscreen(w,minW,minH)){
                            controller=w;
                            controllerDimAbove=runningDimAbove;
                            controllerDimmedAbove=runningDimmedAbove;
                            break;
                        }
                        if(controller==null){
                            controller=w;
                            controllerDimAbove=runningDimAbove;
                            controllerDimmedAbove=runningDimmedAbove;
                        }
                    }
                }
                // Apply FLAG_DIM_BEHIND only to windows strictly behind w, never to w itself.
                if(dims){
                    if(w.attributes.dimAmount>runningDimAbove)runningDimAbove=w.attributes.dimAmount;
                    if(w.attributes.dimAmount>=DIM_LIGHT_STATUS_BAR_THRESHOLD)runningDimmedAbove=true;
                }
            }
            if(controller!=null&&computeTopStatusInset(controller)>0){
                visible=true;
                activeController=controller;
                maxDimAbove=controllerDimAbove;
                int flags=controller.attributes.flags;
                int uiVis=controller.attributes.systemUiVisibility|controller.attributes.subtreeSystemUiVisibility;
                boolean drawsBg=(flags&WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS)!=0;
                boolean translucent=(flags&WindowManager.LayoutParams.FLAG_TRANSLUCENT_STATUS)!=0;
                if(drawsBg)bgColor=0;
                else if(translucent)bgColor=STATUS_BAR_BG_TRANSLUCENT;
                else bgColor=STATUS_BAR_BG_OPAQUE;
                lightIcons=!controllerDimmedAbove&&bgColor==0
                        &&(uiVis&View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR)!=0;
                if(bgColor==0){
                    controllerView=SdViewDump.windowView(controller.client);
                }
            }
        }
        boolean stateChanged=!sbInitialized||sbVisible!=visible||sbWidth!=barW||sbHeight!=barH
                ||sbLightIcons!=lightIcons||sbBgColor!=bgColor||sbDimAbove!=maxDimAbove
                ||sbController!=activeController;
        if(!stateChanged&&!(resample&&visible&&bgColor==0&&controllerView!=null)){
            return;
        }
        sbInitialized=true;
        sbVisible=visible;
        sbWidth=barW;
        sbHeight=barH;
        sbLightIcons=lightIcons;
        sbBgColor=bgColor;
        sbDimAbove=maxDimAbove;
        sbController=activeController;
        if(bgColor==0&&controllerView!=null){
            SdWindowHost.updateStatusBar(visible,barW,barH,lightIcons,bgColor,controllerView,maxDimAbove);
        }else{
            SdWindowHost.updateStatusBar(visible,barW,barH,lightIcons,bgColor);
        }
    }
    private static void armStatusBarDrawListener(Window w){
        if(!statusBarEnabled||w==null||w.sbDrawListenerArmed||!isAppWindowType(w.attributes.type))return;
        if(Looper.myLooper()!=Looper.getMainLooper())return;
        View root=SdViewDump.windowView(w.client);
        if(root==null)return;
        android.view.ViewTreeObserver vto=root.getViewTreeObserver();
        if(vto==null||!vto.isAlive())return;
        w.sbDrawListenerArmed=true;
        vto.addOnDrawListener(new android.view.ViewTreeObserver.OnDrawListener(){
            @Override public void onDraw(){
                if(!instance.sbVisible||instance.sbBgColor!=0)return;
                long now=SystemClock.uptimeMillis();
                if(now-lastSbDrawPostMs<SB_RESAMPLE_DEBOUNCE_MS)return;
                lastSbDrawPostMs=now;
                android.os.Handler h=mainQueue();
                if(h!=null){
                    h.removeCallbacks(sbResampleRunnable);
                    h.postDelayed(sbResampleRunnable,SB_RESAMPLE_DEBOUNCE_MS);
                }
            }
        });
    }
    /** Compute Maliit IME anti-occlusion frame shift & insets for Activity, Dialog, BottomSheet, and subwindows. */
    static void computeImeLayout(WindowManager.LayoutParams attrs,Rect baseFrame,int displayHeight,
                                 int topInset,int keyboardHeight,Rect outFrame,
                                 Rect outContentInsets,Rect outVisibleInsets){
        computeImeLayout(attrs,baseFrame,baseFrame!=null?Math.max(0,baseFrame.right):0,displayHeight,
                topInset,keyboardHeight,outFrame,null,outContentInsets,outVisibleInsets);
    }
    /** Compute Maliit IME anti-occlusion frame, per-window displayFrame, & insets matching AOSP layoutWindowLw. */
    static void computeImeLayout(WindowManager.LayoutParams attrs,Rect baseFrame,int displayWidth,
                                 int displayHeight,int topInset,int keyboardHeight,Rect outFrame,
                                 Rect outDisplayFrame,Rect outContentInsets,Rect outVisibleInsets){
        outFrame.set(baseFrame);
        int clampedW=Math.max(0,displayWidth);
        int clampedH=Math.max(0,displayHeight);
        if(outDisplayFrame!=null)outDisplayFrame.set(0,0,clampedW,clampedH);
        outContentInsets.bottom=0;
        outVisibleInsets.bottom=0;
        if(keyboardHeight<=0||outFrame.isEmpty())return;
        int flags=attrs!=null?attrs.flags:0;
        if(!WindowManager.LayoutParams.mayUseInputMethod(flags))return;
        int imeTop=Math.max(0,clampedH-keyboardHeight);
        int softInput=attrs!=null?(attrs.softInputMode&WindowManager.LayoutParams.SOFT_INPUT_MASK_ADJUST)
                :WindowManager.LayoutParams.SOFT_INPUT_ADJUST_UNSPECIFIED;
        if(softInput==WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING)return;
        boolean isSubWindow=attrs!=null
                &&attrs.type>=WindowManager.LayoutParams.FIRST_SUB_WINDOW
                &&attrs.type<=WindowManager.LayoutParams.LAST_SUB_WINDOW;
        boolean isFloating=outFrame.height()<(clampedH-topInset-16)
                ||isSubWindow
                ||(attrs!=null&&(flags&WindowManager.LayoutParams.FLAG_DIM_BEHIND)!=0
                        &&outFrame.height()<clampedH);
        boolean layoutInScreen=(flags&WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN)!=0;
        boolean noLimits=(flags&WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS)!=0;
        if(isFloating&&!noLimits){
            int overlap=Math.max(0,outFrame.bottom-imeTop);
            if(overlap>0){
                int maxShift=Math.max(0,outFrame.top-Math.max(0,topInset));
                int shift=Math.min(overlap,maxShift);
                if(shift>0)outFrame.offset(0,-shift);
            }
        }
        boolean shouldResize=softInput==WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE
                ||(softInput==WindowManager.LayoutParams.SOFT_INPUT_ADJUST_UNSPECIFIED
                        &&outFrame.height()>=(clampedH*3)/4);
        // Match AOSP PhoneWindowManager.setAttachedWindowFrames: resizable subwindows
        // without FLAG_LAYOUT_IN_SCREEN (e.g., PopupWindow or WeChat's KeyboardWindow
        // using FLAG_NOT_FOCUSABLE|FLAG_ALT_FOCUSABLE_IM) shrink their frame to imeTop
        // so View.getHeight() updates and ViewRootImpl dispatches global layout.
        if(isSubWindow&&shouldResize&&!layoutInScreen&&!noLimits&&outFrame.bottom>imeTop){
            outFrame.bottom=Math.max(outFrame.top+1,imeTop);
        }
        int remainingOverlap=Math.max(0,outFrame.bottom-imeTop);
        if(shouldResize)outContentInsets.bottom=remainingOverlap;
        outVisibleInsets.bottom=remainingOverlap;
        if(outDisplayFrame!=null){
            outDisplayFrame.bottom=Math.min(clampedH,Math.max(imeTop,outFrame.bottom));
        }
    }
    private int relayout(Object[] a)throws Exception{
        Window w=window(a[0]);int oldLayer=layerType(w);if(a[2]!=null)w.attributes.copyFrom((WindowManager.LayoutParams)a[2]);
        if(exitingActivities.contains(w.attributes.token))
            w.attributes.flags|=WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE|WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE;
        if(layerType(w)!=oldLayer){cachedOrderedWindows=null;updateLayers();}
        int newVisibility=(Integer)a[5];
        if(newVisibility!=View.VISIBLE||w.visibility!=View.VISIBLE){
            w.drawn=false;
            w.drawRequested=false;
        }
        w.visibility=newVisibility;
        int requestedW=(Integer)a[3],requestedH=(Integer)a[4];
        int width=w.attributes.width==WindowManager.LayoutParams.MATCH_PARENT?SdDisplayShim.WIDTH:Math.max(1,Math.min(SdDisplayShim.WIDTH,requestedW));
        int height=w.attributes.height==WindowManager.LayoutParams.MATCH_PARENT?SdDisplayShim.HEIGHT:Math.max(1,Math.min(SdDisplayShim.HEIGHT,requestedH));
        displayBounds.set(0,0,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT);
        Gravity.apply(w.attributes.gravity,width,height,displayBounds,w.attributes.x,w.attributes.y,w.baseFrame);
        w.frame.set(w.baseFrame);
        for(int i=9;i<=14;i++)((Rect)a[i]).setEmpty();
        int topInset=computeTopStatusInset(w);
        computeImeLayout(w.attributes,w.baseFrame,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT,topInset,keyboardHeight,
                w.frame,w.displayFrame,(Rect)a[10],(Rect)a[11]);
        int frameW=w.frame.width(),frameH=w.frame.height();
        boolean resized=w.lastWidth!=0&&(w.lastWidth!=frameW||w.lastHeight!=frameH);
        w.lastWidth=frameW;w.lastHeight=frameH;
        ((Rect)a[8]).set(w.frame);
        if(topInset>0){
            ((Rect)a[10]).top=topInset;
            ((Rect)a[11]).top=topInset;
            ((Rect)a[12]).top=topInset;
        }
        ((android.view.DisplayCutout.ParcelableWrapper)a[15]).set(android.view.DisplayCutout.NO_CUTOUT);
        android.content.res.Configuration config=android.app.ActivityThread.currentApplication().getResources().getConfiguration();
        ((android.util.MergedConfiguration)a[16]).setConfiguration(config,emptyConfiguration);
        // DecorView draws its shadow padding inside the producer buffer. The
        // window frame and input coordinates exclude these surface insets.
        tempBufferFrame.set(w.frame);
        tempBufferFrame.left-=w.attributes.surfaceInsets.left;tempBufferFrame.top-=w.attributes.surfaceInsets.top;
        tempBufferFrame.right+=w.attributes.surfaceInsets.right;tempBufferFrame.bottom+=w.attributes.surfaceInsets.bottom;
        SdSurfaceStore.layout(w.surface,tempBufferFrame,w.visibility==View.VISIBLE);
        SdSurfaceViews.syncChildren(w.surface);
        SdSurfaceStore.dim(w.surface,(w.attributes.flags&WindowManager.LayoutParams.FLAG_DIM_BEHIND)!=0?w.attributes.dimAmount:0);
        boolean surfaceChanged;
        if(newVisibility==View.VISIBLE){
            surfaceChanged=SdSurfaceStore.attach((Surface)a[17],w.surface);
        }else{
            SdSurfaceStore.detach((Surface)a[17]);
            surfaceChanged=false;
        }
        boolean firstDraw=newVisibility==View.VISIBLE&&(!w.drawRequested||surfaceChanged);
        if(firstDraw){
            w.drawRequested=true;
            w.drawn=false;
            if(SdWindowHost.activityTimingEnabled()){
                traceTraversal("relayout",w);
                armTraversalTrace(w);
            }
        }
        // Activity windows are commonly added GONE and become VISIBLE only
        // during relayout. Deliver focus after that visibility transition.
        updateFocus();
        syncStatusBar();
        syncKeepScreenOnLocked();
        if(resized)SdViewRepair.markDirty();
        return (firstDraw?WindowManagerGlobal.RELAYOUT_RES_FIRST_TIME:0)
                | (surfaceChanged?WindowManagerGlobal.RELAYOUT_RES_SURFACE_CHANGED:0)
                | (resized?WindowManagerGlobal.RELAYOUT_RES_SURFACE_RESIZED:0)
                | (touchMode?WindowManagerGlobal.RELAYOUT_RES_IN_TOUCH_MODE:0);
    }
    @Override public synchronized Object invoke(Object p,Method m,Object[] a)throws Throwable{
        String n=m.getName();
        switch(n){
            case "asBinder":return binder;
            case "toString":return "SailDroid local WindowSession";
            case "hashCode":return System.identityHashCode(p);
            case "equals":return p==a[0];
            case "addToDisplay":return add(a,true,true);
            case "add":return add(a,false,true);
            case "addToDisplayWithoutInputChannel":return add(a,true,false);
            case "addWithoutInputChannel":return add(a,false,false);
            case "relayout":return relayout(a);
            case "remove":{
                Window w=windowOrNull(a[0]);if(w==null)return null;
                if(gesture==w)deliver(MotionEvent.ACTION_CANCEL,0,0,0,System.nanoTime());
                windows.remove(w.client.asBinder());cachedOrderedWindows=null;cachedClientArray=null;
                if(w.sender!=null)w.sender.dispose();if(w.channel!=null)w.channel.dispose();
                SdSurfaceStore.remove(w.surface);SdSurfaceViews.syncChildren(w.surface);updateLayers();updateFocus();syncStatusBar();syncKeepScreenOnLocked();return null;
            }
            case "getInTouchMode":return touchMode;
            case "setInTouchMode":{setInTouchMode((Boolean)a[0]);return null;}
            case "getDisplayFrame":{
                Window w=windowOrNull(a[0]);
                if(w!=null&&!w.displayFrame.isEmpty())((Rect)a[1]).set(w.displayFrame);
                else ((Rect)a[1]).set(0,0,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT);
                return null;
            }
            case "finishDrawing":{
                Window w=windowOrNull(a[0]);if(w==null)return null;
                w.drawn=true;
                System.err.println("SDWINDOW_SESSION=drawn|title="+w.attributes.getTitle());
                if(SdWindowHost.activityTimingEnabled()){
                    traceTraversal("drawn",w);
                }
                if(w.visibility==View.VISIBLE&&w.attributes.token!=null&&!exitingActivities.contains(w.attributes.token)){
                    SdActivityHost.onWindowDrawn(w.attributes.token);
                }
                if(w.visibility==View.VISIBLE){
                    syncStatusBar(true);
                    armStatusBarDrawListener(w);
                }
                return null;
            }
            case "setTransparentRegion":{Window w=windowOrNull(a[0]);if(w!=null&&a[1] instanceof Region)w.transparent.set((Region)a[1]);return null;}
            case "setInsets":{Window w=windowOrNull(a[0]);if(w!=null){w.touchableInsets=(Integer)a[1];w.contentInsets.set((Rect)a[2]);w.visibleInsets.set((Rect)a[3]);w.touchable.set((Region)a[4]);}return null;}
            case "getWindowId":{Window w=windows.get((IBinder)a[0]);if(w==null)throw new IllegalArgumentException("Unknown window token");return w.id;}
            case "outOfMemory":return false;
            case "performHapticFeedback":{
                window(a[0]);
                int effectId=(Integer)a[1];
                boolean always=(Boolean)a[2];
                boolean supported=false;
                try{
                    Method hm=cachedHapticMethod;
                    if(!hapticMethodResolved){
                        hapticMethodResolved=true;
                        hm=Class.forName("SdVibratorService").getMethod("performHapticFeedback",int.class);
                        cachedHapticMethod=hm;
                    }
                    if(hm!=null){
                        Object ok=hm.invoke(null,Integer.valueOf(effectId));
                        supported=Boolean.TRUE.equals(ok);
                    }
                }catch(Throwable ignored){}
                System.err.println("SDWINDOW_SESSION=haptic_feedback|effect="+effectId+"|always="+always+"|supported="+supported);
                return supported;
            }
            case "performDeferredDestroy":{Window w=windowOrNull(a[0]);if(w!=null&&w.visibility!=View.VISIBLE){SdSurfaceStore.layout(w.surface,w.frame,false);SdSurfaceViews.syncChildren(w.surface);}return null;}
            case "onRectangleOnScreenRequested":return null; /* Entire Android display is inside this one host window. */
            case "prepareToReplaceWindows":return null;
            case "performDrag":return null;
            case "updatePointerIcon":return null;
            case "cancelDragAndDrop":return null;
            case "reportDropResult":return null;
            case "dragRecipientEntered":return null;
            case "dragRecipientExited":return null;
            case "startMovingTask":return false;
            default:throw SdRuntimeDiagnostics.unsupported("Local WindowSession",m);
        }
    }
    public static void onDisplayRotationChanged(){
        synchronized(instance){
            instance.backGesture.onCancel();
            SdWindowHost.updateBackIndicator(0,0,0f,false);
            if(instance.gesture!=null&&instance.gesture.sender!=null&&!instance.touches.isEmpty()){
                instance.sendCancelToGesture(SystemClock.uptimeMillis());
            }else{
                instance.gesture=null;
            }
            instance.touches.clear();
            if(instance.windows.isEmpty()){instance.syncStatusBar();return;}
            Configuration configuration=SdActivityHost.displayConfiguration();
            android.util.MergedConfiguration merged=new android.util.MergedConfiguration(configuration,new Configuration());
            android.view.DisplayCutout.ParcelableWrapper cutout=
                    new android.view.DisplayCutout.ParcelableWrapper(android.view.DisplayCutout.NO_CUTOUT);
            instance.displayBounds.set(0,0,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT);
            for(Window window:instance.windows.values()){
                if(window.attributes.token!=null&&instance.exitingActivities.contains(window.attributes.token))continue;
                if(window.visibility!=View.VISIBLE)continue;
                int fallbackW=window.baseFrame.isEmpty()?window.lastWidth:window.baseFrame.width();
                int fallbackH=window.baseFrame.isEmpty()?window.lastHeight:window.baseFrame.height();
                int width=window.attributes.width==WindowManager.LayoutParams.MATCH_PARENT
                        ?SdDisplayShim.WIDTH
                        :Math.max(1,Math.min(SdDisplayShim.WIDTH,window.attributes.width>0?window.attributes.width:fallbackW>0?fallbackW:SdDisplayShim.WIDTH));
                int height=window.attributes.height==WindowManager.LayoutParams.MATCH_PARENT
                        ?SdDisplayShim.HEIGHT
                        :Math.max(1,Math.min(SdDisplayShim.HEIGHT,window.attributes.height>0?window.attributes.height:fallbackH>0?fallbackH:SdDisplayShim.HEIGHT));
                Gravity.apply(window.attributes.gravity,width,height,instance.displayBounds,
                        window.attributes.x,window.attributes.y,window.baseFrame);
                window.frame.set(window.baseFrame);
                int topInset=computeTopStatusInset(window);
                Rect content=new Rect();
                Rect visible=new Rect();
                Rect stable=new Rect();
                computeImeLayout(window.attributes,window.baseFrame,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT,topInset,
                        instance.keyboardHeight,window.frame,window.displayFrame,content,visible);
                window.lastWidth=window.frame.width();
                window.lastHeight=window.frame.height();
                if(topInset>0){
                    content.top=topInset;
                    visible.top=topInset;
                    stable.top=topInset;
                }
                instance.tempBufferFrame.set(window.frame);
                instance.tempBufferFrame.left-=window.attributes.surfaceInsets.left;
                instance.tempBufferFrame.top-=window.attributes.surfaceInsets.top;
                instance.tempBufferFrame.right+=window.attributes.surfaceInsets.right;
                instance.tempBufferFrame.bottom+=window.attributes.surfaceInsets.bottom;
                SdSurfaceStore.layout(window.surface,instance.tempBufferFrame,window.visibility==View.VISIBLE);
                SdSurfaceViews.syncChildren(window.surface);
                try{
                    window.client.resized(new Rect(window.frame),new Rect(),content,visible,stable,
                            new Rect(),false,merged,new Rect(window.frame),true,false,
                            SdDisplayShim.DISPLAY_ID,cutout);
                }catch(android.os.RemoteException ignored){}
            }
            SdViewRepair.markDirty();
            instance.syncStatusBar();
            instance.syncKeepScreenOnLocked();
        }
    }
    public static void imeHeight(int height) throws android.os.RemoteException {
        synchronized (instance) {
            if (instance.keyboardHeight == height) return;
            instance.keyboardHeight = height;
            Configuration configuration = SdActivityHost.displayConfiguration();
            android.util.MergedConfiguration merged = new android.util.MergedConfiguration(configuration, new Configuration());
            android.view.DisplayCutout.ParcelableWrapper cutout =
                    new android.view.DisplayCutout.ParcelableWrapper(android.view.DisplayCutout.NO_CUTOUT);
            for (Window window : instance.windows.values()) {
                if (window.visibility != View.VISIBLE) continue;
                IBinder actToken = instance.owningActivityToken(window);
                if (actToken != null && instance.exitingActivities.contains(actToken)) continue;
                Rect base = window.baseFrame.isEmpty() ? window.frame : window.baseFrame;
                int topInset = computeTopStatusInset(window);
                Rect nextFrame = new Rect();
                Rect nextDisplay = new Rect();
                Rect content = new Rect();
                Rect visible = new Rect();
                Rect stable = new Rect();
                computeImeLayout(window.attributes, base, SdDisplayShim.WIDTH, SdDisplayShim.HEIGHT,
                        topInset, height, nextFrame, nextDisplay, content, visible);
                window.displayFrame.set(nextDisplay);
                if (topInset > 0) {
                    content.top = topInset;
                    visible.top = topInset;
                    stable.top = topInset;
                }
                if (!nextFrame.equals(window.frame)) {
                    window.frame.set(nextFrame);
                    instance.tempBufferFrame.set(window.frame);
                    instance.tempBufferFrame.left -= window.attributes.surfaceInsets.left;
                    instance.tempBufferFrame.top -= window.attributes.surfaceInsets.top;
                    instance.tempBufferFrame.right += window.attributes.surfaceInsets.right;
                    instance.tempBufferFrame.bottom += window.attributes.surfaceInsets.bottom;
                    SdSurfaceStore.layout(window.surface, instance.tempBufferFrame, window.visibility == View.VISIBLE);
                    SdSurfaceViews.syncChildren(window.surface);
                }
                window.client.resized(new Rect(window.frame), new Rect(), content, visible, stable,
                    new Rect(), false, merged, new Rect(window.frame), false, false,
                    SdDisplayShim.DISPLAY_ID, cutout);
            }
        }
        notifyWebViewStackChanged();
    }
    public static void visibility(int value){
        boolean visible=!isBackgroundVisibility(value);
        boolean surfaceChanged,effectiveChanged,effectiveVisible;
        IWindow[] snapClients=null;
        IBinder[] snapTokens=null;
        boolean[] snapExiting=null;
        boolean[] snapVisible=null;
        synchronized(instance){
            instance.everVisible=true;
            boolean wasEffective=instance.isEffectiveVisibleLocked();
            surfaceChanged=(instance.hostSurfaceVisible!=visible);
            instance.hostSurfaceVisible=visible;
            effectiveVisible=instance.isEffectiveVisibleLocked();
            effectiveChanged=(wasEffective!=effectiveVisible);
            if(surfaceChanged||effectiveChanged){
                instance.syncStatusBar();
                instance.syncKeepScreenOnLocked();
            }
            if(effectiveChanged&&!instance.windows.isEmpty()){
                int n=instance.windows.size();
                snapClients=new IWindow[n];
                snapTokens=new IBinder[n];
                snapExiting=new boolean[n];
                snapVisible=new boolean[n];
                int i=0;
                for(Window w:instance.windows.values()){
                    snapClients[i]=w.client;
                    IBinder tok=globalWindowBand(w)>0?null:instance.owningActivityToken(w);
                    snapTokens[i]=tok;
                    snapExiting[i]=tok!=null&&instance.exitingActivities.contains(tok);
                    snapVisible[i]=w.visibility==View.VISIBLE;
                    i++;
                }
            }
        }
        ArrayList<IWindow> clients=null;
        if(snapClients!=null){
            clients=new ArrayList<IWindow>(snapClients.length);
            for(int i=0;i<snapClients.length;i++){
                if(effectiveVisible){
                    IBinder tok=snapTokens[i];
                    if(tok==null||(!snapExiting[i]&&SdActivityHost.isActivityUnoccluded(tok))){
                        clients.add(snapClients[i]);
                    }
                }else if(snapVisible[i]){
                    clients.add(snapClients[i]);
                }
            }
        }
        boolean promptOverlay=!visible&&SdPermissionController.isPromptActive();
        if(effectiveChanged&&effectiveVisible&&clients!=null){
            for(IWindow client:clients){
                try{client.dispatchAppVisibility(true);}catch(Throwable ignored){}
            }
        }
        if(effectiveChanged||effectiveVisible){
            SdActivityHost.hostVisibility(effectiveVisible,true);
        }else if(!visible&&!promptOverlay&&!SdCoverSnapshot.wasLastCaptureSecure()){
            SdWindowHost.completeCoverLifecycle(SdWindowHost.restoreRetainedCover());
        }
        if(effectiveChanged&&!effectiveVisible&&!promptOverlay&&clients!=null){
            for(IWindow client:clients){
                try{client.dispatchAppVisibility(false);}catch(Throwable ignored){}
            }
        }
        System.err.println("SDWINDOW=visibility|state="+value);
    }
    public static void hostScreenState(boolean interactive,boolean locked){
        boolean effectiveChanged,effectiveVisible,focusedNow;
        IWindow[] snapClients=null;
        IBinder[] snapTokens=null;
        boolean[] snapExiting=null;
        boolean[] snapVisible=null;
        synchronized(instance){
            boolean wasEffective=instance.isEffectiveVisibleLocked();
            boolean stateChanged=(instance.hostInteractive!=interactive||instance.hostLocked!=locked);
            instance.hostInteractive=interactive;
            instance.hostLocked=locked;
            effectiveVisible=instance.isEffectiveVisibleLocked();
            effectiveChanged=(wasEffective!=effectiveVisible);
            focusedNow=instance.focused&&instance.isScreenAwakeLocked();
            if(!stateChanged&&!effectiveChanged)return;
            if(effectiveChanged){
                instance.syncStatusBar();
                instance.syncKeepScreenOnLocked();
            }
            if(effectiveChanged&&!instance.windows.isEmpty()){
                int n=instance.windows.size();
                snapClients=new IWindow[n];
                snapTokens=new IBinder[n];
                snapExiting=new boolean[n];
                snapVisible=new boolean[n];
                int i=0;
                for(Window w:instance.windows.values()){
                    snapClients[i]=w.client;
                    IBinder tok=globalWindowBand(w)>0?null:instance.owningActivityToken(w);
                    snapTokens[i]=tok;
                    snapExiting[i]=tok!=null&&instance.exitingActivities.contains(tok);
                    snapVisible[i]=w.visibility==View.VISIBLE;
                    i++;
                }
            }
        }
        if(!effectiveChanged)return;
        ArrayList<IWindow> clients=null;
        if(snapClients!=null){
            clients=new ArrayList<IWindow>(snapClients.length);
            for(int i=0;i<snapClients.length;i++){
                if(effectiveVisible){
                    IBinder tok=snapTokens[i];
                    if(tok==null||(!snapExiting[i]&&SdActivityHost.isActivityUnoccluded(tok))){
                        clients.add(snapClients[i]);
                    }
                }else if(snapVisible[i]){
                    clients.add(snapClients[i]);
                }
            }
        }
        if(effectiveVisible&&clients!=null){
            for(IWindow client:clients){
                try{client.dispatchAppVisibility(true);}catch(Throwable ignored){}
            }
        }
        SdActivityHost.hostVisibility(effectiveVisible,false);
        if(!effectiveVisible&&clients!=null){
            for(IWindow client:clients){
                try{client.dispatchAppVisibility(false);}catch(Throwable ignored){}
            }
        }
        SdInputMethods.hostFocus(focusedNow);
        synchronized(instance){
            try{instance.updateFocus();}catch(android.os.RemoteException ignored){}
        }
        System.err.println("SDWINDOW=screen_state|interactive="+interactive+"|locked="+locked+"|effective="+effectiveVisible);
    }
    public static void focus(boolean active){
        boolean notifyVisibility=false;
        boolean imeFocus=false;
        synchronized(instance){
            if(instance.focused==active)return;
            if(!active)instance.deliver(MotionEvent.ACTION_CANCEL,0,0,0,System.nanoTime());
            instance.focused=active;
            if(active)instance.everFocused=true;
            // When qt_extended_surface provides authoritative visibility, transient
            // seat focus loss (notification shade / overlay) must not stop a visible Activity.
            if(active&&(!instance.everVisible||instance.hostSurfaceVisible)){
                if(!instance.everVisible&&!instance.hostSurfaceVisible){
                    instance.hostSurfaceVisible=true;
                    instance.syncStatusBar();
                    instance.syncKeepScreenOnLocked();
                }
                notifyVisibility=instance.isScreenAwakeLocked();
            }
            else if(!active&&instance.everFocused&&!instance.everVisible&&!SdActivityHost.hasPendingOrActiveEmbeddedRemote()&&!SdWindowHost.isEmbeddedActive()){
                notifyVisibility=true;
                if(instance.hostSurfaceVisible){
                    instance.hostSurfaceVisible=false;
                    instance.syncStatusBar();
                    instance.syncKeepScreenOnLocked();
                }
            }
            imeFocus=active&&instance.isScreenAwakeLocked();
        }
        SdInputMethods.hostFocus(imeFocus);
        if(notifyVisibility)SdActivityHost.hostVisibility(active,true);
        synchronized(instance){
            try{instance.updateFocus();}
            catch(android.os.RemoteException failure){throw new IllegalStateException(failure);}
        }
    }
    public static void input(int action,int id,float x,float y,long timestamp){synchronized(instance){instance.deliver(action,id,x,y,timestamp);}}
    private void notifyOutsideWindows(Window selected,float x,float y,long time){
        ArrayList<Window> ordered=orderedWindows();
        for(int index=ordered.size()-1;index>=0;index--){
            Window candidate=ordered.get(index);
            if(candidate==selected)break;
            int flags=candidate.attributes.flags;
            if(candidate.visibility!=View.VISIBLE||candidate.sender==null||(flags&WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE)!=0)continue;
            if((flags&WindowManager.LayoutParams.FLAG_WATCH_OUTSIDE_TOUCH)==0)continue;
            MotionEvent outside=MotionEvent.obtain(time,time,MotionEvent.ACTION_OUTSIDE,x,y,0);
            outside.offsetLocation(-candidate.frame.left,-candidate.frame.top);
            outside.setSource(InputDevice.SOURCE_TOUCHSCREEN);
            try{candidate.sender.sendInputEvent(++sequence,outside);}finally{outside.recycle();}
        }
    }
    private MotionEvent.PointerProperties[] obtainPointerProperties(int count){
        MotionEvent.PointerProperties[] array=pointerPropertiesPool[count];
        if(array==null){array=new MotionEvent.PointerProperties[count];for(int i=0;i<count;i++)array[i]=new MotionEvent.PointerProperties();pointerPropertiesPool[count]=array;}
        return array;
    }
    private MotionEvent.PointerCoords[] obtainPointerCoords(int count){
        MotionEvent.PointerCoords[] array=pointerCoordsPool[count];
        if(array==null){array=new MotionEvent.PointerCoords[count];for(int i=0;i<count;i++)array[i]=new MotionEvent.PointerCoords();pointerCoordsPool[count]=array;}
        return array;
    }
    private void performBackGestureHaptic(){
        try{
            Method hm=cachedHapticMethod;
            if(!hapticMethodResolved){
                hapticMethodResolved=true;
                hm=Class.forName("SdVibratorService").getMethod("performHapticFeedback",int.class);
                cachedHapticMethod=hm;
            }
            if(hm!=null)hm.invoke(null,Integer.valueOf(1));
        }catch(Throwable ignored){}
    }
    private Window topDismissiblePopupAbove(Window focusTarget){
        ArrayList<Window> ordered=orderedWindows();
        for(int i=ordered.size()-1;i>=0;i--){
            Window w=ordered.get(i);
            if(w==focusTarget)break;
            if(w.visibility!=View.VISIBLE||w.sender==null)continue;
            int t=w.attributes.type;
            if(t>=WindowManager.LayoutParams.FIRST_SUB_WINDOW&&t<=WindowManager.LayoutParams.LAST_SUB_WINDOW
                    &&t!=WindowManager.LayoutParams.TYPE_APPLICATION_MEDIA
                    &&t!=WindowManager.LayoutParams.TYPE_APPLICATION_MEDIA_OVERLAY
                    &&(w.attributes.flags&WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE)==0){
                return w;
            }
        }
        return null;
    }
    private boolean dispatchBackKey(int side,float dx,float dy){
        String sideName=side==BackGesture.SIDE_LEFT?"left":"right";
        if(SdInputMethods.dismissIfVisible()){
            System.err.println("SDINPUT=back_gesture|side="+sideName+"|dx="+Math.round(dx)+"|dy="+Math.round(dy)+"|action=dismiss_ime");
            return true;
        }
        Window focusTarget=top();
        Window popup=topDismissiblePopupAbove(focusTarget);
        if(popup!=null&&popup.sender!=null){
            long now=SystemClock.uptimeMillis();
            if((popup.attributes.flags&WindowManager.LayoutParams.FLAG_WATCH_OUTSIDE_TOUCH)!=0){
                MotionEvent outside=MotionEvent.obtain(now,now,MotionEvent.ACTION_OUTSIDE,-1f,-1f,0);
                outside.setSource(InputDevice.SOURCE_TOUCHSCREEN);
                try{popup.sender.sendInputEvent(++sequence,outside);}finally{outside.recycle();}
                System.err.println("SDINPUT=back_gesture|side="+sideName+"|action=dismiss_popup_outside|title="+popup.attributes.getTitle());
                return true;
            }
            focusTarget=popup;
        }
        Window target=focusTarget;
        if(target==null||target.sender==null){
            System.err.println("SDINPUT=back_gesture|side="+sideName+"|dropped=no_focus_window");
            return false;
        }
        long now=SystemClock.uptimeMillis();
        int flags=KeyEvent.FLAG_FROM_SYSTEM|KeyEvent.FLAG_VIRTUAL_HARD_KEY;
        KeyEvent down=new KeyEvent(now,now,KeyEvent.ACTION_DOWN,KeyEvent.KEYCODE_BACK,
                0,0,KeyCharacterMap.VIRTUAL_KEYBOARD,0,flags,InputDevice.SOURCE_KEYBOARD);
        KeyEvent up=new KeyEvent(now,now,KeyEvent.ACTION_UP,KeyEvent.KEYCODE_BACK,
                0,0,KeyCharacterMap.VIRTUAL_KEYBOARD,0,flags,InputDevice.SOURCE_KEYBOARD);
        boolean downOk=target.sender.sendInputEvent(++sequence,down);
        boolean upOk=target.sender.sendInputEvent(++sequence,up);
        System.err.println("SDINPUT=back_gesture|side="+sideName+"|dx="+Math.round(dx)+"|dy="+Math.round(dy)
                +"|down="+downOk+"|up="+upOk+"|title="+target.attributes.getTitle());
        return downOk&&upOk;
    }
    private void flushDeferredEdgeDown(long time){
        if(!deferredEdgeDown)return;
        deferredEdgeDown=false;
        if(gesture==null||gesture.sender==null||touches.isEmpty())return;
        notifyOutsideWindows(gesture,deferredDownX,deferredDownY,downTime);
        MotionEvent.PointerProperties[] properties=obtainPointerProperties(1);
        MotionEvent.PointerCoords[] coordinates=obtainPointerCoords(1);
        properties[0].clear();properties[0].id=0;properties[0].toolType=MotionEvent.TOOL_TYPE_FINGER;
        coordinates[0].clear();coordinates[0].x=deferredDownX;coordinates[0].y=deferredDownY;coordinates[0].pressure=1;coordinates[0].size=1;
        MotionEvent down=MotionEvent.obtain(downTime,downTime,MotionEvent.ACTION_DOWN,1,properties,coordinates,0,0,1,1,0,0,InputDevice.SOURCE_TOUCHSCREEN,0);
        down.offsetLocation(-gesture.frame.left,-gesture.frame.top);
        try{gesture.sender.sendInputEvent(++sequence,down);}finally{down.recycle();}
    }
    private void sendCancelToGesture(long time){
        if(deferredEdgeDown){
            deferredEdgeDown=false;
            gesture=null;
            return;
        }
        if(gesture==null||gesture.sender==null||touches.isEmpty()){
            gesture=null;
            return;
        }
        int count=touches.size(),index=0;
        MotionEvent.PointerProperties[] properties=obtainPointerProperties(count);
        MotionEvent.PointerCoords[] coordinates=obtainPointerCoords(count);
        for(java.util.Map.Entry<Integer,Touch> item:touches.entrySet()){
            Touch point=item.getValue();
            MotionEvent.PointerProperties property=properties[index];property.clear();property.id=point.pointerId;property.toolType=MotionEvent.TOOL_TYPE_FINGER;
            MotionEvent.PointerCoords coordinate=coordinates[index];coordinate.clear();coordinate.x=point.x;coordinate.y=point.y;coordinate.pressure=0;coordinate.size=1;index++;
        }
        MotionEvent cancel=MotionEvent.obtain(downTime,time,MotionEvent.ACTION_CANCEL,count,properties,coordinates,0,0,1,1,0,0,InputDevice.SOURCE_TOUCHSCREEN,0);
        cancel.offsetLocation(-gesture.frame.left,-gesture.frame.top);
        try{
            gesture.sender.sendInputEvent(++sequence,cancel);
        }finally{
            cancel.recycle();
            gesture=null;
        }
    }
    private void deliver(int action,int id,float x,float y,long timestamp){
        long time=timestamp/1000000;
        if(gesture!=null&&(!windows.containsValue(gesture)||gesture.visibility!=View.VISIBLE||(gesture.attributes.flags&WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE)!=0)){
            deferredEdgeDown=false;
            touches.clear();gesture=null;backGesture.onCancel();SdWindowHost.updateBackIndicator(0,0,0f,false);
        }
        if(diagInput)System.err.println("SDINPUT=deliver|action="+action+"|id="+id+"|x="+x+"|y="+y+"|windows="+windows.size()+"|touches="+touches.size());
        /* 第一次按下时把目标窗口的坐标系和整棵 View 树打出来：坐标到底是"送错了地方"
           还是"送对了但没人接"，只能看真实 bounds 才能判定，不猜。 */
        if(diagInput&&action==MotionEvent.ACTION_DOWN&&!diagDumped){diagDumped=true;Window target=touchTarget(x,y);if(target!=null)System.err.println("SDINPUT=window|frame="+target.frame+"|layout="+target.attributes.width+"x"+target.attributes.height+"|vis="+target.visibility+"|title="+target.attributes.getTitle());try{SdViewDump.dump();}catch(Throwable ignored){}}
        if(action==MotionEvent.ACTION_CANCEL){
            deferredEdgeDown=false;
            backGesture.onCancel();
            SdWindowHost.updateBackIndicator(0,0,0f,false);
            if(gesture!=null&&gesture.sender!=null&&!touches.isEmpty()){
                sendCancelToGesture(time);
            }else{
                gesture=null;
            }
            touches.clear();
            return;
        }
        if(action==MotionEvent.ACTION_DOWN){
            boolean firstPointer=touches.isEmpty();
            if(touches.isEmpty()){gesture=touchTarget(x,y);
                if(gesture==null||gesture.sender==null){
                    deferredEdgeDown=false;
                    backGesture.onCancel();
                    SdWindowHost.updateBackIndicator(0,0,0f,false);
                    if(diagInput)System.err.println("SDINPUT=drop_no_window|gestureNull="+(gesture==null)+"|senderNull="+(gesture!=null&&gesture.sender==null)+"|windows="+windows.size());
                    return;
                }
                downTime=time;
            }
            if(touches.containsKey(id))return;
            if(!firstPointer&&deferredEdgeDown)flushDeferredEdgeDown(time);
            int pointerId=0;boolean used;
            do{used=false;for(Touch point:touches.values())if(point.pointerId==pointerId){used=true;pointerId++;break;}}while(used);
            if(pointerId>=32)return;
            touches.put(id,new Touch(pointerId,x,y));
            if(backGestureEnabled){
                int topExcl=SdDisplayShim.isLandscape()?0:statusBarHeightPx();
                backGesture.onDown(id,firstPointer,x,y,time,SdDisplayShim.WIDTH,topExcl,SdDisplayShim.DENSITY/160f);
            }
            if(firstPointer){
                boolean outsideModal=x<gesture.frame.left||x>=gesture.frame.right||y<gesture.frame.top||y>=gesture.frame.bottom;
                if(backGesture.isActive()){
                    deferredEdgeDown=true;
                    final long seq=++deferredEdgeDownSeq;
                    deferredDownX=x;
                    deferredDownY=y;
                    if(!outsideModal){
                        android.os.Handler h=mainQueue();
                        if(h!=null){
                            final float slopPx=12f*(SdDisplayShim.DENSITY/160f);
                            h.postDelayed(new Runnable(){public void run(){
                                synchronized(instance){
                                    if(deferredEdgeDown&&deferredEdgeDownSeq==seq
                                            &&backGesture.isActive()&&!backGesture.isArmed()
                                            &&backGesture.lastInwardDx()<slopPx){
                                        flushDeferredEdgeDown(SystemClock.uptimeMillis());
                                    }
                                }
                            }},EDGE_DOWN_DEFER_TIMEOUT_MS);
                        }
                    }
                    return;
                }
                notifyOutsideWindows(gesture,x,y,time);
            }
        }else if(action==MotionEvent.ACTION_MOVE){
            Touch point=touches.get(id);if(point==null)return;point.x=x;point.y=y;
            if(backGestureEnabled){
                int backAction=backGesture.onMove(id,x,y,time);
                if(backAction==BackGesture.ACTION_ARMED){
                    sendCancelToGesture(time);
                    performBackGestureHaptic();
                    SdWindowHost.updateBackIndicator(backGesture.side(),Math.round(y),1f,true);
                    return;
                }
                if(backAction==BackGesture.ACTION_CONSUME){
                    boolean commit=backGesture.lastInwardDx()>=Math.round(28f*(SdDisplayShim.DENSITY/160f));
                    SdWindowHost.updateBackIndicator(backGesture.side(),Math.round(y),backGesture.progress(),commit);
                    return;
                }
                if(backGesture.isActive()){
                    if(backGesture.progress()>=0.25f){
                        SdWindowHost.updateBackIndicator(backGesture.side(),Math.round(y),backGesture.progress(),false);
                    }else{
                        SdWindowHost.updateBackIndicator(0,0,0f,false);
                    }
                    if(deferredEdgeDown)return;
                }else{
                    SdWindowHost.updateBackIndicator(0,0,0f,false);
                    if(deferredEdgeDown)flushDeferredEdgeDown(time);
                }
            }
        }else if(action==MotionEvent.ACTION_UP){
            if(!touches.containsKey(id))return;
            if(backGestureEnabled){
                int backAction=backGesture.onUp(id);
                SdWindowHost.updateBackIndicator(0,0,0f,false);
                if(backAction==BackGesture.ACTION_FIRE||backAction==BackGesture.ACTION_CANCELED||backAction==BackGesture.ACTION_CONSUME){
                    deferredEdgeDown=false;
                    touches.remove(id);
                    if(touches.isEmpty())gesture=null;
                    if(backAction==BackGesture.ACTION_FIRE){
                        dispatchBackKey(backGesture.side(),backGesture.lastInwardDx(),backGesture.lastAbsDy());
                    }else if(backAction==BackGesture.ACTION_CANCELED){
                        String sideName=backGesture.side()==BackGesture.SIDE_LEFT?"left":"right";
                        System.err.println("SDINPUT=back_gesture_canceled|side="+sideName+"|dx="+Math.round(backGesture.lastInwardDx()));
                    }
                    return;
                }
            }
            if(deferredEdgeDown)flushDeferredEdgeDown(time);
        }
        if(gesture==null||gesture.sender==null||touches.isEmpty()){
            if(diagInput)System.err.println("SDINPUT=drop_mid|gestureNull="+(gesture==null)+"|touches="+touches.size());
            if(action==MotionEvent.ACTION_UP)touches.remove(id);
            return;
        }
        if(traceInput)System.err.println("SDINPUT=wayland|action="+action+"|id="+id+"|x="+x+"|y="+y);
        int count=touches.size(),index=0,changed=0;MotionEvent.PointerProperties[] properties=obtainPointerProperties(count);MotionEvent.PointerCoords[] coordinates=obtainPointerCoords(count);
        for(java.util.Map.Entry<Integer,Touch> item:touches.entrySet()){
            Touch point=item.getValue();if(item.getKey()==id)changed=index;
            MotionEvent.PointerProperties property=properties[index];property.clear();property.id=point.pointerId;property.toolType=MotionEvent.TOOL_TYPE_FINGER;
            MotionEvent.PointerCoords coordinate=coordinates[index];coordinate.clear();coordinate.x=point.x;coordinate.y=point.y;coordinate.pressure=action==MotionEvent.ACTION_CANCEL||(action==MotionEvent.ACTION_UP&&item.getKey()==id)?0:1;coordinate.size=1;index++;
        }
        int eventAction=action;if(count>1&&(action==MotionEvent.ACTION_DOWN||action==MotionEvent.ACTION_UP))eventAction=(action==MotionEvent.ACTION_DOWN?MotionEvent.ACTION_POINTER_DOWN:MotionEvent.ACTION_POINTER_UP)|(changed<<MotionEvent.ACTION_POINTER_INDEX_SHIFT);
        MotionEvent event=MotionEvent.obtain(downTime,time,eventAction,count,properties,coordinates,0,0,1,1,0,0,InputDevice.SOURCE_TOUCHSCREEN,0);
        event.offsetLocation(-gesture.frame.left,-gesture.frame.top);
        try{
            boolean accepted=gesture.sender.sendInputEvent(++sequence,event);
            if(diagInput||!accepted)System.err.println("SDINPUT=sent|sequence="+sequence+"|accepted="+accepted+"|action="+eventAction);
        }finally{
            event.recycle();
            if(action==MotionEvent.ACTION_UP)touches.remove(id);
            if(action==MotionEvent.ACTION_CANCEL)touches.clear();
            if(touches.isEmpty())gesture=null;
        }
    }
}
