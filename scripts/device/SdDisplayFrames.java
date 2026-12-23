import android.os.Handler;
import android.os.Looper;
import android.os.MessageQueue;
import android.os.Message;
import java.lang.ref.WeakReference;
import java.lang.reflect.Method;
import java.util.HashMap;

/** Display callbacks are delivered from actual Wayland frame acknowledgements. */
public final class SdDisplayFrames {
    private static final HashMap<Long, Receiver> receivers = new HashMap<Long, Receiver>();
    private static long next = 1;
    private static long schedules,callbacks;
    private static long lastRepairedTimestamp = Long.MIN_VALUE;
    private static Receiver[] cachedBatch = new Receiver[4];
    public static synchronized void dumpState(){int pending=0;for(Receiver receiver:receivers.values())if(receiver.pending)pending++;System.err.println("SDDIAGNOSTICS=display|receivers="+receivers.size()+"|pending="+pending+"|scheduled="+schedules+"|callbacks="+callbacks);}
    private static final Method dispatch;
    static {
        try {
            dispatch = Class.forName("android.view.DisplayEventReceiver")
                    .getDeclaredMethod("dispatchVsync", long.class, int.class, int.class);
            dispatch.setAccessible(true);
        } catch (Exception failure) { throw new ExceptionInInitializerError(failure); }
    }
    private static final class Receiver implements Runnable {
        final long id;
        final WeakReference<?> target;
        final Handler handler;
        boolean pending;
        int frame;
        volatile long timestamp;
        volatile long timingFrameId;
        Receiver(long id, WeakReference<?> target) {
            this.id=id;this.target=target;this.handler=new Handler(Looper.myLooper());
        }
        @Override public void run(){
            synchronized(SdDisplayFrames.class){if(receivers.get(id)!=this)return;}
            Object targetRef=target.get();
            if(targetRef==null){dispose(id);return;}
            long ts=timestamp;
            long tfid=timingFrameId;
            boolean recordTiming=(tfid!=0L)||SdWindowHost.timingEnabled();
            if(recordTiming){
                SdWindowHost.recordTimingStage(SdWindowHost.TIMING_T2_UI_DISPATCH,tfid,frame+1,0L);
            }
            /* Run LayoutParams repair on the UI thread right before Choreographer
               dispatches VSync/layout traversal (never from the Wayland thread). */
            if(SdViewRepair.enabled()&&Looper.myLooper()==Looper.getMainLooper()&&lastRepairedTimestamp!=ts){
                lastRepairedTimestamp=ts;
                SdViewRepair.repair();
            }
            try{dispatch.invoke(targetRef,ts,SdDisplayShim.DISPLAY_ID,++frame);}
            catch(Exception failure){throw new IllegalStateException("Wayland frame callback failed",failure);}
            finally{
                if(recordTiming){
                    SdWindowHost.recordTimingStage(SdWindowHost.TIMING_T3_DRAW_END,tfid,frame,0L);
                }
            }
        }
    }
    public static synchronized long initialize(WeakReference<?> target, MessageQueue queue) {
        if (Looper.myLooper()==null || queue!=Looper.myQueue()) {
            throw new IllegalStateException("Display receiver must belong to this thread's MessageQueue");
        }
        long id=next++;
        receivers.put(id,new Receiver(id,target));
        return id;
    }
    public static synchronized void dispose(long id) { receivers.remove(id); }
    public static synchronized void schedule(long id) {
        final Receiver receiver=receivers.get(id);
        if(receiver==null)throw new IllegalStateException("Display receiver was disposed");
        receiver.pending=true;
        schedules++;
        if(SdWindowHost.isStarted()){
            SdWindowHost.requestFrame();
        }else{
            receiver.handler.postDelayed(new Runnable(){
                @Override public void run(){
                    synchronized(SdDisplayFrames.class){
                        if(receivers.get(receiver.id)!=receiver||!receiver.pending)return;
                        receiver.pending=false;
                        callbacks++;
                    }
                    receiver.timestamp=System.nanoTime();
                    receiver.run();
                }
            },16L);
        }
    }
    public static void onFrame(final long timestamp) {
        Receiver[] batch = null;
        int count = 0;
        long timingFid = SdWindowHost.timingEnabled() ? SdWindowHost.currentTimingFrameId() : 0L;
        synchronized(SdDisplayFrames.class) {
            callbacks++;
            int size = receivers.size();
            if (size > 0) {
                batch = cachedBatch;
                cachedBatch = null;
                if (batch == null || batch.length < size) {
                    batch = new Receiver[Math.max(4, size)];
                }
                for (Receiver receiver : receivers.values()) {
                    if (receiver.pending) {
                        receiver.pending = false;
                        receiver.timestamp = timestamp;
                        receiver.timingFrameId = timingFid;
                        if (count == batch.length) {
                            Receiver[] grown = new Receiver[batch.length * 2];
                            System.arraycopy(batch, 0, grown, 0, count);
                            batch = grown;
                        }
                        batch[count++] = receiver;
                    }
                }
                if (count == 0) {
                    if (cachedBatch == null || cachedBatch.length < batch.length) {
                        cachedBatch = batch;
                    }
                    batch = null;
                }
            }
        }
        if (batch != null) {
            for (int i = 0; i < count; i++) {
                Receiver receiver = batch[i];
                batch[i] = null;
                Message message = Message.obtain(receiver.handler, receiver);
                // A ViewRoot traversal inserts a synchronization barrier. Native
                // display callbacks are asynchronous events and must cross it.
                message.setAsynchronous(true);
                receiver.handler.sendMessage(message);
            }
            synchronized (SdDisplayFrames.class) {
                if (cachedBatch == null || cachedBatch.length < batch.length) {
                    cachedBatch = batch;
                }
            }
        }
        /* Opt-in compose coalescing: SdSurfaceStore only uses this when
           SAILDROID_COMPOSE_ON_VSYNC is set, otherwise it is a no-op. */
        SdSurfaceStore.onVsync();
    }
}
