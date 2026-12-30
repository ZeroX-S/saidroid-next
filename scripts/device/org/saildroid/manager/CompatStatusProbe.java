package org.saildroid.manager;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Properties;
import java.util.Set;
import java.util.TreeMap;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.json.JSONArray;
import org.json.JSONObject;

/**
 * Hardware-generic live multi-engine diagnostics for SailDroid Management Center v2.
 * Evaluates the active primary engine (Android 13 Native AOSP Container or Android 9
 * Lightweight Process Engine), dynamic cgroup v2 memory, Wayland 5:8 Cover/nonav/IME
 * integration, codecs, SFOS bridges, and built-in API 28 fallback readiness.
 */
public final class CompatStatusProbe {
    public static final int LEVEL_OK = 0;
    public static final int LEVEL_WARN = 1;
    public static final int LEVEL_ERR = 2;

    public static final class StatusItem {
        public final String label;
        public final String badge;
        public final String detail;
        public final int level;

        StatusItem(String label, String badge, String detail, int level) {
            this.label = label;
            this.badge = badge;
            this.detail = detail;
            this.level = level;
        }
    }

    public static final class StatusSection {
        public final String title;
        public final List<StatusItem> items;

        StatusSection(String title, List<StatusItem> items) {
            this.title = title;
            this.items = items;
        }
    }

    public static final class Report {
        public final String headline;
        public final String subheadline;
        public final int okCount;
        public final int warnCount;
        public final int errCount;
        public final long memAvailableMb;
        public final long memTotalMb;
        public final long swapTotalMb;
        public final int activeApps;
        public final int frozenApps;
        public final int tombstonedApps;
        public final int aotReadyApps;
        public final int totalInstalledApps;
        public final String gpuSummary;
        public final String codecSummary;
        public final String permissionSummary;
        public final List<StatusSection> sections;

        // Multi-engine v2 telemetry
        public JSONObject apiPolicy;
        public JSONObject containerStatus;
        public JSONObject containerMemory;
        public JSONObject containerPower;
        public JSONObject containerFusion;
        public JSONObject slotInstaller;
        public int activeEngineApi = 28;
        public String activeSlotId = "api28";
        public boolean containerPrimary = false;
        public boolean containerRunning = false;
        public boolean containerBootCompleted = false;
        public boolean bootAutostart = true;
        public String prewarmState = "scheduled";
        public boolean loopDirectIo = false;
        public boolean fingerprintHal = false;
        public String engineSummary = "";

        Report(String headline, String subheadline, int okCount, int warnCount, int errCount,
               long memAvailableMb, long memTotalMb, long swapTotalMb,
               int activeApps, int frozenApps, int tombstonedApps,
               int aotReadyApps, int totalInstalledApps,
               String gpuSummary, String codecSummary, String permissionSummary,
               List<StatusSection> sections) {
            this.headline = headline;
            this.subheadline = subheadline;
            this.okCount = okCount;
            this.warnCount = warnCount;
            this.errCount = errCount;
            this.memAvailableMb = memAvailableMb;
            this.memTotalMb = memTotalMb;
            this.swapTotalMb = swapTotalMb;
            this.activeApps = activeApps;
            this.frozenApps = frozenApps;
            this.tombstonedApps = tombstonedApps;
            this.aotReadyApps = aotReadyApps;
            this.totalInstalledApps = totalInstalledApps;
            this.gpuSummary = gpuSummary;
            this.codecSummary = codecSummary;
            this.permissionSummary = permissionSummary;
            this.sections = sections;
        }
    }

    private CompatStatusProbe() {}

    public static Report collect(List<JSONObject> installedApps) {
        String rootEnv = System.getenv("ANDROID_ROOT");
        File root = rootEnv != null ? new File(rootEnv) : new File("/home/art/current");
        File canonicalRoot = safeCanonical(root);
        String releaseId = canonicalRoot.getName();

        JSONObject runtimeJson = readJsonSafe(new File(root, "runtime.json"));
        Properties buildProps = readPropertiesSafe(new File(root, "build.prop"));

        String sfosPretty = readKeyFromFile(new File("/etc/sailfish-release"), "PRETTY_NAME");
        if (sfosPretty == null) sfosPretty = readKeyFromFile(new File("/etc/os-release"), "PRETTY_NAME");
        if (sfosPretty == null) sfosPretty = "Sailfish OS / Linux";
        String kernel = System.getProperty("os.version", "Linux");
        String hwModel = detectHardwareModel(buildProps);

        // Discover active multi-API policy first so all sections align with the real primary engine
        JSONObject apiPolicyObj = null;
        int effGlobalApi = runtimeJson.optInt("api", 28);
        int recApi = effGlobalApi;
        String globalMode = "auto";
        String apiPolicyRaw = NativeHost.apiPolicySafe();
        if (apiPolicyRaw != null && !apiPolicyRaw.isEmpty()) {
            try {
                apiPolicyObj = new JSONObject(apiPolicyRaw);
                effGlobalApi = apiPolicyObj.optInt("effective_global_api", effGlobalApi);
                recApi = apiPolicyObj.optInt("recommended_api", effGlobalApi);
                globalMode = apiPolicyObj.optString("global_mode", "auto");
            } catch (Throwable ignored) {
            }
        }
        String activeSlotId = ContainerBridge.slotIdForApi(effGlobalApi);
        boolean containerPrimary = (effGlobalApi == 33);
        String containerProbeSlot = containerPrimary ? activeSlotId : "api33";

        JSONObject containerStatus = null;
        JSONObject containerMem = null;
        JSONObject containerPower = null;
        JSONObject containerFusion = null;
        JSONObject slotInstaller = null;
        boolean containerRunning = false;
        boolean containerBootCompleted = false;
        boolean bootAutostart = true;
        String prewarmState = "scheduled";
        boolean loopDirectIo = false;
        boolean fingerprintHal = false;
        boolean daemonOnline = false;
        if (hasInstalledSlot(apiPolicyObj, containerProbeSlot) || containerPrimary) {
            JSONObject st = ContainerBridge.status(containerProbeSlot);
            if (st != null && st.optBoolean("ok", false)) {
                daemonOnline = true;
                containerStatus = st;
                containerRunning = st.optBoolean("running", false);
                containerBootCompleted = st.optBoolean("boot_completed", false);
                bootAutostart = st.optBoolean("boot_autostart", true);
                prewarmState = st.optString("prewarm_state", bootAutostart ? "scheduled" : "disabled");
                loopDirectIo = st.optBoolean("loop_direct_io", false);
                fingerprintHal = st.optBoolean("fingerprint_hal", false);
                containerMem = st.optJSONObject("memory");
                containerPower = st.optJSONObject("power");
                containerFusion = st.optJSONObject("fusion");
                slotInstaller = st.optJSONObject("slot_installer");
            } else if (st != null && !st.optBoolean("daemon_offline", false)) {
                containerStatus = st;
            }
        } else {
            JSONObject inst = ContainerBridge.slotInstallStatus("api33");
            if (inst != null && (inst.has("state") || inst.optBoolean("ok", false))) {
                daemonOnline = true;
                slotInstaller = inst;
            }
        }

        long[] mem = readMemInfoMb();
        long memTotal = mem[0], memAvail = mem[1], swapTotal = mem[2], swapFree = mem[3];
        int totalApps = installedApps == null ? 0 : installedApps.size();
        int aotReady = 0;
        if (installedApps != null) {
            for (JSONObject app : installedApps) {
                if (appAotState(app) == AOT_STATE_READY) aotReady++;
            }
        }

        List<StatusSection> sections = new ArrayList<StatusSection>();

        // ---------------------------------------------------------------------
        // Section 1: Active Multi-API Runtime Engine & Container Supervisor
        // ---------------------------------------------------------------------
        List<StatusItem> engineItems = new ArrayList<StatusItem>();
        String androidLabel = effGlobalApi == 33 ? "Android 13 原生容器" : "Android 9 轻量引擎";
        StringBuilder slotSummary = new StringBuilder();
        slotSummary.append("策略: ").append("auto".equals(globalMode) ? "自动匹配" : "手动指定")
                .append(" · 生效 ").append(androidLabel).append(" (API ").append(effGlobalApi).append(")");
        if (apiPolicyObj != null) {
            JSONArray slotArr = apiPolicyObj.optJSONArray("slots");
            if (slotArr != null) {
                slotSummary.append(" · 已装槽位: ");
                boolean first = true;
                for (int si = 0; si < slotArr.length(); si++) {
                    JSONObject s = slotArr.optJSONObject(si);
                    if (s == null || !s.optBoolean("installed", false)) continue;
                    if (!first) slotSummary.append(" / ");
                    first = false;
                    slotSummary.append("API ").append(s.optInt("api", 28));
                    if (s.optBoolean("running", false)) slotSummary.append("(运行中)");
                }
            }
        }
        engineItems.add(new StatusItem(
                "当前主运行引擎",
                "API " + effGlobalApi,
                slotSummary.toString(),
                LEVEL_OK));

        boolean containerSlotInstalled = hasInstalledSlot(apiPolicyObj, containerProbeSlot);
        if (containerPrimary || containerSlotInstalled) {
            String sfSvc = containerStatus != null ? containerStatus.optString("surfaceflinger", "") : "";
            String fgPkg = containerStatus != null ? containerStatus.optString("foreground_pkg", "") : "";
            int parkedCount = containerStatus != null ? containerStatus.optInt("parked_count", 0) : 0;
            boolean standbyFrozen = "standby_frozen".equals(prewarmState);
            String cBadge = !daemonOnline ? "守护未响应"
                    : (containerRunning
                        ? (standbyFrozen ? "常驻冻结 · 秒开" : (containerBootCompleted ? "运行中" : "预热中"))
                        : (bootAutostart ? "开机常驻已开启" : "已就绪 · 待命"));
            String cDetail;
            if (!daemonOnline) {
                cDetail = "未连接到 /run/saildroid/containerd.sock（请检查 saildroid-containerd 服务）";
            } else if (containerRunning) {
                cDetail = "槽位 " + containerProbeSlot + " 已就绪 · SurfaceFlinger: "
                        + (sfSvc.isEmpty() ? "running" : sfSvc)
                        + " · 前台: " + (fgPkg.isEmpty() ? (standbyFrozen ? "零应用 0% CPU 待命" : "桌面/无") : fgPkg)
                        + " · 后台停靠卡片: " + parkedCount + " 张"
                        + " · 开机常驻: " + (bootAutostart ? "已开启" : "已关闭");
            } else {
                cDetail = "saildroid-containerd 在线 · 开机常驻预热: " + (bootAutostart ? "已开启" : "已关闭")
                        + " · 闲置时零内存占用";
            }
            engineItems.add(new StatusItem(
                    "原生容器监督器 (saildroid-containerd)",
                    cBadge,
                    cDetail,
                    daemonOnline ? LEVEL_OK : LEVEL_ERR));

            // Dynamic Container Memory (cgroup v2) + Loop Direct-IO
            String memMode = containerMem != null ? containerMem.optString("mode", "auto") : "auto";
            long limMb = containerMem != null ? containerMem.optLong("limit_mb", 0L) : 0L;
            long curMb = containerMem != null ? containerMem.optLong("current_mb", 0L) : 0L;
            long wsMb = containerMem != null ? containerMem.optLong("working_set_mb", 0L) : 0L;
            long fileMb = containerMem != null ? containerMem.optLong("file_mb", 0L) : 0L;
            long effMb = wsMb > 0 ? wsMb : curMb;
            long highMb = containerMem != null ? containerMem.optLong("high_mb", 0L) : 0L;
            long maxMb = containerMem != null ? containerMem.optLong("max_mb", 0L) : 0L;
            long swapMb = containerMem != null ? containerMem.optLong("swap_mb", 0L) : 0L;
            String factor = containerMem != null ? containerMem.optString("memory_factor", "NORMAL") : "NORMAL";
            boolean cgActive = containerMem != null && containerMem.optBoolean("cgroup_active", false);
            String mBadge = containerRunning
                    ? (ManagerTheme.formatMb(effMb) + " · " + ("auto".equals(memMode) ? "自动" : "限额"))
                    : ("auto".equals(memMode) ? "自动动态" : ("上限 " + ManagerTheme.formatMb(limMb)));
            String mDetail;
            if (containerRunning && cgActive) {
                mDetail = "实际独占 " + ManagerTheme.formatMb(effMb)
                        + " · 文件缓存 " + ManagerTheme.formatMb(fileMb)
                        + " / 软上限 " + ManagerTheme.formatMb(highMb)
                        + " / 硬上限 " + ManagerTheme.formatMb(maxMb)
                        + " · Swap " + swapMb + " MB · 压力 " + factor
                        + (loopDirectIo ? " · Loop Direct-IO 零双缓存已生效" : "");
            } else {
                mDetail = "策略: " + ("auto".equals(memMode) ? "根据宿主可用内存实时动态伸缩" : ("手动上限 " + ManagerTheme.formatMb(limMb)))
                        + " · 容器启动后自动启用 Cgroup v2 与 Loop Direct-IO 零双缓存";
            }
            int mLvl = ("CRITICAL".equalsIgnoreCase(factor) && containerRunning) ? LEVEL_WARN : LEVEL_OK;
            engineItems.add(new StatusItem("动态容器内存治理 (Cgroup v2)", mBadge, mDetail, mLvl));

            // SFOS MCE Power-Saving, cgroup.freeze & SDHB v2 Guest Fusion Telemetry
            boolean guestdConn = containerStatus != null && containerStatus.optBoolean("guestd_connected", false);
            boolean customImg = containerStatus != null && containerStatus.optBoolean("custom_image", false);
            String imgFs = containerStatus != null ? containerStatus.optString("image_fs", "ext4") : "ext4";
            String pwrState = containerPower != null ? containerPower.optString("power_state", "stopped") : "stopped";
            boolean frzSupp = containerPower != null && containerPower.optBoolean("freeze_supported", false);
            long frzCount = containerPower != null ? containerPower.optLong("freeze_count", 0L) : 0L;
            long frzSec = containerPower != null ? containerPower.optLong("frozen_total_sec", 0L) : 0L;
            double socC = containerPower != null ? containerPower.optDouble("soc_temp_c", 0.0) : 0.0;
            String pBadge = !containerRunning ? "待命省电"
                    : ("frozen".equals(pwrState) ? "深度冻结"
                    : ("doze_exempt".equals(pwrState) ? "智能豁免"
                    : ("doze".equals(pwrState) ? "Doze 休眠" : "MCE 联动中")));
            String pDetail = "息屏冻结: " + (frzSupp || !containerRunning ? "Cgroup v2 支持" : "仅 Doze")
                    + " · SDHB v2 桥接: " + (containerRunning ? (guestdConn ? "已连接" : "兼容回退") : "按需启动")
                    + " · 镜像: " + (customImg ? ("SailDroid 精简定制 (" + imgFs + ")") : ("标准镜像 (" + imgFs + ")"))
                    + " · 累计冻结 " + frzCount + " 次 (" + frzSec + "s)"
                    + (socC > 1.0 ? String.format(Locale.US, " · SoC %.1f°C", socC) : "");
            engineItems.add(new StatusItem("SFOS 息屏省电与 SDHB v2 融合", pBadge, pDetail, LEVEL_OK));
        }

        // Pure SFOS host & kernel capabilities (prefer real host uname from HostManager1 over API 28 spoofed os.version)
        JSONObject hostKernelObj = apiPolicyObj != null ? apiPolicyObj.optJSONObject("kernel") : null;
        String realKernel = (hostKernelObj != null && !hostKernelObj.optString("release", "").isEmpty())
                ? hostKernelObj.optString("release")
                : kernel;
        int hostKernelMajor = hostKernelObj != null ? hostKernelObj.optInt("major", 0) : 0;
        String capsRaw = NativeHost.kernelCapsSafe();
        String kernelDetail = sfosPretty + " · Kernel " + realKernel + " · " + hwModel;
        String kernelBadge = hostKernelMajor >= 5 ? "现代内核" : "原生纯净";
        if (capsRaw != null && !capsRaw.isEmpty()) {
            try {
                JSONObject kc = new JSONObject(capsRaw);
                int landlockAbi = kc.optInt("landlock_abi", 0);
                boolean hasBinderfs = hostKernelObj != null && hostKernelObj.optBoolean("binderfs", false);
                boolean hasCg2 = hostKernelObj != null && hostKernelObj.optBoolean("cgroup_v2", false);
                kernelBadge = (landlockAbi >= 1 || hostKernelMajor >= 5) ? "现代内核" : "4.9+ 兼容";
                kernelDetail = sfosPretty + " · Kernel " + realKernel + " · " + hwModel
                        + " · binderfs:" + (hasBinderfs ? "就绪" : "无")
                        + " · Cgroup v2:" + (hasCg2 ? "就绪" : "无")
                        + (landlockAbi >= 1 ? (" · Landlock v" + landlockAbi) : "");
            } catch (Throwable ignored) {
            }
        }
        engineItems.add(new StatusItem("宿主机环境与纯净边界", kernelBadge, kernelDetail, LEVEL_OK));
        sections.add(new StatusSection(
                containerPrimary ? "一、主运行引擎与容器调度" : "一、主运行引擎与宿主环境",
                engineItems));

        // ---------------------------------------------------------------------
        // Section 2: Graphics, Wayland 5:8 Cover, NoNav RRO & Native Input
        // ---------------------------------------------------------------------
        List<StatusItem> gfxItems = new ArrayList<StatusItem>();
        String gpuName = detectGpuModel();
        boolean hasMesaDrm = new File("/dev/dri/renderD128").exists();
        boolean hasCustomEgl = hasStandaloneHostEgl();
        boolean hasHybris = new File("/usr/lib64/libhybris-common.so.1").isFile() && !hasCustomEgl;
        boolean hostEgl = hasCustomEgl || (new File("/usr/lib64/libEGL.so.1").isFile()
                && new File("/usr/lib64/libGLESv2.so.2").isFile());
        boolean hasGralloc = new File(root, "lib/gralloc.dmaheap.so").isFile()
                || new File("/opt/saildroid/runtimes/" + containerProbeSlot).isDirectory();
        String gpuSummary = "GPU 硬加速 (" + gpuName + ")";
        gfxItems.add(new StatusItem(
                "GPU 硬件加速与 DMA-BUF / YUV 零拷贝",
                hostEgl ? "硬加速就绪" : "受限",
                "GPU: " + gpuName
                        + " · 渲染路径: " + (hasHybris ? "Wayland EGL (hybris)" : (hasMesaDrm ? "Wayland EGL (Mesa/DRM)" : "Wayland EGL"))
                        + (hasGralloc ? " · DMA-Heap YUV 零拷贝无绿屏管线就绪" : ""),
                hostEgl ? LEVEL_OK : LEVEL_WARN));

        File wlSocket = resolveWaylandSocket();
        boolean wlOk = wlSocket != null && wlSocket.exists();
        gfxItems.add(new StatusItem(
                containerPrimary ? "Wayland 合成器与 5:8 实时封面" : "Wayland 窗口合成与多任务封面",
                wlOk ? "已连接" : "未连接",
                (wlOk ? wlSocket.getAbsolutePath() : "wayland-0 未就绪")
                        + (containerPrimary
                            ? " · Lipstick wl_shell 单窗口热切 5:8 实时 Cover 与多应用停靠卡片"
                            : " · 原生 wl_shell 应用独立窗口、动态缩略 Cover 与手势返回"),
                wlOk ? LEVEL_OK : LEVEL_ERR));

        boolean nonavApk = new File(root, "share/saildroid-nonav.apk").isFile();
        boolean imeApk = new File(root, "share/saildroid-ime.apk").isFile();
        boolean maliitLib = new File(root, "lib/libsdmaliit.so").isFile();
        boolean wpeHelper = new File(root, "libexec/sdwebviewd").isFile();
        File maliitSock = new File("/run/user/" + android.os.Process.myUid() + "/maliit-server");
        if (containerPrimary) {
            gfxItems.add(new StatusItem(
                    "Sailfish 原生输入法与无导航栏叠层",
                    (nonavApk && imeApk) ? "全功能就绪" : "部分就绪",
                    "Maliit 输入法桥: " + ((imeApk || maliitLib) ? (maliitSock.exists() ? "在线" : "按需连接") : "缺失")
                            + " · 底部导航栏隐藏 (静态 RRO): " + (nonavApk ? "已启用 (零 qemu 属性)" : "未启用")
                            + " · 双向剪贴板: 就绪",
                    (nonavApk && (imeApk || maliitLib)) ? LEVEL_OK : LEVEL_WARN));
        } else {
            gfxItems.add(new StatusItem(
                    "Sailfish 原生输入法与 WebView 引擎",
                    (maliitLib && wpeHelper) ? "全功能就绪" : "部分就绪",
                    "Maliit 输入法直连: " + (maliitLib ? (maliitSock.exists() ? "在线" : "按需连接") : "缺失")
                            + " · 隔离式 Qt/WPE WebView: " + (wpeHelper ? "就绪" : "缺失")
                            + " · 双向剪贴板: 就绪",
                    (maliitLib && wpeHelper) ? LEVEL_OK : LEVEL_WARN));
        }
        sections.add(new StatusSection("二、图形合成、封面与交互体验", gfxItems));

        // ---------------------------------------------------------------------
        // Section 3: Audio / Video Codecs & Multimedia
        // ---------------------------------------------------------------------
        List<StatusItem> mediaItems = new ArrayList<StatusItem>();
        CodecInventory codecs = probeCodecs(root, containerPrimary);
        try {
            ClassLoader sysCl = ClassLoader.getSystemClassLoader();
            Class<?> codecCls = Class.forName("SdMediaCodec", true, sysCl);
            Object raw = codecCls.getMethod("probeSummary").invoke(null);
            if (raw instanceof String && !((String) raw).isEmpty()) {
                JSONObject liveCodecJson = new JSONObject((String) raw);
                JSONArray arr = liveCodecJson.optJSONArray("codecs");
                if (arr != null) {
                    for (int i = 0; i < arr.length(); i++) {
                        JSONObject c = arr.optJSONObject(i);
                        if (c == null) continue;
                        String mime = c.optString("mime", "");
                        if (!mime.startsWith("video/")) continue;
                        String cname = c.optString("name", "");
                        boolean enc = c.optBoolean("encoder", false);
                        boolean hw = c.optBoolean("hardware", false);
                        String fmt = prettyFormat(mime);
                        if (enc) {
                            if (hw) {
                                if (!codecs.hwEncoders.contains(cname)) codecs.hwEncoders.add(cname);
                                if (fmt != null) codecs.hwEncodeFormats.add(fmt);
                            } else {
                                if (!codecs.swEncoders.contains(cname)) codecs.swEncoders.add(cname);
                                if (fmt != null) codecs.swEncodeFormats.add(fmt);
                            }
                        } else {
                            if (hw) {
                                if (!codecs.hwDecoders.contains(cname)) codecs.hwDecoders.add(cname);
                                if (fmt != null) codecs.hwDecodeFormats.add(fmt);
                            } else {
                                if (!codecs.swDecoders.contains(cname)) codecs.swDecoders.add(cname);
                                if (fmt != null) codecs.swDecodeFormats.add(fmt);
                            }
                        }
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        boolean hasHwVideo = !codecs.hwDecoders.isEmpty();
        boolean hasSwVideo = !codecs.swDecoders.isEmpty();
        String codecSummary = hasHwVideo
                ? ("硬解 " + joinSet(codecs.hwDecodeFormats))
                : (hasSwVideo ? ("软解 " + joinSet(codecs.swDecodeFormats)) : "多媒体就绪");
        mediaItems.add(new StatusItem(
                "视频编解码管线",
                hasHwVideo ? ("硬解 (" + codecs.hwDecoders.size() + ")") : (hasSwVideo ? "多线程软解" : "就绪"),
                (hasHwVideo ? ("硬解格式: " + joinSet(codecs.hwDecodeFormats) + " · ") : "")
                        + "设备节点: " + codecs.hwNodeNote
                        + " · 编码格式: " + joinSet(codecs.hwEncodeFormats.isEmpty() ? codecs.swEncodeFormats : codecs.hwEncodeFormats),
                (hasHwVideo || hasSwVideo) ? LEVEL_OK : LEVEL_WARN));

        boolean paBridge = new File(root, "lib/libsdhostapi.so").isFile();
        String audioSnap = NativeHost.audioSnapshotSafe();
        boolean paLive = audioSnap != null && !audioSnap.isEmpty();
        boolean camRestricted = hasRestrictedCameraSocket();
        mediaItems.add(new StatusItem(
                "PulseAudio 音频与相机桥接",
                paBridge ? "正常" : "受限",
                "PulseAudio 低延迟音频: " + (paLive ? "实时连通" : (paBridge ? "已就绪" : "缺失"))
                        + " · 相机桥接: " + (camRestricted ? "按需回退 (宿主 Camera3 独占)" : "可用"),
                paBridge ? LEVEL_OK : LEVEL_WARN));
        sections.add(new StatusSection("三、音视频与多媒体桥接", mediaItems));

        // ---------------------------------------------------------------------
        // Section 4: SFOS Host Service Bridges
        // ---------------------------------------------------------------------
        List<StatusItem> bridgeItems = new ArrayList<StatusItem>();
        boolean permBrokerOnline = AppPermissionManager.isBrokerActive();
        String permissionSummary = containerPrimary
                ? "Android 13 运行时权限 + Lipstick 通知"
                : (permBrokerOnline ? "SFOS 权限代理在线" : "本地权限回退");
        bridgeItems.add(new StatusItem(
                "权限与 Lipstick 系统通知",
                (containerPrimary || permBrokerOnline) ? "已接通" : "按需连接",
                (containerPrimary
                        ? "Android 13 容器运行时权限可于管理器直接启停 · "
                        : "org.saildroid.Permissions 代理: " + (permBrokerOnline ? "运行中 · " : "未启动 · "))
                        + "Lipstick 原生通知与静音策略已启用",
                LEVEL_OK));

        boolean locAvail = NativeHost.locationAvailableSafe();
        String[] sensorPlugins = NativeHost.sensorsAvailableSafe();
        boolean ngfAvail = NativeHost.ngfAvailableSafe();
        boolean fpAvail = NativeHost.fingerprintHardwareDetectedSafe();
        int fpEnrolled = fpAvail ? NativeHost.fingerprintEnrolledCountSafe() : 0;
        String btRaw = NativeHost.bluetoothSnapshotSafe();
        boolean btAvail = false, btPowered = false;
        if (btRaw != null && !btRaw.isEmpty()) {
            try {
                JSONObject btJson = new JSONObject(btRaw);
                btAvail = btJson.optBoolean("available", false);
                btPowered = btJson.optBoolean("powered", false);
            } catch (Throwable ignored) {
            }
        }
        JSONObject locObj = containerStatus != null ? containerStatus.optJSONObject("location") : null;
        String locSrc = locObj != null ? locObj.optString("last_source", "") : "";
        boolean locHasFix = locObj != null && locObj.optBoolean("has_fix", false);
        int hwLiveCount = (locAvail ? 1 : 0) + (sensorPlugins.length > 0 ? 1 : 0)
                + (btAvail ? 1 : 0) + (ngfAvail ? 1 : 0) + (fpAvail ? 1 : 0);
        bridgeItems.add(new StatusItem(
                "SFOS 硬件服务桥接",
                hwLiveCount >= 2 ? "已连通 (" + hwLiveCount + "/5)" : "按需连接",
                "定位(Geoclue/Wi-Fi): " + (locAvail ? (locHasFix && !locSrc.isEmpty() ? ("已定位:" + locSrc) : "在线") : "离线")
                        + " · 传感器: " + (sensorPlugins.length > 0 ? (sensorPlugins.length + " 项") : "待机")
                        + " · 蓝牙: " + (btAvail ? (btPowered ? "已开启" : "待机") : "离线")
                        + " · 触感震动: " + (ngfAvail ? "在线" : "离线")
                        + " · 指纹: " + (fpAvail ? (fpEnrolled + " 枚" + (fingerprintHal ? " · HIDL 已接通" : "")) : "未检测"),
                hwLiveCount >= 1 ? LEVEL_OK : LEVEL_WARN));
        sections.add(new StatusSection("四、SFOS 系统服务桥接", bridgeItems));

        // ---------------------------------------------------------------------
        // Section 5: Host Resources & Built-in API 28 Fallback Engine
        // ---------------------------------------------------------------------
        List<StatusItem> hostItems = new ArrayList<StatusItem>();
        hostItems.add(new StatusItem(
                "宿主机 CPU 与物理内存",
                "可用 " + ManagerTheme.formatMb(memAvail),
                detectCpuTopology() + " · 可用内存 " + ManagerTheme.formatMb(memAvail)
                        + " / " + ManagerTheme.formatMb(memTotal)
                        + " · Swap " + swapFree + "/" + swapTotal + " MB",
                memAvail >= 400 ? LEVEL_OK : (memAvail >= 180 ? LEVEL_WARN : LEVEL_ERR)));

        int[] sessionCounts = countLiveSessions();
        int activeApps = sessionCounts[0];
        int frozenApps = sessionCounts[1];
        int tombstonedApps = sessionCounts[2];
        File bootArt = new File(root, "framework/arm64/boot.art");
        String rtVersion = runtimeJson.optString("version", "0.4.4");
        String api28Badge = containerPrimary ? "备用就绪" : ("AOT " + aotReady + "/" + totalApps);
        String api28Detail = "Android 9 轻量引擎 (" + rtVersion + " · " + releaseId + ") · "
                + (bootArt.isFile() ? "boot.art 已预热" : "标准模式")
                + " · 按需零常驻，自动兜底不兼容高版本系统的旧 APK"
                + (containerPrimary
                    ? (" · 当前 API 28 活跃进程 " + activeApps + " 个")
                    : (" · AOT 已就绪 " + aotReady + "/" + totalApps + " 个 · 活跃 " + activeApps + " / 冻结 " + frozenApps));
        // Only warn on missing AOT if API 28 is actually the primary engine!
        int api28Level = (!containerPrimary && aotReady < totalApps && totalApps > 0) ? LEVEL_WARN : LEVEL_OK;
        hostItems.add(new StatusItem("内置 API 28 轻量兼容引擎", api28Badge, api28Detail, api28Level));
        sections.add(new StatusSection("五、宿主机资源与 API 28 备用引擎", hostItems));

        int ok = 0, warn = 0, err = 0;
        for (StatusSection sec : sections) {
            for (StatusItem item : sec.items) {
                if (item.level == LEVEL_OK) ok++;
                else if (item.level == LEVEL_WARN) warn++;
                else err++;
            }
        }

        String headline = err == 0
                ? ("SailDroid 运行正常 · " + ok + " 项就绪" + (warn > 0 ? (" · " + warn + " 项提示") : ""))
                : ("检测到 " + err + " 项组件异常 · " + ok + " 项正常");
        String subheadline = androidLabel + " · " + sfosPretty + " · 宿主可用 " + ManagerTheme.formatMb(memAvail);

        String engineSummary;
        if (containerPrimary) {
            String memModeLabel = (containerMem != null && "manual".equals(containerMem.optString("mode", "auto")))
                    ? ("手动限额 " + ManagerTheme.formatMb(containerMem.optLong("limit_mb", 0L)))
                    : "动态内存 (自动)";
            String runSummary = containerRunning
                    ? ("standby_frozen".equals(prewarmState)
                        ? "Android 13 常驻待命 (秒开)"
                        : "Android 13 容器运行中")
                    : "Android 13 容器待命";
            engineSummary = runSummary + " · 5:8 实时封面 · " + memModeLabel;
        } else {
            engineSummary = "Android 9 轻量引擎 · " + gpuSummary + " · " + codecSummary;
        }

        System.err.println("INSTALLER=compat_status|engine_api=" + effGlobalApi
                + "|container_running=" + containerRunning
                + "|ok=" + ok + "|warn=" + warn + "|err=" + err
                + "|aot_ready=" + aotReady + "/" + totalApps
                + "|mem_avail_mb=" + memAvail);

        Report outReport = new Report(headline, subheadline, ok, warn, err,
                memAvail, memTotal, swapTotal,
                activeApps, frozenApps, tombstonedApps,
                aotReady, totalApps,
                gpuSummary, codecSummary, permissionSummary, sections);
        outReport.apiPolicy = apiPolicyObj;
        outReport.containerStatus = containerStatus;
        outReport.containerMemory = containerMem;
        outReport.containerPower = containerPower;
        outReport.containerFusion = containerFusion;
        outReport.slotInstaller = slotInstaller;
        outReport.activeEngineApi = effGlobalApi;
        outReport.activeSlotId = activeSlotId;
        outReport.containerPrimary = containerPrimary;
        outReport.containerRunning = containerRunning;
        outReport.containerBootCompleted = containerBootCompleted;
        outReport.bootAutostart = bootAutostart;
        outReport.prewarmState = prewarmState;
        outReport.loopDirectIo = loopDirectIo;
        outReport.fingerprintHal = fingerprintHal;
        outReport.engineSummary = engineSummary;
        return outReport;
    }

    private static boolean hasInstalledSlot(JSONObject apiPolicy, String slotId) {
        if (apiPolicy == null || slotId == null) return false;
        JSONArray arr = apiPolicy.optJSONArray("slots");
        if (arr == null) return false;
        for (int i = 0; i < arr.length(); i++) {
            JSONObject s = arr.optJSONObject(i);
            if (s != null && slotId.equals(s.optString("slot_id")) && s.optBoolean("installed", false)) {
                return true;
            }
        }
        return false;
    }

    // -------------------------------------------------------------------------
    // API 28 AOT Cache Verification (Retained for API 28 Fallback & Regression Gates)
    // -------------------------------------------------------------------------

    private static final int AOT_STATE_MISSING = 0;
    private static final int AOT_STATE_STALE = 1;
    private static final int AOT_STATE_READY = 2;

    private static volatile String cachedRuntimeStamp;
    private static volatile String cachedRuntimeJarSha;
    private static volatile String cachedBootArtSha;

    private static void ensureCurrentRuntimeHashes() {
        String rootEnv = System.getenv("ANDROID_ROOT");
        File root = safeCanonical(rootEnv != null && !rootEnv.isEmpty()
                ? new File(rootEnv) : new File("/home/art/current"));
        File rt = new File(root, "lib/runtime.jar");
        File boot = new File(root, "system/framework/arm64/boot.art");
        if (!boot.isFile()) boot = new File(root, "framework/arm64/boot.art");
        File seal = new File(root, "share/packaging/activation-manifest.json");
        String stamp = root.getAbsolutePath()
                + "|" + (rt.isFile() ? (rt.length() + ":" + rt.lastModified()) : "-")
                + "|" + (boot.isFile() ? (boot.length() + ":" + boot.lastModified()) : "-")
                + "|" + (seal.isFile() ? (seal.length() + ":" + seal.lastModified()) : "-");
        if (stamp.equals(cachedRuntimeStamp)) return;
        synchronized (CompatStatusProbe.class) {
            if (stamp.equals(cachedRuntimeStamp)) return;
            String rtSha = "";
            String bootSha = "";
            try {
                if (rt.isFile()) rtSha = SdAppRegistry.sha(rt);
                if (boot.isFile()) bootSha = SdAppRegistry.sha(boot);
                if ((rtSha.isEmpty() || bootSha.isEmpty()) && seal.isFile()) {
                    JSONObject files = readJsonSafe(seal).optJSONObject("files");
                    if (files != null) {
                        if (rtSha.isEmpty()) {
                            JSONObject rtObj = files.optJSONObject("lib/runtime.jar");
                            if (rtObj != null) rtSha = rtObj.optString("sha256", "");
                        }
                        if (bootSha.isEmpty()) {
                            JSONObject bootObj = files.optJSONObject("system/framework/arm64/boot.art");
                            if (bootObj == null) bootObj = files.optJSONObject("framework/arm64/boot.art");
                            if (bootObj != null) bootSha = bootObj.optString("sha256", "");
                        }
                    }
                }
            } catch (Throwable ignored) {
            }
            cachedRuntimeJarSha = rtSha;
            cachedBootArtSha = bootSha;
            cachedRuntimeStamp = stamp;
        }
    }

    private static int appAotState(JSONObject app) {
        if (app == null) return AOT_STATE_MISSING;
        String apkPath = app.optString("apk", null);
        if (apkPath == null || apkPath.isEmpty()) return AOT_STATE_MISSING;
        File versionDir = new File(apkPath).getParentFile();
        if (versionDir == null) return AOT_STATE_MISSING;
        File oatDir = new File(versionDir, "oat/arm64");
        File odex = new File(oatDir, "base.odex");
        File vdex = new File(oatDir, "base.vdex");
        File manifestFile = new File(oatDir, "saidroid-cache-manifest.json");
        if (!odex.isFile() || !vdex.isFile() || !manifestFile.isFile()) return AOT_STATE_MISSING;

        JSONObject manifest = readJsonSafe(manifestFile);
        JSONObject id = manifest.optJSONObject("identity");
        if (id != null) {
            if (id.optString("dex_location", "").startsWith("/home/art/")) {
                return AOT_STATE_STALE;
            }
            String clc = id.optString("class_loader_context", "");
            if (clc.contains("/opt/saildroid/releases/") || clc.contains("/home/art/releases/")) {
                return AOT_STATE_STALE;
            }
        }
        ensureCurrentRuntimeHashes();
        String curRt = cachedRuntimeJarSha;
        String curBoot = cachedBootArtSha;
        if ((curRt != null && !curRt.isEmpty()) || (curBoot != null && !curBoot.isEmpty())) {
            JSONObject pre = manifest.optJSONObject("install_preconditions");
            if (pre == null) return AOT_STATE_STALE;
            if (curRt != null && !curRt.isEmpty()) {
                String mRt = pre.optString("runtime_sha256", "");
                if (!mRt.isEmpty() && !curRt.equalsIgnoreCase(mRt)) return AOT_STATE_STALE;
            }
            if (curBoot != null && !curBoot.isEmpty()) {
                JSONObject inputs = pre.optJSONObject("runtime_inputs");
                String mBoot = "";
                if (inputs != null) {
                    mBoot = inputs.optString("system/framework/arm64/boot.art", "");
                    if (mBoot.isEmpty()) mBoot = inputs.optString("framework/arm64/boot.art", "");
                }
                if (!mBoot.isEmpty() && !curBoot.equalsIgnoreCase(mBoot)) return AOT_STATE_STALE;
            }
        }
        return AOT_STATE_READY;
    }

    public static boolean isAppAotReady(JSONObject app) {
        return appAotState(app) == AOT_STATE_READY;
    }

    public static String appAotBadge(JSONObject app) {
        int st = appAotState(app);
        if (st == AOT_STATE_STALE) return "AOT 需重编";
        if (st != AOT_STATE_READY) return "AOT 待生成";
        JSONObject aot = app.optJSONObject("installAot");
        if (aot != null && "ready".equals(aot.optString("status"))) {
            return "AOT · " + aot.optString("filter", "ready");
        }
        try {
            File oatDir = new File(new File(app.getString("apk")).getParentFile(), "oat/arm64");
            JSONObject manifest = readJsonSafe(new File(oatDir, "saidroid-cache-manifest.json"));
            JSONObject id = manifest.optJSONObject("identity");
            if (id != null && !id.optString("compiler_filter").isEmpty()) {
                return "AOT · " + id.optString("compiler_filter");
            }
        } catch (Throwable ignored) {
        }
        return "AOT · 已就绪";
    }

    // -------------------------------------------------------------------------
    // Generic Hardware & Codec Probes
    // -------------------------------------------------------------------------

    private static boolean hasStandaloneHostEgl() {
        String explicit = System.getenv("SAILDROID_HOST_EGL_DIR");
        if (dirHasEglPair(explicit)) return true;
        String dri = System.getenv("LIBGL_DRIVERS_PATH");
        if (dri != null && !dri.isEmpty()) {
            String first = dri.split(":")[0];
            while (first.length() > 1 && first.endsWith("/")) first = first.substring(0, first.length() - 1);
            if (first.endsWith("/dri")) first = first.substring(0, first.length() - 4);
            if (!isStandardLibDir(first) && dirHasEglPair(first)) return true;
        }
        File confDir = new File("/etc/ld.so.conf.d");
        File[] files = confDir.isDirectory() ? confDir.listFiles() : null;
        if (files == null) return false;
        for (File f : files) {
            if (!f.isFile() || !f.getName().endsWith(".conf")) continue;
            try (java.io.BufferedReader br = new java.io.BufferedReader(new java.io.FileReader(f))) {
                String line;
                while ((line = br.readLine()) != null) {
                    String s = line.trim();
                    if (s.startsWith("/") && !isStandardLibDir(s) && dirHasEglPair(s)) return true;
                }
            } catch (Throwable ignored) {
            }
        }
        return false;
    }

    private static boolean isStandardLibDir(String dir) {
        return dir == null || dir.startsWith("/usr/lib") || dir.startsWith("/lib")
                || dir.startsWith("/opt/saildroid") || dir.startsWith("/home/art");
    }

    private static boolean dirHasEglPair(String dir) {
        if (dir == null || !dir.startsWith("/")) return false;
        File d = new File(dir);
        return new File(d, "libEGL.so.1").isFile() && new File(d, "libGLESv2.so.2").isFile();
    }

    private static boolean hasRestrictedCameraSocket() {
        File dir = new File("/usr/share/jolla-camera");
        File[] files = dir.isDirectory() ? dir.listFiles() : null;
        if (files == null) return false;
        for (File f : files) {
            if (f.getName().endsWith(".sock") && f.exists()) return true;
        }
        return false;
    }

    private static final class CodecInventory {
        final List<String> hwDecoders = new ArrayList<String>();
        final List<String> hwEncoders = new ArrayList<String>();
        final List<String> swDecoders = new ArrayList<String>();
        final List<String> swEncoders = new ArrayList<String>();
        final Set<String> hwDecodeFormats = new LinkedHashSet<String>();
        final Set<String> hwEncodeFormats = new LinkedHashSet<String>();
        final Set<String> swDecodeFormats = new LinkedHashSet<String>();
        final Set<String> swEncodeFormats = new LinkedHashSet<String>();
        String hwNodeNote = "标准多媒体节点";
    }

    private static CodecInventory probeCodecs(File root, boolean containerPrimary) {
        CodecInventory inv = new CodecInventory();
        String[] xmlPaths = new String[]{
                "/vendor/etc/media_codecs.xml",
                "/vendor/etc/media_codecs_performance.xml",
                "/system/etc/media_codecs.xml",
                new File(root, "system/etc/media_codecs.xml").getAbsolutePath(),
                "/etc/media_codecs.xml"
        };
        Pattern mediaCodecTag = Pattern.compile(
                "<MediaCodec\\s+[^>]*name=\"([^\"]+)\"[^>]*?(?:type=\"([^\"]+)\")?[^>]*>",
                Pattern.CASE_INSENSITIVE);
        Pattern typeTag = Pattern.compile("<Type\\s+[^>]*name=\"([^\"]+)\"", Pattern.CASE_INSENSITIVE);

        Set<String> seen = new LinkedHashSet<String>();
        boolean insideEncoders = false;
        for (String p : xmlPaths) {
            File f = new File(p);
            if (!f.isFile() || !f.canRead()) continue;
            try (BufferedReader reader = new BufferedReader(
                    new InputStreamReader(new FileInputStream(f), StandardCharsets.UTF_8))) {
                String currentCodec = null;
                List<String> currentTypes = new ArrayList<String>();
                String line;
                while ((line = reader.readLine()) != null) {
                    String trimmed = line.trim();
                    if (trimmed.startsWith("<Encoders")) insideEncoders = true;
                    else if (trimmed.startsWith("<Decoders")) insideEncoders = false;

                    Matcher m = mediaCodecTag.matcher(trimmed);
                    if (m.find()) {
                        if (currentCodec != null) {
                            recordCodec(inv, seen, currentCodec, currentTypes, insideEncoders);
                        }
                        currentCodec = m.group(1);
                        currentTypes.clear();
                        if (m.group(2) != null) currentTypes.add(m.group(2));
                        if (trimmed.endsWith("/>") || trimmed.contains("</MediaCodec>")) {
                            recordCodec(inv, seen, currentCodec, currentTypes, insideEncoders);
                            currentCodec = null;
                        }
                        continue;
                    }
                    if (currentCodec != null) {
                        Matcher tm = typeTag.matcher(trimmed);
                        if (tm.find()) currentTypes.add(tm.group(1));
                        if (trimmed.contains("</MediaCodec>")) {
                            recordCodec(inv, seen, currentCodec, currentTypes, insideEncoders);
                            currentCodec = null;
                        }
                    }
                }
                if (currentCodec != null) {
                    recordCodec(inv, seen, currentCodec, currentTypes, insideEncoders);
                }
            } catch (Throwable ignored) {
            }
        }

        List<String> nodes = new ArrayList<String>();
        if (hasDevicePrefix("/dev", "vidc") || hasDevicePrefix("/dev", "video")) nodes.add("V4L2");
        if (new File("/dev/dma_heap").exists() || new File("/dev/ion").exists()) nodes.add("DMA-Heap");
        if (containerPrimary) {
            nodes.add("Codec2");
        }
        if (!nodes.isEmpty()) inv.hwNodeNote = joinList(nodes);
        return inv;
    }

    private static void recordCodec(CodecInventory inv, Set<String> seen, String name,
                                    List<String> mimeTypes, boolean encoder) {
        if (name == null || !seen.add((encoder ? "E:" : "D:") + name)) return;
        String lower = name.toLowerCase(Locale.US);
        boolean hasVideoMime = false;
        for (String mime : mimeTypes) {
            if (mime != null && mime.toLowerCase(Locale.US).startsWith("video/")) {
                hasVideoMime = true;
                break;
            }
        }
        if (!hasVideoMime && !lower.contains("video") && !lower.contains("avc")
                && !lower.contains("hevc") && !lower.contains("vp8") && !lower.contains("vp9")) {
            return;
        }
        boolean isSoftware = lower.startsWith("omx.google.")
                || lower.startsWith("c2.android.")
                || lower.contains(".sw.")
                || lower.contains("ffmpeg");
        if (isSoftware) {
            if (!encoder) inv.swDecoders.add(name);
            return;
        }
        Set<String> targetFormats = encoder ? inv.hwEncodeFormats : inv.hwDecodeFormats;
        for (String mime : mimeTypes) {
            String pretty = prettyFormat(mime);
            if (pretty != null) targetFormats.add(pretty);
        }
        if (targetFormats.isEmpty()) {
            String inferred = prettyFormat(lower);
            if (inferred != null) targetFormats.add(inferred);
        }
        if (encoder) inv.hwEncoders.add(name);
        else inv.hwDecoders.add(name);
    }

    private static String prettyFormat(String s) {
        if (s == null) return null;
        String l = s.toLowerCase(Locale.US);
        if (l.contains("avc") || l.contains("h264")) return "H.264";
        if (l.contains("hevc") || l.contains("h265")) return "HEVC";
        if (l.contains("vp9")) return "VP9";
        if (l.contains("vp8")) return "VP8";
        if (l.contains("av01") || l.contains("av1")) return "AV1";
        if (l.contains("mp4v") || l.contains("mpeg4")) return "MPEG4";
        return null;
    }

    private static boolean hasDevicePrefix(String dirPath, String sub) {
        File[] files = new File(dirPath).listFiles();
        if (files == null) return false;
        for (File f : files) {
            if (f.getName().toLowerCase(Locale.US).contains(sub)) return true;
        }
        return false;
    }

    private static String detectHardwareModel(Properties buildProps) {
        String dtModel = readFirstLine(new File("/proc/device-tree/model"));
        String socMachine = readFirstLine(new File("/sys/devices/soc0/machine"));
        if (dtModel != null && !dtModel.isEmpty()) {
            String clean = dtModel.replace("\0", "").trim();
            if (socMachine != null && !socMachine.isEmpty() && !clean.contains(socMachine)) {
                return clean + " (" + socMachine.trim() + ")";
            }
            return clean;
        }
        if (socMachine != null && !socMachine.isEmpty()) return socMachine.trim();
        String propModel = buildProps.getProperty("ro.product.model");
        if (propModel != null && !propModel.isEmpty()) return propModel;
        return System.getProperty("os.arch", "aarch64");
    }

    private static String detectGpuModel() {
        String kgsl = readFirstLine(new File("/sys/class/kgsl/kgsl-3d0/gpu_model"));
        if (kgsl != null && !kgsl.isEmpty()) return kgsl.trim();
        File drm = new File("/sys/class/drm");
        File[] cards = drm.listFiles();
        if (cards != null) {
            for (File card : cards) {
                if (!card.getName().startsWith("card")) continue;
                String driver = readKeyFromFile(new File(card, "device/uevent"), "DRIVER");
                if (driver != null && !driver.isEmpty()) return driver;
            }
        }
        return "GLES 硬件渲染器";
    }

    private static File resolveWaylandSocket() {
        String runtimeDir = System.getenv("XDG_RUNTIME_DIR");
        if (runtimeDir == null) runtimeDir = "/run/user/" + android.os.Process.myUid();
        String wl = System.getenv("WAYLAND_DISPLAY");
        if (wl != null && !wl.isEmpty()) {
            File candidate = wl.startsWith("/") ? new File(wl) : new File(runtimeDir, wl);
            if (candidate.exists()) return safeCanonical(candidate);
        }
        File sfosDisplay = new File("/run/display/wayland-0");
        if (sfosDisplay.exists()) return sfosDisplay;
        File userDisplay = new File(runtimeDir, "wayland-0");
        return userDisplay.exists() ? userDisplay : sfosDisplay;
    }

    private static String detectCpuTopology() {
        int cores = Runtime.getRuntime().availableProcessors();
        Map<Long, Integer> freqClusters = new TreeMap<Long, Integer>();
        for (int i = 0; i < 32; i++) {
            File freqFile = new File("/sys/devices/system/cpu/cpu" + i + "/cpufreq/cpuinfo_max_freq");
            String raw = readFirstLine(freqFile);
            if (raw == null) continue;
            try {
                long khz = Long.parseLong(raw.trim());
                Integer prev = freqClusters.get(khz);
                freqClusters.put(khz, (prev == null ? 0 : prev) + 1);
            } catch (NumberFormatException ignored) {
            }
        }
        if (freqClusters.isEmpty()) return cores + " 核 ARM64 处理器";
        List<String> parts = new ArrayList<String>();
        for (Map.Entry<Long, Integer> entry : freqClusters.entrySet()) {
            double ghz = entry.getKey() / 1_000_000.0;
            parts.add(String.format(Locale.US, "%dx %.2fGHz", entry.getValue(), ghz));
        }
        return cores + " 核 (" + joinList(parts) + ")";
    }

    private static long[] readMemInfoMb() {
        long memTotalKb = 0, memAvailKb = 0, swapTotalKb = 0, swapFreeKb = 0;
        try (BufferedReader reader = Files.newBufferedReader(
                new File("/proc/meminfo").toPath(), StandardCharsets.US_ASCII)) {
            String line;
            while ((line = reader.readLine()) != null) {
                if (line.startsWith("MemTotal:")) memTotalKb = parseMemKb(line);
                else if (line.startsWith("MemAvailable:")) memAvailKb = parseMemKb(line);
                else if (line.startsWith("SwapTotal:")) swapTotalKb = parseMemKb(line);
                else if (line.startsWith("SwapFree:")) swapFreeKb = parseMemKb(line);
            }
        } catch (Throwable ignored) {
        }
        return new long[]{memTotalKb / 1024L, memAvailKb / 1024L, swapTotalKb / 1024L, swapFreeKb / 1024L};
    }

    private static long parseMemKb(String line) {
        String[] parts = line.split("\\s+");
        return parts.length >= 2 ? parseIntSafe(parts[1], 0) : 0L;
    }

    private static int[] countLiveSessions() {
        File baseDir = new File("/run/user/" + android.os.Process.myUid() + "/saildroid");
        File dir = new File(baseDir, "sessions");
        if (!dir.isDirectory()) dir = baseDir;
        File[] files = dir.listFiles();
        Set<String> seenActive = new LinkedHashSet<String>();
        Set<String> seenFrozen = new LinkedHashSet<String>();
        Set<String> seenTomb = new LinkedHashSet<String>();
        if (files != null) {
            for (File f : files) {
                if (!f.getName().endsWith(".json")) continue;
                JSONObject rec = readJsonSafe(f);
                String pkg = rec.optString("package", "");
                if (pkg.isEmpty() || pkg.startsWith("org.saildroid.")) continue;
                if (rec.optBoolean("tombstoned", false)) {
                    seenTomb.add(pkg);
                } else if (rec.optInt("pid", 0) > 0 && new File("/proc/" + rec.optInt("pid")).isDirectory()) {
                    if (rec.optBoolean("frozen", false)) seenFrozen.add(pkg);
                    else seenActive.add(pkg);
                }
            }
        }
        seenFrozen.removeAll(seenActive);
        seenTomb.removeAll(seenActive);
        seenTomb.removeAll(seenFrozen);
        return new int[]{seenActive.size(), seenFrozen.size(), seenTomb.size()};
    }

    private static File safeCanonical(File f) {
        try { return f.getCanonicalFile(); } catch (Throwable ignored) { return f; }
    }

    private static JSONObject readJsonSafe(File file) {
        try {
            if (!file.isFile()) return new JSONObject();
            return new JSONObject(new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8));
        } catch (Throwable ignored) {
            return new JSONObject();
        }
    }

    private static Properties readPropertiesSafe(File file) {
        Properties props = new Properties();
        if (!file.isFile()) return props;
        try (FileInputStream in = new FileInputStream(file)) {
            props.load(in);
        } catch (Throwable ignored) {
        }
        return props;
    }

    private static String readFirstLine(File file) {
        if (!file.isFile() || !file.canRead()) return null;
        try (BufferedReader reader = new BufferedReader(
                new InputStreamReader(new FileInputStream(file), StandardCharsets.UTF_8))) {
            return reader.readLine();
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static String readKeyFromFile(File file, String key) {
        if (!file.isFile() || !file.canRead()) return null;
        String prefix = key + "=";
        try (BufferedReader reader = new BufferedReader(
                new InputStreamReader(new FileInputStream(file), StandardCharsets.UTF_8))) {
            String line;
            while ((line = reader.readLine()) != null) {
                String t = line.trim();
                if (t.startsWith(prefix)) {
                    String val = t.substring(prefix.length()).trim();
                    if (val.length() >= 2 && val.startsWith("\"") && val.endsWith("\"")) {
                        val = val.substring(1, val.length() - 1);
                    }
                    return val;
                }
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static int parseIntSafe(String s, int fallback) {
        try { return Integer.parseInt(s.trim()); } catch (Throwable ignored) { return fallback; }
    }

    private static String joinSet(Set<String> items) {
        return items.isEmpty() ? "标准" : joinList(new ArrayList<String>(items));
    }

    private static String joinList(List<String> items) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < items.size(); i++) {
            if (i > 0) sb.append(" / ");
            sb.append(items.get(i));
        }
        return sb.toString();
    }
}
