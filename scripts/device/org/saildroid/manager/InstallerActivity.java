package org.saildroid.manager;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.DialogInterface;
import android.content.Intent;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;
import java.io.File;
import java.io.IOException;
import java.util.Arrays;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import org.json.JSONObject;

/** SailDroid Installer, Live Compatibility Layer Status Dashboard, AOT Manager & SFOS Permission UI. */
public final class InstallerActivity extends Activity {
    private static final int COLOR_BG = 0xfff2f6fa;
    private static final int COLOR_CARD = 0xffffffff;
    private static final int COLOR_PRIMARY = 0xff164e63;
    private static final int COLOR_ACCENT = 0xff0284c7;
    private static final int COLOR_TEXT = 0xff0f172a;
    private static final int COLOR_MUTED = 0xff475569;
    private static final int COLOR_OK_BG = 0xffdcfce7;
    private static final int COLOR_OK_FG = 0xff166534;
    private static final int COLOR_WARN_BG = 0xfffeefc3;
    private static final int COLOR_WARN_FG = 0xff92400e;
    private static final int COLOR_ERR_BG = 0xfffee2e2;
    private static final int COLOR_ERR_FG = 0xff991b1b;

    private LinearLayout body;
    private TextView status;
    private final Handler main = new Handler();
    private boolean busy;
    private AlertDialog incomingDialog;

    private int dp(int n) {
        return Math.round(n * getResources().getDisplayMetrics().density);
    }

    private GradientDrawable roundedBg(int fill, int radiusDp, int strokeColor, int strokeWidthDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        d.setCornerRadius(dp(radiusDp));
        if (strokeWidthDp > 0) d.setStroke(dp(strokeWidthDp), strokeColor);
        return d;
    }

    private TextView labelView(String value, float sp, int color, boolean bold) {
        TextView view = new TextView(this);
        view.setText(value);
        view.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        view.setTextColor(color);
        if (bold) view.setTypeface(Typeface.DEFAULT_BOLD);
        return view;
    }

    private TextView pillBadge(String text, int level) {
        TextView pill = new TextView(this);
        pill.setText(text);
        pill.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        pill.setTypeface(Typeface.DEFAULT_BOLD);
        int bg = level == CompatStatusProbe.LEVEL_OK ? COLOR_OK_BG
                : (level == CompatStatusProbe.LEVEL_WARN ? COLOR_WARN_BG : COLOR_ERR_BG);
        int fg = level == CompatStatusProbe.LEVEL_OK ? COLOR_OK_FG
                : (level == CompatStatusProbe.LEVEL_WARN ? COLOR_WARN_FG : COLOR_ERR_FG);
        pill.setTextColor(fg);
        pill.setBackground(roundedBg(bg, 10, 0, 0));
        pill.setPadding(dp(8), dp(3), dp(8), dp(3));
        return pill;
    }

    private Button actionButton(String title, boolean primary, View.OnClickListener action) {
        Button btn = new Button(this);
        btn.setAllCaps(false);
        btn.setText(title);
        btn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        btn.setTypeface(Typeface.DEFAULT_BOLD);
        btn.setTextColor(primary ? 0xffffffff : COLOR_PRIMARY);
        btn.setBackground(roundedBg(
                primary ? COLOR_ACCENT : 0xffe2e8f0, 10,
                primary ? 0 : 0xffcbd5e1, primary ? 0 : 1));
        btn.setPadding(dp(10), dp(8), dp(10), dp(8));
        btn.setMinimumHeight(dp(40));
        btn.setMinHeight(dp(40));
        btn.setEnabled(!busy);
        btn.setOnClickListener(action);
        return btn;
    }

    private LinearLayout cardContainer() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(roundedBg(COLOR_CARD, 14, 0xffe2e8f0, 1));
        card.setPadding(dp(14), dp(12), dp(14), dp(12));
        return card;
    }

    @Override
    public void onCreate(Bundle state) {
        super.onCreate(state);
        setTitle("SailDroid");
        try {
            SdAppRegistry.refreshLaunchers();
        } catch (Exception error) {
            failure(error);
        }
        if ("compat".equals(System.getProperty("saidroid.manager.start_tab"))) {
            showCompatStatus();
        } else {
            showCatalog();
        }
        String incoming = System.getProperty("saidroid.install.source");
        if (incoming != null && !incoming.isEmpty()) {
            File file = new File(incoming.startsWith("file:") ? Uri.parse(incoming).getPath() : incoming);
            confirm(file);
        }
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        if (!Intent.ACTION_VIEW.equals(intent.getAction()) || intent.getData() == null) return;
        try {
            Uri uri = intent.getData();
            if (!"file".equals(uri.getScheme())
                    || (uri.getAuthority() != null && !uri.getAuthority().isEmpty())) {
                throw new IOException("请选择本地 APK 文件。");
            }
            File file = new File(uri.getPath());
            if (!file.isFile() || !file.canRead()) throw new IOException("APK 文件无法读取。");
            if (busy) {
                Toast.makeText(this, "请等待当前任务完成后再打开安装包。", Toast.LENGTH_LONG).show();
                return;
            }
            confirm(file);
        } catch (Exception error) {
            failure(error);
        }
    }

    private void page(String title, String subtitle) {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(COLOR_BG);

        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.VERTICAL);
        header.setBackgroundColor(COLOR_PRIMARY);
        header.setPadding(dp(16), dp(18), dp(16), dp(14));
        header.addView(labelView(title, 22f, 0xffffffff, true));
        if (subtitle != null && !subtitle.isEmpty()) {
            TextView sub = labelView(subtitle, 12.5f, 0xffbae6fd, false);
            sub.setPadding(0, dp(2), 0, 0);
            header.addView(sub);
        }
        status = labelView("", 13f, 0xffe0f2fe, false);
        status.setPadding(0, dp(4), 0, 0);
        header.addView(status);
        root.addView(header, new LinearLayout.LayoutParams(-1, -2));

        ScrollView scroll = new ScrollView(this);
        body = new LinearLayout(this);
        body.setOrientation(LinearLayout.VERTICAL);
        body.setPadding(dp(12), dp(12), dp(12), dp(20));
        scroll.addView(body);
        root.addView(scroll, new LinearLayout.LayoutParams(-1, 0, 1f));
        setContentView(root);
    }

    private void addSpaced(View child, int bottomMarginDp) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, -2);
        lp.bottomMargin = dp(bottomMarginDp);
        body.addView(child, lp);
    }

    private void showCatalog() {
        List<JSONObject> apps = SdAppRegistry.installed();
        CompatStatusProbe.Report report = CompatStatusProbe.collect(apps);
        page("SailDroid 管理中心", "Android 9 (API 28) · 原生兼容层、AOT 编译与 SFOS 权限管理");
        status.setText(report.subheadline);

        // Top toolbar buttons
        LinearLayout topBar = new LinearLayout(this);
        topBar.setOrientation(LinearLayout.HORIZONTAL);
        Button installBtn = actionButton("安装 APK", true, v -> {
            if (!busy) browse(defaultDownloadsDir());
        });
        Button compatBtn = actionButton("兼容层状态", false, v -> {
            if (!busy) showCompatStatus();
        });
        Button aotAllBtn = actionButton("全量 AOT", false, v -> {
            if (!busy) compileAllAot(false);
        });
        LinearLayout.LayoutParams b1 = new LinearLayout.LayoutParams(0, -2, 1f);
        b1.rightMargin = dp(6);
        LinearLayout.LayoutParams b2 = new LinearLayout.LayoutParams(0, -2, 1f);
        b2.rightMargin = dp(6);
        LinearLayout.LayoutParams b3 = new LinearLayout.LayoutParams(0, -2, 1f);
        topBar.addView(installBtn, b1);
        topBar.addView(compatBtn, b2);
        topBar.addView(aotAllBtn, b3);
        addSpaced(topBar, 10);

        // Live Compatibility Summary Card right on Home
        LinearLayout summaryCard = cardContainer();
        LinearLayout summaryTop = new LinearLayout(this);
        summaryTop.setOrientation(LinearLayout.HORIZONTAL);
        summaryTop.setGravity(Gravity.CENTER_VERTICAL);
        TextView sumTitle = labelView("当前设备兼容层状态总览", 15.5f, COLOR_TEXT, true);
        summaryTop.addView(sumTitle, new LinearLayout.LayoutParams(0, -2, 1f));
        int overallLevel = report.errCount > 0 ? CompatStatusProbe.LEVEL_ERR
                : (report.warnCount > 0 ? CompatStatusProbe.LEVEL_WARN : CompatStatusProbe.LEVEL_OK);
        summaryTop.addView(pillBadge(
                report.errCount > 0 ? (report.errCount + " 项异常") : (report.okCount + " 项就绪"),
                overallLevel));
        summaryCard.addView(summaryTop);

        TextView sumLines = labelView(
                "• 图形渲染: " + report.gpuSummary
                + "\n• 音视频解码: " + report.codecSummary
                + "\n• SFOS 权限: " + report.permissionSummary
                + "\n• 本地 AOT: 已编译 " + report.aotReadyApps + "/" + report.totalInstalledApps
                + " · 后台会话: 活跃 " + report.activeApps + " / 冻结 " + report.frozenApps
                + " / 墓碑 " + report.tombstonedApps,
                12.5f, COLOR_MUTED, false);
        sumLines.setLineSpacing(dp(2), 1.0f);
        sumLines.setPadding(0, dp(6), 0, dp(8));
        summaryCard.addView(sumLines);

        Button detailBtn = actionButton("查看完整桥接、软硬解与墓碑状态详情 →", false, v -> {
            if (!busy) showCompatStatus();
        });
        summaryCard.addView(detailBtn, new LinearLayout.LayoutParams(-1, -2));
        addSpaced(summaryCard, 12);

        TextView listHeader = labelView("已安装 Android 应用 (" + apps.size() + ")", 16.5f, COLOR_TEXT, true);
        listHeader.setPadding(dp(2), dp(2), dp(2), dp(6));
        body.addView(listHeader);

        System.err.println("INSTALLER=catalog|apps=" + apps.size() + "|aot_ready=" + report.aotReadyApps);
        if (apps.isEmpty()) {
            LinearLayout emptyCard = cardContainer();
            emptyCard.addView(labelView("尚未安装任何 Android 应用。点击上方“安装 APK”选择安装包即可自动安装并生成本机 AOT 缓存。", 14f, COLOR_MUTED, false));
            addSpaced(emptyCard, 10);
            return;
        }

        for (final JSONObject app : apps) {
            final String pkg = app.optString("package");
            final String label = app.optString("label", pkg);
            LinearLayout card = cardContainer();

            LinearLayout heading = new LinearLayout(this);
            heading.setOrientation(LinearLayout.HORIZONTAL);
            heading.setGravity(Gravity.CENTER_VERTICAL);
            ImageView icon = new ImageView(this);
            File iconFile = new File(app.optString("icon"));
            if (iconFile.isFile()) icon.setImageURI(Uri.fromFile(iconFile));
            LinearLayout.LayoutParams iconLp = new LinearLayout.LayoutParams(dp(48), dp(48));
            iconLp.rightMargin = dp(12);
            heading.addView(icon, iconLp);

            LinearLayout metaCol = new LinearLayout(this);
            metaCol.setOrientation(LinearLayout.VERTICAL);
            metaCol.addView(labelView(label + "  v" + app.optString("versionName", ""), 16f, COLOR_TEXT, true));
            TextView pkgView = labelView(pkg, 11.5f, COLOR_MUTED, false);
            pkgView.setEllipsize(TextUtils.TruncateAt.MIDDLE);
            pkgView.setSingleLine(true);
            metaCol.addView(pkgView);

            // Badges row: Running state + AOT status + Permission summary
            LinearLayout badges = new LinearLayout(this);
            badges.setOrientation(LinearLayout.HORIZONTAL);
            badges.setPadding(0, dp(4), 0, 0);

            String aotText = CompatStatusProbe.appAotBadge(app);
            boolean aotOk = CompatStatusProbe.isAppAotReady(app);
            TextView aotPill = pillBadge(aotText, aotOk ? CompatStatusProbe.LEVEL_OK : CompatStatusProbe.LEVEL_WARN);
            LinearLayout.LayoutParams p1 = new LinearLayout.LayoutParams(-2, -2);
            p1.rightMargin = dp(6);
            badges.addView(aotPill, p1);

            String runBadge = queryAppRunBadge(pkg);
            if (runBadge != null) {
                TextView runPill = pillBadge(runBadge, CompatStatusProbe.LEVEL_OK);
                LinearLayout.LayoutParams p2 = new LinearLayout.LayoutParams(-2, -2);
                p2.rightMargin = dp(6);
                badges.addView(runPill, p2);
            }

            try {
                AppPermissionManager.AppPermissionSummary permSum = AppPermissionManager.inspect(app);
                String permBadge = permSum.supportedCount == 0
                        ? "无需敏感权限"
                        : ("SFOS权限 " + permSum.grantedCount + "/" + permSum.supportedCount);
                badges.addView(pillBadge(permBadge, CompatStatusProbe.LEVEL_OK));
            } catch (Throwable ignored) {
            }

            metaCol.addView(badges);
            heading.addView(metaCol, new LinearLayout.LayoutParams(0, -2, 1f));
            card.addView(heading);

            LinearLayout actions = new LinearLayout(this);
            actions.setOrientation(LinearLayout.HORIZONTAL);
            actions.setPadding(0, dp(10), 0, 0);

            Button openBtn = actionButton("打开", true, v -> {
                try {
                    SdAppRegistry.launch(pkg);
                    status.setText("正在启动 " + label + "…");
                } catch (Exception error) {
                    failure(error);
                }
            });
            Button permBtn = actionButton("权限", false, v -> {
                if (!busy) showPermissions(app);
            });
            Button aotBtn = actionButton("重编AOT", false, v -> {
                if (!busy) compileSingleAppAot(pkg, label);
            });
            Button uninstBtn = actionButton("卸载", false, v -> new AlertDialog.Builder(InstallerActivity.this)
                    .setTitle("卸载 " + label + "？")
                    .setMessage("应用及其在 SailDroid 内的数据与缓存将被移除。")
                    .setNegativeButton("取消", null)
                    .setPositiveButton("卸载", (dialog, which) -> uninstall(pkg))
                    .show());

            Button[] rowBtns = new Button[]{openBtn, permBtn, aotBtn, uninstBtn};
            for (int i = 0; i < rowBtns.length; i++) {
                LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, -2, 1f);
                if (i < rowBtns.length - 1) lp.rightMargin = dp(6);
                actions.addView(rowBtns[i], lp);
            }
            card.addView(actions);
            addSpaced(card, 10);
        }
    }

    private String queryAppRunBadge(String pkg) {
        try {
            JSONObject st = new JSONObject(NativeHost.state(pkg));
            if (st.optBoolean("tombstoned", false)) return "墓碑休眠";
            if (st.optBoolean("running", false)) {
                return st.optBoolean("frozen", false) ? "后台冻结" : "运行中";
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private void showCompatStatus() {
        List<JSONObject> apps = SdAppRegistry.installed();
        CompatStatusProbe.Report report = CompatStatusProbe.collect(apps);
        page("兼容层与软硬解状态", report.headline);
        status.setText(report.subheadline);

        LinearLayout navRow = new LinearLayout(this);
        navRow.setOrientation(LinearLayout.HORIZONTAL);
        Button backBtn = actionButton("← 返回应用列表", false, v -> showCatalog());
        Button refreshBtn = actionButton("刷新实时状态", true, v -> showCompatStatus());
        LinearLayout.LayoutParams n1 = new LinearLayout.LayoutParams(0, -2, 1f);
        n1.rightMargin = dp(8);
        LinearLayout.LayoutParams n2 = new LinearLayout.LayoutParams(0, -2, 1f);
        navRow.addView(backBtn, n1);
        navRow.addView(refreshBtn, n2);
        addSpaced(navRow, 12);

        for (CompatStatusProbe.StatusSection section : report.sections) {
            LinearLayout card = cardContainer();
            TextView secTitle = labelView(section.title, 15.5f, COLOR_PRIMARY, true);
            secTitle.setPadding(0, 0, 0, dp(6));
            card.addView(secTitle);

            for (int i = 0; i < section.items.size(); i++) {
                CompatStatusProbe.StatusItem item = section.items.get(i);
                if (i > 0) {
                    View divider = new View(this);
                    divider.setBackgroundColor(0xfff1f5f9);
                    LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(-1, Math.max(1, dp(1)));
                    dlp.topMargin = dp(8);
                    dlp.bottomMargin = dp(8);
                    card.addView(divider, dlp);
                }
                LinearLayout titleRow = new LinearLayout(this);
                titleRow.setOrientation(LinearLayout.HORIZONTAL);
                titleRow.setGravity(Gravity.CENTER_VERTICAL);
                titleRow.addView(labelView(item.label, 14f, COLOR_TEXT, true),
                        new LinearLayout.LayoutParams(0, -2, 1f));
                titleRow.addView(pillBadge(item.badge, item.level));
                card.addView(titleRow);

                TextView detail = labelView(item.detail, 12f, COLOR_MUTED, false);
                detail.setPadding(0, dp(3), 0, 0);
                card.addView(detail);
            }
            addSpaced(card, 10);
        }
    }

    private void showPermissions(final JSONObject app) {
        final String pkg = app.optString("package");
        final String label = app.optString("label", pkg);
        page(label + " · 权限管理", "Android 运行时权限到 Sailfish OS 系统级权限映射与同步");
        try {
            final AppPermissionManager.AppPermissionSummary summary = AppPermissionManager.inspect(app);
            status.setText("SFOS 权限守护服务: "
                    + (summary.sfosBrokerOnline ? "在线 (Lipstick 原生弹窗已启用)" : "本地同步模式")
                    + " · 可控权限 " + summary.supportedCount + " 项");

            LinearLayout navRow = new LinearLayout(this);
            navRow.setOrientation(LinearLayout.HORIZONTAL);
            Button backBtn = actionButton("← 返回应用列表", false, v -> showCatalog());
            navRow.addView(backBtn, new LinearLayout.LayoutParams(-1, -2));
            addSpaced(navRow, 10);

            final Map<String, Switch> switches = new LinkedHashMap<String, Switch>();
            final Map<String, CheckBox> askBoxes = new LinkedHashMap<String, CheckBox>();

            LinearLayout mainCard = cardContainer();
            mainCard.addView(labelView("SFOS 受控系统权限", 15.5f, COLOR_PRIMARY, true));
            TextView hint = labelView(
                    "开启即授权应用访问对应 SFOS 硬件/共享目录；勾选“下次运行时重新询问”可在启动时弹出 Sailfish OS 原生授权确认窗。",
                    12f, COLOR_MUTED, false);
            hint.setPadding(0, dp(4), 0, dp(8));
            mainCard.addView(hint);

            int supportedShown = 0;
            for (final AppPermissionManager.PermissionEntry entry : summary.entries) {
                if (!entry.supported) continue;
                supportedShown++;
                View divider = new View(this);
                divider.setBackgroundColor(0xfff1f5f9);
                LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(-1, Math.max(1, dp(1)));
                dlp.topMargin = dp(6);
                dlp.bottomMargin = dp(6);
                mainCard.addView(divider, dlp);

                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);

                LinearLayout left = new LinearLayout(this);
                left.setOrientation(LinearLayout.VERTICAL);
                left.addView(labelView(entry.title, 14.5f, COLOR_TEXT, true));
                left.addView(labelView(entry.sfosBridgeNote, 11.5f, COLOR_MUTED, false));
                row.addView(left, new LinearLayout.LayoutParams(0, -2, 1f));

                final Switch toggle = new Switch(this);
                toggle.setChecked(entry.isGranted());
                switches.put(entry.name, toggle);
                row.addView(toggle);
                mainCard.addView(row);

                final CheckBox askOnNext = new CheckBox(this);
                askOnNext.setText("未固定（下次应用请求时弹出 SFOS 确认窗）");
                askOnNext.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
                askOnNext.setTextColor(COLOR_MUTED);
                askOnNext.setChecked("ask".equals(entry.state));
                toggle.setOnCheckedChangeListener((buttonView, isChecked) -> {
                    if (isChecked) askOnNext.setChecked(false);
                });
                askOnNext.setOnCheckedChangeListener((buttonView, isChecked) -> {
                    if (isChecked) toggle.setChecked(false);
                });
                askBoxes.put(entry.name, askOnNext);
                mainCard.addView(askOnNext);
            }

            if (supportedShown == 0) {
                mainCard.addView(labelView("此应用未声明摄像头、麦克风、共享存储或 SIP 等需要 SFOS 授权的敏感权限。", 13.5f, COLOR_MUTED, false));
            } else {
                LinearLayout saveRow = new LinearLayout(this);
                saveRow.setOrientation(LinearLayout.HORIZONTAL);
                saveRow.setPadding(0, dp(10), 0, 0);

                Button grantAllBtn = actionButton("全部允许", false, v -> {
                    for (Switch s : switches.values()) s.setChecked(true);
                    for (CheckBox cb : askBoxes.values()) cb.setChecked(false);
                });
                Button resetAskBtn = actionButton("全部重询", false, v -> {
                    for (Switch s : switches.values()) s.setChecked(false);
                    for (CheckBox cb : askBoxes.values()) cb.setChecked(true);
                });
                Button saveBtn = actionButton("保存同步至 SFOS", true, v -> {
                    try {
                        Map<String, String> updates = new LinkedHashMap<String, String>();
                        for (Map.Entry<String, Switch> e : switches.entrySet()) {
                            String perm = e.getKey();
                            boolean granted = e.getValue().isChecked();
                            boolean ask = askBoxes.get(perm) != null && askBoxes.get(perm).isChecked();
                            updates.put(perm, granted ? "granted" : (ask ? "default" : "denied"));
                        }
                        boolean brokerOk = AppPermissionManager.updatePermissions(app, updates);
                        Toast.makeText(InstallerActivity.this,
                                brokerOk ? "权限已保存并同步至 SFOS 系统服务" : "权限已保存（本地模式）",
                                Toast.LENGTH_SHORT).show();
                        showCatalog();
                    } catch (Exception err) {
                        failure(err);
                    }
                });

                LinearLayout.LayoutParams s1 = new LinearLayout.LayoutParams(0, -2, 1f);
                s1.rightMargin = dp(6);
                LinearLayout.LayoutParams s2 = new LinearLayout.LayoutParams(0, -2, 1f);
                s2.rightMargin = dp(6);
                LinearLayout.LayoutParams s3 = new LinearLayout.LayoutParams(0, -2, 1.3f);
                saveRow.addView(grantAllBtn, s1);
                saveRow.addView(resetAskBtn, s2);
                saveRow.addView(saveBtn, s3);
                mainCard.addView(saveRow);
            }
            addSpaced(mainCard, 10);

            if (summary.isolatedCount > 0) {
                LinearLayout isoCard = cardContainer();
                isoCard.addView(labelView("SFOS 隐私安全隔离项 (" + summary.isolatedCount + ")", 14.5f, COLOR_TEXT, true));
                for (AppPermissionManager.PermissionEntry entry : summary.entries) {
                    if (entry.supported) continue;
                    TextView row = labelView("• " + entry.title + " — 已默认拒绝并隔离宿主数据", 12f, COLOR_MUTED, false);
                    row.setPadding(0, dp(4), 0, 0);
                    isoCard.addView(row);
                }
                addSpaced(isoCard, 10);
            }
        } catch (Exception error) {
            failure(error);
        }
    }

    private File defaultDownloadsDir() {
        String home = System.getenv("HOME");
        File dl = home != null ? new File(home, "Downloads") : new File("/home/defaultuser/Downloads");
        return dl.isDirectory() ? dl : (home != null ? new File(home) : new File("/"));
    }

    private void browse(final File directory) {
        page("选择 Android 安装包", directory.getAbsolutePath());
        System.err.println("INSTALLER=browser|directory=" + directory.getAbsolutePath());
        addSpaced(actionButton("← 返回应用列表", false, v -> showCatalog()), 8);
        if (directory.getParentFile() != null) {
            addSpaced(actionButton("↑ 返回上一级目录", false, v -> browse(directory.getParentFile())), 8);
        }
        File[] entries = directory.listFiles();
        if (entries == null) {
            LinearLayout card = cardContainer();
            card.addView(labelView("此目录无法读取，请检查访问权限。", 14f, COLOR_MUTED, false));
            addSpaced(card, 8);
            return;
        }
        Arrays.sort(entries, new Comparator<File>() {
            @Override
            public int compare(File a, File b) {
                if (a.isDirectory() != b.isDirectory()) return a.isDirectory() ? -1 : 1;
                return a.getName().compareToIgnoreCase(b.getName());
            }
        });
        for (final File file : entries) {
            if (!file.isDirectory() && !file.getName().toLowerCase(Locale.US).endsWith(".apk")) continue;
            String prefix = file.isDirectory() ? "文件夹 · " : "安装包 · ";
            addSpaced(actionButton(prefix + file.getName(), !file.isDirectory(), v -> {
                if (file.isDirectory()) browse(file);
                else confirm(file);
            }), 6);
        }
    }

    private void confirm(final File file) {
        if (busy) return;
        if (incomingDialog != null) incomingDialog.dismiss();
        System.err.println("INSTALLER=confirm|file=" + file.getName());
        incomingDialog = new AlertDialog.Builder(this)
                .setTitle("安装 Android 应用")
                .setMessage(file.getName() + "\n\n安装工具将在安装期间自动为当前设备编译生成本机 AOT 缓存。")
                .setNegativeButton("取消", null)
                .setPositiveButton("安装", (DialogInterface dialog, int which) -> install(file))
                .show();
    }

    private void install(final File file) {
        busy = true;
        showCatalog();
        status.setText("正在读取安装包并准备本地 AOT 编译…");
        new Thread(() -> {
            try {
                final JSONObject installed = SdAppRegistry.install(
                        file, message -> main.post(() -> status.setText(message)));
                main.post(() -> {
                    busy = false;
                    showCatalog();
                    JSONObject aot = installed.optJSONObject("installAot");
                    String suffix = "";
                    if (aot != null && "ready".equals(aot.optString("status"))) {
                        suffix = " · 已编译本机 AOT (" + aot.optString("filter", "quicken") + ")";
                    }
                    status.setText(installed.optString("label") + " 安装完成" + suffix);
                    System.err.println("INSTALLER=installed|package=" + installed.optString("package"));
                });
            } catch (final Exception | LinkageError error) {
                main.post(() -> {
                    busy = false;
                    showCatalog();
                    failure(error);
                });
            }
        }, "SailDroid installer").start();
    }

    private void compileSingleAppAot(final String pkg, final String label) {
        if (busy) return;
        busy = true;
        showCatalog();
        status.setText("正在为 " + label + " 编译本机 AOT 缓存…");
        new Thread(() -> {
            try {
                final JSONObject aot = SdAppRegistry.compileAppAot(
                        pkg, message -> main.post(() -> status.setText(label + ": " + message)));
                main.post(() -> {
                    busy = false;
                    showCatalog();
                    if ("ready".equals(aot.optString("status"))) {
                        status.setText(label + " AOT 编译完成 (" + aot.optString("filter") + ")");
                    } else {
                        status.setText(label + " AOT 未更新: " + aot.optString("reason", "unknown"));
                    }
                });
            } catch (final Exception | LinkageError error) {
                main.post(() -> {
                    busy = false;
                    showCatalog();
                    failure(error);
                });
            }
        }, "SailDroid single AOT").start();
    }

    private void compileAllAot(final boolean onlyMissing) {
        if (busy) return;
        busy = true;
        showCatalog();
        status.setText("正在检查并为全部已安装应用编译本机 AOT…");
        new Thread(() -> {
            try {
                final JSONObject summary = SdAppRegistry.compileAllInstalledAot(
                        onlyMissing, message -> main.post(() -> status.setText(message)));
                main.post(() -> {
                    busy = false;
                    showCatalog();
                    status.setText("全量 AOT 完成：成功 " + summary.optInt("ready")
                            + " 项 / 跳过 " + summary.optInt("skipped")
                            + " 项 / 失败 " + summary.optInt("failed") + " 项");
                });
            } catch (final Exception | LinkageError error) {
                main.post(() -> {
                    busy = false;
                    showCatalog();
                    failure(error);
                });
            }
        }, "SailDroid batch AOT").start();
    }

    private void uninstall(final String name) {
        if (busy) return;
        busy = true;
        showCatalog();
        status.setText("正在卸载应用…");
        new Thread(() -> {
            try {
                SdAppRegistry.uninstall(name);
                main.post(() -> {
                    busy = false;
                    showCatalog();
                    status.setText("卸载完成");
                    System.err.println("INSTALLER=uninstalled|package=" + name);
                });
            } catch (final Exception | LinkageError error) {
                main.post(() -> {
                    busy = false;
                    showCatalog();
                    failure(error);
                });
            }
        }, "SailDroid uninstaller").start();
    }

    private void failure(Throwable error) {
        error.printStackTrace();
        String message = error instanceof LinkageError
                ? "此应用使用了尚不支持的 Android 功能。"
                : error.getMessage();
        new AlertDialog.Builder(this)
                .setTitle("操作未完成")
                .setMessage(message == null ? "请确认安装包可读取，且与当前设备兼容。" : message)
                .setPositiveButton("确定", null)
                .show();
    }
}
