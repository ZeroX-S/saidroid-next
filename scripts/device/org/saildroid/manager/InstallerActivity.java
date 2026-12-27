package org.saildroid.manager;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.DialogInterface;
import android.content.Intent;
import android.content.res.ColorStateList;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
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
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.text.TextUtils;
import android.util.LruCache;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.CompoundButton;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Properties;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.ThreadFactory;
import org.json.JSONArray;
import org.json.JSONObject;

/**
 * SailDroid Management Center — Google Material Design 3 multi-tab UI.
 *
 * Uses 4 persistent cached tab ScrollViews + a fixed-geometry opaque Top App Bar
 * so switching tabs is instantaneous, preserves scroll position, and never flickers.
 */
public final class InstallerActivity extends Activity {
    // Google Material Design 3 Light Baseline Tokens (Google Blue seed #0B57D0)
    private static final int M3_SURFACE_BG = 0xfff8f9fa;
    private static final int M3_SURFACE_CARD = 0xffffffff;
    private static final int M3_SURFACE_LOW = 0xfff1f3f4;
    private static final int M3_OUTLINE_VARIANT = 0xffe0e3e7;
    private static final int M3_OUTLINE = 0xffc4c7c5;
    private static final int M3_PRIMARY = 0xff0b57d0;
    private static final int M3_PRIMARY_PRESSED = 0xff0842a0;
    private static final int M3_ON_PRIMARY = 0xffffffff;
    private static final int M3_PRIMARY_CONTAINER = 0xffd3e3fd;
    private static final int M3_ON_PRIMARY_CONTAINER = 0xff041e49;
    private static final int M3_SECONDARY_CONTAINER = 0xffe8f0fe;
    private static final int M3_SECONDARY_PRESSED = 0xffd2e3fc;
    private static final int M3_ON_SECONDARY_CONTAINER = 0xff174ea6;
    private static final int M3_ON_SURFACE = 0xff1f1f1f;
    private static final int M3_ON_SURFACE_VARIANT = 0xff5f6368;
    private static final int M3_PRESS_LIGHT = 0xffeef2f6;

    // Semantic status pills (Google Material 3 semantic colors)
    private static final int M3_OK_BG = 0xffe6f4ea;
    private static final int M3_OK_FG = 0xff137333;
    private static final int M3_WARN_BG = 0xfffef7e0;
    private static final int M3_WARN_FG = 0xffb06000;
    private static final int M3_ERR_BG = 0xfffce8e6;
    private static final int M3_ERR_FG = 0xffc5221f;
    private static final int M3_INFO_BG = 0xffe8f0fe;
    private static final int M3_INFO_FG = 0xff0b57d0;
    private static final int M3_NEUTRAL_BG = 0xfff1f3f4;
    private static final int M3_NEUTRAL_FG = 0xff444746;

    private static final int TAB_APPS = 0;
    private static final int TAB_INSTALL = 1;
    private static final int TAB_OPTIMIZE = 2;
    private static final int TAB_STATUS = 3;

    private static final int ICON_APPS = 1;
    private static final int ICON_INSTALL = 2;
    private static final int ICON_OPTIMIZE = 3;
    private static final int ICON_STATUS = 4;
    private static final int ICON_BACK = 5;
    private static final int ICON_FOLDER = 7;
    private static final int ICON_APK = 8;
    private static final int ICON_CHEVRON = 9;

    private static final long AUTO_REFRESH_STALE_MS = 30_000L;

    private static final class AppSnapshot {
        final String pkg;
        final boolean aotReady;
        final String aotBadge;
        final String runBadge;
        final int runLevel;
        final int permSupported;
        final int permGranted;
        final boolean notificationsEnabled;

        AppSnapshot(String pkg, boolean aotReady, String aotBadge, String runBadge, int runLevel,
                    int permSupported, int permGranted, boolean notificationsEnabled) {
            this.pkg = pkg;
            this.aotReady = aotReady;
            this.aotBadge = aotBadge;
            this.runBadge = runBadge;
            this.runLevel = runLevel;
            this.permSupported = permSupported;
            this.permGranted = permGranted;
            this.notificationsEnabled = notificationsEnabled;
        }
    }

    private static final class DashboardData {
        final List<JSONObject> apps;
        final CompatStatusProbe.Report report;
        final Map<String, AppSnapshot> meta;

        DashboardData(List<JSONObject> apps, CompatStatusProbe.Report report, Map<String, AppSnapshot> meta) {
            this.apps = apps;
            this.report = report;
            this.meta = meta;
        }
    }

    private final Handler main = new Handler(Looper.getMainLooper());
    private ExecutorService bgExecutor;
    private ExecutorService taskExecutor;
    private final LruCache<String, Bitmap> iconCache = new LruCache<String, Bitmap>(48);

    // Persistent M3 shell widgets
    private LinearLayout topBar;
    private ImageView topBackButton;
    private TextView topTitleView;
    private TextView topSubtitleView;
    private TextView topActionChip;
    private LinearLayout busyBanner;
    private TextView busyTextView;
    private final ScrollView[] tabScrolls = new ScrollView[4];
    private final LinearLayout[] tabBodies = new LinearLayout[4];
    private final boolean[] tabDirty = new boolean[]{true, true, true, true};
    private ScrollView permScroll;
    private LinearLayout permBody;
    private View bottomDivider;
    private LinearLayout bottomNavBar;
    private final FrameLayout[] navPills = new FrameLayout[4];
    private final ImageView[] navIcons = new ImageView[4];
    private final TextView[] navLabels = new TextView[4];
    private int renderedNavTab = -1;

    // State
    private int activeTab = TAB_APPS;
    private JSONObject subpagePermissionApp;
    private AppPermissionManager.AppPermissionSummary subpagePermSummary;
    private boolean subpagePermLoading;
    private boolean bindingPermControls;
    private int permSyncPending;
    private TextView permSyncBadgeView;
    private File browseDir;
    private DashboardData cachedData;
    private boolean initialLoading = true;
    private boolean refreshing;
    private boolean fastMetaRefreshing;
    private long lastRefreshElapsedMs;
    private boolean busy;
    private String busyMessage = "";
    private int dataGeneration;
    private int permGeneration;
    private AlertDialog activeDialog;
    private TaskProgressDialog activeProgressDialog;

    // -------------------------------------------------------------------------
    // Lifecycle
    // -------------------------------------------------------------------------

    @Override
    public void onCreate(Bundle state) {
        super.onCreate(state);
        setTitle("SailDroid");

        bgExecutor = Executors.newSingleThreadExecutor(new ThreadFactory() {
            @Override
            public Thread newThread(Runnable r) {
                Thread t = new Thread(r, "SailDroid-Manager-BG");
                t.setDaemon(true);
                return t;
            }
        });
        taskExecutor = Executors.newSingleThreadExecutor(new ThreadFactory() {
            @Override
            public Thread newThread(Runnable r) {
                Thread t = new Thread(r, "SailDroid-Manager-Tasks");
                t.setDaemon(true);
                return t;
            }
        });

        browseDir = defaultDownloadsDir();
        activeTab = resolveInitialTab();

        buildPersistentShell();
        applyStatusBarStyle();
        showActiveSurface(false);

        // Coordinate startup launcher refresh with install/uninstall/AOT tasks (P1-17).
        taskExecutor.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    SdAppRegistry.refreshLaunchers();
                } catch (final Exception error) {
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            failure(error);
                        }
                    });
                }
            }
        });

        requestDashboardRefresh(false);

        String incoming = System.getProperty("saidroid.install.source");
        if (incoming != null && !incoming.isEmpty()) {
            File file = new File(incoming.startsWith("file:") ? Uri.parse(incoming).getPath() : incoming);
            confirmInstall(file);
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (initialLoading || busy) return;
        if (subpagePermissionApp != null) {
            if (!subpagePermLoading && permSyncPending == 0) {
                refreshPermissionsSubpageQuietly(subpagePermissionApp);
            }
            return;
        }
        if (refreshing) return;
        if (lastRefreshElapsedMs > 0
                && (SystemClock.elapsedRealtime() - lastRefreshElapsedMs > AUTO_REFRESH_STALE_MS)) {
            requestDashboardRefresh(false);
        } else if (cachedData != null) {
            // Immediately sync lightweight per-app permissions, notifications, and live state
            // whenever returning from an Android app or native Lipstick permission dialog.
            requestFastAppMetaRefresh();
        }
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        if (intent == null || intent.getData() == null) {
            return;
        }
        String action = intent.getAction();
        if (!Intent.ACTION_VIEW.equals(action) && !Intent.ACTION_INSTALL_PACKAGE.equals(action)) {
            return;
        }
        try {
            Uri uri = intent.getData();
            if (!"file".equals(uri.getScheme())
                    || (uri.getAuthority() != null && !uri.getAuthority().isEmpty())) {
                throw new IOException("请选择本地 APK 文件。");
            }
            File file = new File(uri.getPath());
            if ((!file.isFile() && !file.isDirectory()) || !file.canRead()) {
                throw new IOException("APK 文件无法读取。");
            }
            if (busy) {
                Toast.makeText(this, "请等待当前任务完成后再打开安装包。", Toast.LENGTH_LONG).show();
                return;
            }
            confirmInstall(file);
        } catch (Exception error) {
            failure(error);
        }
    }

    @Override
    public void onBackPressed() {
        if (activeProgressDialog != null && activeProgressDialog.isShowing()) {
            // Install & AOT progress dialog is strictly non-cancellable.
            return;
        }
        if (subpagePermissionApp != null) {
            subpagePermissionApp = null;
            subpagePermSummary = null;
            subpagePermLoading = false;
            permSyncBadgeView = null;
            showActiveSurface(false);
            requestFastAppMetaRefresh();
            return;
        }
        if (activeTab != TAB_APPS) {
            selectTab(TAB_APPS);
            return;
        }
        super.onBackPressed();
    }

    @Override
    protected void onDestroy() {
        dismissProgressDialog();
        dismissActiveDialog();
        if (bgExecutor != null) {
            bgExecutor.shutdownNow();
        }
        if (taskExecutor != null) {
            taskExecutor.shutdownNow();
        }
        super.onDestroy();
    }

    private int resolveInitialTab() {
        String prop = System.getProperty("saidroid.manager.start_tab", "");
        if ("compat".equals(prop) || "status".equals(prop)) return TAB_STATUS;
        if ("install".equals(prop)) return TAB_INSTALL;
        if ("optimize".equals(prop) || "aot".equals(prop)) return TAB_OPTIMIZE;
        return TAB_APPS;
    }

    private void postSafe(final Runnable action) {
        main.post(new Runnable() {
            @Override
            public void run() {
                if (isFinishing() || isDestroyed()) return;
                action.run();
            }
        });
    }

    private void dismissActiveDialog() {
        if (activeDialog != null) {
            try {
                if (activeDialog.isShowing()) activeDialog.dismiss();
            } catch (Throwable ignored) {
            }
            activeDialog = null;
        }
    }

    private void dismissProgressDialog() {
        if (activeProgressDialog != null) {
            activeProgressDialog.dismiss();
            activeProgressDialog = null;
        }
    }

    private TaskProgressDialog showProgressDialog(String title, String subtitle, String initialDetail) {
        dismissActiveDialog();
        dismissProgressDialog();
        TaskProgressDialog dlg = new TaskProgressDialog(title, subtitle, initialDetail);
        dlg.show();
        activeProgressDialog = dlg;
        return dlg;
    }

    private void updateProgressUi(final TaskProgressDialog dialog, final SdAppRegistry.ProgressInfo info) {
        if (info == null) return;
        postSafe(new Runnable() {
            @Override
            public void run() {
                busyMessage = info.detail == null ? "" : info.detail;
                if (busy) setTextIfChanged(busyTextView, busyMessage);
                if (dialog != null && dialog == activeProgressDialog) {
                    dialog.update(info);
                }
            }
        });
    }

    /** Non-cancellable Material 3 progress dialog for APK installation and AOT compilation. */
    private final class TaskProgressDialog {
        private final AlertDialog dialog;
        private final TextView detailView;
        private final ProgressBar progressBar;
        private final TextView percentView;
        private final TextView metaView;

        TaskProgressDialog(String title, String subtitle, String initialDetail) {
            LinearLayout root = new LinearLayout(InstallerActivity.this);
            root.setOrientation(LinearLayout.VERTICAL);
            root.setBackgroundColor(M3_SURFACE_CARD);
            root.setPadding(dp(22), dp(20), dp(22), dp(18));

            TextView titleTv = labelView(title, 18f, M3_ON_SURFACE, true);
            root.addView(titleTv);

            if (subtitle != null && !subtitle.isEmpty()) {
                TextView subTv = labelView(subtitle, 12.5f, M3_ON_SURFACE_VARIANT, false);
                subTv.setSingleLine(true);
                subTv.setEllipsize(TextUtils.TruncateAt.END);
                subTv.setPadding(0, dp(3), 0, 0);
                root.addView(subTv);
            }

            detailView = labelView(initialDetail == null ? "正在准备…" : initialDetail, 13.5f, M3_ON_SURFACE, false);
            detailView.setMaxLines(2);
            detailView.setEllipsize(TextUtils.TruncateAt.END);
            detailView.setPadding(0, dp(14), 0, dp(10));
            root.addView(detailView);

            LinearLayout barRow = new LinearLayout(InstallerActivity.this);
            barRow.setOrientation(LinearLayout.HORIZONTAL);
            barRow.setGravity(Gravity.CENTER_VERTICAL);

            progressBar = new ProgressBar(InstallerActivity.this, null, android.R.attr.progressBarStyleHorizontal);
            progressBar.setMax(100);
            progressBar.setProgress(0);
            progressBar.setIndeterminate(false);
            progressBar.setProgressTintList(ColorStateList.valueOf(M3_PRIMARY));
            progressBar.setProgressBackgroundTintList(ColorStateList.valueOf(M3_OUTLINE_VARIANT));
            LinearLayout.LayoutParams pbLp = new LinearLayout.LayoutParams(0, dp(8), 1f);
            pbLp.rightMargin = dp(10);
            barRow.addView(progressBar, pbLp);

            percentView = labelView("0%", 13f, M3_PRIMARY, true);
            percentView.setGravity(Gravity.END);
            percentView.setMinWidth(dp(40));
            barRow.addView(percentView, new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
            root.addView(barRow, new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

            metaView = labelView("arm64 · 正在初始化…", 11.5f, M3_ON_SURFACE_VARIANT, false);
            metaView.setMaxLines(2);
            metaView.setEllipsize(TextUtils.TruncateAt.END);
            metaView.setPadding(0, dp(8), 0, dp(12));
            root.addView(metaView);

            TextView lockHint = labelView("编译期间不可取消，请勿关闭管理中心，完成后将自动关闭", 11.5f, M3_ON_SURFACE_VARIANT, false);
            lockHint.setBackground(roundedBg(M3_SURFACE_LOW, 10, 0, 0));
            lockHint.setPadding(dp(10), dp(7), dp(10), dp(7));
            root.addView(lockHint, new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

            dialog = new AlertDialog.Builder(InstallerActivity.this)
                    .setView(root)
                    .setCancelable(false)
                    .create();
            dialog.setCancelable(false);
            dialog.setCanceledOnTouchOutside(false);
            dialog.setOnKeyListener(new DialogInterface.OnKeyListener() {
                @Override
                public boolean onKey(DialogInterface d, int keyCode, KeyEvent event) {
                    return keyCode == KeyEvent.KEYCODE_BACK || keyCode == KeyEvent.KEYCODE_SEARCH;
                }
            });
        }

        void show() {
            if (!isFinishing() && !isDestroyed()) {
                dialog.show();
            }
        }

        boolean isShowing() {
            return dialog != null && dialog.isShowing();
        }

        void update(SdAppRegistry.ProgressInfo info) {
            if (info == null) return;
            setTextIfChanged(detailView, info.detail);
            if (progressBar.isIndeterminate() != info.indeterminate) {
                progressBar.setIndeterminate(info.indeterminate);
            }
            if (!info.indeterminate) {
                progressBar.setProgress(info.percent);
                setTextIfChanged(percentView, info.percent + "%");
            } else {
                setTextIfChanged(percentView, "…");
            }
            if (info.meta != null && !info.meta.isEmpty()) {
                setTextIfChanged(metaView, info.meta);
            }
        }

        void dismiss() {
            try {
                if (dialog != null && dialog.isShowing()) dialog.dismiss();
            } catch (Throwable ignored) {
            }
        }
    }

    // -------------------------------------------------------------------------
    // Persistent Material Design 3 Shell (Fixed-Geometry Header + 4 Tab Hosts)
    // -------------------------------------------------------------------------

    private void applyStatusBarStyle() {
        Window win = getWindow();
        if (win == null) return;
        win.addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
        win.clearFlags(WindowManager.LayoutParams.FLAG_TRANSLUCENT_STATUS);
        win.setStatusBarColor(M3_SURFACE_CARD);
        View decor = win.getDecorView();
        if (decor != null) {
            int r = (M3_SURFACE_CARD >>> 16) & 0xFF;
            int g = (M3_SURFACE_CARD >>> 8) & 0xFF;
            int b = M3_SURFACE_CARD & 0xFF;
            boolean lightBg = (r * 299 + g * 587 + b * 114) > 127500;
            int vis = decor.getSystemUiVisibility();
            if (lightBg) vis |= View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR;
            else vis &= ~View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR;
            decor.setSystemUiVisibility(vis);
        }
    }

    private void buildPersistentShell() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(M3_SURFACE_BG);

        // 1. Fixed-height opaque M3 Top App Bar (zero layout jump / zero flicker)
        topBar = new LinearLayout(this);
        topBar.setOrientation(LinearLayout.HORIZONTAL);
        topBar.setGravity(Gravity.CENTER_VERTICAL);
        topBar.setBackgroundColor(M3_SURFACE_CARD);
        topBar.setPadding(dp(12), 0, dp(16), 0);

        topBackButton = new ImageView(this);
        topBackButton.setScaleType(ImageView.ScaleType.CENTER);
        topBackButton.setImageDrawable(new MaterialIconDrawable(ICON_BACK, M3_ON_SURFACE, false, dp(22)));
        topBackButton.setBackground(stateBg(M3_SURFACE_CARD, M3_PRESS_LIGHT, 20, 0, 0));
        topBackButton.setPadding(dp(8), dp(8), dp(8), dp(8));
        topBackButton.setVisibility(View.GONE);
        topBackButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                onBackPressed();
            }
        });
        LinearLayout.LayoutParams backLp = new LinearLayout.LayoutParams(dp(40), dp(40));
        backLp.rightMargin = dp(4);
        topBar.addView(topBackButton, backLp);

        LinearLayout titleCol = new LinearLayout(this);
        titleCol.setOrientation(LinearLayout.VERTICAL);
        titleCol.setGravity(Gravity.CENTER_VERTICAL);
        titleCol.setBackgroundColor(M3_SURFACE_CARD);
        titleCol.setPadding(dp(4), 0, dp(10), 0);

        topTitleView = labelView("SailDroid", 20f, M3_ON_SURFACE, true);
        topTitleView.setBackgroundColor(M3_SURFACE_CARD);
        topTitleView.setSingleLine(true);
        topTitleView.setEllipsize(TextUtils.TruncateAt.END);
        titleCol.addView(topTitleView, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        topSubtitleView = labelView("Android 9 兼容层", 12f, M3_ON_SURFACE_VARIANT, false);
        topSubtitleView.setBackgroundColor(M3_SURFACE_CARD);
        topSubtitleView.setSingleLine(true);
        topSubtitleView.setEllipsize(TextUtils.TruncateAt.END);
        topSubtitleView.setPadding(0, dp(1), 0, 0);
        titleCol.addView(topSubtitleView, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        topBar.addView(titleCol, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f));

        // Fixed-width right action pill so titleCol width NEVER shifts across tabs
        topActionChip = new TextView(this);
        topActionChip.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        topActionChip.setTypeface(Typeface.DEFAULT_BOLD);
        topActionChip.setTextColor(M3_PRIMARY);
        topActionChip.setGravity(Gravity.CENTER);
        topActionChip.setSingleLine(true);
        topActionChip.setBackground(stateBg(M3_SECONDARY_CONTAINER, M3_SECONDARY_PRESSED, 17, 0, 0));
        topBar.addView(topActionChip, new LinearLayout.LayoutParams(dp(76), dp(34)));

        root.addView(topBar, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(64)));

        // Top hairline divider
        root.addView(hairline(M3_OUTLINE_VARIANT));

        // 2. Non-blocking Live Busy Progress Banner
        busyBanner = new LinearLayout(this);
        busyBanner.setOrientation(LinearLayout.HORIZONTAL);
        busyBanner.setGravity(Gravity.CENTER_VERTICAL);
        busyBanner.setBackgroundColor(M3_SECONDARY_CONTAINER);
        busyBanner.setPadding(dp(16), dp(10), dp(16), dp(10));
        busyBanner.setVisibility(View.GONE);

        ProgressBar spinner = new ProgressBar(this, null, android.R.attr.progressBarStyleSmall);
        spinner.setIndeterminate(true);
        spinner.setIndeterminateTintList(ColorStateList.valueOf(M3_PRIMARY));
        LinearLayout.LayoutParams spinLp = new LinearLayout.LayoutParams(dp(18), dp(18));
        spinLp.rightMargin = dp(10);
        busyBanner.addView(spinner, spinLp);

        busyTextView = labelView("", 13f, M3_ON_SECONDARY_CONTAINER, true);
        busyTextView.setMaxLines(2);
        busyTextView.setEllipsize(TextUtils.TruncateAt.END);
        busyBanner.addView(busyTextView, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        root.addView(busyBanner, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // 3. Multi-Page Tab Host (4 persistent ScrollViews + 1 subpage ScrollView)
        FrameLayout tabHost = new FrameLayout(this);
        tabHost.setBackgroundColor(M3_SURFACE_BG);

        for (int i = 0; i < 4; i++) {
            ScrollView sv = new ScrollView(this);
            sv.setFillViewport(true);
            sv.setBackgroundColor(M3_SURFACE_BG);
            sv.setVerticalScrollBarEnabled(false);
            sv.setVisibility(View.GONE);

            LinearLayout body = new LinearLayout(this);
            body.setOrientation(LinearLayout.VERTICAL);
            body.setPadding(dp(16), dp(14), dp(16), dp(24));
            sv.addView(body, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

            tabScrolls[i] = sv;
            tabBodies[i] = body;
            tabHost.addView(sv, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }

        permScroll = new ScrollView(this);
        permScroll.setFillViewport(true);
        permScroll.setBackgroundColor(M3_SURFACE_BG);
        permScroll.setVerticalScrollBarEnabled(false);
        permScroll.setVisibility(View.GONE);

        permBody = new LinearLayout(this);
        permBody.setOrientation(LinearLayout.VERTICAL);
        permBody.setPadding(dp(16), dp(14), dp(16), dp(24));
        permScroll.addView(permBody, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        tabHost.addView(permScroll, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        root.addView(tabHost, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        // 4. Bottom hairline + fixed-height M3 Navigation Bar (4 destinations)
        bottomDivider = hairline(M3_OUTLINE_VARIANT);
        root.addView(bottomDivider);

        bottomNavBar = new LinearLayout(this);
        bottomNavBar.setOrientation(LinearLayout.HORIZONTAL);
        bottomNavBar.setGravity(Gravity.CENTER_VERTICAL);
        bottomNavBar.setBackgroundColor(M3_SURFACE_CARD);
        bottomNavBar.setPadding(dp(6), dp(6), dp(6), dp(6));

        final String[] titles = new String[]{"应用", "安装", "优化", "状态"};
        final int[] icons = new int[]{ICON_APPS, ICON_INSTALL, ICON_OPTIMIZE, ICON_STATUS};
        for (int i = 0; i < 4; i++) {
            final int tabIndex = i;
            LinearLayout item = new LinearLayout(this);
            item.setOrientation(LinearLayout.VERTICAL);
            item.setGravity(Gravity.CENTER);
            item.setClickable(true);
            item.setFocusable(true);
            item.setPadding(dp(4), dp(2), dp(4), dp(2));
            item.setBackground(stateBg(M3_SURFACE_CARD, M3_PRESS_LIGHT, 16, 0, 0));
            item.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    selectTab(tabIndex);
                }
            });

            FrameLayout pill = new FrameLayout(this);
            LinearLayout.LayoutParams pillLp = new LinearLayout.LayoutParams(dp(56), dp(30));
            pillLp.bottomMargin = dp(3);
            ImageView iv = new ImageView(this);
            iv.setScaleType(ImageView.ScaleType.CENTER);
            iv.setImageDrawable(new MaterialIconDrawable(icons[i], M3_ON_SURFACE_VARIANT, false, dp(20)));
            pill.addView(iv, new FrameLayout.LayoutParams(dp(22), dp(22), Gravity.CENTER));
            item.addView(pill, pillLp);

            TextView tv = labelView(titles[i], 11.5f, M3_ON_SURFACE_VARIANT, false);
            tv.setGravity(Gravity.CENTER);
            item.addView(tv);

            navPills[i] = pill;
            navIcons[i] = iv;
            navLabels[i] = tv;
            bottomNavBar.addView(item, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f));
        }

        root.addView(bottomNavBar, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(68)));

        setContentView(root);
    }

    private void selectTab(int tab) {
        if (subpagePermissionApp == null && activeTab == tab) return;
        activeTab = tab;
        subpagePermissionApp = null;
        subpagePermSummary = null;
        subpagePermLoading = false;
        permSyncBadgeView = null;
        showActiveSurface(false);

        if ((tab == TAB_OPTIMIZE || tab == TAB_STATUS) && !refreshing
                && (lastRefreshElapsedMs == 0L
                || SystemClock.elapsedRealtime() - lastRefreshElapsedMs > AUTO_REFRESH_STALE_MS)) {
            requestDashboardRefresh(false);
        }
    }

    private void markDataTabsDirty() {
        tabDirty[TAB_APPS] = true;
        tabDirty[TAB_OPTIMIZE] = true;
        tabDirty[TAB_STATUS] = true;
    }

    private void markAllTabsDirty() {
        for (int i = 0; i < 4; i++) tabDirty[i] = true;
    }

    private void updateBusyBanner() {
        if (busy) {
            setVisIfChanged(busyBanner, View.VISIBLE);
            setTextIfChanged(busyTextView,
                    (busyMessage == null || busyMessage.isEmpty()) ? "正在处理任务…" : busyMessage);
        } else {
            setVisIfChanged(busyBanner, View.GONE);
        }
    }

    private void updateNavigationBar() {
        boolean showNav = (subpagePermissionApp == null);
        setVisIfChanged(bottomDivider, showNav ? View.VISIBLE : View.GONE);
        setVisIfChanged(bottomNavBar, showNav ? View.VISIBLE : View.GONE);
        if (!showNav || renderedNavTab == activeTab) return;

        final int[] icons = new int[]{ICON_APPS, ICON_INSTALL, ICON_OPTIMIZE, ICON_STATUS};
        for (int i = 0; i < 4; i++) {
            boolean selected = (i == activeTab);
            navPills[i].setBackground(selected ? roundedBg(M3_PRIMARY_CONTAINER, 15, 0, 0) : null);
            navIcons[i].setImageDrawable(new MaterialIconDrawable(
                    icons[i], selected ? M3_ON_PRIMARY_CONTAINER : M3_ON_SURFACE_VARIANT, selected, dp(20)));
            navLabels[i].setTextColor(selected ? M3_ON_SURFACE : M3_ON_SURFACE_VARIANT);
            navLabels[i].setTypeface(selected ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
        }
        renderedNavTab = activeTab;
    }

    private void updateTopAppBar() {
        if (subpagePermissionApp != null) {
            String label = subpagePermissionApp.optString("label", subpagePermissionApp.optString("package"));
            setVisIfChanged(topBackButton, View.VISIBLE);
            setTextIfChanged(topTitleView, label);
            setTextIfChanged(topSubtitleView, "权限映射与 Lipstick 通知设置");
            setVisIfChanged(topActionChip, View.GONE);
            topBar.invalidate();
            return;
        }

        setVisIfChanged(topBackButton, View.GONE);
        setVisIfChanged(topActionChip, View.VISIBLE);

        boolean headerChanged = false;
        if (activeTab == TAB_APPS) {
            headerChanged |= setTextIfChanged(topTitleView, "SailDroid");
            headerChanged |= setTextIfChanged(topSubtitleView, "Sailfish OS 原生 Android 9 兼容层");
            headerChanged |= setTextIfChanged(topActionChip, "+ 安装");
            topActionChip.setEnabled(!busy);
            topActionChip.setAlpha(busy ? 0.45f : 1.0f);
            topActionChip.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    selectTab(TAB_INSTALL);
                }
            });
        } else if (activeTab == TAB_INSTALL) {
            headerChanged |= setTextIfChanged(topTitleView, "安装 APK");
            headerChanged |= setTextIfChanged(topSubtitleView, "选择本地安装包并自动编译 AOT");
            headerChanged |= setTextIfChanged(topActionChip, "刷新");
            topActionChip.setEnabled(true);
            topActionChip.setAlpha(1.0f);
            topActionChip.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    tabDirty[TAB_INSTALL] = true;
                    showActiveSurface(false);
                }
            });
        } else if (activeTab == TAB_OPTIMIZE) {
            headerChanged |= setTextIfChanged(topTitleView, "性能与优化");
            headerChanged |= setTextIfChanged(topSubtitleView, "本机 AOT 编译与三级内存守护");
            headerChanged |= setTextIfChanged(topActionChip, "刷新");
            topActionChip.setEnabled(!refreshing);
            topActionChip.setAlpha(refreshing ? 0.55f : 1.0f);
            topActionChip.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    requestDashboardRefresh(true);
                }
            });
        } else {
            headerChanged |= setTextIfChanged(topTitleView, "兼容层状态");
            headerChanged |= setTextIfChanged(topSubtitleView, "硬件桥接、软硬解与内核能力诊断");
            headerChanged |= setTextIfChanged(topActionChip, "刷新");
            topActionChip.setEnabled(!refreshing);
            topActionChip.setAlpha(refreshing ? 0.55f : 1.0f);
            topActionChip.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    requestDashboardRefresh(true);
                }
            });
        }
        if (headerChanged) {
            topBar.invalidate();
        }
    }

    private void showActiveSurface(boolean scrollActiveToTop) {
        updateBusyBanner();
        updateNavigationBar();
        updateTopAppBar();

        if (subpagePermissionApp != null) {
            for (int i = 0; i < 4; i++) setVisIfChanged(tabScrolls[i], View.GONE);
            setVisIfChanged(permScroll, View.VISIBLE);
            permBody.removeAllViews();
            renderPermissionsSubpage(permBody, subpagePermissionApp);
            if (scrollActiveToTop) permScroll.scrollTo(0, 0);
            return;
        }

        setVisIfChanged(permScroll, View.GONE);
        for (int i = 0; i < 4; i++) {
            setVisIfChanged(tabScrolls[i], i == activeTab ? View.VISIBLE : View.GONE);
        }

        if (tabDirty[activeTab]) {
            LinearLayout body = tabBodies[activeTab];
            body.removeAllViews();
            if (activeTab == TAB_APPS) {
                renderAppsTab(body);
            } else if (activeTab == TAB_INSTALL) {
                renderInstallTab(body);
            } else if (activeTab == TAB_OPTIMIZE) {
                renderOptimizeTab(body);
            } else {
                renderStatusTab(body);
            }
            tabDirty[activeTab] = false;
        }

        if (scrollActiveToTop) {
            tabScrolls[activeTab].scrollTo(0, 0);
        }
    }

    // -------------------------------------------------------------------------
    // Async Data Loading (Zero UI Thread Blocking)
    // -------------------------------------------------------------------------

    private void requestDashboardRefresh(final boolean announceToast) {
        final int gen = ++dataGeneration;
        refreshing = true;
        if (activeTab == TAB_OPTIMIZE || activeTab == TAB_STATUS) {
            topActionChip.setEnabled(false);
            topActionChip.setAlpha(0.55f);
        }

        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                List<JSONObject> apps = SdAppRegistry.installed();
                Collections.sort(apps, new Comparator<JSONObject>() {
                    @Override
                    public int compare(JSONObject a, JSONObject b) {
                        String la = a.optString("label", a.optString("package", ""));
                        String lb = b.optString("label", b.optString("package", ""));
                        return la.compareToIgnoreCase(lb);
                    }
                });
                CompatStatusProbe.Report report = CompatStatusProbe.collect(apps);
                Map<String, AppSnapshot> meta = new HashMap<String, AppSnapshot>();
                for (JSONObject app : apps) {
                    String pkg = app.optString("package", "");
                    boolean aotReady = CompatStatusProbe.isAppAotReady(app);
                    String aotBadge = CompatStatusProbe.appAotBadge(app);
                    String runBadge = null;
                    int runLevel = 0;
                    try {
                        JSONObject st = new JSONObject(NativeHost.state(pkg));
                        if (st.optBoolean("tombstoned", false)) {
                            runBadge = "墓碑休眠";
                            runLevel = CompatStatusProbe.LEVEL_WARN;
                        } else if (st.optBoolean("running", false)) {
                            if (st.optBoolean("frozen", false)) {
                                runBadge = "后台冻结";
                                runLevel = -1;
                            } else {
                                runBadge = "运行中";
                                runLevel = -2;
                            }
                        }
                    } catch (Throwable ignored) {
                    }
                    int permSup = 0;
                    int permGrant = 0;
                    try {
                        AppPermissionManager.AppPermissionSummary ps = AppPermissionManager.inspect(app);
                        permSup = ps.supportedCount;
                        permGrant = ps.grantedCount;
                    } catch (Throwable ignored) {
                    }
                    boolean notifEnabled = readAppNotificationsEnabled(app);
                    meta.put(pkg, new AppSnapshot(
                            pkg, aotReady, aotBadge, runBadge, runLevel, permSup, permGrant, notifEnabled));
                }
                System.err.println("INSTALLER=catalog|apps=" + apps.size() + "|aot_ready=" + report.aotReadyApps);
                final DashboardData result = new DashboardData(apps, report, meta);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        if (gen != dataGeneration) return;
                        cachedData = result;
                        initialLoading = false;
                        refreshing = false;
                        lastRefreshElapsedMs = SystemClock.elapsedRealtime();
                        markDataTabsDirty();
                        if (subpagePermissionApp == null) {
                            showActiveSurface(false);
                        } else {
                            updateTopAppBar();
                        }
                        if (announceToast) {
                            Toast.makeText(InstallerActivity.this, "状态已刷新", Toast.LENGTH_SHORT).show();
                        }
                    }
                });
            }
        });
    }

    /** Lightweight refresh of per-app permissions, notification policy, and live process state (~5-15ms). */
    private void requestFastAppMetaRefresh() {
        final DashboardData base = cachedData;
        if (base == null || base.apps.isEmpty() || fastMetaRefreshing || refreshing) return;
        final int gen = dataGeneration;
        fastMetaRefreshing = true;
        final List<JSONObject> appsSnapshot = new ArrayList<JSONObject>(base.apps);
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                Map<String, AppSnapshot> nextMeta = new HashMap<String, AppSnapshot>(base.meta);
                boolean changed = false;
                for (JSONObject app : appsSnapshot) {
                    String pkg = app.optString("package", "");
                    AppSnapshot prev = base.meta.get(pkg);
                    boolean aotReady = prev != null ? prev.aotReady : CompatStatusProbe.isAppAotReady(app);
                    String aotBadge = prev != null ? prev.aotBadge : CompatStatusProbe.appAotBadge(app);
                    String runBadge = null;
                    int runLevel = 0;
                    try {
                        JSONObject st = new JSONObject(NativeHost.state(pkg));
                        if (st.optBoolean("tombstoned", false)) {
                            runBadge = "墓碑休眠";
                            runLevel = CompatStatusProbe.LEVEL_WARN;
                        } else if (st.optBoolean("running", false)) {
                            if (st.optBoolean("frozen", false)) {
                                runBadge = "后台冻结";
                                runLevel = -1;
                            } else {
                                runBadge = "运行中";
                                runLevel = -2;
                            }
                        }
                    } catch (Throwable ignored) {
                    }
                    int permSup = prev != null ? prev.permSupported : 0;
                    int permGrant = prev != null ? prev.permGranted : 0;
                    try {
                        AppPermissionManager.AppPermissionSummary ps = AppPermissionManager.inspect(app);
                        permSup = ps.supportedCount;
                        permGrant = ps.grantedCount;
                    } catch (Throwable ignored) {
                    }
                    boolean notifEnabled = readAppNotificationsEnabled(app);
                    AppSnapshot updated = new AppSnapshot(
                            pkg, aotReady, aotBadge, runBadge, runLevel, permSup, permGrant, notifEnabled);
                    if (prev == null
                            || prev.permSupported != updated.permSupported
                            || prev.permGranted != updated.permGranted
                            || prev.notificationsEnabled != updated.notificationsEnabled
                            || prev.runLevel != updated.runLevel
                            || !TextUtils.equals(prev.runBadge, updated.runBadge)) {
                        changed = true;
                    }
                    nextMeta.put(pkg, updated);
                }
                final boolean didChange = changed;
                final DashboardData merged = new DashboardData(base.apps, base.report, nextMeta);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        fastMetaRefreshing = false;
                        if (gen != dataGeneration) return;
                        cachedData = merged;
                        if (didChange) {
                            tabDirty[TAB_APPS] = true;
                            if (subpagePermissionApp == null && activeTab == TAB_APPS) {
                                showActiveSurface(false);
                            }
                        }
                    }
                });
            }
        });
    }

    private void updateCachedAppPermSnapshot(String pkg, AppPermissionManager.AppPermissionSummary summary,
                                             Boolean notifEnabledOverride) {
        if (cachedData == null || pkg == null) return;
        AppSnapshot prev = cachedData.meta.get(pkg);
        if (prev == null) return;
        int sup = summary != null ? summary.supportedCount : prev.permSupported;
        int gr = summary != null ? summary.grantedCount : prev.permGranted;
        boolean notif = notifEnabledOverride != null ? notifEnabledOverride.booleanValue() : prev.notificationsEnabled;
        cachedData.meta.put(pkg, new AppSnapshot(
                pkg, prev.aotReady, prev.aotBadge, prev.runBadge, prev.runLevel, sup, gr, notif));
        tabDirty[TAB_APPS] = true;
    }

    // -------------------------------------------------------------------------
    // Tab 0: 应用 (Installed Android Applications)
    // -------------------------------------------------------------------------

    private void renderAppsTab(LinearLayout body) {
        if (cachedData == null && initialLoading) {
            addSpaced(body, loadingCard("正在加载已安装应用与运行状态…"), 12);
            return;
        }
        List<JSONObject> apps = cachedData != null ? cachedData.apps : Collections.<JSONObject>emptyList();
        CompatStatusProbe.Report report = cachedData != null ? cachedData.report : null;

        // Compact M3 3-Tile Overview Strip
        LinearLayout metricsRow = new LinearLayout(this);
        metricsRow.setOrientation(LinearLayout.HORIZONTAL);
        int appCount = apps.size();
        String aotStat = report != null ? (report.aotReadyApps + "/" + report.totalInstalledApps) : "-";
        String memStat = report != null ? (report.memAvailableMb + " MB") : "-";

        addMetricTile(metricsRow, String.valueOf(appCount), "已安装应用", M3_PRIMARY, true, null);
        addMetricTile(metricsRow, aotStat, "AOT 已就绪",
                (report != null && report.aotReadyApps == report.totalInstalledApps) ? M3_OK_FG : M3_WARN_FG,
                true, new View.OnClickListener() {
                    @Override
                    public void onClick(View v) {
                        selectTab(TAB_OPTIMIZE);
                    }
                });
        addMetricTile(metricsRow, memStat, "可用内存",
                (report != null && report.memAvailableMb >= 400) ? M3_OK_FG : M3_WARN_FG,
                false, new View.OnClickListener() {
                    @Override
                    public void onClick(View v) {
                        selectTab(TAB_OPTIMIZE);
                    }
                });
        addSpaced(body, metricsRow, 12);

        // Quick compatibility status strip
        if (report != null) {
            LinearLayout healthStrip = new LinearLayout(this);
            healthStrip.setOrientation(LinearLayout.HORIZONTAL);
            healthStrip.setGravity(Gravity.CENTER_VERTICAL);
            int stripBg = report.errCount > 0 ? M3_ERR_BG : M3_SURFACE_CARD;
            int stripPressed = report.errCount > 0 ? 0xfff8d3d0 : M3_PRESS_LIGHT;
            int stripStroke = report.errCount > 0 ? 0xfff5c2c0 : M3_OUTLINE_VARIANT;
            healthStrip.setBackground(stateBg(stripBg, stripPressed, 14, stripStroke, 1));
            healthStrip.setPadding(dp(14), dp(10), dp(12), dp(10));
            healthStrip.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    selectTab(TAB_STATUS);
                }
            });

            ImageView shield = new ImageView(this);
            shield.setImageDrawable(new MaterialIconDrawable(
                    ICON_STATUS, report.errCount > 0 ? M3_ERR_FG : M3_OK_FG, true, dp(20)));
            LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(dp(22), dp(22));
            slp.rightMargin = dp(10);
            healthStrip.addView(shield, slp);

            LinearLayout hText = new LinearLayout(this);
            hText.setOrientation(LinearLayout.VERTICAL);
            String hHeadline = report.errCount > 0
                    ? ("兼容层异常 · " + report.errCount + " 项需关注")
                    : ("兼容层正常 · " + report.okCount + " 项就绪");
            hText.addView(labelView(hHeadline, 13.5f, report.errCount > 0 ? M3_ERR_FG : M3_ON_SURFACE, true));
            TextView hSub = labelView(report.gpuSummary + " · " + report.codecSummary, 11.5f, M3_ON_SURFACE_VARIANT, false);
            hSub.setSingleLine(true);
            hSub.setEllipsize(TextUtils.TruncateAt.END);
            hText.addView(hSub);
            healthStrip.addView(hText, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

            ImageView chev = new ImageView(this);
            chev.setImageDrawable(new MaterialIconDrawable(ICON_CHEVRON, M3_ON_SURFACE_VARIANT, false, dp(18)));
            healthStrip.addView(chev, new LinearLayout.LayoutParams(dp(20), dp(20)));
            addSpaced(body, healthStrip, 16);
        }

        // Section Header
        LinearLayout headerRow = new LinearLayout(this);
        headerRow.setOrientation(LinearLayout.HORIZONTAL);
        headerRow.setGravity(Gravity.CENTER_VERTICAL);
        headerRow.setPadding(dp(2), 0, dp(2), dp(8));
        headerRow.addView(labelView("已安装应用", 14f, M3_ON_SURFACE_VARIANT, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        headerRow.addView(labelView(appCount + " 个", 12.5f, M3_ON_SURFACE_VARIANT, false));
        body.addView(headerRow);

        if (apps.isEmpty()) {
            LinearLayout empty = m3Card();
            empty.setGravity(Gravity.CENTER_HORIZONTAL);
            empty.setPadding(dp(24), dp(28), dp(24), dp(24));

            FrameLayout iconCircle = new FrameLayout(this);
            iconCircle.setBackground(roundedBg(M3_SECONDARY_CONTAINER, 28, 0, 0));
            ImageView emptyIv = new ImageView(this);
            emptyIv.setImageDrawable(new MaterialIconDrawable(ICON_APPS, M3_PRIMARY, false, dp(26)));
            iconCircle.addView(emptyIv, new FrameLayout.LayoutParams(dp(28), dp(28), Gravity.CENTER));
            LinearLayout.LayoutParams icLp = new LinearLayout.LayoutParams(dp(56), dp(56));
            icLp.bottomMargin = dp(12);
            empty.addView(iconCircle, icLp);

            TextView et = labelView("尚未安装 Android 应用", 16f, M3_ON_SURFACE, true);
            et.setGravity(Gravity.CENTER);
            empty.addView(et);

            TextView es = labelView("前往“安装”分页选择本地 APK，安装器会自动验证签名并编译本机 AOT 缓存。", 13f, M3_ON_SURFACE_VARIANT, false);
            es.setGravity(Gravity.CENTER);
            es.setPadding(0, dp(6), 0, dp(16));
            empty.addView(es);

            Button goInstall = m3FilledButton("选择 APK 安装", new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    selectTab(TAB_INSTALL);
                }
            });
            empty.addView(goInstall, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
            addSpaced(body, empty, 12);
            return;
        }

        for (final JSONObject app : apps) {
            addSpaced(body, buildAppCard(app), 10);
        }
    }

    private LinearLayout buildAppCard(final JSONObject app) {
        final String pkg = app.optString("package");
        final String label = app.optString("label", pkg);
        final String version = app.optString("versionName", "");
        final AppSnapshot snap = cachedData != null ? cachedData.meta.get(pkg) : null;

        LinearLayout card = m3Card();

        LinearLayout top = new LinearLayout(this);
        top.setOrientation(LinearLayout.HORIZONTAL);
        top.setGravity(Gravity.CENTER_VERTICAL);

        FrameLayout iconWrap = new FrameLayout(this);
        iconWrap.setBackground(roundedBg(M3_SURFACE_LOW, 12, M3_OUTLINE_VARIANT, 1));
        final ImageView icon = new ImageView(this);
        icon.setScaleType(ImageView.ScaleType.FIT_CENTER);
        final String iconPath = app.optString("icon", "");
        loadAppIconAsync(icon, iconPath);
        iconWrap.addView(icon, new FrameLayout.LayoutParams(dp(44), dp(44), Gravity.CENTER));
        LinearLayout.LayoutParams iconLp = new LinearLayout.LayoutParams(dp(48), dp(48));
        iconLp.rightMargin = dp(12);
        top.addView(iconWrap, iconLp);

        LinearLayout metaCol = new LinearLayout(this);
        metaCol.setOrientation(LinearLayout.VERTICAL);

        LinearLayout titleLine = new LinearLayout(this);
        titleLine.setOrientation(LinearLayout.HORIZONTAL);
        titleLine.setGravity(Gravity.CENTER_VERTICAL);
        TextView titleTv = labelView(label, 16f, M3_ON_SURFACE, true);
        titleTv.setSingleLine(true);
        titleTv.setEllipsize(TextUtils.TruncateAt.END);
        titleLine.addView(titleTv, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        if (!version.isEmpty()) {
            TextView verTv = labelView("v" + version, 11.5f, M3_ON_SURFACE_VARIANT, false);
            verTv.setPadding(dp(6), 0, 0, 0);
            verTv.setSingleLine(true);
            titleLine.addView(verTv);
        }
        metaCol.addView(titleLine);

        TextView pkgTv = labelView(pkg, 11.5f, M3_ON_SURFACE_VARIANT, false);
        pkgTv.setSingleLine(true);
        pkgTv.setEllipsize(TextUtils.TruncateAt.MIDDLE);
        pkgTv.setPadding(0, dp(1), 0, dp(5));
        metaCol.addView(pkgTv);

        HorizontalScrollView chipScroll = new HorizontalScrollView(this);
        chipScroll.setHorizontalScrollBarEnabled(false);
        LinearLayout chips = new LinearLayout(this);
        chips.setOrientation(LinearLayout.HORIZONTAL);

        boolean aotReady = snap != null ? snap.aotReady : CompatStatusProbe.isAppAotReady(app);
        String aotBadge = snap != null ? snap.aotBadge : CompatStatusProbe.appAotBadge(app);
        addChip(chips, aotBadge, aotReady ? M3_OK_BG : M3_WARN_BG, aotReady ? M3_OK_FG : M3_WARN_FG);

        JSONObject apiPolicy = (cachedData != null && cachedData.report != null)
                ? cachedData.report.apiPolicy : null;
        if (apiPolicy != null) {
            JSONObject perApp = apiPolicy.optJSONObject("per_app");
            int effGlobal = apiPolicy.optInt("effective_global_api", 28);
            boolean pinned = perApp != null && perApp.has(pkg);
            int appApi = pinned ? perApp.optInt(pkg, effGlobal) : effGlobal;
            addChip(chips,
                    (pinned ? "固定 API " : "API ") + appApi,
                    pinned ? M3_INFO_BG : M3_NEUTRAL_BG,
                    pinned ? M3_INFO_FG : M3_NEUTRAL_FG);
        }

        if (snap != null && snap.runBadge != null) {
            int bg = snap.runLevel == -2 ? M3_INFO_BG
                    : (snap.runLevel == -1 ? M3_NEUTRAL_BG : M3_WARN_BG);
            int fg = snap.runLevel == -2 ? M3_INFO_FG
                    : (snap.runLevel == -1 ? M3_NEUTRAL_FG : M3_WARN_FG);
            addChip(chips, snap.runBadge, bg, fg);
        }

        if (snap != null && snap.permSupported > 0) {
            addChip(chips, "权限 " + snap.permGranted + "/" + snap.permSupported, M3_NEUTRAL_BG, M3_NEUTRAL_FG);
        }

        if (snap != null && !snap.notificationsEnabled) {
            addChip(chips, "通知已静音", M3_WARN_BG, M3_WARN_FG);
        }

        chipScroll.addView(chips);
        metaCol.addView(chipScroll);

        top.addView(metaCol, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        card.addView(top);

        // Clean 3-button M3 pill action row
        LinearLayout actions = new LinearLayout(this);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        actions.setPadding(0, dp(12), 0, 0);

        Button openBtn = m3FilledButton("打开", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                if (busy) {
                    Toast.makeText(InstallerActivity.this, "当前有任务正在执行，请稍候。", Toast.LENGTH_SHORT).show();
                    return;
                }
                try {
                    SdAppRegistry.launch(pkg);
                    Toast.makeText(InstallerActivity.this, "正在启动 " + label + "…", Toast.LENGTH_SHORT).show();
                } catch (Exception error) {
                    failure(error);
                }
            }
        });
        Button permBtn = m3TonalButton("权限", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                openPermissionsSubpage(app);
            }
        });
        Button moreBtn = m3OutlinedButton("更多", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                if (busy) {
                    Toast.makeText(InstallerActivity.this, "请等待当前任务完成。", Toast.LENGTH_SHORT).show();
                    return;
                }
                showAppMoreMenu(app, snap);
            }
        });

        LinearLayout.LayoutParams lp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.15f);
        lp1.rightMargin = dp(8);
        LinearLayout.LayoutParams lp2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);
        lp2.rightMargin = dp(8);
        LinearLayout.LayoutParams lp3 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 0.95f);

        actions.addView(openBtn, lp1);
        actions.addView(permBtn, lp2);
        actions.addView(moreBtn, lp3);
        card.addView(actions);

        return card;
    }

    private void loadAppIconAsync(final ImageView target, final String iconPath) {
        if (iconPath == null || iconPath.isEmpty()) {
            target.setTag(null);
            target.setImageDrawable(new MaterialIconDrawable(ICON_APK, M3_PRIMARY, false, dp(24)));
            return;
        }
        Bitmap cached = iconCache.get(iconPath);
        if (cached != null && !cached.isRecycled()) {
            target.setTag(iconPath);
            target.setImageBitmap(cached);
            return;
        }
        target.setTag(iconPath);
        target.setImageDrawable(new MaterialIconDrawable(ICON_APK, M3_PRIMARY, false, dp(24)));
        if (bgExecutor == null || bgExecutor.isShutdown()) return;
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                File f = new File(iconPath);
                if (!f.isFile()) return;
                final Bitmap decoded = BitmapFactory.decodeFile(iconPath);
                if (decoded == null) return;
                iconCache.put(iconPath, decoded);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        if (iconPath.equals(target.getTag())) {
                            target.setImageBitmap(decoded);
                        }
                    }
                });
            }
        });
    }

    private void showAppMoreMenu(final JSONObject app, final AppSnapshot snap) {
        final String pkg = app.optString("package");
        final String label = app.optString("label", pkg);
        final boolean notifOn = snap != null ? snap.notificationsEnabled : readAppNotificationsEnabled(app);

        final String[] items = new String[]{
                "切换运行 API 档位 (28 / 33 / 35)",
                "强制停止运行",
                "清理应用缓存",
                "查看诊断与崩溃日志",
                "重新编译 AOT 缓存",
                notifOn ? "静音 Lipstick 通知" : "开启 Lipstick 通知",
                "权限与通知设置",
                "卸载应用"
        };

        dismissActiveDialog();
        activeDialog = new AlertDialog.Builder(this)
                .setTitle(label)
                .setItems(items, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        if (which == 0) {
                            showAppApiSelectorDialog(pkg, label);
                        } else if (which == 1) {
                            forceStopApp(pkg, label);
                        } else if (which == 2) {
                            clearAppCache(app, label);
                        } else if (which == 3) {
                            showAppDiagnosticLogs(app, label);
                        } else if (which == 4) {
                            compileSingleAppAot(pkg, label);
                        } else if (which == 5) {
                            boolean next = !notifOn;
                            if (writeAppNotificationsEnabled(app, next)) {
                                updateCachedAppPermSnapshot(pkg, null, Boolean.valueOf(next));
                                Toast.makeText(InstallerActivity.this,
                                        label + (next ? " 已开启 Lipstick 通知" : " 已静音 Lipstick 通知"),
                                        Toast.LENGTH_SHORT).show();
                                requestFastAppMetaRefresh();
                            } else {
                                Toast.makeText(InstallerActivity.this, "无法写入通知策略文件", Toast.LENGTH_SHORT).show();
                            }
                        } else if (which == 6) {
                            openPermissionsSubpage(app);
                        } else if (which == 7) {
                            confirmUninstall(pkg, label);
                        }
                    }
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void showAppApiSelectorDialog(final String pkg, final String label) {
        JSONObject pol = (cachedData != null && cachedData.report != null)
                ? cachedData.report.apiPolicy : null;
        int effGlobal = pol != null ? pol.optInt("effective_global_api", 28) : 28;
        JSONObject perApp = pol != null ? pol.optJSONObject("per_app") : null;
        int currentOverride = (perApp != null && perApp.has(pkg)) ? perApp.optInt(pkg, 0) : 0;

        final String[] options = new String[]{
                (currentOverride == 0 ? "● " : "") + "跟随全局默认 (当前 API " + effGlobal + ")",
                (currentOverride == 28 ? "● " : "") + "API 28 · Android 9 (轻量进程，零后台常驻)",
                (currentOverride == 33 ? "● " : "") + "API 33 · Android 13 (原生容器槽位)",
                (currentOverride == 35 ? "● " : "") + "API 35 · Android 15 (原生容器槽位)"
        };
        final String[] values = new String[]{"auto", "28", "33", "35"};

        dismissActiveDialog();
        activeDialog = new AlertDialog.Builder(this)
                .setTitle(label + " · 运行 API 档位")
                .setItems(options, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, final int which) {
                        final String chosen = values[which];
                        bgExecutor.execute(new Runnable() {
                            @Override
                            public void run() {
                                final String raw = NativeHost.setAppApiOverrideSafe(pkg, chosen);
                                postSafe(new Runnable() {
                                    @Override
                                    public void run() {
                                        boolean ok = false;
                                        String msg = "切换失败";
                                        if (raw != null && !raw.isEmpty()) {
                                            try {
                                                JSONObject res = new JSONObject(raw);
                                                ok = res.optBoolean("ok", false);
                                                msg = res.optString("detail", ok ? "已切换" : "切换失败");
                                            } catch (Throwable ignored) {
                                            }
                                        }
                                        Toast.makeText(InstallerActivity.this, msg, Toast.LENGTH_LONG).show();
                                        if (ok) {
                                            requestDashboardRefresh(false);
                                        }
                                    }
                                });
                            }
                        });
                    }
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void forceStopApp(final String pkg, final String label) {
        if (pkg == null || pkg.isEmpty()) return;
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final int stopped = NativeHost.forceStopPackageSafe(pkg);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        String msg = stopped > 0
                                ? (label + " 已强制停止 (" + stopped + " 个进程组)")
                                : (stopped == 0 ? (label + " 当前未运行") : "强制停止调用失败");
                        Toast.makeText(InstallerActivity.this, msg, Toast.LENGTH_SHORT).show();
                        requestFastAppMetaRefresh();
                    }
                });
            }
        });
    }

    private static long deleteCacheChildrenSafe(File dir, String preserveName) {
        if (dir == null || !dir.isDirectory()) return 0L;
        try {
            if (java.nio.file.Files.isSymbolicLink(dir.toPath())) return 0L;
        } catch (Throwable ignored) {
        }
        File[] kids = dir.listFiles();
        if (kids == null) return 0L;
        long freed = 0L;
        for (File child : kids) {
            if (preserveName != null && preserveName.equals(child.getName())) continue;
            try {
                java.nio.file.Path p = child.toPath();
                if (java.nio.file.Files.isSymbolicLink(p)) {
                    child.delete();
                } else if (child.isDirectory()) {
                    freed += deleteCacheChildrenSafe(child, null);
                    child.delete();
                } else if (child.isFile()) {
                    long len = child.length();
                    if (child.delete()) freed += Math.max(0L, len);
                }
            } catch (Throwable ignored) {
            }
        }
        return freed;
    }

    private void clearAppCache(final JSONObject app, final String label) {
        final String dataPath = app.optString("data", "");
        if (dataPath.isEmpty()) {
            Toast.makeText(this, "未找到应用数据目录", Toast.LENGTH_SHORT).show();
            return;
        }
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                File dataDir = new File(dataPath);
                long freed = 0L;
                freed += deleteCacheChildrenSafe(new File(dataDir, "cache"), null);
                freed += deleteCacheChildrenSafe(new File(dataDir, "code_cache"), "compiled-permissions.bin");
                final long totalFreed = freed;
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        Toast.makeText(InstallerActivity.this,
                                totalFreed > 0
                                        ? (label + " 已清理缓存 " + formatFileSize(totalFreed))
                                        : (label + " 缓存已为空"),
                                Toast.LENGTH_SHORT).show();
                    }
                });
            }
        });
    }

    private static String readTailLines(File file, int maxLines, int maxBytes) {
        if (file == null || !file.isFile() || !file.canRead()) return "";
        try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(file, "r")) {
            long len = raf.length();
            long start = Math.max(0L, len - maxBytes);
            raf.seek(start);
            byte[] buf = new byte[(int) (len - start)];
            raf.readFully(buf);
            String text = new String(buf, java.nio.charset.StandardCharsets.UTF_8);
            String[] lines = text.split("\\r?\\n");
            int from = Math.max(0, lines.length - maxLines);
            StringBuilder sb = new StringBuilder();
            for (int i = from; i < lines.length; i++) {
                sb.append(lines[i]).append('\n');
            }
            return sb.toString();
        } catch (Throwable err) {
            return "(读取失败: " + err.getMessage() + ")\n";
        }
    }

    private void showAppDiagnosticLogs(final JSONObject app, final String label) {
        final String pkg = app.optString("package");
        final String dataPath = app.optString("data", "");
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                StringBuilder report = new StringBuilder();
                File logDir = new File("/home/art/data/logs", pkg);
                File latestLog = null;
                if (logDir.isDirectory()) {
                    File[] files = logDir.listFiles();
                    if (files != null) {
                        for (File f : files) {
                            if (f.isFile() && f.getName().endsWith(".log")) {
                                if (latestLog == null || f.lastModified() > latestLog.lastModified()) {
                                    latestLog = f;
                                }
                            }
                        }
                    }
                }
                if (latestLog != null) {
                    report.append("=== 最近运行日志: ").append(latestLog.getName())
                            .append(" (").append(formatFileSize(latestLog.length())).append(") ===\n");
                    report.append(readTailLines(latestLog, 65, 24576));
                } else {
                    report.append("=== 暂无原生运行日志 ===\n");
                }
                final String content = report.toString();
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        ScrollView sv = new ScrollView(InstallerActivity.this);
                        TextView tv = new TextView(InstallerActivity.this);
                        tv.setText(content);
                        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f);
                        tv.setTypeface(Typeface.MONOSPACE);
                        tv.setTextColor(M3_ON_SURFACE);
                        tv.setPadding(dp(16), dp(12), dp(16), dp(12));
                        tv.setTextIsSelectable(true);
                        sv.addView(tv);
                        dismissActiveDialog();
                        activeDialog = new AlertDialog.Builder(InstallerActivity.this)
                                .setTitle(label + " · 诊断日志")
                                .setView(sv)
                                .setNeutralButton("复制日志", new DialogInterface.OnClickListener() {
                                    @Override
                                    public void onClick(DialogInterface dialog, int which) {
                                        try {
                                            android.content.ClipboardManager cm = (android.content.ClipboardManager)
                                                    getSystemService(CLIPBOARD_SERVICE);
                                            if (cm != null) {
                                                cm.setPrimaryClip(android.content.ClipData.newPlainText(
                                                        "SailDroid Log " + pkg, content));
                                                Toast.makeText(InstallerActivity.this,
                                                        "已复制诊断日志到剪贴板", Toast.LENGTH_SHORT).show();
                                            }
                                        } catch (Throwable ignored) {
                                        }
                                    }
                                })
                                .setPositiveButton("关闭", null)
                                .show();
                    }
                });
            }
        });
    }

    // -------------------------------------------------------------------------
    // Tab 1: 安装 (APK File Browser)
    // -------------------------------------------------------------------------

    private void renderInstallTab(LinearLayout body) {
        final File current = browseDir != null ? browseDir : defaultDownloadsDir();
        System.err.println("INSTALLER=browser|directory=" + current.getAbsolutePath());

        final File downloads = defaultDownloadsDir();
        final File homeDir = defaultHomeDir();

        LinearLayout chipRow = new LinearLayout(this);
        chipRow.setOrientation(LinearLayout.HORIZONTAL);
        chipRow.addView(filterChip("下载目录", samePath(current, downloads), true, new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                browseDir = downloads;
                tabDirty[TAB_INSTALL] = true;
                showActiveSurface(true);
            }
        }), chipMarginLp(8));
        chipRow.addView(filterChip("主目录", samePath(current, homeDir), true, new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                browseDir = homeDir;
                tabDirty[TAB_INSTALL] = true;
                showActiveSurface(true);
            }
        }), chipMarginLp(8));
        final File parent = current.getParentFile();
        chipRow.addView(filterChip("↑ 上一级", false, parent != null, new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                if (parent != null) {
                    browseDir = parent;
                    tabDirty[TAB_INSTALL] = true;
                    showActiveSurface(true);
                }
            }
        }), new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        addSpaced(body, chipRow, 10);

        // Current path pill bar
        LinearLayout pathBar = new LinearLayout(this);
        pathBar.setOrientation(LinearLayout.HORIZONTAL);
        pathBar.setGravity(Gravity.CENTER_VERTICAL);
        pathBar.setBackground(roundedBg(M3_SURFACE_LOW, 12, 0, 0));
        pathBar.setPadding(dp(12), dp(9), dp(12), dp(9));
        ImageView pathIv = new ImageView(this);
        pathIv.setImageDrawable(new MaterialIconDrawable(ICON_FOLDER, M3_ON_SURFACE_VARIANT, false, dp(16)));
        LinearLayout.LayoutParams pilp = new LinearLayout.LayoutParams(dp(18), dp(18));
        pilp.rightMargin = dp(8);
        pathBar.addView(pathIv, pilp);
        TextView pathTv = labelView(current.getAbsolutePath(), 12f, M3_ON_SURFACE_VARIANT, false);
        pathTv.setSingleLine(true);
        pathTv.setEllipsize(TextUtils.TruncateAt.START);
        pathBar.addView(pathTv, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        addSpaced(body, pathBar, 12);

        File[] entries = current.listFiles();
        if (entries == null) {
            LinearLayout card = m3Card();
            card.addView(labelView("无法读取此目录", 15f, M3_ON_SURFACE, true));
            TextView sub = labelView("当前用户没有访问此目录的权限，请返回上一级或切换到“下载目录”。", 12.5f, M3_ON_SURFACE_VARIANT, false);
            sub.setPadding(0, dp(4), 0, 0);
            card.addView(sub);
            addSpaced(body, card, 12);
            return;
        }

        List<File> apks = new ArrayList<File>();
        List<File> dirs = new ArrayList<File>();
        for (File entry : entries) {
            String name = entry.getName();
            if (name.startsWith(".")) continue;
            if (entry.isDirectory()) {
                dirs.add(entry);
            } else if (SdAppRegistry.isInstallableFileName(name)) {
                apks.add(entry);
            }
        }
        Comparator<File> byName = new Comparator<File>() {
            @Override
            public int compare(File a, File b) {
                return a.getName().compareToIgnoreCase(b.getName());
            }
        };
        Collections.sort(apks, byName);
        Collections.sort(dirs, byName);

        if (!apks.isEmpty()) {
            TextView apkHead = labelView("可安装的 APK (" + apks.size() + ")", 13.5f, M3_PRIMARY, true);
            apkHead.setPadding(dp(2), 0, dp(2), dp(8));
            body.addView(apkHead);

            LinearLayout apkCard = m3Card();
            apkCard.setPadding(dp(12), dp(6), dp(12), dp(6));
            for (int i = 0; i < apks.size(); i++) {
                final File apk = apks.get(i);
                if (i > 0) apkCard.addView(hairline(M3_SURFACE_LOW));

                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setPadding(dp(4), dp(10), dp(4), dp(10));
                row.setBackground(stateBg(M3_SURFACE_CARD, M3_PRESS_LIGHT, 10, 0, 0));
                row.setOnClickListener(new View.OnClickListener() {
                    @Override
                    public void onClick(View v) {
                        if (busy) {
                            Toast.makeText(InstallerActivity.this, "请等待当前任务完成。", Toast.LENGTH_SHORT).show();
                            return;
                        }
                        confirmInstall(apk);
                    }
                });

                FrameLayout badge = new FrameLayout(this);
                badge.setBackground(roundedBg(M3_SECONDARY_CONTAINER, 10, 0, 0));
                ImageView iv = new ImageView(this);
                iv.setImageDrawable(new MaterialIconDrawable(ICON_APK, M3_PRIMARY, false, dp(20)));
                badge.addView(iv, new FrameLayout.LayoutParams(dp(22), dp(22), Gravity.CENTER));
                LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(dp(40), dp(40));
                blp.rightMargin = dp(12);
                row.addView(badge, blp);

                LinearLayout col = new LinearLayout(this);
                col.setOrientation(LinearLayout.VERTICAL);
                TextView fn = labelView(apk.getName(), 14f, M3_ON_SURFACE, true);
                fn.setMaxLines(2);
                fn.setEllipsize(TextUtils.TruncateAt.MIDDLE);
                col.addView(fn);
                col.addView(labelView(formatFileSize(apk.length()) + " · 点击安装", 11.5f, M3_ON_SURFACE_VARIANT, false));
                row.addView(col, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

                TextView instPill = labelView("安装", 12.5f, M3_ON_PRIMARY, true);
                instPill.setBackground(roundedBg(busy ? M3_OUTLINE : M3_PRIMARY, 14, 0, 0));
                instPill.setPadding(dp(12), dp(5), dp(12), dp(5));
                LinearLayout.LayoutParams plp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                plp.leftMargin = dp(8);
                row.addView(instPill, plp);

                apkCard.addView(row);
            }
            addSpaced(body, apkCard, 14);
        } else {
            LinearLayout emptyApk = m3Card();
            emptyApk.addView(labelView("当前目录未发现 .apk 安装包", 14.5f, M3_ON_SURFACE, true));
            TextView hint = labelView("请浏览下方子目录，或将 APK 放入 ~/Downloads 后点击右上角“刷新”。", 12.5f, M3_ON_SURFACE_VARIANT, false);
            hint.setPadding(0, dp(4), 0, 0);
            emptyApk.addView(hint);
            addSpaced(body, emptyApk, 14);
        }

        if (!dirs.isEmpty()) {
            TextView dirHead = labelView("文件夹 (" + dirs.size() + ")", 13.5f, M3_ON_SURFACE_VARIANT, true);
            dirHead.setPadding(dp(2), 0, dp(2), dp(8));
            body.addView(dirHead);

            LinearLayout dirCard = m3Card();
            dirCard.setPadding(dp(12), dp(4), dp(12), dp(4));
            for (int i = 0; i < dirs.size(); i++) {
                final File dir = dirs.get(i);
                if (i > 0) dirCard.addView(hairline(M3_SURFACE_LOW));

                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setPadding(dp(4), dp(10), dp(4), dp(10));
                row.setBackground(stateBg(M3_SURFACE_CARD, M3_PRESS_LIGHT, 10, 0, 0));
                row.setOnClickListener(new View.OnClickListener() {
                    @Override
                    public void onClick(View v) {
                        browseDir = dir;
                        tabDirty[TAB_INSTALL] = true;
                        showActiveSurface(true);
                    }
                });

                FrameLayout badge = new FrameLayout(this);
                badge.setBackground(roundedBg(M3_SURFACE_LOW, 10, 0, 0));
                ImageView iv = new ImageView(this);
                iv.setImageDrawable(new MaterialIconDrawable(ICON_FOLDER, M3_ON_SURFACE_VARIANT, false, dp(18)));
                badge.addView(iv, new FrameLayout.LayoutParams(dp(20), dp(20), Gravity.CENTER));
                LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(dp(36), dp(36));
                blp.rightMargin = dp(12);
                row.addView(badge, blp);

                TextView dn = labelView(dir.getName(), 14f, M3_ON_SURFACE, false);
                dn.setSingleLine(true);
                dn.setEllipsize(TextUtils.TruncateAt.END);
                row.addView(dn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

                ImageView chev = new ImageView(this);
                chev.setImageDrawable(new MaterialIconDrawable(ICON_CHEVRON, M3_ON_SURFACE_VARIANT, false, dp(18)));
                row.addView(chev, new LinearLayout.LayoutParams(dp(18), dp(18)));

                dirCard.addView(row);
            }
            addSpaced(body, dirCard, 12);
        }
    }

    // -------------------------------------------------------------------------
    // Tab 2: 优化 (Multi-API Engine + AOT Compilation + Memory Control)
    // -------------------------------------------------------------------------

    private void renderMultiApiEngineCard(LinearLayout body, CompatStatusProbe.Report report) {
        JSONObject pol = report != null ? report.apiPolicy : null;
        LinearLayout apiCard = m3Card();

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        head.addView(labelView("多 API 运行时引擎", 16f, M3_ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        int effGlobal = pol != null ? pol.optInt("effective_global_api", 28) : 28;
        int recApi = pol != null ? pol.optInt("recommended_api", 28) : 28;
        String globalMode = pol != null ? pol.optString("global_mode", "auto") : "auto";
        head.addView(semanticPill("当前 API " + effGlobal, CompatStatusProbe.LEVEL_OK));
        apiCard.addView(head);

        String kernelInfo = "宿主机原生 SFOS 接口";
        if (pol != null && pol.optJSONObject("kernel") != null) {
            JSONObject k = pol.optJSONObject("kernel");
            kernelInfo = "内核 " + k.optString("release", "Linux")
                    + " · binderfs:" + (k.optBoolean("binderfs", false) ? "就绪" : "无")
                    + " · Cgroup v2:" + (k.optBoolean("cgroup_v2", false) ? "就绪" : "无")
                    + " · 推荐 API " + recApi;
        }
        TextView sub = labelView(kernelInfo, 12.5f, M3_ON_SURFACE_VARIANT, false);
        sub.setPadding(0, dp(6), 0, dp(10));
        apiCard.addView(sub);

        HorizontalScrollView modeScroll = new HorizontalScrollView(this);
        modeScroll.setHorizontalScrollBarEnabled(false);
        LinearLayout modeRow = new LinearLayout(this);
        modeRow.setOrientation(LinearLayout.HORIZONTAL);

        final String[] labels = new String[]{"自动匹配", "API 28 (轻量)", "API 33", "API 35"};
        final String[] modes = new String[]{"auto", "manual", "manual", "manual"};
        final int[] apis = new int[]{recApi, 28, 33, 35};
        for (int i = 0; i < labels.length; i++) {
            final String targetMode = modes[i];
            final int targetApi = apis[i];
            boolean selected = ("auto".equals(targetMode) && "auto".equals(globalMode))
                    || ("manual".equals(targetMode) && "manual".equals(globalMode)
                        && effGlobal == targetApi);
            TextView chip = labelView(labels[i], 12.5f,
                    selected ? M3_ON_PRIMARY : M3_PRIMARY, true);
            chip.setBackground(stateBg(
                    selected ? M3_PRIMARY : M3_SECONDARY_CONTAINER,
                    selected ? M3_PRIMARY_PRESSED : M3_SECONDARY_PRESSED,
                    14, 0, 0));
            chip.setPadding(dp(12), dp(7), dp(12), dp(7));
            LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            if (i > 0) clp.leftMargin = dp(8);
            chip.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    applyGlobalApiPolicy(targetMode, targetApi);
                }
            });
            modeRow.addView(chip, clp);
        }
        modeScroll.addView(modeRow);
        apiCard.addView(modeScroll);

        JSONArray slots = pol != null ? pol.optJSONArray("slots") : null;
        if (slots != null && slots.length() > 0) {
            View div = hairline(M3_SURFACE_LOW);
            LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
            dlp.topMargin = dp(10);
            dlp.bottomMargin = dp(6);
            apiCard.addView(div, dlp);

            for (int i = 0; i < slots.length(); i++) {
                final JSONObject s = slots.optJSONObject(i);
                if (s == null) continue;
                final String slotId = s.optString("slot_id", "api28");
                final int sApi = s.optInt("api", 28);
                final boolean eligible = s.optBoolean("kernel_eligible", false);
                final boolean installed = s.optBoolean("installed", false);
                final boolean running = s.optBoolean("running", false);
                final String blockReason = s.optString("block_reason", "");

                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setPadding(0, dp(6), 0, dp(6));

                LinearLayout infoCol = new LinearLayout(this);
                infoCol.setOrientation(LinearLayout.VERTICAL);
                infoCol.addView(labelView("API " + sApi + " · " + s.optString("android_name", slotId),
                        13.5f, M3_ON_SURFACE, true));
                String detailLine;
                if (!eligible) {
                    detailLine = "不可用: " + blockReason;
                } else if (!installed) {
                    detailLine = "内核已满足条件 · 尚未安装 saildroid-slot-" + slotId + " 槽位包";
                } else if (sApi == 28) {
                    detailLine = "内置轻量槽位 · 按需启动，后台零常驻";
                } else {
                    detailLine = running ? "原生容器运行中 · 可随时停止释放内存" : "原生容器已安装 · 待命";
                }
                infoCol.addView(labelView(detailLine, 11.5f, M3_ON_SURFACE_VARIANT, false));
                row.addView(infoCol, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

                if (sApi != 28 && eligible && installed) {
                    final String action = running ? "stop" : "start";
                    TextView ctlChip = labelView(running ? "停止" : "启动", 12f,
                            running ? M3_WARN_FG : M3_PRIMARY, true);
                    ctlChip.setBackground(stateBg(
                            running ? M3_WARN_BG : M3_SECONDARY_CONTAINER,
                            M3_PRESS_LIGHT, 12, 0, 0));
                    ctlChip.setPadding(dp(11), dp(5), dp(11), dp(5));
                    ctlChip.setOnClickListener(new View.OnClickListener() {
                        @Override
                        public void onClick(View v) {
                            controlSlotAsync(slotId, action);
                        }
                    });
                    row.addView(ctlChip);
                } else {
                    int lvl = !eligible ? CompatStatusProbe.LEVEL_ERR
                            : (installed ? CompatStatusProbe.LEVEL_OK : CompatStatusProbe.LEVEL_WARN);
                    String badge = !eligible ? "受限" : (installed ? "就绪" : "未安装");
                    row.addView(semanticPill(badge, lvl));
                }
                apiCard.addView(row);
            }
        }
        addSpaced(body, apiCard, 12);
    }

    private void applyGlobalApiPolicy(final String mode, final int api) {
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final String raw = NativeHost.setGlobalApiPolicySafe(mode, api);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        boolean ok = false;
                        String msg = "切换失败";
                        if (raw != null && !raw.isEmpty()) {
                            try {
                                JSONObject res = new JSONObject(raw);
                                ok = res.optBoolean("ok", false);
                                msg = res.optString("detail", ok ? "已切换" : "切换失败");
                            } catch (Throwable ignored) {
                            }
                        }
                        Toast.makeText(InstallerActivity.this, msg, Toast.LENGTH_LONG).show();
                        if (ok) requestDashboardRefresh(false);
                    }
                });
            }
        });
    }

    private void controlSlotAsync(final String slotId, final String action) {
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final String raw = NativeHost.controlRuntimeSlotSafe(slotId, action);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        boolean ok = false;
                        String msg = "操作失败";
                        if (raw != null && !raw.isEmpty()) {
                            try {
                                JSONObject res = new JSONObject(raw);
                                ok = res.optBoolean("ok", false);
                                msg = res.optString("detail", ok ? "已完成" : "操作失败");
                            } catch (Throwable ignored) {
                            }
                        }
                        Toast.makeText(InstallerActivity.this, msg, Toast.LENGTH_LONG).show();
                        if (ok) requestDashboardRefresh(false);
                    }
                });
            }
        });
    }

    private void renderOptimizeTab(LinearLayout body) {
        if (cachedData == null && initialLoading) {
            addSpaced(body, loadingCard("正在检测 AOT 缓存与系统内存状态…"), 12);
            return;
        }
        List<JSONObject> apps = cachedData != null ? cachedData.apps : Collections.<JSONObject>emptyList();
        CompatStatusProbe.Report report = cachedData != null ? cachedData.report : null;

        // Card 0: Multi-API Runtime Engine Switcher (API 28 / 33 / 35)
        renderMultiApiEngineCard(body, report);

        // Card 1: Memory & 3-Tier Background Guard
        LinearLayout memCard = m3Card();
        LinearLayout memHead = new LinearLayout(this);
        memHead.setOrientation(LinearLayout.HORIZONTAL);
        memHead.setGravity(Gravity.CENTER_VERTICAL);
        memHead.addView(labelView("内存与三级墓碑守护", 16f, M3_ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        if (report != null) {
            int level = report.memAvailableMb >= 400 ? CompatStatusProbe.LEVEL_OK
                    : (report.memAvailableMb >= 180 ? CompatStatusProbe.LEVEL_WARN : CompatStatusProbe.LEVEL_ERR);
            memHead.addView(semanticPill("可用 " + report.memAvailableMb + " MB", level));
        }
        memCard.addView(memHead);

        if (report != null) {
            long total = Math.max(1L, report.memTotalMb);
            long used = Math.max(0L, total - report.memAvailableMb);
            float ratio = Math.min(1f, Math.max(0.02f, (float) used / (float) total));
            int barColor = report.memAvailableMb >= 400 ? M3_PRIMARY
                    : (report.memAvailableMb >= 180 ? M3_WARN_FG : M3_ERR_FG);

            TextView ramMeta = labelView(
                    "已用 " + used + " MB / 共 " + report.memTotalMb + " MB · Swap " + report.swapTotalMb + " MB",
                    12.5f, M3_ON_SURFACE_VARIANT, false);
            ramMeta.setPadding(0, dp(8), 0, dp(6));
            memCard.addView(ramMeta);

            memCard.addView(m3ProgressBar(ratio, barColor));

            LinearLayout sessRow = new LinearLayout(this);
            sessRow.setOrientation(LinearLayout.HORIZONTAL);
            sessRow.setPadding(0, dp(12), 0, dp(12));
            addSubStatBox(sessRow, String.valueOf(report.activeApps), "活跃运行", M3_PRIMARY, true);
            addSubStatBox(sessRow, String.valueOf(report.frozenApps), "后台冻结", M3_ON_SURFACE, true);
            addSubStatBox(sessRow, String.valueOf(report.tombstonedApps), "墓碑休眠", M3_WARN_FG, false);
            memCard.addView(sessRow);
        }

        Button reclaimBtn = m3TonalButton("立即释放后台内存", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                reclaimMemoryNow();
            }
        });
        memCard.addView(reclaimBtn, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        addSpaced(body, memCard, 12);

        // Card 2: Local ART AOT Compilation
        LinearLayout aotCard = m3Card();
        LinearLayout aotHead = new LinearLayout(this);
        aotHead.setOrientation(LinearLayout.HORIZONTAL);
        aotHead.setGravity(Gravity.CENTER_VERTICAL);
        aotHead.addView(labelView("ART 本地 AOT 编译加速", 16f, M3_ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        if (report != null) {
            boolean allOk = report.aotReadyApps == report.totalInstalledApps;
            aotHead.addView(semanticPill(
                    "就绪 " + report.aotReadyApps + "/" + report.totalInstalledApps,
                    allOk ? CompatStatusProbe.LEVEL_OK : CompatStatusProbe.LEVEL_WARN));
        }
        aotCard.addView(aotHead);

        TextView aotDesc = labelView(
                "使用本机 arm64 dex2oat 预编译字节码，可大幅加快冷启动速度并减少运行时 JIT 内存开销。",
                12.5f, M3_ON_SURFACE_VARIANT, false);
        aotDesc.setLineSpacing(dp(2), 1.0f);
        aotDesc.setPadding(0, dp(6), 0, dp(12));
        aotCard.addView(aotDesc);

        LinearLayout aotBtns = new LinearLayout(this);
        aotBtns.setOrientation(LinearLayout.HORIZONTAL);
        Button missingBtn = m3TonalButton("仅编缺失项", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                compileAllAot(true);
            }
        });
        Button rebuildBtn = m3FilledButton("全量重编 AOT", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                compileAllAot(false);
            }
        });
        LinearLayout.LayoutParams ab1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        ab1.rightMargin = dp(8);
        LinearLayout.LayoutParams ab2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        aotBtns.addView(missingBtn, ab1);
        aotBtns.addView(rebuildBtn, ab2);
        aotCard.addView(aotBtns);

        if (!apps.isEmpty()) {
            View div = hairline(M3_SURFACE_LOW);
            LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(1)));
            dlp.topMargin = dp(14);
            dlp.bottomMargin = dp(6);
            aotCard.addView(div, dlp);

            for (int i = 0; i < apps.size(); i++) {
                final JSONObject app = apps.get(i);
                final String pkg = app.optString("package");
                final String label = app.optString("label", pkg);
                final AppSnapshot snap = cachedData != null ? cachedData.meta.get(pkg) : null;
                boolean ready = snap != null ? snap.aotReady : CompatStatusProbe.isAppAotReady(app);
                String badge = snap != null ? snap.aotBadge : CompatStatusProbe.appAotBadge(app);

                if (i > 0) aotCard.addView(hairline(M3_SURFACE_LOW));

                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setPadding(0, dp(9), 0, dp(9));

                LinearLayout info = new LinearLayout(this);
                info.setOrientation(LinearLayout.VERTICAL);
                TextView nameTv = labelView(label, 14f, M3_ON_SURFACE, true);
                nameTv.setSingleLine(true);
                nameTv.setEllipsize(TextUtils.TruncateAt.END);
                info.addView(nameTv);
                TextView stTv = labelView(badge, 11.5f, ready ? M3_OK_FG : M3_WARN_FG, false);
                stTv.setPadding(0, dp(2), 0, 0);
                info.addView(stTv);
                row.addView(info, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

                TextView compileChip = labelView(ready ? "重编" : "编译", 12.5f, M3_PRIMARY, true);
                compileChip.setBackground(stateBg(M3_SECONDARY_CONTAINER, M3_SECONDARY_PRESSED, 14, 0, 0));
                compileChip.setPadding(dp(12), dp(6), dp(12), dp(6));
                compileChip.setAlpha(busy ? 0.45f : 1.0f);
                compileChip.setOnClickListener(new View.OnClickListener() {
                    @Override
                    public void onClick(View v) {
                        compileSingleAppAot(pkg, label);
                    }
                });
                row.addView(compileChip);

                aotCard.addView(row);
            }
        }
        addSpaced(body, aotCard, 12);
    }

    // -------------------------------------------------------------------------
    // Tab 3: 状态 (Live Compatibility Diagnostics)
    // -------------------------------------------------------------------------

    private void renderStatusTab(LinearLayout body) {
        if (cachedData == null || cachedData.report == null) {
            addSpaced(body, loadingCard("正在采集硬件桥接、编解码器与内核能力矩阵…"), 12);
            return;
        }
        CompatStatusProbe.Report report = cachedData.report;

        LinearLayout banner = new LinearLayout(this);
        banner.setOrientation(LinearLayout.VERTICAL);
        int bg = report.errCount > 0 ? M3_ERR_BG : M3_OK_BG;
        int fg = report.errCount > 0 ? M3_ERR_FG : M3_OK_FG;
        banner.setBackground(roundedBg(bg, 16, 0, 0));
        banner.setPadding(dp(16), dp(14), dp(16), dp(14));

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        ImageView iv = new ImageView(this);
        iv.setImageDrawable(new MaterialIconDrawable(ICON_STATUS, fg, true, dp(24)));
        LinearLayout.LayoutParams ilp = new LinearLayout.LayoutParams(dp(26), dp(26));
        ilp.rightMargin = dp(10);
        head.addView(iv, ilp);
        head.addView(labelView(report.headline, 15.5f, fg, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        banner.addView(head);

        TextView sub = labelView(report.subheadline, 12.5f, M3_ON_SURFACE_VARIANT, false);
        sub.setPadding(0, dp(6), 0, dp(10));
        banner.addView(sub);

        LinearLayout summaryChips = new LinearLayout(this);
        summaryChips.setOrientation(LinearLayout.HORIZONTAL);
        addChip(summaryChips, "正常 " + report.okCount, M3_SURFACE_CARD, M3_OK_FG);
        if (report.warnCount > 0) {
            addChip(summaryChips, "提示 " + report.warnCount, M3_SURFACE_CARD, M3_WARN_FG);
        }
        if (report.errCount > 0) {
            addChip(summaryChips, "异常 " + report.errCount, M3_SURFACE_CARD, M3_ERR_FG);
        }
        banner.addView(summaryChips);
        addSpaced(body, banner, 12);

        for (CompatStatusProbe.StatusSection section : report.sections) {
            LinearLayout card = m3Card();
            TextView secTitle = labelView(section.title, 14f, M3_PRIMARY, true);
            secTitle.setPadding(0, 0, 0, dp(8));
            card.addView(secTitle);

            for (int i = 0; i < section.items.size(); i++) {
                CompatStatusProbe.StatusItem item = section.items.get(i);
                if (i > 0) {
                    View div = hairline(M3_SURFACE_LOW);
                    LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                            ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(1)));
                    dlp.topMargin = dp(10);
                    dlp.bottomMargin = dp(10);
                    card.addView(div, dlp);
                }

                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                TextView lbl = labelView(item.label, 14f, M3_ON_SURFACE, true);
                lbl.setPadding(0, 0, dp(8), 0);
                row.addView(lbl, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
                row.addView(semanticPill(item.badge, item.level));
                card.addView(row);

                TextView detail = labelView(item.detail, 12f, M3_ON_SURFACE_VARIANT, false);
                detail.setLineSpacing(dp(2), 1.0f);
                detail.setPadding(0, dp(4), 0, 0);
                card.addView(detail);
            }
            addSpaced(body, card, 10);
        }
    }

    // -------------------------------------------------------------------------
    // Subpage: App Permissions & Lipstick Notification Policy
    // -------------------------------------------------------------------------

    private void openPermissionsSubpage(final JSONObject app) {
        subpagePermissionApp = app;
        subpagePermSummary = null;
        subpagePermLoading = true;
        permSyncPending = 0;
        permSyncBadgeView = null;
        final int gen = ++permGeneration;
        showActiveSurface(true);

        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    final AppPermissionManager.AppPermissionSummary summary = AppPermissionManager.inspect(app);
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            if (gen != permGeneration || subpagePermissionApp == null) return;
                            subpagePermSummary = summary;
                            subpagePermLoading = false;
                            updateCachedAppPermSnapshot(summary.packageName, summary, null);
                            showActiveSurface(false);
                        }
                    });
                } catch (final Exception error) {
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            if (gen != permGeneration) return;
                            subpagePermLoading = false;
                            subpagePermissionApp = null;
                            showActiveSurface(false);
                            failure(error);
                        }
                    });
                }
            }
        });
    }

    private void refreshPermissionsSubpageQuietly(final JSONObject app) {
        final int gen = ++permGeneration;
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    final AppPermissionManager.AppPermissionSummary summary = AppPermissionManager.inspect(app);
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            if (gen != permGeneration || subpagePermissionApp == null) return;
                            if (!summary.packageName.equals(subpagePermissionApp.optString("package"))) return;
                            subpagePermSummary = summary;
                            subpagePermLoading = false;
                            updateCachedAppPermSnapshot(summary.packageName, summary, null);
                            showActiveSurface(false);
                        }
                    });
                } catch (Throwable ignored) {
                }
            }
        });
    }

    private void setPermSyncBadge(String text, int level) {
        if (permSyncBadgeView == null) return;
        int bg = level == CompatStatusProbe.LEVEL_OK ? M3_OK_BG
                : (level == CompatStatusProbe.LEVEL_WARN ? M3_WARN_BG : M3_INFO_BG);
        int fg = level == CompatStatusProbe.LEVEL_OK ? M3_OK_FG
                : (level == CompatStatusProbe.LEVEL_WARN ? M3_WARN_FG : M3_INFO_FG);
        setTextIfChanged(permSyncBadgeView, text);
        permSyncBadgeView.setTextColor(fg);
        permSyncBadgeView.setBackground(roundedBg(bg, 10, 0, 0));
    }

    private void persistPermissionsImmediately(final JSONObject app, final Map<String, String> updates,
                                               final boolean announceToast) {
        if (updates == null || updates.isEmpty()) return;
        final String pkg = app.optString("package");
        permSyncPending++;
        setPermSyncBadge("同步中…", -1);
        final int gen = permGeneration;
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                boolean brokerOk = false;
                AppPermissionManager.AppPermissionSummary refreshed = null;
                Exception saveErr = null;
                try {
                    brokerOk = AppPermissionManager.updatePermissions(app, updates);
                    refreshed = AppPermissionManager.inspect(app);
                } catch (Exception err) {
                    saveErr = err;
                }
                final boolean finalBrokerOk = brokerOk;
                final AppPermissionManager.AppPermissionSummary finalSummary = refreshed;
                final Exception finalErr = saveErr;
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        permSyncPending = Math.max(0, permSyncPending - 1);
                        if (finalErr != null) {
                            setPermSyncBadge("同步失败", CompatStatusProbe.LEVEL_WARN);
                            failure(finalErr);
                            return;
                        }
                        if (finalSummary != null) {
                            updateCachedAppPermSnapshot(pkg, finalSummary, null);
                            if (subpagePermissionApp != null
                                    && pkg.equals(subpagePermissionApp.optString("package"))
                                    && gen == permGeneration) {
                                subpagePermSummary = finalSummary;
                            }
                        }
                        if (permSyncPending == 0) {
                            setPermSyncBadge(finalBrokerOk ? "Lipstick 已同步" : "本地已保存",
                                    finalBrokerOk ? CompatStatusProbe.LEVEL_OK : CompatStatusProbe.LEVEL_WARN);
                        }
                        if (announceToast) {
                            Toast.makeText(InstallerActivity.this,
                                    finalBrokerOk ? "权限已即时同步至 SFOS 系统服务" : "权限已即时保存（本地模式）",
                                    Toast.LENGTH_SHORT).show();
                        }
                    }
                });
            }
        });
    }

    private void renderPermissionsSubpage(LinearLayout body, final JSONObject app) {
        final String pkg = app.optString("package");

        // Card 1: Per-app Sailfish Lipstick Notification Switch
        LinearLayout notifCard = m3Card();
        LinearLayout notifRow = new LinearLayout(this);
        notifRow.setOrientation(LinearLayout.HORIZONTAL);
        notifRow.setGravity(Gravity.CENTER_VERTICAL);

        LinearLayout notifLeft = new LinearLayout(this);
        notifLeft.setOrientation(LinearLayout.VERTICAL);
        notifLeft.addView(labelView("Sailfish 原生通知转发", 15f, M3_ON_SURFACE, true));
        TextView nSub = labelView("允许此应用将 Android 通知推送到 Lipstick 系统通知栏", 12f, M3_ON_SURFACE_VARIANT, false);
        nSub.setPadding(0, dp(2), dp(8), 0);
        notifLeft.addView(nSub);
        notifRow.addView(notifLeft, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        Switch notifSwitch = m3Switch(readAppNotificationsEnabled(app));
        notifSwitch.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
            @Override
            public void onCheckedChanged(CompoundButton buttonView, boolean isChecked) {
                if (writeAppNotificationsEnabled(app, isChecked)) {
                    updateCachedAppPermSnapshot(pkg, null, Boolean.valueOf(isChecked));
                    Toast.makeText(InstallerActivity.this,
                            isChecked ? "已开启 Lipstick 通知" : "已静音 Lipstick 通知",
                            Toast.LENGTH_SHORT).show();
                } else {
                    Toast.makeText(InstallerActivity.this, "保存通知策略失败", Toast.LENGTH_SHORT).show();
                }
            }
        });
        notifRow.addView(notifSwitch);
        notifCard.addView(notifRow);
        addSpaced(body, notifCard, 12);

        // Card 1b: App Lifecycle & Diagnostics Quick Actions
        final String appLabel = app.optString("label", pkg);
        LinearLayout opsCard = m3Card();
        opsCard.addView(labelView("进程控制与诊断", 14.5f, M3_ON_SURFACE, true));
        LinearLayout opsRow = new LinearLayout(this);
        opsRow.setOrientation(LinearLayout.HORIZONTAL);
        opsRow.setPadding(0, dp(10), 0, 0);
        Button stopBtn = m3OutlinedButton("强制停止", new View.OnClickListener() {
            @Override public void onClick(View v) { forceStopApp(pkg, appLabel); }
        });
        Button cacheBtn = m3OutlinedButton("清理缓存", new View.OnClickListener() {
            @Override public void onClick(View v) { clearAppCache(app, appLabel); }
        });
        Button logBtn = m3OutlinedButton("查看日志", new View.OnClickListener() {
            @Override public void onClick(View v) { showAppDiagnosticLogs(app, appLabel); }
        });
        LinearLayout.LayoutParams op1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        op1.rightMargin = dp(8);
        LinearLayout.LayoutParams op2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        op2.rightMargin = dp(8);
        LinearLayout.LayoutParams op3 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        opsRow.addView(stopBtn, op1);
        opsRow.addView(cacheBtn, op2);
        opsRow.addView(logBtn, op3);
        opsCard.addView(opsRow);
        addSpaced(body, opsCard, 12);

        if (subpagePermLoading || subpagePermSummary == null) {
            addSpaced(body, loadingCard("正在读取应用权限清单与 SFOS 授权状态…"), 12);
            return;
        }

        final AppPermissionManager.AppPermissionSummary summary = subpagePermSummary;
        final Map<String, Switch> switches = new LinkedHashMap<String, Switch>();
        final Map<String, CheckBox> askBoxes = new LinkedHashMap<String, CheckBox>();

        LinearLayout permCard = m3Card();
        LinearLayout pHead = new LinearLayout(this);
        pHead.setOrientation(LinearLayout.HORIZONTAL);
        pHead.setGravity(Gravity.CENTER_VERTICAL);
        pHead.addView(labelView("SFOS 受控系统权限", 15.5f, M3_ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        permSyncBadgeView = semanticPill(
                summary.sfosBrokerOnline ? "Lipstick 已同步" : "本地同步",
                summary.sfosBrokerOnline ? CompatStatusProbe.LEVEL_OK : CompatStatusProbe.LEVEL_WARN);
        pHead.addView(permSyncBadgeView);
        permCard.addView(pHead);

        TextView pHint = labelView(
                "所有开关切换后立即生效并自动同步至 Sailfish OS 权限服务；勾选“未固定”将在应用下次请求时弹出原生确认窗。",
                12f, M3_ON_SURFACE_VARIANT, false);
        pHint.setLineSpacing(dp(2), 1.0f);
        pHint.setPadding(0, dp(6), 0, dp(8));
        permCard.addView(pHint);

        int supportedShown = 0;
        for (final AppPermissionManager.PermissionEntry entry : summary.entries) {
            if (!entry.supported) continue;
            supportedShown++;
            View div = hairline(M3_SURFACE_LOW);
            LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(1)));
            dlp.topMargin = dp(8);
            dlp.bottomMargin = dp(8);
            permCard.addView(div, dlp);

            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);

            LinearLayout left = new LinearLayout(this);
            left.setOrientation(LinearLayout.VERTICAL);
            left.addView(labelView(entry.title, 14f, M3_ON_SURFACE, true));
            TextView note = labelView(entry.sfosBridgeNote, 11.5f, M3_ON_SURFACE_VARIANT, false);
            note.setPadding(0, dp(2), dp(8), 0);
            left.addView(note);
            row.addView(left, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

            final Switch toggle = m3Switch(entry.isGranted());
            switches.put(entry.name, toggle);
            row.addView(toggle);
            permCard.addView(row);

            final CheckBox askBox = new CheckBox(this);
            askBox.setText("未固定（下次请求时弹出 SFOS 确认窗）");
            askBox.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
            askBox.setTextColor(M3_ON_SURFACE_VARIANT);
            askBox.setButtonTintList(checkedColorStateList(M3_PRIMARY, M3_ON_SURFACE_VARIANT));
            askBox.setChecked("ask".equals(entry.state));
            toggle.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
                @Override
                public void onCheckedChanged(CompoundButton buttonView, boolean isChecked) {
                    if (bindingPermControls) return;
                    bindingPermControls = true;
                    try {
                        if (isChecked) askBox.setChecked(false);
                    } finally {
                        bindingPermControls = false;
                    }
                    Map<String, String> single = new LinkedHashMap<String, String>(2);
                    single.put(entry.name, isChecked ? "granted" : (askBox.isChecked() ? "default" : "denied"));
                    persistPermissionsImmediately(app, single, false);
                }
            });
            askBox.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
                @Override
                public void onCheckedChanged(CompoundButton buttonView, boolean isChecked) {
                    if (bindingPermControls) return;
                    bindingPermControls = true;
                    try {
                        if (isChecked) toggle.setChecked(false);
                    } finally {
                        bindingPermControls = false;
                    }
                    Map<String, String> single = new LinkedHashMap<String, String>(2);
                    single.put(entry.name, toggle.isChecked() ? "granted" : (isChecked ? "default" : "denied"));
                    persistPermissionsImmediately(app, single, false);
                }
            });
            askBoxes.put(entry.name, askBox);
            permCard.addView(askBox);
        }

        if (supportedShown == 0) {
            TextView none = labelView("此应用未声明摄像头、麦克风、共享存储或 SIP 等需要 SFOS 授权的敏感权限。", 13f, M3_ON_SURFACE_VARIANT, false);
            none.setPadding(0, dp(4), 0, 0);
            permCard.addView(none);
        } else {
            LinearLayout btnRow = new LinearLayout(this);
            btnRow.setOrientation(LinearLayout.HORIZONTAL);
            btnRow.setPadding(0, dp(14), 0, 0);

            Button grantAll = m3OutlinedButton("全部允许", new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    Map<String, String> updates = new LinkedHashMap<String, String>();
                    bindingPermControls = true;
                    try {
                        for (Map.Entry<String, Switch> e : switches.entrySet()) {
                            e.getValue().setChecked(true);
                            if (askBoxes.get(e.getKey()) != null) askBoxes.get(e.getKey()).setChecked(false);
                            updates.put(e.getKey(), "granted");
                        }
                    } finally {
                        bindingPermControls = false;
                    }
                    persistPermissionsImmediately(app, updates, true);
                }
            });
            Button askAll = m3OutlinedButton("全部重询", new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    Map<String, String> updates = new LinkedHashMap<String, String>();
                    bindingPermControls = true;
                    try {
                        for (Map.Entry<String, Switch> e : switches.entrySet()) {
                            e.getValue().setChecked(false);
                            if (askBoxes.get(e.getKey()) != null) askBoxes.get(e.getKey()).setChecked(true);
                            updates.put(e.getKey(), "default");
                        }
                    } finally {
                        bindingPermControls = false;
                    }
                    persistPermissionsImmediately(app, updates, true);
                }
            });
            Button save = m3FilledButton("强制重同步", new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    final Map<String, String> updates = new LinkedHashMap<String, String>();
                    for (Map.Entry<String, Switch> e : switches.entrySet()) {
                        String perm = e.getKey();
                        boolean granted = e.getValue().isChecked();
                        boolean ask = askBoxes.get(perm) != null && askBoxes.get(perm).isChecked();
                        updates.put(perm, granted ? "granted" : (ask ? "default" : "denied"));
                    }
                    persistPermissionsImmediately(app, updates, true);
                }
            });

            LinearLayout.LayoutParams s1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            s1.rightMargin = dp(8);
            LinearLayout.LayoutParams s2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            s2.rightMargin = dp(8);
            LinearLayout.LayoutParams s3 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.2f);
            btnRow.addView(grantAll, s1);
            btnRow.addView(askAll, s2);
            btnRow.addView(save, s3);
            permCard.addView(btnRow);
        }
        addSpaced(body, permCard, 12);

        if (summary.isolatedCount > 0) {
            LinearLayout isoCard = m3Card();
            isoCard.addView(labelView("SFOS 隐私安全隔离项 (" + summary.isolatedCount + ")", 14.5f, M3_ON_SURFACE, true));
            TextView isoSub = labelView("以下权限已由 SailDroid 沙箱默认拒绝，不会暴露宿主隐私数据：", 12f, M3_ON_SURFACE_VARIANT, false);
            isoSub.setPadding(0, dp(3), 0, dp(6));
            isoCard.addView(isoSub);
            for (AppPermissionManager.PermissionEntry entry : summary.entries) {
                if (entry.supported) continue;
                TextView row = labelView("• " + entry.title, 12.5f, M3_ON_SURFACE_VARIANT, false);
                row.setPadding(0, dp(3), 0, 0);
                isoCard.addView(row);
            }
            addSpaced(body, isoCard, 12);
        }

        TextView footer = labelView("包名: " + pkg, 11.5f, M3_ON_SURFACE_VARIANT, false);
        footer.setPadding(dp(4), 0, dp(4), 0);
        body.addView(footer);
    }

    // -------------------------------------------------------------------------
    // Async Operations (Install, Uninstall, AOT, Memory Reclaim)
    // -------------------------------------------------------------------------

    private void setBusy(boolean state, String message) {
        boolean changed = (busy != state);
        busy = state;
        busyMessage = message == null ? "" : message;
        if (changed) markAllTabsDirty();
        if (subpagePermissionApp == null) {
            showActiveSurface(false);
        } else {
            updateBusyBanner();
        }
    }

    private void updateBusyMessage(final String message) {
        postSafe(new Runnable() {
            @Override
            public void run() {
                busyMessage = message == null ? "" : message;
                if (busy) setTextIfChanged(busyTextView, busyMessage);
            }
        });
    }

    private static void cleanupStagedApkIfTemporary(File file) {
        if (file == null) return;
        try {
            String canon = file.getCanonicalPath();
            String stagingRoot = new File("/var/tmp/saildroid-install-staging").getCanonicalPath();
            if (canon.startsWith(stagingRoot + File.separator)) {
                File parent = file.getParentFile();
                SdAppRegistry.deleteTree(file);
                if (parent != null && !parent.getCanonicalPath().equals(stagingRoot)
                        && parent.getCanonicalPath().startsWith(stagingRoot + File.separator)) {
                    String[] rest = parent.list();
                    if (rest == null || rest.length == 0) parent.delete();
                }
            }
        } catch (Throwable ignored) {
        }
    }

    private void confirmInstall(final File file) {
        if (busy) return;
        dismissActiveDialog();
        System.err.println("INSTALLER=confirm|file=" + file.getName());
        String sizeInfo;
        if (file.isDirectory()) {
            File[] parts = file.listFiles();
            int count = 0;
            long total = 0;
            if (parts != null) {
                for (File p : parts) {
                    if (p.isFile() && p.length() >= 64) { count++; total += p.length(); }
                }
            }
            sizeInfo = " (" + count + " 个分包, " + formatFileSize(total) + ")";
        } else {
            sizeInfo = file.isFile() ? (" (" + formatFileSize(file.length()) + ")") : "";
        }
        String detail = file.getName()
                + sizeInfo
                + "\n\n安装过程将校验 APK 签名并自动为本机编译 arm64 AOT 缓存。";
        activeDialog = new AlertDialog.Builder(this)
                .setTitle("安装 Android 应用")
                .setMessage(detail)
                .setNegativeButton("取消", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        cleanupStagedApkIfTemporary(file);
                    }
                })
                .setPositiveButton("安装", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        installApk(file);
                    }
                })
                .show();
    }

    private void installApk(final File file) {
        if (busy) return;
        subpagePermissionApp = null;
        activeTab = TAB_APPS;
        setBusy(true, "正在读取安装包并准备本地 AOT 编译…");
        final TaskProgressDialog progressDialog = showProgressDialog(
                "正在安装应用", file.getName(), "正在读取安装包并准备本机 AOT 编译…");
        taskExecutor.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    final JSONObject installed = SdAppRegistry.install(
                            file, new SdAppRegistry.Progress() {
                                @Override
                                public void update(String message) {
                                    updateProgressUi(progressDialog, new SdAppRegistry.ProgressInfo(
                                            "install", message, "", 0, true, 0));
                                }

                                @Override
                                public void update(SdAppRegistry.ProgressInfo info) {
                                    updateProgressUi(progressDialog, info);
                                }
                            });
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            dismissProgressDialog();
                            setBusy(false, "");
                            JSONObject aot = installed.optJSONObject("installAot");
                            String suffix = (aot != null && "ready".equals(aot.optString("status")))
                                    ? (" · AOT (" + aot.optString("filter", "quicken") + ")")
                                    : "";
                            Toast.makeText(InstallerActivity.this,
                                    installed.optString("label") + " 安装完成" + suffix,
                                    Toast.LENGTH_LONG).show();
                            System.err.println("INSTALLER=installed|package=" + installed.optString("package"));
                            requestDashboardRefresh(false);
                        }
                    });
                } catch (final Exception | LinkageError error) {
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            dismissProgressDialog();
                            setBusy(false, "");
                            failure(error);
                            requestDashboardRefresh(false);
                        }
                    });
                } finally {
                    cleanupStagedApkIfTemporary(file);
                }
            }
        });
    }

    private void confirmUninstall(final String pkg, final String label) {
        dismissActiveDialog();
        activeDialog = new AlertDialog.Builder(this)
                .setTitle("卸载 " + label + "？")
                .setMessage("该应用及其在 SailDroid 内的数据、AOT 缓存与桌面图标将被彻底移除。")
                .setNegativeButton("取消", null)
                .setPositiveButton("卸载", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        uninstallApp(pkg, label);
                    }
                })
                .show();
    }

    private void uninstallApp(final String pkg, final String label) {
        if (busy) return;
        setBusy(true, "正在卸载 " + label + "…");
        taskExecutor.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    SdAppRegistry.uninstall(pkg);
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            setBusy(false, "");
                            Toast.makeText(InstallerActivity.this, label + " 已卸载", Toast.LENGTH_SHORT).show();
                            System.err.println("INSTALLER=uninstalled|package=" + pkg);
                            requestDashboardRefresh(false);
                        }
                    });
                } catch (final Exception | LinkageError error) {
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            setBusy(false, "");
                            failure(error);
                            requestDashboardRefresh(false);
                        }
                    });
                }
            }
        });
    }

    private void compileSingleAppAot(final String pkg, final String label) {
        if (busy) {
            Toast.makeText(this, "请等待当前任务完成。", Toast.LENGTH_SHORT).show();
            return;
        }
        setBusy(true, "正在为 " + label + " 编译本机 AOT 缓存…");
        final TaskProgressDialog progressDialog = showProgressDialog(
                "正在编译本机 AOT 缓存", label + " (" + pkg + ")", "正在准备编译环境…");
        taskExecutor.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    final JSONObject aot = SdAppRegistry.compileAppAot(
                            pkg, new SdAppRegistry.Progress() {
                                @Override
                                public void update(String message) {
                                    updateProgressUi(progressDialog, new SdAppRegistry.ProgressInfo(
                                            "aot", label + ": " + message, "", 0, true, 0));
                                }

                                @Override
                                public void update(SdAppRegistry.ProgressInfo info) {
                                    updateProgressUi(progressDialog, info);
                                }
                            });
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            dismissProgressDialog();
                            setBusy(false, "");
                            String msg = "ready".equals(aot.optString("status"))
                                    ? (label + " AOT 编译完成 (" + aot.optString("filter") + ")")
                                    : (label + " AOT 未更新: " + aot.optString("reason", "unknown"));
                            Toast.makeText(InstallerActivity.this, msg, Toast.LENGTH_LONG).show();
                            requestDashboardRefresh(false);
                        }
                    });
                } catch (final Exception | LinkageError error) {
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            dismissProgressDialog();
                            setBusy(false, "");
                            failure(error);
                            requestDashboardRefresh(false);
                        }
                    });
                }
            }
        });
    }

    private void compileAllAot(final boolean onlyMissing) {
        if (busy) {
            Toast.makeText(this, "请等待当前任务完成。", Toast.LENGTH_SHORT).show();
            return;
        }
        String subtitle = onlyMissing ? "仅编译缺失或过期的应用缓存" : "全量重编全部已安装应用缓存";
        setBusy(true, onlyMissing ? "正在检查并编译缺失的本机 AOT 缓存…" : "正在全量重编全部应用 AOT 缓存…");
        final TaskProgressDialog progressDialog = showProgressDialog(
                "正在批量编译 AOT 缓存", subtitle, "正在扫描已安装应用…");
        taskExecutor.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    final JSONObject summary = SdAppRegistry.compileAllInstalledAot(
                            onlyMissing, new SdAppRegistry.Progress() {
                                @Override
                                public void update(String message) {
                                    updateProgressUi(progressDialog, new SdAppRegistry.ProgressInfo(
                                            "aot", message, "", 0, true, 0));
                                }

                                @Override
                                public void update(SdAppRegistry.ProgressInfo info) {
                                    updateProgressUi(progressDialog, info);
                                }
                            });
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            dismissProgressDialog();
                            setBusy(false, "");
                            Toast.makeText(InstallerActivity.this,
                                    "AOT 完成：成功 " + summary.optInt("ready")
                                            + " / 跳过 " + summary.optInt("skipped")
                                            + " / 失败 " + summary.optInt("failed"),
                                    Toast.LENGTH_LONG).show();
                            requestDashboardRefresh(false);
                        }
                    });
                } catch (final Exception | LinkageError error) {
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            dismissProgressDialog();
                            setBusy(false, "");
                            failure(error);
                            requestDashboardRefresh(false);
                        }
                    });
                }
            }
        });
    }

    private void reclaimMemoryNow() {
        if (busy) {
            Toast.makeText(this, "请等待当前任务完成。", Toast.LENGTH_SHORT).show();
            return;
        }
        setBusy(true, "正在触发后台会话内存回收…");
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final int freed = NativeHost.reclaimBackgroundMemorySafe(450);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        setBusy(false, "");
                        Toast.makeText(InstallerActivity.this,
                                freed > 0 ? ("已回收 " + freed + " 个后台应用内存") : "当前后台内存已处于最佳状态",
                                Toast.LENGTH_SHORT).show();
                        requestDashboardRefresh(false);
                    }
                });
            }
        });
    }

    // -------------------------------------------------------------------------
    // Per-app Lipstick Notification Policy Storage
    // -------------------------------------------------------------------------

    private static File notificationPolicyFile(JSONObject app) {
        String dataPath = app.optString("data", "");
        if (dataPath.isEmpty()) return null;
        File legacyDir = new File(dataPath, "files/saildroid-notification-policy");
        if (legacyDir.isDirectory()) {
            return new File(legacyDir, "policy.properties");
        }
        return new File(new File(dataPath, "device-protected/notification-policy"), "policy.properties");
    }

    private static boolean readAppNotificationsEnabled(JSONObject app) {
        try {
            File file = notificationPolicyFile(app);
            if (file == null || !file.isFile()) return true;
            Properties props = new Properties();
            try (FileInputStream in = new FileInputStream(file)) {
                props.load(in);
            }
            return !"false".equalsIgnoreCase(props.getProperty("notifications.enabled", "true").trim());
        } catch (Throwable ignored) {
            return true;
        }
    }

    private static boolean writeAppNotificationsEnabled(JSONObject app, boolean enabled) {
        try {
            File file = notificationPolicyFile(app);
            if (file == null) return false;
            File dir = file.getParentFile();
            if (!dir.isDirectory() && !dir.mkdirs()) return false;
            Properties props = new Properties();
            props.setProperty("notifications.enabled", enabled ? "true" : "false");
            File tmp = File.createTempFile("policy-", ".properties", dir);
            boolean ok = false;
            try {
                try (FileOutputStream out = new FileOutputStream(tmp)) {
                    props.store(out, "SailDroid notification policy");
                    out.getFD().sync();
                }
                ok = tmp.renameTo(file);
            } finally {
                if (!ok && tmp.exists()) tmp.delete();
            }
            return ok;
        } catch (Throwable ignored) {
            return false;
        }
    }

    // -------------------------------------------------------------------------
    // File & Error Helpers
    // -------------------------------------------------------------------------

    private File defaultHomeDir() {
        String home = System.getenv("HOME");
        if (home != null && !home.isEmpty()) {
            File f = new File(home);
            if (f.isDirectory()) return f;
        }
        File def = new File("/home/defaultuser");
        return def.isDirectory() ? def : new File("/");
    }

    private File defaultDownloadsDir() {
        File dl = new File(defaultHomeDir(), "Downloads");
        return dl.isDirectory() ? dl : defaultHomeDir();
    }

    private static boolean samePath(File a, File b) {
        if (a == null || b == null) return false;
        try {
            return a.getCanonicalPath().equals(b.getCanonicalPath());
        } catch (IOException ignored) {
            return a.getAbsolutePath().equals(b.getAbsolutePath());
        }
    }

    private static String formatFileSize(long bytes) {
        if (bytes < 1024L) return bytes + " B";
        if (bytes < 1024L * 1024L) return String.format(Locale.US, "%.1f KB", bytes / 1024.0);
        return String.format(Locale.US, "%.1f MB", bytes / (1024.0 * 1024.0));
    }

    private void failure(Throwable error) {
        error.printStackTrace();
        String message = error instanceof LinkageError
                ? "此应用使用了尚不支持的 Android 功能。"
                : error.getMessage();
        dismissActiveDialog();
        activeDialog = new AlertDialog.Builder(this)
                .setTitle("操作未完成")
                .setMessage(message == null || message.isEmpty() ? "请确认文件可读取，且与当前设备兼容。" : message)
                .setPositiveButton("确定", null)
                .show();
    }

    // -------------------------------------------------------------------------
    // Diff-Guarded UI Update Helpers (Zero Redundant Relayout)
    // -------------------------------------------------------------------------

    private static boolean setTextIfChanged(TextView tv, String value) {
        String next = value == null ? "" : value;
        CharSequence cur = tv.getText();
        if (cur != null && next.equals(cur.toString())) return false;
        tv.setText(next);
        return true;
    }

    private static void setVisIfChanged(View v, int vis) {
        if (v.getVisibility() != vis) v.setVisibility(vis);
    }

    // -------------------------------------------------------------------------
    // Material Design 3 Component Builders
    // -------------------------------------------------------------------------

    private int dp(int n) {
        return Math.round(n * getResources().getDisplayMetrics().density);
    }

    private GradientDrawable roundedBg(int fill, int radiusDp, int strokeColor, int strokeWidthDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        d.setCornerRadius(dp(radiusDp));
        if (strokeWidthDp > 0) d.setStroke(Math.max(1, dp(strokeWidthDp)), strokeColor);
        return d;
    }

    private Drawable stateBg(int normalFill, int pressedFill, int radiusDp, int strokeColor, int strokeWidthDp) {
        StateListDrawable sld = new StateListDrawable();
        sld.addState(new int[]{android.R.attr.state_pressed},
                roundedBg(pressedFill, radiusDp, strokeColor, strokeWidthDp));
        sld.addState(new int[]{},
                roundedBg(normalFill, radiusDp, strokeColor, strokeWidthDp));
        return sld;
    }

    private View hairline(int color) {
        View v = new View(this);
        v.setBackgroundColor(color);
        v.setLayoutParams(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(1))));
        return v;
    }

    private TextView labelView(String value, float sp, int color, boolean bold) {
        TextView view = new TextView(this);
        view.setText(value);
        view.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        view.setTextColor(color);
        if (bold) view.setTypeface(Typeface.DEFAULT_BOLD);
        return view;
    }

    private LinearLayout m3Card() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(roundedBg(M3_SURFACE_CARD, 16, M3_OUTLINE_VARIANT, 1));
        card.setPadding(dp(16), dp(14), dp(16), dp(14));
        return card;
    }

    private LinearLayout loadingCard(String text) {
        LinearLayout card = m3Card();
        card.setOrientation(LinearLayout.HORIZONTAL);
        card.setGravity(Gravity.CENTER_VERTICAL);
        ProgressBar pb = new ProgressBar(this, null, android.R.attr.progressBarStyleSmall);
        pb.setIndeterminate(true);
        pb.setIndeterminateTintList(ColorStateList.valueOf(M3_PRIMARY));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(20), dp(20));
        lp.rightMargin = dp(12);
        card.addView(pb, lp);
        card.addView(labelView(text, 13.5f, M3_ON_SURFACE_VARIANT, false));
        return card;
    }

    private void addSpaced(LinearLayout container, View child, int bottomMarginDp) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(bottomMarginDp);
        container.addView(child, lp);
    }

    private void addMetricTile(LinearLayout parent, String value, String caption, int valueColor,
                               boolean rightMargin, View.OnClickListener click) {
        LinearLayout tile = new LinearLayout(this);
        tile.setOrientation(LinearLayout.VERTICAL);
        tile.setBackground(click != null
                ? stateBg(M3_SURFACE_CARD, M3_PRESS_LIGHT, 14, M3_OUTLINE_VARIANT, 1)
                : roundedBg(M3_SURFACE_CARD, 14, M3_OUTLINE_VARIANT, 1));
        tile.setPadding(dp(12), dp(11), dp(12), dp(11));
        if (click != null) tile.setOnClickListener(click);

        TextView v = labelView(value, 18f, valueColor, true);
        v.setSingleLine(true);
        tile.addView(v);

        TextView c = labelView(caption, 11.5f, M3_ON_SURFACE_VARIANT, false);
        c.setPadding(0, dp(2), 0, 0);
        c.setSingleLine(true);
        tile.addView(c);

        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        if (rightMargin) lp.rightMargin = dp(8);
        parent.addView(tile, lp);
    }

    private void addSubStatBox(LinearLayout parent, String value, String caption, int valueColor, boolean rightMargin) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setGravity(Gravity.CENTER_HORIZONTAL);
        box.setBackground(roundedBg(M3_SURFACE_LOW, 12, 0, 0));
        box.setPadding(dp(8), dp(10), dp(8), dp(10));
        box.addView(labelView(value, 18f, valueColor, true));
        TextView c = labelView(caption, 11.5f, M3_ON_SURFACE_VARIANT, false);
        c.setPadding(0, dp(2), 0, 0);
        box.addView(c);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        if (rightMargin) lp.rightMargin = dp(8);
        parent.addView(box, lp);
    }

    private View m3ProgressBar(float fraction, int activeColor) {
        LinearLayout track = new LinearLayout(this);
        track.setOrientation(LinearLayout.HORIZONTAL);
        track.setWeightSum(1.0f);
        track.setBackground(roundedBg(M3_OUTLINE_VARIANT, 4, 0, 0));
        track.setLayoutParams(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(6)));

        View active = new View(this);
        active.setBackground(roundedBg(activeColor, 4, 0, 0));
        track.addView(active, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, fraction));

        View rest = new View(this);
        track.addView(rest, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, Math.max(0f, 1f - fraction)));
        return track;
    }

    private TextView semanticPill(String text, int level) {
        int bg = level == CompatStatusProbe.LEVEL_OK ? M3_OK_BG
                : (level == CompatStatusProbe.LEVEL_WARN ? M3_WARN_BG : M3_ERR_BG);
        int fg = level == CompatStatusProbe.LEVEL_OK ? M3_OK_FG
                : (level == CompatStatusProbe.LEVEL_WARN ? M3_WARN_FG : M3_ERR_FG);
        return coloredPill(text, bg, fg);
    }

    private TextView coloredPill(String text, int bg, int fg) {
        TextView pill = new TextView(this);
        pill.setText(text);
        pill.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f);
        pill.setTypeface(Typeface.DEFAULT_BOLD);
        pill.setTextColor(fg);
        pill.setBackground(roundedBg(bg, 10, 0, 0));
        pill.setPadding(dp(8), dp(3), dp(8), dp(3));
        pill.setSingleLine(true);
        return pill;
    }

    private void addChip(LinearLayout parent, String text, int bg, int fg) {
        TextView chip = coloredPill(text, bg, fg);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.rightMargin = dp(6);
        parent.addView(chip, lp);
    }

    private TextView filterChip(String text, boolean selected, boolean enabled, View.OnClickListener click) {
        TextView chip = new TextView(this);
        chip.setText(text);
        chip.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        chip.setTypeface(selected ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
        chip.setTextColor(!enabled ? M3_OUTLINE : (selected ? M3_ON_PRIMARY_CONTAINER : M3_ON_SURFACE));
        Drawable bg = !enabled
                ? roundedBg(M3_SURFACE_CARD, 10, M3_OUTLINE_VARIANT, 1)
                : (selected
                    ? stateBg(M3_PRIMARY_CONTAINER, M3_SECONDARY_PRESSED, 10, 0, 0)
                    : stateBg(M3_SURFACE_CARD, M3_PRESS_LIGHT, 10, M3_OUTLINE, 1));
        chip.setBackground(bg);
        chip.setPadding(dp(12), dp(7), dp(12), dp(7));
        chip.setEnabled(enabled);
        if (enabled && click != null) chip.setOnClickListener(click);
        return chip;
    }

    private LinearLayout.LayoutParams chipMarginLp(int rightDp) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.rightMargin = dp(rightDp);
        return lp;
    }

    private Button m3FilledButton(String title, View.OnClickListener action) {
        return basePillButton(title, M3_ON_PRIMARY,
                stateBg(M3_PRIMARY, M3_PRIMARY_PRESSED, 20, 0, 0), action);
    }

    private Button m3TonalButton(String title, View.OnClickListener action) {
        return basePillButton(title, M3_ON_SECONDARY_CONTAINER,
                stateBg(M3_SECONDARY_CONTAINER, M3_SECONDARY_PRESSED, 20, 0, 0), action);
    }

    private Button m3OutlinedButton(String title, View.OnClickListener action) {
        return basePillButton(title, M3_ON_SURFACE,
                stateBg(M3_SURFACE_CARD, M3_PRESS_LIGHT, 20, M3_OUTLINE, 1), action);
    }

    private Button basePillButton(String title, int textColor, Drawable bg, View.OnClickListener action) {
        Button btn = new Button(this);
        btn.setAllCaps(false);
        btn.setText(title);
        btn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        btn.setTypeface(Typeface.DEFAULT_BOLD);
        btn.setTextColor(textColor);
        btn.setBackground(bg);
        btn.setPadding(dp(14), dp(8), dp(14), dp(8));
        btn.setMinimumHeight(dp(40));
        btn.setMinHeight(dp(40));
        btn.setStateListAnimator(null);
        btn.setAlpha(busy ? 0.48f : 1.0f);
        btn.setOnClickListener(action);
        return btn;
    }

    private Switch m3Switch(boolean checked) {
        Switch sw = new Switch(this);
        sw.setChecked(checked);
        sw.setThumbTintList(checkedColorStateList(M3_PRIMARY, 0xff747775));
        sw.setTrackTintList(checkedColorStateList(M3_PRIMARY_CONTAINER, M3_OUTLINE_VARIANT));
        return sw;
    }

    private static ColorStateList checkedColorStateList(int checkedColor, int uncheckedColor) {
        return new ColorStateList(
                new int[][]{
                        new int[]{android.R.attr.state_checked},
                        new int[]{}
                },
                new int[]{checkedColor, uncheckedColor}
        );
    }

    // -------------------------------------------------------------------------
    // Crisp Vector-Style Material Symbols Drawable (24x24 viewport, DPI-exact)
    // -------------------------------------------------------------------------

    private static final class MaterialIconDrawable extends Drawable {
        private final int kind;
        private final int color;
        private final boolean filled;
        private final int sizePx;
        private final Paint paint;

        MaterialIconDrawable(int kind, int color, boolean filled, int sizePx) {
            this.kind = kind;
            this.color = color;
            this.filled = filled;
            this.sizePx = sizePx;
            this.paint = new Paint(Paint.ANTI_ALIAS_FLAG);
            this.paint.setColor(color);
            this.paint.setStrokeCap(Paint.Cap.ROUND);
            this.paint.setStrokeJoin(Paint.Join.ROUND);
        }

        @Override
        public int getIntrinsicWidth() {
            return sizePx;
        }

        @Override
        public int getIntrinsicHeight() {
            return sizePx;
        }

        @Override
        public void draw(Canvas canvas) {
            Rect b = getBounds();
            float w = b.width();
            float h = b.height();
            float s = Math.min(w, h) / 24f;
            float ox = b.left + (w - 24f * s) * 0.5f;
            float oy = b.top + (h - 24f * s) * 0.5f;

            canvas.save();
            canvas.translate(ox, oy);
            canvas.scale(s, s);

            paint.setColor(color);
            paint.setStrokeWidth(filled ? 2.1f : 1.85f);

            if (kind == ICON_APPS) {
                paint.setStyle(filled ? Paint.Style.FILL : Paint.Style.STROKE);
                float r = 2.1f;
                canvas.drawRoundRect(new RectF(3.5f, 3.5f, 10.5f, 10.5f), r, r, paint);
                canvas.drawRoundRect(new RectF(13.5f, 3.5f, 20.5f, 10.5f), r, r, paint);
                canvas.drawRoundRect(new RectF(3.5f, 13.5f, 10.5f, 20.5f), r, r, paint);
                canvas.drawRoundRect(new RectF(13.5f, 13.5f, 20.5f, 20.5f), r, r, paint);
            } else if (kind == ICON_INSTALL) {
                paint.setStyle(Paint.Style.STROKE);
                paint.setStrokeWidth(filled ? 2.25f : 1.9f);
                canvas.drawLine(12f, 3.5f, 12f, 14.5f, paint);
                Path arrow = new Path();
                arrow.moveTo(8f, 10.8f);
                arrow.lineTo(12f, 15f);
                arrow.lineTo(16f, 10.8f);
                canvas.drawPath(arrow, paint);
                Path tray = new Path();
                tray.moveTo(4.5f, 16f);
                tray.lineTo(4.5f, 18.8f);
                tray.quadTo(4.5f, 20f, 5.7f, 20f);
                tray.lineTo(18.3f, 20f);
                tray.quadTo(19.5f, 20f, 19.5f, 18.8f);
                tray.lineTo(19.5f, 16f);
                canvas.drawPath(tray, paint);
            } else if (kind == ICON_OPTIMIZE) {
                Path bolt = new Path();
                bolt.moveTo(13.2f, 2.5f);
                bolt.lineTo(5.8f, 13.2f);
                bolt.lineTo(11.4f, 13.2f);
                bolt.lineTo(10.6f, 21.5f);
                bolt.lineTo(18.2f, 10.8f);
                bolt.lineTo(12.6f, 10.8f);
                bolt.close();
                paint.setStyle(filled ? Paint.Style.FILL : Paint.Style.STROKE);
                canvas.drawPath(bolt, paint);
            } else if (kind == ICON_STATUS) {
                Path shield = new Path();
                shield.moveTo(12f, 2.6f);
                shield.lineTo(4.5f, 5.6f);
                shield.lineTo(4.5f, 11.4f);
                shield.cubicTo(4.5f, 16.2f, 7.7f, 19.9f, 12f, 21.4f);
                shield.cubicTo(16.3f, 19.9f, 19.5f, 16.2f, 19.5f, 11.4f);
                shield.lineTo(19.5f, 5.6f);
                shield.close();
                paint.setStyle(filled ? Paint.Style.FILL : Paint.Style.STROKE);
                canvas.drawPath(shield, paint);

                Path check = new Path();
                check.moveTo(8.7f, 12.1f);
                check.lineTo(11.0f, 14.4f);
                check.lineTo(15.5f, 9.7f);
                paint.setStyle(Paint.Style.STROKE);
                paint.setStrokeWidth(2.0f);
                paint.setColor(filled ? 0xffffffff : color);
                canvas.drawPath(check, paint);
            } else if (kind == ICON_BACK) {
                paint.setStyle(Paint.Style.STROKE);
                paint.setStrokeWidth(2.1f);
                canvas.drawLine(19f, 12f, 5.5f, 12f, paint);
                Path p = new Path();
                p.moveTo(11.2f, 6.2f);
                p.lineTo(5.2f, 12f);
                p.lineTo(11.2f, 17.8f);
                canvas.drawPath(p, paint);
            } else if (kind == ICON_FOLDER) {
                Path f = new Path();
                f.moveTo(3.5f, 7f);
                f.quadTo(3.5f, 5.2f, 5.3f, 5.2f);
                f.lineTo(9.4f, 5.2f);
                f.lineTo(11.4f, 7.2f);
                f.lineTo(18.7f, 7.2f);
                f.quadTo(20.5f, 7.2f, 20.5f, 9f);
                f.lineTo(20.5f, 17.2f);
                f.quadTo(20.5f, 19f, 18.7f, 19f);
                f.lineTo(5.3f, 19f);
                f.quadTo(3.5f, 19f, 3.5f, 17.2f);
                f.close();
                paint.setStyle(Paint.Style.STROKE);
                canvas.drawPath(f, paint);
            } else if (kind == ICON_APK) {
                paint.setStyle(Paint.Style.STROKE);
                Path hex = new Path();
                hex.moveTo(12f, 3f);
                hex.lineTo(19.5f, 7.2f);
                hex.lineTo(19.5f, 16.8f);
                hex.lineTo(12f, 21f);
                hex.lineTo(4.5f, 16.8f);
                hex.lineTo(4.5f, 7.2f);
                hex.close();
                canvas.drawPath(hex, paint);
                canvas.drawLine(4.5f, 7.2f, 12f, 11.8f, paint);
                canvas.drawLine(19.5f, 7.2f, 12f, 11.8f, paint);
                canvas.drawLine(12f, 11.8f, 12f, 21f, paint);
            } else if (kind == ICON_CHEVRON) {
                paint.setStyle(Paint.Style.STROKE);
                Path p = new Path();
                p.moveTo(9.5f, 6.5f);
                p.lineTo(15f, 12f);
                p.lineTo(9.5f, 17.5f);
                canvas.drawPath(p, paint);
            }

            canvas.restore();
        }

        @Override
        public void setAlpha(int alpha) {
            paint.setAlpha(alpha);
        }

        @Override
        public void setColorFilter(ColorFilter colorFilter) {
            paint.setColorFilter(colorFilter);
        }

        @Override
        public int getOpacity() {
            return PixelFormat.TRANSLUCENT;
        }
    }
}
