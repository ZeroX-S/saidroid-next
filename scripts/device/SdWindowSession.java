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
    private final Binder binder=new Binder();
    private final IWindowSession service;
    private final LinkedHashMap<IBinder,Window> windows=new LinkedHashMap<IBinder,Window>();
    private volatile boolean touchMode=true;
    private boolean focused,everFocused;
    private boolean everVisible,hostSurfaceVisible=true;
    private Window gesture;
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
        final Rect baseFrame=new Rect(),frame=new Rect(),contentInsets=new Rect(),visibleInsets=new Rect();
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
        boolean qqIdleChecked;
        boolean traversalTraceArmed;
        boolean drawRequested;
        boolean hasFocus;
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
    /** True only when the activity has a visible full-screen opaque window that fully occludes activities below it. */
    public static boolean isOpaqueFullscreenWindow(IBinder activityToken){
        synchronized(instance){
            if(activityToken==null||instance.exitingActivities.contains(activityToken))return false;
            int minW=Math.max(1,SdDisplayShim.WIDTH-2);
            int minH=Math.max(1,SdDisplayShim.HEIGHT-2);
            for(Window w:instance.windows.values()){
                if(w.attributes.token!=activityToken||w.visibility!=View.VISIBLE||!w.drawn)continue;
                if(w.lastWidth<minW||w.lastHeight<minH)continue;
                int fmt=w.attributes.format;
                if(fmt==PixelFormat.TRANSLUCENT||fmt==PixelFormat.TRANSPARENT)continue;
                if((w.attributes.flags&WindowManager.LayoutParams.FLAG_DIM_BEHIND)!=0)continue;
                return true;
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
            try{instance.updateFocus();}
            catch(android.os.RemoteException failure){throw new IllegalStateException(failure);}
        }
    }
    public static void clearActivityExiting(IBinder activityToken){
        if(activityToken!=null)synchronized(instance){instance.exitingActivities.remove(activityToken);}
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
     * Cover-snapshot candidates: only visible, drawn, non-exiting windows (and only the
     * topmost drawn Activity's base window, avoiding unsynced RenderNodes on RenderThread
     * and redundant composition of stopped back-stack Activities).
     */
    static Object[] coverWindowClients(){
        synchronized(instance){
            IBinder topActivity=SdActivityHost.topDrawnOrActiveToken();
            ArrayList<Object> active=new ArrayList<Object>(instance.windows.size());
            for(Window w:instance.windows.values()){
                if(w.visibility!=View.VISIBLE||!w.drawn)continue;
                if(w.attributes.token!=null&&instance.exitingActivities.contains(w.attributes.token))continue;
                boolean isAppBase=w.attributes.type==WindowManager.LayoutParams.TYPE_BASE_APPLICATION
                        ||w.attributes.type==WindowManager.LayoutParams.TYPE_APPLICATION;
                if(isAppBase&&topActivity!=null&&w.attributes.token!=null&&w.attributes.token!=topActivity){
                    continue;
                }
                active.add(w.client);
            }
            return active.toArray();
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
        for(Object argument:args)if(argument instanceof Rect)((Rect)argument).setEmpty();
        // ViewRoot measures WRAP_CONTENT against this initial display frame.
        // An empty frame constrains the first dialog measurement to one pixel.
        for(Object argument:args)if(argument instanceof Rect){((Rect)argument).set(0,0,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT);break;}
        for(Object argument:args){
            if(argument instanceof android.view.DisplayCutout.ParcelableWrapper)((android.view.DisplayCutout.ParcelableWrapper)argument).set(android.view.DisplayCutout.NO_CUTOUT);
        }
        if(input){
            InputChannel[] pair=InputChannel.openInputChannelPair("SailDroid:"+w.attributes.getTitle());
            /* 哪一端给 InputEventSender、哪一端 transfer 给应用，决定了事件到底流向谁。
               正常应是 pair[0] 留作 publisher、pair[1] 交给 ViewRootImpl；SAILDROID_INPUT_SWAP
               只是把两端调换的对照实验开关（默认关）。 */
            boolean swap=System.getenv("SAILDROID_INPUT_SWAP")!=null;
            InputChannel mine=swap?pair[1]:pair[0];InputChannel theirs=swap?pair[0]:pair[1];
            w.channel=mine;w.sender=new InputEventSender(w.channel,Looper.myLooper()){
                @Override public void onInputEventFinished(int seq,boolean handled){if(traceInput||diagInput)System.err.println("SDINPUT=finished|sequence="+seq+"|handled="+handled);}
            };
            InputChannel destination=null;for(Object arg:args)if(arg instanceof InputChannel)destination=(InputChannel)arg;
            if(destination==null)throw new IllegalArgumentException("InputChannel output required");theirs.transferTo(destination);
        }
        w.id=createId(w);windows.put(client.asBinder(),w);cachedOrderedWindows=null;cachedClientArray=null;updateLayers();
        updateFocus();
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
    private static int layerType(Window w){
        switch(w.attributes.type){
            case WindowManager.LayoutParams.TYPE_APPLICATION_MEDIA:return 0;
            case WindowManager.LayoutParams.TYPE_APPLICATION_MEDIA_OVERLAY:return 1;
            case WindowManager.LayoutParams.TYPE_BASE_APPLICATION:return 2;
            case WindowManager.LayoutParams.TYPE_APPLICATION:return 3;
            default:return 4;
        }
    }
    private static final java.util.Comparator<Window> WINDOW_ORDER_COMPARATOR=new java.util.Comparator<Window>(){
        public int compare(Window a,Window b){int type=Integer.compare(layerType(a),layerType(b));return type!=0?type:Integer.compare(a.order,b.order);}
    };
    private ArrayList<Window> orderedWindows(){
        if(cachedOrderedWindows!=null)return cachedOrderedWindows;
        ArrayList<Window> ordered=new ArrayList<Window>(windows.values());
        java.util.Collections.sort(ordered,WINDOW_ORDER_COMPARATOR);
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
            boolean active=focused&&w==selected;if(w.hasFocus==active)continue;w.hasFocus=active;w.client.windowFocusChanged(active,touchMode);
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
    private static int statusBarHeightPx(){
        int h=cachedStatusBarHeight;
        if(h>=0)return h;
        int computed=0;
        try{
            android.content.res.Resources sys=android.content.res.Resources.getSystem();
            if(sys!=null){
                int id=sys.getIdentifier("status_bar_height","dimen","android");
                if(id!=0)computed=sys.getDimensionPixelSize(id);
            }
        }catch(Throwable ignored){}
        if(computed<=0)computed=Math.round(24f*SdDisplayShim.DENSITY/160f);
        cachedStatusBarHeight=computed;
        return computed;
    }
    private static int computeTopStatusInset(Window w){
        if(SdDisplayShim.isLandscape())return 0;
        int type=w.attributes.type;
        if(type!=WindowManager.LayoutParams.TYPE_BASE_APPLICATION
                &&type!=WindowManager.LayoutParams.TYPE_APPLICATION){
            return 0;
        }
        int flags=w.attributes.flags;
        if((flags&(WindowManager.LayoutParams.FLAG_FULLSCREEN
                |WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS))!=0){
            return 0;
        }
        int vis=w.attributes.systemUiVisibility|w.attributes.subtreeSystemUiVisibility;
        if((vis&View.SYSTEM_UI_FLAG_FULLSCREEN)!=0){
            return 0;
        }
        int bar=statusBarHeightPx();
        if(bar<=0)return 0;
        Rect ref=(w.baseFrame!=null&&!w.baseFrame.isEmpty())?w.baseFrame:w.frame;
        if(ref.bottom>0&&ref.top>=bar)return 0;
        return Math.max(0,bar-Math.max(0,ref.top));
    }
    /** Compute Maliit IME anti-occlusion frame shift & insets for Activity, Dialog, and BottomSheet windows. */
    static void computeImeLayout(WindowManager.LayoutParams attrs,Rect baseFrame,int displayHeight,
                                 int topInset,int keyboardHeight,Rect outFrame,
                                 Rect outContentInsets,Rect outVisibleInsets){
        outFrame.set(baseFrame);
        outContentInsets.bottom=0;
        outVisibleInsets.bottom=0;
        if(keyboardHeight<=0||outFrame.isEmpty())return;
        int flags=attrs!=null?attrs.flags:0;
        if((flags&WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE)!=0)return;
        int imeTop=Math.max(0,displayHeight-keyboardHeight);
        int softInput=attrs!=null?(attrs.softInputMode&WindowManager.LayoutParams.SOFT_INPUT_MASK_ADJUST)
                :WindowManager.LayoutParams.SOFT_INPUT_ADJUST_UNSPECIFIED;
        if(softInput==WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING)return;
        boolean isFloating=outFrame.height()<(displayHeight-topInset-16)
                ||(attrs!=null&&attrs.type>=WindowManager.LayoutParams.FIRST_SUB_WINDOW)
                ||(attrs!=null&&(flags&WindowManager.LayoutParams.FLAG_DIM_BEHIND)!=0
                        &&outFrame.height()<displayHeight);
        if(isFloating&&(flags&WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM)==0){
            int overlap=Math.max(0,outFrame.bottom-imeTop);
            if(overlap>0){
                int maxShift=Math.max(0,outFrame.top-Math.max(0,topInset));
                int shift=Math.min(overlap,maxShift);
                if(shift>0)outFrame.offset(0,-shift);
            }
        }
        int remainingOverlap=Math.max(0,outFrame.bottom-imeTop);
        boolean shouldResize=softInput==WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE
                ||(softInput==WindowManager.LayoutParams.SOFT_INPUT_ADJUST_UNSPECIFIED
                        &&outFrame.height()>=(displayHeight*3)/4);
        if(shouldResize)outContentInsets.bottom=remainingOverlap;
        outVisibleInsets.bottom=remainingOverlap;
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
        boolean resized=w.lastWidth!=0&&(w.lastWidth!=width||w.lastHeight!=height);
        w.lastWidth=width;w.lastHeight=height;
        displayBounds.set(0,0,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT);
        Gravity.apply(w.attributes.gravity,width,height,displayBounds,w.attributes.x,w.attributes.y,w.baseFrame);
        w.frame.set(w.baseFrame);
        for(int i=9;i<=14;i++)((Rect)a[i]).setEmpty();
        int topInset=computeTopStatusInset(w);
        computeImeLayout(w.attributes,w.baseFrame,SdDisplayShim.HEIGHT,topInset,keyboardHeight,
                w.frame,(Rect)a[10],(Rect)a[11]);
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
        boolean surfaceChanged=SdSurfaceStore.attach((Surface)a[17],w.surface);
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
                SdSurfaceStore.remove(w.surface);SdSurfaceViews.syncChildren(w.surface);updateLayers();updateFocus();return null;
            }
            case "getInTouchMode":return touchMode;
            case "setInTouchMode":{setInTouchMode((Boolean)a[0]);return null;}
            case "getDisplayFrame":{((Rect)a[1]).set(0,0,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT);return null;}
            case "finishDrawing":{
                Window w=windowOrNull(a[0]);if(w==null)return null;
                w.drawn=true;
                if (!w.qqIdleChecked && "com.tencent.mobileqq".equals(SdApkPackage.NAME)
                        && "com.tencent.mobileqq/com.tencent.mobileqq.activity.SplashActivity".contentEquals(w.attributes.getTitle())) {
                    w.qqIdleChecked = true;
                    SdQqListPrefetch.afterDrawing(SdViewDump.windowView(w.client));
                }
                System.err.println("SDWINDOW_SESSION=drawn|title="+w.attributes.getTitle());
                if(SdWindowHost.activityTimingEnabled()){
                    traceTraversal("drawn",w);
                }
                if(w.visibility==View.VISIBLE&&w.attributes.token!=null&&!exitingActivities.contains(w.attributes.token)){
                    SdActivityHost.onWindowDrawn(w.attributes.token);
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
                    Object ok=Class.forName("SdVibratorService").getMethod("performHapticFeedback",int.class).invoke(null,Integer.valueOf(effectId));
                    supported=Boolean.TRUE.equals(ok);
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
            if(instance.windows.isEmpty())return;
            Configuration configuration=SdActivityHost.displayConfiguration();
            android.util.MergedConfiguration merged=new android.util.MergedConfiguration(configuration,new Configuration());
            android.view.DisplayCutout.ParcelableWrapper cutout=
                    new android.view.DisplayCutout.ParcelableWrapper(android.view.DisplayCutout.NO_CUTOUT);
            instance.displayBounds.set(0,0,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT);
            for(Window window:instance.windows.values()){
                if(window.attributes.token!=null&&instance.exitingActivities.contains(window.attributes.token))continue;
                if(window.visibility!=View.VISIBLE)continue;
                int width=window.attributes.width==WindowManager.LayoutParams.MATCH_PARENT
                        ?SdDisplayShim.WIDTH
                        :Math.max(1,Math.min(SdDisplayShim.WIDTH,window.attributes.width>0?window.attributes.width:window.lastWidth>0?window.lastWidth:SdDisplayShim.WIDTH));
                int height=window.attributes.height==WindowManager.LayoutParams.MATCH_PARENT
                        ?SdDisplayShim.HEIGHT
                        :Math.max(1,Math.min(SdDisplayShim.HEIGHT,window.attributes.height>0?window.attributes.height:window.lastHeight>0?window.lastHeight:SdDisplayShim.HEIGHT));
                window.lastWidth=width;
                window.lastHeight=height;
                Gravity.apply(window.attributes.gravity,width,height,instance.displayBounds,
                        window.attributes.x,window.attributes.y,window.baseFrame);
                window.frame.set(window.baseFrame);
                int topInset=computeTopStatusInset(window);
                Rect content=new Rect();
                Rect visible=new Rect();
                Rect stable=new Rect();
                computeImeLayout(window.attributes,window.baseFrame,SdDisplayShim.HEIGHT,topInset,
                        instance.keyboardHeight,window.frame,content,visible);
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
                Rect base = window.baseFrame.isEmpty() ? window.frame : window.baseFrame;
                int topInset = computeTopStatusInset(window);
                Rect nextFrame = new Rect();
                Rect content = new Rect();
                Rect visible = new Rect();
                Rect stable = new Rect();
                computeImeLayout(window.attributes, base, SdDisplayShim.HEIGHT, topInset, height,
                        nextFrame, content, visible);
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
    }
    public static void visibility(int value){
        boolean visible=value!=0&&value!=3;
        synchronized(instance){
            instance.everVisible=true;
            instance.hostSurfaceVisible=visible;
        }
        SdActivityHost.hostVisibility(visible);
        System.err.println("SDWINDOW=visibility|state="+value);
    }
    public static void focus(boolean active){
        boolean notifyVisibility=false;
        synchronized(instance){
            if(instance.focused==active)return;
            if(!active)instance.deliver(MotionEvent.ACTION_CANCEL,0,0,0,System.nanoTime());
            instance.focused=active;
            if(active)instance.everFocused=true;
            // When qt_extended_surface provides authoritative visibility, transient
            // seat focus loss (notification shade / overlay) must not stop a visible Activity.
            if(active&&(!instance.everVisible||instance.hostSurfaceVisible))notifyVisibility=true;
            else if(!active&&instance.everFocused&&!instance.everVisible)notifyVisibility=true;
        }
        SdInputMethods.hostFocus(active);
        if(notifyVisibility)SdActivityHost.hostVisibility(active);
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
            Class.forName("SdVibratorService").getMethod("performHapticFeedback",int.class).invoke(null,Integer.valueOf(1));
        }catch(Throwable ignored){}
    }
    private boolean dispatchBackKey(int side,float dx,float dy){
        String sideName=side==BackGesture.SIDE_LEFT?"left":"right";
        if(SdInputMethods.dismissIfVisible()){
            System.err.println("SDINPUT=back_gesture|side="+sideName+"|dx="+Math.round(dx)+"|dy="+Math.round(dy)+"|action=dismiss_ime");
            return true;
        }
        Window target=top();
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
    private void sendCancelToGesture(long time){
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
            touches.clear();gesture=null;backGesture.onCancel();SdWindowHost.updateBackIndicator(0,0,0f,false);
        }
        if(diagInput)System.err.println("SDINPUT=deliver|action="+action+"|id="+id+"|x="+x+"|y="+y+"|windows="+windows.size()+"|touches="+touches.size());
        /* 第一次按下时把目标窗口的坐标系和整棵 View 树打出来：坐标到底是"送错了地方"
           还是"送对了但没人接"，只能看真实 bounds 才能判定，不猜。 */
        if(diagInput&&action==MotionEvent.ACTION_DOWN&&!diagDumped){diagDumped=true;Window target=touchTarget(x,y);if(target!=null)System.err.println("SDINPUT=window|frame="+target.frame+"|layout="+target.attributes.width+"x"+target.attributes.height+"|vis="+target.visibility+"|title="+target.attributes.getTitle());try{SdViewDump.dump();}catch(Throwable ignored){}}
        if(action==MotionEvent.ACTION_CANCEL){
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
            if(firstPointer){
                gesture=touchTarget(x,y);notifyOutsideWindows(gesture,x,y,time);
                if(gesture==null||gesture.sender==null){
                    backGesture.onCancel();
                    SdWindowHost.updateBackIndicator(0,0,0f,false);
                    if(diagInput)System.err.println("SDINPUT=drop_no_window|gestureNull="+(gesture==null)+"|senderNull="+(gesture!=null&&gesture.sender==null)+"|windows="+windows.size());
                    return;
                }
                downTime=time;
            }
            if(touches.containsKey(id))return;
            int pointerId=0;boolean used;
            do{used=false;for(Touch point:touches.values())if(point.pointerId==pointerId){used=true;pointerId++;break;}}while(used);
            if(pointerId>=32)return;
            touches.put(id,new Touch(pointerId,x,y));
            if(backGestureEnabled){
                int topExcl=SdDisplayShim.isLandscape()?0:statusBarHeightPx();
                backGesture.onDown(id,firstPointer,x,y,time,SdDisplayShim.WIDTH,topExcl,SdDisplayShim.DENSITY/160f);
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
                if(backGesture.isActive()&&backGesture.progress()>=0.25f){
                    SdWindowHost.updateBackIndicator(backGesture.side(),Math.round(y),backGesture.progress(),false);
                }else{
                    SdWindowHost.updateBackIndicator(0,0,0f,false);
                }
            }
        }else if(action==MotionEvent.ACTION_UP){
            if(!touches.containsKey(id))return;
            if(backGestureEnabled){
                int backAction=backGesture.onUp(id);
                SdWindowHost.updateBackIndicator(0,0,0f,false);
                if(backAction==BackGesture.ACTION_FIRE||backAction==BackGesture.ACTION_CANCELED||backAction==BackGesture.ACTION_CONSUME){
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
