package org.saildroid.manager;

import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import org.json.JSONArray;
import org.json.JSONObject;

/**
 * Typed Java bridge from SailDroid Manager to saildroid-containerd via
 * HostManager1.ContainerControl (Unix socket IPC to /run/saildroid/containerd.sock).
 */
final class ContainerBridge {
    static final class ContainerAppsSnapshot {
        final String slotId;
        final boolean running;
        final String foregroundPkg;
        final Set<String> parkedPkgs;
        final Set<String> installedPkgs;
        final Set<String> runningPkgs;

        ContainerAppsSnapshot(String slotId, boolean running, String foregroundPkg,
                              Set<String> parkedPkgs, Set<String> installedPkgs,
                              Set<String> runningPkgs) {
            this.slotId = slotId;
            this.running = running;
            this.foregroundPkg = foregroundPkg == null ? "" : foregroundPkg;
            this.parkedPkgs = parkedPkgs;
            this.installedPkgs = installedPkgs;
            this.runningPkgs = runningPkgs;
        }

        static ContainerAppsSnapshot empty(String slotId) {
            return new ContainerAppsSnapshot(
                    slotId, false, "",
                    Collections.<String>emptySet(),
                    Collections.<String>emptySet(),
                    Collections.<String>emptySet());
        }

        int activeTaskCount() {
            Set<String> tasks = new LinkedHashSet<String>();
            if (!foregroundPkg.isEmpty()) tasks.add(foregroundPkg);
            tasks.addAll(parkedPkgs);
            return tasks.size();
        }
    }

    static final class ContainerPermEntry {
        final String permission;
        final String title;
        final String group;
        final boolean granted;

        ContainerPermEntry(String permission, String title, String group, boolean granted) {
            this.permission = permission;
            this.title = title;
            this.group = group;
            this.granted = granted;
        }
    }

    static final class ContainerPermsResult {
        final boolean ok;
        final boolean running;
        final boolean installed;
        final String detail;
        final List<ContainerPermEntry> entries;

        ContainerPermsResult(boolean ok, boolean running, boolean installed,
                             String detail, List<ContainerPermEntry> entries) {
            this.ok = ok;
            this.running = running;
            this.installed = installed;
            this.detail = detail == null ? "" : detail;
            this.entries = entries;
        }
    }

    private static final Map<String, String[]> PERM_META = new LinkedHashMap<String, String[]>();
    static {
        PERM_META.put("android.permission.CAMERA", new String[]{"相机", "多媒体"});
        PERM_META.put("android.permission.RECORD_AUDIO", new String[]{"麦克风录音", "多媒体"});
        PERM_META.put("android.permission.ACCESS_FINE_LOCATION", new String[]{"精确位置信息", "位置"});
        PERM_META.put("android.permission.ACCESS_COARSE_LOCATION", new String[]{"大致位置信息", "位置"});
        PERM_META.put("android.permission.ACCESS_BACKGROUND_LOCATION", new String[]{"后台位置信息", "位置"});
        PERM_META.put("android.permission.POST_NOTIFICATIONS", new String[]{"发送系统通知", "通知"});
        PERM_META.put("android.permission.READ_MEDIA_IMAGES", new String[]{"读取照片与图片", "存储与媒体"});
        PERM_META.put("android.permission.READ_MEDIA_VIDEO", new String[]{"读取视频文件", "存储与媒体"});
        PERM_META.put("android.permission.READ_MEDIA_AUDIO", new String[]{"读取音频文件", "存储与媒体"});
        PERM_META.put("android.permission.READ_EXTERNAL_STORAGE", new String[]{"读取外部存储", "存储与媒体"});
        PERM_META.put("android.permission.WRITE_EXTERNAL_STORAGE", new String[]{"写入外部存储", "存储与媒体"});
        PERM_META.put("android.permission.READ_CONTACTS", new String[]{"读取通讯录", "隐私与通信"});
        PERM_META.put("android.permission.WRITE_CONTACTS", new String[]{"修改通讯录", "隐私与通信"});
        PERM_META.put("android.permission.READ_PHONE_STATE", new String[]{"读取设备通话状态", "隐私与通信"});
        PERM_META.put("android.permission.CALL_PHONE", new String[]{"拨打电话", "隐私与通信"});
        PERM_META.put("android.permission.READ_CALL_LOG", new String[]{"读取通话记录", "隐私与通信"});
        PERM_META.put("android.permission.READ_SMS", new String[]{"读取短信", "隐私与通信"});
        PERM_META.put("android.permission.SEND_SMS", new String[]{"发送短信", "隐私与通信"});
        PERM_META.put("android.permission.BLUETOOTH_CONNECT", new String[]{"连接附近蓝牙设备", "连接与传感"});
        PERM_META.put("android.permission.BLUETOOTH_SCAN", new String[]{"扫描附近蓝牙设备", "连接与传感"});
        PERM_META.put("android.permission.BLUETOOTH_ADVERTISE", new String[]{"蓝牙广播", "连接与传感"});
        PERM_META.put("android.permission.NEARBY_WIFI_DEVICES", new String[]{"附近 Wi-Fi 设备", "连接与传感"});
        PERM_META.put("android.permission.ACTIVITY_RECOGNITION", new String[]{"健身运动识别", "连接与传感"});
        PERM_META.put("android.permission.BODY_SENSORS", new String[]{"身体传感器", "连接与传感"});
        PERM_META.put("android.permission.READ_CALENDAR", new String[]{"读取日历", "其他"});
        PERM_META.put("android.permission.WRITE_CALENDAR", new String[]{"写入日历", "其他"});
    }

    private ContainerBridge() {}

    static String slotIdForApi(int api) {
        if (api == 33) return "api33";
        return "api28";
    }

    static JSONObject call(String slotId, JSONObject req) {
        if (!"api33".equals(slotId)) {
            return fallbackErr("非容器槽位");
        }
        try {
            String raw = NativeHost.containerControlSafe(slotId, req.toString());
            if (raw == null || raw.isEmpty()) return fallbackErr("容器服务无响应");
            return new JSONObject(raw);
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject status(String slotId) {
        try {
            return call(slotId, new JSONObject().put("action", "status"));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static ContainerAppsSnapshot appsStatus(String slotId) {
        if (!"api33".equals(slotId)) {
            return ContainerAppsSnapshot.empty(slotId == null ? "api33" : slotId);
        }
        try {
            JSONObject res = call(slotId, new JSONObject().put("action", "apps_status"));
            if (!res.optBoolean("ok", false)) {
                return ContainerAppsSnapshot.empty(slotId);
            }
            return new ContainerAppsSnapshot(
                    slotId,
                    res.optBoolean("running", false),
                    res.optString("foreground_pkg", ""),
                    toSet(res.optJSONArray("parked_pkgs")),
                    toSet(res.optJSONArray("installed_pkgs")),
                    toSet(res.optJSONArray("running_pkgs")));
        } catch (Throwable ignored) {
            return ContainerAppsSnapshot.empty(slotId);
        }
    }

    static JSONObject memoryStatus(String slotId) {
        try {
            return call(slotId, new JSONObject().put("action", "memory_status"));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject setMemoryPolicy(String slotId, String mode, long limitMb) {
        try {
            JSONObject req = new JSONObject()
                    .put("action", "memory_set")
                    .put("mode", mode)
                    .put("limit_mb", limitMb);
            return call(slotId, req);
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject reclaimMemory(String slotId, long targetMb) {
        try {
            JSONObject req = new JSONObject()
                    .put("action", "memory_reclaim")
                    .put("reclaim_mb", targetMb);
            return call(slotId, req);
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject powerStatus(String slotId) {
        try {
            return call(slotId, new JSONObject().put("action", "power_status"));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject setPowerAutoFreeze(String slotId, boolean enabled, int delaySec) {
        try {
            JSONObject req = new JSONObject()
                    .put("action", "power_set")
                    .put("auto_freeze_enabled", enabled);
            if (delaySec >= 3) req.put("freeze_delay_sec", delaySec);
            return call(slotId, req);
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject setPackageKeepAlive(String slotId, String pkg, boolean keepAlive) {
        try {
            JSONObject req = new JSONObject()
                    .put("action", "power_set")
                    .put("whitelist_package", pkg)
                    .put("keepalive", keepAlive);
            return call(slotId, req);
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject setManualFreeze(String slotId, boolean freeze) {
        try {
            return call(slotId, new JSONObject().put("action", freeze ? "power_freeze" : "power_thaw"));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject autostartStatus(String slotId) {
        try {
            return call(slotId, new JSONObject().put("action", "autostart_status"));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject setBootAutostart(String slotId, boolean enabled, boolean prewarmNow) {
        try {
            return call(slotId, new JSONObject()
                    .put("action", "autostart_set")
                    .put("enabled", enabled)
                    .put("prewarm_now", prewarmNow));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject prewarmSlot(String slotId) {
        try {
            return call(slotId, new JSONObject()
                    .put("action", "start")
                    .put("prewarm", true));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject slotInstallStatus(String slotId) {
        try {
            return call(slotId, new JSONObject().put("action", "slot_install_status"));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject checkGithubSlotUpdate(String slotId, String repo, String mirrorPrefix) {
        try {
            JSONObject req = new JSONObject().put("action", "slot_install_check");
            if (repo != null && !repo.trim().isEmpty()) req.put("repo", repo.trim());
            if (mirrorPrefix != null && !mirrorPrefix.trim().isEmpty()) req.put("mirror_prefix", mirrorPrefix.trim());
            return call(slotId, req);
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject startGithubSlotInstall(String slotId, String repo, String mirrorPrefix, String manifestUrl) {
        try {
            JSONObject req = new JSONObject().put("action", "slot_install_start");
            if (repo != null && !repo.trim().isEmpty()) req.put("repo", repo.trim());
            if (mirrorPrefix != null && !mirrorPrefix.trim().isEmpty()) req.put("mirror_prefix", mirrorPrefix.trim());
            if (manifestUrl != null && !manifestUrl.trim().isEmpty()) req.put("manifest_url", manifestUrl.trim());
            return call(slotId, req);
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject cancelGithubSlotInstall(String slotId) {
        try {
            return call(slotId, new JSONObject().put("action", "slot_install_cancel"));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject removeOnlineSlot(String slotId) {
        try {
            return call(slotId, new JSONObject().put("action", "slot_remove"));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject setFusionPolicy(String slotId, Boolean clipboardSync, Boolean openWebInSfosBrowser) {
        try {
            JSONObject req = new JSONObject().put("action", "fusion_set");
            if (clipboardSync != null) req.put("clipboard_sync_enabled", clipboardSync.booleanValue());
            if (openWebInSfosBrowser != null) req.put("open_web_in_sfos_browser", openWebInSfosBrowser.booleanValue());
            return call(slotId, req);
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static boolean isPackageFrozenBg(JSONObject memoryJson, String pkg) {
        if (memoryJson == null || pkg == null || pkg.isEmpty()) return false;
        JSONArray arr = memoryJson.optJSONArray("frozen_bg_apps");
        if (arr == null) return false;
        for (int i = 0; i < arr.length(); i++) {
            if (pkg.equals(arr.optString(i, ""))) return true;
        }
        return false;
    }

    static boolean isPackageKeepAlive(JSONObject powerJson, String pkg) {
        if (powerJson == null || pkg == null || pkg.isEmpty()) return false;
        JSONObject pol = powerJson.optJSONObject("policy");
        if (pol == null) return false;
        JSONArray wl = pol.optJSONArray("keepalive_whitelist");
        if (wl == null) return false;
        for (int i = 0; i < wl.length(); i++) {
            if (pkg.equals(wl.optString(i, ""))) return true;
        }
        return false;
    }

    static JSONObject forceStop(String slotId, String pkg) {
        try {
            return call(slotId, new JSONObject().put("action", "force_stop").put("package", pkg));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject clearCache(String slotId, String pkg) {
        try {
            return call(slotId, new JSONObject().put("action", "clear_cache").put("package", pkg));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject uninstall(String slotId, String pkg) {
        try {
            return call(slotId, new JSONObject().put("action", "uninstall").put("package", pkg));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static ContainerPermsResult queryPermissions(String slotId, String pkg) {
        try {
            JSONObject res = call(slotId, new JSONObject().put("action", "app_perms").put("package", pkg));
            return parsePermsResult(res);
        } catch (Throwable t) {
            return new ContainerPermsResult(false, false, false, String.valueOf(t.getMessage()),
                    Collections.<ContainerPermEntry>emptyList());
        }
    }

    static ContainerPermsResult setPermission(String slotId, String pkg, String perm, boolean grant) {
        try {
            JSONObject req = new JSONObject()
                    .put("action", "app_perms")
                    .put("package", pkg)
                    .put("permission", perm)
                    .put("grant", grant);
            return parsePermsResult(call(slotId, req));
        } catch (Throwable t) {
            return new ContainerPermsResult(false, false, false, String.valueOf(t.getMessage()),
                    Collections.<ContainerPermEntry>emptyList());
        }
    }

    static JSONObject getAppLogs(String slotId, String pkg) {
        try {
            return call(slotId, new JSONObject().put("action", "app_logs").put("package", pkg));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject setAppNotifications(String slotId, String pkg, boolean enabled) {
        try {
            return call(slotId, new JSONObject()
                    .put("action", "set_app_notifications")
                    .put("package", pkg)
                    .put("enabled", enabled));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    static JSONObject openAppSettings(String slotId, String pkg) {
        try {
            return call(slotId, new JSONObject()
                    .put("action", "open_app_settings")
                    .put("package", pkg));
        } catch (Throwable t) {
            return fallbackErr(t.getMessage());
        }
    }

    private static ContainerPermsResult parsePermsResult(JSONObject res) {
        boolean ok = res.optBoolean("ok", false);
        boolean running = res.optBoolean("running", false);
        boolean installed = res.optBoolean("installed", false);
        String detail = res.optString("detail", "");
        JSONArray arr = res.optJSONArray("permissions");
        List<ContainerPermEntry> out = new ArrayList<ContainerPermEntry>();
        if (arr != null) {
            for (int i = 0; i < arr.length(); i++) {
                JSONObject item = arr.optJSONObject(i);
                if (item == null) continue;
                String name = item.optString("name", "");
                if (name.isEmpty()) continue;
                boolean granted = item.optBoolean("granted", false);
                String[] meta = PERM_META.get(name);
                String title;
                String group;
                if (meta != null) {
                    title = meta[0];
                    group = meta[1];
                } else {
                    int dot = name.lastIndexOf('.');
                    title = dot >= 0 ? name.substring(dot + 1) : name;
                    group = "其他运行时权限";
                }
                out.add(new ContainerPermEntry(name, title, group, granted));
            }
        }
        return new ContainerPermsResult(ok, running, installed, detail, out);
    }

    private static Set<String> toSet(JSONArray arr) {
        Set<String> s = new LinkedHashSet<String>();
        if (arr != null) {
            for (int i = 0; i < arr.length(); i++) {
                String v = arr.optString(i, "");
                if (!v.isEmpty()) s.add(v);
            }
        }
        return s;
    }

    private static JSONObject fallbackErr(String detail) {
        JSONObject j = new JSONObject();
        try {
            j.put("ok", false);
            j.put("detail", detail == null ? "调用失败" : detail);
        } catch (Throwable ignored) {
        }
        return j;
    }
}
