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
import android.graphics.Matrix;
import android.graphics.drawable.Drawable;
public class View {
    public static final int VISIBLE = 0;
    public static final int INVISIBLE = 4;
    public static final int GONE = 8;
    private float alpha = 1f;
    private float z = 0f;
    private Drawable bg, fg;
    private int left, top, right, bottom;
    public View(android.content.Context c) {}
    public int getVisibility() { return VISIBLE; }
    public int getWidth() { return right - left; }
    public int getHeight() { return bottom - top; }
    public int getLeft() { return left; }
    public int getTop() { return top; }
    public int getRight() { return right; }
    public int getBottom() { return bottom; }
    public float getAlpha() { return alpha; }
    public void setAlpha(float a) { alpha = a; }
    public float getZ() { return z; }
    public void setZ(float v) { z = v; }
    public Matrix getMatrix() { return new Matrix(); }
    public Drawable getBackground() { return bg; }
    public void setBackground(Drawable d) { bg = d; }
    public Drawable getForeground() { return fg; }
    public void setForeground(Drawable d) { fg = d; }
    public int getScrollX() { return 0; }
    public int getScrollY() { return 0; }
    public int getPaddingLeft() { return 0; }
    public int getPaddingTop() { return 0; }
    public int getPaddingRight() { return 0; }
    public int getPaddingBottom() { return 0; }
    public void measure(int widthMeasureSpec, int heightMeasureSpec) {}
    public void layout(int l, int t, int r, int b) { left = l; top = t; right = r; bottom = b; }
    public static class MeasureSpec {
        public static final int EXACTLY = 1 << 30;
        public static int makeMeasureSpec(int size, int mode) { return (size & ~(3 << 30)) | mode; }
        public static int getSize(int measureSpec) { return measureSpec & ~(3 << 30); }
    }
    public RenderNode updateDisplayListIfDirty() { return null; }
    public void draw(Canvas canvas) {}
}
''',
    'android/view/ViewGroup.java': r'''
package android.view;
import java.util.ArrayList;
public class ViewGroup extends View {
    private final ArrayList<View> children = new ArrayList<View>();
    public ViewGroup(android.content.Context c) { super(c); }
    public void addView(View v) { children.add(v); }
    public int getChildCount() { return children.size(); }
    public View getChildAt(int i) { return children.get(i); }
    public boolean getClipChildren() { return true; }
    public boolean getClipToPadding() { return false; }
}
''',
    'android/view/SurfaceView.java': r'''
package android.view;
public class SurfaceView extends View {
    public boolean mHaveFrame = true;
    public int updateCalls = 0;
    public SurfaceView(android.content.Context c) { super(c); }
    @Override public void layout(int l, int t, int r, int b) {
        super.layout(l, t, r, b);
        if (mHaveFrame) updateCalls++;
    }
}
''',
    'android/view/TextureView.java': r'''
package android.view;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Matrix;
public class TextureView extends View {
    public Object mSurface = new Object();
    public int sizeChangedCalls = 0;
    private boolean available;
    private int fillColor;
    public TextureView(android.content.Context c) { super(c); }
    public void setFakeFrame(boolean avail, int argb) { available = avail; fillColor = argb; }
    public boolean isAvailable() { return available; }
    public Matrix getTransform(Matrix m) { return m != null ? m : new Matrix(); }
    public Bitmap getBitmap(int w, int h) {
        if (!available) return null;
        int[] px = new int[w * h];
        java.util.Arrays.fill(px, fillColor);
        return Bitmap.createBitmap(px, w, h, Bitmap.Config.ARGB_8888);
    }
    @Override public void layout(int l, int t, int r, int b) {
        int oldW = getWidth(), oldH = getHeight();
        super.layout(l, t, r, b);
        if ((getWidth() != oldW || getHeight() != oldH) && mSurface != null) sizeChangedCalls++;
    }
    @Override public void draw(Canvas canvas) { /* software Canvas no-op, matching Android TextureView */ }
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
    public static Bitmap createBitmap(int[] colors, int w, int h, Config c) {
        Bitmap b = new Bitmap(w, h);
        System.arraycopy(colors, 0, b.store, 0, Math.min(colors.length, b.store.length));
        return b;
    }
    public int getWidth() { return width; }
    public int getHeight() { return height; }
    public int getPixel(int x, int y) { return store[y * width + x]; }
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
    'android/graphics/Matrix.java': r'''
package android.graphics;
public class Matrix {
    public boolean isIdentity() { return true; }
}
''',
    'android/graphics/Paint.java': r'''
package android.graphics;
public class Paint {
    public static final int FILTER_BITMAP_FLAG = 2;
    public int color = 0xFF000000;
    public Paint() {}
    public Paint(int flags) {}
    public void setColor(int c) { color = c; }
    public void setAlpha(int a) { color = ((a & 0xFF) << 24) | (color & 0x00FFFFFF); }
}
''',
    'android/graphics/Canvas.java': r'''
package android.graphics;
public class Canvas {
    private Bitmap target;
    private float sx = 1f, sy = 1f, tx = 0f, ty = 0f;
    private final float[][] stack = new float[32][4];
    private final Bitmap[] layerTargets = new Bitmap[32];
    private final boolean[] isLayer = new boolean[32];
    private int depth = 0;
    public Canvas() { target = null; }
    public Canvas(Bitmap b) { target = b; }
    public void drawColor(int c) {
        if (target == null) return;
        java.util.Arrays.fill(target.store, c);
    }
    public void drawColor(int c, PorterDuff.Mode mode) {
        if (target == null) return;
        if (mode == PorterDuff.Mode.CLEAR) {
            java.util.Arrays.fill(target.store, 0);
        } else {
            java.util.Arrays.fill(target.store, c);
        }
    }
    public void scale(float x, float y) { sx *= x; sy *= y; }
    public void translate(float dx, float dy) { tx += dx * sx; ty += dy * sy; }
    public void concat(Matrix m) {}
    public boolean clipRect(int l, int t, int r, int b) { return true; }
    public int save() {
        stack[depth][0] = sx; stack[depth][1] = sy; stack[depth][2] = tx; stack[depth][3] = ty;
        layerTargets[depth] = target;
        isLayer[depth] = false;
        return depth++;
    }
    public int saveLayer(float l, float t, float r, float b, Paint p) {
        stack[depth][0] = sx; stack[depth][1] = sy; stack[depth][2] = tx; stack[depth][3] = ty;
        layerTargets[depth] = target;
        isLayer[depth] = true;
        if (target != null) {
            target = Bitmap.createBitmap(target.width, target.height, Bitmap.Config.ARGB_8888);
        }
        return depth++;
    }
    public int saveLayerAlpha(float l, float t, float r, float b, int alpha) {
        return saveLayer(l, t, r, b, null);
    }
    public void restoreToCount(int count) {
        while (depth > count) {
            depth--;
            Bitmap prev = layerTargets[depth];
            if (isLayer[depth] && prev != null && target != null) {
                for (int i = 0; i < prev.store.length; i++) {
                    prev.store[i] = blend(prev.store[i], target.store[i]);
                }
            }
            target = prev;
            sx = stack[depth][0]; sy = stack[depth][1]; tx = stack[depth][2]; ty = stack[depth][3];
        }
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
    public void drawBitmap(Bitmap b, Rect src, Rect dst, Paint p) {
        if (target == null || b == null || dst == null) return;
        int x0 = Math.max(0, Math.round(tx + dst.left * sx));
        int y0 = Math.max(0, Math.round(ty + dst.top * sy));
        int x1 = Math.min(target.width, Math.round(tx + dst.right * sx));
        int y1 = Math.min(target.height, Math.round(ty + dst.bottom * sy));
        int dw = Math.max(1, x1 - x0), dh = Math.max(1, y1 - y0);
        for (int y = y0; y < y1; y++) {
            int sy0 = Math.min(b.height - 1, ((y - y0) * b.height) / dh);
            for (int x = x0; x < x1; x++) {
                int sx0 = Math.min(b.width - 1, ((x - x0) * b.width) / dw);
                target.store[y * target.width + x] = blend(target.store[y * target.width + x], b.store[sy0 * b.width + sx0]);
            }
        }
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
    public static int[] mockSubsurfaces = null;
    public static java.util.HashMap<Integer, int[]> mockLayerPixels = new java.util.HashMap<Integer, int[]>();
    public static java.util.HashMap<Integer, int[]> mockLayerDims = new java.util.HashMap<Integer, int[]>();
    public static boolean captureEndCalled = false;
    public static boolean hardware() { return hw; }
    static int[] coverSubsurfaces() { return mockSubsurfaces; }
    static int[] captureCoverLayer(int id, int maxW, int maxH, int[] outDims) {
        int[] px = mockLayerPixels.get(id);
        int[] d = mockLayerDims.get(id);
        if (px == null || d == null) return null;
        outDims[0] = d[0];
        outDims[1] = d[1];
        return px;
    }
    static void coverCaptureEnd() { captureEndCalled = true; }
}
''',
    'SdWindowSession.java': r'''
public final class SdWindowSession {
    public static Object[] mockClients = new Object[0];
    public static java.util.IdentityHashMap<Object, Integer> mockZ = new java.util.IdentityHashMap<Object, Integer>();
    static Object[] windowClients() { return mockClients; }
    static Object[] coverWindowClients() { return mockClients; }
    static int coverWindowZ(Object client) {
        Integer v = mockZ.get(client);
        return v != null ? v.intValue() : 0;
    }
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
        private int w, h;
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
        @Override public void layout(int l, int t, int r, int b) {
            super.layout(l, t, r, b);
            this.w = r - l;
            this.h = b - t;
        }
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
        require(frame.width == 540 && frame.height == 864,
                "Unexpected cover size: " + frame.width + "x" + frame.height);
        require(baseRoot.mView.getHeight() == 2160, "Root view height must be restored after Cover relayout");
        require("software-canvas".equals(frame.source), "Expected software-canvas fallback on host JVM: " + frame.source);

        // Top-left (outside dialog): dimmed red (~0xFF800000), NOT green media layer!
        int topLeft = frame.pixels[20 * frame.width + 20];
        int r = (topLeft >>> 16) & 0xFF, g = (topLeft >>> 8) & 0xFF, b = topLeft & 0xFF;
        require(r >= 115 && r <= 140 && g == 0 && b == 0,
                String.format("Expected dimmed red outside dialog, got 0x%08X", topLeft));

        // Center (inside proportionally centered dialog): pure cyan 0xFF00FFFF.
        int center = frame.pixels[432 * frame.width + 270];
        require(center == 0xFF00FFFF, String.format("Expected cyan dialog center, got 0x%08X", center));

        // 3b. Material AlertDialog on tall 20:9 screen (1080x2400) with 96px shadow surfaceInsets
        // must remain horizontally & vertically centered in the 5:8 Cover card (540x864),
        // never shifted up-left by surfaceInsets.
        SdDisplayShim.WIDTH = 1080;
        SdDisplayShim.HEIGHT = 2400;
        FakeRoot tallBase = new FakeRoot(
                new FakeView(0xFF0000FF, 1080, 2400, View.VISIBLE),
                baseLp,
                new Rect(0, 0, 1080, 2400));
        WindowManager.LayoutParams installDlgLp = new WindowManager.LayoutParams();
        installDlgLp.type = WindowManager.LayoutParams.TYPE_APPLICATION;
        installDlgLp.flags = WindowManager.LayoutParams.FLAG_DIM_BEHIND;
        installDlgLp.dimAmount = 0.5f;
        installDlgLp.gravity = android.view.Gravity.CENTER;
        installDlgLp.surfaceInsets.set(96, 96, 96, 96);
        // Centered 880x500 dialog on 1080x2400 -> frame (100, 950, 980, 1450)
        // Scaled 0.5x into 540x864 -> X=[50, 490), Y=[307, 557), exact symmetric margins 50px L/R and 307px T/B.
        FakeRoot installDlg = new FakeRoot(
                new FakeView(0xFFFFFF00, 880, 500, View.VISIBLE),
                installDlgLp,
                new Rect(100, 950, 980, 1450));
        SdWindowSession.mockClients = new Object[]{new FakeClient(tallBase), new FakeClient(installDlg)};
        SdCoverSnapshot.Frame dlgFrame = SdCoverSnapshot.capture();
        require(dlgFrame != null && dlgFrame.width == 540 && dlgFrame.height == 864,
                "Expected 540x864 cover frame for tall display");
        int minX = dlgFrame.width, maxX = -1, minY = dlgFrame.height, maxY = -1;
        for (int y = 0; y < dlgFrame.height; y++) {
            for (int x = 0; x < dlgFrame.width; x++) {
                if (dlgFrame.pixels[y * dlgFrame.width + x] == 0xFFFFFF00) {
                    if (x < minX) minX = x;
                    if (x > maxX) maxX = x;
                    if (y < minY) minY = y;
                    if (y > maxY) maxY = y;
                }
            }
        }
        int leftMargin = minX;
        int rightMargin = (dlgFrame.width - 1) - maxX;
        int topMargin = minY;
        int bottomMargin = (dlgFrame.height - 1) - maxY;
        require(Math.abs(leftMargin - rightMargin) <= 2 && Math.abs(leftMargin - 50) <= 2,
                "Dialog not horizontally centered in Cover: left=" + leftMargin + " right=" + rightMargin);
        require(Math.abs(topMargin - bottomMargin) <= 2,
                "Dialog not vertically centered in Cover: top=" + topMargin + " bottom=" + bottomMargin);
        SdDisplayShim.HEIGHT = 2160;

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

        // 5. Landscape game SurfaceView (like Golden Spatula 2160x1080) behind DecorView punching CLEAR hole
        //    plus an Android HUD overlay on top of the hole.
        SdDisplayShim.WIDTH = 2160;
        SdDisplayShim.HEIGHT = 1080;
        View gameDecor = new View(null) {
            @Override public int getWidth() { return 2160; }
            @Override public int getHeight() { return 1080; }
            @Override public void draw(Canvas canvas) {
                // Simulates SurfaceView.draw() punching PorterDuff.Mode.CLEAR hole,
                // then an Android floating HUD badge drawn in top-left corner.
                canvas.drawColor(0, android.graphics.PorterDuff.Mode.CLEAR);
                Paint hud = new Paint();
                hud.setColor(0xFFFF0000);
                canvas.drawRect(0, 0, 200, 200, hud);
            }
        };
        FakeClient gameClient = new FakeClient(new FakeRoot(gameDecor, baseLp, new Rect(0, 0, 2160, 1080)));
        SdWindowSession.mockClients = new Object[]{gameClient};
        SdWindowSession.mockZ.clear();
        SdWindowSession.mockZ.put(gameClient, 10000);
        // Subsurface 3 = black background (z=8000, kind=1), Subsurface 2 = green game EGL SurfaceView (z=9998, kind=3)
        SdWindowHost.mockSubsurfaces = new int[]{
            3, 0, 0, 2160, 1080, 8000, 1, 0xFF000000, 1,
            2, 0, 0, 2160, 1080, 9998, 3, 0, 1,
        };
        int[] gamePx = new int[540 * 270];
        java.util.Arrays.fill(gamePx, 0xFF11CC44);
        SdWindowHost.mockLayerPixels.put(2, gamePx);
        SdWindowHost.mockLayerDims.put(2, new int[]{540, 270});
        SdWindowHost.captureEndCalled = false;
        SdCoverSnapshot.Frame gameFrame = SdCoverSnapshot.capture();
        require(gameFrame != null && gameFrame.width == 540 && gameFrame.height == 270,
                "Expected 540x270 landscape game cover");
        require("software-canvas+surfaceview".equals(gameFrame.source), "Unexpected source: " + gameFrame.source);
        require(SdWindowHost.captureEndCalled, "coverCaptureEnd must be called");
        require(gameFrame.pixels[135 * 540 + 270] == 0xFF11CC44,
                String.format("Expected green SurfaceView game pixel, got 0x%08X", gameFrame.pixels[135 * 540 + 270]));
        require(gameFrame.pixels[10 * 540 + 10] == 0xFFFF0000,
                String.format("Expected red HUD overlay above SurfaceView, got 0x%08X", gameFrame.pixels[10 * 540 + 10]));

        // 6. Portrait video player (like Bilibili) with 5:8 proportional relayout (540x864),
        //    SurfaceView callback suppression (0 updateSurface calls!), comments below, and setZOrderOnTop PiP.
        SdDisplayShim.WIDTH = 1080;
        SdDisplayShim.HEIGHT = 2160;
        final android.view.SurfaceView videoSv = new android.view.SurfaceView(null);
        videoSv.layout(0, 0, 1080, 608);
        videoSv.updateCalls = 0;
        android.view.ViewGroup videoDecor = new android.view.ViewGroup(null) {
            @Override public void layout(int l, int t, int r, int b) {
                super.layout(l, t, r, b);
                videoSv.layout(0, 0, r - l, Math.min(608, b - t));
            }
            @Override public void draw(Canvas canvas) {
                // Hole at top (transparent), white comment feed in bottom half, green bottom input bar.
                Paint comments = new Paint();
                comments.setColor(0xFFEEEEEE);
                canvas.drawRect(0, 608, getWidth(), getHeight() - 120, comments);
                Paint bar = new Paint();
                bar.setColor(0xFF33AA55);
                canvas.drawRect(0, getHeight() - 120, getWidth(), getHeight(), bar);
            }
        };
        videoDecor.addView(videoSv);
        videoDecor.layout(0, 0, 1080, 2160);
        videoSv.updateCalls = 0;
        FakeClient videoClient = new FakeClient(new FakeRoot(videoDecor, baseLp, new Rect(0, 0, 1080, 2160)));
        SdWindowSession.mockClients = new Object[]{videoClient};
        SdWindowSession.mockZ.clear();
        SdWindowSession.mockZ.put(videoClient, 10000);
        SdWindowHost.mockSubsurfaces = new int[]{
            4, 0, 0, 1080, 608, 9998, 2, 0, 1,
            5, 700, 1600, 300, 300, 10001, 2, 0, 1,
        };
        int[] vidPx = new int[540 * 304];
        java.util.Arrays.fill(vidPx, 0xFF2266EE);
        int[] pipPx = new int[150 * 150];
        java.util.Arrays.fill(pipPx, 0xFFFFFF00);
        SdWindowHost.mockLayerPixels.put(4, vidPx);
        SdWindowHost.mockLayerDims.put(4, new int[]{540, 304});
        SdWindowHost.mockLayerPixels.put(5, pipPx);
        SdWindowHost.mockLayerDims.put(5, new int[]{150, 150});
        SdCoverSnapshot.Frame vidFrame = SdCoverSnapshot.capture();
        require(vidFrame != null && vidFrame.width == 540 && vidFrame.height == 864,
                "Expected 540x864 5:8 relayout portrait video cover");
        require(videoDecor.getHeight() == 2160, "DecorView height must be restored after 5:8 Cover relayout");
        require(videoSv.mHaveFrame && videoSv.updateCalls == 0,
                "SurfaceView updateSurface must be suppressed during temporary 5:8 relayout: calls=" + videoSv.updateCalls);
        require(vidFrame.pixels[100 * 540 + 270] == 0xFF2266EE,
                String.format("Expected blue video SurfaceView in top half, got 0x%08X", vidFrame.pixels[100 * 540 + 270]));
        require(vidFrame.pixels[500 * 540 + 100] == 0xFFEEEEEE,
                String.format("Expected white comments below video, got 0x%08X", vidFrame.pixels[500 * 540 + 100]));
        require(vidFrame.pixels[830 * 540 + 100] == 0xFF33AA55,
                String.format("Expected green bottom bar re-laid out at bottom of 5:8 Cover, got 0x%08X", vidFrame.pixels[830 * 540 + 100]));
        // PiP proportionally shifted into 1728 height: centerY=round(1750*0.8)=1400 -> top=1250 -> 540x864 y=[625..775]
        require(vidFrame.pixels[700 * 540 + 425] == 0xFFFFFF00,
                String.format("Expected yellow ZOrderOnTop PiP inside 5:8 Cover, got 0x%08X", vidFrame.pixels[700 * 540 + 425]));

        // 7. TextureView video player with 5:8 proportional relayout + callback suppression + cyan overlay controls on top.
        SdWindowHost.mockSubsurfaces = null;
        SdWindowHost.mockLayerPixels.clear();
        SdWindowHost.mockLayerDims.clear();
        final android.view.TextureView tv = new android.view.TextureView(null);
        tv.layout(0, 0, 1080, 2160);
        tv.setFakeFrame(true, 0xFFDD22BB);
        final FakeView overlayBtn = new FakeView(0xFF00CCFF, 200, 200, View.VISIBLE);
        overlayBtn.layout(800, 1900, 1000, 2100);
        android.view.ViewGroup tvRoot = new android.view.ViewGroup(null) {
            @Override public void layout(int l, int t, int r, int b) {
                super.layout(l, t, r, b);
                int h = b - t;
                tv.layout(0, 0, r - l, h);
                overlayBtn.layout(800, h - 260, 1000, h - 60);
            }
        };
        tvRoot.addView(tv);
        tvRoot.addView(overlayBtn);
        tvRoot.layout(0, 0, 1080, 2160);
        tv.sizeChangedCalls = 0;
        FakeClient tvClient = new FakeClient(new FakeRoot(tvRoot, baseLp, new Rect(0, 0, 1080, 2160)));
        SdWindowSession.mockClients = new Object[]{tvClient};
        SdWindowSession.mockZ.clear();
        SdCoverSnapshot.Frame tvFrame = SdCoverSnapshot.capture();
        require(tvFrame != null && tvFrame.width == 540 && tvFrame.height == 864,
                "Expected 540x864 5:8 relayout TextureView cover");
        require("software-canvas+textureview".equals(tvFrame.source), "Unexpected TextureView source: " + tvFrame.source);
        require(tv.mSurface != null && tv.sizeChangedCalls == 0,
                "TextureView onSizeChanged must be suppressed during temporary 5:8 relayout: calls=" + tv.sizeChangedCalls);
        require(tvFrame.pixels[200 * 540 + 200] == 0xFFDD22BB,
                String.format("Expected magenta TextureView video pixel, got 0x%08X", tvFrame.pixels[200 * 540 + 200]));
        // Overlay button re-laid out to y=[1468..1668] -> in 540x864 y=[734..834], x=[400..500]
        require(tvFrame.pixels[780 * 540 + 450] == 0xFF00CCFF,
                String.format("Expected cyan overlay button re-laid out ON TOP of TextureView, got 0x%08X", tvFrame.pixels[780 * 540 + 450]));

        System.out.println("COVER_SNAPSHOT=PASS|size=540x864|z_order=true|dim=true|secure_skip=true|fallback=true|surfaceview=true|textureview=true|relayout_5_8=true");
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
