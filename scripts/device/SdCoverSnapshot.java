import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.os.Looper;
import android.view.DisplayListCanvas;
import android.view.RenderNode;
import android.view.ThreadedRenderer;
import android.view.View;
import android.view.WindowManager;
import java.lang.ref.WeakReference;
import java.lang.reflect.Field;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;

/**
 * One app-owned render-tree snapshot per foreground-to-background transition.
 * Nothing runs on the steady-state draw path and no screen/compositor is read.
 */
final class SdCoverSnapshot {
    private static final int backdropColor = 0xff101820;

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

        Layer(View view, WindowManager.LayoutParams attributes, Rect frame, int order) {
            this.view = view;
            this.attributes = attributes;
            this.frame = frame;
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
        Object viewRoot = null;
        try {
            Object holder = field(client.getClass(), "mViewAncestor").get(client);
            viewRoot = holder instanceof WeakReference ? ((WeakReference<?>) holder).get() : holder;
        } catch (NoSuchFieldException ignored) {
        }
        if (viewRoot == null) {
            try {
                viewRoot = field(client.getClass(), "this$0").get(client);
            } catch (NoSuchFieldException ignored) {
            }
        }
        return viewRoot;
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

    private static int[] captureHardware(ArrayList<Layer> layers, int displayW, int displayH, int width, int height) {
        RenderNode composition = null;
        Bitmap hardware = null;
        Bitmap cpu = null;
        try {
            composition = RenderNode.create("SailDroid background cover", null);
            composition.setLeftTopRightBottom(0, 0, width, height);
            DisplayListCanvas canvas = composition.start(width, height);
            boolean validNodes = true;
            try {
                canvas.drawColor(backdropColor);
                canvas.scale(width / (float) displayW, height / (float) displayH);
                Paint dim = new Paint();
                dim.setColor(Color.BLACK);
                for (Layer layer : layers) {
                    if ((layer.attributes.flags & WindowManager.LayoutParams.FLAG_DIM_BEHIND) != 0
                            && layer.attributes.dimAmount > 0f) {
                        dim.setAlpha(Math.round(255f * Math.max(0f, Math.min(1f, layer.attributes.dimAmount))));
                        canvas.drawRect(0, 0, displayW, displayH, dim);
                    }
                    int save = canvas.save();
                    canvas.translate(
                            layer.frame.left - layer.attributes.surfaceInsets.left,
                            layer.frame.top - layer.attributes.surfaceInsets.top);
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
            int[] pixels = new int[width * height];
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

    private static int[] captureSoftware(ArrayList<Layer> layers, int displayW, int displayH, int width, int height) {
        Bitmap bitmap = null;
        try {
            bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
            bitmap.setDensity(0);
            Canvas canvas = new Canvas(bitmap);
            canvas.drawColor(backdropColor);
            canvas.scale(width / (float) displayW, height / (float) displayH);
            Paint dim = new Paint();
            dim.setColor(Color.BLACK);
            for (Layer layer : layers) {
                if ((layer.attributes.flags & WindowManager.LayoutParams.FLAG_DIM_BEHIND) != 0
                        && layer.attributes.dimAmount > 0f) {
                    dim.setAlpha(Math.round(255f * Math.max(0f, Math.min(1f, layer.attributes.dimAmount))));
                    canvas.drawRect(0, 0, displayW, displayH, dim);
                }
                int save = canvas.save();
                canvas.translate(
                        layer.frame.left - layer.attributes.surfaceInsets.left,
                        layer.frame.top - layer.attributes.surfaceInsets.top);
                layer.view.draw(canvas);
                canvas.restoreToCount(save);
            }
            int[] pixels = new int[width * height];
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
        if (Looper.myLooper() != Looper.getMainLooper()) {
            throw new IllegalStateException("Cover capture requires the UI thread");
        }
        long started = android.os.SystemClock.uptimeMillis();
        try {
            ArrayList<Layer> layers = new ArrayList<Layer>();
            for (Object client : SdWindowSession.windowClients()) {
                Object root = root(client);
                if (root == null) continue;
                View view = (View) field(root.getClass(), "mView").get(root);
                if (view == null || view.getVisibility() != View.VISIBLE
                        || view.getWidth() < 1 || view.getHeight() < 1) {
                    continue;
                }
                WindowManager.LayoutParams attributes =
                        (WindowManager.LayoutParams) field(root.getClass(), "mWindowAttributes").get(root);
                if ((attributes.flags & WindowManager.LayoutParams.FLAG_SECURE) != 0) {
                    System.err.println("SDCOVER=skipped|reason=secure-window");
                    return null;
                }
                Rect frame = new Rect((Rect) field(root.getClass(), "mWinFrame").get(root));
                layers.add(new Layer(view, attributes, frame, layers.size()));
            }
            if (layers.isEmpty()) {
                return null;
            }
            Collections.sort(layers, new Comparator<Layer>() {
                @Override
                public int compare(Layer a, Layer b) {
                    int rank = Integer.compare(layerRank(a.attributes.type), layerRank(b.attributes.type));
                    if (rank != 0) return rank;
                    int type = Integer.compare(a.attributes.type, b.attributes.type);
                    return type != 0 ? type : Integer.compare(a.order, b.order);
                }
            });
            final int displayW = Math.max(1, SdDisplayShim.WIDTH);
            final int displayH = Math.max(1, SdDisplayShim.HEIGHT);
            final int width = Math.min(540, displayW);
            final int height = Math.max(1, Math.round(displayH * (width / (float) displayW)));
            String source = "hwui-rendernode";
            int[] pixels = SdWindowHost.hardware()
                    ? captureHardware(layers, displayW, displayH, width, height)
                    : null;
            if (pixels == null || !hasNonBackdropContent(pixels)) {
                int[] fallback = captureSoftware(layers, displayW, displayH, width, height);
                if (fallback != null && (pixels == null || hasNonBackdropContent(fallback))) {
                    pixels = fallback;
                    source = "software-canvas";
                }
            }
            if (pixels == null) {
                return null;
            }
            System.err.println("SDCOVER=snapshot|source=" + source + "|width=" + width
                    + "|height=" + height + "|windows=" + layers.size()
                    + "|elapsed_ms=" + (android.os.SystemClock.uptimeMillis() - started));
            return new Frame(pixels, width, height, source);
        } catch (ReflectiveOperationException | RuntimeException failure) {
            System.err.println("SDCOVER=failed|type=" + failure.getClass().getName()
                    + "|reason=" + failure.getMessage());
            return null;
        }
    }

    private SdCoverSnapshot() {}
}
