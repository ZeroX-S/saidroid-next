import android.app.Activity;
import android.content.ComponentName;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.content.pm.ResolveInfo;
import android.net.Uri;
import android.os.IBinder;
import android.provider.Settings;
import java.util.Locale;

/** Bridges external URLs and Android Settings intents to Sailfish OS browser and Settings. */
public final class SdExternalIntents {
    public static final String PACKAGE = "org.saildroid.external";
    public static final String URL_CLASS = SdExternalIntents.class.getName() + "$Browser";
    public static final String SETTINGS_CLASS = SdExternalIntents.class.getName() + "$Settings";

    private SdExternalIntents() {}

    public static Intent unwrapChooser(Intent intent) {
        if (intent == null) return null;
        if (!Intent.ACTION_CHOOSER.equals(intent.getAction())) return intent;
        ComponentName component = intent.getComponent();
        if (component != null && !PACKAGE.equals(component.getPackageName())) return intent;
        try {
            android.os.Parcelable inner = intent.getParcelableExtra(Intent.EXTRA_INTENT);
            if (inner instanceof Intent) return (Intent) inner;
        } catch (Throwable ignored) {
        }
        return intent;
    }

    private static boolean isSupportedUrlScheme(String scheme) {
        if (scheme == null) return false;
        String lower = scheme.toLowerCase(Locale.US);
        return "http".equals(lower) || "https".equals(lower)
                || "mailto".equals(lower) || "tel".equals(lower)
                || "sms".equals(lower) || "smsto".equals(lower);
    }

    public static String extractExternalUrl(Intent raw) {
        Intent intent = unwrapChooser(raw);
        if (intent == null) return null;
        String action = intent.getAction();
        if (!Intent.ACTION_VIEW.equals(action)
                && !Intent.ACTION_DIAL.equals(action)
                && !Intent.ACTION_SENDTO.equals(action)) {
            return null;
        }
        ComponentName component = intent.getComponent();
        if (component != null && !PACKAGE.equals(component.getPackageName())) return null;
        String pkg = intent.getPackage();
        if (pkg != null && !pkg.isEmpty() && !PACKAGE.equals(pkg)
                && !"com.android.browser".equals(pkg)
                && !"com.android.chrome".equals(pkg)) {
            return null;
        }
        Uri data = intent.getData();
        if (data == null || !isSupportedUrlScheme(data.getScheme())) return null;
        String url = data.toString();
        if (url == null || url.isEmpty() || url.length() > 4096) return null;
        for (int i = 0; i < url.length(); i++) {
            char ch = url.charAt(i);
            if (ch < 0x20 || ch == 0x7f) return null;
        }
        return url;
    }

    public static boolean isSettingsIntent(Intent raw) {
        Intent intent = unwrapChooser(raw);
        if (intent == null) return false;
        ComponentName component = intent.getComponent();
        if (component != null) {
            String pkg = component.getPackageName();
            if ("com.android.settings".equals(pkg)) return true;
            if (PACKAGE.equals(pkg) && SETTINGS_CLASS.equals(component.getClassName())) return true;
            return false;
        }
        String pkg = intent.getPackage();
        if (pkg != null && !pkg.isEmpty() && !PACKAGE.equals(pkg)
                && !"com.android.settings".equals(pkg)
                && !SdPermissionController.PACKAGE.equals(pkg)) {
            return false;
        }
        String action = intent.getAction();
        if (action == null) return false;
        return action.startsWith("android.settings.")
                || action.startsWith("android.app.action.") && action.contains("SETTINGS")
                || "android.net.vpn.SETTINGS".equals(action);
    }

    public static String mapSettingsPage(Intent raw) {
        Intent intent = unwrapChooser(raw);
        if (intent == null) return "";
        String action = intent.getAction();
        if (action == null) {
            ComponentName component = intent.getComponent();
            String cls = component == null ? "" : component.getClassName().toLowerCase(Locale.US);
            if (cls.contains("wifi") || cls.contains("wlan")) return "system_settings/connectivity/wlan";
            if (cls.contains("bluetooth")) return "system_settings/connectivity/bluetooth";
            if (cls.contains("location") || cls.contains("gps")) return "system_settings/connectivity/gps_and_location";
            if (cls.contains("display")) return "system_settings/look_and_feel/display";
            if (cls.contains("sound")) return "system_settings/look_and_feel/sounds";
            if (cls.contains("date")) return "system_settings/system/date_time";
            if (cls.contains("locale") || cls.contains("language")) return "system_settings/system/language_and_region";
            if (cls.contains("storage")) return "system_settings/system/storage";
            if (cls.contains("battery") || cls.contains("power")) return "system_settings/system/battery";
            if (cls.contains("security")) return "system_settings/security/device_lock";
            if (cls.contains("development") || cls.contains("developer")) return "system_settings/system/developer_mode";
            if (cls.contains("deviceinfo") || cls.contains("about")) return "system_settings/info/about_device";
            return "";
        }
        if (Settings.ACTION_WIFI_SETTINGS.equals(action) || Settings.ACTION_WIFI_IP_SETTINGS.equals(action)) {
            return "system_settings/connectivity/wlan";
        }
        if (Settings.ACTION_BLUETOOTH_SETTINGS.equals(action)) {
            return "system_settings/connectivity/bluetooth";
        }
        if (Settings.ACTION_LOCATION_SOURCE_SETTINGS.equals(action)) {
            return "system_settings/connectivity/gps_and_location";
        }
        if (Settings.ACTION_DISPLAY_SETTINGS.equals(action)
                || Settings.ACTION_NIGHT_DISPLAY_SETTINGS.equals(action)
                || Settings.ACTION_CAST_SETTINGS.equals(action)) {
            return "system_settings/look_and_feel/display";
        }
        if (Settings.ACTION_SOUND_SETTINGS.equals(action)
                || Settings.ACTION_NOTIFICATION_POLICY_ACCESS_SETTINGS.equals(action)
                || "android.settings.ZEN_MODE_PRIORITY_SETTINGS".equals(action)) {
            return "system_settings/look_and_feel/sounds";
        }
        if (Settings.ACTION_DATE_SETTINGS.equals(action)) {
            return "system_settings/system/date_time";
        }
        if (Settings.ACTION_LOCALE_SETTINGS.equals(action)) {
            return "system_settings/system/language_and_region";
        }
        if (Settings.ACTION_AIRPLANE_MODE_SETTINGS.equals(action)
                || Settings.ACTION_WIRELESS_SETTINGS.equals(action)) {
            return "system_settings/connectivity/flight";
        }
        if (Settings.ACTION_DATA_ROAMING_SETTINGS.equals(action)
                || Settings.ACTION_NETWORK_OPERATOR_SETTINGS.equals(action)
                || Settings.ACTION_APN_SETTINGS.equals(action)) {
            return "system_settings/connectivity/mobile";
        }
        if (Settings.ACTION_NFC_SETTINGS.equals(action)
                || Settings.ACTION_NFCSHARING_SETTINGS.equals(action)
                || Settings.ACTION_NFC_PAYMENT_SETTINGS.equals(action)) {
            return "system_settings/connectivity/nfc";
        }
        if (Settings.ACTION_VPN_SETTINGS.equals(action) || "android.net.vpn.SETTINGS".equals(action)) {
            return "system_settings/connectivity/vpn";
        }
        if (Settings.ACTION_INTERNAL_STORAGE_SETTINGS.equals(action)
                || Settings.ACTION_MEMORY_CARD_SETTINGS.equals(action)) {
            return "system_settings/system/storage";
        }
        if (Settings.ACTION_BATTERY_SAVER_SETTINGS.equals(action)
                || "android.intent.action.POWER_USAGE_SUMMARY".equals(action)) {
            return "system_settings/system/battery";
        }
        if (Settings.ACTION_INPUT_METHOD_SETTINGS.equals(action)
                || Settings.ACTION_INPUT_METHOD_SUBTYPE_SETTINGS.equals(action)) {
            return "system_settings/system/text_input";
        }
        if (Settings.ACTION_SECURITY_SETTINGS.equals(action)
                || Settings.ACTION_PRIVACY_SETTINGS.equals(action)) {
            return "system_settings/security/device_lock";
        }
        if (Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS.equals(action)) {
            return "system_settings/system/developer_mode";
        }
        if (Settings.ACTION_DEVICE_INFO_SETTINGS.equals(action)) {
            return "system_settings/info/about_device";
        }
        if (Settings.ACTION_SYNC_SETTINGS.equals(action) || Settings.ACTION_ADD_ACCOUNT.equals(action)) {
            return "accounts";
        }
        return "";
    }

    public static boolean accepts(Intent intent) {
        return extractExternalUrl(intent) != null || isSettingsIntent(intent);
    }

    public static ActivityInfo activityInfo(String className, String label) {
        ActivityInfo info = new ActivityInfo();
        info.packageName = PACKAGE;
        info.name = className;
        info.processName = SdApkPackage.processName();
        info.applicationInfo = SdApkPackage.applicationInfo();
        info.nonLocalizedLabel = label;
        info.enabled = true;
        info.exported = true;
        return info;
    }

    public static ResolveInfo resolve(Intent intent, String type) {
        if (extractExternalUrl(intent) != null) {
            ResolveInfo info = new ResolveInfo();
            info.activityInfo = activityInfo(URL_CLASS, "Sailfish 浏览器");
            info.isDefault = true;
            info.match = IntentFilter.MATCH_CATEGORY_SCHEME;
            return info;
        }
        if (isSettingsIntent(intent)) {
            ResolveInfo info = new ResolveInfo();
            info.activityInfo = activityInfo(SETTINGS_CLASS, "系统设置");
            info.isDefault = true;
            info.match = IntentFilter.MATCH_CATEGORY_EMPTY;
            return info;
        }
        return null;
    }

    public static boolean dispatch(Intent raw, final IBinder resultTo, final String resultWho, final int requestCode) {
        final String url = extractExternalUrl(raw);
        if (url != null) {
            final String scheme = url.substring(0, url.indexOf(':')).toLowerCase(Locale.US);
            Thread worker = new Thread(new Runnable() {
                @Override public void run() {
                    try {
                        org.saildroid.host.HostApi.openExternalUrl(url);
                        System.err.println("SDEXTERNAL=url_opened|scheme=" + scheme);
                    } catch (LinkageError | RuntimeException failure) {
                        System.err.println("SDEXTERNAL=url_failed|scheme=" + scheme + "|error=" + failure.getClass().getSimpleName());
                    }
                }
            }, "SailDroid external URL");
            worker.setDaemon(true);
            worker.start();
            if (requestCode >= 0 && resultTo != null) {
                SdActivityHost.deliverExternalResult(resultTo, resultWho, requestCode, Activity.RESULT_OK);
            }
            return true;
        }
        if (isSettingsIntent(raw)) {
            final Intent unwrapped = unwrapChooser(raw);
            final String action = unwrapped != null ? String.valueOf(unwrapped.getAction()) : "component";
            final String page = mapSettingsPage(raw);
            Thread worker = new Thread(new Runnable() {
                @Override public void run() {
                    try {
                        org.saildroid.host.HostApi.openHostSettings(page);
                        System.err.println("SDEXTERNAL=settings_opened|action=" + action + "|page=" + (page.isEmpty() ? "root" : page));
                    } catch (LinkageError | RuntimeException failure) {
                        System.err.println("SDEXTERNAL=settings_failed|action=" + action + "|error=" + failure.getClass().getSimpleName());
                    }
                }
            }, "SailDroid host settings");
            worker.setDaemon(true);
            worker.start();
            if (requestCode >= 0 && resultTo != null) {
                SdActivityHost.deliverExternalResult(resultTo, resultWho, requestCode, Activity.RESULT_OK);
            }
            return true;
        }
        return false;
    }
}
