package org.saildroid.manager;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.ColorFilter;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.util.Locale;

/**
 * Material Design 3 visual system, reusable widgets, and crisp vector icons
 * shared across SailDroid Management Center v2.
 */
final class ManagerTheme {
    // Material Design 3 Light Baseline Tokens (Google Blue seed #0B57D0)
    static final int SURFACE_BG = 0xfff8f9fa;
    static final int SURFACE_CARD = 0xffffffff;
    static final int SURFACE_LOW = 0xfff1f3f4;
    static final int OUTLINE_VARIANT = 0xffe0e3e7;
    static final int OUTLINE = 0xffc4c7c5;
    static final int PRIMARY = 0xff0b57d0;
    static final int PRIMARY_PRESSED = 0xff0842a0;
    static final int ON_PRIMARY = 0xffffffff;
    static final int PRIMARY_CONTAINER = 0xffd3e3fd;
    static final int ON_PRIMARY_CONTAINER = 0xff041e49;
    static final int SECONDARY_CONTAINER = 0xffe8f0fe;
    static final int SECONDARY_PRESSED = 0xffd2e3fc;
    static final int ON_SECONDARY_CONTAINER = 0xff174ea6;
    static final int ON_SURFACE = 0xff1f1f1f;
    static final int ON_SURFACE_VARIANT = 0xff5f6368;
    static final int PRESS_LIGHT = 0xffeef2f6;

    // Semantic status pills
    static final int OK_BG = 0xffe6f4ea;
    static final int OK_FG = 0xff137333;
    static final int WARN_BG = 0xfffef7e0;
    static final int WARN_FG = 0xffb06000;
    static final int ERR_BG = 0xfffce8e6;
    static final int ERR_FG = 0xffc5221f;
    static final int INFO_BG = 0xffe8f0fe;
    static final int INFO_FG = 0xff0b57d0;
    static final int TEAL_BG = 0xffe4f7fb;
    static final int TEAL_FG = 0xff006c7a;
    static final int NEUTRAL_BG = 0xfff1f3f4;
    static final int NEUTRAL_FG = 0xff444746;

    // Vector icon IDs
    static final int ICON_APPS = 1;
    static final int ICON_INSTALL = 2;
    static final int ICON_ENGINE = 3;
    static final int ICON_DIAG = 4;
    static final int ICON_BACK = 5;
    static final int ICON_FOLDER = 7;
    static final int ICON_APK = 8;
    static final int ICON_CHEVRON = 9;

    private ManagerTheme() {}

    static int dp(Context ctx, int value) {
        return Math.round(value * ctx.getResources().getDisplayMetrics().density);
    }

    static GradientDrawable roundedBg(Context ctx, int fillColor, int radiusDp, int strokeColor, int strokeDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fillColor);
        d.setCornerRadius(dp(ctx, radiusDp));
        if (strokeDp > 0 && strokeColor != 0) {
            d.setStroke(Math.max(1, dp(ctx, strokeDp)), strokeColor);
        }
        return d;
    }

    static Drawable stateBg(Context ctx, int normalColor, int pressedColor, int radiusDp,
                            int strokeColor, int strokeDp) {
        StateListDrawable sld = new StateListDrawable();
        sld.addState(new int[]{android.R.attr.state_pressed},
                roundedBg(ctx, pressedColor, radiusDp, strokeColor, strokeDp));
        sld.addState(new int[0], roundedBg(ctx, normalColor, radiusDp, strokeColor, strokeDp));
        return sld;
    }

    static TextView label(Context ctx, String text, float sp, int color, boolean bold) {
        TextView tv = new TextView(ctx);
        tv.setText(text == null ? "" : text);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        tv.setTextColor(color);
        if (bold) tv.setTypeface(Typeface.DEFAULT_BOLD);
        return tv;
    }

    static LinearLayout card(Context ctx) {
        LinearLayout c = new LinearLayout(ctx);
        c.setOrientation(LinearLayout.VERTICAL);
        c.setBackground(roundedBg(ctx, SURFACE_CARD, 16, OUTLINE_VARIANT, 1));
        c.setPadding(dp(ctx, 16), dp(ctx, 14), dp(ctx, 16), dp(ctx, 14));
        return c;
    }

    static LinearLayout loadingCard(Context ctx, String message) {
        LinearLayout c = card(ctx);
        c.setGravity(Gravity.CENTER_HORIZONTAL);
        c.setPadding(dp(ctx, 20), dp(ctx, 26), dp(ctx, 20), dp(ctx, 26));
        TextView tv = label(ctx, message, 14f, ON_SURFACE_VARIANT, false);
        tv.setGravity(Gravity.CENTER);
        c.addView(tv);
        return c;
    }

    static View hairline(Context ctx, int color) {
        View v = new View(ctx);
        v.setBackgroundColor(color);
        v.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(ctx, 1))));
        return v;
    }

    static void addSpaced(Context ctx, LinearLayout parent, View child, int bottomDp) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(ctx, bottomDp);
        parent.addView(child, lp);
    }

    static Button filledButton(Context ctx, String text, View.OnClickListener listener) {
        Button b = new Button(ctx);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setTextColor(ON_PRIMARY);
        b.setBackground(stateBg(ctx, PRIMARY, PRIMARY_PRESSED, 20, 0, 0));
        b.setMinHeight(dp(ctx, 40));
        b.setMinimumHeight(dp(ctx, 40));
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setPadding(dp(ctx, 14), dp(ctx, 8), dp(ctx, 14), dp(ctx, 8));
        b.setStateListAnimator(null);
        b.setOnClickListener(listener);
        return b;
    }

    static Button tonalButton(Context ctx, String text, View.OnClickListener listener) {
        Button b = new Button(ctx);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setTextColor(ON_SECONDARY_CONTAINER);
        b.setBackground(stateBg(ctx, SECONDARY_CONTAINER, SECONDARY_PRESSED, 20, 0, 0));
        b.setMinHeight(dp(ctx, 40));
        b.setMinimumHeight(dp(ctx, 40));
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setPadding(dp(ctx, 14), dp(ctx, 8), dp(ctx, 14), dp(ctx, 8));
        b.setStateListAnimator(null);
        b.setOnClickListener(listener);
        return b;
    }

    static Button outlinedButton(Context ctx, String text, View.OnClickListener listener) {
        Button b = new Button(ctx);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setTextColor(ON_SURFACE);
        b.setBackground(stateBg(ctx, SURFACE_CARD, PRESS_LIGHT, 20, OUTLINE, 1));
        b.setMinHeight(dp(ctx, 40));
        b.setMinimumHeight(dp(ctx, 40));
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setPadding(dp(ctx, 14), dp(ctx, 8), dp(ctx, 14), dp(ctx, 8));
        b.setStateListAnimator(null);
        b.setOnClickListener(listener);
        return b;
    }

    static Button disabledButton(Context ctx, String text) {
        Button b = new Button(ctx);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        b.setTextColor(ON_SURFACE_VARIANT);
        b.setBackground(roundedBg(ctx, SURFACE_LOW, 20, OUTLINE_VARIANT, 1));
        b.setMinHeight(dp(ctx, 40));
        b.setMinimumHeight(dp(ctx, 40));
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setPadding(dp(ctx, 12), dp(ctx, 8), dp(ctx, 12), dp(ctx, 8));
        b.setStateListAnimator(null);
        b.setEnabled(false);
        return b;
    }

    static TextView filterChip(Context ctx, String text, boolean selected, boolean enabled,
                               View.OnClickListener listener) {
        TextView tv = label(ctx, text, 12.5f,
                !enabled ? OUTLINE : (selected ? ON_PRIMARY_CONTAINER : ON_SURFACE), selected);
        tv.setBackground(selected
                ? roundedBg(ctx, PRIMARY_CONTAINER, 10, 0, 0)
                : stateBg(ctx, SURFACE_CARD, PRESS_LIGHT, 10, OUTLINE_VARIANT, 1));
        tv.setPadding(dp(ctx, 12), dp(ctx, 7), dp(ctx, 12), dp(ctx, 7));
        tv.setEnabled(enabled);
        tv.setSingleLine(true);
        if (enabled && listener != null) tv.setOnClickListener(listener);
        return tv;
    }

    static void addChip(Context ctx, LinearLayout row, String text, int bgColor, int fgColor) {
        TextView tv = label(ctx, text, 11f, fgColor, true);
        tv.setBackground(roundedBg(ctx, bgColor, 8, 0, 0));
        tv.setPadding(dp(ctx, 8), dp(ctx, 3), dp(ctx, 8), dp(ctx, 3));
        tv.setSingleLine(true);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.rightMargin = dp(ctx, 6);
        row.addView(tv, lp);
    }

    static TextView semanticPill(Context ctx, String text, int level) {
        int bg = level == CompatStatusProbe.LEVEL_OK ? OK_BG
                : (level == CompatStatusProbe.LEVEL_WARN ? WARN_BG
                : (level == CompatStatusProbe.LEVEL_ERR ? ERR_BG
                : (level == -2 ? INFO_BG : NEUTRAL_BG)));
        int fg = level == CompatStatusProbe.LEVEL_OK ? OK_FG
                : (level == CompatStatusProbe.LEVEL_WARN ? WARN_FG
                : (level == CompatStatusProbe.LEVEL_ERR ? ERR_FG
                : (level == -2 ? INFO_FG : NEUTRAL_FG)));
        TextView tv = label(ctx, text, 11.5f, fg, true);
        tv.setBackground(roundedBg(ctx, bg, 10, 0, 0));
        tv.setPadding(dp(ctx, 9), dp(ctx, 4), dp(ctx, 9), dp(ctx, 4));
        tv.setSingleLine(true);
        return tv;
    }

    static View progressBar(Context ctx, float fraction, int fillColor) {
        final float clamped = Math.max(0.02f, Math.min(1f, fraction));
        LinearLayout track = new LinearLayout(ctx);
        track.setOrientation(LinearLayout.HORIZONTAL);
        track.setBackground(roundedBg(ctx, SURFACE_LOW, 5, 0, 0));
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(ctx, 8));
        track.setLayoutParams(tlp);

        View fill = new View(ctx);
        fill.setBackground(roundedBg(ctx, fillColor, 5, 0, 0));
        track.addView(fill, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, clamped));
        if (clamped < 1f) {
            View rest = new View(ctx);
            track.addView(rest, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f - clamped));
        }
        return track;
    }

    static void addMetricTile(Context ctx, LinearLayout row, String value, String caption,
                              int valueColor, boolean rightMargin, View.OnClickListener click) {
        LinearLayout tile = new LinearLayout(ctx);
        tile.setOrientation(LinearLayout.VERTICAL);
        tile.setBackground(click != null
                ? stateBg(ctx, SURFACE_CARD, PRESS_LIGHT, 14, OUTLINE_VARIANT, 1)
                : roundedBg(ctx, SURFACE_CARD, 14, OUTLINE_VARIANT, 1));
        tile.setPadding(dp(ctx, 12), dp(ctx, 11), dp(ctx, 12), dp(ctx, 11));
        if (click != null) tile.setOnClickListener(click);

        TextView v = label(ctx, value, 16.5f, valueColor, true);
        v.setSingleLine(true);
        v.setEllipsize(TextUtils.TruncateAt.END);
        tile.addView(v);

        TextView c = label(ctx, caption, 11.5f, ON_SURFACE_VARIANT, false);
        c.setSingleLine(true);
        c.setEllipsize(TextUtils.TruncateAt.END);
        c.setPadding(0, dp(ctx, 2), 0, 0);
        tile.addView(c);

        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        if (rightMargin) lp.rightMargin = dp(ctx, 8);
        row.addView(tile, lp);
    }

    static void addSubStatBox(Context ctx, LinearLayout row, String value, String caption,
                              int color, boolean rightMargin) {
        LinearLayout box = new LinearLayout(ctx);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setGravity(Gravity.CENTER_HORIZONTAL);
        box.setBackground(roundedBg(ctx, SURFACE_LOW, 12, 0, 0));
        box.setPadding(dp(ctx, 8), dp(ctx, 9), dp(ctx, 8), dp(ctx, 9));
        TextView v = label(ctx, value, 15.5f, color, true);
        v.setSingleLine(true);
        box.addView(v);
        TextView c = label(ctx, caption, 11f, ON_SURFACE_VARIANT, false);
        c.setSingleLine(true);
        c.setPadding(0, dp(ctx, 2), 0, 0);
        box.addView(c);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        if (rightMargin) lp.rightMargin = dp(ctx, 8);
        row.addView(box, lp);
    }

    static String formatMb(long mb) {
        if (mb >= 1024L) return String.format(Locale.US, "%.1f GB", mb / 1024.0);
        return mb + " MB";
    }

    static String formatBytes(long bytes) {
        if (bytes < 1024L) return bytes + " B";
        if (bytes < 1024L * 1024L) return String.format(Locale.US, "%.1f KB", bytes / 1024.0);
        if (bytes < 1024L * 1024L * 1024L) return String.format(Locale.US, "%.1f MB", bytes / (1024.0 * 1024.0));
        return String.format(Locale.US, "%.2f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    }

    static final class MaterialIconDrawable extends Drawable {
        private final int type;
        private final int color;
        private final boolean filled;
        private final int sizePx;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);

        MaterialIconDrawable(int type, int color, boolean filled, int sizePx) {
            this.type = type;
            this.color = color;
            this.filled = filled;
            this.sizePx = sizePx;
            paint.setColor(color);
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setStrokeJoin(Paint.Join.ROUND);
        }

        @Override public int getIntrinsicWidth() { return sizePx; }
        @Override public int getIntrinsicHeight() { return sizePx; }

        @Override
        public void draw(Canvas canvas) {
            Rect b = getBounds();
            float w = b.width() > 0 ? b.width() : sizePx;
            float h = b.height() > 0 ? b.height() : sizePx;
            float s = Math.min(w, h);
            float ox = b.left + (w - s) * 0.5f;
            float oy = b.top + (h - s) * 0.5f;
            float u = s / 24f;
            paint.setColor(color);
            paint.setStrokeWidth(Math.max(1.5f, 1.85f * u));

            if (type == ICON_APPS) {
                paint.setStyle(filled ? Paint.Style.FILL : Paint.Style.STROKE);
                float r = 2.0f * u;
                canvas.drawRoundRect(new RectF(ox + 3.5f * u, oy + 3.5f * u, ox + 10.5f * u, oy + 10.5f * u), r, r, paint);
                canvas.drawRoundRect(new RectF(ox + 13.5f * u, oy + 3.5f * u, ox + 20.5f * u, oy + 10.5f * u), r, r, paint);
                canvas.drawRoundRect(new RectF(ox + 3.5f * u, oy + 13.5f * u, ox + 10.5f * u, oy + 20.5f * u), r, r, paint);
                canvas.drawRoundRect(new RectF(ox + 13.5f * u, oy + 13.5f * u, ox + 20.5f * u, oy + 20.5f * u), r, r, paint);
            } else if (type == ICON_INSTALL) {
                paint.setStyle(Paint.Style.STROKE);
                canvas.drawLine(ox + 12f * u, oy + 3.5f * u, ox + 12f * u, oy + 14.5f * u, paint);
                Path arrow = new Path();
                arrow.moveTo(ox + 7.5f * u, oy + 10.5f * u);
                arrow.lineTo(ox + 12f * u, oy + 15f * u);
                arrow.lineTo(ox + 16.5f * u, oy + 10.5f * u);
                canvas.drawPath(arrow, paint);
                Path tray = new Path();
                tray.moveTo(ox + 4.5f * u, oy + 16f * u);
                tray.lineTo(ox + 4.5f * u, oy + 19f * u);
                tray.lineTo(ox + 19.5f * u, oy + 19f * u);
                tray.lineTo(ox + 19.5f * u, oy + 16f * u);
                canvas.drawPath(tray, paint);
            } else if (type == ICON_ENGINE) {
                // Stacked engine layers / container cube
                paint.setStyle(filled ? Paint.Style.FILL_AND_STROKE : Paint.Style.STROKE);
                Path top = new Path();
                top.moveTo(ox + 12f * u, oy + 3.2f * u);
                top.lineTo(ox + 20.5f * u, oy + 7.8f * u);
                top.lineTo(ox + 12f * u, oy + 12.4f * u);
                top.lineTo(ox + 3.5f * u, oy + 7.8f * u);
                top.close();
                canvas.drawPath(top, paint);
                paint.setStyle(Paint.Style.STROKE);
                Path mid = new Path();
                mid.moveTo(ox + 3.5f * u, oy + 12.2f * u);
                mid.lineTo(ox + 12f * u, oy + 16.6f * u);
                mid.lineTo(ox + 20.5f * u, oy + 12.2f * u);
                canvas.drawPath(mid, paint);
                Path bot = new Path();
                bot.moveTo(ox + 3.5f * u, oy + 16.4f * u);
                bot.lineTo(ox + 12f * u, oy + 20.8f * u);
                bot.lineTo(ox + 20.5f * u, oy + 16.4f * u);
                canvas.drawPath(bot, paint);
            } else if (type == ICON_DIAG) {
                Path shield = new Path();
                shield.moveTo(ox + 12f * u, oy + 2.8f * u);
                shield.lineTo(ox + 19.5f * u, oy + 6.0f * u);
                shield.lineTo(ox + 19.5f * u, oy + 11.8f * u);
                shield.cubicTo(ox + 19.5f * u, oy + 16.6f * u, ox + 16.1f * u, oy + 19.8f * u, ox + 12f * u, oy + 21.2f * u);
                shield.cubicTo(ox + 7.9f * u, oy + 19.8f * u, ox + 4.5f * u, oy + 16.6f * u, ox + 4.5f * u, oy + 11.8f * u);
                shield.lineTo(ox + 4.5f * u, oy + 6.0f * u);
                shield.close();
                paint.setStyle(filled ? Paint.Style.FILL : Paint.Style.STROKE);
                canvas.drawPath(shield, paint);
                paint.setStyle(Paint.Style.STROKE);
                if (filled) paint.setColor(0xffffffff);
                Path check = new Path();
                check.moveTo(ox + 8.6f * u, oy + 12.2f * u);
                check.lineTo(ox + 11.0f * u, oy + 14.6f * u);
                check.lineTo(ox + 15.8f * u, oy + 9.6f * u);
                canvas.drawPath(check, paint);
            } else if (type == ICON_BACK) {
                paint.setStyle(Paint.Style.STROKE);
                canvas.drawLine(ox + 19f * u, oy + 12f * u, ox + 5.5f * u, oy + 12f * u, paint);
                Path p = new Path();
                p.moveTo(ox + 11.2f * u, oy + 6.3f * u);
                p.lineTo(ox + 5.5f * u, oy + 12f * u);
                p.lineTo(ox + 11.2f * u, oy + 17.7f * u);
                canvas.drawPath(p, paint);
            } else if (type == ICON_FOLDER) {
                paint.setStyle(Paint.Style.STROKE);
                Path f = new Path();
                f.moveTo(ox + 3.5f * u, oy + 6.5f * u);
                f.lineTo(ox + 9.5f * u, oy + 6.5f * u);
                f.lineTo(ox + 11.5f * u, oy + 8.5f * u);
                f.lineTo(ox + 20.5f * u, oy + 8.5f * u);
                f.lineTo(ox + 20.5f * u, oy + 18.5f * u);
                f.lineTo(ox + 3.5f * u, oy + 18.5f * u);
                f.close();
                canvas.drawPath(f, paint);
            } else if (type == ICON_APK) {
                paint.setStyle(Paint.Style.STROKE);
                RectF box = new RectF(ox + 4.5f * u, oy + 4.5f * u, ox + 19.5f * u, oy + 19.5f * u);
                canvas.drawRoundRect(box, 2.5f * u, 2.5f * u, paint);
                canvas.drawLine(ox + 4.5f * u, oy + 10.2f * u, ox + 19.5f * u, oy + 10.2f * u, paint);
                canvas.drawLine(ox + 12f * u, oy + 4.5f * u, ox + 12f * u, oy + 10.2f * u, paint);
            } else if (type == ICON_CHEVRON) {
                paint.setStyle(Paint.Style.STROKE);
                Path ch = new Path();
                ch.moveTo(ox + 9.5f * u, oy + 6.5f * u);
                ch.lineTo(ox + 15f * u, oy + 12f * u);
                ch.lineTo(ox + 9.5f * u, oy + 17.5f * u);
                canvas.drawPath(ch, paint);
            }
        }

        @Override public void setAlpha(int alpha) { paint.setAlpha(alpha); }
        @Override public void setColorFilter(ColorFilter cf) { paint.setColorFilter(cf); }
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
    }
}
