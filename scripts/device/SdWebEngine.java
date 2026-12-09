import android.graphics.Bitmap;
import android.os.Handler;
import android.os.Looper;
import org.json.JSONObject;
import java.io.*;
import java.nio.ByteBuffer;
import java.util.Map;
import java.util.concurrent.LinkedBlockingDeque;
import java.util.concurrent.TimeUnit;

/** One isolated Qt/WPE host per WebView. Triple-slot SHM mailbox decouples WPE rendering from UI draw. */
public final class SdWebEngine {
    public static final int MAX_HOST_WIDTH=2160,MAX_HOST_HEIGHT=4096;
    public static final int MAX_FRAME_BYTES=MAX_HOST_WIDTH*MAX_HOST_HEIGHT*4;
    public static final int SHM_SLOT_COUNT=3;
    private static final int MAX_COMMAND_BYTES=16*1024*1024-4;

    /** Match the native host's dimensions AND byte budget without distorting pages. */
    public static int[] hostSize(int requestedWidth, int requestedHeight) {
        int w=Math.max(1,requestedWidth),h=Math.max(1,requestedHeight);
        double scale=Math.min(1.0,Math.min((double)MAX_HOST_WIDTH/w,(double)MAX_HOST_HEIGHT/h));
        scale=Math.min(scale,Math.sqrt((double)MAX_FRAME_BYTES/4/w/h));
        return new int[]{Math.max(1,(int)Math.floor(w*scale)),Math.max(1,(int)Math.floor(h*scale))};
    }

    public static JSONObject touchCommand(int action,float x,float y,long time,int viewWidth,int viewHeight)
            throws org.json.JSONException {
        return new JSONObject().put("op","touch").put("action",action).put("x",x).put("y",y)
                .put("viewWidth",viewWidth).put("viewHeight",viewHeight).put("time",time);
    }
    public interface Listener {
        void event(JSONObject event);
        void frame(Bitmap bitmap, long sequence);
        void failed(String reason);
    }
    private static final java.util.concurrent.atomic.AtomicLong nextShmId = new java.util.concurrent.atomic.AtomicLong();
    private static final boolean WEBVIEW_DIAGNOSTICS = System.getenv("SAILDROID_WEBVIEW_DIAGNOSTICS") != null;
    private final Listener listener;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final LinkedBlockingDeque<JSONObject> commands = new LinkedBlockingDeque<JSONObject>(512);
    private final Object queueLock = new Object();
    private final Object slotLock = new Object();
    private volatile boolean closed;
    private volatile boolean active = true;
    private java.lang.Process process;
    private final Bitmap[] bitmaps = new Bitmap[2];
    private int bitmapIndex = 0;
    private final byte[][] pipeSlots = new byte[SHM_SLOT_COUNT][];
    private File shmFile;
    private RandomAccessFile shmHandle;
    private java.nio.MappedByteBuffer[] shmSlots;
    private ByteBuffer[] shmSlotViews;
    private int writeSlot = 0;
    private int latestReadySlot = -1;
    private int uiReadingSlot = -1;
    private int latestWidth, latestHeight, latestBytes;
    private long latestSeq;
    private boolean latestIsShm;
    private boolean uiSwapScheduled;
    private final String helper, profile;
    private final int width, height;

    private final Runnable uiFrameConsumer = new Runnable() {
        public void run() {
            if (closed) return;
            final int slot, w, h, count;
            final long seq;
            final ByteBuffer frameSource;
            synchronized (slotLock) {
                uiSwapScheduled = false;
                if (!active || latestReadySlot < 0) return;
                slot = latestReadySlot;
                latestReadySlot = -1;
                uiReadingSlot = slot;
                w = latestWidth;
                h = latestHeight;
                count = latestBytes;
                seq = latestSeq;
                if (latestIsShm) {
                    ByteBuffer view = shmSlotViews != null && slot < shmSlotViews.length ? shmSlotViews[slot] : null;
                    if (view == null) { uiReadingSlot = -1; fail("frame:SharedBufferUnavailable"); return; }
                    view.clear();
                    view.limit(count);
                    frameSource = view;
                } else {
                    byte[] buf = pipeSlots[slot];
                    if (buf == null || buf.length < count) { uiReadingSlot = -1; fail("frame:PipeBufferUnavailable"); return; }
                    frameSource = ByteBuffer.wrap(buf, 0, count);
                }
            }
            try {
                int idx = bitmapIndex;
                bitmapIndex = idx ^ 1;
                Bitmap target = bitmaps[idx];
                if (target == null || target.getWidth() != w || target.getHeight() != h) {
                    target = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
                    bitmaps[idx] = target;
                }
                target.copyPixelsFromBuffer(frameSource);
                if (WEBVIEW_DIAGNOSTICS && seq <= 20) {
                    try (java.io.FileOutputStream dump = new java.io.FileOutputStream(profile + "/frame-" + seq + ".png")) {
                        target.compress(Bitmap.CompressFormat.PNG, 100, dump);
                    } catch (IOException diagnostic) {
                        System.err.println("SDWEBVIEW=frame_dump_failed");
                    }
                }
                listener.frame(target, seq);
            } catch (Throwable failure) {
                fail("frame:" + failure.getClass().getSimpleName());
            } finally {
                boolean reschedule = false;
                synchronized (slotLock) {
                    uiReadingSlot = -1;
                    if (!closed && active && latestReadySlot >= 0 && !uiSwapScheduled) {
                        uiSwapScheduled = true;
                        reschedule = true;
                    }
                }
                if (reschedule) ui.post(this);
            }
        }
    };

    public static String helperPath() {
        String override = System.getenv("SAILDROID_WEBVIEW_HELPER");
        String root = System.getenv("ANDROID_ROOT");
        return override != null ? override : root + "/libexec/sdwebview-host";
    }
    public static boolean available() { return new File(helperPath()).canExecute(); }

    public SdWebEngine(File directory, int w, int h, Listener target) {
        helper = helperPath(); profile = new File(directory,"webview-host").getAbsolutePath();
        int[] size=hostSize(w,h);width=size[0];height=size[1];listener=target;
        Thread starter = new Thread(new Runnable() { public void run() { start(); } },"sd-webview-reader");
        starter.setDaemon(true);starter.start();
    }
    private int pickFreeSlotLocked(int currentReadySlot) {
        for (int offset = 1; offset <= SHM_SLOT_COUNT; offset++) {
            int candidate = (currentReadySlot + offset) % SHM_SLOT_COUNT;
            if (candidate != currentReadySlot && candidate != uiReadingSlot) {
                return candidate;
            }
        }
        return 0;
    }
    private static void createPrivateShmFile(File candidate) throws Exception {
        try {
            java.nio.file.Files.deleteIfExists(candidate.toPath());
            java.nio.file.Files.createFile(candidate.toPath(),
                    java.nio.file.attribute.PosixFilePermissions.asFileAttribute(
                            java.nio.file.attribute.PosixFilePermissions.fromString("rw-------")));
            return;
        } catch (Throwable nioUnavailable) {
            if (candidate.exists()) candidate.delete();
            java.io.FileDescriptor fd = android.system.Os.open(
                    candidate.getAbsolutePath(),
                    android.system.OsConstants.O_RDWR
                            | android.system.OsConstants.O_CREAT
                            | android.system.OsConstants.O_EXCL
                            | android.system.OsConstants.O_NOFOLLOW,
                    0600);
            try {
                android.system.Os.fchmod(fd, 0600);
            } finally {
                android.system.Os.close(fd);
            }
        }
    }
    private void initSharedBuffers(File fallbackDir) {
        if (System.getenv("SAILDROID_NO_WEBVIEW_SHM") != null) return;
        File runtimeDir = new File("/run/user/" + android.os.Process.myUid() + "/saildroid");
        File[] parents = (runtimeDir.isDirectory() && runtimeDir.canWrite())
                ? new File[]{runtimeDir, fallbackDir}
                : new File[]{fallbackDir};
        Throwable lastFailure = null;
        for (File parent : parents) {
            if (parent == null || (!parent.isDirectory() && !parent.mkdirs())) continue;
            File candidate = null;
            RandomAccessFile raf = null;
            try {
                candidate = new File(parent, "webview-shm-" + android.os.Process.myPid() + "-" + nextShmId.incrementAndGet() + ".bin");
                createPrivateShmFile(candidate);
                raf = new RandomAccessFile(candidate, "rw");
                raf.setLength((long) SHM_SLOT_COUNT * MAX_FRAME_BYTES);
                java.nio.channels.FileChannel channel = raf.getChannel();
                java.nio.MappedByteBuffer[] mapped = new java.nio.MappedByteBuffer[SHM_SLOT_COUNT];
                ByteBuffer[] views = new ByteBuffer[SHM_SLOT_COUNT];
                for (int i = 0; i < SHM_SLOT_COUNT; i++) {
                    mapped[i] = channel.map(java.nio.channels.FileChannel.MapMode.READ_ONLY,
                            (long) i * MAX_FRAME_BYTES, MAX_FRAME_BYTES);
                    views[i] = mapped[i].duplicate();
                }
                shmSlots = mapped;
                shmSlotViews = views;
                shmFile = candidate;
                shmHandle = raf;
                return;
            } catch (Throwable unavailable) {
                lastFailure = unavailable;
                shmSlots = null;
                shmSlotViews = null;
                if (raf != null) try { raf.close(); } catch (IOException ignored) {}
                if (candidate != null) candidate.delete();
            }
        }
        if (lastFailure != null) {
            System.err.println("SDWEBVIEW=shm_fallback_pipe|reason=" + lastFailure.getClass().getSimpleName() + ":" + lastFailure.getMessage());
        }
    }
    private void start() {
        try {
            File home = new File(profile); if (!home.isDirectory() && !home.mkdirs()) throw new IOException("profile directory unavailable");
            synchronized(this) { if (closed) return; initSharedBuffers(home); }
            ProcessBuilder builder = new ProcessBuilder(helper,String.valueOf(width),String.valueOf(height));
            Map<String,String> env=builder.environment();
            // Do not feed the ART preload/linker configuration into a glibc host.
            env.clear(); env.put("PATH","/usr/bin:/bin");env.put("HOME",profile);
            env.put("XDG_DATA_HOME",profile+"/data");env.put("XDG_CACHE_HOME",profile+"/cache");env.put("XDG_CONFIG_HOME",profile+"/config");
            env.put("XDG_RUNTIME_DIR","/run/user/"+android.os.Process.myUid());
            env.put("WAYLAND_DISPLAY","../../display/wayland-0");
            env.put("DBUS_SESSION_BUS_ADDRESS","unix:path=/run/user/"+android.os.Process.myUid()+"/dbus/user_bus_socket");
            if (shmFile != null) env.put("SAILDROID_WEBVIEW_SHM_PATH", shmFile.getAbsolutePath());
            java.lang.Process child=builder.start();
            synchronized(this) { process=child; if(closed){child.destroy();cleanupSharedBuffers();return;} }
            Thread errors=new Thread(new Runnable(){public void run(){
                try(BufferedReader log=new BufferedReader(new InputStreamReader(child.getErrorStream(),"UTF-8"))){
                    String line;while((line=log.readLine())!=null)System.err.println("SDWEBHOST_LOG="+line);
                }catch(IOException ignored){}
            }},"sd-webview-log");errors.setDaemon(true);errors.start();
            Thread writer=new Thread(new Runnable(){public void run(){
                try(DataOutputStream out=new DataOutputStream(child.getOutputStream())){
                    while(!closed){JSONObject command=commands.poll(1,TimeUnit.SECONDS);if(command==null)continue;
                        byte[] encoded=command.toString().getBytes("UTF-8");
                        if(encoded.length>MAX_COMMAND_BYTES)throw new IOException(
                            "command too large: "+encoded.length+" bytes (limit "+MAX_COMMAND_BYTES+")");
                        out.writeInt(encoded.length);out.write(encoded);
                        if(commands.peek()==null)out.flush();}
                }catch(Exception failure){if(!closed)fail("write:"+failure.getClass().getSimpleName()+":"+failure.getMessage());}
            }},"sd-webview-writer");writer.setDaemon(true);writer.start();
            try(DataInputStream input=new DataInputStream(new BufferedInputStream(child.getInputStream(),65536))){
                while(!closed){
                    int bytes=input.readInt();if(bytes<1||bytes>1024*1024)throw new IOException("invalid event length");
                    byte[] json=new byte[bytes];input.readFully(json);
                    final JSONObject event=new JSONObject(new String(json,"UTF-8"));
                    if("frame".equals(event.optString("event"))){
                        final int w=event.getInt("width"),h=event.getInt("height"),count=event.getInt("bytes");
                        final long seq=event.getLong("seq");
                        final String format=event.getString("format");
                        if(w<1||h<1||w>MAX_HOST_WIDTH||h>MAX_HOST_HEIGHT||(long)w*h*4!=count||count>MAX_FRAME_BYTES)throw new IOException("invalid frame geometry");
                        final boolean isShm;
                        final int slot;
                        if("shm_rgba8888".equals(format)){
                            slot=event.getInt("slot");
                            if(shmSlots==null||slot<0||slot>=SHM_SLOT_COUNT||shmSlots[slot]==null)throw new IOException("shared frame buffer unavailable");
                            isShm=true;
                        }else if("rgba8888".equals(format)){
                            isShm=false;
                            synchronized(slotLock){
                                slot=(writeSlot>=0&&writeSlot<SHM_SLOT_COUNT&&writeSlot!=latestReadySlot&&writeSlot!=uiReadingSlot)
                                        ?writeSlot:pickFreeSlotLocked(latestReadySlot>=0?latestReadySlot:0);
                                if(pipeSlots[slot]==null||pipeSlots[slot].length<count)pipeSlots[slot]=new byte[count];
                            }
                            input.readFully(pipeSlots[slot],0,count);
                        }else throw new IOException("invalid frame format: "+format);
                        final int nextSlot;
                        boolean postUi=false;
                        synchronized(slotLock){
                            latestReadySlot=slot;
                            latestWidth=w;
                            latestHeight=h;
                            latestBytes=count;
                            latestSeq=seq;
                            latestIsShm=isShm;
                            nextSlot=pickFreeSlotLocked(slot);
                            writeSlot=nextSlot;
                            if(active&&!uiSwapScheduled){
                                uiSwapScheduled=true;
                                postUi=true;
                            }
                        }
                        send(new JSONObject().put("op","frame_ack").put("seq",seq).put("next_slot",nextSlot));
                        if(postUi)ui.post(uiFrameConsumer);
                    }else ui.post(new Runnable(){public void run(){if(!closed)try{listener.event(event);}catch(Throwable callback){System.err.println("SDWEBVIEW=callback_failed|"+callback.getClass().getSimpleName());}}});
                }
            }
        }catch(Exception failure){if(!closed)fail("host:"+failure.getClass().getSimpleName()+":"+failure.getMessage());}
    }
    private void updateActiveState(boolean visible) {
        boolean postUi = false;
        synchronized (slotLock) {
            active = visible;
            if (visible && !closed && latestReadySlot >= 0 && !uiSwapScheduled) {
                uiSwapScheduled = true;
                postUi = true;
            }
        }
        if (postUi) ui.post(uiFrameConsumer);
    }
    public boolean setVisibility(boolean visible) {
        try {
            return send(new JSONObject().put("op", "visibility").put("active", visible));
        } catch (org.json.JSONException failure) {
            return false;
        }
    }
    public boolean send(JSONObject command) {
        if(closed||command==null)return false;
        String op=command.optString("op");
        if("visibility".equals(op)){
            updateActiveState(command.optBoolean("active",true));
        }
        boolean isTouchMove="touch".equals(op)&&command.optInt("action",-1)==2;
        synchronized(queueLock){
            if(closed)return false;
            if(isTouchMove){
                JSONObject tail=commands.peekLast();
                if(tail!=null&&"touch".equals(tail.optString("op"))&&tail.optInt("action",-1)==2){
                    commands.pollLast();
                }
                if(!commands.offerLast(command)){
                    return true;
                }
                return true;
            }
            if(!commands.offerLast(command)){
                fail("command queue overflow");
                return false;
            }
            return true;
        }
    }
    private void fail(final String reason) {
        if(closed)return;close();
        ui.post(new Runnable(){public void run(){listener.failed(reason);}});
    }
    private synchronized void cleanupSharedBuffers() {
        if (shmHandle != null) { try { shmHandle.close(); } catch (IOException ignored) {} shmHandle = null; }
        if (shmFile != null) { shmFile.delete(); shmFile = null; }
    }
    public synchronized void close() {
        if(closed)return;closed=true;commands.clear();
        if(process!=null)process.destroy();
        cleanupSharedBuffers();
        // Bitmap may still be referenced by the current UI draw. It is reclaimed
        // with the provider; never recycle it from this background thread.
    }
}
