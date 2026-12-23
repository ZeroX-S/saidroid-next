# SailDroid 借鉴 Droidloom 演进开发计划（0.4.4 → 0.4.5 / 0.5.0）

> [!NOTE]
> **基线与约束**：基于 `codex/saidroid-s4-next` 当前基线（`fd3ac91` / `0.4.4-80`，71/71 容器测试套件通过）。所有改动必须坚持 SailDroid 独立 ART 路线，满足四大硬约束：
> 1. **向下兼容 Linux ≥ 4.9（如 Pixel 3a XL `bonito` / Sailfish OS 5.3）与 libhybris/Mesa Zink 双图形栈**；新能力在旧内核/无硬件设备上必须平滑降级，零崩溃。
> 2. **默认零额外常驻开销**：诊断采样与可选同步路径默认关闭或按需激活，不增加应用冷启与后台 PSS。
> 3. **全自包含打包**：不引入外部第三方 RPM 依赖，保持 `saildroid-runtime` 单包洁净安装。
> 4. **安全边界不退化**：延续 `HostManager1` 调用方 PID/焦点校验、路径沙箱与无特权默认运行模型。

---

## 一、总体架构与六大工作流映射

借鉴 Droidloom 的六项高价值能力并非另起炉灶，而是精准嵌入 SailDroid 现有控制面、图形面与硬件桥接层：

```mermaid
flowchart LR
    subgraph Host["Sailfish OS 宿主层"]
        Lipstick["Lipstick Wayland / wl_data_device"]
        FPD["sailfish-fpd (org.sailfishos.fingerprint1)"]
        HM["saildroid-host (HostManager1 D-Bus)"]
        CLI["saildroidctl (统一运维/诊断 CLI)"]
    end

    subgraph Runtime["SailDroid 应用运行时 (独立 ART / API 28)"]
        Clip["W1: 多格式剪贴板\nsdclipboard.c + SdClipboard + SdClipboardProvider"]
        Bio["W2: 指纹生物识别桥\nhost-hardware-bridges.cpp + SdFingerprintService"]
        Timing["W3: 无锁帧阶段计时器\nsdwindow.c + SdDisplayFrames"]
        Frame["W4: 帧授权状态机 + WebView P1b DMA-BUF\nsdwindow.c + sdwlproxy.c + sdwebviewd.cpp"]
    end

    subgraph Gov["W5: 契约与回归门禁"]
        Contracts["docs/contracts/*-v1.md"]
        Tests["tools/run-tests.py (71+ 套件)"]
    end

    Lipstick <--> Clip
    Lipstick <--> Frame
    FPD <--> Bio
    HM <--> Clip
    HM <--> CLI
    Timing --> CLI
    Contracts -.约束与断言.-> Tests
```

---

## 二、分阶段里程碑规划

| 阶段 | 目标版本 | 包含工作流 | 核心产出 | 预估工作量 |
|---|---|---|---|---|
| **Phase 1：高频体验补齐与性能可观测性** | `0.4.5-alpha` | **W1** 多格式剪贴板<br>**W2** 指纹生物识别桥<br>**W3** 无锁帧阶段计时器 | QQ/微信直接粘贴 SFOS 截图；原生指纹解锁；无干扰量化定位 QQ 989 ms 长帧瓶颈 | 2–3 周 |
| **Phase 2：图形零回读与宿主时钟帧授权** | `0.4.5-beta` | **W4a** 宿主时钟 Frame Grant 状态机<br>**W4b** WebView P1b DMA-BUF / `wl_subsurface` 零回读 | 空闲/Cover 态零无效唤醒；WebView 消除 `glReadPixels` 回读，滚动稳定 60 fps | 2–3 周 |
| **Phase 3：契约治理、统一 CLI 与高内核沙箱增强** | `0.5.0` | **W5** 跨进程契约文档与协议门禁<br>**W6** `saildroidctl` 统一 CLI（含预置分辨率启动与排障包） | 6 条跨进程边界契约化；单一运维/诊断入口；高内核设备可选 Namespace + `binderfs` 增强 | 2 周 |

---

## 三、各工作流详细设计

### W1：多格式双向剪贴板（图片 + 文件 URI）

**目标**：打通 Wayland 宿主与 Android 应用之间的图片（PNG/JPEG/WebP）和文件（`text/uri-list`）双向复制粘贴，使 Sailfish 截图与本地图片可直接粘贴到微信、QQ、小红书等应用。

- **涉及文件**
  - 原生 Wayland 侧：[sdclipboard.c](../native/window/sdclipboard.c)、[sdclipboard.h](../native/window/sdclipboard.h)
  - 宿主会话回退侧：[host-manager.cpp](../native/host/host-manager.cpp)（`SessionClipboard` / `HostManager1`）、[host-api.cpp](../native/host/host-api.cpp)、[HostApi.java](../scripts/device/org/saildroid/host/HostApi.java)
  - Java 服务与 URI 暴露侧：[SdClipboard.java](../scripts/device/SdClipboard.java)、新增 `scripts/device/SdClipboardProvider.java`（仿照 [SdDocumentsProvider.java](../scripts/device/SdDocumentsProvider.java) 的规范路径校验与只读句柄隔离）
- **核心设计**
  1. **Wayland Offer 扩展**：在 `struct clip_offer` 中新增 `has_image_png`、`has_image_jpeg`、`has_image_webp`、`image_mime[64]`，按优先级 `image/png > image/jpeg > image/webp` 同步拉取宿主二进制载荷（单张上限可配置，默认 **16 MiB**，文本仍保持 1 MiB）。
  2. **多格式联合读取**：仿照 Droidloom 的多格式策略，当宿主同时提供文本/HTML 与图片（或 `text/uri-list`）时，一次性在单个剪贴板世代（`seq`）中构建多 `ClipData.Item` 或带完整 `mimeTypes` 数组的 `ClipData`，避免二次读取竞态。
  3. **安全临时句柄暴露（`SdClipboardProvider`）**：
     - 接收到的宿主图片落盘至 `XDG_RUNTIME_DIR/saildroid/clip/<token>.<ext>`（权限 `0600`），滚动保留最近 4 条并自动淘汰旧文件。
     - `SdClipboardProvider`（authority：`org.saildroid.clipboard`）只允许通过不可猜测的 `UUID` token 打开只读 `ParcelFileDescriptor`，并在 `getPrimaryClip()` 时自动授予目标包一次性 `FLAG_GRANT_READ_URI_PERMISSION`。
     - 复用 `host-manager.cpp` 现有的 `caller_package_for_pid(..., &can_read_clipboard)` 焦点门禁，禁止后台应用窃取宿主剪贴板图片。
  4. **Android → 宿主反向导出**：当 Android 应用调用 `setPrimaryClip` 写入图片 `content://` URI 时，通过 `ContentResolver.openInputStream` 读取受限字节流，在 `sdclipboard.c` 的 `wl_data_source` 中同时注册原始图片 MIME（如 `image/png`）与自定义自环标记 `application/x-saildroid-clip;`。
  5. **无窗口回退通道（`HostManager1`）**：新增 `ClipboardPutMedia(seq, pkg, mime, fd)` / `ClipboardGetMedia() -> (seq, mime, fd)`（经 D-Bus Unix FD 传递 `memfd` 或只读临时文件 FD，避免大图片塞进 D-Bus 字符串）。
- **验证与测试**
  - 新增/扩展 [check-clipboard.py](../scripts/device/tests/check-clipboard.py)：覆盖文本+图片混合、16 MiB 超限拦截、后台进程读取拒绝、自环回声抑制、过期 token 404/SecurityException。
  - 真机验收：Sailfish 系统截屏 → 复制图片 → QQ/微信聊天输入框粘贴发送；微信内复制图片 → 粘贴到 Sailfish 原生应用。

---

### W2：宿主指纹生物识别桥接（`sailfish-fpd` → Android Fingerprint / Biometric）

**目标**：替换 [SdServices.java](../scripts/device/SdServices.java#L94) 中始终返回 `false` 的 `fingerprint` stub，让 Sailfish 带指纹硬件的机型支持 Android 应用原生指纹解锁与身份确认。

- **涉及文件**
  - 原生硬件桥：[host-hardware-bridges.cpp](../native/host/host-hardware-bridges.cpp)（复用已有持久化 `g_system_bus` 与 `bus_has_any_or_activatable`）、[HostApi.java](../scripts/device/org/saildroid/host/HostApi.java)
  - Java 系统服务：新增 `scripts/device/SdFingerprintService.java`、接入 [SdServices.java](../scripts/device/SdServices.java) 与 [SdAppPermissions.java](../scripts/device/SdAppPermissions.java)（校验 `USE_FINGERPRINT` / `USE_BIOMETRIC` 权限）
  - 状态探测：[CompatStatusProbe.java](../scripts/device/org/saildroid/manager/CompatStatusProbe.java)
- **核心设计**
  1. **硬件与服务自动探测**：启动时探测系统总线 `org.sailfishos.fingerprint1`（对象路径 `/org/sailfishos/fingerprint1`）。若服务不存在或未录入指纹（`GetAll` 返回空列表），`isHardwareDetected()` / `hasEnrolledFingerprints()` 平滑返回 `false`，与现行行为完全兼容。
  2. **认证状态机桥接**：
     - 映射 `IFingerprintService.authenticate(token, sessionId, userId, receiver, flags, opPackageName)` → 调用 `sailfish-fpd` 的 `Identify()`，订阅 `Identified`、`VerificationFailed`、`AcquisitionInfo`、`ErrorInfo`、`StateChanged` 信号，并回传给 `IFingerprintServiceReceiver`（`onAuthenticationSucceeded` / `onAuthenticationFailed` / `onAcquired` / `onError`）。
     - 支持 `cancelAuthentication` → 立即调用 `Abort()` 并注销信号订阅；窗口切后台或应用冻结时强制中止活跃识别会话，防止后台静默占锁指纹传感器。
  3. **Keystore 绑定与安全边界**：
     - 先行支持标准非加密/应用级指纹解锁及软件 `CryptoObject` 回调；针对 [sdkeystore-jni.cpp](../native/keystore/prod/sdkeystore-jni.cpp) 中要求 `USER_AUTHENTICATED` 的密钥，明确标注设备未提供 Android Gatekeeper/TEE 硬件 HAT（HardwareAuthToken），避免伪造强安全等级，仅在用户授权策略内放行常规应用认证。
     - 遵循 Sailfish 权限管理体系，在安装器权限页增加“生物识别”单应用开关。
- **验证与测试**
  - 新增 `scripts/device/tests/check-fingerprint-bridge.py`：使用隔离 `dbus-daemon` 模拟 `org.sailfishos.fingerprint1`，验证识别成功、失败重试、主动取消、切后台自动 `Abort()`、无服务降级五大场景。
  - 真机验收：在带指纹设备的 Sailfish OS 上验证指纹探测状态展示（`CompatStatusProbe`）与密码管理/IM 应用指纹解锁；在无指纹设备/模拟器上确认 0 异常回退。

---

### W3：轻量化无锁帧阶段计时器（`SdFrameTiming`）

**目标**：借鉴 Droidloom 的 `DroidloomTiming`（有界非阻塞队列 + 后台刷盘线程），升级现有 `SAILDROID_GPU_TIMING` 零散日志，为解决 [S4-OPEN-ISSUES.md](../docs/S4-OPEN-ISSUES.md#L50-L54) 中 QQ 989 ms 长帧间隔与小红书冷启动首帧问题提供低开销、端到端的阶段归因能力。

- **涉及文件**
  - 原生窗口与渲染埋点：[sdwindow.c](../native/window/sdwindow.c)（替换/扩展现有 `gpu_clock_event`）、新增 `native/window/sdtiming.c` / `native/window/sdtiming.h`、[runtime-egl-host.c](../native/compat/runtime-egl-host.c)（`eglSwapBuffers` 起止点）
  - Java 调度埋点：[SdDisplayFrames.java](../scripts/device/SdDisplayFrames.java)、[SdWindowHost.java](../scripts/device/SdWindowHost.java)
  - 控制与分析工具：[sdruntime-control.c](../native/launcher/sdruntime-control.c)（支持运行期热开关 `timing on|off|dump`）、新增 `scripts/perf/analyze-frame-timing.py`
- **核心设计**
  1. **零锁固定环形缓冲**：在 `sdtiming.c` 实现 4096 槽固定结构体（64B 缓存行对齐）的无锁 SPSC/MPSC 环形队列；默认关闭（仅一次 `atomic_load_relaxed` 分支），开启时单次采样耗时 < 80 ns，不调用 `malloc`、不持互斥锁、不阻塞 UI/Wayland 线程；队列满时原子递增 `dropped` 计数直接丢弃，绝不背压渲染线程。
  2. **全链路 7 个核心时间点（单调时钟 `CLOCK_MONOTONIC`）**：
     - `T0_INPUT_RECV`：Wayland 触摸/按键事件到达 `sdwindow.c`
     - `T1_VSYNC_GRANT`：宿主 `wl_surface_frame` 回调触发 `SdDisplayFrames.onFrame`
     - `T2_UI_DISPATCH`：主线程 `Choreographer.dispatchVsync` 开始执行（`T2 - T1` 直接暴露主线程排队/就绪等待！）
     - `T3_DRAW_END`：主线程遍历绘制完成（`T3 - T2` 直接区分主线程逻辑/布局耗时）
     - `T4_SWAP_BEGIN` / `T5_SWAP_END`：`eglSwapBuffers` 起止（定位 GPU 排队与驱动阻塞）
     - `T6_WL_COMMIT`：`wl_surface_commit` 提交完成
  3. **后台异步汇总与离线分析**：后台低优先级线程每 1 秒或在 `dump` 命令时批量写出紧凑 JSONL/二进制采样到 `XDG_RUNTIME_DIR/saildroid/timing-<pkg>.jsonl`，配套 `analyze-frame-timing.py` 输出各阶段 `p50 / p95 / p99 / max`、掉帧率及慢帧自动切片。
- **验证与测试**
  - 新增 `native/window/tests/check-timing-ring.py`：并发压力测试（验证零死锁、有界丢包计数正确、关闭态零内存分配）。
  - 真机验收：对 QQ 打开已读会话场景跑 8 轮受控采样，验证计时开启前后帧率/TTFF 偏差 < 1%，并输出 `T1→T2` 与 `T2→T3` 阶段分解数据。

---

### W4：宿主时钟 Frame Grant 状态机与 WebView P1b 零回读

本工作流拆分为两个可独立合入的子阶段：

#### W4a：严格宿主时钟驱动的 Frame Grant 状态机
- **背景与现状**：[sdwindow.c](../native/window/sdwindow.c#L4443-L4507) 中存在 `48 ms` 超时重置 `frame_callback` 与 `synthetic_frame_source` 合成节拍逻辑；Cover 状态与静止界面下仍有优化空间。
- **涉及文件**：[sdwindow.c](../native/window/sdwindow.c)、[sdwlproxy.c](../native/window/sdwlproxy.c)、[SdDisplayFrames.java](../scripts/device/SdDisplayFrames.java)
- **核心设计**
  1. **显式帧授权状态机**：定义 `IDLE → ARMED → GRANTED → QUIESCED` 四个状态：
     - 仅当存在未消费的 `requestFrame()` 且窗口处于可见前台时，才向 Lipstick 申请一次 `wl_surface_frame`（`ARMED`）；
     - 回调返回即转为 `GRANTED` 并只向 Java 派发一次 `onFrame`，若该帧内无新绘制请求则立刻回落 `IDLE`，**空闲态实现真正的 0 Hz Wayland 帧请求**；
     - 切入后台、息屏（MCE `display_status_ind`）或进入静态 Cover 态后立即进入 `QUIESCED`，取消在途回调并禁用合成兜底定时器，恢复前台时才按需重武装。
  2. **显式同步（Explicit Sync）探测接入**：在支持 `wp_linux_drm_syncobj_manager_v1` 的 Mesa 新内核设备上（[sdwlproxy.c](../native/window/sdwlproxy.c#L174) 已包含其线协议描述），将 buffer 释放与提交绑定至显式 timeline syncobj，减少驱动层隐式同步导致的帧抖动；在旧内核/libhybris 上无缝保持原有 `wl_buffer.release` 路径。

#### W4b：WebView P1b DMA-BUF / `wl_subsurface` 零回读管线
- **背景与现状**：[sdwebviewd.cpp](../native/webview/qt-helper/sdwebviewd.cpp#L228-L234) 已经完成了 `eglExportDMABUFImageQueryMESA` / `eglExportDMABUFImageMESA` / `eglCreateImageKHR` 探测（`dmabuf-ready-shm3`），但实际传帧仍停留在 `fbo->bind()` → `glReadPixels` → 3 槽 SHM 拷贝。
- **涉及文件**：[sdwebviewd.cpp](../native/webview/qt-helper/sdwebviewd.cpp)、[sdwlproxy.c](../native/window/sdwlproxy.c)、[sdwindow.c](../native/window/sdwindow.c)、[SdWebEngine.java](../scripts/device/SdWebEngine.java)
- **核心设计**
  1. **两条零回读路径按硬件能力自动优选**：
     - **路径 A（Mesa / 支持 `EGL_MESA_image_dma_buf_export` 与 `zwp_linux_dmabuf_v1`）**：`sdwebviewd` 渲染完离屏 FBO 后，直接导出 FBO 纹理的 DMA-BUF FD + modifier/stride/offset，通过控制 Unix socket `SCM_RIGHTS` 传给主进程 `sdwindow.c`，经 `zwp_linux_dmabuf_v1` 创建 `wl_buffer` 并挂载到对应 WebView 几何矩形的 `wl_subsurface`（同时保留 `shm3` 在截屏/Cover 快照或导出失败时的按需回退）。
     - **路径 B（libhybris / 无 `eglExportDMABUFImageMESA` 机型）**：让 `sdwebviewd` 作为独立 Wayland 客户端直连本进程内嵌的 [`sdwlproxy.c`](../native/window/sdwlproxy.c) Unix socket（借助 `sdwlproxy` 现成的 `android_wlegl` 零拷贝转发与 `depth 1` subsurface 压平机制），由 Qt/WPE 直接渲染到 `sdwlproxy` 分配的 `wl_subsurface`，彻底绕开 FBO `glReadPixels` 回读与 CPU 搬运。
  2. **叠加层裁剪与 Z 序兜底**：当 Android 侧检测到 WebView 上方覆盖半透明浮层/Dialog 时，自动平滑切换至 `shm3` 软件合成模式以保证 Z 序正确，关闭浮层后切回零回读直出。
  3. **多实例网络进程共享**：在同一应用内多个 `WebView` 间复用单一 `sdwebviewd` 守护与 `WPENetworkProcess`，降低多标签页面内存占用。
- **验证与测试**
  - 扩展 `native/webview/qt-helper/` 下的 `boundary-probe-device.py` 与 `verification-probe-device.py`，增加 DMA-BUF / `sdwlproxy` 传输模式断言与异常回退 `shm3` 自动化校验。
  - 真机验收：微信公众号/小程序长页面全屏滚动达到 **55–60 fps**，CPU 占用较 `shm3` 基线下降 ≥ 40%，且 Cover 快照与弹窗遮挡 Z 序正确。

---

### W5：版本化跨进程契约文档与协议自动化门禁

**目标**：借鉴 Droidloom `docs/contracts/*-v1.md` 与 `protocol/` 的治理方式，将 SailDroid 现有的多通道跨进程协议显式契约化，消除隐式耦合与越权风险。

- **新增文档（`docs/contracts/`）**
  1. `docs/contracts/sdwlproxy-v1.md`：规范 `SDWL` 握手魔数、版本、最大 FD/消息上限、client-0 角色拦截与 subsurface 压平语义。
  2. `docs/contracts/host-manager-dbus-v1.md`：规范 `org.saildroid.HostManager1` 接口签名、调用方 PID/包名校验不变量、焦点访问策略（剪贴板/外部 Intent）与 `StateChanged` 信号语义。
  3. `docs/contracts/binder-broker-v1.md`：规范私有 Binder 服务注册、调用方身份校验、`oneway` 同步语义与防重放/防伪造边界。
  4. `docs/contracts/webview-bridge-v1.md`：规范 `sdwebviewd` 协议版本、SHM3/DMA-BUF/subsurface 降级状态机、安全边界与进程回收策略。
  5. `docs/contracts/ime-maliit-v1.md`：规范 [sdmaliit.c](../native/ime/sdmaliit.c) 与 `SdInputMethods` 的 `generation` 防串扰、有界文本长度、禁止向非聚焦/跨任务窗口回传 `surrounding` 文本。
  6. `docs/contracts/clipboard-v2.md`：规范多格式 MIME 优先级、16 MiB 载荷限制、一次性 token 生命周期与自环抑制规则。
- **门禁绑定**：在 [tools/run-tests.py](../tools/run-tests.py) 中维护契约索引校验（每份契约文档必须关联至少一个可执行 `check-*.py` 回归套件），同时在 `sdmaliit.c` 补齐文本长度上限与活跃窗口归属校验。

---

### W6：统一运维与排障 CLI（`saildroidctl`）及高内核可选隔离增强

**目标**：借鉴 `droidloomctl` 的体验设计，收敛分散在 [sdtool.py](../scripts/sdtool.py)、[sd.sh](../scripts/sd.sh) 与 `InstallAotCli` 的运维命令，并增加高内核设备的平滑增强通道。

- **涉及文件**
  - 新增 `scripts/cli/saildroidctl`（轻量无三方依赖 Python3 脚本，安装至 `/home/art/bin/saildroidctl`），保留现有 `saildroid-open` 与 `sdtool.py` 向后兼容别名。
  - 启动参数透传：[host-entry.cpp](../native/host/host-entry.cpp)、[host-manager.cpp](../native/host/host-manager.cpp)、[sdwindow.c](../native/window/sdwindow.c)
  - 打包清单：[saildroid-setup.py](../scripts/packaging/saildroid-setup.py)
- **核心子命令设计**
  - `saildroidctl status [--json]`：聚合展示 `HostManager1` 状态、Zygote 预热、内核能力矩阵（M0）、运行中应用 PID/内存/冻结状态、权限 Broker 与指纹/图形后端。
  - `saildroidctl launch <pkg> [--resolution WxH] [--dpi D] [--timing]`：启动前直接向目标实例注入初始几何与 DPI（借鉴 `droidloomctl launch --resolution`，规避启动后二次 resize 闪烁，方便平板/外接屏/调试场景）。
  - `saildroidctl gpu`：一键诊断 libhybris / Mesa Zink / EGL / Vulkan WSI / `gst-droid` / WebView 传输模式（`dmabuf`/`subsurface`/`shm3`）。
  - `saildroidctl aot <pkg|--all> [--check-stale]`：调用 `InstallAotCli` 与现有 boot.art/AOT hash 校验，支持批量重编。
  - `saildroidctl timing <pkg> [on|off|dump] [--analyze]`：联动 W3 无锁计时器实时开关并直接输出分位报告。
  - `saildroidctl freeze|thaw|trim <pkg>`：主动触发 `HostManager1` 冻结、解冻与内存瘦身，便于复现与压测。
  - `saildroidctl diag-bundle [-o path.tar.gz]`：一键脱敏打包系统环境、`status`、最近崩溃符号化堆栈与帧计时摘要，极大降低社区提 Issue 门槛。
- **高内核可选增强（预研并渐进开启）**
  - 依托现有 [kernel-caps.hpp](../native/host/kernel-caps.hpp) 运行期探测：在支持 unprivileged user namespace + `binderfs` 的 Linux ≥ 5.15 Sailfish 机型上，提供实验性 `--opt-in` 开关，为应用提供独立 mount 视图（将宿主 `Downloads/Pictures/Documents/Music/Movies` 按只读/可控策略 bind mount 映射，替代部分拦截重写开销）与隔离 `binderfs`；Linux 4.9–5.14 保持现行 Tier 1/2 沙箱与私有 Binder Broker 零变更。

---

## 四、关键风险与缓解策略

| 风险项 | 影响面 | 缓解措施 |
|---|---|---|
| **WebView `wl_subsurface` 与 Android 浮层 Z 序冲突** | 网页上方弹出原生菜单/Dialog 时被 WebView 遮挡 | W4b 强制内置“浮层检测自动回退 `shm3`”机制，并保留 `SAILDROID_WEBVIEW_MODE=shm3` 强制降级开关 |
| **不同 Sailfish 机型 `sailfish-fpd` D-Bus 版本差异** | 部分机型指纹调用报错或超时 | W2 在 `host-hardware-bridges.cpp` 中动态内省/超时保护（≤ 1s），异常即降级为 `isHardwareDetected=false` 并记录一次诊断日志 |
| **大图片剪贴板引发 OOM 或跨应用隐私泄漏** | 后台恶意/常驻应用读取宿主敏感截图 | 严格限制 16 MiB 上限、仅前台聚焦窗口可读（复用 `HostManager1` 焦点判定）、`0600` 临时文件 + 一次性随机 token + 自动滚动清理 |
| **Frame Grant 过于激进导致首帧或动画卡死** | Lipstick 延迟未回 `frame_callback` 导致界面假死 | 保留受控安全看门狗（仅在 `ARMED` 且前台活跃有未提交输入时触发单次恢复），并接入 W3 计时器监控异常超时计数 |

---

## 五、执行前需要你确认的决策点

1. **优先启动顺序**：是否按 **Phase 1（W1 多格式剪贴板 → W3 无锁帧计时器 → W2 指纹桥接）** 顺序依次开发并合入，还是你希望先切入某一项（例如优先做 **W3 帧计时器** 去解决 QQ 989 ms 长帧，或优先做 **W4b WebView 零回读**）？
2. **计划归档位置**：是否需要把本计划同步落盘到仓库内的 `docs/DROIDLOOM-ADOPTION-PLAN.md` 并更新 `docs/ROADMAP.md` 引用？
3. **测试真机条件**：手头用于验收的 Sailfish 设备目前是否具备指纹硬件（用于 W2 真机验证）以及 Mesa 机型（用于 W4b DMA-BUF 路径验证），还是以 Pixel 3a XL (`libhybris` + Linux 4.9) 为主？
