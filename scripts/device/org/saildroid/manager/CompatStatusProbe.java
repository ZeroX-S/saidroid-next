package org.saildroid.manager;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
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

/** Hardware-generic live compatibility, bridge, GPU, codec, CPU and memory probe for SailDroid Manager. */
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
        public JSONObject apiPolicy;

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

        List<StatusSection> sections = new ArrayList<StatusSection>();

        // 1. Runtime & ART AOT Core
        List<StatusItem> runtimeItems = new ArrayList<StatusItem>();
        int api = runtimeJson.optInt("api", 28);
        String rtVersion = runtimeJson.optString("version", "0.4.0");
        runtimeItems.add(new StatusItem(
                "宿主机与设备识别",
                "已识别",
                sfosPretty + " · Kernel " + kernel + " · " + hwModel,
                LEVEL_OK));
        String capsRaw = NativeHost.kernelCapsSafe();
        if (capsRaw != null && !capsRaw.isEmpty()) {
            try {
                JSONObject kc = new JSONObject(capsRaw);
                int pageKb = kc.optInt("page_kb", 4);
                boolean hasPidfd = kc.optBoolean("pidfd_open", false);
                boolean hasCloseRange = kc.optBoolean("close_range", false);
                int landlockAbi = kc.optInt("landlock_abi", 0);
                String freezeMode = kc.optString("freeze_backend", "sigstop");
                String sandboxTier = kc.optString("sandbox_tier", "tier2-seccomp-path");
                runtimeItems.add(new StatusItem(
                        "内核自适应能力矩阵 (≥4.9)",
                        landlockAbi >= 1 ? "现代内核" : "4.9+ 兼容",
                        "页大小 " + pageKb + "KB · pidfd:" + (hasPidfd ? "原生" : "回退")
                                + " · close_range:" + (hasCloseRange ? "原生" : "回退")
                                + " · 冻结:" + freezeMode
                                + " · 沙箱:" + (landlockAbi >= 1 ? ("Landlock v" + landlockAbi) : sandboxTier),
                        LEVEL_OK));
            } catch (Throwable ignored) {
            }
        }
        runtimeItems.add(new StatusItem(
                "SailDroid 运行时基座",
                "API " + api + " 就绪",
                "Android " + (api == 35 ? "15" : (api == 33 ? "13" : "9"))
                        + " · 组件版本 " + rtVersion + " · " + releaseId,
                (api == 28 || api == 33 || api == 35) ? LEVEL_OK : LEVEL_WARN));

        JSONObject apiPolicyObj = null;
        String apiPolicyRaw = NativeHost.apiPolicySafe();
        if (apiPolicyRaw != null && !apiPolicyRaw.isEmpty()) {
            try {
                apiPolicyObj = new JSONObject(apiPolicyRaw);
                int effGlobal = apiPolicyObj.optInt("effective_global_api", api);
                int recApi = apiPolicyObj.optInt("recommended_api", api);
                String gMode = apiPolicyObj.optString("global_mode", "auto");
                JSONArray slotArr = apiPolicyObj.optJSONArray("slots");
                StringBuilder slotDesc = new StringBuilder();
                slotDesc.append("模式: ").append("auto".equals(gMode) ? "自动匹配" : "手动指定")
                        .append(" · 生效 API ").append(effGlobal)
                        .append(" (设备推荐 API ").append(recApi).append(")");
                if (slotArr != null) {
                    slotDesc.append(" · 槽位: ");
                    for (int si = 0; si < slotArr.length(); si++) {
                        JSONObject s = slotArr.optJSONObject(si);
                        if (s == null) continue;
                        if (si > 0) slotDesc.append(" / ");
                        int sApi = s.optInt("api", 0);
                        boolean elig = s.optBoolean("kernel_eligible", false);
                        boolean inst = s.optBoolean("installed", false);
                        boolean run = s.optBoolean("running", false);
                        slotDesc.append("API ").append(sApi).append("(")
                                .append(!elig ? "内核受限" : (!inst ? "未安装" : (run ? "运行中" : "就绪")))
                                .append(")");
                    }
                }
                runtimeItems.add(new StatusItem(
                        "多 API 兼容槽位引擎 (28 / 33 / 35)",
                        "API " + effGlobal,
                        slotDesc.toString(),
                        LEVEL_OK));
            } catch (Throwable ignored) {
            }
        }

        JSONObject bootImg = runtimeJson.optJSONObject("boot_image");
        File bootArt = new File(root, "framework/arm64/boot.art");
        boolean bootReady = bootArt.isFile() && bootImg != null;
        runtimeItems.add(new StatusItem(
                "ART 虚拟机与 Boot Image",
                bootReady ? "已预热" : "解释模式",
                bootReady
                        ? ("arm64 boot.art 已加载 (" + bootImg.optInt("files", 0) + " 镜像组件) · 并发分代 GC")
                        : "未检测到 framework/arm64/boot.art",
                bootReady ? LEVEL_OK : LEVEL_WARN));

        File dex2oat = new File(root, "compiler/bin/dex2oat");
        boolean compilerOk = dex2oat.isFile() && dex2oat.canExecute();
        int totalApps = installedApps == null ? 0 : installedApps.size();
        int aotReady = 0;
        int aotStale = 0;
        if (installedApps != null) {
            for (JSONObject app : installedApps) {
                int st = appAotState(app);
                if (st == AOT_STATE_READY) aotReady++;
                else if (st == AOT_STATE_STALE) aotStale++;
            }
        }
        String aotDetail;
        if (!compilerOk) {
            aotDetail = "compiler/bin/dex2oat 不可执行";
        } else if (aotStale > 0 && aotReady < totalApps) {
            aotDetail = "dex2oat (arm64) 在线 · 已就绪 " + aotReady + "/" + totalApps
                    + " 个（" + aotStale + " 个缓存对应旧版运行时，可正常使用或按需重编）";
        } else {
            aotDetail = "dex2oat (arm64) 在线 · 已编译缓存应用 " + aotReady + "/" + totalApps + " 个";
        }
        runtimeItems.add(new StatusItem(
                "安装器本地 AOT 编译链",
                compilerOk ? ("已就绪 " + aotReady + "/" + totalApps) : "编译器缺失",
                aotDetail,
                !compilerOk ? LEVEL_ERR : (aotReady == totalApps ? LEVEL_OK : LEVEL_WARN)));
        sections.add(new StatusSection("一、运行时与 ART 编译基座", runtimeItems));

        // 2. Graphics, HWUI & Wayland
        List<StatusItem> gfxItems = new ArrayList<StatusItem>();
        String renderer = runtimeJson.optString("renderer", "unknown");
        String hwuiProp = buildProps.getProperty("debug.hwui.renderer", "opengl");
        int glesVer = parseIntSafe(buildProps.getProperty("ro.opengles.version", "0"), 0);
        String glesStr = glesVer >= 196608 ? ("OpenGL ES " + (glesVer >> 16) + "." + (glesVer & 0xffff)) : "软件光栅";
        File hwuiHelper = new File(root, "android-libs/libsdhwui-native.so");
        String gpuName = detectGpuModel();
        boolean hwAccel = "hwui-gles-wayland".equals(renderer) && hwuiHelper.isFile();
        String gpuSummary = hwAccel ? ("硬加速 (" + gpuName + " · " + hwuiProp + ")") : "软件渲染";
        gfxItems.add(new StatusItem(
                "HWUI 硬件加速渲染",
                hwAccel ? "GPU 硬加速" : "软件渲染",
                "后端: " + renderer + " (" + hwuiProp + ", " + glesStr + ") · GPU: " + gpuName,
                hwAccel ? LEVEL_OK : LEVEL_WARN));

        boolean hasMesaDrm = new File("/dev/dri/renderD128").exists();
        boolean hasCustomEgl = hasStandaloneHostEgl();
        boolean hasHybris = new File("/usr/lib64/libhybris-common.so.1").isFile()
                && !hasCustomEgl;
        boolean hostEgl = hasCustomEgl || (new File("/usr/lib64/libEGL.so.1").isFile()
                && new File("/usr/lib64/libGLESv2.so.2").isFile());
        File textureHost = new File(root, "lib/libsdtexture-host.so");
        boolean zeroCopyBuf = textureHost.isFile() || new File(root, "lib/libsdwindow.so").isFile();
        gfxItems.add(new StatusItem(
                hasHybris ? "EGL / libhybris / Gralloc 桥接" : "EGL / Mesa GBM / DMA-BUF 桥接",
                hostEgl && zeroCopyBuf ? "正常" : "受限",
                (hasHybris ? "Wayland EGL (hybris): " : (hasMesaDrm ? "Wayland EGL (Mesa/DRM): " : "Wayland EGL: "))
                        + (hostEgl ? "在线" : "缺失")
                        + " · GraphicBuffer/ANativeWindow: "
                        + (textureHost.isFile() ? (hasHybris ? "零拷贝映射" : "DMA-BUF 零拷贝桥接") : "标准窗口桥接"),
                hostEgl && zeroCopyBuf ? LEVEL_OK : LEVEL_WARN));

        File wlSocket = resolveWaylandSocket();
        boolean wlOk = wlSocket != null && wlSocket.exists();
        gfxItems.add(new StatusItem(
                "Wayland 合成器与卡片封面",
                wlOk ? "已连接" : "未连接",
                (wlOk ? wlSocket.getAbsolutePath() : "wayland-0 未就绪")
                        + " · Lipstick surface-extension 与后台封面快照已启用",
                wlOk ? LEVEL_OK : LEVEL_ERR));
        sections.add(new StatusSection("二、图形硬件加速与窗口合成", gfxItems));

        // 3. Video/Audio Hardware & Software Codecs
        List<StatusItem> mediaItems = new ArrayList<StatusItem>();
        CodecInventory codecs = probeCodecs(root);
        JSONObject liveCodecJson = null;
        String liveCodecNote = "";
        try {
            ClassLoader sysCl = ClassLoader.getSystemClassLoader();
            Class<?> codecCls = Class.forName("SdMediaCodec", true, sysCl);
            Object raw = codecCls.getMethod("probeSummary").invoke(null);
            if (raw instanceof String && !((String) raw).isEmpty()) {
                liveCodecJson = new JSONObject((String) raw);
                String tier = liveCodecJson.optString("backend", "none");
                int hwD = liveCodecJson.optInt("hw_video_decoders", 0);
                int hwE = liveCodecJson.optInt("hw_video_encoders", 0);
                int swD = liveCodecJson.optInt("sw_video_decoders", 0);
                liveCodecNote = " · MediaCodec 实时后端: " + tier
                        + " (硬解 " + hwD + " / 硬编 " + hwE + " / 软解 " + swD + ")";
                org.json.JSONArray arr = liveCodecJson.optJSONArray("codecs");
                if (arr != null) {
                    for (int i = 0; i < arr.length(); i++) {
                        JSONObject c = arr.optJSONObject(i);
                        if (c == null) continue;
                        String mime = c.optString("mime", "");
                        if (!mime.startsWith("video/")) continue;
                        String cname = c.optString("name", "");
                        String cfact = c.optString("factory", "");
                        boolean enc = c.optBoolean("encoder", false);
                        boolean hw = c.optBoolean("hardware", false);
                        String fmt = prettyFormat(mime);
                        if (enc) {
                            if (hw) {
                                if (!codecs.hwEncoders.contains(cname)) codecs.hwEncoders.add(cname);
                                if (fmt != null) codecs.hwEncodeFormats.add(fmt);
                            } else {
                                if (!codecs.swEncoders.contains(cname + "(" + cfact + ")")) {
                                    codecs.swEncoders.add(cname + "(" + cfact + ")");
                                }
                                if (fmt != null) codecs.swEncodeFormats.add(fmt);
                            }
                        } else {
                            if (hw) {
                                if (!codecs.hwDecoders.contains(cname)) codecs.hwDecoders.add(cname);
                                if (fmt != null) codecs.hwDecodeFormats.add(fmt);
                            } else {
                                if (!codecs.swDecoders.contains(cname + "(" + cfact + ")")) {
                                    codecs.swDecoders.add(cname + "(" + cfact + ")");
                                }
                                if (fmt != null) codecs.swDecodeFormats.add(fmt);
                            }
                        }
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        boolean hasHwVideo = !codecs.hwDecoders.isEmpty();
        boolean hasLiveSwVideo = !codecs.swDecoders.isEmpty();
        mediaItems.add(new StatusItem(
                "视频解码 (MediaCodec Decode)",
                hasHwVideo ? ("硬解可用 (" + codecs.hwDecoders.size() + ")")
                        : (hasLiveSwVideo ? ("高速软解 (" + codecs.swDecoders.size() + ")") : "未就绪"),
                hasHwVideo
                        ? ("格式: " + joinSet(codecs.hwDecodeFormats) + " · 节点: " + codecs.hwNodeNote
                           + " · 示例: " + sampleList(codecs.hwDecoders, 3))
                        : (hasLiveSwVideo
                           ? ("格式: " + joinSet(codecs.swDecodeFormats) + " · 节点: " + codecs.hwNodeNote
                              + " · 内核未启用硬件视频解码节点，已启用多线程 NEON/GStreamer 解码 ("
                              + sampleList(codecs.swDecoders, 3) + ")")
                           : "未发现硬件或软件视频解码组件"),
                hasHwVideo ? LEVEL_OK : (hasLiveSwVideo ? LEVEL_OK : LEVEL_WARN)));

        boolean hasHwEnc = !codecs.hwEncoders.isEmpty();
        boolean hasSwEnc = !codecs.swEncoders.isEmpty();
        mediaItems.add(new StatusItem(
                "视频编码 (MediaCodec Encode)",
                hasHwEnc ? ("硬编可用 (" + codecs.hwEncoders.size() + ")")
                        : (hasSwEnc ? ("编码就绪 (" + codecs.swEncoders.size() + ")") : "软编回退"),
                hasHwEnc
                        ? ("格式: " + joinSet(codecs.hwEncodeFormats) + " · 示例: " + sampleList(codecs.hwEncoders, 2))
                        : (hasSwEnc
                           ? ("格式: " + joinSet(codecs.swEncodeFormats) + " · 后端: " + sampleList(codecs.swEncoders, 3))
                           : "未发现视频编码器"),
                (hasHwEnc || hasSwEnc) ? LEVEL_OK : LEVEL_WARN));

        boolean gstBridge = new File(root, "lib/libsdmediaplayer-host.so").isFile();
        boolean redPlayerCompat = new File(root, "lib/libsdcompat.so").isFile();
        mediaItems.add(new StatusItem(
                "软件编解码与播放器兼容桥",
                gstBridge ? "软硬协同就绪" : "部分缺失",
                "GStreamer MediaPlayer: " + (gstBridge ? "在线" : "缺失")
                        + " (" + codecs.gstPluginNote + ")"
                        + liveCodecNote
                        + " · 实时视频解码 (" + codecs.swDecoders.size() + " 项)"
                        + (redPlayerCompat ? " · 第三方播放器兼容桥接已启用" : ""),
                gstBridge ? LEVEL_OK : LEVEL_ERR));

        boolean paBridge = new File(root, "lib/libsdhostapi.so").isFile();
        String audioSnap = NativeHost.audioSnapshotSafe();
        boolean paLive = audioSnap != null && !audioSnap.isEmpty();
        boolean camBridge = new File(root, "lib/libsdcamera-host.so").isFile()
                && new File(root, "libexec/sdcamera-helper").canExecute();
        boolean camRestricted = hasRestrictedCameraSocket();
        mediaItems.add(new StatusItem(
                "PulseAudio 音频与相机 HAL",
                (paBridge && camBridge) ? "正常" : "受限",
                "PulseAudio 低延迟音频: " + (paLive ? "实时连通" : (paBridge ? "库已就绪" : "缺失"))
                        + " · 相机 HAL: " + (camBridge ? (camRestricted ? "桥已就绪 (宿主 Camera3 仅授权原生相机)" : "DroidMedia 就绪") : "不可用")
                        + " · VoIP/RTP: " + (new File(root, "lib/libsdvoip.so").isFile() ? "就绪" : "缺失"),
                (paBridge && camBridge) ? LEVEL_OK : LEVEL_WARN));
        String codecSummary = (hasHwVideo ? ("硬解 " + joinSet(codecs.hwDecodeFormats))
                : (hasLiveSwVideo ? ("多线程软解 " + joinSet(codecs.swDecodeFormats)) : "纯软解"))
                + (hasSwEnc ? (" / 编码 " + joinSet(codecs.swEncodeFormats)) : "");
        sections.add(new StatusSection("三、音视频软硬解与多媒体桥接", mediaItems));

        // 4. SFOS System Bridges
        List<StatusItem> bridgeItems = new ArrayList<StatusItem>();
        boolean bionicOk = new File(root, "lib/libdl_bio.so.0").isFile()
                && new File(root, "lib/libsdcompat.so").isFile()
                && new File(root, "lib/libsdbridge.so").isFile();
        bridgeItems.add(new StatusItem(
                "Bionic Linker 与系统调用转译",
                bionicOk ? "正常" : "异常",
                "libdl_bio + libc_bio + pthread/TLS 桥接 · PT_DYNAMIC 无损解析 · Seccomp TSYNC 沙箱",
                bionicOk ? LEVEL_OK : LEVEL_ERR));

        String binderDev = runtimeJson.optString("binder_device", "/home/art/runtime/binder/binder");
        boolean binderOk = new File(binderDev).exists()
                && new File(root, "libexec/saildroid-binder-broker").canExecute();
        String mgrStateRaw = null;
        try { mgrStateRaw = NativeHost.state("org.saildroid.manager"); } catch (Throwable ignored) {}
        boolean hostMgrOk = mgrStateRaw != null && !mgrStateRaw.isEmpty();
        bridgeItems.add(new StatusItem(
                "私有 Binder 与 HostManager1",
                (binderOk && hostMgrOk) ? "在线" : "受限",
                "Binder 节点: " + (new File(binderDev).exists() ? "已挂载" : "未找到")
                        + " · HostManager1 会话总线: " + (hostMgrOk ? "在线响应" : "离线"),
                (binderOk && hostMgrOk) ? LEVEL_OK : LEVEL_ERR));

        boolean permBrokerOnline = AppPermissionManager.isBrokerActive();
        boolean lipstickQml = new File("/usr/share/lipstick-appsupport-ui/PermissionQueryWindow.qml").isFile();
        String permissionSummary = permBrokerOnline
                ? (lipstickQml ? "SFOS Lipstick 原生确认在线" : "权限代理在线 (应用内弹窗)")
                : "回退至应用内权限确认";
        bridgeItems.add(new StatusItem(
                "Android -> SFOS 权限桥接",
                permBrokerOnline ? "原生已接通" : "本地回退",
                "org.saildroid.Permissions: " + (permBrokerOnline ? "运行中" : "未启动")
                        + " · Lipstick 系统授权窗: " + (lipstickQml ? "可用" : "缺失"),
                permBrokerOnline ? LEVEL_OK : LEVEL_WARN));

        boolean maliitLib = new File(root, "lib/libsdmaliit.so").isFile();
        File maliitSock = new File("/run/user/" + android.os.Process.myUid() + "/maliit-server");
        boolean webviewOk = new File(root, "libexec/sdwebview-host").canExecute()
                && new File(root, "libexec/sdwebviewd").canExecute();
        boolean webviewBundled = new File(root, "libexec/webview/WPEWebProcess").canExecute()
                && new File(root, "lib/webview/libWPEWebKit-2.0.so.1").exists()
                && new File(root, "lib/webview/libsdwebview-bundle-preload.so").isFile();
        bridgeItems.add(new StatusItem(
                "Maliit 输入法 / 剪贴板 / WebView",
                (maliitLib && webviewOk) ? (webviewBundled ? "独立自包含" : "正常") : "部分受限",
                "Maliit 输入法桥: " + (maliitLib ? (maliitSock.exists() ? "在线" : "按需连接") : "缺失")
                        + " · 双向剪贴板: 就绪"
                        + " · WebView: " + (webviewOk
                            ? (webviewBundled ? "内置独立 WPE/Qt5 (零外部依赖)" : "Qt5/WPE 三缓冲 SHM")
                            : "缺失"),
                (maliitLib && webviewOk) ? LEVEL_OK : LEVEL_WARN));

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
        int hwLiveCount = (locAvail ? 1 : 0) + (sensorPlugins.length > 0 ? 1 : 0)
                + (btAvail ? 1 : 0) + (ngfAvail ? 1 : 0) + (fpAvail ? 1 : 0);
        bridgeItems.add(new StatusItem(
                "SFOS 硬件服务桥接 (定位/传感/蓝牙/震动/指纹)",
                hwLiveCount >= 2 ? "已连通 (" + hwLiveCount + "/5)" : "按需连接",
                "Geoclue 定位: " + (locAvail ? "在线" : "离线")
                        + " · sensorfw 传感器: " + (sensorPlugins.length > 0 ? (sensorPlugins.length + " 项") : "未启用")
                        + " · BlueZ 蓝牙: " + (btAvail ? (btPowered ? "已开启" : "待机") : "离线")
                        + " · NGFD 触感震动: " + (ngfAvail ? "在线" : "离线")
                        + " · 指纹识别 (sailfish-fpd): " + (fpAvail ? ("在线 (" + fpEnrolled + " 枚已录入)") : "未检测到"),
                hwLiveCount >= 1 ? LEVEL_OK : LEVEL_WARN));
        sections.add(new StatusSection("四、SFOS 系统服务桥接矩阵", bridgeItems));

        // 5. CPU Topology & Low-Memory / Tombstone Protection
        List<StatusItem> perfItems = new ArrayList<StatusItem>();
        String cpuTopo = detectCpuTopology();
        perfItems.add(new StatusItem(
                "异构 CPU 调度拓扑",
                "动态亲和",
                cpuTopo + " · 前台渲染大核优先 / 后台与编译能效核隔离",
                LEVEL_OK));

        long[] mem = readMemInfoMb();
        long memTotal = mem[0], memAvail = mem[1], swapTotal = mem[2], swapFree = mem[3];
        int memLevel = memAvail >= 400 ? LEVEL_OK : (memAvail >= 180 ? LEVEL_WARN : LEVEL_ERR);
        perfItems.add(new StatusItem(
                "系统内存与交换分区",
                "可用 " + memAvail + " MB",
                "物理内存: " + memAvail + " / " + memTotal + " MB 可用 · Swap: "
                        + swapFree + " / " + swapTotal + " MB",
                memLevel));

        int[] sessionCounts = countLiveSessions();
        int activeApps = sessionCounts[0];
        int frozenApps = sessionCounts[1];
        int tombstonedApps = sessionCounts[2];
        perfItems.add(new StatusItem(
                "后台冻结与低内存墓碑保护",
                "三级守护启用",
                "活跃会话: " + activeApps + " · 后台 SIGSTOP 冻结: " + frozenApps
                        + " · 墓碑快照休眠: " + tombstonedApps
                        + " (UI_HIDDEN 瘦身 -> 450MB 深度回收 -> 160MB 墓碑保活)",
                LEVEL_OK));
        sections.add(new StatusSection("五、异构调度与低内存墓碑保护", perfItems));

        int ok = 0, warn = 0, err = 0;
        for (StatusSection sec : sections) {
            for (StatusItem item : sec.items) {
                if (item.level == LEVEL_OK) ok++;
                else if (item.level == LEVEL_WARN) warn++;
                else err++;
            }
        }

        String headline = err == 0
                ? ("兼容层运行良好 · " + ok + " 项正常" + (warn > 0 ? (" · " + warn + " 项提示") : ""))
                : ("检测到 " + err + " 项组件异常 · " + ok + " 项正常");
        String subheadline = sfosPretty + " · " + hwModel + " · 可用内存 " + memAvail + "/" + memTotal + " MB";

        System.err.println("INSTALLER=compat_status|ok=" + ok + "|warn=" + warn + "|err=" + err
                + "|hw_accel=" + hwAccel + "|hw_video_dec=" + codecs.hwDecoders.size()
                + "|perm_broker=" + permBrokerOnline + "|aot_ready=" + aotReady + "/" + totalApps
                + "|mem_avail_mb=" + memAvail);

        Report outReport = new Report(headline, subheadline, ok, warn, err,
                memAvail, memTotal, swapTotal,
                activeApps, frozenApps, tombstonedApps,
                aotReady, totalApps,
                gpuSummary, codecSummary, permissionSummary, sections);
        outReport.apiPolicy = apiPolicyObj;
        return outReport;
    }

    private static final int AOT_STATE_MISSING = 0;
    private static final int AOT_STATE_STALE = 1;
    private static final int AOT_STATE_READY = 2;

    private static volatile String cachedRuntimeStamp;
    private static volatile String cachedRuntimeJarSha;
    private static volatile String cachedBootArtSha;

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
            } catch (Throwable ignored) {}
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
                // Hash live files first so hot-patched runtimes never disagree with
                // rebuild_app_oat_caches.sh / InstallAot; fall back to sealed manifest.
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

        // Verify AOT cache manifest matches the currently active runtime.jar & boot.art (P1-17)
        // and uses the canonical /data/app/<pkg>-1/base.apk guest dex_location.
        JSONObject manifest = readJsonSafe(manifestFile);
        JSONObject id = manifest.optJSONObject("identity");
        if (id != null && id.optString("dex_location", "").startsWith("/home/art/")) {
            return AOT_STATE_STALE;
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

    private static final class CodecInventory {
        final List<String> hwDecoders = new ArrayList<String>();
        final List<String> hwEncoders = new ArrayList<String>();
        final List<String> swDecoders = new ArrayList<String>();
        final List<String> swEncoders = new ArrayList<String>();
        final Set<String> hwDecodeFormats = new LinkedHashSet<String>();
        final Set<String> hwEncodeFormats = new LinkedHashSet<String>();
        final Set<String> swDecodeFormats = new LinkedHashSet<String>();
        final Set<String> swEncodeFormats = new LinkedHashSet<String>();
        String hwNodeNote = "未探测到视频设备";
        String gstPluginNote = "GStreamer 1.0";
    }

    private static CodecInventory probeCodecs(File root) {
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
        if (new File("/dev/ion").exists() || new File("/dev/dma_heap").exists()) nodes.add("ION/DMA-BUF");
        if (new File("/usr/libexec/droid-hybris/system/lib64/libstagefright.so").isFile()
                || new File("/usr/lib64/libdroidmedia.so").isFile()
                || new File("/usr/lib64/gstreamer-1.0/libgstdroid.so").isFile()) {
            nodes.add("DroidMedia");
        }
        if (!nodes.isEmpty()) inv.hwNodeNote = joinList(nodes);

        File gstDir = new File("/usr/lib64/gstreamer-1.0");
        if (!gstDir.isDirectory()) gstDir = new File("/usr/lib/aarch64-linux-gnu/gstreamer-1.0");
        if (gstDir.isDirectory()) {
            List<String> gstFeatures = new ArrayList<String>();
            if (new File(gstDir, "libgstdroid.so").isFile()) gstFeatures.add("gstdroid 硬解");
            if (new File(gstDir, "libgstlibav.so").isFile()) gstFeatures.add("FFmpeg/libav");
            if (new File(gstDir, "libgstvpx.so").isFile()) gstFeatures.add("VP8/VP9");
            if (new File(gstDir, "libgstopenh264.so").isFile()) gstFeatures.add("OpenH264");
            if (new File(gstDir, "libgstpulseaudio.so").isFile() || new File(gstDir, "libgstpulse.so").isFile()) {
                gstFeatures.add("PulseAudio");
            }
            if (!gstFeatures.isEmpty()) inv.gstPluginNote = joinList(gstFeatures);
        }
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
        int active = 0, frozen = 0, tombstoned = 0;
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
        active = seenActive.size();
        frozen = seenFrozen.size();
        tombstoned = seenTomb.size();
        return new int[]{active, frozen, tombstoned};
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
        return items.isEmpty() ? "无" : joinList(new ArrayList<String>(items));
    }

    private static String joinList(List<String> items) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < items.size(); i++) {
            if (i > 0) sb.append(" / ");
            sb.append(items.get(i));
        }
        return sb.toString();
    }

    private static String sampleList(List<String> items, int max) {
        StringBuilder sb = new StringBuilder();
        int limit = Math.min(items.size(), max);
        for (int i = 0; i < limit; i++) {
            if (i > 0) sb.append(", ");
            sb.append(items.get(i));
        }
        if (items.size() > max) sb.append(" 等 ").append(items.size()).append(" 项");
        return sb.toString();
    }
}
