package org.saildroid.manager;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.DialogInterface;
import android.content.Intent;
import android.content.res.ColorStateList;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Typeface;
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
import android.widget.EditText;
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
 * SailDroid Management Center v2 — redesigned from first principles around
 * SailDroid's multi-engine architecture (Android 13 Native AOSP Container primary +
 * Android 9 Lightweight Process Engine fallback, live cgroup v2 dynamic memory,
 * container-aware app lifecycle/permissions/logs, and SFOS 5.x native integration).
 *
 * 4 instant cached tabs: 应用 (Apps) · 安装 (Install) · 引擎 (Engine & Memory) · 诊断 (Diagnostics).
 */
public final class InstallerActivity extends Activity {
    private static final int TAB_APPS = 0;
    private static final int TAB_INSTALL = 1;
    private static final int TAB_ENGINE = 2;
    private static final int TAB_DIAG = 3;

    private static final int FILTER_ALL = 0;
    private static final int FILTER_RUNNING = 1;
    private static final int FILTER_API33 = 2;
    private static final int FILTER_API28 = 3;

    private static final long AUTO_REFRESH_STALE_MS = 25_000L;

    private static final class AppSnapshot {
        final String pkg;
        final int effectiveApi;
        final boolean pinnedApi;
        final boolean hasLauncher;
        final boolean aotReady;
        final String aotBadge;
        final boolean running;
        final String runBadge;
        final int runBg;
        final int runFg;
        final boolean containerSynced;
        final int permSupported;
        final int permGranted;
        final boolean notificationsEnabled;

        AppSnapshot(String pkg, int effectiveApi, boolean pinnedApi, boolean hasLauncher,
                    boolean aotReady, String aotBadge, boolean running,
                    String runBadge, int runBg, int runFg, boolean containerSynced,
                    int permSupported, int permGranted, boolean notificationsEnabled) {
            this.pkg = pkg;
            this.effectiveApi = effectiveApi;
            this.pinnedApi = pinnedApi;
            this.hasLauncher = hasLauncher;
            this.aotReady = aotReady;
            this.aotBadge = aotBadge;
            this.running = running;
            this.runBadge = runBadge;
            this.runBg = runBg;
            this.runFg = runFg;
            this.containerSynced = containerSynced;
            this.permSupported = permSupported;
            this.permGranted = permGranted;
            this.notificationsEnabled = notificationsEnabled;
        }
    }

    private static final class DashboardData {
        final List<JSONObject> apps;
        final CompatStatusProbe.Report report;
        final ContainerBridge.ContainerAppsSnapshot containerApps;
        final Map<String, AppSnapshot> meta;

        DashboardData(List<JSONObject> apps, CompatStatusProbe.Report report,
                      ContainerBridge.ContainerAppsSnapshot containerApps,
                      Map<String, AppSnapshot> meta) {
            this.apps = apps;
            this.report = report;
            this.containerApps = containerApps;
            this.meta = meta;
        }
    }

    private final Handler main = new Handler(Looper.getMainLooper());
    private ExecutorService bgExecutor;
    private ExecutorService taskExecutor;
    private final LruCache<String, Bitmap> iconCache = new LruCache<String, Bitmap>(48);
    private String githubSlotRepo = "ZeroX-S/saidroid-next";
    private String githubMirrorPrefix = "";
    private boolean slotInstallPolling = false;
    private String lastObservedInstallState = "idle";
    private final Runnable slotInstallPollRunnable = new Runnable() {
        @Override
        public void run() {
            slotInstallPolling = false;
            if (isFinishing()) return;
            requestDashboardRefresh(false);
        }
    };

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

    // UI state
    private int activeTab = TAB_APPS;
    private int appFilter = FILTER_ALL;
    private boolean expandApi28AotList = false;
    private File browseDir;
    private DashboardData cachedData;
    private boolean initialLoading = true;
    private boolean refreshing = false;
    private boolean fastMetaRefreshing = false;
    private boolean busy = false;
    private String busyMessage = "";
    private long lastRefreshElapsedMs = 0L;
    private int dataGeneration = 0;
    private int permGeneration = 0;
    private boolean destroyed = false;

    // Permissions subpage state
    private JSONObject subpagePermissionApp;
    private int subpagePermApi = 33;
    private AppPermissionManager.AppPermissionSummary subpageHostPermSummary;
    private ContainerBridge.ContainerPermsResult subpageContainerPerms;
    private boolean subpagePermLoading = false;
    private boolean bindingPermControls = false;
    private int permSyncPending = 0;
    private TextView permSyncBadgeView;

    private AlertDialog activeDialog;
    private TaskProgressDialog activeProgressDialog;

    private int dp(int v) {
        return ManagerTheme.dp(this, v);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        requestWindowFeature(Window.FEATURE_NO_TITLE);
        getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);

        bgExecutor = Executors.newSingleThreadExecutor(new ThreadFactory() {
            @Override
            public Thread newThread(Runnable r) {
                Thread t = new Thread(r, "saildroid-mgr-bg");
                t.setDaemon(true);
                return t;
            }
        });
        taskExecutor = Executors.newSingleThreadExecutor(new ThreadFactory() {
            @Override
            public Thread newThread(Runnable r) {
                Thread t = new Thread(r, "saildroid-mgr-task");
                t.setDaemon(true);
                return t;
            }
        });

        browseDir = defaultDownloadsDir();
        buildPersistentShell();
        showActiveSurface(false);
        requestDashboardRefresh(false);
        handleIntent(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        handleIntent(intent);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (cachedData == null) {
            if (!refreshing) requestDashboardRefresh(false);
            return;
        }
        long age = SystemClock.elapsedRealtime() - lastRefreshElapsedMs;
        if (age > AUTO_REFRESH_STALE_MS && !refreshing && !busy) {
            requestDashboardRefresh(false);
        } else if (subpagePermissionApp == null && !busy) {
            requestFastAppMetaRefresh();
        }
    }

    @Override
    protected void onDestroy() {
        destroyed = true;
        slotInstallPolling = false;
        main.removeCallbacks(slotInstallPollRunnable);
        dismissActiveDialog();
        dismissProgressDialog();
        if (bgExecutor != null) bgExecutor.shutdownNow();
        if (taskExecutor != null) taskExecutor.shutdownNow();
        iconCache.evictAll();
        super.onDestroy();
    }

    @Override
    public void onBackPressed() {
        if (busy) {
            Toast.makeText(this, "正在执行后台任务，请等待完成。", Toast.LENGTH_SHORT).show();
            return;
        }
        if (subpagePermissionApp != null) {
            subpagePermissionApp = null;
            subpageHostPermSummary = null;
            subpageContainerPerms = null;
            tabDirty[TAB_APPS] = true;
            showActiveSurface(false);
            return;
        }
        if (activeTab == TAB_INSTALL && browseDir != null && browseDir.getParentFile() != null
                && !samePath(browseDir, defaultDownloadsDir())) {
            browseDir = browseDir.getParentFile();
            tabDirty[TAB_INSTALL] = true;
            showActiveSurface(true);
            return;
        }
        if (activeTab != TAB_APPS) {
            selectTab(TAB_APPS);
            return;
        }
        super.onBackPressed();
    }

    private void handleIntent(Intent intent) {
        if (intent == null) return;
        File candidate = extractApkFile(intent);
        if (candidate != null && candidate.exists()) {
            confirmInstall(candidate);
        }
    }

    private File extractApkFile(Intent intent) {
        Uri data = intent.getData();
        if (data != null && "file".equals(data.getScheme()) && data.getPath() != null) {
            return new File(data.getPath());
        }
        String extra = intent.getStringExtra("apk_path");
        if (extra != null && !extra.isEmpty()) return new File(extra);
        return null;
    }

    private void postSafe(final Runnable action) {
        main.post(new Runnable() {
            @Override
            public void run() {
                if (!destroyed && !isFinishing()) action.run();
            }
        });
    }

    private void dismissActiveDialog() {
        if (activeDialog != null) {
            try { activeDialog.dismiss(); } catch (Throwable ignored) {}
            activeDialog = null;
        }
    }

    private void dismissProgressDialog() {
        if (activeProgressDialog != null) {
            try { activeProgressDialog.dismiss(); } catch (Throwable ignored) {}
            activeProgressDialog = null;
        }
    }

    // -------------------------------------------------------------------------
    // Non-Cancellable Progress Dialog (Contract verified by manager progress test)
    // -------------------------------------------------------------------------

    private final class TaskProgressDialog {
        final AlertDialog dialog;
        final TextView titleView;
        final TextView subtitleView;
        final ProgressBar progressBar;
        final TextView percentView;
        final TextView detailView;
        final TextView metaView;

        TaskProgressDialog(String title, String subtitle, String initialDetail) {
            LinearLayout root = new LinearLayout(InstallerActivity.this);
            root.setOrientation(LinearLayout.VERTICAL);
            root.setBackgroundColor(ManagerTheme.SURFACE_CARD);
            root.setPadding(dp(22), dp(20), dp(22), dp(20));

            titleView = ManagerTheme.label(InstallerActivity.this, title, 18f, ManagerTheme.ON_SURFACE, true);
            root.addView(titleView);

            subtitleView = ManagerTheme.label(InstallerActivity.this, subtitle, 12.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            subtitleView.setSingleLine(true);
            subtitleView.setEllipsize(TextUtils.TruncateAt.MIDDLE);
            subtitleView.setPadding(0, dp(3), 0, dp(14));
            root.addView(subtitleView);

            LinearLayout barRow = new LinearLayout(InstallerActivity.this);
            barRow.setOrientation(LinearLayout.HORIZONTAL);
            barRow.setGravity(Gravity.CENTER_VERTICAL);

            progressBar = new ProgressBar(InstallerActivity.this, null, android.R.attr.progressBarStyleHorizontal);
            progressBar.setMax(100);
            progressBar.setIndeterminate(true);
            progressBar.setProgressTintList(ColorStateList.valueOf(ManagerTheme.PRIMARY));
            progressBar.setIndeterminateTintList(ColorStateList.valueOf(ManagerTheme.PRIMARY));
            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(0, dp(8), 1f);
            blp.rightMargin = dp(10);
            barRow.addView(progressBar, blp);

            percentView = ManagerTheme.label(InstallerActivity.this, "…", 13f, ManagerTheme.PRIMARY, true);
            percentView.setMinWidth(dp(38));
            percentView.setGravity(Gravity.END);
            barRow.addView(percentView);
            root.addView(barRow);

            detailView = ManagerTheme.label(InstallerActivity.this, initialDetail, 13.5f, ManagerTheme.ON_SURFACE, false);
            detailView.setPadding(0, dp(12), 0, dp(4));
            root.addView(detailView);

            metaView = ManagerTheme.label(InstallerActivity.this, "任务进行中，请勿关闭应用…", 11.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            root.addView(metaView);

            dialog = new AlertDialog.Builder(InstallerActivity.this)
                    .setView(root)
                    .create();
            dialog.setCancelable(false);
            dialog.setCanceledOnTouchOutside(false);
            dialog.setOnKeyListener(new DialogInterface.OnKeyListener() {
                @Override
                public boolean onKey(DialogInterface d, int keyCode, KeyEvent event) {
                    return keyCode == KeyEvent.KEYCODE_BACK || keyCode == KeyEvent.KEYCODE_SEARCH;
                }
            });
            dialog.show();
        }

        void update(SdAppRegistry.ProgressInfo info) {
            if (info == null) return;
            if (info.indeterminate) {
                progressBar.setIndeterminate(true);
                percentView.setText("…");
            } else {
                progressBar.setIndeterminate(false);
                progressBar.setProgress(info.percent);
                percentView.setText(info.percent + "%");
            }
            if (info.detail != null && !info.detail.isEmpty()) detailView.setText(info.detail);
            StringBuilder meta = new StringBuilder();
            if (info.meta != null && !info.meta.isEmpty()) meta.append(info.meta);
            if (info.elapsedMs > 0) {
                if (meta.length() > 0) meta.append(" · ");
                meta.append("已耗时 ").append(formatElapsed(info.elapsedMs));
            }
            if (meta.length() > 0) metaView.setText(meta.toString());
        }

        void dismiss() {
            if (dialog != null && dialog.isShowing()) dialog.dismiss();
        }
    }

    private void buildPersistentShell() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(ManagerTheme.SURFACE_BG);

        // Fixed-geometry opaque M3 Top App Bar
        topBar = new LinearLayout(this);
        topBar.setOrientation(LinearLayout.HORIZONTAL);
        topBar.setGravity(Gravity.CENTER_VERTICAL);
        topBar.setBackgroundColor(ManagerTheme.SURFACE_CARD);
        topBar.setPadding(dp(16), dp(12), dp(14), dp(12));

        topBackButton = new ImageView(this);
        topBackButton.setImageDrawable(new ManagerTheme.MaterialIconDrawable(
                ManagerTheme.ICON_BACK, ManagerTheme.ON_SURFACE, false, dp(22)));
        topBackButton.setBackground(ManagerTheme.stateBg(
                this, ManagerTheme.SURFACE_CARD, ManagerTheme.PRESS_LIGHT, 20, 0, 0));
        topBackButton.setPadding(dp(6), dp(6), dp(6), dp(6));
        topBackButton.setVisibility(View.GONE);
        topBackButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) { onBackPressed(); }
        });
        LinearLayout.LayoutParams backLp = new LinearLayout.LayoutParams(dp(36), dp(36));
        backLp.rightMargin = dp(8);
        topBar.addView(topBackButton, backLp);

        LinearLayout titleCol = new LinearLayout(this);
        titleCol.setOrientation(LinearLayout.VERTICAL);
        topTitleView = ManagerTheme.label(this, "SailDroid", 20f, ManagerTheme.ON_SURFACE, true);
        topTitleView.setSingleLine(true);
        topTitleView.setEllipsize(TextUtils.TruncateAt.END);
        titleCol.addView(topTitleView);

        topSubtitleView = ManagerTheme.label(this, "正在连接 SailDroid 运行时…", 12f, ManagerTheme.ON_SURFACE_VARIANT, false);
        topSubtitleView.setSingleLine(true);
        topSubtitleView.setEllipsize(TextUtils.TruncateAt.END);
        titleCol.addView(topSubtitleView);
        topBar.addView(titleCol, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        topActionChip = ManagerTheme.label(this, "+ 安装", 12.5f, ManagerTheme.PRIMARY, true);
        topActionChip.setBackground(ManagerTheme.stateBg(
                this, ManagerTheme.SECONDARY_CONTAINER, ManagerTheme.SECONDARY_PRESSED, 16, 0, 0));
        topActionChip.setPadding(dp(13), dp(7), dp(13), dp(7));
        topActionChip.setSingleLine(true);
        LinearLayout.LayoutParams actLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        actLp.leftMargin = dp(8);
        topBar.addView(topActionChip, actLp);

        root.addView(topBar, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        root.addView(ManagerTheme.hairline(this, ManagerTheme.OUTLINE_VARIANT));

        // Busy status banner
        busyBanner = new LinearLayout(this);
        busyBanner.setOrientation(LinearLayout.HORIZONTAL);
        busyBanner.setGravity(Gravity.CENTER_VERTICAL);
        busyBanner.setBackgroundColor(ManagerTheme.INFO_BG);
        busyBanner.setPadding(dp(16), dp(9), dp(16), dp(9));
        busyBanner.setVisibility(View.GONE);
        busyTextView = ManagerTheme.label(this, "", 12.5f, ManagerTheme.INFO_FG, true);
        busyBanner.addView(busyTextView, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        root.addView(busyBanner, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // Content container hosting 4 persistent cached Tab ScrollViews + Permissions subpage
        FrameLayout content = new FrameLayout(this);
        for (int i = 0; i < 4; i++) {
            ScrollView sv = new ScrollView(this);
            sv.setFillViewport(true);
            sv.setVerticalScrollBarEnabled(false);
            LinearLayout body = new LinearLayout(this);
            body.setOrientation(LinearLayout.VERTICAL);
            body.setPadding(dp(16), dp(14), dp(16), dp(24));
            sv.addView(body, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
            sv.setVisibility(View.GONE);
            tabScrolls[i] = sv;
            tabBodies[i] = body;
            content.addView(sv, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }

        permScroll = new ScrollView(this);
        permScroll.setFillViewport(true);
        permScroll.setVerticalScrollBarEnabled(false);
        permBody = new LinearLayout(this);
        permBody.setOrientation(LinearLayout.VERTICAL);
        permBody.setPadding(dp(16), dp(14), dp(16), dp(24));
        permScroll.addView(permBody, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        permScroll.setVisibility(View.GONE);
        content.addView(permScroll, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        root.addView(content, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        // Persistent M3 Bottom Navigation Bar
        bottomDivider = ManagerTheme.hairline(this, ManagerTheme.OUTLINE_VARIANT);
        root.addView(bottomDivider);

        bottomNavBar = new LinearLayout(this);
        bottomNavBar.setOrientation(LinearLayout.HORIZONTAL);
        bottomNavBar.setBackgroundColor(ManagerTheme.SURFACE_CARD);
        bottomNavBar.setPadding(dp(8), dp(7), dp(8), dp(9));

        final String[] navTitles = new String[]{"应用", "安装", "引擎", "诊断"};
        for (int i = 0; i < 4; i++) {
            final int idx = i;
            LinearLayout item = new LinearLayout(this);
            item.setOrientation(LinearLayout.VERTICAL);
            item.setGravity(Gravity.CENTER);
            item.setPadding(dp(4), dp(3), dp(4), dp(3));
            item.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) { selectTab(idx); }
            });

            FrameLayout pill = new FrameLayout(this);
            ImageView iv = new ImageView(this);
            pill.addView(iv, new FrameLayout.LayoutParams(dp(22), dp(22), Gravity.CENTER));
            item.addView(pill, new LinearLayout.LayoutParams(dp(56), dp(30)));

            TextView tv = ManagerTheme.label(this, navTitles[i], 11.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            tv.setGravity(Gravity.CENTER);
            tv.setPadding(0, dp(3), 0, 0);
            item.addView(tv);

            navPills[i] = pill;
            navIcons[i] = iv;
            navLabels[i] = tv;
            bottomNavBar.addView(item, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        }
        root.addView(bottomNavBar, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        setContentView(root);
    }

    private void selectTab(int tab) {
        if (subpagePermissionApp != null) {
            subpagePermissionApp = null;
            subpageHostPermSummary = null;
            subpageContainerPerms = null;
        }
        if (activeTab == tab && permScroll.getVisibility() != View.VISIBLE) return;
        activeTab = tab;
        showActiveSurface(false);
    }

    private void markDataTabsDirty() {
        tabDirty[TAB_APPS] = true;
        tabDirty[TAB_ENGINE] = true;
        tabDirty[TAB_DIAG] = true;
    }

    private void markAllTabsDirty() {
        for (int i = 0; i < 4; i++) tabDirty[i] = true;
    }

    private static boolean setTextIfChanged(TextView tv, String text) {
        String want = text == null ? "" : text;
        CharSequence cur = tv.getText();
        if (cur != null && want.equals(cur.toString())) return false;
        tv.setText(want);
        return true;
    }

    private static boolean setVisIfChanged(View v, int vis) {
        if (v.getVisibility() == vis) return false;
        v.setVisibility(vis);
        return true;
    }

    private void updateBusyBanner() {
        setVisIfChanged(busyBanner, busy ? View.VISIBLE : View.GONE);
        if (busy) setTextIfChanged(busyTextView, busyMessage);
    }

    private void updateNavigationBar() {
        boolean showNav = (subpagePermissionApp == null);
        setVisIfChanged(bottomDivider, showNav ? View.VISIBLE : View.GONE);
        setVisIfChanged(bottomNavBar, showNav ? View.VISIBLE : View.GONE);
        if (!showNav || renderedNavTab == activeTab) return;
        final int[] iconIds = new int[]{
                ManagerTheme.ICON_APPS, ManagerTheme.ICON_INSTALL,
                ManagerTheme.ICON_ENGINE, ManagerTheme.ICON_DIAG
        };
        for (int i = 0; i < 4; i++) {
            boolean sel = (i == activeTab);
            navPills[i].setBackground(sel ? ManagerTheme.roundedBg(this, ManagerTheme.PRIMARY_CONTAINER, 15, 0, 0) : null);
            navIcons[i].setImageDrawable(new ManagerTheme.MaterialIconDrawable(
                    iconIds[i], sel ? ManagerTheme.ON_PRIMARY_CONTAINER : ManagerTheme.ON_SURFACE_VARIANT, sel, dp(20)));
            navLabels[i].setTextColor(sel ? ManagerTheme.ON_SURFACE : ManagerTheme.ON_SURFACE_VARIANT);
            navLabels[i].setTypeface(sel ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
        }
        renderedNavTab = activeTab;
    }

    private void updateTopAppBar() {
        CompatStatusProbe.Report report = cachedData != null ? cachedData.report : null;
        if (subpagePermissionApp != null) {
            String appName = subpagePermissionApp.optString("label", subpagePermissionApp.optString("package"));
            setVisIfChanged(topBackButton, View.VISIBLE);
            setTextIfChanged(topTitleView, appName);
            setTextIfChanged(topSubtitleView,
                    subpagePermApi == 28 ? "API 28 权限代理与 Lipstick 通知"
                            : "Android 13 容器权限与通知");
            setTextIfChanged(topActionChip, "刷新");
            topActionChip.setEnabled(!subpagePermLoading);
            topActionChip.setAlpha(subpagePermLoading ? 0.55f : 1.0f);
            topActionChip.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    if (subpagePermissionApp != null) openPermissionsSubpage(subpagePermissionApp, subpagePermApi);
                }
            });
            return;
        }

        setVisIfChanged(topBackButton, View.GONE);
        if (activeTab == TAB_APPS) {
            setTextIfChanged(topTitleView, "SailDroid");
            String sub;
            if (report == null) {
                sub = "正在检测运行时引擎…";
            } else if (report.containerPrimary) {
                sub = report.containerRunning
                        ? "Android 13 原生容器 · 运行中"
                        : "Android 13 原生容器 · 待命";
            } else {
                sub = "Android 9 轻量引擎 · 按需运行";
            }
            setTextIfChanged(topSubtitleView, sub);
            setTextIfChanged(topActionChip, "+ 安装");
            topActionChip.setEnabled(true);
            topActionChip.setAlpha(1.0f);
            topActionChip.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) { selectTab(TAB_INSTALL); }
            });
        } else if (activeTab == TAB_INSTALL) {
            setTextIfChanged(topTitleView, "安装应用");
            String sub = (report != null && report.containerPrimary)
                    ? "选择本地 APK / XAPK / APKM，即装即用"
                    : "选择本地 APK / XAPK / APKM 安装包";
            setTextIfChanged(topSubtitleView, sub);
            setTextIfChanged(topActionChip, "刷新");
            topActionChip.setEnabled(true);
            topActionChip.setAlpha(1.0f);
            topActionChip.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    tabDirty[TAB_INSTALL] = true;
                    showActiveSurface(false);
                }
            });
        } else if (activeTab == TAB_ENGINE) {
            setTextIfChanged(topTitleView, "引擎与内存");
            setTextIfChanged(topSubtitleView, "多 API 槽位调度、动态容器内存与任务管理");
            setTextIfChanged(topActionChip, "刷新");
            topActionChip.setEnabled(!refreshing);
            topActionChip.setAlpha(refreshing ? 0.55f : 1.0f);
            topActionChip.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) { requestDashboardRefresh(true); }
            });
        } else {
            setTextIfChanged(topTitleView, "系统诊断");
            setTextIfChanged(topSubtitleView, "容器引擎、图形封面、硬件桥接与纯净边界");
            setTextIfChanged(topActionChip, "刷新");
            topActionChip.setEnabled(!refreshing);
            topActionChip.setAlpha(refreshing ? 0.55f : 1.0f);
            topActionChip.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) { requestDashboardRefresh(true); }
            });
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
            if (activeTab == TAB_APPS) renderAppsTab(body);
            else if (activeTab == TAB_INSTALL) renderInstallTab(body);
            else if (activeTab == TAB_ENGINE) renderEngineTab(body);
            else renderDiagTab(body);
            tabDirty[activeTab] = false;
        }

        if (scrollActiveToTop) tabScrolls[activeTab].scrollTo(0, 0);
    }

    // -------------------------------------------------------------------------
    // Async Data Collection (Multi-Engine Aware, Zero UI Thread Blocking)
    // -------------------------------------------------------------------------

    private AppSnapshot buildAppSnapshot(JSONObject app, JSONObject apiPolicy,
                                         ContainerBridge.ContainerAppsSnapshot cApps) {
        String pkg = app.optString("package", "");
        int effGlobal = apiPolicy != null ? apiPolicy.optInt("effective_global_api", 28) : 28;
        boolean pinned = false;
        int effApi = effGlobal;
        boolean hasLauncher = !app.isNull("launchActivity") && !app.optString("launchActivity", "").isEmpty();

        boolean aotReady = (effApi == 28) && CompatStatusProbe.isAppAotReady(app);
        String aotBadge = (effApi == 28) ? CompatStatusProbe.appAotBadge(app) : "";

        boolean isRunning = false;
        String runBadge = null;
        int runBg = ManagerTheme.INFO_BG;
        int runFg = ManagerTheme.INFO_FG;
        boolean containerSynced = false;

        if (effApi != 28 && cApps != null) {
            containerSynced = cApps.installedPkgs.contains(pkg);
            if (cApps.running) {
                if (pkg.equals(cApps.foregroundPkg)) {
                    isRunning = true;
                    runBadge = "前台运行";
                    runBg = ManagerTheme.INFO_BG;
                    runFg = ManagerTheme.INFO_FG;
                } else if (cApps.parkedPkgs.contains(pkg)) {
                    isRunning = true;
                    runBadge = "后台停靠";
                    runBg = ManagerTheme.TEAL_BG;
                    runFg = ManagerTheme.TEAL_FG;
                } else if (cApps.runningPkgs.contains(pkg)) {
                    isRunning = true;
                    runBadge = "后台驻留";
                    runBg = ManagerTheme.NEUTRAL_BG;
                    runFg = ManagerTheme.NEUTRAL_FG;
                }
            }
        }
        // Only query API 28 host process state when API 28 is the active single engine.
        if (effApi == 28 && !isRunning) {
            try {
                String raw = NativeHost.state(pkg);
                if (raw != null && !raw.isEmpty()) {
                    JSONObject st = new JSONObject(raw);
                    if (st.optBoolean("tombstoned", false)) {
                        runBadge = "墓碑休眠";
                        runBg = ManagerTheme.WARN_BG;
                        runFg = ManagerTheme.WARN_FG;
                    } else if (st.optBoolean("running", false)) {
                        isRunning = true;
                        if (st.optBoolean("frozen", false)) {
                            runBadge = "后台冻结";
                            runBg = ManagerTheme.NEUTRAL_BG;
                            runFg = ManagerTheme.NEUTRAL_FG;
                        } else {
                            runBadge = "运行中";
                            runBg = ManagerTheme.INFO_BG;
                            runFg = ManagerTheme.INFO_FG;
                        }
                    }
                }
            } catch (Throwable ignored) {
            }
        }

        int permSup = 0, permGrant = 0;
        if (effApi == 28) {
            try {
                AppPermissionManager.AppPermissionSummary ps = AppPermissionManager.inspect(app);
                permSup = ps.supportedCount;
                permGrant = ps.grantedCount;
            } catch (Throwable ignored) {
            }
        }
        boolean notifEnabled = readAppNotificationsEnabled(app);
        return new AppSnapshot(pkg, effApi, pinned, hasLauncher, aotReady, aotBadge,
                isRunning, runBadge, runBg, runFg, containerSynced,
                permSup, permGrant, notifEnabled);
    }

    private void requestDashboardRefresh(final boolean announceToast) {
        final int gen = ++dataGeneration;
        refreshing = true;
        if (activeTab == TAB_ENGINE || activeTab == TAB_DIAG) {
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
                String probeSlot = report.containerPrimary ? report.activeSlotId : "api33";
                ContainerBridge.ContainerAppsSnapshot cApps = (report.containerRunning || report.containerPrimary)
                        ? ContainerBridge.appsStatus(probeSlot)
                        : ContainerBridge.ContainerAppsSnapshot.empty(probeSlot);

                Map<String, AppSnapshot> meta = new HashMap<String, AppSnapshot>();
                for (JSONObject app : apps) {
                    String pkg = app.optString("package", "");
                    meta.put(pkg, buildAppSnapshot(app, report.apiPolicy, cApps));
                }

                final DashboardData result = new DashboardData(apps, report, cApps, meta);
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
                            Toast.makeText(InstallerActivity.this, "运行状态已刷新", Toast.LENGTH_SHORT).show();
                        }
                    }
                });
            }
        });
    }

    private void requestFastAppMetaRefresh() {
        final DashboardData base = cachedData;
        if (base == null || base.apps.isEmpty() || fastMetaRefreshing || refreshing) return;
        final int gen = dataGeneration;
        fastMetaRefreshing = true;
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                String probeSlot = base.report.containerPrimary ? base.report.activeSlotId : "api33";
                ContainerBridge.ContainerAppsSnapshot cApps = ContainerBridge.appsStatus(probeSlot);
                Map<String, AppSnapshot> nextMeta = new HashMap<String, AppSnapshot>();
                for (JSONObject app : base.apps) {
                    nextMeta.put(app.optString("package", ""),
                            buildAppSnapshot(app, base.report.apiPolicy, cApps));
                }
                final DashboardData merged = new DashboardData(base.apps, base.report, cApps, nextMeta);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        fastMetaRefreshing = false;
                        if (gen != dataGeneration) return;
                        cachedData = merged;
                        tabDirty[TAB_APPS] = true;
                        tabDirty[TAB_ENGINE] = true;
                        if (subpagePermissionApp == null && (activeTab == TAB_APPS || activeTab == TAB_ENGINE)) {
                            showActiveSurface(false);
                        }
                    }
                });
            }
        });
    }

    // -------------------------------------------------------------------------
    // Tab 0: 应用 (Unified Multi-Engine App Hub)
    // -------------------------------------------------------------------------

    private void renderAppsTab(LinearLayout body) {
        if (cachedData == null && initialLoading) {
            ManagerTheme.addSpaced(this, body, ManagerTheme.loadingCard(this, "正在同步已安装应用与容器状态…"), 12);
            return;
        }
        List<JSONObject> apps = cachedData != null ? cachedData.apps : Collections.<JSONObject>emptyList();
        CompatStatusProbe.Report report = cachedData != null ? cachedData.report : null;
        ContainerBridge.ContainerAppsSnapshot cApps = cachedData != null ? cachedData.containerApps : null;

        // 1. Modern 3-Tile Multi-Engine Hero Strip
        int runningCount = 0;
        for (JSONObject app : apps) {
            AppSnapshot s = cachedData.meta.get(app.optString("package", ""));
            if (s != null && s.running) runningCount++;
        }
        LinearLayout metricsRow = new LinearLayout(this);
        metricsRow.setOrientation(LinearLayout.HORIZONTAL);
        ManagerTheme.addMetricTile(this, metricsRow, String.valueOf(apps.size()), "已安装应用",
                ManagerTheme.PRIMARY, true, null);

        String activeVal;
        String activeCap;
        int activeColor;
        if (report != null && report.containerPrimary) {
            if (report.containerRunning) {
                int tasks = cApps != null ? Math.max(cApps.activeTaskCount(), runningCount) : runningCount;
                boolean standbyFrozen = "standby_frozen".equals(report.prewarmState);
                activeVal = tasks > 0 ? (tasks + " 活跃") : (standbyFrozen ? "常驻待命" : "运行中");
                activeCap = "Android 13" + (tasks == 0 && standbyFrozen ? " · 秒开" : " 容器");
                activeColor = ManagerTheme.OK_FG;
            } else {
                activeVal = report.bootAutostart ? "待预热" : "待命";
                activeCap = "Android 13 容器";
                activeColor = ManagerTheme.ON_SURFACE_VARIANT;
            }
        } else {
            activeVal = runningCount + " 活跃";
            activeCap = "API 28 进程";
            activeColor = runningCount > 0 ? ManagerTheme.PRIMARY : ManagerTheme.ON_SURFACE_VARIANT;
        }
        ManagerTheme.addMetricTile(this, metricsRow, activeVal, activeCap, activeColor, true,
                new View.OnClickListener() {
                    @Override public void onClick(View v) { selectTab(TAB_ENGINE); }
                });

        String memVal = "-";
        String memCap = "可用内存";
        int memColor = ManagerTheme.OK_FG;
        if (report != null) {
            if (report.containerPrimary && report.containerRunning && report.containerMemory != null
                    && report.containerMemory.optBoolean("cgroup_active", false)) {
                long curMb = report.containerMemory.optLong("current_mb", 0L);
                long wsMb = report.containerMemory.optLong("working_set_mb", 0L);
                long effMb = wsMb > 0 ? wsMb : curMb;
                String factor = report.containerMemory.optString("memory_factor", "NORMAL");
                memVal = ManagerTheme.formatMb(effMb);
                memCap = "实际独占";
                memColor = "CRITICAL".equalsIgnoreCase(factor) ? ManagerTheme.ERR_FG
                        : ("LOW".equalsIgnoreCase(factor) ? ManagerTheme.WARN_FG : ManagerTheme.PRIMARY);
            } else {
                memVal = ManagerTheme.formatMb(report.memAvailableMb);
                memCap = "宿主可用";
                memColor = report.memAvailableMb >= 400 ? ManagerTheme.OK_FG : ManagerTheme.WARN_FG;
            }
        }
        ManagerTheme.addMetricTile(this, metricsRow, memVal, memCap, memColor, false,
                new View.OnClickListener() {
                    @Override public void onClick(View v) { selectTab(TAB_ENGINE); }
                });
        ManagerTheme.addSpaced(this, body, metricsRow, 12);
        renderGithubSlotInstallCardIfRelevant(body, report, false);

        // 2. Live Engine & Health Status Strip
        if (report != null) {
            LinearLayout strip = new LinearLayout(this);
            strip.setOrientation(LinearLayout.HORIZONTAL);
            strip.setGravity(Gravity.CENTER_VERTICAL);
            int bg = report.errCount > 0 ? ManagerTheme.ERR_BG : ManagerTheme.SURFACE_CARD;
            int pressed = report.errCount > 0 ? 0xfff8d3d0 : ManagerTheme.PRESS_LIGHT;
            int stroke = report.errCount > 0 ? 0xfff5c2c0 : ManagerTheme.OUTLINE_VARIANT;
            strip.setBackground(ManagerTheme.stateBg(this, bg, pressed, 14, stroke, 1));
            strip.setPadding(dp(14), dp(10), dp(12), dp(10));
            strip.setOnClickListener(new View.OnClickListener() {
                @Override public void onClick(View v) { selectTab(TAB_DIAG); }
            });

            ImageView shield = new ImageView(this);
            shield.setImageDrawable(new ManagerTheme.MaterialIconDrawable(
                    ManagerTheme.ICON_DIAG, report.errCount > 0 ? ManagerTheme.ERR_FG : ManagerTheme.OK_FG, true, dp(20)));
            LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(dp(22), dp(22));
            slp.rightMargin = dp(10);
            strip.addView(shield, slp);

            LinearLayout hText = new LinearLayout(this);
            hText.setOrientation(LinearLayout.VERTICAL);
            String title = report.errCount > 0
                    ? ("系统异常 · " + report.errCount + " 项需关注")
                    : ("运行环境就绪 · " + report.okCount + " 项正常");
            hText.addView(ManagerTheme.label(this, title, 13.5f,
                    report.errCount > 0 ? ManagerTheme.ERR_FG : ManagerTheme.ON_SURFACE, true));
            TextView hSub = ManagerTheme.label(this, report.engineSummary, 11.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            hSub.setSingleLine(true);
            hSub.setEllipsize(TextUtils.TruncateAt.END);
            hText.addView(hSub);
            strip.addView(hText, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

            ImageView chev = new ImageView(this);
            chev.setImageDrawable(new ManagerTheme.MaterialIconDrawable(
                    ManagerTheme.ICON_CHEVRON, ManagerTheme.ON_SURFACE_VARIANT, false, dp(18)));
            strip.addView(chev, new LinearLayout.LayoutParams(dp(20), dp(20)));
            ManagerTheme.addSpaced(this, body, strip, 14);
        }

        // 3. Filter Chip Row (全部 / 运行中 / API 33 / API 28)
        int c33 = 0, c28 = 0;
        for (JSONObject app : apps) {
            AppSnapshot s = cachedData.meta.get(app.optString("package", ""));
            if (s == null) continue;
            if (s.effectiveApi == 28) c28++;
            else c33++;
        }
        HorizontalScrollView filterScroll = new HorizontalScrollView(this);
        filterScroll.setHorizontalScrollBarEnabled(false);
        LinearLayout filterRow = new LinearLayout(this);
        filterRow.setOrientation(LinearLayout.HORIZONTAL);
        addFilterChipToRow(filterRow, "全部 (" + apps.size() + ")", FILTER_ALL);
        addFilterChipToRow(filterRow, "运行中 (" + runningCount + ")", FILTER_RUNNING);
        if (c33 > 0) addFilterChipToRow(filterRow, "Android 13 (" + c33 + ")", FILTER_API33);
        if (c28 > 0) addFilterChipToRow(filterRow, "Android 9 (" + c28 + ")", FILTER_API28);
        filterScroll.addView(filterRow);
        ManagerTheme.addSpaced(this, body, filterScroll, 12);

        if (apps.isEmpty()) {
            LinearLayout empty = ManagerTheme.card(this);
            empty.setGravity(Gravity.CENTER_HORIZONTAL);
            empty.setPadding(dp(24), dp(28), dp(24), dp(24));
            FrameLayout circle = new FrameLayout(this);
            circle.setBackground(ManagerTheme.roundedBg(this, ManagerTheme.SECONDARY_CONTAINER, 28, 0, 0));
            ImageView iv = new ImageView(this);
            iv.setImageDrawable(new ManagerTheme.MaterialIconDrawable(ManagerTheme.ICON_APPS, ManagerTheme.PRIMARY, false, dp(26)));
            circle.addView(iv, new FrameLayout.LayoutParams(dp(28), dp(28), Gravity.CENTER));
            LinearLayout.LayoutParams icLp = new LinearLayout.LayoutParams(dp(56), dp(56));
            icLp.bottomMargin = dp(12);
            empty.addView(circle, icLp);
            TextView et = ManagerTheme.label(this, "尚未安装 Android 应用", 16f, ManagerTheme.ON_SURFACE, true);
            et.setGravity(Gravity.CENTER);
            empty.addView(et);
            TextView es = ManagerTheme.label(this, "前往“安装”页选择本地 APK / XAPK，即可接入 SailDroid 运行。",
                    13f, ManagerTheme.ON_SURFACE_VARIANT, false);
            es.setGravity(Gravity.CENTER);
            es.setPadding(0, dp(6), 0, dp(16));
            empty.addView(es);
            empty.addView(ManagerTheme.filledButton(this, "选择 APK 安装", new View.OnClickListener() {
                @Override public void onClick(View v) { selectTab(TAB_INSTALL); }
            }), new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
            ManagerTheme.addSpaced(this, body, empty, 12);
            return;
        }

        // Sort running apps first when viewing "运行中", otherwise alphabetical
        List<JSONObject> shown = new ArrayList<JSONObject>();
        for (JSONObject app : apps) {
            AppSnapshot snap = cachedData.meta.get(app.optString("package", ""));
            if (appFilter == FILTER_RUNNING && (snap == null || !snap.running)) continue;
            if (appFilter == FILTER_API33 && (snap == null || snap.effectiveApi == 28)) continue;
            if (appFilter == FILTER_API28 && (snap == null || snap.effectiveApi != 28)) continue;
            shown.add(app);
        }

        if (shown.isEmpty()) {
            LinearLayout emptyF = ManagerTheme.card(this);
            emptyF.addView(ManagerTheme.label(this, "当前筛选条件下没有应用", 14.5f, ManagerTheme.ON_SURFACE, true));
            TextView sub = ManagerTheme.label(this, "点击上方“全部”可查看全部已安装的 Android 应用。",
                    12.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            sub.setPadding(0, dp(4), 0, 0);
            emptyF.addView(sub);
            ManagerTheme.addSpaced(this, body, emptyF, 12);
            return;
        }

        for (final JSONObject app : shown) {
            ManagerTheme.addSpaced(this, body, buildAppCard(app), 10);
        }
    }

    private void addFilterChipToRow(LinearLayout row, String label, final int filterId) {
        TextView chip = ManagerTheme.filterChip(this, label, appFilter == filterId, true, new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                if (appFilter != filterId) {
                    appFilter = filterId;
                    tabDirty[TAB_APPS] = true;
                    showActiveSurface(false);
                }
            }
        });
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.rightMargin = dp(8);
        row.addView(chip, lp);
    }

    private LinearLayout buildAppCard(final JSONObject app) {
        final String pkg = app.optString("package");
        final String label = app.optString("label", pkg);
        final String version = app.optString("versionName", "");
        final AppSnapshot snap = cachedData != null ? cachedData.meta.get(pkg) : null;
        final int effApi = snap != null ? snap.effectiveApi : 33;
        final boolean hasLauncher = snap == null || snap.hasLauncher;

        LinearLayout card = ManagerTheme.card(this);

        LinearLayout top = new LinearLayout(this);
        top.setOrientation(LinearLayout.HORIZONTAL);
        top.setGravity(Gravity.CENTER_VERTICAL);

        FrameLayout iconWrap = new FrameLayout(this);
        iconWrap.setBackground(ManagerTheme.roundedBg(this, ManagerTheme.SURFACE_LOW, 12, ManagerTheme.OUTLINE_VARIANT, 1));
        final ImageView icon = new ImageView(this);
        icon.setScaleType(ImageView.ScaleType.FIT_CENTER);
        loadAppIconAsync(icon, app.optString("icon", ""));
        iconWrap.addView(icon, new FrameLayout.LayoutParams(dp(44), dp(44), Gravity.CENTER));
        LinearLayout.LayoutParams iconLp = new LinearLayout.LayoutParams(dp(48), dp(48));
        iconLp.rightMargin = dp(12);
        top.addView(iconWrap, iconLp);

        LinearLayout metaCol = new LinearLayout(this);
        metaCol.setOrientation(LinearLayout.VERTICAL);

        LinearLayout titleLine = new LinearLayout(this);
        titleLine.setOrientation(LinearLayout.HORIZONTAL);
        titleLine.setGravity(Gravity.CENTER_VERTICAL);
        TextView titleTv = ManagerTheme.label(this, label, 15.5f, ManagerTheme.ON_SURFACE, true);
        titleTv.setSingleLine(true);
        titleTv.setEllipsize(TextUtils.TruncateAt.END);
        titleLine.addView(titleTv, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        if (!version.isEmpty()) {
            TextView verTv = ManagerTheme.label(this, "v" + version, 11.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            verTv.setPadding(dp(6), 0, 0, 0);
            verTv.setSingleLine(true);
            titleLine.addView(verTv);
        }
        metaCol.addView(titleLine);

        TextView pkgTv = ManagerTheme.label(this, pkg, 11.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
        pkgTv.setSingleLine(true);
        pkgTv.setEllipsize(TextUtils.TruncateAt.MIDDLE);
        pkgTv.setPadding(0, dp(1), 0, dp(6));
        metaCol.addView(pkgTv);

        // Clean engine-accurate status chips (ZERO fake AOT badges on API 33!)
        HorizontalScrollView chipScroll = new HorizontalScrollView(this);
        chipScroll.setHorizontalScrollBarEnabled(false);
        LinearLayout chips = new LinearLayout(this);
        chips.setOrientation(LinearLayout.HORIZONTAL);

        // 1. Live running badge (highest priority)
        if (snap != null && snap.runBadge != null) {
            ManagerTheme.addChip(this, chips, snap.runBadge, snap.runBg, snap.runFg);
        }

        // 2. Engine tier chip
        String engineLabel = (snap != null && snap.pinnedApi ? "固定 " : "")
                + (effApi == 33 ? "Android 13" : "Android 9");
        ManagerTheme.addChip(this, chips, engineLabel,
                (snap != null && snap.pinnedApi) ? ManagerTheme.INFO_BG : ManagerTheme.NEUTRAL_BG,
                (snap != null && snap.pinnedApi) ? ManagerTheme.INFO_FG : ManagerTheme.NEUTRAL_FG);

        // 3. Container sync / API 28 AOT chip (engine-appropriate!)
        if (effApi != 28) {
            if (cachedData != null && cachedData.report != null) {
                if (ContainerBridge.isPackageFrozenBg(cachedData.report.containerMemory, pkg)) {
                    ManagerTheme.addChip(this, chips, "已冻结省电", ManagerTheme.OK_BG, ManagerTheme.OK_FG);
                }
                if (ContainerBridge.isPackageKeepAlive(cachedData.report.containerPower, pkg)) {
                    ManagerTheme.addChip(this, chips, "保活白名单", ManagerTheme.INFO_BG, ManagerTheme.INFO_FG);
                }
            }
            if (snap != null && snap.containerSynced && !snap.running) {
                ManagerTheme.addChip(this, chips, "容器已就绪", ManagerTheme.OK_BG, ManagerTheme.OK_FG);
            }
            if (!hasLauncher) {
                ManagerTheme.addChip(this, chips, "后台服务组件", ManagerTheme.NEUTRAL_BG, ManagerTheme.NEUTRAL_FG);
            }
        } else if (snap != null) {
            ManagerTheme.addChip(this, chips, snap.aotBadge,
                    snap.aotReady ? ManagerTheme.OK_BG : ManagerTheme.WARN_BG,
                    snap.aotReady ? ManagerTheme.OK_FG : ManagerTheme.WARN_FG);
            if (snap.permSupported > 0) {
                ManagerTheme.addChip(this, chips, "权限 " + snap.permGranted + "/" + snap.permSupported,
                        ManagerTheme.NEUTRAL_BG, ManagerTheme.NEUTRAL_FG);
            }
        }

        if (snap != null && !snap.notificationsEnabled) {
            ManagerTheme.addChip(this, chips, "通知已静音", ManagerTheme.WARN_BG, ManagerTheme.WARN_FG);
        }

        chipScroll.addView(chips);
        metaCol.addView(chipScroll);

        top.addView(metaCol, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        card.addView(top);

        // Clean 3-button action row
        LinearLayout actions = new LinearLayout(this);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        actions.setPadding(0, dp(12), 0, 0);

        Button openBtn = hasLauncher
                ? ManagerTheme.filledButton(this, (snap != null && snap.running) ? "切换" : "打开",
                    new View.OnClickListener() {
                        @Override
                        public void onClick(View v) { launchAppSafe(pkg, label); }
                    })
                : ManagerTheme.disabledButton(this, "后台组件");

        Button permBtn = ManagerTheme.tonalButton(this, "权限", new View.OnClickListener() {
            @Override
            public void onClick(View v) { openPermissionsSubpage(app, effApi); }
        });

        Button moreBtn = ManagerTheme.outlinedButton(this, "管理", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                if (busy) {
                    Toast.makeText(InstallerActivity.this, "请等待当前任务完成。", Toast.LENGTH_SHORT).show();
                    return;
                }
                showAppManageMenu(app, snap);
            }
        });

        LinearLayout.LayoutParams lp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.1f);
        lp1.rightMargin = dp(8);
        LinearLayout.LayoutParams lp2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);
        lp2.rightMargin = dp(8);
        LinearLayout.LayoutParams lp3 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);

        actions.addView(openBtn, lp1);
        actions.addView(permBtn, lp2);
        actions.addView(moreBtn, lp3);
        card.addView(actions);
        return card;
    }

    private void launchAppSafe(String pkg, String label) {
        if (busy) {
            Toast.makeText(this, "当前有任务正在执行，请稍候。", Toast.LENGTH_SHORT).show();
            return;
        }
        try {
            SdAppRegistry.launch(pkg);
            Toast.makeText(this, "正在启动 " + label + "…", Toast.LENGTH_SHORT).show();
        } catch (Exception error) {
            failure(error);
        }
    }

    private void loadAppIconAsync(final ImageView target, final String iconPath) {
        if (iconPath == null || iconPath.isEmpty()) {
            target.setTag(null);
            target.setImageDrawable(new ManagerTheme.MaterialIconDrawable(
                    ManagerTheme.ICON_APK, ManagerTheme.PRIMARY, false, dp(24)));
            return;
        }
        Bitmap cached = iconCache.get(iconPath);
        if (cached != null && !cached.isRecycled()) {
            target.setTag(iconPath);
            target.setImageBitmap(cached);
            return;
        }
        target.setTag(iconPath);
        target.setImageDrawable(new ManagerTheme.MaterialIconDrawable(
                ManagerTheme.ICON_APK, ManagerTheme.PRIMARY, false, dp(24)));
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
                        if (iconPath.equals(target.getTag())) target.setImageBitmap(decoded);
                    }
                });
            }
        });
    }

    private void showAppManageMenu(final JSONObject app, final AppSnapshot snap) {
        final String pkg = app.optString("package");
        final String label = app.optString("label", pkg);
        final int effApi = snap != null ? snap.effectiveApi : 33;
        final boolean notifOn = snap != null ? snap.notificationsEnabled : readAppNotificationsEnabled(app);

        final List<String> itemLabels = new ArrayList<String>();
        final List<String> itemKeys = new ArrayList<String>();

        itemLabels.add("强制停止运行");
        itemKeys.add("stop");
        itemLabels.add("清理应用缓存");
        itemKeys.add("cache");
        itemLabels.add("查看诊断与运行日志");
        itemKeys.add("logs");
        if (effApi == 28) {
            itemLabels.add("重新编译 API 28 AOT 缓存");
            itemKeys.add("aot");
        }
        itemLabels.add(notifOn ? "静音 Lipstick 系统通知" : "开启 Lipstick 系统通知");
        itemKeys.add("notif");
        itemLabels.add("权限与通知管理");
        itemKeys.add("perms");
        final boolean isKeepAlive = effApi >= 33
                && cachedData != null && cachedData.report != null
                && ContainerBridge.isPackageKeepAlive(cachedData.report.containerPower, pkg);
        if (effApi >= 33) {
            itemLabels.add(isKeepAlive ? "移出息屏保活白名单（允许深度冻结）" : "加入息屏防冻结保活白名单");
            itemKeys.add("keepalive");
        }
        itemLabels.add("卸载应用（同步清理容器数据）");
        itemKeys.add("uninstall");

        dismissActiveDialog();
        activeDialog = new AlertDialog.Builder(this)
                .setTitle(label + " · 管理")
                .setItems(itemLabels.toArray(new String[0]), new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        String key = itemKeys.get(which);
                        if ("stop".equals(key)) forceStopApp(pkg, label, effApi);
                        else if ("cache".equals(key)) clearAppCache(app, label, effApi);
                        else if ("logs".equals(key)) showAppDiagnosticLogs(app, label, effApi);
                        else if ("aot".equals(key)) compileSingleAppAot(pkg, label);
                        else if ("notif".equals(key)) {
                            final boolean next = !notifOn;
                            if (writeAppNotificationsEnabled(app, next)) {
                                if (effApi >= 33) {
                                    final String sid = ContainerBridge.slotIdForApi(effApi);
                                    bgExecutor.execute(new Runnable() {
                                        @Override public void run() {
                                            ContainerBridge.setAppNotifications(sid, pkg, next);
                                        }
                                    });
                                }
                                Toast.makeText(InstallerActivity.this,
                                        label + (next ? " 已开启系统通知" : " 已静音系统通知"),
                                        Toast.LENGTH_SHORT).show();
                                requestFastAppMetaRefresh();
                            } else {
                                Toast.makeText(InstallerActivity.this, "无法写入通知策略", Toast.LENGTH_SHORT).show();
                            }
                        } else if ("perms".equals(key)) openPermissionsSubpage(app, effApi);
                        else if ("keepalive".equals(key)) toggleAppKeepAlive(pkg, label, effApi, !isKeepAlive);
                        else if ("uninstall".equals(key)) confirmUninstall(pkg, label);
                    }
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void forceStopApp(final String pkg, final String label, final int effApi) {
        if (pkg == null || pkg.isEmpty()) return;
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                int stopped = NativeHost.forceStopPackageSafe(pkg);
                if (effApi != 28) {
                    JSONObject cr = ContainerBridge.forceStop(ContainerBridge.slotIdForApi(effApi), pkg);
                    if (cr.optBoolean("stopped", false) && stopped <= 0) stopped = 1;
                }
                final int totalStopped = stopped;
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        String msg = totalStopped > 0
                                ? (label + " 已强制停止")
                                : (totalStopped == 0 ? (label + " 当前未运行") : "强制停止失败");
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

    private void clearAppCache(final JSONObject app, final String label, final int effApi) {
        final String pkg = app.optString("package", "");
        final String dataPath = app.optString("data", "");
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                long freed = 0L;
                if (!dataPath.isEmpty()) {
                    File dataDir = new File(dataPath);
                    freed += deleteCacheChildrenSafe(new File(dataDir, "cache"), null);
                    freed += deleteCacheChildrenSafe(new File(dataDir, "code_cache"), "compiled-permissions.bin");
                }
                if (effApi != 28 && !pkg.isEmpty()) {
                    JSONObject cr = ContainerBridge.clearCache(ContainerBridge.slotIdForApi(effApi), pkg);
                    freed += Math.max(0L, cr.optLong("freed_bytes", 0L));
                }
                final long totalFreed = freed;
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        Toast.makeText(InstallerActivity.this,
                                totalFreed > 0
                                        ? (label + " 已清理缓存 " + ManagerTheme.formatBytes(totalFreed))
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
            for (int i = from; i < lines.length; i++) sb.append(lines[i]).append('\n');
            return sb.toString();
        } catch (Throwable err) {
            return "(读取失败: " + err.getMessage() + ")\n";
        }
    }

    private void showAppDiagnosticLogs(final JSONObject app, final String label, final int effApi) {
        final String pkg = app.optString("package");
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                StringBuilder report = new StringBuilder();
                if (effApi != 28) {
                    String slotId = ContainerBridge.slotIdForApi(effApi);
                    JSONObject res = ContainerBridge.getAppLogs(slotId, pkg);
                    report.append("=== Android 13 容器实时日志 (").append(pkg).append(") ===\n");
                    if (res.optBoolean("ok", false)) {
                        String pid = res.optString("pid", "");
                        if (!pid.isEmpty()) report.append("PID: ").append(pid).append('\n');
                        report.append(res.optString("logs", ""));
                    } else {
                        report.append(res.optString("detail", "无法读取容器日志")).append('\n');
                    }
                } else {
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
                        report.append("=== API 28 运行日志: ").append(latestLog.getName())
                                .append(" (").append(ManagerTheme.formatBytes(latestLog.length())).append(") ===\n");
                        report.append(readTailLines(latestLog, 70, 24576));
                    } else {
                        report.append("=== 暂无 API 28 运行日志 ===\n");
                    }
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
                        tv.setTextColor(ManagerTheme.ON_SURFACE);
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
                                                        "已复制到剪贴板", Toast.LENGTH_SHORT).show();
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
    // Tab 1: 安装 (APK / XAPK / APKM Local File Browser)
    // -------------------------------------------------------------------------

    private void renderInstallTab(LinearLayout body) {
        final File current = browseDir != null ? browseDir : defaultDownloadsDir();
        final File downloads = defaultDownloadsDir();
        final File homeDir = defaultHomeDir();

        LinearLayout chipRow = new LinearLayout(this);
        chipRow.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams cLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        cLp.rightMargin = dp(8);
        chipRow.addView(ManagerTheme.filterChip(this, "下载目录", samePath(current, downloads), true,
                new View.OnClickListener() {
                    @Override public void onClick(View v) {
                        browseDir = downloads;
                        tabDirty[TAB_INSTALL] = true;
                        showActiveSurface(true);
                    }
                }), cLp);
        LinearLayout.LayoutParams cLp2 = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        cLp2.rightMargin = dp(8);
        chipRow.addView(ManagerTheme.filterChip(this, "主目录", samePath(current, homeDir), true,
                new View.OnClickListener() {
                    @Override public void onClick(View v) {
                        browseDir = homeDir;
                        tabDirty[TAB_INSTALL] = true;
                        showActiveSurface(true);
                    }
                }), cLp2);
        final File parent = current.getParentFile();
        chipRow.addView(ManagerTheme.filterChip(this, "↑ 上一级", false, parent != null,
                new View.OnClickListener() {
                    @Override public void onClick(View v) {
                        if (parent != null) {
                            browseDir = parent;
                            tabDirty[TAB_INSTALL] = true;
                            showActiveSurface(true);
                        }
                    }
                }));
        ManagerTheme.addSpaced(this, body, chipRow, 10);

        // Current path pill
        LinearLayout pathBar = new LinearLayout(this);
        pathBar.setOrientation(LinearLayout.HORIZONTAL);
        pathBar.setGravity(Gravity.CENTER_VERTICAL);
        pathBar.setBackground(ManagerTheme.roundedBg(this, ManagerTheme.SURFACE_LOW, 12, 0, 0));
        pathBar.setPadding(dp(12), dp(9), dp(12), dp(9));
        ImageView pathIv = new ImageView(this);
        pathIv.setImageDrawable(new ManagerTheme.MaterialIconDrawable(
                ManagerTheme.ICON_FOLDER, ManagerTheme.ON_SURFACE_VARIANT, false, dp(16)));
        LinearLayout.LayoutParams pilp = new LinearLayout.LayoutParams(dp(18), dp(18));
        pilp.rightMargin = dp(8);
        pathBar.addView(pathIv, pilp);
        TextView pathTv = ManagerTheme.label(this, current.getAbsolutePath(), 12f, ManagerTheme.ON_SURFACE_VARIANT, false);
        pathTv.setSingleLine(true);
        pathTv.setEllipsize(TextUtils.TruncateAt.START);
        pathBar.addView(pathTv, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        ManagerTheme.addSpaced(this, body, pathBar, 12);

        File[] entries = current.listFiles();
        if (entries == null) {
            LinearLayout card = ManagerTheme.card(this);
            card.addView(ManagerTheme.label(this, "无法读取此目录", 15f, ManagerTheme.ON_SURFACE, true));
            TextView sub = ManagerTheme.label(this, "当前用户没有访问此目录的权限，请切换到“下载目录”。",
                    12.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            sub.setPadding(0, dp(4), 0, 0);
            card.addView(sub);
            ManagerTheme.addSpaced(this, body, card, 12);
            return;
        }

        List<File> apks = new ArrayList<File>();
        List<File> dirs = new ArrayList<File>();
        for (File entry : entries) {
            String name = entry.getName();
            if (name.startsWith(".")) continue;
            if (entry.isDirectory()) dirs.add(entry);
            else if (SdAppRegistry.isInstallableFileName(name)) apks.add(entry);
        }
        Comparator<File> byName = new Comparator<File>() {
            @Override public int compare(File a, File b) { return a.getName().compareToIgnoreCase(b.getName()); }
        };
        Collections.sort(apks, byName);
        Collections.sort(dirs, byName);

        if (!apks.isEmpty()) {
            TextView apkHead = ManagerTheme.label(this, "可安装包 (" + apks.size() + ")", 13.5f, ManagerTheme.PRIMARY, true);
            apkHead.setPadding(dp(2), 0, dp(2), dp(8));
            body.addView(apkHead);

            LinearLayout apkCard = ManagerTheme.card(this);
            apkCard.setPadding(dp(12), dp(6), dp(12), dp(6));
            for (int i = 0; i < apks.size(); i++) {
                final File apk = apks.get(i);
                if (i > 0) apkCard.addView(ManagerTheme.hairline(this, ManagerTheme.SURFACE_LOW));

                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setPadding(dp(4), dp(10), dp(4), dp(10));
                row.setBackground(ManagerTheme.stateBg(this, ManagerTheme.SURFACE_CARD, ManagerTheme.PRESS_LIGHT, 10, 0, 0));
                row.setOnClickListener(new View.OnClickListener() {
                    @Override public void onClick(View v) {
                        if (busy) {
                            Toast.makeText(InstallerActivity.this, "请等待当前任务完成。", Toast.LENGTH_SHORT).show();
                            return;
                        }
                        confirmInstall(apk);
                    }
                });

                FrameLayout badge = new FrameLayout(this);
                badge.setBackground(ManagerTheme.roundedBg(this, ManagerTheme.SECONDARY_CONTAINER, 10, 0, 0));
                ImageView iv = new ImageView(this);
                iv.setImageDrawable(new ManagerTheme.MaterialIconDrawable(ManagerTheme.ICON_APK, ManagerTheme.PRIMARY, false, dp(20)));
                badge.addView(iv, new FrameLayout.LayoutParams(dp(22), dp(22), Gravity.CENTER));
                LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(dp(40), dp(40));
                blp.rightMargin = dp(12);
                row.addView(badge, blp);

                LinearLayout col = new LinearLayout(this);
                col.setOrientation(LinearLayout.VERTICAL);
                TextView fn = ManagerTheme.label(this, apk.getName(), 14f, ManagerTheme.ON_SURFACE, true);
                fn.setMaxLines(2);
                fn.setEllipsize(TextUtils.TruncateAt.MIDDLE);
                col.addView(fn);
                col.addView(ManagerTheme.label(this, ManagerTheme.formatBytes(apk.length()) + " · 点击安装",
                        11.5f, ManagerTheme.ON_SURFACE_VARIANT, false));
                row.addView(col, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

                TextView instPill = ManagerTheme.label(this, "安装", 12.5f, ManagerTheme.ON_PRIMARY, true);
                instPill.setBackground(ManagerTheme.roundedBg(this, busy ? ManagerTheme.OUTLINE : ManagerTheme.PRIMARY, 14, 0, 0));
                instPill.setPadding(dp(12), dp(5), dp(12), dp(5));
                LinearLayout.LayoutParams plp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                plp.leftMargin = dp(8);
                row.addView(instPill, plp);
                apkCard.addView(row);
            }
            ManagerTheme.addSpaced(this, body, apkCard, 14);
        } else {
            LinearLayout emptyApk = ManagerTheme.card(this);
            emptyApk.addView(ManagerTheme.label(this, "当前目录未发现安装包", 14.5f, ManagerTheme.ON_SURFACE, true));
            TextView hint = ManagerTheme.label(this, "支持 .apk / .xapk / .apkm / .apks，请浏览子目录或放入 ~/Downloads 后刷新。",
                    12.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            hint.setPadding(0, dp(4), 0, 0);
            emptyApk.addView(hint);
            ManagerTheme.addSpaced(this, body, emptyApk, 14);
        }

        if (!dirs.isEmpty()) {
            TextView dirHead = ManagerTheme.label(this, "文件夹 (" + dirs.size() + ")", 13.5f, ManagerTheme.ON_SURFACE_VARIANT, true);
            dirHead.setPadding(dp(2), 0, dp(2), dp(8));
            body.addView(dirHead);

            LinearLayout dirCard = ManagerTheme.card(this);
            dirCard.setPadding(dp(12), dp(4), dp(12), dp(4));
            for (int i = 0; i < dirs.size(); i++) {
                final File dir = dirs.get(i);
                if (i > 0) dirCard.addView(ManagerTheme.hairline(this, ManagerTheme.SURFACE_LOW));

                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setPadding(dp(4), dp(10), dp(4), dp(10));
                row.setBackground(ManagerTheme.stateBg(this, ManagerTheme.SURFACE_CARD, ManagerTheme.PRESS_LIGHT, 10, 0, 0));
                row.setOnClickListener(new View.OnClickListener() {
                    @Override public void onClick(View v) {
                        browseDir = dir;
                        tabDirty[TAB_INSTALL] = true;
                        showActiveSurface(true);
                    }
                });

                FrameLayout badge = new FrameLayout(this);
                badge.setBackground(ManagerTheme.roundedBg(this, ManagerTheme.SURFACE_LOW, 10, 0, 0));
                ImageView iv = new ImageView(this);
                iv.setImageDrawable(new ManagerTheme.MaterialIconDrawable(
                        ManagerTheme.ICON_FOLDER, ManagerTheme.ON_SURFACE_VARIANT, false, dp(18)));
                badge.addView(iv, new FrameLayout.LayoutParams(dp(20), dp(20), Gravity.CENTER));
                LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(dp(36), dp(36));
                blp.rightMargin = dp(12);
                row.addView(badge, blp);

                TextView dn = ManagerTheme.label(this, dir.getName(), 14f, ManagerTheme.ON_SURFACE, false);
                dn.setSingleLine(true);
                dn.setEllipsize(TextUtils.TruncateAt.END);
                row.addView(dn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

                ImageView chev = new ImageView(this);
                chev.setImageDrawable(new ManagerTheme.MaterialIconDrawable(
                        ManagerTheme.ICON_CHEVRON, ManagerTheme.ON_SURFACE_VARIANT, false, dp(18)));
                row.addView(chev, new LinearLayout.LayoutParams(dp(18), dp(18)));
                dirCard.addView(row);
            }
            ManagerTheme.addSpaced(this, body, dirCard, 12);
        }
    }

    // -------------------------------------------------------------------------
    // Tab 2: 引擎 (Multi-API Engine Control + Dynamic Container Memory + Active Tasks)
    // -------------------------------------------------------------------------

    private boolean isSlotInstalled(JSONObject apiPolicy, int api) {
        if (apiPolicy == null) return api == 28;
        JSONArray slots = apiPolicy.optJSONArray("slots");
        if (slots == null) return api == 28;
        for (int i = 0; i < slots.length(); i++) {
            JSONObject s = slots.optJSONObject(i);
            if (s != null && s.optInt("api", 0) == api && s.optBoolean("installed", false)) return true;
        }
        return api == 28;
    }

    private void renderEngineTab(LinearLayout body) {
        if (cachedData == null && initialLoading) {
            ManagerTheme.addSpaced(this, body, ManagerTheme.loadingCard(this, "正在读取多 API 引擎与容器内存遥测…"), 12);
            return;
        }
        CompatStatusProbe.Report report = cachedData != null ? cachedData.report : null;
        ContainerBridge.ContainerAppsSnapshot cApps = cachedData != null ? cachedData.containerApps : null;
        List<JSONObject> apps = cachedData != null ? cachedData.apps : Collections.<JSONObject>emptyList();

        renderGithubSlotInstallCardIfRelevant(body, report, true);
        renderMultiApiEngineCard(body, report);
        if (report == null || report.containerPrimary) {
            renderBootPrewarmAndFusionCard(body, report);
            renderContainerMemoryCard(body, report);
            renderContainerPowerCard(body, report);
        }
        if (cApps != null && cApps.running && cApps.activeTaskCount() > 0) {
            renderActiveContainerTasksCard(body, apps, cApps);
        }
        if (report != null && !report.containerPrimary) {
            renderApi28MaintenanceCard(body, apps, report);
        }
    }

    private void renderMultiApiEngineCard(LinearLayout body, CompatStatusProbe.Report report) {
        JSONObject pol = report != null ? report.apiPolicy : null;
        LinearLayout card = ManagerTheme.card(this);

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        head.addView(ManagerTheme.label(this, "运行引擎版本（单选互斥）", 16f, ManagerTheme.ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        int effGlobal = pol != null ? pol.optInt("effective_global_api", 28) : 28;
        int recApi = pol != null ? pol.optInt("recommended_api", 28) : 28;
        head.addView(ManagerTheme.semanticPill(this, "当前 API " + effGlobal, CompatStatusProbe.LEVEL_OK));
        card.addView(head);

        String kernelInfo = "同一时间仅启用一个 API 引擎，切换时自动停止旧引擎并释放内存";
        if (pol != null && pol.optJSONObject("kernel") != null) {
            JSONObject k = pol.optJSONObject("kernel");
            kernelInfo = "内核 " + k.optString("release", "Linux")
                    + " · 推荐 API " + recApi
                    + " · 单引擎互斥运行（切换时自动停止旧引擎）";
        }
        TextView sub = ManagerTheme.label(this, kernelInfo, 12f, ManagerTheme.ON_SURFACE_VARIANT, false);
        sub.setLineSpacing(dp(2), 1.0f);
        sub.setPadding(0, dp(6), 0, dp(10));
        card.addView(sub);

        // Strict single-select API radio chips (only installed tiers shown; exactly one active).
        HorizontalScrollView modeScroll = new HorizontalScrollView(this);
        modeScroll.setHorizontalScrollBarEnabled(false);
        LinearLayout modeRow = new LinearLayout(this);
        modeRow.setOrientation(LinearLayout.HORIZONTAL);

        List<String> labels = new ArrayList<String>();
        List<Integer> apis = new ArrayList<Integer>();
        if (isSlotInstalled(pol, 33)) {
            labels.add(recApi == 33 ? "Android 13 (推荐)" : "Android 13");
            apis.add(33);
        }
        labels.add(recApi == 28 ? "Android 9 (轻量 · 推荐)" : "Android 9 (轻量)");
        apis.add(28);

        for (int i = 0; i < labels.size(); i++) {
            final int targetApi = apis.get(i);
            boolean selected = (effGlobal == targetApi);
            TextView chip = ManagerTheme.label(this, (selected ? "● " : "") + labels.get(i), 12.5f,
                    selected ? ManagerTheme.ON_PRIMARY : ManagerTheme.PRIMARY, true);
            chip.setBackground(ManagerTheme.stateBg(this,
                    selected ? ManagerTheme.PRIMARY : ManagerTheme.SECONDARY_CONTAINER,
                    selected ? ManagerTheme.PRIMARY_PRESSED : ManagerTheme.SECONDARY_PRESSED, 14, 0, 0));
            chip.setPadding(dp(12), dp(7), dp(12), dp(7));
            LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            if (i > 0) clp.leftMargin = dp(8);
            chip.setOnClickListener(new View.OnClickListener() {
                @Override public void onClick(View v) {
                    if (effGlobal != targetApi) {
                        applyGlobalApiPolicy("manual", targetApi);
                    }
                }
            });
            modeRow.addView(chip, clp);
        }
        modeScroll.addView(modeRow);
        card.addView(modeScroll);

        // Installed slots control list
        JSONArray slots = pol != null ? pol.optJSONArray("slots") : null;
        if (slots != null && slots.length() > 0) {
            View div = ManagerTheme.hairline(this, ManagerTheme.SURFACE_LOW);
            LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
            dlp.topMargin = dp(12);
            dlp.bottomMargin = dp(6);
            card.addView(div, dlp);

            for (int i = 0; i < slots.length(); i++) {
                final JSONObject s = slots.optJSONObject(i);
                if (s == null) continue;
                final String slotId = s.optString("slot_id", "api28");
                final int sApi = s.optInt("api", 28);
                final boolean eligible = s.optBoolean("kernel_eligible", false);
                final boolean installed = s.optBoolean("installed", false);
                final boolean running = s.optBoolean("running", false);
                final boolean isSelected = (sApi == effGlobal);
                final String storageTier = s.optString("storage_tier", "");
                final String slotVer = s.optString("version", "");

                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setPadding(0, dp(7), 0, dp(7));

                LinearLayout infoCol = new LinearLayout(this);
                infoCol.setOrientation(LinearLayout.VERTICAL);
                String slotTitle = sApi == 33 ? "Android 13 · 原生容器 (API 33)"
                        : "Android 9 · 轻量内置引擎 (API 28)";
                infoCol.addView(ManagerTheme.label(this, slotTitle, 13.5f, ManagerTheme.ON_SURFACE, true));
                String detailLine;
                String tierBadge = "home".equals(storageTier) ? " · /home 分区"
                        : ("opt".equals(storageTier) ? " · /opt 分区" : "");
                String verBadge = (sApi == 33 && !slotVer.isEmpty()) ? (" (" + slotVer + ")") : "";
                if (!eligible) detailLine = "不可用: " + s.optString("block_reason", "内核不满足条件");
                else if (!installed) detailLine = "尚未安装 · 可通过上方 GitHub 在线一键安装至 /home";
                else if (sApi == 28) detailLine = isSelected
                        ? "当前启用 · 按需启动且后台零常驻"
                        : "未启用 · 切换至此引擎将自动停止高版本容器";
                else detailLine = (isSelected
                        ? (running ? "当前启用 · 容器运行中，支持实时 5:8 封面"
                                   : "当前启用 · 点击桌面应用或右侧按钮秒级唤醒")
                        : "未启用 · 切换至此引擎将自动停止其他槽位") + tierBadge + verBadge;
                infoCol.addView(ManagerTheme.label(this, detailLine, 11.5f, ManagerTheme.ON_SURFACE_VARIANT, false));
                row.addView(infoCol, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

                if (!eligible || !installed) {
                    row.addView(ManagerTheme.semanticPill(this, !eligible ? "受限" : "未安装",
                            !eligible ? CompatStatusProbe.LEVEL_ERR : CompatStatusProbe.LEVEL_WARN));
                } else if (!isSelected) {
                    TextView swChip = ManagerTheme.label(this, "切换启用", 12f, ManagerTheme.PRIMARY, true);
                    swChip.setBackground(ManagerTheme.stateBg(this, ManagerTheme.SECONDARY_CONTAINER, ManagerTheme.SECONDARY_PRESSED, 12, 0, 0));
                    swChip.setPadding(dp(11), dp(6), dp(11), dp(6));
                    swChip.setOnClickListener(new View.OnClickListener() {
                        @Override public void onClick(View v) { applyGlobalApiPolicy("manual", sApi); }
                    });
                    row.addView(swChip);
                } else if (sApi != 28) {
                    if (running) {
                        TextView stopChip = ManagerTheme.label(this, "停止", 12f, ManagerTheme.ERR_FG, true);
                        stopChip.setBackground(ManagerTheme.stateBg(this, ManagerTheme.ERR_BG, ManagerTheme.PRESS_LIGHT, 12, 0, 0));
                        stopChip.setPadding(dp(11), dp(6), dp(11), dp(6));
                        stopChip.setOnClickListener(new View.OnClickListener() {
                            @Override public void onClick(View v) { controlSlotAsync(slotId, "stop"); }
                        });
                        row.addView(stopChip);
                    } else {
                        TextView startChip = ManagerTheme.label(this, "启动", 12f, ManagerTheme.PRIMARY, true);
                        startChip.setBackground(ManagerTheme.stateBg(this, ManagerTheme.SECONDARY_CONTAINER, ManagerTheme.SECONDARY_PRESSED, 12, 0, 0));
                        startChip.setPadding(dp(11), dp(6), dp(11), dp(6));
                        startChip.setOnClickListener(new View.OnClickListener() {
                            @Override public void onClick(View v) { controlSlotAsync(slotId, "start"); }
                        });
                        row.addView(startChip);
                    }
                } else {
                    row.addView(ManagerTheme.semanticPill(this, "已启用", CompatStatusProbe.LEVEL_OK));
                }
                card.addView(row);
            }
        }
        ManagerTheme.addSpaced(this, body, card, 12);
    }

    private void renderBootPrewarmAndFusionCard(LinearLayout body, final CompatStatusProbe.Report report) {
        final String slotId = (report != null && report.containerPrimary) ? report.activeSlotId : "api33";
        final boolean bootAuto = report == null || report.bootAutostart;
        final boolean running = report != null && report.containerRunning;
        final String preState = report != null ? report.prewarmState : "scheduled";
        JSONObject fus = report != null ? report.containerFusion : null;
        final boolean clipSync = fus == null || fus.optBoolean("clipboard_sync_enabled", true);
        final boolean webSfos = fus != null && fus.optBoolean("open_web_in_sfos_browser", false);

        LinearLayout card = ManagerTheme.card(this);
        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        head.addView(ManagerTheme.label(this, "开机常驻与系统深度融合", 16f, ManagerTheme.ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        String pillTxt;
        int pillLvl = CompatStatusProbe.LEVEL_OK;
        if ("standby_frozen".equals(preState)) {
            pillTxt = "常驻待命 · 0% CPU";
        } else if ("prewarming".equals(preState)) {
            pillTxt = "后台预热中";
        } else if (running) {
            pillTxt = "已热启动";
        } else if (bootAuto) {
            pillTxt = "开机自启已开";
        } else {
            pillTxt = "按需冷启动";
            pillLvl = CompatStatusProbe.LEVEL_WARN;
        }
        head.addView(ManagerTheme.semanticPill(this, pillTxt, pillLvl));
        card.addView(head);

        // Row 1: Boot-Time Resident Pre-Warm
        LinearLayout r1 = new LinearLayout(this);
        r1.setOrientation(LinearLayout.HORIZONTAL);
        r1.setGravity(Gravity.CENTER_VERTICAL);
        r1.setPadding(0, dp(10), 0, dp(6));
        LinearLayout c1 = new LinearLayout(this);
        c1.setOrientation(LinearLayout.VERTICAL);
        c1.addView(ManagerTheme.label(this, "开机自动常驻预热", 14f, ManagerTheme.ON_SURFACE, true));
        c1.addView(ManagerTheme.label(this,
                "进入 Sailfish 桌面后静默初始化容器并自动切入 0% CPU 深度冻结，首次打开应用仅需 ~1 秒",
                11.5f, ManagerTheme.ON_SURFACE_VARIANT, false));
        r1.addView(c1, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        Switch swBoot = new Switch(this);
        swBoot.setChecked(bootAuto);
        swBoot.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
            @Override
            public void onCheckedChanged(CompoundButton buttonView, boolean isChecked) {
                applyBootAutostartPolicy(slotId, isChecked, isChecked && !running);
            }
        });
        r1.addView(swBoot);
        card.addView(r1);

        if (!running) {
            Button prewarmBtn = ManagerTheme.tonalButton(this, "立即后台预热并进入 0% CPU 待命",
                    new View.OnClickListener() {
                        @Override public void onClick(View v) { prewarmSlotNow(slotId); }
                    });
            LinearLayout.LayoutParams plp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            plp.topMargin = dp(4);
            plp.bottomMargin = dp(4);
            card.addView(prewarmBtn, plp);
        }

        View div1 = ManagerTheme.hairline(this, ManagerTheme.SURFACE_LOW);
        LinearLayout.LayoutParams d1lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
        d1lp.topMargin = dp(6);
        d1lp.bottomMargin = dp(6);
        card.addView(div1, d1lp);

        // Row 2: Bidirectional Wayland <-> Android Clipboard Sync
        LinearLayout r2 = new LinearLayout(this);
        r2.setOrientation(LinearLayout.HORIZONTAL);
        r2.setGravity(Gravity.CENTER_VERTICAL);
        r2.setPadding(0, dp(4), 0, dp(4));
        LinearLayout c2 = new LinearLayout(this);
        c2.setOrientation(LinearLayout.VERTICAL);
        c2.addView(ManagerTheme.label(this, "SFOS 双向剪贴板同步", 14f, ManagerTheme.ON_SURFACE, true));
        c2.addView(ManagerTheme.label(this, "Sailfish 原生应用与 Android 容器间实时共享复制文本",
                11.5f, ManagerTheme.ON_SURFACE_VARIANT, false));
        r2.addView(c2, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        Switch swClip = new Switch(this);
        swClip.setChecked(clipSync);
        swClip.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
            @Override
            public void onCheckedChanged(CompoundButton buttonView, boolean isChecked) {
                applyFusionPolicy(slotId, Boolean.valueOf(isChecked), null);
            }
        });
        r2.addView(swClip);
        card.addView(r2);

        View div2 = ManagerTheme.hairline(this, ManagerTheme.SURFACE_LOW);
        LinearLayout.LayoutParams d2lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
        d2lp.topMargin = dp(6);
        d2lp.bottomMargin = dp(6);
        card.addView(div2, d2lp);

        // Row 3: External Web Links -> Sailfish OS Browser Handoff
        LinearLayout r3 = new LinearLayout(this);
        r3.setOrientation(LinearLayout.HORIZONTAL);
        r3.setGravity(Gravity.CENTER_VERTICAL);
        r3.setPadding(0, dp(4), 0, dp(4));
        LinearLayout c3 = new LinearLayout(this);
        c3.setOrientation(LinearLayout.VERTICAL);
        c3.addView(ManagerTheme.label(this, "外部网页调用 Sailfish 原生浏览器", 14f, ManagerTheme.ON_SURFACE, true));
        c3.addView(ManagerTheme.label(this, "开启后 Android 应用点击外部 http/https 链接将移交原生浏览器打开",
                11.5f, ManagerTheme.ON_SURFACE_VARIANT, false));
        r3.addView(c3, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        Switch swWeb = new Switch(this);
        swWeb.setChecked(webSfos);
        swWeb.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
            @Override
            public void onCheckedChanged(CompoundButton buttonView, boolean isChecked) {
                applyFusionPolicy(slotId, null, Boolean.valueOf(isChecked));
            }
        });
        r3.addView(swWeb);
        card.addView(r3);

        TextView foot = ManagerTheme.label(this,
                "共享存储: ~/android_storage (双向直通) · 氛围明暗色、音量、MPRIS2、指纹与电话/短信链接已实时融合",
                11f, ManagerTheme.ON_SURFACE_VARIANT, false);
        foot.setPadding(0, dp(8), 0, 0);
        card.addView(foot);

        ManagerTheme.addSpaced(this, body, card, 12);
    }

    private void applyBootAutostartPolicy(final String slotId, final boolean enabled, final boolean prewarmNow) {
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final JSONObject res = ContainerBridge.setBootAutostart(slotId, enabled, prewarmNow);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        boolean ok = res != null && res.optBoolean("ok", false);
                        Toast.makeText(InstallerActivity.this,
                                ok ? (enabled
                                        ? (prewarmNow ? "已开启开机常驻，正在后台静默预热…" : "已开启开机自动常驻预热")
                                        : "已关闭开机自动常驻预热")
                                   : "更新开机常驻设置失败",
                                Toast.LENGTH_SHORT).show();
                        if (ok) requestDashboardRefresh(false);
                    }
                });
            }
        });
    }

    private void prewarmSlotNow(final String slotId) {
        if (busy) return;
        setBusy(true, "正在后台预热 Android 容器并准备深度待命…");
        taskExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final JSONObject res = ContainerBridge.prewarmSlot(slotId);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        setBusy(false, "");
                        boolean ok = res != null && res.optBoolean("ok", false);
                        Toast.makeText(InstallerActivity.this,
                                ok ? "容器已启动后台预热，初始化完成后自动进入 0% CPU 待命"
                                   : ("预热失败: " + (res != null ? res.optString("detail", "") : "")),
                                Toast.LENGTH_LONG).show();
                        requestDashboardRefresh(false);
                    }
                });
            }
        });
    }

    private void applyFusionPolicy(final String slotId, final Boolean clipSync, final Boolean webBrowser) {
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final JSONObject res = ContainerBridge.setFusionPolicy(slotId, clipSync, webBrowser);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        boolean ok = res != null && res.optBoolean("ok", false);
                        String msg = "融合设置更新失败";
                        if (ok) {
                            if (clipSync != null) {
                                msg = clipSync.booleanValue() ? "已开启双向剪贴板同步" : "已关闭双向剪贴板同步";
                            } else if (webBrowser != null) {
                                msg = webBrowser.booleanValue() ? "外部网页将由 Sailfish 原生浏览器打开"
                                        : "外部网页将由容器内浏览器处理";
                            }
                        }
                        Toast.makeText(InstallerActivity.this, msg, Toast.LENGTH_SHORT).show();
                        if (ok) requestDashboardRefresh(false);
                    }
                });
            }
        });
    }

    private void renderContainerMemoryCard(LinearLayout body, final CompatStatusProbe.Report report) {
        final String slotId = (report != null && report.containerPrimary) ? report.activeSlotId : "api33";
        JSONObject cmem = report != null ? report.containerMemory : null;
        boolean cgActive = cmem != null && cmem.optBoolean("cgroup_active", false);
        String memMode = cmem != null ? cmem.optString("mode", "auto") : "auto";
        long limMb = cmem != null ? cmem.optLong("limit_mb", 0L) : 0L;
        long curMb = cmem != null ? cmem.optLong("current_mb", 0L) : 0L;
        long highMb = cmem != null ? cmem.optLong("high_mb", 0L) : 0L;
        long maxMb = cmem != null ? cmem.optLong("max_mb", 0L) : 0L;
        long swapMb = cmem != null ? cmem.optLong("swap_mb", 0L) : 0L;
        String factor = cmem != null ? cmem.optString("memory_factor", "NORMAL") : "NORMAL";
        boolean idleMode = cmem != null && cmem.optBoolean("idle_mode", false);

        LinearLayout card = ManagerTheme.card(this);
        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        head.addView(ManagerTheme.label(this, "动态容器内存管理", 16f, ManagerTheme.ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        if (cgActive) {
            int lvl = "CRITICAL".equalsIgnoreCase(factor) ? CompatStatusProbe.LEVEL_ERR
                    : ("LOW".equalsIgnoreCase(factor) ? CompatStatusProbe.LEVEL_WARN : CompatStatusProbe.LEVEL_OK);
            String pillTxt = idleMode ? "空闲省电"
                    : ("CRITICAL".equalsIgnoreCase(factor) ? "高压回收"
                    : ("LOW".equalsIgnoreCase(factor) ? "水位偏紧" : "内存充裕"));
            head.addView(ManagerTheme.semanticPill(this, pillTxt, lvl));
        } else if (report != null) {
            head.addView(ManagerTheme.semanticPill(this,
                    "宿主可用 " + ManagerTheme.formatMb(report.memAvailableMb),
                    report.memAvailableMb >= 400 ? CompatStatusProbe.LEVEL_OK : CompatStatusProbe.LEVEL_WARN));
        }
        card.addView(head);

        if (cgActive && maxMb > 0) {
            long wsMb = cmem.optLong("working_set_mb", 0L);
            long fileMb = cmem.optLong("file_mb", 0L);
            long effCurMb = wsMb > 0 ? wsMb : curMb;
            long hostAvail = cmem.optLong("host_avail_mb", 0L);
            if (hostAvail <= 0 && report != null) hostAvail = report.memAvailableMb;
            float ratio = Math.min(1f, Math.max(0.03f, (float) effCurMb / (float) maxMb));
            int barColor = "CRITICAL".equalsIgnoreCase(factor) ? ManagerTheme.ERR_FG
                    : ("LOW".equalsIgnoreCase(factor) ? ManagerTheme.WARN_FG : ManagerTheme.PRIMARY);
            TextView meta = ManagerTheme.label(this,
                    "实际独占 " + ManagerTheme.formatMb(effCurMb)
                            + " · 可回收缓存 " + ManagerTheme.formatMb(fileMb)
                            + " · 上限 " + ManagerTheme.formatMb(maxMb),
                    12.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            meta.setPadding(0, dp(8), 0, dp(6));
            card.addView(meta);
            card.addView(ManagerTheme.progressBar(this, ratio, barColor));

            LinearLayout statsRow = new LinearLayout(this);
            statsRow.setOrientation(LinearLayout.HORIZONTAL);
            statsRow.setPadding(0, dp(12), 0, dp(10));
            ManagerTheme.addSubStatBox(this, statsRow, ManagerTheme.formatMb(effCurMb), "实际独占", ManagerTheme.PRIMARY, true);
            ManagerTheme.addSubStatBox(this, statsRow, ManagerTheme.formatMb(fileMb), "文件缓存", ManagerTheme.ON_SURFACE, true);
            ManagerTheme.addSubStatBox(this, statsRow, ManagerTheme.formatMb(hostAvail), "宿主可用", ManagerTheme.OK_FG, false);
            card.addView(statsRow);
            if (swapMb > 0) {
                TextView swNote = ManagerTheme.label(this,
                        "容器 Swap 已用 " + swapMb + " MB · 软阈值 " + ManagerTheme.formatMb(highMb),
                        11.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
                swNote.setPadding(0, 0, 0, dp(4));
                card.addView(swNote);
            }
        } else if (report != null) {
            long total = Math.max(1L, report.memTotalMb);
            long used = Math.max(0L, total - report.memAvailableMb);
            float ratio = Math.min(1f, Math.max(0.03f, (float) used / (float) total));
            TextView meta = ManagerTheme.label(this,
                    "容器待命中（0 MB 占用）· 宿主已用 " + ManagerTheme.formatMb(used)
                            + " / 共 " + ManagerTheme.formatMb(report.memTotalMb),
                    12.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            meta.setPadding(0, dp(8), 0, dp(6));
            card.addView(meta);
            card.addView(ManagerTheme.progressBar(this, ratio, ManagerTheme.PRIMARY));
        }

        // Dynamic Memory Limit Presets (Live update without restarting container!)
        TextView polLbl = ManagerTheme.label(this, "内存上限策略（实时热生效，无需重启容器）", 12f, ManagerTheme.ON_SURFACE_VARIANT, true);
        polLbl.setPadding(0, dp(10), 0, dp(8));
        card.addView(polLbl);

        HorizontalScrollView presetScroll = new HorizontalScrollView(this);
        presetScroll.setHorizontalScrollBarEnabled(false);
        LinearLayout presetRow = new LinearLayout(this);
        presetRow.setOrientation(LinearLayout.HORIZONTAL);

        final String[] pLabels = new String[]{"自动动态", "2 GB", "3 GB", "4 GB", "6 GB"};
        final String[] pModes = new String[]{"auto", "manual", "manual", "manual", "manual"};
        final long[] pLimits = new long[]{0L, 2048L, 3072L, 4096L, 6144L};
        long hostTotal = report != null ? report.memTotalMb : 8192L;

        for (int i = 0; i < pLabels.length; i++) {
            if (pLimits[i] > 0 && hostTotal > 0 && pLimits[i] > hostTotal - 1024L) continue;
            final String tm = pModes[i];
            final long tl = pLimits[i];
            boolean sel = ("auto".equals(tm) && "auto".equals(memMode))
                    || ("manual".equals(tm) && "manual".equals(memMode) && Math.abs(limMb - tl) < 128L);
            TextView chip = ManagerTheme.label(this, pLabels[i], 12f,
                    sel ? ManagerTheme.ON_PRIMARY : ManagerTheme.PRIMARY, true);
            chip.setBackground(ManagerTheme.stateBg(this,
                    sel ? ManagerTheme.PRIMARY : ManagerTheme.SECONDARY_CONTAINER,
                    sel ? ManagerTheme.PRIMARY_PRESSED : ManagerTheme.SECONDARY_PRESSED, 12, 0, 0));
            chip.setPadding(dp(11), dp(6), dp(11), dp(6));
            LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            if (presetRow.getChildCount() > 0) clp.leftMargin = dp(8);
            chip.setOnClickListener(new View.OnClickListener() {
                @Override public void onClick(View v) { applyContainerMemoryPolicy(slotId, tm, tl); }
            });
            presetRow.addView(chip, clp);
        }
        presetScroll.addView(presetRow);
        card.addView(presetScroll);

        Button reclaimBtn = ManagerTheme.tonalButton(this, "立即回收容器与后台内存", new View.OnClickListener() {
            @Override public void onClick(View v) { reclaimAllMemoryNow(slotId); }
        });
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rlp.topMargin = dp(12);
        card.addView(reclaimBtn, rlp);
        ManagerTheme.addSpaced(this, body, card, 12);
    }

    private void renderContainerPowerCard(LinearLayout body, final CompatStatusProbe.Report report) {
        final String slotId = (report != null && report.containerPrimary) ? report.activeSlotId : "api33";
        JSONObject pwr = report != null ? report.containerPower : null;
        JSONObject pol = pwr != null ? pwr.optJSONObject("policy") : null;
        boolean running = report != null && report.containerRunning;
        String state = pwr != null ? pwr.optString("power_state", running ? "awake" : "stopped") : "stopped";
        final boolean autoFreeze = pol == null || pol.optBoolean("auto_freeze_enabled", true);
        final int delaySec = pol != null ? pol.optInt("freeze_delay_sec", 15) : 15;
        long freezeCount = pwr != null ? pwr.optLong("freeze_count", 0L) : 0L;
        long frozenSec = pwr != null ? pwr.optLong("frozen_total_sec", 0L) : 0L;
        double socTemp = pwr != null ? pwr.optDouble("soc_temp_c", 0.0) : 0.0;
        double batTemp = pwr != null ? pwr.optDouble("battery_temp_c", 0.0) : 0.0;
        String exempt = pwr != null ? pwr.optString("exemption_reason", "") : "";
        JSONObject cmem = report != null ? report.containerMemory : null;
        String qosTier = cmem != null ? cmem.optString("cpu_qos_tier", "") : "";
        String cpusetEff = cmem != null ? cmem.optString("cpuset_effective", "") : "";
        JSONArray wl = pol != null ? pol.optJSONArray("keepalive_whitelist") : null;
        int wlCount = wl != null ? wl.length() : 0;

        LinearLayout card = ManagerTheme.card(this);
        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        head.addView(ManagerTheme.label(this, "SFOS 息屏省电与深度冻结", 16f, ManagerTheme.ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        String badge = !running ? "待命 0 功耗"
                : ("frozen".equals(state) ? "已深度冻结"
                : ("doze_exempt".equals(state) ? "智能豁免"
                : ("doze".equals(state) ? "Doze 休眠" : "前台活跃")));
        int lvl = "frozen".equals(state) ? CompatStatusProbe.LEVEL_OK
                : ("doze_exempt".equals(state) ? CompatStatusProbe.LEVEL_WARN : CompatStatusProbe.LEVEL_OK);
        head.addView(ManagerTheme.semanticPill(this, badge, lvl));
        card.addView(head);

        String subTxt = "MCE 息屏自动触发 Doze + Cgroup v2 冻结（0% CPU 唤醒），智能豁免后台音乐、导航与白名单应用（已保活 "
                + wlCount + " 个）" + (!exempt.isEmpty() ? (" · 当前豁免: " + exempt) : "");
        TextView sub = ManagerTheme.label(this, subTxt, 12f, ManagerTheme.ON_SURFACE_VARIANT, false);
        sub.setPadding(0, dp(6), 0, dp(10));
        card.addView(sub);

        LinearLayout statsRow = new LinearLayout(this);
        statsRow.setOrientation(LinearLayout.HORIZONTAL);
        statsRow.setPadding(0, 0, 0, dp(10));
        ManagerTheme.addSubStatBox(this, statsRow, freezeCount + " 次", "累计冻结", ManagerTheme.PRIMARY, true);
        ManagerTheme.addSubStatBox(this, statsRow, frozenSec + " 秒", "累计深休眠", ManagerTheme.OK_FG, true);
        String thermStr = batTemp > 1.0
                ? String.format(Locale.US, "%.1f°C", batTemp)
                : (socTemp > 1.0 ? String.format(Locale.US, "%.1f°C", socTemp) : "--");
        String thermLbl = batTemp > 1.0 ? "电池温度" : "SoC 温度";
        ManagerTheme.addSubStatBox(this, statsRow, thermStr, thermLbl, ManagerTheme.ON_SURFACE, false);
        card.addView(statsRow);

        if (running && (!qosTier.isEmpty() || socTemp > 1.0)) {
            String qosLine = "CPU 调度: " + (qosTier.isEmpty() ? "auto" : qosTier)
                    + (!cpusetEff.isEmpty() ? (" (核心 " + cpusetEff + ")") : "")
                    + (socTemp > 1.0 ? String.format(Locale.US, " · SoC %.1f°C", socTemp) : "");
            TextView qosTv = ManagerTheme.label(this, qosLine, 11.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            qosTv.setPadding(0, 0, 0, dp(8));
            card.addView(qosTv);
        }

        TextView polLbl = ManagerTheme.label(this, "息屏深度冻结策略", 12f, ManagerTheme.ON_SURFACE_VARIANT, true);
        polLbl.setPadding(0, dp(2), 0, dp(8));
        card.addView(polLbl);

        HorizontalScrollView scroll = new HorizontalScrollView(this);
        scroll.setHorizontalScrollBarEnabled(false);
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);

        final String[] labels = new String[]{"关闭冻结", "5 秒极速", "15 秒推荐", "30 秒平衡", "60 秒宽松"};
        final boolean[] enFlags = new boolean[]{false, true, true, true, true};
        final int[] delays = new int[]{15, 5, 15, 30, 60};
        for (int i = 0; i < labels.length; i++) {
            final boolean en = enFlags[i];
            final int dl = delays[i];
            boolean sel = (!en && !autoFreeze) || (en && autoFreeze && delaySec == dl);
            TextView chip = ManagerTheme.label(this, labels[i], 12f,
                    sel ? ManagerTheme.ON_PRIMARY : ManagerTheme.PRIMARY, true);
            chip.setBackground(ManagerTheme.stateBg(this,
                    sel ? ManagerTheme.PRIMARY : ManagerTheme.SECONDARY_CONTAINER,
                    sel ? ManagerTheme.PRIMARY_PRESSED : ManagerTheme.SECONDARY_PRESSED, 12, 0, 0));
            chip.setPadding(dp(11), dp(6), dp(11), dp(6));
            LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            if (row.getChildCount() > 0) clp.leftMargin = dp(8);
            chip.setOnClickListener(new View.OnClickListener() {
                @Override public void onClick(View v) { applyContainerPowerPolicy(slotId, en, dl); }
            });
            row.addView(chip, clp);
        }
        scroll.addView(row);
        card.addView(scroll);

        ManagerTheme.addSpaced(this, body, card, 12);
    }

    private void applyContainerPowerPolicy(final String slotId, final boolean autoFreeze, final int delaySec) {
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final JSONObject res = ContainerBridge.setPowerAutoFreeze(slotId, autoFreeze, delaySec);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        boolean ok = res != null && res.optBoolean("ok", false);
                        Toast.makeText(InstallerActivity.this,
                                ok ? (autoFreeze ? ("已开启息屏 " + delaySec + " 秒深度冻结") : "已关闭息屏自动深度冻结")
                                   : "电源策略更新失败",
                                Toast.LENGTH_SHORT).show();
                        if (ok) requestDashboardRefresh(false);
                    }
                });
            }
        });
    }

    private void toggleAppKeepAlive(final String pkg, final String label, final int effApi, final boolean keepAlive) {
        final String slotId = ContainerBridge.slotIdForApi(effApi);
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final JSONObject res = ContainerBridge.setPackageKeepAlive(slotId, pkg, keepAlive);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        boolean ok = res != null && res.optBoolean("ok", false);
                        Toast.makeText(InstallerActivity.this,
                                ok ? (label + (keepAlive ? " 已加入息屏保活白名单" : " 已移出息屏保活白名单"))
                                   : "更新保活白名单失败",
                                Toast.LENGTH_SHORT).show();
                        if (ok) requestDashboardRefresh(false);
                    }
                });
            }
        });
    }

    private void renderActiveContainerTasksCard(LinearLayout body, List<JSONObject> apps,
                                                final ContainerBridge.ContainerAppsSnapshot cApps) {
        Map<String, String> labelMap = new HashMap<String, String>();
        for (JSONObject app : apps) {
            labelMap.put(app.optString("package", ""), app.optString("label", app.optString("package", "")));
        }
        List<String> ordered = new ArrayList<String>();
        if (!cApps.foregroundPkg.isEmpty()) ordered.add(cApps.foregroundPkg);
        for (String p : cApps.parkedPkgs) {
            if (!ordered.contains(p)) ordered.add(p);
        }
        if (ordered.isEmpty()) return;

        LinearLayout card = ManagerTheme.card(this);
        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        head.addView(ManagerTheme.label(this, "当前容器活跃任务", 15.5f, ManagerTheme.ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        head.addView(ManagerTheme.semanticPill(this, ordered.size() + " 个", -2));
        card.addView(head);

        for (int i = 0; i < ordered.size(); i++) {
            final String pkg = ordered.get(i);
            final String lbl = labelMap.containsKey(pkg) ? labelMap.get(pkg) : pkg;
            boolean isFg = pkg.equals(cApps.foregroundPkg);
            if (i > 0) card.addView(ManagerTheme.hairline(this, ManagerTheme.SURFACE_LOW));

            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(0, dp(9), 0, dp(9));

            LinearLayout col = new LinearLayout(this);
            col.setOrientation(LinearLayout.VERTICAL);
            col.addView(ManagerTheme.label(this, lbl, 14f, ManagerTheme.ON_SURFACE, true));
            col.addView(ManagerTheme.label(this, isFg ? "实时前台 / 5:8 活跃封面" : "已停靠 Switcher 后台卡片",
                    11.5f, isFg ? ManagerTheme.INFO_FG : ManagerTheme.TEAL_FG, false));
            row.addView(col, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

            TextView swBtn = ManagerTheme.label(this, "切换", 12f, ManagerTheme.PRIMARY, true);
            swBtn.setBackground(ManagerTheme.stateBg(this, ManagerTheme.SECONDARY_CONTAINER, ManagerTheme.SECONDARY_PRESSED, 12, 0, 0));
            swBtn.setPadding(dp(10), dp(5), dp(10), dp(5));
            swBtn.setOnClickListener(new View.OnClickListener() {
                @Override public void onClick(View v) { launchAppSafe(pkg, lbl); }
            });
            LinearLayout.LayoutParams swLp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            swLp.rightMargin = dp(8);
            row.addView(swBtn, swLp);

            TextView stBtn = ManagerTheme.label(this, "停止", 12f, ManagerTheme.ERR_FG, true);
            stBtn.setBackground(ManagerTheme.stateBg(this, ManagerTheme.ERR_BG, ManagerTheme.PRESS_LIGHT, 12, 0, 0));
            stBtn.setPadding(dp(10), dp(5), dp(10), dp(5));
            stBtn.setOnClickListener(new View.OnClickListener() {
                @Override public void onClick(View v) {
                    forceStopApp(pkg, lbl, 33);
                }
            });
            row.addView(stBtn);
            card.addView(row);
        }
        ManagerTheme.addSpaced(this, body, card, 12);
    }

    private void renderApi28MaintenanceCard(LinearLayout body, List<JSONObject> apps,
                                            CompatStatusProbe.Report report) {
        LinearLayout card = ManagerTheme.card(this);
        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        head.addView(ManagerTheme.label(this, "API 28 轻量引擎维护 (AOT)", 15f, ManagerTheme.ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        if (report != null) {
            String badge = report.containerPrimary
                    ? "备用引擎"
                    : ("就绪 " + report.aotReadyApps + "/" + report.totalInstalledApps);
            head.addView(ManagerTheme.semanticPill(this, badge,
                    report.containerPrimary ? -1
                            : (report.aotReadyApps == report.totalInstalledApps
                                ? CompatStatusProbe.LEVEL_OK : CompatStatusProbe.LEVEL_WARN)));
        }
        card.addView(head);

        String desc = (report != null && report.containerPrimary)
                ? "当前主引擎为 Android 13 原生容器，一般无需操作此项；仅当为特定应用指定 API 28 轻量引擎时，可按需预编 AOT 缓存。"
                : "使用本机 arm64 dex2oat 预编译 API 28 应用字节码，可显著加速冷启动并减少运行时内存占用。";
        TextView descTv = ManagerTheme.label(this, desc, 12f, ManagerTheme.ON_SURFACE_VARIANT, false);
        descTv.setLineSpacing(dp(2), 1.0f);
        descTv.setPadding(0, dp(6), 0, dp(10));
        card.addView(descTv);

        LinearLayout btns = new LinearLayout(this);
        btns.setOrientation(LinearLayout.HORIZONTAL);
        Button missBtn = ManagerTheme.outlinedButton(this, "仅编缺失项", new View.OnClickListener() {
            @Override public void onClick(View v) { compileAllAot(true); }
        });
        Button toggleBtn = ManagerTheme.tonalButton(this,
                expandApi28AotList ? "收起单应用列表" : "单应用 AOT 管理",
                new View.OnClickListener() {
                    @Override public void onClick(View v) {
                        expandApi28AotList = !expandApi28AotList;
                        tabDirty[TAB_ENGINE] = true;
                        showActiveSurface(false);
                    }
                });
        LinearLayout.LayoutParams b1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        b1.rightMargin = dp(8);
        btns.addView(missBtn, b1);
        btns.addView(toggleBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.15f));
        card.addView(btns);

        if (expandApi28AotList && !apps.isEmpty()) {
            View div = ManagerTheme.hairline(this, ManagerTheme.SURFACE_LOW);
            LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
            dlp.topMargin = dp(12);
            dlp.bottomMargin = dp(6);
            card.addView(div, dlp);

            for (int i = 0; i < apps.size(); i++) {
                final JSONObject app = apps.get(i);
                final String pkg = app.optString("package");
                final String lbl = app.optString("label", pkg);
                boolean ready = CompatStatusProbe.isAppAotReady(app);
                String badge = CompatStatusProbe.appAotBadge(app);
                if (i > 0) card.addView(ManagerTheme.hairline(this, ManagerTheme.SURFACE_LOW));

                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setPadding(0, dp(8), 0, dp(8));

                LinearLayout info = new LinearLayout(this);
                info.setOrientation(LinearLayout.VERTICAL);
                info.addView(ManagerTheme.label(this, lbl, 13.5f, ManagerTheme.ON_SURFACE, true));
                info.addView(ManagerTheme.label(this, badge, 11.5f,
                        ready ? ManagerTheme.OK_FG : ManagerTheme.ON_SURFACE_VARIANT, false));
                row.addView(info, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

                TextView cChip = ManagerTheme.label(this, ready ? "重编" : "编译", 12f, ManagerTheme.PRIMARY, true);
                cChip.setBackground(ManagerTheme.stateBg(this, ManagerTheme.SECONDARY_CONTAINER, ManagerTheme.SECONDARY_PRESSED, 12, 0, 0));
                cChip.setPadding(dp(11), dp(5), dp(11), dp(5));
                cChip.setOnClickListener(new View.OnClickListener() {
                    @Override public void onClick(View v) { compileSingleAppAot(pkg, lbl); }
                });
                row.addView(cChip);
                card.addView(row);
            }
        }
        ManagerTheme.addSpaced(this, body, card, 12);
    }

    private boolean isSlotKernelEligible(JSONObject apiPolicy, int api) {
        if (apiPolicy == null) return false;
        JSONArray slots = apiPolicy.optJSONArray("slots");
        if (slots == null) return false;
        for (int i = 0; i < slots.length(); i++) {
            JSONObject s = slots.optJSONObject(i);
            if (s != null && s.optInt("api", 0) == api) {
                return s.optBoolean("kernel_eligible", false);
            }
        }
        return false;
    }

    private void scheduleSlotInstallPollIfNeeded(boolean active, String state) {
        if ("completed".equals(state) && !"completed".equals(lastObservedInstallState)
                && ("downloading".equals(lastObservedInstallState)
                    || "verifying".equals(lastObservedInstallState)
                    || "activating".equals(lastObservedInstallState)
                    || "checking".equals(lastObservedInstallState))) {
            Toast.makeText(this, "Android 13 (API 33) 容器已安装至 /home 并激活！", Toast.LENGTH_LONG).show();
        }
        lastObservedInstallState = state == null ? "idle" : state;
        if (active) {
            if (!slotInstallPolling) {
                slotInstallPolling = true;
                main.removeCallbacks(slotInstallPollRunnable);
                main.postDelayed(slotInstallPollRunnable, 950L);
            }
        } else if (slotInstallPolling) {
            slotInstallPolling = false;
            main.removeCallbacks(slotInstallPollRunnable);
        }
    }

    private void renderGithubSlotInstallCardIfRelevant(LinearLayout body,
                                                       CompatStatusProbe.Report report,
                                                       boolean onEngineTab) {
        JSONObject pol = report != null ? report.apiPolicy : null;
        JSONObject inst = report != null ? report.slotInstaller : null;
        boolean api33Installed = isSlotInstalled(pol, 33);
        boolean api33Eligible = isSlotKernelEligible(pol, 33);
        boolean active = inst != null && inst.optBoolean("active", false);
        String state = inst != null ? inst.optString("state", "idle") : "idle";
        scheduleSlotInstallPollIfNeeded(active, state);

        if (!active && !api33Eligible) return;
        if (!active && api33Installed && !onEngineTab) return;

        LinearLayout card = ManagerTheme.card(this);
        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);

        if (active) {
            int pct = inst.optInt("percent", 0);
            head.addView(ManagerTheme.label(this, "正在从 GitHub 安装 Android 13 容器",
                    15.5f, ManagerTheme.ON_SURFACE, true),
                    new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            head.addView(ManagerTheme.semanticPill(this, pct + "%", CompatStatusProbe.LEVEL_OK));
            card.addView(head);

            String phase = inst.optString("phase_label", "正在下载并流式解压…");
            TextView phaseTv = ManagerTheme.label(this, phase, 12.5f, ManagerTheme.PRIMARY, false);
            phaseTv.setPadding(0, dp(6), 0, dp(6));
            card.addView(phaseTv);

            ProgressBar pb = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
            pb.setMax(100);
            pb.setIndeterminate(pct <= 0);
            pb.setProgress(Math.max(0, Math.min(100, pct)));
            card.addView(pb, new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

            long dlBytes = inst.optLong("downloaded_bytes", 0L);
            long totBytes = inst.optLong("total_bytes", 0L);
            long spdBps = inst.optLong("speed_bps", 0L);
            String spdStr = spdBps > 0
                    ? String.format(Locale.US, " · %.1f MB/s", spdBps / (1024.0 * 1024.0))
                    : "";
            String progDetail = (totBytes > 0
                    ? (ManagerTheme.formatBytes(dlBytes) + " / " + ManagerTheme.formatBytes(totBytes) + spdStr)
                    : "正在查询 GitHub Release 清单…")
                    + " · 目标 /home/art/runtimes/api33";
            TextView sub = ManagerTheme.label(this, progDetail, 11.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            sub.setPadding(0, dp(6), 0, dp(10));
            card.addView(sub);

            Button cancelBtn = ManagerTheme.outlinedButton(this, "取消下载", new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    bgExecutor.execute(new Runnable() {
                        @Override
                        public void run() {
                            ContainerBridge.cancelGithubSlotInstall("api33");
                            postSafe(new Runnable() {
                                @Override public void run() { requestDashboardRefresh(false); }
                            });
                        }
                    });
                }
            });
            card.addView(cancelBtn);
            ManagerTheme.addSpaced(this, body, card, 12);
            return;
        }

        if (!api33Installed) {
            head.addView(ManagerTheme.label(this, "通过 GitHub 安装 Android 13 容器 (API 33)",
                    15.5f, ManagerTheme.ON_SURFACE, true),
                    new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            head.addView(ManagerTheme.semanticPill(this, "推荐", CompatStatusProbe.LEVEL_OK));
            card.addView(head);

            String desc = "从 GitHub (" + githubSlotRepo + ") 一键流式下载安装 API 33 原生容器至 /home 分区（不占用系统根分区），完成后自动激活并预热。";
            if (!githubMirrorPrefix.isEmpty()) {
                desc += "\n当前已启用加速镜像: " + githubMirrorPrefix;
            }
            TextView sub = ManagerTheme.label(this, desc, 12f, ManagerTheme.ON_SURFACE_VARIANT, false);
            sub.setLineSpacing(dp(2), 1.0f);
            sub.setPadding(0, dp(6), 0, dp(8));
            card.addView(sub);

            String lastErr = inst != null ? inst.optString("error", "") : "";
            if ("failed".equals(state) && !lastErr.isEmpty()) {
                TextView errTv = ManagerTheme.label(this, "上次下载未完成: " + lastErr,
                        11.5f, ManagerTheme.ERR_FG, false);
                errTv.setPadding(0, 0, 0, dp(8));
                card.addView(errTv);
            }

            LinearLayout btns = new LinearLayout(this);
            btns.setOrientation(LinearLayout.HORIZONTAL);
            Button instBtn = ManagerTheme.filledButton(this, "从 GitHub 一键安装", new View.OnClickListener() {
                @Override public void onClick(View v) { triggerGithubSlotInstall(); }
            });
            Button srcBtn = ManagerTheme.outlinedButton(this, "镜像 / 仓库设置", new View.OnClickListener() {
                @Override public void onClick(View v) { showGithubSourceDialog(); }
            });
            LinearLayout.LayoutParams b1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.25f);
            b1.rightMargin = dp(8);
            btns.addView(instBtn, b1);
            btns.addView(srcBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            card.addView(btns);
            ManagerTheme.addSpaced(this, body, card, 12);
            return;
        }

        // api33 already installed & on Engine tab -> compact GitHub online update & source management card
        head.addView(ManagerTheme.label(this, "GitHub 容器在线更新 (" + githubSlotRepo + ")",
                14.5f, ManagerTheme.ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        card.addView(head);
        TextView sub = ManagerTheme.label(this,
                "支持从 GitHub Releases 检查并在线热更新 API 33 容器镜像（自动落盘 /home 分区并校验 SHA-256）。"
                + (githubMirrorPrefix.isEmpty() ? "" : ("\n加速镜像: " + githubMirrorPrefix)),
                11.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
        sub.setPadding(0, dp(5), 0, dp(10));
        card.addView(sub);

        LinearLayout btns = new LinearLayout(this);
        btns.setOrientation(LinearLayout.HORIZONTAL);
        Button chkBtn = ManagerTheme.outlinedButton(this, "检查 GitHub 更新", new View.OnClickListener() {
            @Override public void onClick(View v) { checkGithubSlotUpdateAsync(); }
        });
        Button srcBtn = ManagerTheme.outlinedButton(this, "镜像 / 仓库设置", new View.OnClickListener() {
            @Override public void onClick(View v) { showGithubSourceDialog(); }
        });
        LinearLayout.LayoutParams b1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.15f);
        b1.rightMargin = dp(8);
        btns.addView(chkBtn, b1);
        btns.addView(srcBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        card.addView(btns);
        ManagerTheme.addSpaced(this, body, card, 12);
    }

    private void triggerGithubSlotInstall() {
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final JSONObject res = ContainerBridge.startGithubSlotInstall(
                        "api33", githubSlotRepo, githubMirrorPrefix, "");
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        boolean ok = res.optBoolean("ok", false) || res.optBoolean("active", false);
                        if (!ok) {
                            Toast.makeText(InstallerActivity.this,
                                    res.optString("detail", res.optString("error", "启动在线安装失败")),
                                    Toast.LENGTH_LONG).show();
                        } else {
                            Toast.makeText(InstallerActivity.this,
                                    "已开始从 GitHub 下载并安装 Android 13 容器…",
                                    Toast.LENGTH_SHORT).show();
                        }
                        requestDashboardRefresh(false);
                    }
                });
            }
        });
    }

    private void checkGithubSlotUpdateAsync() {
        if (busy) return;
        setBusy(true, "正在连接 GitHub 检查 API 33 容器版本…");
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final JSONObject res = ContainerBridge.checkGithubSlotUpdate(
                        "api33", githubSlotRepo, githubMirrorPrefix);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        setBusy(false, "");
                        if (!res.optBoolean("ok", false)) {
                            Toast.makeText(InstallerActivity.this,
                                    res.optString("detail", "连接 GitHub 失败，可配置加速镜像后重试"),
                                    Toast.LENGTH_LONG).show();
                            return;
                        }
                        final String remVer = res.optString("remote_version", "");
                        final String locVer = res.optString("installed_version", "");
                        final long dlBytes = res.optLong("download_bytes", 0L);
                        boolean hasUpd = res.optBoolean("update_available", false);
                        dismissActiveDialog();
                        AlertDialog.Builder b = new AlertDialog.Builder(InstallerActivity.this)
                                .setTitle(hasUpd ? "发现可用的 API 33 容器版本" : "当前已是最新版本")
                                .setMessage("GitHub 仓库: " + res.optString("repo", githubSlotRepo)
                                        + "\n远端版本: " + remVer + " (" + ManagerTheme.formatBytes(dlBytes) + ")"
                                        + "\n本地版本: " + (locVer.isEmpty() ? "未安装" : locVer)
                                        + "\n目标路径: /home/art/runtimes/api33")
                                .setNegativeButton("关闭", null);
                        if (hasUpd) {
                            b.setPositiveButton("立即下载安装", new DialogInterface.OnClickListener() {
                                @Override public void onClick(DialogInterface d, int w) { triggerGithubSlotInstall(); }
                            });
                        } else {
                            b.setNeutralButton("重新安装", new DialogInterface.OnClickListener() {
                                @Override public void onClick(DialogInterface d, int w) { triggerGithubSlotInstall(); }
                            });
                        }
                        activeDialog = b.show();
                    }
                });
            }
        });
    }

    private void showGithubSourceDialog() {
        dismissActiveDialog();
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(20), dp(12), dp(20), dp(4));

        box.addView(ManagerTheme.label(this, "GitHub 仓库 (owner/repo)", 12.5f, ManagerTheme.ON_SURFACE, true));
        final EditText repoInput = new EditText(this);
        repoInput.setSingleLine(true);
        repoInput.setText(githubSlotRepo);
        repoInput.setHint("ZeroX-S/saidroid-next");
        box.addView(repoInput);

        TextView mLbl = ManagerTheme.label(this, "GitHub 下载加速前缀（可选，直连留空）",
                12.5f, ManagerTheme.ON_SURFACE, true);
        mLbl.setPadding(0, dp(10), 0, 0);
        box.addView(mLbl);
        final EditText mirrorInput = new EditText(this);
        mirrorInput.setSingleLine(true);
        mirrorInput.setText(githubMirrorPrefix);
        mirrorInput.setHint("例如 https://ghfast.top/");
        box.addView(mirrorInput);

        activeDialog = new AlertDialog.Builder(this)
                .setTitle("GitHub 容器安装源设置")
                .setView(box)
                .setNegativeButton("取消", null)
                .setNeutralButton("恢复默认", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        githubSlotRepo = "ZeroX-S/saidroid-next";
                        githubMirrorPrefix = "";
                        markAllTabsDirty();
                        showActiveSurface(false);
                    }
                })
                .setPositiveButton("保存", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        String r = repoInput.getText() != null ? repoInput.getText().toString().trim() : "";
                        String m = mirrorInput.getText() != null ? mirrorInput.getText().toString().trim() : "";
                        githubSlotRepo = r.isEmpty() ? "ZeroX-S/saidroid-next" : r;
                        githubMirrorPrefix = m;
                        markAllTabsDirty();
                        showActiveSurface(false);
                    }
                })
                .show();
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
        if (busy) return;
        setBusy(true, "start".equals(action) ? "正在启动原生 Android 容器…" : "正在停止容器并释放内存…");
        taskExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final String raw = NativeHost.controlRuntimeSlotSafe(slotId, action);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        setBusy(false, "");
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
                        requestDashboardRefresh(false);
                    }
                });
            }
        });
    }

    private void applyContainerMemoryPolicy(final String slotId, final String mode, final long limitMb) {
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                final JSONObject res = ContainerBridge.setMemoryPolicy(slotId, mode, limitMb);
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        boolean ok = res.optBoolean("ok", false);
                        String msg = ok
                                ? ("auto".equals(mode) ? "已切换为自动动态内存调节"
                                        : ("容器内存上限已调整为 " + ManagerTheme.formatMb(limitMb)))
                                : res.optString("detail", "内存策略更新失败");
                        Toast.makeText(InstallerActivity.this, msg, Toast.LENGTH_SHORT).show();
                        if (ok) requestDashboardRefresh(false);
                    }
                });
            }
        });
    }

    private void reclaimAllMemoryNow(final String slotId) {
        if (busy) return;
        setBusy(true, "正在执行容器与后台内存回收…");
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                JSONObject cRes = ContainerBridge.reclaimMemory(slotId, 512L);
                int api28Reclaimed = NativeHost.reclaimBackgroundMemorySafe(320);
                final boolean cOk = cRes.optBoolean("ok", false);
                final long freedMb = Math.max(0L, cRes.optLong("reclaimed_mb", cRes.optLong("freed_mb", 0L)));
                postSafe(new Runnable() {
                    @Override
                    public void run() {
                        setBusy(false, "");
                        String msg;
                        if (cOk && freedMb > 0) {
                            msg = "已回收容器内存 " + freedMb + " MB" + (api28Reclaimed > 0 ? (" · API 28 清理 " + api28Reclaimed + " 项") : "");
                        } else if (cOk) {
                            msg = "已触发容器内存水位压缩与缓存回收";
                        } else if (api28Reclaimed > 0) {
                            msg = "已回收 " + api28Reclaimed + " 个后台会话内存";
                        } else {
                            msg = "当前内存充裕，无需强制回收";
                        }
                        Toast.makeText(InstallerActivity.this, msg, Toast.LENGTH_SHORT).show();
                        requestDashboardRefresh(false);
                    }
                });
            }
        });
    }

    // -------------------------------------------------------------------------
    // Tab 3: 诊断 (Modern Dual-Engine Diagnostics)
    // -------------------------------------------------------------------------

    private void renderDiagTab(LinearLayout body) {
        if (cachedData == null || cachedData.report == null) {
            ManagerTheme.addSpaced(this, body, ManagerTheme.loadingCard(this, "正在采集容器引擎、图形合成与硬件桥接状态…"), 12);
            return;
        }
        CompatStatusProbe.Report report = cachedData.report;

        LinearLayout banner = new LinearLayout(this);
        banner.setOrientation(LinearLayout.VERTICAL);
        int bg = report.errCount > 0 ? ManagerTheme.ERR_BG : ManagerTheme.OK_BG;
        int fg = report.errCount > 0 ? ManagerTheme.ERR_FG : ManagerTheme.OK_FG;
        banner.setBackground(ManagerTheme.roundedBg(this, bg, 16, 0, 0));
        banner.setPadding(dp(16), dp(14), dp(16), dp(14));

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        ImageView iv = new ImageView(this);
        iv.setImageDrawable(new ManagerTheme.MaterialIconDrawable(ManagerTheme.ICON_DIAG, fg, true, dp(24)));
        LinearLayout.LayoutParams ilp = new LinearLayout.LayoutParams(dp(26), dp(26));
        ilp.rightMargin = dp(10);
        head.addView(iv, ilp);
        head.addView(ManagerTheme.label(this, report.headline, 15.5f, fg, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        banner.addView(head);

        TextView sub = ManagerTheme.label(this, report.subheadline, 12.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
        sub.setPadding(0, dp(6), 0, dp(10));
        banner.addView(sub);

        LinearLayout chips = new LinearLayout(this);
        chips.setOrientation(LinearLayout.HORIZONTAL);
        ManagerTheme.addChip(this, chips, "正常 " + report.okCount, ManagerTheme.SURFACE_CARD, ManagerTheme.OK_FG);
        if (report.warnCount > 0) ManagerTheme.addChip(this, chips, "提示 " + report.warnCount, ManagerTheme.SURFACE_CARD, ManagerTheme.WARN_FG);
        if (report.errCount > 0) ManagerTheme.addChip(this, chips, "异常 " + report.errCount, ManagerTheme.SURFACE_CARD, ManagerTheme.ERR_FG);
        banner.addView(chips);
        ManagerTheme.addSpaced(this, body, banner, 12);

        for (CompatStatusProbe.StatusSection section : report.sections) {
            LinearLayout card = ManagerTheme.card(this);
            TextView secTitle = ManagerTheme.label(this, section.title, 14f, ManagerTheme.PRIMARY, true);
            secTitle.setPadding(0, 0, 0, dp(8));
            card.addView(secTitle);

            for (int i = 0; i < section.items.size(); i++) {
                CompatStatusProbe.StatusItem item = section.items.get(i);
                if (i > 0) {
                    View div = ManagerTheme.hairline(this, ManagerTheme.SURFACE_LOW);
                    LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                            ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
                    dlp.topMargin = dp(10);
                    dlp.bottomMargin = dp(10);
                    card.addView(div, dlp);
                }
                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                TextView lbl = ManagerTheme.label(this, item.label, 14f, ManagerTheme.ON_SURFACE, true);
                lbl.setPadding(0, 0, dp(8), 0);
                row.addView(lbl, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
                row.addView(ManagerTheme.semanticPill(this, item.badge, item.level));
                card.addView(row);

                TextView detail = ManagerTheme.label(this, item.detail, 12f, ManagerTheme.ON_SURFACE_VARIANT, false);
                detail.setLineSpacing(dp(2), 1.0f);
                detail.setPadding(0, dp(4), 0, 0);
                card.addView(detail);
            }
            ManagerTheme.addSpaced(this, body, card, 10);
        }
    }

    // -------------------------------------------------------------------------
    // Subpage: Engine-Aware App Permissions & Lipstick Notifications
    // -------------------------------------------------------------------------

    private void openPermissionsSubpage(final JSONObject app, final int effApi) {
        subpagePermissionApp = app;
        subpagePermApi = effApi;
        subpageHostPermSummary = null;
        subpageContainerPerms = null;
        subpagePermLoading = true;
        permSyncPending = 0;
        permSyncBadgeView = null;
        final int gen = ++permGeneration;
        showActiveSurface(true);

        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                if (effApi != 28) {
                    final ContainerBridge.ContainerPermsResult res = ContainerBridge.queryPermissions(
                            ContainerBridge.slotIdForApi(effApi), app.optString("package", ""));
                    postSafe(new Runnable() {
                        @Override
                        public void run() {
                            if (gen != permGeneration || subpagePermissionApp == null) return;
                            subpageContainerPerms = res;
                            subpagePermLoading = false;
                            showActiveSurface(false);
                        }
                    });
                } else {
                    try {
                        final AppPermissionManager.AppPermissionSummary summary = AppPermissionManager.inspect(app);
                        postSafe(new Runnable() {
                            @Override
                            public void run() {
                                if (gen != permGeneration || subpagePermissionApp == null) return;
                                subpageHostPermSummary = summary;
                                subpagePermLoading = false;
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
            }
        });
    }

    private void renderPermissionsSubpage(LinearLayout body, final JSONObject app) {
        final String pkg = app.optString("package");
        final String label = app.optString("label", pkg);

        // Card 1: Lipstick Notification Toggle (works across ALL engines!)
        LinearLayout notifCard = ManagerTheme.card(this);
        LinearLayout notifRow = new LinearLayout(this);
        notifRow.setOrientation(LinearLayout.HORIZONTAL);
        notifRow.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout notifInfo = new LinearLayout(this);
        notifInfo.setOrientation(LinearLayout.VERTICAL);
        notifInfo.addView(ManagerTheme.label(this, "Lipstick 系统通知推送", 14.5f, ManagerTheme.ON_SURFACE, true));
        notifInfo.addView(ManagerTheme.label(this, "控制该应用是否向 Sailfish OS 系统通知栏发送提醒",
                12f, ManagerTheme.ON_SURFACE_VARIANT, false));
        notifRow.addView(notifInfo, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        final Switch notifSw = new Switch(this);
        notifSw.setChecked(readAppNotificationsEnabled(app));
        notifSw.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
            @Override
            public void onCheckedChanged(CompoundButton buttonView, final boolean isChecked) {
                writeAppNotificationsEnabled(app, isChecked);
                if (subpagePermApi != 28) {
                    final String sid = ContainerBridge.slotIdForApi(subpagePermApi);
                    bgExecutor.execute(new Runnable() {
                        @Override public void run() {
                            ContainerBridge.setAppNotifications(sid, pkg, isChecked);
                        }
                    });
                }
                Toast.makeText(InstallerActivity.this,
                        label + (isChecked ? " 已允许通知并同步至容器" : " 已静音通知并同步至容器"),
                        Toast.LENGTH_SHORT).show();
            }
        });
        notifRow.addView(notifSw);
        notifCard.addView(notifRow);
        ManagerTheme.addSpaced(this, body, notifCard, 12);

        if (subpagePermApi != 28) {
            final String sid = ContainerBridge.slotIdForApi(subpagePermApi);
            final boolean isKeepAlive = cachedData != null && cachedData.report != null
                    && ContainerBridge.isPackageKeepAlive(cachedData.report.containerPower, pkg);
            LinearLayout fusionCard = ManagerTheme.card(this);
            LinearLayout kaRow = new LinearLayout(this);
            kaRow.setOrientation(LinearLayout.HORIZONTAL);
            kaRow.setGravity(Gravity.CENTER_VERTICAL);
            LinearLayout kaInfo = new LinearLayout(this);
            kaInfo.setOrientation(LinearLayout.VERTICAL);
            kaInfo.addView(ManagerTheme.label(this, "息屏后台保活豁免", 14.5f, ManagerTheme.ON_SURFACE, true));
            kaInfo.addView(ManagerTheme.label(this, "开启后息屏时跳过 cgroup 深度冻结，适合消息或导航应用",
                    12f, ManagerTheme.ON_SURFACE_VARIANT, false));
            kaRow.addView(kaInfo, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            Switch kaSw = new Switch(this);
            kaSw.setChecked(isKeepAlive);
            kaSw.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
                @Override
                public void onCheckedChanged(CompoundButton buttonView, boolean isChecked) {
                    toggleAppKeepAlive(pkg, label, subpagePermApi, isChecked);
                }
            });
            kaRow.addView(kaSw);
            fusionCard.addView(kaRow);

            View div = ManagerTheme.hairline(this, ManagerTheme.SURFACE_LOW);
            LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
            dlp.topMargin = dp(10);
            dlp.bottomMargin = dp(10);
            fusionCard.addView(div, dlp);

            fusionCard.addView(ManagerTheme.tonalButton(this, "打开 Android 系统应用详情（通知渠道 / 电池 / 默认打开）",
                    new View.OnClickListener() {
                        @Override public void onClick(View v) {
                            bgExecutor.execute(new Runnable() {
                                @Override public void run() {
                                    final JSONObject res = ContainerBridge.openAppSettings(sid, pkg);
                                    postSafe(new Runnable() {
                                        @Override public void run() {
                                            if (!res.optBoolean("ok", false)) {
                                                Toast.makeText(InstallerActivity.this,
                                                        "请先启动容器后再打开系统设置", Toast.LENGTH_SHORT).show();
                                            }
                                        }
                                    });
                                }
                            });
                        }
                    }));
            ManagerTheme.addSpaced(this, body, fusionCard, 12);
        }

        if (subpagePermLoading) {
            ManagerTheme.addSpaced(this, body, ManagerTheme.loadingCard(this, "正在读取应用权限配置…"), 12);
            return;
        }

        if (subpagePermApi != 28) {
            renderContainerPermissionsSection(body, app, pkg, label);
        } else {
            renderHostApi28PermissionsSection(body, app, pkg);
        }

        TextView footer = ManagerTheme.label(this, "包名: " + pkg, 11.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
        footer.setPadding(dp(4), 0, dp(4), 0);
        body.addView(footer);
    }

    private void renderContainerPermissionsSection(LinearLayout body, final JSONObject app,
                                                   final String pkg, final String label) {
        final String slotId = ContainerBridge.slotIdForApi(subpagePermApi);
        ContainerBridge.ContainerPermsResult res = subpageContainerPerms;
        if (res == null || !res.running) {
            LinearLayout card = ManagerTheme.card(this);
            card.addView(ManagerTheme.label(this, "Android 13 容器当前处于待命状态",
                    15f, ManagerTheme.ON_SURFACE, true));
            TextView sub = ManagerTheme.label(this, "运行时权限由 Android 容器托管，启动容器后即可实时授予或撤回权限。",
                    12.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            sub.setPadding(0, dp(6), 0, dp(12));
            card.addView(sub);
            card.addView(ManagerTheme.filledButton(this, "启动容器并加载权限", new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    setBusy(true, "正在启动容器…");
                    taskExecutor.execute(new Runnable() {
                        @Override
                        public void run() {
                            NativeHost.controlRuntimeSlotSafe(slotId, "start");
                            postSafe(new Runnable() {
                                @Override
                                public void run() {
                                    setBusy(false, "");
                                    openPermissionsSubpage(app, subpagePermApi);
                                }
                            });
                        }
                    });
                }
            }));
            ManagerTheme.addSpaced(this, body, card, 12);
            return;
        }

        if (!res.installed) {
            LinearLayout card = ManagerTheme.card(this);
            card.addView(ManagerTheme.label(this, "应用尚未同步至容器", 15f, ManagerTheme.ON_SURFACE, true));
            TextView sub = ManagerTheme.label(this, "首次打开该应用时将自动完成容器同步，之后即可在此直接管理全部 Android 运行时权限。",
                    12.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
            sub.setPadding(0, dp(6), 0, dp(12));
            card.addView(sub);
            if (!app.isNull("launchActivity")) {
                card.addView(ManagerTheme.filledButton(this, "立即打开并同步", new View.OnClickListener() {
                    @Override public void onClick(View v) { launchAppSafe(pkg, label); }
                }));
            }
            ManagerTheme.addSpaced(this, body, card, 12);
            return;
        }

        LinearLayout card = ManagerTheme.card(this);
        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        head.addView(ManagerTheme.label(this, "Android 运行时权限 (" + res.entries.size() + ")", 15f, ManagerTheme.ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        permSyncBadgeView = ManagerTheme.semanticPill(this, "实时同步", CompatStatusProbe.LEVEL_OK);
        head.addView(permSyncBadgeView);
        card.addView(head);

        if (res.entries.isEmpty()) {
            TextView none = ManagerTheme.label(this, "此应用未声明需要手动授权的敏感运行时权限。", 13f, ManagerTheme.ON_SURFACE_VARIANT, false);
            none.setPadding(0, dp(8), 0, 0);
            card.addView(none);
        } else {
            for (int i = 0; i < res.entries.size(); i++) {
                final ContainerBridge.ContainerPermEntry entry = res.entries.get(i);
                View div = ManagerTheme.hairline(this, ManagerTheme.SURFACE_LOW);
                LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
                dlp.topMargin = dp(8);
                dlp.bottomMargin = dp(8);
                card.addView(div, dlp);

                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);

                LinearLayout col = new LinearLayout(this);
                col.setOrientation(LinearLayout.VERTICAL);
                col.addView(ManagerTheme.label(this, entry.title, 14f, ManagerTheme.ON_SURFACE, true));
                col.addView(ManagerTheme.label(this, entry.group + " · " + entry.permission,
                        11f, ManagerTheme.ON_SURFACE_VARIANT, false));
                row.addView(col, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

                Switch sw = new Switch(this);
                sw.setChecked(entry.granted);
                sw.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
                    @Override
                    public void onCheckedChanged(CompoundButton buttonView, final boolean isChecked) {
                        if (bindingPermControls) return;
                        setPermSyncBadge("同步中…", -2);
                        bgExecutor.execute(new Runnable() {
                            @Override
                            public void run() {
                                final ContainerBridge.ContainerPermsResult updated =
                                        ContainerBridge.setPermission(slotId, pkg, entry.permission, isChecked);
                                postSafe(new Runnable() {
                                    @Override
                                    public void run() {
                                        if (updated.ok) {
                                            subpageContainerPerms = updated;
                                            setPermSyncBadge("已生效", CompatStatusProbe.LEVEL_OK);
                                        } else {
                                            setPermSyncBadge("受限", CompatStatusProbe.LEVEL_WARN);
                                            Toast.makeText(InstallerActivity.this,
                                                    "权限修改未生效: " + updated.detail, Toast.LENGTH_SHORT).show();
                                        }
                                    }
                                });
                            }
                        });
                    }
                });
                row.addView(sw);
                card.addView(row);
            }
        }
        ManagerTheme.addSpaced(this, body, card, 12);
    }

    private void renderHostApi28PermissionsSection(LinearLayout body, final JSONObject app, final String pkg) {
        final AppPermissionManager.AppPermissionSummary summary = subpageHostPermSummary;
        if (summary == null) return;

        LinearLayout permCard = ManagerTheme.card(this);
        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        head.addView(ManagerTheme.label(this, "API 28 权限桥接", 15f, ManagerTheme.ON_SURFACE, true),
                new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        permSyncBadgeView = ManagerTheme.semanticPill(this, "已同步", CompatStatusProbe.LEVEL_OK);
        head.addView(permSyncBadgeView);
        permCard.addView(head);

        final Map<String, Switch> switches = new LinkedHashMap<String, Switch>();
        final Map<String, CheckBox> askBoxes = new LinkedHashMap<String, CheckBox>();
        int supportedShown = 0;

        for (final AppPermissionManager.PermissionEntry entry : summary.entries) {
            if (!entry.supported) continue;
            supportedShown++;
            View div = ManagerTheme.hairline(this, ManagerTheme.SURFACE_LOW);
            LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
            dlp.topMargin = dp(8);
            dlp.bottomMargin = dp(8);
            permCard.addView(div, dlp);

            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);

            LinearLayout col = new LinearLayout(this);
            col.setOrientation(LinearLayout.VERTICAL);
            col.addView(ManagerTheme.label(this, entry.title, 14f, ManagerTheme.ON_SURFACE, true));
            col.addView(ManagerTheme.label(this, entry.name, 11f, ManagerTheme.ON_SURFACE_VARIANT, false));
            row.addView(col, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

            final Switch sw = new Switch(this);
            final CheckBox askBox = new CheckBox(this);
            askBox.setText("运行时每次询问");
            askBox.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
            askBox.setTextColor(ManagerTheme.ON_SURFACE_VARIANT);

            bindingPermControls = true;
            sw.setChecked("granted".equals(entry.state));
            askBox.setChecked("ask".equals(entry.state));
            bindingPermControls = false;

            sw.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
                @Override
                public void onCheckedChanged(CompoundButton buttonView, boolean isChecked) {
                    if (bindingPermControls) return;
                    bindingPermControls = true;
                    if (isChecked) askBox.setChecked(false);
                    bindingPermControls = false;
                    Map<String, String> u = new LinkedHashMap<String, String>();
                    u.put(entry.name, isChecked ? "granted" : (askBox.isChecked() ? "ask" : "denied"));
                    persistHostPermissions(app, u, false);
                }
            });
            askBox.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
                @Override
                public void onCheckedChanged(CompoundButton buttonView, boolean isChecked) {
                    if (bindingPermControls) return;
                    bindingPermControls = true;
                    if (isChecked) sw.setChecked(false);
                    bindingPermControls = false;
                    Map<String, String> u = new LinkedHashMap<String, String>();
                    u.put(entry.name, isChecked ? "ask" : (sw.isChecked() ? "granted" : "denied"));
                    persistHostPermissions(app, u, false);
                }
            });

            switches.put(entry.name, sw);
            askBoxes.put(entry.name, askBox);
            row.addView(sw);
            permCard.addView(row);
            permCard.addView(askBox);
        }

        if (supportedShown == 0) {
            TextView none = ManagerTheme.label(this, "此应用未声明需 SFOS 桥接授权的敏感权限。", 13f, ManagerTheme.ON_SURFACE_VARIANT, false);
            none.setPadding(0, dp(8), 0, 0);
            permCard.addView(none);
        } else {
            LinearLayout btnRow = new LinearLayout(this);
            btnRow.setOrientation(LinearLayout.HORIZONTAL);
            btnRow.setPadding(0, dp(12), 0, 0);
            Button grantAll = ManagerTheme.outlinedButton(this, "全部允许", new View.OnClickListener() {
                @Override public void onClick(View v) {
                    Map<String, String> u = new LinkedHashMap<String, String>();
                    bindingPermControls = true;
                    for (Map.Entry<String, Switch> e : switches.entrySet()) {
                        e.getValue().setChecked(true);
                        if (askBoxes.get(e.getKey()) != null) askBoxes.get(e.getKey()).setChecked(false);
                        u.put(e.getKey(), "granted");
                    }
                    bindingPermControls = false;
                    persistHostPermissions(app, u, true);
                }
            });
            Button askAll = ManagerTheme.outlinedButton(this, "全部重询", new View.OnClickListener() {
                @Override public void onClick(View v) {
                    Map<String, String> u = new LinkedHashMap<String, String>();
                    bindingPermControls = true;
                    for (Map.Entry<String, Switch> e : switches.entrySet()) {
                        e.getValue().setChecked(false);
                        if (askBoxes.get(e.getKey()) != null) askBoxes.get(e.getKey()).setChecked(true);
                        u.put(e.getKey(), "ask");
                    }
                    bindingPermControls = false;
                    persistHostPermissions(app, u, true);
                }
            });
            LinearLayout.LayoutParams s1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            s1.rightMargin = dp(8);
            btnRow.addView(grantAll, s1);
            btnRow.addView(askAll, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            permCard.addView(btnRow);
        }
        ManagerTheme.addSpaced(this, body, permCard, 12);

        if (summary.isolatedCount > 0) {
            LinearLayout isoCard = ManagerTheme.card(this);
            isoCard.addView(ManagerTheme.label(this, "SFOS 隐私安全隔离项 (" + summary.isolatedCount + ")",
                    14.5f, ManagerTheme.ON_SURFACE, true));
            for (AppPermissionManager.PermissionEntry entry : summary.entries) {
                if (entry.supported) continue;
                TextView r = ManagerTheme.label(this, "• " + entry.title, 12.5f, ManagerTheme.ON_SURFACE_VARIANT, false);
                r.setPadding(0, dp(3), 0, 0);
                isoCard.addView(r);
            }
            ManagerTheme.addSpaced(this, body, isoCard, 12);
        }
    }

    private void setPermSyncBadge(String text, int level) {
        if (permSyncBadgeView == null) return;
        int bg = level == CompatStatusProbe.LEVEL_OK ? ManagerTheme.OK_BG
                : (level == CompatStatusProbe.LEVEL_WARN ? ManagerTheme.WARN_BG : ManagerTheme.INFO_BG);
        int fg = level == CompatStatusProbe.LEVEL_OK ? ManagerTheme.OK_FG
                : (level == CompatStatusProbe.LEVEL_WARN ? ManagerTheme.WARN_FG : ManagerTheme.INFO_FG);
        setTextIfChanged(permSyncBadgeView, text);
        permSyncBadgeView.setTextColor(fg);
        permSyncBadgeView.setBackground(ManagerTheme.roundedBg(this, bg, 10, 0, 0));
    }

    private void persistHostPermissions(final JSONObject app, final Map<String, String> updates, final boolean toast) {
        if (updates == null || updates.isEmpty()) return;
        final String pkg = app.optString("package");
        permSyncPending++;
        setPermSyncBadge("同步中…", -2);
        bgExecutor.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    AppPermissionManager.updatePermissions(app, updates);
                    postSafe(new Runnable() {
                        @Override public void run() {
                            permSyncPending = Math.max(0, permSyncPending - 1);
                            if (permSyncPending == 0) setPermSyncBadge("已同步", CompatStatusProbe.LEVEL_OK);
                            if (toast) Toast.makeText(InstallerActivity.this, "权限已更新", Toast.LENGTH_SHORT).show();
                        }
                    });
                } catch (final Exception err) {
                    postSafe(new Runnable() {
                        @Override public void run() {
                            permSyncPending = Math.max(0, permSyncPending - 1);
                            setPermSyncBadge("同步失败", CompatStatusProbe.LEVEL_WARN);
                            failure(err);
                        }
                    });
                }
            }
        });
    }

    // -------------------------------------------------------------------------
    // Async Operations: Install, Uninstall, Optional API 28 AOT
    // -------------------------------------------------------------------------

    private void setBusy(boolean state, String message) {
        boolean changed = (busy != state);
        busy = state;
        busyMessage = message == null ? "" : message;
        if (changed) markAllTabsDirty();
        if (subpagePermissionApp == null) showActiveSurface(false);
        else updateBusyBanner();
    }

    private TaskProgressDialog showProgressDialog(String title, String subtitle, String initialDetail) {
        dismissProgressDialog();
        activeProgressDialog = new TaskProgressDialog(title, subtitle, initialDetail);
        return activeProgressDialog;
    }

    private void updateProgressUi(final TaskProgressDialog dlg, final SdAppRegistry.ProgressInfo info) {
        postSafe(new Runnable() {
            @Override
            public void run() {
                if (dlg != null && dlg == activeProgressDialog) dlg.update(info);
                if (busy && info != null && info.detail != null) {
                    busyMessage = info.detail;
                    setTextIfChanged(busyTextView, busyMessage);
                }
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
        CompatStatusProbe.Report rep = cachedData != null ? cachedData.report : null;
        boolean containerPrimary = rep != null && rep.containerPrimary;
        String sizeInfo = file.isFile() ? (" (" + ManagerTheme.formatBytes(file.length()) + ")") : "";
        String note = containerPrimary
                ? "\n\n将校验安装包并注册到 Sailfish 桌面，启动时由 Android 13 原生容器直接运行。"
                : "\n\n将校验安装包签名并注册到 Sailfish 桌面。";
        activeDialog = new AlertDialog.Builder(this)
                .setTitle("安装 Android 应用")
                .setMessage(file.getName() + sizeInfo + note)
                .setNegativeButton("取消", new DialogInterface.OnClickListener() {
                    @Override public void onClick(DialogInterface dialog, int which) { cleanupStagedApkIfTemporary(file); }
                })
                .setPositiveButton("安装", new DialogInterface.OnClickListener() {
                    @Override public void onClick(DialogInterface dialog, int which) { installApk(file); }
                })
                .show();
    }

    private void installApk(final File file) {
        if (busy) return;
        subpagePermissionApp = null;
        activeTab = TAB_APPS;
        setBusy(true, "正在解析并安装应用…");
        final TaskProgressDialog progressDialog = showProgressDialog(
                "正在安装应用", file.getName(), "正在校验安装包与签名…");
        taskExecutor.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    final JSONObject installed = SdAppRegistry.install(file, new SdAppRegistry.Progress() {
                        @Override public void update(String message) {
                            updateProgressUi(progressDialog, new SdAppRegistry.ProgressInfo("install", message, "", 0, true, 0));
                        }
                        @Override public void update(SdAppRegistry.ProgressInfo info) {
                            updateProgressUi(progressDialog, info);
                        }
                    });
                    postSafe(new Runnable() {
                        @Override public void run() {
                            dismissProgressDialog();
                            setBusy(false, "");
                            Toast.makeText(InstallerActivity.this,
                                    installed.optString("label") + " 安装完成", Toast.LENGTH_LONG).show();
                            requestDashboardRefresh(false);
                        }
                    });
                } catch (final Exception | LinkageError error) {
                    postSafe(new Runnable() {
                        @Override public void run() {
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
                .setMessage("该应用的桌面图标、SailDroid 数据及容器内安装记录将被同步移除。")
                .setNegativeButton("取消", null)
                .setPositiveButton("卸载", new DialogInterface.OnClickListener() {
                    @Override public void onClick(DialogInterface dialog, int which) { uninstallApp(pkg, label); }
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
                        @Override public void run() {
                            setBusy(false, "");
                            Toast.makeText(InstallerActivity.this, label + " 已卸载", Toast.LENGTH_SHORT).show();
                            requestDashboardRefresh(false);
                        }
                    });
                } catch (final Exception error) {
                    postSafe(new Runnable() {
                        @Override public void run() {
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
        if (busy) return;
        setBusy(true, "正在为 " + label + " 编译 API 28 AOT…");
        final TaskProgressDialog dlg = showProgressDialog("API 28 AOT 编译", label, "正在准备 dex2oat…");
        taskExecutor.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    SdAppRegistry.compileAppAot(pkg, new SdAppRegistry.Progress() {
                        @Override public void update(String m) {
                            updateProgressUi(dlg, new SdAppRegistry.ProgressInfo("aot", m, "", 0, true, 0));
                        }
                        @Override public void update(SdAppRegistry.ProgressInfo info) { updateProgressUi(dlg, info); }
                    });
                    postSafe(new Runnable() {
                        @Override public void run() {
                            dismissProgressDialog();
                            setBusy(false, "");
                            Toast.makeText(InstallerActivity.this, label + " AOT 编译完成", Toast.LENGTH_SHORT).show();
                            requestDashboardRefresh(false);
                        }
                    });
                } catch (final Exception error) {
                    postSafe(new Runnable() {
                        @Override public void run() {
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
        if (busy) return;
        setBusy(true, "正在批量编译 API 28 AOT 缓存…");
        final TaskProgressDialog dlg = showProgressDialog(
                "API 28 批量 AOT 编译", onlyMissing ? "仅编译缺失项" : "全量重新编译", "正在扫描应用…");
        taskExecutor.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    final JSONObject summary = SdAppRegistry.compileAllInstalledAot(onlyMissing, new SdAppRegistry.Progress() {
                        @Override public void update(String m) {
                            updateProgressUi(dlg, new SdAppRegistry.ProgressInfo("aot", m, "", 0, true, 0));
                        }
                        @Override public void update(SdAppRegistry.ProgressInfo info) { updateProgressUi(dlg, info); }
                    });
                    postSafe(new Runnable() {
                        @Override public void run() {
                            dismissProgressDialog();
                            setBusy(false, "");
                            Toast.makeText(InstallerActivity.this,
                                    "编译完成：成功 " + summary.optInt("ready") + " / 跳过 " + summary.optInt("skipped"),
                                    Toast.LENGTH_LONG).show();
                            requestDashboardRefresh(false);
                        }
                    });
                } catch (final Exception error) {
                    postSafe(new Runnable() {
                        @Override public void run() {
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

    // -------------------------------------------------------------------------
    // Helpers
    // -------------------------------------------------------------------------

    private void failure(Throwable error) {
        String message = error.getMessage();
        if (message == null || message.isEmpty()) message = error.getClass().getSimpleName();
        dismissActiveDialog();
        activeDialog = new AlertDialog.Builder(this)
                .setTitle("操作失败")
                .setMessage(message)
                .setPositiveButton("确定", null)
                .show();
    }

    private static File defaultHomeDir() {
        String home = System.getenv("HOME");
        return new File(home != null && !home.isEmpty() ? home : "/home/defaultuser");
    }

    private static File defaultDownloadsDir() {
        File home = defaultHomeDir();
        File dl = new File(home, "Downloads");
        return dl.isDirectory() ? dl : home;
    }

    private static boolean samePath(File a, File b) {
        if (a == null || b == null) return false;
        try { return a.getCanonicalPath().equals(b.getCanonicalPath()); }
        catch (IOException ignored) { return a.getAbsolutePath().equals(b.getAbsolutePath()); }
    }

    private static boolean readAppNotificationsEnabled(JSONObject app) {
        String dataPath = app.optString("data", "");
        if (dataPath.isEmpty()) return true;
        File f = new File(dataPath, ".saildroid-notifications.properties");
        if (!f.isFile()) return true;
        Properties p = new Properties();
        try (FileInputStream in = new FileInputStream(f)) {
            p.load(in);
            return !"false".equalsIgnoreCase(p.getProperty("enabled", "true"));
        } catch (Throwable ignored) {
            return true;
        }
    }

    private static boolean writeAppNotificationsEnabled(JSONObject app, boolean enabled) {
        String dataPath = app.optString("data", "");
        if (dataPath.isEmpty()) return false;
        File f = new File(dataPath, ".saildroid-notifications.properties");
        Properties p = new Properties();
        p.setProperty("enabled", enabled ? "true" : "false");
        try (FileOutputStream out = new FileOutputStream(f)) {
            p.store(out, "SailDroid notification policy");
            return true;
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static String formatElapsed(long ms) {
        long sec = Math.max(0L, ms / 1000L);
        long min = sec / 60L;
        long rem = sec % 60L;
        return min > 0 ? String.format(Locale.US, "%d分%02d秒", min, rem) : (sec + "秒");
    }
}
