import android.view.View;
import android.view.ViewGroup;
import android.view.ViewTreeObserver;
import java.util.WeakHashMap;

/**
 * Repair children whose {@link ViewGroup.LayoutParams} are null before a layout traversal
 * measures them.
 *
 * <p>Why this exists (real crash, 2026-10-27): QQ's TBS engine falls back to the system WebView
 * when the X5 kernel is unavailable, and it attaches {@code com.tencent.smtt.sdk.WebView$a} to
 * {@code com.tencent.biz.ui.TouchWebView} without layout parameters. The next traversal then runs
 * {@code FrameLayout.onMeasure} -> {@code ViewGroup.measureChildWithMargins}, reads
 * {@code lp.leftMargin} on that null reference and throws
 * {@code NullPointerException: Attempt to read from field 'int
 * android.view.ViewGroup$MarginLayoutParams.leftMargin' on a null object reference}, after which
 * the runtime exits with status 10 and QQ disappears.
 *
 * <p>Steady-state optimization (S4.2): instead of walking 1,200 Views at 60Hz during pure scroll
 * or animation frames, only traverse a window's DecorView when {@link View#isLayoutRequested()} is
 * true, when a {@link ViewTreeObserver.OnGlobalLayoutListener} / new DecorView / dimension change
 * marks the hierarchy dirty, or during the initial frames right after WebView enablement. Because
 * {@code FrameLayout.onMeasure} inside {@code performTraversals()} cannot run unless root layout
 * or resize was requested, steady-state rendering pays an O(1) check.
 */
final class SdViewRepair{
    private static final int MAX_VIEWS=1200;
    private static volatile boolean enabled;
    private static volatile int dirtyFrames;
    private static boolean reported;
    private static volatile Class<?> cachedClientClass;
    private static volatile java.lang.reflect.Field cachedAncestorField;
    private static volatile Class<?> cachedViewRootClass;
    private static volatile java.lang.reflect.Field cachedViewField;
    private static volatile java.lang.reflect.Method cachedDefaultParamsMethod;
    private static final WeakHashMap<View, long[]> observedRoots = new WeakHashMap<View, long[]>();

    private SdViewRepair(){}

    /** Enabled as soon as an app WebView exists: that is the only path that produces the null. */
    static void enable(){
        enabled=true;
        dirtyFrames=8;
    }

    static void markDirty(){
        if(enabled)dirtyFrames=2;
    }

    static boolean enabled(){return enabled;}

    static void repair(){
        if(!enabled||!SdActivityHost.isHostVisible())return;
        Object[] clients;
        try{clients=SdWindowSession.windowClients();}
        catch(Throwable failure){return;}
        if(clients==null||clients.length==0)return;
        int forced=dirtyFrames;
        if(forced>0)dirtyFrames=forced-1;
        for(int i=0;i<clients.length;i++){
            Object client=clients[i];
            if(client==null)continue;
            Object rootObj;
            try{rootObj=decorView(client);}
            catch(Throwable failure){continue;}
            if(!(rootObj instanceof View))continue;
            View root=(View)rootObj;
            boolean needsWalk=(forced>0)||root.isLayoutRequested()||checkRootChanged(root);
            if(!needsWalk)continue;
            int[] budget={MAX_VIEWS};
            walk(root,budget);
        }
    }

    private static boolean checkRootChanged(final View root){
        long packed=(((long)root.getWidth())<<32)|(root.getHeight()&0xffffffffL);
        synchronized(observedRoots){
            long[] state=observedRoots.get(root);
            if(state==null){
                state=new long[]{packed,1L};
                observedRoots.put(root,state);
                try{
                    ViewTreeObserver vto=root.getViewTreeObserver();
                    if(vto!=null&&vto.isAlive()){
                        vto.addOnGlobalLayoutListener(new ViewTreeObserver.OnGlobalLayoutListener(){
                            @Override public void onGlobalLayout(){
                                synchronized(observedRoots){
                                    long[] s=observedRoots.get(root);
                                    if(s!=null)s[1]=1L;
                                }
                            }
                        });
                    }
                }catch(Throwable ignored){}
                return true;
            }
            boolean changed=(state[0]!=packed)||(state[1]!=0L);
            state[0]=packed;
            state[1]=0L;
            return changed;
        }
    }

    private static void walk(View view,int[] budget){
        if(budget[0]<=0)return;
        budget[0]--;
        if(view instanceof ViewGroup){
            ViewGroup group=(ViewGroup)view;
            int count;
            try{count=group.getChildCount();}
            catch(Throwable failure){return;}
            for(int index=0;index<count;index++){
                View child;
                try{child=group.getChildAt(index);}
                catch(Throwable failure){continue;}
                if(child==null)continue;
                if(child.getLayoutParams()==null)fill(child,group);
                walk(child,budget);
            }
        }
    }

    private static void fill(View child,ViewGroup parent){
        ViewGroup.LayoutParams params;
        try{
            java.lang.reflect.Method method=cachedDefaultParamsMethod;
            if(method==null){
                method=ViewGroup.class.getDeclaredMethod("generateDefaultLayoutParams");
                method.setAccessible(true);
                cachedDefaultParamsMethod=method;
            }
            params=(ViewGroup.LayoutParams)method.invoke(parent);
        }catch(Throwable failure){
            System.err.println("SDREPAIR=failed|child="+child.getClass().getName()+"|parent="+parent.getClass().getName()+"|error="+failure.getClass().getName());
            return;
        }
        if(params==null){
            System.err.println("SDREPAIR=no_default|child="+child.getClass().getName()+"|parent="+parent.getClass().getName());
            return;
        }
        try{child.setLayoutParams(params);}
        catch(Throwable failure){
            System.err.println("SDREPAIR=refused|child="+child.getClass().getName()+"|parent="+parent.getClass().getName()+"|error="+failure.getClass().getName());
            return;
        }
        System.err.println("SDREPAIR=params|child="+child.getClass().getName()+"|parent="+parent.getClass().getName()+"|w="+params.width+"|h="+params.height);
        reported=true;
    }

    static boolean reported(){return reported;}

    private static Object decorView(Object client)throws ReflectiveOperationException{
        Class<?> clientClass=client.getClass();
        java.lang.reflect.Field ancestorField=cachedAncestorField;
        if(ancestorField==null||cachedClientClass!=clientClass){
            try{ancestorField=field(clientClass,"mViewAncestor");}
            catch(NoSuchFieldException older){ancestorField=field(clientClass,"this$0");}
            cachedClientClass=clientClass;
            cachedAncestorField=ancestorField;
        }
        Object holder=ancestorField.get(client);
        Object viewRoot=(holder instanceof java.lang.ref.WeakReference)?((java.lang.ref.WeakReference<?>)holder).get():holder;
        if(viewRoot==null)return null;
        Class<?> viewRootClass=viewRoot.getClass();
        java.lang.reflect.Field viewField=cachedViewField;
        if(viewField==null||cachedViewRootClass!=viewRootClass){
            viewField=field(viewRootClass,"mView");
            cachedViewRootClass=viewRootClass;
            cachedViewField=viewField;
        }
        return viewField.get(viewRoot);
    }

    private static java.lang.reflect.Field field(Class<?> type,String name)throws NoSuchFieldException{
        for(Class<?> current=type;current!=null;current=current.getSuperclass()){
            try{
                java.lang.reflect.Field found=current.getDeclaredField(name);
                found.setAccessible(true);
                return found;
            }catch(NoSuchFieldException missing){/* keep walking up */}
        }
        throw new NoSuchFieldException(name);
    }
}
