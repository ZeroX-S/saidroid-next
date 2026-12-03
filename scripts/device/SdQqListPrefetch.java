import android.graphics.Rect;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.view.View;
import android.view.ViewGroup;
import java.io.File;
import java.io.RandomAccessFile;
import java.nio.file.Files;
import java.util.concurrent.atomic.AtomicBoolean;
import org.json.JSONObject;

/** One bounded read on an idle, visible QQ recent-conversations list. */
final class SdQqListPrefetch {
    private static final String PACKAGE = "com.tencent.mobileqq";
    private static final String APK_SHA = "09bf4fe46dea0fcac0f1909f1ef33c6bf390c5f93f2c4a16e0f0768d686b6dc8";
    private static final AtomicBoolean started = new AtomicBoolean();
    private static final String ROW = "com.tencent.qqnt.chats.core.adapter.holder.RecentContactItemRightLayout";
    private static final String CHAT = "com.tencent.aio.main.fragment.ChatFragmentRootView";
    static void afterDrawing(View root) {
        if (root == null || started.get() || !enabled()) return;
        Handler handler = root.getHandler();
        if (handler == null) return;
        // Defer until initial drawing is complete. Bound retries to avoid infinite
        // 1Hz polling if the user stays outside the recent-conversations list (Perf #5).
        final int[] attempts = new int[]{0};
        handler.postDelayed(new Runnable() {
            public void run() {
                if (started.get() || !root.isAttachedToWindow() || !enabled()) return;
                if (++attempts[0] > 15) return;
                Looper.myQueue().addIdleHandler(() -> {
                    if (started.get() || !root.isAttachedToWindow()) return false;
                    if (root.hasWindowFocus() && eligible(root) && started.compareAndSet(false, true)) {
                        Thread worker = new Thread(SdQqListPrefetch::readPages, "QQ list prefetch");
                        worker.setDaemon(true);
                        worker.start();
                    } else if (!started.get() && attempts[0] < 15) {
                        handler.postDelayed(this, 1000);
                    }
                    return false;
                });
            }
        }, 420);
    }

    private static File setting() {
        return new File(SdApkPackage.DATA, "files/saildroid-qq-list-prefetch.enabled");
    }

    private static boolean enabled() {
        return setting().isFile();
    }

    private static boolean eligible(View root) {
        java.util.ArrayDeque<View> views = new java.util.ArrayDeque<>();
        Rect bounds = new Rect();
        boolean hasRow = false;
        views.add(root);
        for (int n = 0; n < 800 && !views.isEmpty(); n++) {
            View v = views.removeFirst();
            if (v.getVisibility() != View.VISIBLE || v.getAlpha() <= 0) continue;
            String name = v.getClass().getName();
            if ((ROW.equals(name) || CHAT.equals(name)) && v.getGlobalVisibleRect(bounds)) {
                if (CHAT.equals(name)) return false;
                hasRow = true;
            }
            if (v instanceof ViewGroup) {
                ViewGroup group = (ViewGroup)v;
                for (int i = 0; i < group.getChildCount(); i++) views.addLast(group.getChildAt(i));
            }
        }
        return hasRow;
    }

    private static void readPages() {
        try {
            Process.setThreadPriority(Process.THREAD_PRIORITY_BACKGROUND);
            File apk = new File(SdApkPackage.APK);
            File oat = new File(apk.getParentFile(), "oat/arm64");
            File manifest = new File(oat, "saidroid-cache-manifest.json");
            if (manifest.length() > 131072 || !manifest.isFile()) return;
            JSONObject cache = new JSONObject(new String(Files.readAllBytes(manifest.toPath()), "UTF-8"));
            JSONObject identity = cache.getJSONObject("identity");
            JSONObject file = cache.getJSONObject("files").getJSONObject("base.vdex");
            if (!PACKAGE.equals(identity.getString("package")) || !APK_SHA.equals(identity.getString("apk_sha256"))
                    || !apk.getPath().equals(identity.getString("dex_location"))
                    || setting().length() != 65 || !file.getString("sha256").equals(
                        new String(Files.readAllBytes(setting().toPath()), "US-ASCII").trim())) return;
            try (RandomAccessFile input = new RandomAccessFile(new File(oat, "base.vdex"), "r");
                 java.nio.channels.FileChannel channel = input.getChannel()) {
                if (input.length() != file.getLong("bytes")) return;
                long start = System.nanoTime();
                File profile = new File(System.getenv("ANDROID_ROOT"), "share/qq-list-prefetch.json");
                org.json.JSONArray offsets = new JSONObject(new String(Files.readAllBytes(profile.toPath()), "UTF-8")).getJSONArray("offsets");
                int count = offsets.length();
                if (count > 640) return;
                long pageSize = 4096L;
                try {
                    long probed = android.system.Os.sysconf(android.system.OsConstants._SC_PAGESIZE);
                    if (probed >= 4096L && (probed & (probed - 1L)) == 0L) pageSize = probed;
                } catch (Throwable ignored) {
                }
                int maxRunBytes = 65536;
                int maxRunPages = Math.max(1, (int) (maxRunBytes / pageSize));
                java.nio.ByteBuffer buf = java.nio.ByteBuffer.allocateDirect(maxRunBytes);
                int index = 0;
                int batches = 0;
                while (index < count) {
                    long runStart = offsets.getLong(index);
                    int runPages = 1;
                    while (index + runPages < count && runPages < maxRunPages
                            && offsets.getLong(index + runPages) == runStart + (long) runPages * pageSize) {
                        runPages++;
                    }
                    int bytesToRead = (int) ((long) runPages * pageSize);
                    buf.clear().limit(bytesToRead);
                    long pos = runStart;
                    while (buf.hasRemaining()) {
                        int n = channel.read(buf, pos);
                        if (n <= 0) break;
                        pos += n;
                    }
                    index += runPages;
                    if (++batches % 24 == 0 && index < count) {
                        Thread.yield();
                        try {
                            Thread.sleep(1);
                        } catch (InterruptedException interrupted) {
                            Thread.currentThread().interrupt();
                            return;
                        }
                    }
                }
                SdRuntimeDiagnostics.write("SDQQ_PREFETCH=done|pages=" + count + "|reads=" + batches + "|start_ns=" + start
                        + "|end_ns=" + System.nanoTime());
            }
        } catch (Exception failure) {
            SdRuntimeDiagnostics.write("SDQQ_PREFETCH=skipped|cause=" + failure.getClass().getSimpleName());
        }
    }
}
