#!/usr/bin/env python3
"""Verify API28 SdCoverSnapshot Z-order composition, dimming, software fallback, and FLAG_SECURE skip."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


SHIMS = {
    'android/os/Looper.java': r'''
package android.os;
public final class Looper {
    private static final Looper MAIN = new Looper();
    private static final ThreadLocal<Looper> CURRENT = new ThreadLocal<Looper>();
    public static void prepareMainLooper() { CURRENT.set(MAIN); }
    public static Looper getMainLooper() { return MAIN; }
    public static Looper myLooper() { return CURRENT.get(); }
}
''',
    'android/os/SystemClock.java': r'''
package android.os;
public final class SystemClock {
    public static long uptimeMillis() { return System.nanoTime() / 1000000L; }
}
''',
    'android/view/View.java': r'''
package android.view;
import android.graphics.Canvas;
public class View {
    public static final int VISIBLE = 0;
    public static final int INVISIBLE = 4;
    public static final int GONE = 8;
    public View(android.content.Context c) {}
    public int getVisibility() { return VISIBLE; }
    public int getWidth() { return 0; }
    public int getHeight() { return 0; }
    public RenderNode updateDisplayListIfDirty() { return null; }
    public void draw(Canvas canvas) {}
}
''',
    'android/graphics/Bitmap.java': r'''
package android.graphics;
public final class Bitmap {
    public enum Config { ARGB_8888, HARDWARE }
    public final int width, height;
    public final int[] store;
    public boolean recycled;
    private Bitmap(int w, int h) { width = w; height = h; store = new int[w * h]; }
    public static Bitmap createBitmap(int w, int h, Config c) { return new Bitmap(w, h); }
    public void setDensity(int d) {}
    public Bitmap copy(Config c, boolean mutable) {
        Bitmap out = new Bitmap(width, height);
        System.arraycopy(store, 0, out.store, 0, store.length);
        return out;
    }
    public void getPixels(int[] pixels, int offset, int stride, int x, int y, int w, int h) {
        for (int row = 0; row < h; row++) {
            System.arraycopy(store, (y + row) * width + x, pixels, offset + row * stride, w);
        }
    }
    public void recycle() { recycled = true; }
}
''',
    'android/graphics/Paint.java': r'''
package android.graphics;
public class Paint {
    public int color = 0xFF000000;
    public void setColor(int c) { color = c; }
    public void setAlpha(int a) { color = ((a & 0xFF) << 24) | (color & 0x00FFFFFF); }
}
''',
    'android/graphics/Canvas.java': r'''
package android.graphics;
public class Canvas {
    private final Bitmap target;
    private float sx = 1f, sy = 1f, tx = 0f, ty = 0f;
    private final float[][] stack = new float[16][4];
    private int depth = 0;
    public Canvas() { target = null; }
    public Canvas(Bitmap b) { target = b; }
    public void drawColor(int c) {
        if (target == null) return;
        java.util.Arrays.fill(target.store, c);
    }
    public void scale(float x, float y) { sx *= x; sy *= y; }
    public void translate(float dx, float dy) { tx += dx * sx; ty += dy * sy; }
    public int save() {
        stack[depth][0] = sx; stack[depth][1] = sy; stack[depth][2] = tx; stack[depth][3] = ty;
        return depth++;
    }
    public void restoreToCount(int count) {
        depth = count;
        sx = stack[depth][0]; sy = stack[depth][1]; tx = stack[depth][2]; ty = stack[depth][3];
    }
    private static int blend(int dst, int src) {
        int a = (src >>> 24) & 0xFF;
        if (a == 255) return src;
        if (a == 0) return dst;
        int ia = 255 - a;
        int r = (((src >>> 16) & 0xFF) * a + ((dst >>> 16) & 0xFF) * ia + 127) / 255;
        int g = (((src >>> 8) & 0xFF) * a + ((dst >>> 8) & 0xFF) * ia + 127) / 255;
        int b = ((src & 0xFF) * a + (dst & 0xFF) * ia + 127) / 255;
        return 0xFF000000 | (r << 16) | (g << 8) | b;
    }
    public void drawRect(float l, float t, float r, float b, Paint p) {
        if (target == null) return;
        int x0 = Math.max(0, Math.round(tx + l * sx));
        int y0 = Math.max(0, Math.round(ty + t * sy));
        int x1 = Math.min(target.width, Math.round(tx + r * sx));
        int y1 = Math.min(target.height, Math.round(ty + b * sy));
        for (int y = y0; y < y1; y++) {
            int row = y * target.width;
            for (int x = x0; x < x1; x++) {
                target.store[row + x] = blend(target.store[row + x], p.color);
            }
        }
    }
}
''',
    'SdDisplayShim.java': r'''
public final class SdDisplayShim {
    public static int WIDTH = 1080;
    public static int HEIGHT = 2160;
}
''',
    'SdWindowHost.java': r'''
public final class SdWindowHost {
    public static boolean hw = true;
    public static boolean hardware() { return hw; }
}
''',
    'SdWindowSession.java': r'''
public final class SdWindowSession {
    public static Object[] mockClients = new Object[0];
    static Object[] windowClients() { return mockClients; }
    static Object[] coverWindowClients() { return mockClients; }
}
''',
    'CoverSnapshotProbe.java': r'''
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Rect;
import android.os.Looper;
import android.view.View;
import android.view.WindowManager;
import java.lang.ref.WeakReference;

public final class CoverSnapshotProbe {
    static final class FakeView extends View {
        private final int color;
        private final int w, h;
        private final int vis;
        FakeView(int color, int w, int h, int vis) {
            super(null);
            this.color = color;
            this.w = w;
            this.h = h;
            this.vis = vis;
        }
        @Override public int getVisibility() { return vis; }
        @Override public int getWidth() { return w; }
        @Override public int getHeight() { return h; }
        @Override public void draw(Canvas canvas) {
            Paint p = new Paint();
            p.setColor(color);
            canvas.drawRect(0, 0, w, h, p);
        }
    }

    static final class FakeRoot {
        final View mView;
        final WindowManager.LayoutParams mWindowAttributes;
        final Rect mWinFrame;
        FakeRoot(View v, WindowManager.LayoutParams lp, Rect frame) {
            mView = v;
            mWindowAttributes = lp;
            mWinFrame = frame;
        }
    }

    static final class FakeClient {
        final WeakReference<FakeRoot> mViewAncestor;
        FakeClient(FakeRoot root) { mViewAncestor = new WeakReference<FakeRoot>(root); }
    }

    static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        // 1. Must reject non-UI thread calls.
        try {
            SdCoverSnapshot.capture();
            throw new AssertionError("Expected IllegalStateException off main Looper");
        } catch (IllegalStateException expected) {
        }

        Looper.prepareMainLooper();

        // 2. Empty windows -> null.
        SdWindowSession.mockClients = new Object[0];
        require(SdCoverSnapshot.capture() == null, "Empty window list must return null");

        // 3. Base Activity (red) + dimmed centered Dialog (cyan) + TYPE_APPLICATION_MEDIA behind base.
        WindowManager.LayoutParams mediaLp = new WindowManager.LayoutParams();
        mediaLp.type = WindowManager.LayoutParams.TYPE_APPLICATION_MEDIA;
        FakeRoot mediaRoot = new FakeRoot(
                new FakeView(0xFF00FF00, 1080, 2160, View.VISIBLE),
                mediaLp,
                new Rect(0, 0, 1080, 2160));

        WindowManager.LayoutParams baseLp = new WindowManager.LayoutParams();
        baseLp.type = WindowManager.LayoutParams.TYPE_BASE_APPLICATION;
        FakeRoot baseRoot = new FakeRoot(
                new FakeView(0xFFFF0000, 1080, 2160, View.VISIBLE),
                baseLp,
                new Rect(0, 0, 1080, 2160));

        WindowManager.LayoutParams dialogLp = new WindowManager.LayoutParams();
        dialogLp.type = WindowManager.LayoutParams.TYPE_APPLICATION_PANEL;
        dialogLp.flags = WindowManager.LayoutParams.FLAG_DIM_BEHIND;
        dialogLp.dimAmount = 0.5f;
        FakeRoot dialogRoot = new FakeRoot(
                new FakeView(0xFF00FFFF, 600, 600, View.VISIBLE),
                dialogLp,
                new Rect(240, 780, 840, 1380));

        // Deliberately supply media AFTER base to verify layerRank puts TYPE_APPLICATION_MEDIA (1001) behind base (1).
        SdWindowSession.mockClients = new Object[]{
            new FakeClient(baseRoot),
            new FakeClient(mediaRoot),
            new FakeClient(dialogRoot),
        };
        SdWindowHost.hw = true; // Exercises HWUI -> software-canvas automatic fallback on host JVM.
        SdCoverSnapshot.Frame frame = SdCoverSnapshot.capture();
        require(frame != null, "Expected non-null cover snapshot");
        require(frame.width == 540 && frame.height == 1080,
                "Unexpected cover size: " + frame.width + "x" + frame.height);
        require("software-canvas".equals(frame.source), "Expected software-canvas fallback on host JVM: " + frame.source);

        // Top-left (outside dialog): dimmed red (~0xFF800000), NOT green media layer!
        int topLeft = frame.pixels[20 * frame.width + 20];
        int r = (topLeft >>> 16) & 0xFF, g = (topLeft >>> 8) & 0xFF, b = topLeft & 0xFF;
        require(r >= 115 && r <= 140 && g == 0 && b == 0,
                String.format("Expected dimmed red outside dialog, got 0x%08X", topLeft));

        // Center (inside dialog [240..840, 780..1380] -> [120..420, 390..690]): pure cyan 0xFF00FFFF.
        int center = frame.pixels[540 * frame.width + 270];
        require(center == 0xFF00FFFF, String.format("Expected cyan dialog center, got 0x%08X", center));

        // 4. FLAG_SECURE window must suppress snapshot completely.
        WindowManager.LayoutParams secureLp = new WindowManager.LayoutParams();
        secureLp.type = WindowManager.LayoutParams.TYPE_APPLICATION;
        secureLp.flags = WindowManager.LayoutParams.FLAG_SECURE;
        FakeRoot secureRoot = new FakeRoot(
                new FakeView(0xFFFFFFFF, 1080, 2160, View.VISIBLE),
                secureLp,
                new Rect(0, 0, 1080, 2160));
        SdWindowSession.mockClients = new Object[]{new FakeClient(baseRoot), new FakeClient(secureRoot)};
        require(SdCoverSnapshot.capture() == null, "FLAG_SECURE window must suppress Cover snapshot");

        System.out.println("COVER_SNAPSHOT=PASS|size=540x1080|z_order=true|dim=true|secure_skip=true|fallback=true");
    }
}
''',
}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', required=True, type=Path)
    parser.add_argument('--classes', required=True, type=Path, action='append')
    args = parser.parse_args()

    repo = Path(__file__).resolve().parents[3]
    with tempfile.TemporaryDirectory(prefix='saildroid-cover-snapshot-') as tmp:
        root = Path(tmp)
        src_dir = root / 'src'
        out_dir = root / 'out'
        src_dir.mkdir()
        out_dir.mkdir()

        sources = [repo / 'scripts/device/SdCoverSnapshot.java']
        for rel, code in SHIMS.items():
            target = src_dir / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(code.lstrip('\n'), encoding='utf-8')
            sources.append(target)

        subprocess.run([
            'javac', '--release', '8', '-nowarn', '-encoding', 'UTF-8',
            '-cp', str(args.framework),
            '-d', str(out_dir),
            *map(str, sources),
        ], check=True)
        run = subprocess.run(
            ['java', '-cp', os.pathsep.join([str(out_dir), str(args.framework)]), 'CoverSnapshotProbe'],
            capture_output=True,
            text=True,
            check=True,
        )
        assert 'COVER_SNAPSHOT=PASS|' in run.stdout, run.stdout
        assert 'SDCOVER=skipped|reason=secure-window' in run.stderr, run.stderr
        print(run.stdout.strip())


if __name__ == '__main__':
    main()
