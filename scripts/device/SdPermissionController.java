import android.app.Activity;
import android.app.ActivityThread;
import android.app.AlertDialog;
import android.app.ResultInfo;
import android.content.ComponentName;
import android.content.DialogInterface;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.os.IBinder;
import android.provider.Settings;
import android.widget.CheckBox;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import java.io.File;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/** The API 28 permission prompt and per-app choices bridged to Sailfish OS Lipstick UI. */
public final class SdPermissionController {
    public static final String PACKAGE = "org.saildroid.permissioncontroller";
    private static final Map<IBinder, AlertDialog> pending = new HashMap<IBinder, AlertDialog>();
    private static volatile int nativeState; // 0 = unloaded, 1 = loaded, -1 = unavailable

    private static native boolean nativeDecision(String packageName, String permission);
    private static native int nativePromptBatch(String packageName, String[] permissions);

    private static boolean ensureNativeLoaded() {
        int current = nativeState;
        if (current != 0) return current == 1;
        synchronized (SdPermissionController.class) {
            if (nativeState != 0) return nativeState == 1;
            try {
                String root = System.getenv("ANDROID_ROOT");
                File lib = root != null ? new File(root, "lib/libsdpermissions.so") : null;
                if (lib != null && lib.isFile()) {
                    System.load(lib.getAbsolutePath());
                    nativeState = 1;
                    return true;
                }
            } catch (Throwable ignored) {
            }
            nativeState = -1;
            return false;
        }
    }

    private static void setProcessFlagSafe(String flag, boolean active) {
        try {
            Class<?> hostApi = Class.forName("org.saildroid.host.HostApi");
            hostApi.getMethod("setProcessFlag", String.class, boolean.class).invoke(null, flag, active);
        } catch (Throwable ignored) {
        }
    }

    public static boolean accepts(Intent intent) {
        return PackageManager.ACTION_REQUEST_PERMISSIONS.equals(intent.getAction())
                && PACKAGE.equals(intent.getPackage()) && intent.getComponent() == null;
    }

    private static boolean isAppSettingsAction(String action) {
        return Settings.ACTION_APPLICATION_DETAILS_SETTINGS.equals(action)
                || Settings.ACTION_APP_NOTIFICATION_SETTINGS.equals(action)
                || Settings.ACTION_CHANNEL_NOTIFICATION_SETTINGS.equals(action)
                || Settings.ACTION_MANAGE_OVERLAY_PERMISSION.equals(action)
                || Settings.ACTION_MANAGE_WRITE_SETTINGS.equals(action)
                || Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES.equals(action)
                || Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS.equals(action)
                || Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS.equals(action)
                || Settings.ACTION_APPLICATION_SETTINGS.equals(action)
                || Settings.ACTION_MANAGE_APPLICATIONS_SETTINGS.equals(action)
                || Settings.ACTION_MANAGE_ALL_APPLICATIONS_SETTINGS.equals(action);
    }

    public static boolean acceptsSettings(Intent intent) {
        if (intent == null) return false;
        ComponentName component = intent.getComponent();
        if (component != null) {
            String pkg = component.getPackageName();
            String cls = component.getClassName();
            if (PACKAGE.equals(pkg) && SdPermissionController.class.getName().equals(cls)) {
                return true;
            }
            if ("com.android.settings".equals(pkg)) {
                String lower = cls == null ? "" : cls.toLowerCase(java.util.Locale.US);
                if (lower.contains("installedappdetails") || lower.contains("applicationdetails")
                        || lower.contains("appnotification") || lower.contains("managepermissions")) {
                    if (intent.getData() != null && "package".equals(intent.getData().getScheme())) {
                        return SdApkPackage.NAME.equals(intent.getData().getSchemeSpecificPart());
                    }
                    return true;
                }
            }
            return false;
        }
        String action = intent.getAction();
        if (!isAppSettingsAction(action)) return false;
        String target = intent.getPackage();
        if (target != null && !PACKAGE.equals(target) && !"com.android.settings".equals(target)) {
            return false;
        }
        if (intent.getData() != null) {
            if (!"package".equals(intent.getData().getScheme())) return false;
            return SdApkPackage.NAME.equals(intent.getData().getSchemeSpecificPart());
        }
        try {
            String extraPkg = intent.getStringExtra(Settings.EXTRA_APP_PACKAGE);
            if (extraPkg != null && !extraPkg.isEmpty()) {
                return SdApkPackage.NAME.equals(extraPkg);
            }
            String legacyExtra = intent.getStringExtra("app_package");
            if (legacyExtra != null && !legacyExtra.isEmpty()) {
                return SdApkPackage.NAME.equals(legacyExtra);
            }
        } catch (Throwable ignored) {
        }
        return true;
    }

    public static ActivityInfo settingsActivityInfo() {
        ActivityInfo info = new ActivityInfo();
        info.packageName = PACKAGE;
        info.name = SdPermissionController.class.getName();
        info.processName = SdApkPackage.processName();
        info.applicationInfo = SdApkPackage.applicationInfo();
        info.nonLocalizedLabel = "应用权限";
        info.enabled = true;
        return info;
    }

    public static ResolveInfo resolveSettings(Intent intent) {
        if (!acceptsSettings(intent)) return null;
        ResolveInfo info = new ResolveInfo();
        info.activityInfo = settingsActivityInfo();
        info.isDefault = true;
        return info;
    }

    public static String label(String name) {
        if ("android.permission.CAMERA".equals(name)) return "摄像头（拍照与录像）";
        if ("android.permission.READ_EXTERNAL_STORAGE".equals(name)) return "读取共享照片和媒体文件";
        if ("android.permission.WRITE_EXTERNAL_STORAGE".equals(name)) return "写入与保存共享文件";
        if ("android.permission.RECORD_AUDIO".equals(name)) return "麦克风录音";
        if ("android.permission.USE_SIP".equals(name)) return "网络语音通话 (SIP)";
        if ("android.permission.ACCESS_FINE_LOCATION".equals(name)) return "精确位置信息";
        if ("android.permission.ACCESS_COARSE_LOCATION".equals(name)) return "大致位置信息";
        if ("android.permission.READ_PHONE_STATE".equals(name)) return "读取设备与电话状态";
        if ("android.permission.CALL_PHONE".equals(name)) return "拨打电话";
        if ("android.permission.READ_CONTACTS".equals(name)) return "读取通讯录";
        if ("android.permission.WRITE_CONTACTS".equals(name)) return "修改通讯录";
        if ("android.permission.READ_CALENDAR".equals(name)) return "读取日历日程";
        if ("android.permission.WRITE_CALENDAR".equals(name)) return "修改日历日程";
        if ("android.permission.BODY_SENSORS".equals(name)) return "身体传感器";
        return name.replace("android.permission.", "");
    }

    public static void request(Activity activity, IBinder token, Intent intent, String who, int code) {
        if (!accepts(intent) || pending.containsKey(token)) {
            throw new IllegalStateException("Invalid or overlapping permission request");
        }
        String[] requested = intent.getStringArrayExtra(PackageManager.EXTRA_REQUEST_PERMISSIONS_NAMES);
        if (requested == null || requested.length > 64) {
            throw new IllegalArgumentException("Invalid requested permission array");
        }
        for (String name : requested) {
            if (name == null || name.isEmpty()) throw new IllegalArgumentException("Permission name is empty");
        }
        try {
            Request request = new Request(activity, token, requested.clone(), who, code);
            pending.put(token, null);
            request.show();
        } catch (Exception failure) {
            cancel(token);
            throw new IllegalStateException("Permission request failed", failure);
        }
    }

    private static final class Request implements DialogInterface.OnClickListener, DialogInterface.OnCancelListener {
        final Activity activity;
        final IBinder token;
        final String[] names;
        final String who;
        final int code;
        final SdAppPermissions state;
        boolean completed;

        Request(Activity owner, IBinder ownerToken, String[] requested, String resultWho, int requestCode) throws Exception {
            activity = owner;
            token = ownerToken;
            names = requested;
            who = resultWho;
            code = requestCode;
            state = new SdAppPermissions(SdApkPackage.APK, SdApkPackage.NAME);
        }

        void show() {
            final List<String> toPrompt = new ArrayList<String>();
            for (String name : names) {
                if (state.supported(name) && !state.holds(name) && !toPrompt.contains(name)) {
                    toPrompt.add(name);
                }
            }
            if (toPrompt.isEmpty()) {
                finish(false, false, false);
                return;
            }
            boolean forceInApp = "1".equals(System.getenv("SAILDROID_FORCE_INAPP_PERMISSION_DIALOG"))
                    || System.getenv("SAILDROID_DIAG_INPUT") != null;
            if (!forceInApp && ensureNativeLoaded()) {
                final String[] batch = toPrompt.toArray(new String[0]);
                Thread worker = new Thread(() -> {
                    int status = -1;
                    setProcessFlagSafe("permission-prompt", true);
                    try {
                        status = nativePromptBatch(SdApkPackage.NAME, batch);
                    } catch (Throwable failure) {
                        System.err.println("SDPERMISSION=sfos_broker_error|type=" + failure.getClass().getName());
                        status = -1;
                    } finally {
                        setProcessFlagSafe("permission-prompt", false);
                    }
                    final int finalStatus = status;
                    activity.runOnUiThread(() -> {
                        if (completed || !pending.containsKey(token)) return;
                        if (finalStatus == 1) {
                            System.err.println("SDPERMISSION=sfos_decision|choice=allow_always|request_code=" + code);
                            finish(true, true, false);
                        } else if (finalStatus == 2) {
                            System.err.println("SDPERMISSION=sfos_decision|choice=allow_once|request_code=" + code);
                            state.grantSessionOnly(toPrompt);
                            finish(true, false, false);
                        } else if (finalStatus == 0) {
                            System.err.println("SDPERMISSION=sfos_decision|choice=deny|request_code=" + code);
                            finish(false, true, false);
                        } else if (finalStatus == 3) {
                            System.err.println("SDPERMISSION=sfos_decision|choice=cancelled|request_code=" + code);
                            finish(false, false, false);
                        } else {
                            showFallbackDialog(toPrompt);
                        }
                    });
                }, "SailDroid SFOS permission");
                worker.setDaemon(true);
                worker.start();
                return;
            }
            showFallbackDialog(toPrompt);
        }

        void showFallbackDialog(List<String> toPrompt) {
            if (completed || !pending.containsKey(token) || activity.isFinishing() || activity.isDestroyed()) {
                finish(false, false, false);
                return;
            }
            StringBuilder access = new StringBuilder();
            for (String name : toPrompt) {
                if (access.length() > 0) access.append("\n");
                access.append("• ").append(label(name));
            }
            CharSequence appLabel = activity.getApplicationInfo().loadLabel(activity.getPackageManager());
            AlertDialog dialog = new AlertDialog.Builder(activity)
                    .setTitle("允许“" + appLabel + "”访问以下内容？")
                    .setMessage(access.toString())
                    .setPositiveButton("允许", this)
                    .setNegativeButton("不允许", this)
                    .setOnCancelListener(this)
                    .create();
            dialog.setOnDismissListener(ignored -> finish(false, false, false));
            pending.put(token, dialog);
            dialog.show();
            logButtons(dialog, code);
            System.err.println("SDPERMISSION=prompt_shown|mode=in_app_fallback|request_code=" + code + "|count=" + names.length);
        }

        @Override public void onClick(DialogInterface dialog, int button) {
            finish(button == DialogInterface.BUTTON_POSITIVE, true, false);
        }

        @Override public void onCancel(DialogInterface dialog) {
            finish(false, false, false);
        }

        void finish(boolean grant, boolean save, boolean unusedSyncBroker) {
            if (completed || !pending.containsKey(token)) return;
            completed = true;
            pending.remove(token);
            if (save) {
                Map<String, Boolean> choices = new LinkedHashMap<String, Boolean>();
                for (String name : names) {
                    if (state.supported(name) && !state.holds(name)) choices.put(name, grant);
                }
                if (!choices.isEmpty()) {
                    try {
                        state.decide(choices);
                    } catch (RuntimeException failure) {
                        System.err.println("SDPERMISSION=save_failed|type=" + failure.getClass().getName());
                    }
                }
            }
            if (activity.isFinishing() || activity.isDestroyed()
                    || ActivityThread.currentActivityThread().getActivityClient(token) == null) {
                return;
            }
            int[] grants = new int[names.length];
            for (int index = 0; index < names.length; index++) {
                grants[index] = state.holds(names[index])
                        ? PackageManager.PERMISSION_GRANTED
                        : PackageManager.PERMISSION_DENIED;
                System.err.println("SDPERMISSION=result|permission=" + names[index] + "|granted="
                        + (grants[index] == PackageManager.PERMISSION_GRANTED) + "|request_code=" + code);
            }
            Intent result = new Intent().putExtra(PackageManager.EXTRA_REQUEST_PERMISSIONS_NAMES, names)
                    .putExtra(PackageManager.EXTRA_REQUEST_PERMISSIONS_RESULTS, grants);
            ArrayList<ResultInfo> results = new ArrayList<ResultInfo>();
            results.add(new ResultInfo(who, code, Activity.RESULT_OK, result));
            ActivityThread.currentActivityThread().handleSendResult(
                    token, results, "SailDroid runtime permission decision");
            System.err.println("SDPERMISSION=callback_delivered|request_code=" + code + "|count=" + names.length);
        }
    }

    public static void showSettings(final Activity activity, final IBinder token, final String who, final int code) {
        if (pending.containsKey(token)) throw new IllegalStateException("Permission dialog is already open");
        try {
            final SdAppPermissions state = new SdAppPermissions(SdApkPackage.APK, SdApkPackage.NAME);
            final Map<String, CheckBox> controls = new LinkedHashMap<String, CheckBox>();
            LinearLayout content = new LinearLayout(activity);
            content.setOrientation(LinearLayout.VERTICAL);
            int padding = Math.round(20 * activity.getResources().getDisplayMetrics().density);
            content.setPadding(padding, padding, padding, padding);
            for (String name : state.getRuntimePermissions()) {
                CheckBox control = new CheckBox(activity);
                boolean supported = state.supported(name);
                control.setText(label(name) + (supported ? "" : "（已安全隔离 / 无系统后端）"));
                control.setChecked(state.holds(name));
                control.setEnabled(supported);
                controls.put(name, control);
                content.addView(control);
            }
            ScrollView scroll = new ScrollView(activity);
            scroll.addView(content);
            CharSequence appLabel = activity.getApplicationInfo().loadLabel(activity.getPackageManager());
            AlertDialog dialog = new AlertDialog.Builder(activity)
                    .setTitle(appLabel + " · SFOS 应用权限")
                    .setView(scroll)
                    .setPositiveButton("保存", (ignored, button) -> {
                        Map<String, Boolean> choices = new LinkedHashMap<String, Boolean>();
                        final List<String> brokerGrantConfirm = new ArrayList<String>();
                        for (Map.Entry<String, CheckBox> entry : controls.entrySet()) {
                            if (entry.getValue().isEnabled()) {
                                String perm = entry.getKey();
                                boolean checked = entry.getValue().isChecked();
                                choices.put(perm, checked);
                                if (checked && !state.holds(perm)) {
                                    brokerGrantConfirm.add(perm);
                                }
                            }
                        }
                        try {
                            state.decide(choices);
                            System.err.println("SDPERMISSION=settings_saved|count=" + choices.size());
                        } catch (RuntimeException failure) {
                            System.err.println("SDPERMISSION=save_failed|type=" + failure.getClass().getName());
                        }
                        boolean forceInApp = "1".equals(System.getenv("SAILDROID_FORCE_INAPP_PERMISSION_DIALOG"))
                                || System.getenv("SAILDROID_DIAG_INPUT") != null;
                        if (!forceInApp && !brokerGrantConfirm.isEmpty() && ensureNativeLoaded()) {
                            final String[] batch = brokerGrantConfirm.toArray(new String[0]);
                            Thread worker = new Thread(() -> {
                                setProcessFlagSafe("permission-prompt", true);
                                try {
                                    int status = nativePromptBatch(SdApkPackage.NAME, batch);
                                    if (status == 2) {
                                        state.grantSessionOnly(brokerGrantConfirm);
                                    }
                                    System.err.println("SDPERMISSION=settings_broker_confirm|status=" + status
                                            + "|count=" + batch.length);
                                } catch (Throwable ignoredErr) {
                                } finally {
                                    setProcessFlagSafe("permission-prompt", false);
                                }
                            }, "SailDroid SFOS settings permission");
                            worker.setDaemon(true);
                            worker.start();
                        }
                    })
                    .setNeutralButton("管理中心", (ignored, button) -> {
                        try {
                            Class<?> hostApi = Class.forName("org.saildroid.host.HostApi");
                            hostApi.getMethod("startCrossAppIntent", String.class, String.class,
                                    String.class, String.class, String.class).invoke(null,
                                    SdApkPackage.NAME, "org.saildroid.manager",
                                    "org.saildroid.manager.InstallerActivity", "{}", "");
                        } catch (Throwable ignoredErr) {
                        }
                    })
                    .setNegativeButton("取消", null)
                    .create();
            dialog.setOnDismissListener(ignored -> {
                if (!pending.containsKey(token)) return;
                pending.remove(token);
                SdActivityHost.permissionSettingsClosed(token, who, code);
            });
            pending.put(token, dialog);
            dialog.show();
            logButtons(dialog, code);
            if (System.getenv("SAILDROID_DIAG_INPUT") != null) scroll.post(() -> {
                for (Map.Entry<String, CheckBox> entry : controls.entrySet()) {
                    CheckBox control = entry.getValue();
                    int[] point = new int[2];
                    control.getLocationOnScreen(point);
                    System.err.println("SDPERMISSION=settings_control|permission=" + entry.getKey()
                            + "|enabled=" + control.isEnabled() + "|checked=" + control.isChecked()
                            + "|x=" + (point[0] + control.getWidth() / 2) + "|y=" + (point[1] + control.getHeight() / 2));
                }
            });
            System.err.println("SDPERMISSION=settings_shown|count=" + controls.size());
        } catch (Exception failure) {
            cancel(token);
            SdActivityHost.permissionSettingsClosed(token, who, code);
            throw new IllegalStateException("Cannot open application permissions", failure);
        }
    }

    private static void logButtons(final AlertDialog dialog, final int code) {
        if (System.getenv("SAILDROID_DIAG_INPUT") == null) return;
        dialog.getWindow().getDecorView().post(() -> {
            for (int button : new int[]{DialogInterface.BUTTON_POSITIVE, DialogInterface.BUTTON_NEGATIVE}) {
                android.widget.Button control = dialog.getButton(button);
                int[] point = new int[2];
                control.getLocationOnScreen(point);
                System.err.println("SDPERMISSION=button_geometry|request_code=" + code + "|choice="
                        + (button == DialogInterface.BUTTON_POSITIVE ? "allow" : "deny")
                        + "|x=" + (point[0] + control.getWidth() / 2) + "|y=" + (point[1] + control.getHeight() / 2));
            }
        });
    }

    public static void cancel(IBinder token) {
        AlertDialog dialog = pending.remove(token);
        if (dialog != null) dialog.dismiss();
    }
}
