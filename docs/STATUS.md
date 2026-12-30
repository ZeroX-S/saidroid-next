# 当前功能融合与验证范围

主线采用 **Android 13（API 33）定制原生容器 + Android 9（API 28）独立 ART 宿主** 双引擎架构，已在 Sailfish OS 5.x（`Redmi Note 12 Turbo` / `SM7475` / `aarch64`）完成多应用并发压测、深度休眠功耗验证与主流应用全量实测。

## 1. Android 13（API 33）原生容器深度融合矩阵

| 融合维度 | 当前状态与实现说明 |
|---|---|
| 安装与存储分发 | 基础单包 RPM 开箱即用；支持通过 SailDroid 管理器或 `saildroidctl slot install api33` 从 GitHub Releases 流式校验 SHA-256 并解压至 `/home/art/runtimes/api33`（零 `/` 根分区占用、零临时压缩包双倍占用） |
| 窗口、5:8 实时封面与桌面顺序 | Wayland `dma-buf` 零拷贝直通 Lipstick；切后台预渲染 5:8 动态实时封面（视频后台无黑边继续渲染）；`MultiCardManager` + `wp_viewporter` 锁定 Switcher 卡片顺序，单包单飞防重入；支持刘海/挖孔屏 DisplayCutout 精确透传 |
| 侧滑手势与输入法 | 边缘返回手势经 `saildroid-guestd` 原生 Binder 注入（~3ms 零 JVM 派生）；无底部 Android 导航栏与下拉状态栏干扰；深度桥接旗鱼原生 Maliit 输入法（中英文预编辑与光标跟随） |
| GPU / Vulkan 与渲染稳定 | Adreno KGSL / Vulkan 直通，补齐 `YV12` 128 字节对齐（色度 64 字节对齐）与 `LOOP_SET_DIRECT_IO` / 大内存缓冲策略，70 项像素格式×分辨率矩阵全绿 |
| 定位（GNSS + 室内 Wi-Fi） | 对接宿主机 Geoclue2 卫星定位，并内置多 AP 场强加权 WGS-84 室内定位引擎（拒绝 >=5 km 粗略 GeoIP 漂移，室内实测精度 ~20m） |
| 传感器（9 轴融合 + 计步） | 对接 `com.nokia.SensorService`（`sensorfwd`）加速度计、磁力计、陀螺仪、光线、距离、屏幕方向及 64 位硬件计步器/单步检测器，启用 AOSP 原生 9 轴卡尔曼旋转矢量融合，动态对齐 `/vendor/etc/permissions` 真实硬件传感器声明 |
| 生物识别（系统指纹） | 纯 C11 实现 `IBiometricsFingerprint@2.1` HIDL HAL 对接 `org.sailfishos.fingerprint1`，复用旗鱼系统已录入指纹 |
| 通知、剪贴板、文件与氛围 | Android 通知同步至 Lipstick 通知中心（支持点击拉起对应应用）；双向剪贴板同步；订阅 `ambienced` 实时联动深浅色模式与系统语言；自动建立 `~/Pictures/Android`、`~/Pictures/AndroidCamera`、`~/Downloads/Android`、`~/Documents/Android` 互通软链；支持 `tel:`/`sms:`/`mailto:`/`geo:` 及可选原生浏览器接管网页 |
| 性能、能效与开机常驻 | 默认开启登录桌面后台静默预热，预热完毕 3 秒切入 `cgroup.freeze=1`（`0.00%` CPU 零唤醒，冻结期代理自动代答 Wayland `ping`，首开应用 ~1.8s）；支持 Cgroup v2 动态内存上限热切换、ARMv9 非对称 `aarch32_el0` 核亲和保护及自然内存挤压后保留 Task 秒级恢复主界面；屏蔽 `org.lineageos.*` 残留特征 |

## 2. Android 9（API 28）独立 ART 引擎范围

- 随 `saildroid-runtime` 基础 RPM 直接提供，负责运行 **SailDroid 管理器 v2**（应用管理、APK 安装、Android 13 运行时权限热开关、Cgroup 动态内存调节、GitHub 在线槽位安装/更新、实时系统诊断）。
- 保留完整 API 28 Activity / Service / ContentProvider / ManifestReceiver 跨进程生命周期、Wayland 窗口适配、PulseAudio 音频/RTP 与可选 Atlantic/WPE WebView 支持，可在无容器内核设备上独立承载兼容应用。

## 3. 已知平台边界

- **GPU Vulkan 驱动机型差异**：容器内 Adreno `vulkan.kgsl.so` 针对高通 Adreno KGSL 内核接口构建；搭载 Mali GPU 或主线 DRM/MSM（Turnip）驱动的其他 Sailfish OS 移植机型默认走硬件 OpenGL ES 直通，Vulkan 需按目标平台匹配对应 ICD。
- **蜂窝与蓝牙底层信息**：Android 应用通过宿主机共享网络栈透明使用移动数据/Wi-Fi 与系统蓝牙音频路由，但不向容器暴露底层调制解调器基站控制或原始蓝牙 HCI 控制器。
