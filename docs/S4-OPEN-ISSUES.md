# SailDroid S4 待办清单

基线为 `codex/saidroid-s4-next` 上的 `aa5abbc`（已整合 `perf/native-80pct-optimization`），并在 2026-12-02 于 Pixel 3a XL (`bonito`, Sailfish OS `5.3.0.22`, Android 9 / API 28) 上推进并实机验证 `api28-s4-next-20261202` (`0.4.1`)。QQ 版本为 9.3.50，真机还同步验证了计算器 1.4.0、记事本 2.2.2、小红书 9.53.0、知乎 11.14.0、微信 8.0.80 与酷安 16.7.4。

同一已读会话的八次受控测试中，列表空闲预读将内容首帧中位区间从 **1.67–1.90 秒**提前到 **1.38–1.59 秒**。开组四次的主线程主要缺页均为零，最长帧提交间隔的中位数仍有 **989 ms**。首帧由正文与会话工具栏的画面确认，主要缺页统计窗口为松手后 2.5 秒。

## 已完成（2026-12-02 Pixel 3a XL 实机验证）

- [x] **修复可复现的 EGL 写锁阻塞与锁计数失配。** 在 [runtime-egl-host.c](../native/compat/runtime-egl-host.c) 中修复 `window_mappings` 读写锁重入与配对释放问题，消除 `bionic_eglTerminate` 期间写锁/读锁计数失配风险，并覆盖建窗、交换、冻结与恢复路径。
- [x] **恢复 Activity 切换回归的独立编译。** 在 [test-activity-clear-top.py](../scripts/runtime/tests/test-activity-clear-top.py) 补齐 `SdQqListPrefetch.java` 编译依赖；全量 53 套件容器回归门禁全部通过。
- [x] **降低预读对列表操作的影响。** 在 [SdQqListPrefetch.java](../scripts/device/SdQqListPrefetch.java) 实现相邻目标页合并读（最多 16 页连续单次 `FileChannel.read`）与 24 批 yield/sleep 退让限速，减少后台 I/O 对列表滑动的竞争；同时在 [InstallAot.java](../scripts/device/org/saildroid/manager/InstallAot.java) 安装/编译 AOT 后自动同步 `saildroid-qq-list-prefetch.enabled` 标记。
- [x] **安装器兼容层状态总览、安装期统一 AOT 与 SFOS 原生权限管理。** 新增 [CompatStatusProbe.java](../scripts/device/org/saildroid/manager/CompatStatusProbe.java)、[AppPermissionManager.java](../scripts/device/org/saildroid/manager/AppPermissionManager.java) 与 [InstallAotCli.java](../scripts/device/org/saildroid/manager/InstallAotCli.java)，在 SailDroid 安装器内实时展示 ART/AOT、HWUI/EGL/Wayland、视频软硬解、Bionic/Binder/HostManager1/权限/Maliit/WebView 桥接、异构 CPU 与墓碑状态；统一由 `saildroid-installer` 在安装期完成 7/7 应用本机 AOT；打通 Android 运行时权限到 Sailfish OS Lipstick 原生 `PermissionQueryWindow.qml` 确认弹窗（含权限弹窗期间防后台冻结保护）。
- [x] **加固前后台切换与低内存三级墓碑机制。** 新增 `trim <level>` 内存瘦身控制通路、Activity 栈墓碑状态快照（`.saildroid-tombstone-v1.bin` + `.saildroid-tombstone-armed`）与 `host-manager` 三级低内存守护（UI 隐藏瘦身 → 450 MB 深度回收 → 160 MB 墓碑保活休眠），修复 `closeTask()` 误删已就绪墓碑快照的竞态并在 Pixel 3a XL 上实机验证 `SDTOMBSTONE=saved` → `armed_preserved` → `SDTOMBSTONE=restored`。
- [x] **修复五大目标应用与两大内置应用真机稳定性。**
  - 计算器 (`org.fossify.math`)、记事本 (`org.secuso.privacyfriendlynotes`)、小红书 (`com.xingin.xhs`)、微信 (`com.tencent.mm`)、QQ (`com.tencent.mobileqq`)、知乎 (`com.zhihu.android`)、酷安 (`com.coolapk.market`) 全部 7/7 实机验证可正常冷启动、渲染界面并稳定前后台冻结/同 PID 恢复；
  - 根除 `cp -al` 硬链接导致 `sd_hosts_trusted` 拒绝 DNS 解析（知乎 `EACCES`）；
  - 在 [linker.c](../third_party/bionic_translation/linker/linker.c)、[dlfcn.c](../third_party/bionic_translation/linker/dlfcn.c) 与 [runtime-shared-dex.c](../native/compat/runtime-shared-dex.c) 中修复 `DT_NEEDED` 覆盖、`bionic_dlsym` `RTLD_DEFAULT`/`sigsetjmp`/`*_bio.so` 宿主回退、`bionic_dladdr` 库名规范化、glibc `PT_DYNAMIC` 偏移还原及 Android `libc++` vs 宿主 `libstdc++` `art::DexFile` 跨 ABI 布局转换，完整打通网易易盾 (`libnesec.so`) 加壳应用（酷安 16.7.4）首帧启动与前后台切换。
- [x] **修复 SailDroid 图标对称性与全依赖自包含安装包。** 修正 [package-component.py](../scripts/runtime/package-component.py) 与 [make-startup-icon.py](../scripts/runtime/make-startup-icon.py) 的 SVG/PNG 几何对称性（100% 像素左右对称）；新增 [webview-bundle-preload.c](../native/webview/qt-helper/webview-bundle-preload.c) 与 [build-runtime-rpm-vm.py](../scripts/packaging/build-runtime-rpm-vm.py) 的 `bundled` 自包含模式，将 WPE/Qt5 WebView（`libWPEWebKit-2.0`、`libWPEBackend-fdo-1.0`、`libwpe-1.0`、`libepoxy`、`libqtwpe`、`WPEWebProcess`、`WPENetworkProcess`、`libWPEInjectedBundle` 等）全部内嵌至发布目录，消除全部外部第三方 RPM 依赖。

## 后续待查明与深挖优化

- [ ] **把 QQ 主线程的 CPU 时间落到具体方法。** 开组最长间隔内，主线程运行时间中位数为 691 ms，就绪等待为 141 ms，RenderThread 实际运行约 8 ms。对齐同一次触摸、最长间隔和会话内容首帧，定位消息绑定、布局或其他同步调用的独占耗时，并记录主线程等 CPU 时的竞争线程。
- [ ] **缩短 QQ 内容首帧前的主线程同步工作。** 优先处理有方法级耗时证据、且能移出主线程或延后到首帧的工作。复用上述八轮 A/B 口径，对比内容首帧区间、最长提交间隔、主线程 CPU 与就绪等待，同时验证正文和工具栏完整显示。
- [ ] **确认小红书 `onAttach` 快速路径在自然缓存下的收益。** VDEX 无异常处理项索引已验证可消除命中点的主要缺页；扩大覆盖后的冷缓存与自然缓存回放得到不同的首帧走势。保持同一片段、同一 VDEX，分别重复两种缓存条件，保留阶段耗时和前十秒长帧数据，再决定是否集成。[试验实现](../native/compat/art-vdex-tries/README.md) · [已有对照](NATIVE-80PCT-PERFORMANCE-PLAN.md)
