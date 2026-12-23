import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.drawable.Drawable;
import android.os.Looper;
import android.view.DisplayListCanvas;
import android.view.RenderNode;
import android.view.SurfaceView;
import android.view.TextureView;
import android.view.ThreadedRenderer;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import java.lang.ref.SoftReference;
import java.lang.ref.WeakReference;
import java.lang.reflect.Field;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.IdentityHashMap;

/**
 * One app-owned render-tree snapshot per foreground-to-background transition.
 * Nothing runs on the steady-state draw path and no screen/compositor is read.
 */
final class SdCoverSnapshot {
    private static final int backdropColor = 0xff101820;
    private static volatile Class<?> cachedClientClass;
    private static volatile Field cachedAncestorField;
    private static volatile Class<?> cachedViewRootClass;
    private static volatile Field cachedViewField;
    private static volatile Field cachedAttrsField;
    private static volatile Field cachedWinFrameField;
    private static volatile Field cachedSurfaceViewHaveFrameField;
    private static volatile boolean surfaceViewFieldChecked;
    private static volatile Field cachedTextureViewSurfaceField;
    private static volatile boolean textureViewFieldChecked;
    private static Paint cachedDimPaint;
    private static Paint cachedFilterPaint;
    private static Paint cachedSolidPaint;
    private static SoftReference<int[]> cachedPixels;
    private static volatile boolean lastCaptureSecure;

    static boolean wasLastCaptureSecure() {
        return lastCaptureSecure;
    }

    private static final int SUBSURFACE_STRIDE = 9;
    private static final int SUBSURFACE_KIND_COLOR = 1;
    private static final int SUBSURFACE_KIND_CPU = 2;
    private static final int SUBSURFACE_KIND_EGL = 3;

    private static final Comparator<Layer> LAYER_COMPARATOR = new Comparator<Layer>() {
        @Override
        public int compare(Layer a, Layer b) {
            if (a.z > 0 && b.z > 0 && a.z != b.z) return Integer.compare(a.z, b.z);
            int rank = Integer.compare(layerRank(a.attributes.type), layerRank(b.attributes.type));
            if (rank != 0) return rank;
            int type = Integer.compare(a.attributes.type, b.attributes.type);
            return type != 0 ? type : Integer.compare(a.order, b.order);
        }
    };

    private static final Comparator<CompositeItem> COMPOSITE_COMPARATOR = new Comparator<CompositeItem>() {
        @Override
        public int compare(CompositeItem a, CompositeItem b) {
            int cmp = Integer.compare(a.z, b.z);
            if (cmp != 0) return cmp;
            return Integer.compare(a.order, b.order);
        }
    };

    private static final Comparator<View> CHILD_Z_COMPARATOR = new Comparator<View>() {
        @Override
        public int compare(View a, View b) {
            return Float.compare(a.getZ(), b.getZ());
        }
    };

    private static Paint dimPaint() {
        Paint paint = cachedDimPaint;
        if (paint == null) {
            paint = new Paint();
            paint.setColor(Color.BLACK);
            cachedDimPaint = paint;
        }
        return paint;
    }

    private static Paint filterPaint() {
        Paint paint = cachedFilterPaint;
        if (paint == null) {
            paint = new Paint(Paint.FILTER_BITMAP_FLAG);
            cachedFilterPaint = paint;
        }
        paint.setAlpha(255);
        return paint;
    }

    private static Paint solidPaint() {
        Paint paint = cachedSolidPaint;
        if (paint == null) {
            paint = new Paint();
            cachedSolidPaint = paint;
        }
        return paint;
    }

    private static int[] acquirePixelBuffer(int length) {
        SoftReference<int[]> ref = cachedPixels;
        int[] buffer = ref != null ? ref.get() : null;
        if (buffer == null || buffer.length != length) {
            buffer = new int[length];
            cachedPixels = new SoftReference<int[]>(buffer);
        }
        return buffer;
    }

    static final class Frame {
        final int[] pixels;
        final int width;
        final int height;
        final String source;

        Frame(int[] pixels, int width, int height, String source) {
            this.pixels = pixels;
            this.width = width;
            this.height = height;
            this.source = source;
        }
    }

    private static final class Layer {
        final View view;
        final WindowManager.LayoutParams attributes;
        final Rect frame;
        final int order;
        int z;

        Layer(View view, WindowManager.LayoutParams attributes, Rect frame, int order, int z) {
            this.view = view;
            this.attributes = attributes;
            this.frame = frame;
            this.order = order;
            this.z = z;
        }
    }

    private static final class Subsurface {
        final int id;
        final int left;
        final int top;
        final int width;
        final int height;
        final int z;
        final int kind;
        final int colorArgb;
        final boolean opaque;

        Subsurface(int id, int left, int top, int width, int height, int z,
                   int kind, int colorArgb, boolean opaque) {
            this.id = id;
            this.left = left;
            this.top = top;
            this.width = width;
            this.height = height;
            this.z = z;
            this.kind = kind;
            this.colorArgb = colorArgb;
            this.opaque = opaque;
        }
    }

    private static final class CompositeItem {
        final Layer window;
        final Subsurface subsurface;
        final int z;
        final int order;

        CompositeItem(Layer window, int order) {
            this.window = window;
            this.subsurface = null;
            this.z = window.z;
            this.order = order;
        }

        CompositeItem(Subsurface subsurface, int order) {
            this.window = null;
            this.subsurface = subsurface;
            this.z = subsurface.z;
            this.order = order;
        }
    }

    private static int layerRank(int type) {
        switch (type) {
            case WindowManager.LayoutParams.TYPE_APPLICATION_MEDIA:
                return 0;
            case WindowManager.LayoutParams.TYPE_APPLICATION_MEDIA_OVERLAY:
                return 1;
            case WindowManager.LayoutParams.TYPE_BASE_APPLICATION:
                return 2;
            case WindowManager.LayoutParams.TYPE_APPLICATION:
                return 3;
            default:
                return 4;
        }
    }

    private static Field field(Class<?> type, String name) throws NoSuchFieldException {
        for (Class<?> current = type; current != null; current = current.getSuperclass()) {
            try {
                Field found = current.getDeclaredField(name);
                found.setAccessible(true);
                return found;
            } catch (NoSuchFieldException ignored) {
            }
        }
        throw new NoSuchFieldException(type.getName() + "." + name);
    }

    private static Object root(Object client) throws ReflectiveOperationException {
        Class<?> clientClass = client.getClass();
        Field ancestor = cachedAncestorField;
        if (ancestor == null || cachedClientClass != clientClass) {
            try {
                ancestor = field(clientClass, "mViewAncestor");
            } catch (NoSuchFieldException ignored) {
                try {
                    ancestor = field(clientClass, "this$0");
                } catch (NoSuchFieldException missing) {
                    return null;
                }
            }
            cachedClientClass = clientClass;
            cachedAncestorField = ancestor;
        }
        Object holder = ancestor.get(client);
        return holder instanceof WeakReference ? ((WeakReference<?>) holder).get() : holder;
    }

    private static void ensureRootFields(Class<?> rootClass) throws NoSuchFieldException {
        if (cachedViewRootClass == rootClass && cachedViewField != null
                && cachedAttrsField != null && cachedWinFrameField != null) {
            return;
        }
        Field viewField = field(rootClass, "mView");
        Field attrsField = field(rootClass, "mWindowAttributes");
        Field frameField = field(rootClass, "mWinFrame");
        cachedViewField = viewField;
        cachedAttrsField = attrsField;
        cachedWinFrameField = frameField;
        cachedViewRootClass = rootClass;
    }

    private static boolean hasNonBackdropContent(int[] pixels) {
        int step = Math.max(1, pixels.length / 2048);
        for (int i = 0; i < pixels.length; i += step) {
            int p = pixels[i];
            if (p != backdropColor && p != 0) {
                return true;
            }
        }
        return false;
    }

    /**
     * Compute a floating/non-relayout window's top-left position in cover canvas
     * coordinates (displayW x coverDisplayH).
     *
     * Note: DecorView draws in window-frame coordinates (0, 0)..(frame.width(), frame.height());
     * ViewRootImpl / ThreadedRenderer only apply +surfaceInsets when targeting an expanded
     * producer Surface buffer. Subtracting surfaceInsets here would shift Material dialogs
     * up and left by their shadow inset (63-126px).
     */
    private static void computeLayerOrigin(Layer layer, int displayW, int displayH,
                                           int coverDisplayH, int[] outXY) {
        int fw = Math.max(1, layer.frame.width());
        int fh = Math.max(1, layer.frame.height());
        int vw = layer.view.getWidth() > 0 ? layer.view.getWidth() : fw;
        int vh = layer.view.getHeight() > 0 ? layer.view.getHeight() : fh;
        int left = layer.frame.left;
        if (fw < displayW) {
            boolean centeredH = Math.abs((layer.frame.left + layer.frame.right) - displayW) <= 4
                    || (layer.attributes.gravity & android.view.Gravity.HORIZONTAL_GRAVITY_MASK)
                            == android.view.Gravity.CENTER_HORIZONTAL;
            if (centeredH) {
                left = Math.max(0, (displayW - vw) / 2);
            } else {
                left = Math.max(0, Math.min(displayW - vw, left));
            }
        }
        int top = layer.frame.top;
        if (coverDisplayH < displayH && displayH > 0) {
            int centerY = Math.round((layer.frame.top + fh * 0.5f) * (coverDisplayH / (float) displayH));
            top = Math.max(0, Math.min(coverDisplayH - vh, centerY - vh / 2));
        } else if (fh < coverDisplayH) {
            top = Math.max(0, Math.min(coverDisplayH - vh, top));
        }
        outXY[0] = left;
        outXY[1] = top;
    }

    private static int[] captureHardware(ArrayList<Layer> layers, int displayW, int displayH,
                                         int coverDisplayH, int width, int height, boolean transparent) {
        RenderNode composition = null;
        Bitmap hardware = null;
        Bitmap cpu = null;
        try {
            composition = RenderNode.create("SailDroid background cover", null);
            composition.setLeftTopRightBottom(0, 0, width, height);
            DisplayListCanvas canvas = composition.start(width, height);
            boolean validNodes = true;
            try {
                if (!transparent) canvas.drawColor(backdropColor);
                canvas.scale(width / (float) displayW, height / (float) coverDisplayH);
                Paint dim = dimPaint();
                int[] origin = new int[2];
                for (Layer layer : layers) {
                    if ((layer.attributes.flags & WindowManager.LayoutParams.FLAG_DIM_BEHIND) != 0
                            && layer.attributes.dimAmount > 0f) {
                        dim.setAlpha(Math.round(255f * Math.max(0f, Math.min(1f, layer.attributes.dimAmount))));
                        canvas.drawRect(0, 0, displayW, coverDisplayH, dim);
                    }
                    int save = canvas.save();
                    boolean fullscreen = layer.frame.top == 0 && layer.frame.height() >= coverDisplayH;
                    if (fullscreen) {
                        canvas.translate(layer.frame.left, layer.frame.top);
                    } else {
                        computeLayerOrigin(layer, displayW, displayH, coverDisplayH, origin);
                        canvas.translate(origin[0], origin[1]);
                    }
                    RenderNode node = layer.view.updateDisplayListIfDirty();
                    if (node != null && node.isValid()) {
                        canvas.drawRenderNode(node);
                    } else {
                        validNodes = false;
                    }
                    canvas.restoreToCount(save);
                }
            } finally {
                composition.end(canvas);
            }
            if (!validNodes) {
                return null;
            }
            hardware = ThreadedRenderer.createHardwareBitmap(composition, width, height);
            if (hardware == null) {
                return null;
            }
            cpu = hardware.copy(Bitmap.Config.ARGB_8888, false);
            if (cpu == null) {
                return null;
            }
            int[] pixels = acquirePixelBuffer(width * height);
            cpu.getPixels(pixels, 0, width, 0, 0, width, height);
            return pixels;
        } catch (Throwable failure) {
            System.err.println("SDCOVER=hwui_fallback|type=" + failure.getClass().getName()
                    + "|reason=" + failure.getMessage());
            return null;
        } finally {
            if (cpu != null) cpu.recycle();
            if (hardware != null) hardware.recycle();
            if (composition != null) composition.discardDisplayList();
        }
    }

    private static int coverDisplayHeight(int displayW, int displayH) {
        if (displayW > 0 && displayH > 0 && (long) displayH * 5L > (long) displayW * 8L) {
            return Math.max(1, (displayW * 8) / 5);
        }
        return displayH;
    }

    private static boolean drawSingleLayerHardwareFallback(Canvas targetCanvas, Layer layer,
                                                           int displayW, int displayH,
                                                           int coverDisplayH, int coverW, int coverH) {
        if (!SdWindowHost.hardware()) return false;
        RenderNode composition = null;
        Bitmap hardware = null;
        Bitmap cpu = null;
        try {
            int hwW = displayW >= 512 ? 512 : Math.max(64, (displayW / 64) * 64);
            int hwH = Math.max(64, (Math.round(coverDisplayH * (hwW / (float) displayW)) / 64) * 64);
            RenderNode node = layer.view.updateDisplayListIfDirty();
            if (node == null || !node.isValid()) return false;
            composition = RenderNode.create("SailDroid layer cover", null);
            composition.setLeftTopRightBottom(0, 0, hwW, hwH);
            DisplayListCanvas dl = composition.start(hwW, hwH);
            try {
                dl.scale(hwW / (float) displayW, hwH / (float) coverDisplayH);
                boolean fullscreen = layer.frame.top == 0 && layer.frame.height() >= coverDisplayH;
                if (fullscreen) {
                    dl.translate(layer.frame.left, layer.frame.top);
                } else {
                    int[] origin = new int[2];
                    computeLayerOrigin(layer, displayW, displayH, coverDisplayH, origin);
                    dl.translate(origin[0], origin[1]);
                }
                dl.drawRenderNode(node);
            } finally {
                composition.end(dl);
            }
            hardware = ThreadedRenderer.createHardwareBitmap(composition, hwW, hwH);
            if (hardware == null) return false;
            cpu = hardware.copy(Bitmap.Config.ARGB_8888, false);
            if (cpu == null) return false;
            Rect src = new Rect(0, 0, hwW, hwH);
            Rect dst = new Rect(0, 0, displayW, coverDisplayH);
            targetCanvas.drawBitmap(cpu, src, dst, null);
            return true;
        } catch (Throwable ignored) {
            return false;
        } finally {
            if (cpu != null) cpu.recycle();
            if (hardware != null) hardware.recycle();
            if (composition != null) composition.discardDisplayList();
        }
    }

    private static final class TextureCapture {
        final Bitmap bitmap;
        final int origW;
        final int origH;

        TextureCapture(Bitmap bitmap, int origW, int origH) {
            this.bitmap = bitmap;
            this.origW = origW;
            this.origH = origH;
        }
    }

    private static final class MediaRelayoutGuard {
        final ArrayList<SurfaceView> surfaceViews = new ArrayList<SurfaceView>();
        final ArrayList<TextureView> textureViews = new ArrayList<TextureView>();
        final ArrayList<Object> savedTextureSurfaces = new ArrayList<Object>();

        void restore() {
            Field svField = surfaceViewHaveFrameField();
            if (svField != null) {
                for (int i = 0; i < surfaceViews.size(); i++) {
                    try { svField.setBoolean(surfaceViews.get(i), true); } catch (Throwable ignored) {}
                }
            }
            Field tvField = textureViewSurfaceField();
            if (tvField != null) {
                for (int i = 0; i < textureViews.size(); i++) {
                    try { tvField.set(textureViews.get(i), savedTextureSurfaces.get(i)); } catch (Throwable ignored) {}
                }
            }
        }
    }

    private static Field surfaceViewHaveFrameField() {
        if (!surfaceViewFieldChecked) {
            try {
                cachedSurfaceViewHaveFrameField = field(SurfaceView.class, "mHaveFrame");
            } catch (Throwable ignored) {
                cachedSurfaceViewHaveFrameField = null;
            }
            surfaceViewFieldChecked = true;
        }
        return cachedSurfaceViewHaveFrameField;
    }

    private static Field textureViewSurfaceField() {
        if (!textureViewFieldChecked) {
            try {
                cachedTextureViewSurfaceField = field(TextureView.class, "mSurface");
            } catch (Throwable ignored) {
                cachedTextureViewSurfaceField = null;
            }
            textureViewFieldChecked = true;
        }
        return cachedTextureViewSurfaceField;
    }

    private static void collectMediaRelayoutGuard(View view, MediaRelayoutGuard guard) {
        if (view == null) return;
        if (view instanceof SurfaceView) {
            Field svField = surfaceViewHaveFrameField();
            if (svField != null) {
                try {
                    if (svField.getBoolean(view)) {
                        svField.setBoolean(view, false);
                        guard.surfaceViews.add((SurfaceView) view);
                    }
                } catch (Throwable ignored) {
                }
            }
            return;
        }
        if (view instanceof TextureView) {
            Field tvField = textureViewSurfaceField();
            if (tvField != null) {
                try {
                    Object saved = tvField.get(view);
                    if (saved != null) {
                        tvField.set(view, null);
                        guard.textureViews.add((TextureView) view);
                        guard.savedTextureSurfaces.add(saved);
                    }
                } catch (Throwable ignored) {
                }
            }
            return;
        }
        if (view instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) view;
            int count = vg.getChildCount();
            for (int i = 0; i < count; i++) {
                collectMediaRelayoutGuard(vg.getChildAt(i), guard);
            }
        }
    }

    private static boolean hasOpaquePixelSample(Bitmap bitmap) {
        int bw = bitmap.getWidth();
        int bh = bitmap.getHeight();
        if (bw < 1 || bh < 1) return false;
        int stepY = Math.max(1, bh / 16);
        int stepX = Math.max(1, bw / 16);
        for (int y = 0; y < bh; y += stepY) {
            for (int x = 0; x < bw; x += stepX) {
                if ((bitmap.getPixel(x, y) & 0xff000000) != 0) return true;
            }
        }
        return false;
    }

    private static boolean collectTextureViews(View view, float scaleX, float scaleY,
                                               IdentityHashMap<View, TextureCapture> bitmaps,
                                               IdentityHashMap<View, Boolean> ancestors) {
        if (view == null || view.getVisibility() != View.VISIBLE) return false;
        if (view instanceof TextureView) {
            TextureView tv = (TextureView) view;
            int vw = tv.getWidth();
            int vh = tv.getHeight();
            if (!tv.isAvailable() || vw < 16 || vh < 16) return false;
            int capW = Math.max(1, Math.min(540, Math.min(vw, Math.round(vw * scaleX))));
            int capH = Math.max(1, Math.min(540, Math.min(vh, Math.round(vh * scaleY))));
            Bitmap bmp = null;
            try {
                bmp = tv.getBitmap(capW, capH);
            } catch (Throwable ignored) {
            }
            if (bmp == null) return false;
            if (!hasOpaquePixelSample(bmp)) {
                bmp.recycle();
                return false;
            }
            bitmaps.put(view, new TextureCapture(bmp, vw, vh));
            ancestors.put(view, Boolean.TRUE);
            return true;
        }
        if (view instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) view;
            int count = vg.getChildCount();
            boolean found = false;
            for (int i = 0; i < count; i++) {
                if (collectTextureViews(vg.getChildAt(i), scaleX, scaleY, bitmaps, ancestors)) {
                    found = true;
                }
            }
            if (found) {
                ancestors.put(view, Boolean.TRUE);
            }
            return found;
        }
        return false;
    }

    private static void drawViewTree(Canvas canvas, View view,
                                     IdentityHashMap<View, TextureCapture> textureBitmaps,
                                     IdentityHashMap<View, Boolean> textureAncestors) {
        if (textureBitmaps == null || textureBitmaps.isEmpty() || !textureAncestors.containsKey(view)) {
            view.draw(canvas);
            return;
        }
        TextureCapture cap = textureBitmaps.get(view);
        if (cap != null) {
            int vw = view.getWidth();
            int vh = view.getHeight();
            if (vw > 0 && vh > 0) {
                int save = canvas.save();
                canvas.clipRect(0, 0, vw, vh);
                if (vw != cap.origW || vh != cap.origH) {
                    canvas.translate((vw - cap.origW) * 0.5f, (vh - cap.origH) * 0.5f);
                }
                if (view instanceof TextureView) {
                    try {
                        Matrix m = ((TextureView) view).getTransform(null);
                        if (m != null && !m.isIdentity()) {
                            canvas.concat(m);
                        }
                    } catch (Throwable ignored) {
                    }
                }
                Paint p = filterPaint();
                float alpha = view.getAlpha();
                p.setAlpha(Math.round(255f * Math.max(0f, Math.min(1f, alpha))));
                canvas.drawBitmap(cap.bitmap, null, new Rect(0, 0, cap.origW, cap.origH), p);
                canvas.restoreToCount(save);
            }
            return;
        }
        if (!(view instanceof ViewGroup)) {
            view.draw(canvas);
            return;
        }
        ViewGroup vg = (ViewGroup) view;
        int vw = vg.getWidth();
        int vh = vg.getHeight();
        Drawable bg = vg.getBackground();
        if (bg != null) {
            int save = canvas.save();
            bg.setBounds(0, 0, vw, vh);
            bg.draw(canvas);
            canvas.restoreToCount(save);
        }
        int sx = vg.getScrollX();
        int sy = vg.getScrollY();
        int clipSave = canvas.save();
        if (vg.getClipToPadding()) {
            canvas.clipRect(sx + vg.getPaddingLeft(), sy + vg.getPaddingTop(),
                    sx + vw - vg.getPaddingRight(), sy + vh - vg.getPaddingBottom());
        }
        canvas.translate(-sx, -sy);
        int childCount = vg.getChildCount();
        ArrayList<View> children = new ArrayList<View>(childCount);
        for (int i = 0; i < childCount; i++) {
            View child = vg.getChildAt(i);
            if (child != null && child.getVisibility() == View.VISIBLE) {
                children.add(child);
            }
        }
        Collections.sort(children, CHILD_Z_COMPARATOR);
        boolean clipChildren = vg.getClipChildren();
        for (int i = 0; i < children.size(); i++) {
            View child = children.get(i);
            int cw = child.getWidth();
            int ch = child.getHeight();
            if (cw <= 0 || ch <= 0) continue;
            float childAlpha = child.getAlpha();
            if (childAlpha <= 0f) continue;
            int childSave = canvas.save();
            canvas.translate(child.getLeft(), child.getTop());
            Matrix childMatrix = child.getMatrix();
            if (childMatrix != null && !childMatrix.isIdentity()) {
                canvas.concat(childMatrix);
            }
            if (clipChildren) {
                canvas.clipRect(0, 0, cw, ch);
            }
            if (childAlpha < 1f && !(child instanceof TextureView)) {
                canvas.saveLayerAlpha(0, 0, cw, ch, Math.round(255f * childAlpha));
            }
            drawViewTree(canvas, child, textureBitmaps, textureAncestors);
            canvas.restoreToCount(childSave);
        }
        canvas.restoreToCount(clipSave);
        Drawable fg = vg.getForeground();
        if (fg != null) {
            int save = canvas.save();
            fg.setBounds(0, 0, vw, vh);
            fg.draw(canvas);
            canvas.restoreToCount(save);
        }
    }

    private static int[] captureSoftware(ArrayList<Layer> layers,
                                         ArrayList<Subsurface> subsurfaces,
                                         IdentityHashMap<View, TextureCapture> textureBitmaps,
                                         IdentityHashMap<View, Boolean> textureAncestors,
                                         int displayW, int displayH,
                                         int coverDisplayH, int width, int height,
                                         int[] outSurfaceViewCount,
                                         boolean transparent) {
        Bitmap bitmap = null;
        try {
            bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
            bitmap.setDensity(0);
            Canvas canvas = new Canvas(bitmap);
            if (!transparent) canvas.drawColor(backdropColor);
            float scaleX = width / (float) displayW;
            float scaleY = height / (float) coverDisplayH;
            canvas.scale(scaleX, scaleY);

            ArrayList<CompositeItem> items = new ArrayList<CompositeItem>(layers.size() + subsurfaces.size());
            int order = 0;
            for (int i = 0; i < subsurfaces.size(); i++) {
                items.add(new CompositeItem(subsurfaces.get(i), order++));
            }
            for (int i = 0; i < layers.size(); i++) {
                items.add(new CompositeItem(layers.get(i), order++));
            }
            Collections.sort(items, COMPOSITE_COMPARATOR);

            int baseWindowZ = layers.isEmpty() ? Integer.MAX_VALUE : layers.get(0).z;
            Paint dim = dimPaint();
            int[] origin = new int[2];
            int[] dims = new int[2];
            boolean drewSubsurface = false;
            int capturedSurfaceViews = 0;

            for (int i = 0; i < items.size(); i++) {
                CompositeItem item = items.get(i);
                if (item.subsurface != null) {
                    Subsurface sub = item.subsurface;
                    int subTop = sub.top;
                    if (sub.z > baseWindowZ && coverDisplayH < displayH && displayH > 0 && sub.height < coverDisplayH) {
                        int centerY = Math.round((sub.top + sub.height * 0.5f) * (coverDisplayH / (float) displayH));
                        subTop = Math.max(0, Math.min(coverDisplayH - sub.height, centerY - sub.height / 2));
                    }
                    if (sub.left + sub.width <= 0 || sub.left >= displayW
                            || subTop + sub.height <= 0 || subTop >= coverDisplayH) {
                        continue;
                    }
                    if (sub.kind == SUBSURFACE_KIND_COLOR) {
                        Paint solid = solidPaint();
                        solid.setColor(sub.colorArgb);
                        canvas.drawRect(sub.left, subTop, sub.left + sub.width, subTop + sub.height, solid);
                        drewSubsurface = true;
                    } else if (sub.kind == SUBSURFACE_KIND_CPU || sub.kind == SUBSURFACE_KIND_EGL) {
                        int maxW = Math.max(1, Math.min(540, Math.max(64, Math.round(sub.width * scaleX))));
                        int maxH = Math.max(1, Math.min(540, Math.max(64, Math.round(sub.height * scaleY))));
                        dims[0] = 0;
                        dims[1] = 0;
                        int[] subPx = SdWindowHost.captureCoverLayer(sub.id, maxW, maxH, dims);
                        if (subPx != null && dims[0] > 0 && dims[1] > 0 && subPx.length >= dims[0] * dims[1]) {
                            Bitmap subBmp = Bitmap.createBitmap(subPx, dims[0], dims[1], Bitmap.Config.ARGB_8888);
                            try {
                                Rect dst = new Rect(sub.left, subTop, sub.left + sub.width, subTop + sub.height);
                                canvas.drawBitmap(subBmp, null, dst, filterPaint());
                                drewSubsurface = true;
                                capturedSurfaceViews++;
                            } finally {
                                subBmp.recycle();
                            }
                        }
                    }
                    continue;
                }

                Layer layer = item.window;
                if ((layer.attributes.flags & WindowManager.LayoutParams.FLAG_DIM_BEHIND) != 0
                        && layer.attributes.dimAmount > 0f) {
                    dim.setAlpha(Math.round(255f * Math.max(0f, Math.min(1f, layer.attributes.dimAmount))));
                    canvas.drawRect(0, 0, displayW, coverDisplayH, dim);
                }
                // Isolate windows drawn above a SurfaceView in an offscreen layer so
                // SurfaceView.draw()'s PorterDuff.Mode.CLEAR hole punches only through
                // the window itself and lets the composited SurfaceView frame shine through.
                int save = drewSubsurface
                        ? canvas.saveLayer(0, 0, displayW, coverDisplayH, null)
                        : canvas.save();
                boolean layerDrawn = false;
                try {
                    View view = layer.view;
                    boolean relayout = coverDisplayH < displayH
                            && layer.frame.top == 0
                            && layer.frame.height() > coverDisplayH
                            && view.getHeight() > coverDisplayH;
                    if (relayout) {
                        int origL = view.getLeft();
                        int origT = view.getTop();
                        int origR = view.getRight();
                        int origB = view.getBottom();
                        int origW = origR - origL;
                        int origH = origB - origT;
                        canvas.translate(layer.frame.left, layer.frame.top);
                        boolean didRelayout = false;
                        MediaRelayoutGuard guard = new MediaRelayoutGuard();
                        try {
                            if (origW > 0 && origH > coverDisplayH) {
                                collectMediaRelayoutGuard(view, guard);
                                view.measure(
                                        View.MeasureSpec.makeMeasureSpec(origW, View.MeasureSpec.EXACTLY),
                                        View.MeasureSpec.makeMeasureSpec(coverDisplayH, View.MeasureSpec.EXACTLY));
                                view.layout(origL, origT, origL + origW, origT + coverDisplayH);
                                didRelayout = true;
                            }
                            drawViewTree(canvas, view, textureBitmaps, textureAncestors);
                            layerDrawn = true;
                        } finally {
                            if (didRelayout) {
                                try {
                                    view.measure(
                                            View.MeasureSpec.makeMeasureSpec(origW, View.MeasureSpec.EXACTLY),
                                            View.MeasureSpec.makeMeasureSpec(origH, View.MeasureSpec.EXACTLY));
                                    view.layout(origL, origT, origR, origB);
                                } catch (Throwable ignored) {
                                }
                            }
                            guard.restore();
                        }
                    } else {
                        computeLayerOrigin(layer, displayW, displayH, coverDisplayH, origin);
                        canvas.translate(origin[0], origin[1]);
                        drawViewTree(canvas, view, textureBitmaps, textureAncestors);
                        layerDrawn = true;
                    }
                } catch (RuntimeException swUnsupported) {
                    canvas.restoreToCount(save);
                    save = drewSubsurface
                            ? canvas.saveLayer(0, 0, displayW, coverDisplayH, null)
                            : canvas.save();
                    if (drawSingleLayerHardwareFallback(canvas, layer, displayW, displayH, coverDisplayH, width, height)) {
                        layerDrawn = true;
                    } else {
                        throw swUnsupported;
                    }
                } finally {
                    canvas.restoreToCount(save);
                }
                if (!layerDrawn) return null;
            }
            if (outSurfaceViewCount != null && outSurfaceViewCount.length > 0) {
                outSurfaceViewCount[0] = capturedSurfaceViews;
            }
            int[] pixels = acquirePixelBuffer(width * height);
            bitmap.getPixels(pixels, 0, width, 0, 0, width, height);
            return pixels;
        } catch (Throwable failure) {
            System.err.println("SDCOVER=software_failed|type=" + failure.getClass().getName()
                    + "|reason=" + failure.getMessage());
            return null;
        } finally {
            if (bitmap != null) bitmap.recycle();
        }
    }

    static Frame capture() {
        return capture(false);
    }

    static Frame capture(boolean transparent) {
        if (Looper.myLooper() != Looper.getMainLooper()) {
            throw new IllegalStateException("Cover capture requires the UI thread");
        }
        lastCaptureSecure = false;
        long started = android.os.SystemClock.uptimeMillis();
        try {
            Class<?> wvCls = Class.forName("SdWebViewProvider");
            wvCls.getMethod("prepareCoverSnapshots").invoke(null);
        } catch (Throwable ignored) {}
        IdentityHashMap<View, TextureCapture> textureBitmaps = new IdentityHashMap<View, TextureCapture>();
        IdentityHashMap<View, Boolean> textureAncestors = new IdentityHashMap<View, Boolean>();
        try {
            ArrayList<Layer> layers = new ArrayList<Layer>();
            for (Object client : SdWindowSession.coverWindowClients()) {
                Object root = root(client);
                if (root == null) continue;
                ensureRootFields(root.getClass());
                View view = (View) cachedViewField.get(root);
                if (view == null || view.getVisibility() != View.VISIBLE
                        || view.getWidth() < 16 || view.getHeight() < 16) {
                    continue;
                }
                WindowManager.LayoutParams attributes =
                        (WindowManager.LayoutParams) cachedAttrsField.get(root);
                if ((attributes.flags & WindowManager.LayoutParams.FLAG_SECURE) != 0) {
                    lastCaptureSecure = true;
                    System.err.println("SDCOVER=skipped|reason=secure-window");
                    return null;
                }
                Rect frame = new Rect((Rect) cachedWinFrameField.get(root));
                if (frame.width() < 16 || frame.height() < 16) {
                    continue;
                }
                int z = SdWindowSession.coverWindowZ(client);
                layers.add(new Layer(view, attributes, frame, layers.size(), z));
            }

            ArrayList<Subsurface> subsurfaces = new ArrayList<Subsurface>();
            boolean hasMediaSubsurface = false;
            int[] rawSubs = SdWindowHost.coverSubsurfaces();
            if (rawSubs != null && rawSubs.length >= SUBSURFACE_STRIDE) {
                for (int i = 0; i + SUBSURFACE_STRIDE <= rawSubs.length; i += SUBSURFACE_STRIDE) {
                    int kind = rawSubs[i + 6];
                    Subsurface sub = new Subsurface(
                            rawSubs[i], rawSubs[i + 1], rawSubs[i + 2],
                            rawSubs[i + 3], rawSubs[i + 4], rawSubs[i + 5],
                            kind, rawSubs[i + 7], rawSubs[i + 8] != 0);
                    subsurfaces.add(sub);
                    if (kind == SUBSURFACE_KIND_CPU || kind == SUBSURFACE_KIND_EGL) {
                        hasMediaSubsurface = true;
                    }
                }
            }

            if (layers.isEmpty() && !hasMediaSubsurface) {
                return null;
            }
            Collections.sort(layers, LAYER_COMPARATOR);
            for (int i = 0; i < layers.size(); i++) {
                Layer l = layers.get(i);
                if (l.z <= 0) {
                    l.z = (i + 1) * 10000;
                }
            }

            final int displayW = Math.max(1, SdDisplayShim.WIDTH);
            final int displayH = Math.max(1, SdDisplayShim.HEIGHT);
            final int coverDisplayH = coverDisplayHeight(displayW, displayH);
            final int width = Math.min(540, displayW);
            final int height = Math.max(1, Math.round(coverDisplayH * (width / (float) displayW)));

            float scaleX = width / (float) displayW;
            float scaleY = height / (float) coverDisplayH;
            for (int i = 0; i < layers.size(); i++) {
                collectTextureViews(layers.get(i).view, scaleX, scaleY, textureBitmaps, textureAncestors);
            }

            // Prefer linear CPU Canvas draw first so Adreno gralloc UBWC/stride alignment
            // and cross-ThreadedRenderer RenderNode replay cannot scramble the cover image.
            // Fall back to HWUI RenderNode capture only when a View contains HARDWARE bitmaps
            // and no SurfaceView/TextureView media layers were composited.
            String source = "software-canvas";
            int outWidth = width;
            int outHeight = height;
            int[] svCount = new int[1];
            int[] pixels = captureSoftware(layers, subsurfaces, textureBitmaps, textureAncestors,
                    displayW, displayH, coverDisplayH, width, height, svCount, transparent);
            if (!hasMediaSubsurface && textureBitmaps.isEmpty()
                    && (pixels == null || !hasNonBackdropContent(pixels)) && SdWindowHost.hardware()) {
                int hwW = displayW >= 512 ? 512 : Math.max(64, (displayW / 64) * 64);
                int hwH = Math.max(64, (Math.round(coverDisplayH * (hwW / (float) displayW)) / 64) * 64);
                int[] fallback = captureHardware(layers, displayW, displayH, coverDisplayH, hwW, hwH, transparent);
                if (fallback != null && (pixels == null || hasNonBackdropContent(fallback))) {
                    pixels = fallback;
                    outWidth = hwW;
                    outHeight = hwH;
                    source = "hwui-rendernode";
                }
            }
            if (pixels == null) {
                return null;
            }
            if (svCount[0] > 0 && !textureBitmaps.isEmpty()) {
                source = "software-canvas+surfaceview+textureview";
            } else if (svCount[0] > 0) {
                source = "software-canvas+surfaceview";
            } else if (!textureBitmaps.isEmpty()) {
                source = "software-canvas+textureview";
            }
            System.err.println("SDCOVER=snapshot|source=" + source + "|width=" + outWidth
                    + "|height=" + outHeight + "|windows=" + layers.size()
                    + "|surfaceviews=" + svCount[0] + "|textureviews=" + textureBitmaps.size()
                    + "|elapsed_ms=" + (android.os.SystemClock.uptimeMillis() - started));
            return new Frame(pixels, outWidth, outHeight, source);
        } catch (ReflectiveOperationException | RuntimeException failure) {
            System.err.println("SDCOVER=failed|type=" + failure.getClass().getName()
                    + "|reason=" + failure.getMessage());
            return null;
        } finally {
            for (TextureCapture cap : textureBitmaps.values()) {
                if (cap != null && cap.bitmap != null) {
                    try { cap.bitmap.recycle(); } catch (Throwable ignored) {}
                }
            }
            SdWindowHost.coverCaptureEnd();
        }
    }

    static Frame compositeOver(Frame base, Frame overlay) {
        if (base == null) return overlay;
        if (overlay == null) return base;
        if (base.pixels == null || overlay.pixels == null || base.width < 1 || base.height < 1
                || overlay.width < 1 || overlay.height < 1) {
            return overlay.pixels != null ? overlay : base;
        }
        int bw = base.width, bh = base.height;
        int ow = overlay.width, oh = overlay.height;
        int[] out = new int[bw * bh];
        for (int y = 0; y < bh; y++) {
            int sy = (oh == bh) ? y : (int) ((long) y * oh / bh);
            int bRow = y * bw;
            int oRow = sy * ow;
            for (int x = 0; x < bw; x++) {
                int sx = (ow == bw) ? x : (int) ((long) x * ow / bw);
                int src = overlay.pixels[oRow + sx];
                int sa = (src >>> 24) & 0xff;
                if (sa == 0) {
                    out[bRow + x] = base.pixels[bRow + x];
                } else if (sa == 255) {
                    out[bRow + x] = src;
                } else {
                    int dst = base.pixels[bRow + x];
                    int ia = 255 - sa;
                    int r = (((src >>> 16) & 0xff) * sa + ((dst >>> 16) & 0xff) * ia + 127) / 255;
                    int g = (((src >>> 8) & 0xff) * sa + ((dst >>> 8) & 0xff) * ia + 127) / 255;
                    int b = ((src & 0xff) * sa + (dst & 0xff) * ia + 127) / 255;
                    int a = sa + ((((dst >>> 24) & 0xff) * ia + 127) / 255);
                    out[bRow + x] = (a << 24) | (r << 16) | (g << 8) | b;
                }
            }
        }
        return new Frame(out, bw, bh, "composite-embedded");
    }

    private SdCoverSnapshot() {}
}
