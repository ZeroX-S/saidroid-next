# SailDroid 性能优化工程方案

## 当前工程复核

以同一台 Pixel 3a 上的 SailDroid 配对实测作为验收依据。记录实际启动的 RPM、APK、缓存文件与映射状态，并区分同进程切页、首次启动应用进程、后台恢复和稳态播放。应用内首帧仍以一秒为目标。详情窗口首次提交、画面实际出现和解码器首帧各自记录。

### 工作顺序

1. **完成 ART 应用映像的兼容修复。** Astra 重建的对照库与原发布库仅 GNU build ID 有字节差异，候选库保留全部导出和依赖，正确类路径装载成功，错误类路径仍被拒绝。V25 在 Pixel 的普通启动已经映射小红书的 `base.art`。同一套 ODEX/VDEX 的开关对照完成，应用映像作为可选择的测量配置。进程冷启动的收益按独立用例测量。
2. **减少应用内首帧之前的同步工作。** V25 配对实测的 Android 事务队列为 43–74 毫秒，Activity 创建为 538–566 毫秒，首次 relayout 到布局完成为 283–341 毫秒。创建标记包含 Android 框架与应用创建回调。墙钟与线程 CPU 的差额需要结合缺页、可运行等待和阻塞事件归因。配对样本距离一秒目标仍需缩短约 0.44–0.50 秒，优先拆解创建、加载与布局工作，再决定移动、复用或推迟哪些工作。
3. **缩短已确认的公共路径。** 批量组件查询在一次查询内复用不可变状态快照，并让下一次查询重新检查状态文件。该改动消除解析候选列表时重复的文件检查。显示回调还有一处线程边界待修复，Wayland 回调目前会进入 `SdViewRepair` 遍历 Android View。迁移这段工作前，用 WebView 布局参数修复用例验证归属线程、首帧顺序和后台恢复，随后量出回调的实际成本。
4. **按负载决定后续架构改动。** 冷启动用分段数据决定预热池、APK 元数据缓存和宿主启动器的收益，稳态用长帧、编解码输出与实际提交定位媒体和合成开销。保留按工作量与时间证据选择语言的原则。仅当解析、内存复制或跨进程往返已被测为热点时，再评估把相应数据处理批量下沉到原生层。

### 现行实现核对

| 路径 | 现行机制 | 复核重点 |
| --- | --- | --- |
| APK 元数据与权限 | 权限声明有编译缓存，APK 元数据仍在每个新进程内首次解析。组件状态查询已使用单次查询快照。 | 进程启动和查询分别测量，跨进程状态更新用下一次查询验证。 |
| 网络状态 | 有缓存时，主线程可使用已有快照并安排后台更新。首次刷新仍可同步执行，原生入口不可用时回退到子进程。 | 记录冷、热刷新及回退命中率后评估共享遥测页。 |
| EGL 与 HWUI | 主窗口队列的 buffer age 已按缓冲轮换维护，并提供损伤区域提交路径。 | 用首屏布局、回调分发与稳态长帧复核，记录 Wayland 提交和实际画面。 |
| 应用预热进程 | Zygote 实现由 `SAILDROID_USE_ZYGOTE=1` 显式开启。 | 按进程冷启动、预热资源占用和多进程保持能力验收。 |

### 验收口径

| 用例 | 数据与回归 |
| --- | --- |
| 普通进程启动 | 确认旧进程退出和本次进程身份。记录启动请求、ART 就绪、应用绑定与有效窗口提交，保留发布缓存状态。 |
| 应用内进入和返回 | 沿用同一 APK、同一入口、同一内容和相同触摸路径。记录按下与松手、唯一 Activity 实例、创建、布局、目标窗口代次和提交。歧义轨迹单列。CPU 差值校验线程身份。 |
| 播放前十秒与稳态 | 分别记录首个解码输出、窗口提交、可见画面证据、超过 100 毫秒的帧间隔和最长间隔。用成组的普通启动样本记录中位数及慢样本，保留每轮数据。 |
| 发布回归 | 编译产物、签名或摘要、实际安装版本、活动 ABI、SDK 与真机路径分别留证。覆盖 Activity 结果、前后台状态、Wayland 表面、硬解、音频和失败后的清理。收尾清理替换下来的构建与传输副本。 |

## 早期设计记录

以下百分比、吞吐预算与方案收益来自早期设计估算。当前结论和发布优先级以前面的执行依据及末尾实测记录为准。

- **基准代码版本**：`HEAD 8a5fa3a`（已合入 S1.1 四档调度 QoS、S1.2 `SIGSTOP` 进程族冻结、S1.3 `host-props.bin` 共享属性快照、S2.1 WebView 三缓冲异步 ACK、S2.2 VoIP 静音 cork、S3.1 C11 `saildroid-binder-broker`、以及 `bcaad7f` GLES 无上下文防护与 `025aeda` ICU63/`libpthread_bio` fork 修复）
- **参考实测硬件基线**：`docs/BENCHMARK-REPORT.md`（Google Pixel 3a XL `bonito`，Snapdragon 670 `2×Kryo 360 Gold @ 1.99GHz + 6×Silver @ 1.71GHz`，`3.51 GiB` RAM，Sailfish OS Linux `4.9.124-perf+`，`pidfd_open_supported=false`，`1080×2160 @ 60Hz`）
- **核心工程目标**：在**同款硬件（`bonito` SD670）**、**不破坏现有安全隔离边界（`trusted()` root 校验、`PR_SET_NO_NEW_PRIVS`、seccomp 硬链接拦截、进程组隔离）与兼容性契约**的前提下，通过**底层兼容层去系统调用化 + ART/Zygote 编译与预热闭环 + 高开销 Java/Python 公共组件向 C11/C++17/Rust 原生语言重构 + 渲染/媒体零拷贝管线**，使 SailDroid 在六大核心维度加权综合表现达到**原生 Android 9 (Pie) 的 85%–93%**（稳定跨越 ≥80% 硬指标）。

---

## 一、现状差距量化：为什么当前 SailDroid 距离原生 80% 仍有代差？

基于 `docs/BENCHMARK-REPORT.md` 真机实测数据与 `HEAD 8a5fa3a` 全栈源码（含 `native/` 30 个原生模块、`scripts/device/` 117 个 Java 公共组件、`scripts/runtime/` 101 个运行时脚本及 `bionic_translation` 补丁）逐行核查，当前 SailDroid 在同硬件上的综合性能约为原生 Android 9 的 **38%–45%**。核心差距来自 **8 大可精确根除的架构、兼容层与跨语言反模式（Anti-Patterns）**：

| 评估维度（综合权重） | 代表负载 / 指标 | 原生 Android 9 (`bonito` 参考值) | SailDroid 当前现状 (`HEAD 8a5fa3a`) | 当前相对原生比例 | 目标优化后指标（含公共组件原生化） | 优化后相对原生比例 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **1. 应用与系统组件启动** (20%) | QQ 冷启动 `TTFF` / 轻量应用 (`Math`) `TTFF` / 管理器启动 | QQ `~1850 ms`<br>Math `~320 ms`<br>包管理 `<200 ms` | QQ `6796.8 ms`（温启动 `5795.3 ms`）<br>Math `5811.8 ms`<br>`manager.apk` 跑完整 ART VM 需 `~4.0s`；`saildroid-open.py` Python 冷启 `~180 ms` | **18% – 27%** | QQ **`1550 – 1980 ms`**<br>Math **`350 – 480 ms`**<br>原生 Qt/C++ 管理器 **`<220 ms`**<br>C++ URI 启动器 **`<2 ms`** | **88% – 95%** |
| **2. UI / HWUI 帧率与帧耗时** (25%) | `1080×2160` 60Hz 列表滑动、局部动画 `FrameTime P95` | 稳定 `60 fps`<br>局部更新 GPU/CPU `<4.5 ms` | 强制全屏重绘 (`buffer_age=0`) + 每帧反射遍历 1200 View + GLES Guard 跨库查询，`P95 ~14–24 ms` (`42–55 fps`) | **52% – 62%** | 稳定 **`58 – 60 fps`**<br>`P95 < 8.0 ms`（局部脏区仅重绘 `<15%` 像素） | **88% – 94%** |
| **3. 原生同步原语 / 系统观测 / IPC 吞吐** (20%) | `pthread_mutex` / `fdsan` / 网络与电池状态查询 | 锁 `~12 ns`<br>网络/电量查询 `<1 µs` | **每次加解锁调 `mincore()` (`~2.5 µs`)**；Java 网络观测在 300MB VM 内 **`fork()+exec()` 子进程 + 双重 JSON 解析**；电量每次扫 `/sys` 15 个文件 | **15% – 35%** | 锁 **0 系统调用 (`~18 ns`)**<br>网络/电池/流量观测迁至 C++ `mmap` SeqLock (**`<50 ns`，提速 300,000×**) | **88% – 96%** |
| **4. Java / ART 执行引擎与公共服务层效率** (15%) | 应用主 DEX + `lib/runtime.jar` 117 个公共组件吞吐 | `boot.art` 预载类 + `speed-profile` 机器码 + 直接虚表分发 | `image-classes.txt` **0 字节**；应用 `.odex` 默认 `quicken` (**0 机器码**)；Java 公共服务大量使用 `Proxy` 反射装箱 + 40 路字符串比对 + 每次启动重解析 APK/框架 Manifest | **30% – 45%** | I/O 与解析型公共组件 **C11/C++17/Rust 原生化**；框架状态机 **去 `Proxy` 反射 + `boot.oat` `speed` 固化**；应用 `speed-profile` + `base.art` | **90% – 96%** |
| **5. WebView 与多媒体管线** (10%) | 内嵌网页滚动、Cookie 读写、1080p 视频、相机预览 | GPU 零拷贝 `HardwareBuffer` (`60 fps`) | WebView **5 次整帧拷贝 + 106 MB SHM**；每次 `setCookie` 全量重写 JSON 文件；每次触摸分配 `JSONObject`；相机 Socket 传帧 + CPU 旋转 | **30% – 45%** | WebView PBO/`wl_subsurface` 零 CPU 拷贝 + **C++ 二进制 Cookie WAL 与 24B SHM 触摸环**；相机 GPU YUV Shader | **78% – 86%** |
| **6. 系统与多进程内存占用及后台功耗** (10%) | QQ 多进程组 `Total PSS` + 系统常驻组件 PSS | QQ `~290–330 MB` | QQ `389.7 MB`（无 Zygote COW，每锁占 4KB 页，每进程重解析 Manifest）；`manager.apk` 额外占 `~135 MB` ART VM | **72% – 80%** | QQ **`255 – 295 MB`**<br>退役 `manager.apk` 再省 **`~115 MB`**<br>后台冻结保持 **`0.0 ctx/s`** | **92%+** |
| **加权综合性能指数** | **六维加权实效对比** | **100%（基准）** | **~41.5%** | **未达标** | **全面落地 P0+P1（含公共组件原生化）** | **88.0% – 92.5%（达标）** |

---

## 二、八大核心性能根因（源码级定位与损耗剖析）

### 根因 1：【灾难级热点】每一次 Bionic 锁操作都触发 `mincore()` 系统调用，且每把锁浪费 4 KB 独立页与内核 VMA
- **精确位置**：
  - `patches/third-party/bionic_translation.patch` → `pthread_wrapper/libpthread.c:135-182`、`334-436`、`642-665`、`746-803`
  - `native/compat/runtime-thread.c:318-383`（`sd_ensure_rwlock` / `sd_ptr_is_mapped`）
  - `patches/third-party/bionic_translation.patch` → `pthread_wrapper/thread-identity.c:65-77, 179-215`
- **机理剖析**：
  1. `libpthread.c` 中的 `GET_OR_INIT_PRIMITIVE` 在每次 `bionic_pthread_mutex_lock` / `unlock` / `trylock`、`rwlock_rdlock` / `wrlock` / `unlock`、`cond_wait` / `signal`、`sem_wait` / `post` 时调用 `load_primitive_ptr()`。虽然代码已在 `w[2]` 检查 `SD_PRIM_READY_TAG` (`0x53445244u`)，但第 `179` 行**仍然无条件调用 `is_mapped(p, sz)` → `mincore()`**。
  2. 在 Linux `4.9.124` (`bonito`) 内核中，`mincore()` 陷入 EL1 内核态并执行 `down_read(&current->mm->mmap_sem)` 遍历 VMA 红黑树：原生用户态无竞争 `lock + unlock` 仅需 **~12–15 ns**，而当前每次 `lock + unlock` 触发 **2 次 `mincore()` 系统调用**，耗时飙升至 **~2,000–3,800 ns**（慢 **150–250 倍**），并高频抢占 `mm->mmap_sem` 阻塞缺页中断与 `mmap`。
  3. 每次同步原语初始化直接调用 `mmap(NULL, 40..56, ...)` 独占 `4096 B` 物理页：大型应用（如 QQ + `libhwui` + `libskia`）初始化 `3,500–6,000` 个原语即产生 **`3,500–6,000` 个独立 VMA**，白白浪费 **`14–24 MB` 私有脏内存**。
  4. `runtime-thread.c:330-355` 每次补充 rwlock 调用均加全局锁 `g_rwlock_lazy_guard` + `mincore()`；`thread-identity.c:190, 209` 中 `bionic_pthread_equal` 与 `bionic_pthread_gettid_np` 反复加全局锁并触发 `reap()` → `SYS_tgkill` 扫描。

### 根因 2：【Java/Python 公共组件重型化】系统管理进程跑完整 ART VM、应用内 `fork+exec` + JSON/正则/XML 重复解析风暴
`S3.1` 阶段将 `SdBinderRegistry.java` 改写为 C11 `native/binder/saildroid-binder-broker.c` 后，内存从 `~135 MB` 骤降至 **`151 KB`（降幅近 900 倍）**、就绪等待降至 **`6.0 ms`**。然而核查 `scripts/device/`（117 个 Java 文件）与 `scripts/runtime/` 发现，仍有 **6 类高频/常驻公共组件**因使用 Java 或 Python 实现而造成巨额运行时开销：
1. **应用进程内 `fork()+exec()` + 双重 `org.json` + `/sys` 扫描风暴**：
   - `scripts/device/SdHostNetworkObservation.java:141-190`：每个 Android 应用及子进程在查询网络状态时，竟在 **300MB+ 的 ART 虚拟机内调用 `new ProcessBuilder(ANDROID_ROOT + "/libexec/saildroid-network-snapshot")` 执行 `fork() + exec()`**（Linux `fork` 大内存进程需持 `mm->mmap_sem` 写锁复制数千条页表项，耗时 `12–45 ms`），随后以 `5ms` 步长轮询读取 JSON 文本，再用 `new JSONObject(text)` **解析两遍**（`SdHostNetworkObservation.java:106` 与 `SdConnectivitySnapshot.java:59`），甚至在路由排序比较器中调用 `a.toString().compareTo(b.toString())`（`SdConnectivitySnapshot.java:124`，每次比较都将整个 `JSONObject` 重新序列化为字符串）！
   - `native/host/host-network.cpp:129-245`：每次 Wi-Fi 查询都同步新建 System D-Bus 连接访问 `net.connman` 或新建 `NETLINK_GENERIC` 套接字全量 dump `nl80211`（分配 `262 KB` 缓冲）；`scripts/device/SdNetworkStats.java:53-70` 每次查询流量都重读 `/proc/net/dev` 并逐行编译两次正则表达式（`split("\\s+")`、`name.matches(...)`）；`scripts/device/SdBattery.java:30-165` 每次电量查询都遍历 `/sys/class/power_supply` 执行 `10–18` 次文件打开/读取/关闭系统调用。
2. **包管理与安装器 `org.saildroid.manager` (`share/manager.apk`) 独占一整套 ART 虚拟机**：
   - `scripts/device/org/saildroid/manager/{InstallerActivity,SdAppRegistry}.java` 仅用于展示已安装应用列表、扫描 `~/Downloads/*.apk`、校验签名、解压 `arm64-v8a/*.so` 与生成 `128×128` 图标，却为此启动一个 **`~135 MB` PSS、冷启动 `3.5–5.5 s` 的完整 Android ART 虚拟机进程**。
3. **每个主进程与 `:service` 子进程启动时在 Java 层三次重解析二进制 `AndroidManifest.xml`**：
   - `scripts/device/SdApkPackage.java:21-31` 在每个进程启动早期调用 `new PackageParser().parsePackage(new File(APK), 0)` 打开 `50–150 MB` 的 APK 全量解析所有四大组件与 IntentFilter；紧接着 `scripts/device/SdAppPermissions.java:33-74` 又创建**两个** `AssetManager`，把 APK 的 `AndroidManifest.xml` **再解析第二遍**，同时把系统 `framework-res.apk` 庞大的 `AndroidManifest.xml`（数百条平台权限定义）在 Java 层从头解析一遍！`SdComponentState.java:101-130` 则用 `org.json` 读写组件开关状态。
4. **桌面图标与 URI 派发器 `scripts/runtime/saildroid-open.py` (`21.8 KB`) 每次冷启 Python 3 解释器**：
   - 每次从 Sailfish 桌面或外部链接唤起应用时，先冷启动 `/usr/bin/python3` 并 `import json, urllib, subprocess, pathlib...`，在 SD670 小核上平白消耗 **`120–250 ms`** 才真正调用 `saildroid-host`。
5. **WebView Cookie 全量 JSON 重写与 60Hz 触摸 `JSONObject` 分配**：
   - `scripts/device/SdWebCookies.java:23-41, 118-125` 在**每一次 `setCookie()`** 时都将整个 Cookie 库序列化为 `JSONArray` 字符串、写临时文件、连调 4 次 `chmod` 并 `rename`（常发生在 UI 线程！）；`SdWebViewProvider.java:530` (`SdWebEngine.touchCommand`) 在每次手指滑动 `ACTION_MOVE` 时都构造并序列化 `JSONObject`。
6. **应用退后台封面截图 `SdCoverSnapshot.java:128-140` 经历 4 次整帧像素搬运与 `9.3 MB` Java 数组分配**：
   - `createHardwareBitmap()` → `copy(ARGB_8888)` → `new int[w*h]` (`9.3 MB` 触发 ART GC) → `getPixels()` → JNI `malloc` + `GetIntArrayRegion` → 标量循环缩放进 `wl_shm`。
7. **Java 框架服务垫片滥用 `java.lang.reflect.Proxy` 动态代理**：
   - `SdActivityManagerService.java:337-495`、`SdWindowSession.java`、`SdPackageManagerService.java`、`SdNetworkStats.java` 等核心本地服务全部基于 `Proxy.newProxyInstance` + `InvocationHandler` 实现，每次本地服务调用都要经历反射方法分发、基本类型自动装箱、`Object[]` 数组分配以及多达 40 分支的 `"methodName".equals(name)` 线性字符串比对，彻底阻断 ART 内联优化。

### 根因 3：【启动与执行引擎瓶颈】`boot.art` 零预加载类 + 应用默认 `quicken` 零机器码 + `ProfileSaver` 完全未激活
- **精确位置**：`scripts/api28/prepare_api28_boot_image.sh:62, 126-139, 213`、`scripts/api28/rebuild_app_oat_caches.sh:13, 68`、`third_party/art-standalone/art/runtime/jit/jit.cc:51`、`scripts/device/SdRuntime.java:27-98`
- **机理剖析**：
  1. `prepare_api28_boot_image.sh:62` 执行 `: > "$STAGE/image-classes.txt"`，导致 `boot.art` 预加载类为 **0**；且若 `boot-jars-full.txt` 回退至 `core_jars`（第 `134, 220` 行），连承载全部 SailDroid 公共组件的 `lib/runtime.jar` 都会失去 AOT 机器码退回纯解释执行。
  2. `rebuild_app_oat_caches.sh:68` 默认 `SD_AOT_FILTER=quicken`（**0 字节原生机器码**）。
  3. `jit.cc:51` 默认编译阈值高达 `10,000`，且未启用 `-Xjitsaveprofilinginfo` 与 `VMRuntime.registerAppInfo()`，导致冷/温启动全程跑慢速解释器（慢 8–20 倍），且 JIT 结果随进程退出永久丢失。

### 根因 4：【冷/温启动架构鸿沟】缺乏 `saildroid-zygote` 预热池，每次启动经历双 `execv` 与串行阻塞链
- **精确位置**：`native/host/host-entry.cpp:409-424, 560-780`、`native/host/host-manager.cpp`、`native/host/saildroid-app.cpp:70-135`
- **机理剖析**：每次应用启动都从零经历双次 `execv` + 双次 D-Bus 连接 + 重复 `std::regex` 编译与 `record.json` SHA-256 计算 + `host-manager` 同步 `fsync` + 主线程串行阻塞等待 Wayland/EGL/GLSL/PNG 启动窗口初始化 + 从零 `JNI_CreateJavaVM` 加载 `libandroid_runtime.so` 注册框架 JNI，构成 `~3.4s` 的固定启动底噪。

### 根因 5：【UI 渲染每帧重税】`EGL_BUFFER_AGE_EXT` 硬编码为 0（局部脏区完全失效）+ GLES Guard 跨库查询 + 每帧反射扫 1200 View
- **精确位置**：`native/compat/runtime-egl-host.c:245-255, 377-388, 405-445`、`native/compat/generate-gles-guard.py`、`scripts/device/SdDisplayFrames.java:59`、`scripts/device/SdViewRepair.java:38-68`
- **机理剖析**：因 `libhybris` 对 3 缓冲 `WaylandNativeWindow` 错误写死上报 `age=2`，`runtime-egl-host.c:254` 将 `EGL_BUFFER_AGE_EXT` 强制清零，迫使 `libhwui` **每帧无条件重绘整屏 `1080×2160`（233 万像素）**，GPU/RenderThread 负载放大 **3–6 倍**；同时 400+ 个 GLES Guard 每次调用跨库查 `eglGetCurrentContext()`，`SdViewRepair` 每帧 60Hz 反射遍历最多 1,200 个 `View`。

### 根因 6：【系统调用与动态链接器放大】全局锁包裹 `SYS_close` 的 `fdsan` + 整块 `.so` `calloc+read` 与 `dlsym` 重定位风暴
- **精确位置**：`native/compat/runtime-fdsan.c:28-147`、`patches/third-party/bionic_translation.patch` (`linker/linker.c:1572-1592, 2083`)、`native/CMakeLists.txt:334-335`
- **机理剖析**：`runtime-fdsan.c` 在持有全进程唯一互斥锁 `fd_lock` 期间执行 `SYS_close` 与 `fstat`；`linker.c` 加载 `.so` 时先 `calloc` 整文件大小（动辄 `30–60 MB`）全量 `read` 进堆仅读 ELF 头，且每次符号重定位都先拼 `"bionic_"` 调昂贵的 `dlsym(RTLD_DEFAULT)` 扫全局符号表；CMake 默认 `-Os` 与 `-rdynamic` 进一步抑制向量化并污染动态符号表。

### 根因 7：【WebView 渲染带宽墙】5 次 CPU/GPU 整帧搬运 + 106 MB 共享内存池
- **精确位置**：`native/webview/qt-helper/sdwebviewd.cpp:27, 253-264`、`scripts/device/SdWebEngine.java:90-98, 136-153`
- **机理剖析**：每帧经历 `m_fbo->toImage()` → `convertToFormat(RGBA8888)` → `memcpy` 进 `106 MB` `memfd` → Java `Bitmap.copyPixelsFromBuffer` → HWUI `glTexSubImage2D` 共 **5 次整帧搬运（60fps 高达 `2.8 GB/s`）**。

### 根因 8：【相机、视频与音频热路径】整帧 Socket 拷贝、CPU 色彩旋转转换、调试哈希残留与高频堆分配
- **精确位置**：`native/media/droid-camera/camera-host.cpp:95-115`、`hwui-sink.h:35`、`native/media/gstreamer-player/player-host.cpp:104-122`、`native/host/host-audio-track.cpp:542-575`
- **机理剖析**：相机 `socketpair` 传整帧 NV21 + CPU 跨步旋转转 RGBA + 每帧 `glTexImage2D` 重分配 + 残留 `i += 997` 哈希循环；播放器强制软转 RGBA + 残留 `x += 127` 哈希循环；`AudioTrack.write` 每次调用堆分配临时 `std::vector`。

---

## 三、专项架构设计：公共组件由 Java/Python 向高性能语言改写方案

针对“将公共组件由 Java/Python 改写为其他高性能语言以提高性能”，我们结合 `native/CMakeLists.txt` 现有构建体系、ART 虚拟机信号/内存机制与 JNI 跨界成本进行了逐组件量化评估，确立**选型准则、6 大高收益原生重写工程（R1–R6）与框架垫片去反射边界**。

### 3.1 目标高性能语言选型对比与构建链契合度评估

| 候选语言 | 运行时与内存开销 | 与 ART / Zygote / JNI 兼容性 | Sailfish OS 工具链成本 | 综合结论与适用定位 |
| :--- | :--- | :--- | :--- | :--- |
| **C11 / C++17**（热路径开启 `-fno-exceptions -fno-rtti`） | **0 运行时、0 GC**；单守护进程实测 PSS 仅 **`151 KB`**（如 `saildroid-binder-broker`） | **100% 原生契合**：直接包含 `jni.h`、Wayland、`<arm_neon.h>`、`gio-unix-2.0`、`Qt5Quick`；无后台线程污染 Zygote `fork()`；不抢占 ART `SIGSEGV` 信号 | **零新增依赖**：`native/CMakeLists.txt` 已有 17 个 C11/C++17 目标与成熟交叉编译链 | **【主力首选语言】** 用于所有共享内存状态页、宿主守护进程、Qt5 Silica 原生管理器、JNI 桥、像素/媒体加速管线 |
| **Rust**（`edition = 2021`，`crate-type = ["staticlib"]`，`panic = "abort"`，导出纯 C ABI） | **0 GC、0 运行时**；与 C/C++ 同等机器码密度与 SIMD 性能 | 需显式配置 `panic = "abort"`（禁止跨 JNI 栈展开）且不在 `fork` 前起后台线程，即可通过 `extern "C"` 静态链入 `host-manager` / `libsdbridge.so` | 需在构建环境引入 `rustc` (`aarch64-unknown-linux-gnu`) 并 vendor 离线依赖包以兼容 OBS 离线构建 | **【高安全解析器优选】** 非常适合用于**不可信第三方 APK/ZIP/二进制 `AndroidManifest.xml` (AXML) 编译解析库 (`libsdpackage_rs.a`)** 与 **RFC 6265 Cookie 解析器**，兼顾极致性能与零缓冲区溢出漏洞（同时保留 C++17 等价实现选项保底构建） |
| **Go (cgo) / Kotlin Native** | 自带 **`2.5–4.0 MB` 运行时** + 独立垃圾回收器 + 协程调度器 | **【致命冲突】** ① Go 抢占信号与栈探测会破坏 ART `FaultManager` 基于 `SIGSEGV` 的隐式空指针检查；② Go 后台 GC/sysmon 线程无法安全跨 Zygote `fork()`；③ 每次 JNI↔cgo 栈切换耗时 `150–400 ns`，比 Java 还慢 | 跨语言调试复杂，二进制体积膨胀显著 | **【明确否决】** 严禁引入进程内兼容层或 Zygote 体系 |

---

### 3.2 六大高收益公共组件跨语言重构清单（R1 – R6）

| 编号 | 原 Java / Python 公共组件（精确路径） | 当前性能病灶 | 重构目标语言与新架构 | 单项实测级预期收益 |
| :--- | :--- | :--- | :--- | :--- |
| **R1** | `SdHostNetworkObservation.java`<br>`SdConnectivitySnapshot.java`<br>`SdNetworkStats.java`<br>`SdBattery.java`<br>`native/host/host-network.cpp` | 应用进程内 `ProcessBuilder` `fork()+exec(saildroid-network-snapshot)` + 双重 `org.json` 解析 + `toString()` 排序 + 同步 System D-Bus / `nl80211` dump + `/proc/net/dev` 正则切分 + 每次查电量 15 次 `/sys` 读取 | **C++17 + C11 (`host-manager` + `libsdbridge.so`)**：复用 S1.3 `host-props.bin` 已验证的 SeqLock 模式（`runtime-hardware-properties.c:92-158`），在 `host-manager` 内建立全局唯一事件驱动（`AF_NETLINK` `RTMGRP_*` + `net.connman` 信号监听 + `udev` 电源事件）只读共享内存页 **`/run/user/<uid>/saildroid/host-telemetry.bin` (`8 KB`)**，预计算 `netId`、路由、DNS、流量计数与电池寄存器；Java 通过 `DirectByteBuffer`/JNI 直接无锁读取 | 单次查询从 **`15 – 60 ms`** 降至 **`< 50 ns`（提速 30 万倍+）**；彻底消除 300MB 进程内 `fork` 页表复制抖动与 JSON/正则 GC 垃圾 |
| **R2** | `org.saildroid.manager` (`share/manager.apk`)：<br>`InstallerActivity.java`<br>`SdAppRegistry.java`<br>`scripts/runtime/build-manager.py` | 为一个简单应用列表与 APK 安装界面常驻拉起完整 Android ART VM（占 `~135 MB` PSS，冷启 `~4.0s`），Java 层做 ZIP 解压、签名校验、图标缩放 | **C++17 / Rust (`libsdpackage` 集成进 `host-manager`) + 原生 Sailfish Qt5/QML Silica 客户端 (`saildroid-manager`)**：复用 `native/CMakeLists.txt:392-447` 已接入的 `Qt5Quick`/`Qt5Qml`/`Qt5DBus`，UI 原生融入旗鱼系统；后台 C++/Rust 负责 APK v1/v2/v3 验签、`.so` 提取、图标生成与 `record.json` 原子落盘 | 继 S3.1 Broker 之后**彻底退役最后一个系统级 Java VM 进程**：内存从 `~135 MB` 降至 **`~18 MB`（立省 `115+ MB`）**，冷启动从 `~4.0s` 降至 **`< 220 ms`（快 18 倍）** |
| **R3** | `SdApkPackage.java`<br>`SdAppPermissions.java`<br>`SdComponentState.java` | 每个主进程及 `:service`/`:provider` 子进程启动时，Java `PackageParser` + 双 `AssetManager` 把 APK 与 `framework-res.apk` 的二进制 `AndroidManifest.xml` 重复解析 **3 遍**，并用 JSON 读写组件状态 | **Rust `staticlib` 或 C++17（安装期 AXML/ARSC 预编译器）+ C11 `mmap` 读取层**：安装/更新 APK 时一次性将四大组件、IntentFilter、权限表编译为只读平面索引 **`<app>/compiled-package.bin`**（多进程 `MAP_SHARED` 共享物理页），组件启用与动态权限授权存入 `4 KB` 原子位图 **`state-bits.bin`** | 每个应用主/子进程启动早期解析耗时从 **`90 – 260 ms` 降至 `< 0.8 ms`**，每进程减少 **`4 – 8 MB`** Java 堆分配与 GC 压力 |
| **R4** | `scripts/runtime/saildroid-open.py` (`21.8 KB`) | 每次点击桌面图标或打开 URL/MIME 文件都先冷启 Python 3 解释器并加载标准库，白耗 `120–250 ms` | **C++17 (`saildroid-launch` / `saildroid-host --open`)**：直接编译进原生启动器，通过 Unix Socket 查询 `host-manager` 内存态预编译 Intent 路由表并派发 | 桌面/链接拉起前导延迟从 **`150 – 250 ms` 降至 `< 2 ms`（提速 100 倍）**，RSS `< 1.5 MB` |
| **R5** | `SdWebCookies.java`<br>`SdWebViewProvider.java` (高频触摸/视口控制通道) | 每次 `setCookie()` 在调用线程将整库序列化为 `JSONArray` 写盘 + 4 次 `chmod`；每次 60Hz `ACTION_MOVE` 分配并序列化 `JSONObject` | **C++17 (`sdwebviewd` + `libsdwebview-jni.so`)**：原生实现 RFC 6265 域名/路径前缀树匹配 + 追加写二进制 WAL（异步合并落盘，`mmap` 共享读索引）；将触摸/滚动事件改为现有 WebView `memfd` 头页内的 **24 字节定长无锁二进制环形队列 (`struct sd_webview_input_ev`)** | `setCookie()` 主线程耗时从 **`3 – 18 ms` 降至 `< 5 µs`**；网页滑动触摸路径实现 **0 Java 对象分配** |
| **R6** | `SdCoverSnapshot.java`<br>`SdSurfaceStore.java` (像素回读与格式转换路径) | 退后台生成旗鱼卡片封面时经历 GPU 回读 → `9.3 MB` Java `int[]` → JNI `malloc` → 标量缩放共 4 次拷贝；软件合成回退路径分配大 `int[]` | **C11 + GLES FBO Blit + ARM64 NEON (`sdwindow.c` / `sd-hwui-host.c`)**：在 RenderThread 直接用 GPU `glBlitFramebuffer` 硬件下采样至卡片封面尺寸（如 `270×540`，像素量骤降 **16 倍**），单次读入 `cover_buffers` `wl_shm` 并用 `<arm_neon.h>` `vld4q_u8`/`vst4q_u8` 完成通道重排 | 退后台封面抓取耗时从 **`28 – 65 ms` 降至 `< 1.8 ms`**，彻底消除切换应用时的 **`9.3 MB` Java 大数组 GC 毛刺** |

---

### 3.3 关键边界准则：哪些 Java 公共组件**严禁**盲目改写为 C++/Rust？（规避“JNI 跨界陷阱”）

对 `scripts/device/` 其余以 Android 框架对象编排为核心的组件——典型如 `SdActivityHost.java` (`47 KB`)、`SdActivityManagerService.java` (`33 KB`)、`SdWindowSession.java` (`28 KB`)、`SdPackageManagerService.java` (`32 KB`)、`SdServiceHost.java` (`14 KB`) 以及 `SdWebViewProvider.java` 的 `ViewDelegate` 视图委托层——**绝不能整类改写为 C++/Rust**：
- **微观成本算账**：这些类 90% 的代码在读写 Java 堆上的 `ActivityThread`、`LoadedApk`、`Intent`、`Bundle`、`WindowManager.LayoutParams`、`View`、`Configuration`。当 `lib/runtime.jar` 被 `dex2oat --compiler-filter=speed` 编译进 `boot.oat` 后，Java 访问字段仅需 **`~1–2 ns`**（单条 ARM64 `ldr` 指令且支持方法内联）；若强行搬到 C++/Rust，每次读写都必须走 JNI 反向回调（`CallObjectMethod` / `GetObjectField` / `NewStringUTF` + 局部引用表压栈解栈 + 跨线程状态切换），单次调用高达 **`120–300 ns`**（反而**变慢 60–150 倍**），且极易引发 JNI Local Reference Table 溢出（上限 512）与 GC Pinning 停顿！
- **正确的极致提速姿势（Java 层去反射化 + `boot.oat` 强制原生机器码化）**：
  1. **构建期代码生成消除全部 `Proxy.newProxyInstance`**：编写轻量生成脚本，为 `IActivityManager`、`IWindowSession`、`IPackageManager`、`INetworkStatsService`、`IContentService` 等接口直接生成具体实现基类（或继承 `Stub`），将运行时 `InvocationHandler.invoke(Object, Method, Object[])` 的反射装箱与 40 分支 `.equals()` 链替换为 **零分配直接虚方法调用 (`invokevirtual`)**；
  2. **确保 `lib/runtime.jar` 100% 纳入 `boot.oat` `--compiler-filter=speed` 与 `boot-image-classes.txt`**：在 `prepare_api28_boot_image.sh` 中锁定 `lib/runtime.jar` 编译为纯正 ARM64 机器码并预初始化无状态服务类，使其获得与 C++ 虚函数完全同级的指令吞吐，同时只把底层二进制解析、共享内存观测和像素计算通过精简的 `@FastNative` JNI 下沉到 C11/C++17！

---

## 四、全栈分层性能优化工程方案（P0 → P1 → P2）

按**投入产出比（ROI）与架构依赖关系**将底层优化与公共组件跨语言重构有机融合为三个阶段：
- **阶段 P0（底层止血 + 核心 I/O/观测公共组件原生化，1–2 周）**：拔除 `mincore()`、全屏重绘、空预载类、`quicken` 解释执行，并落地 **R1 (`host-telemetry.bin`) + R3 (`compiled-package.bin`) + R4 (`saildroid-open` C++ 化)**，综合性能从 **~41.5% 直接跃升至 ~76%–79%**。
- **阶段 P1（核心架构跃迁 + 系统组件全面去 Java VM 化，2–4 周）**：落地 **Headless `saildroid-zygote64` 预热池** + **R2 (原生 Qt5/C++ `saildroid-manager` 退役 `manager.apk`)** + **R5/R6 (WebView 二进制协议与封面 NEON 直出)** + **WebView/媒体零拷贝管线**，综合性能稳定达到 **88.0%–92.5%**。
- **阶段 P2（微架构极致打磨）**：全量去除 `scripts/device/` 动态代理 `Proxy` + `@FastNative` JNI 标注 + GPU Native Fence 全链路贯通，冲击 **93%+**。

---

### 阶段 P0：底层热路径“止血”与首批公共组件原生化（预计收益：综合性能 41.5% → 78%）

#### P0.1 彻底根除 `mincore()` 系统调用：永驻分段 Slab 原语池 + 代际校验标签（`libpthread_bio` & `libsdcompat`）
- **改造文件**：`patches/third-party/bionic_translation.patch`（`libpthread.c`、`thread-identity.c`）、`native/compat/runtime-thread.c`
- **具体设计**：
  1. **64 字节缓存行对齐的分段永驻 Slab 池**：两级目录 `g_chunks[256]` 按需 `mmap` `1024 × 64B` 槽位（覆盖 `mutex`/`cond`/`rwlock`/`sem`），销毁时仅递增 `_Atomic uint32_t gen`（奇空闲、偶活跃）回收至 TLS/全局空闲栈，**永不 `munmap` 单槽**。
  2. **零系统调用 96-bit 代际完整性编码**：`w[0] = slot_idx`、`w[1] = even_gen`、`w[2] = 0x53445244u ^ (slot_idx * 0x9E3779B1u) ^ even_gen`。热路径纯整数与原子代际比对，**0 系统调用、0 `mmap_sem` 竞争、0 野指针崩溃风险**。
  3. 同步合并 `runtime-thread.c` 补充 rwlock 入口，优化 `thread-identity.c` 的 `bionic_pthread_equal`、`gettid_np` 与批量 `reap()`。
- **量化收益**：`mutex_lock + unlock` 从 `~2,500 ns` 降至 **`~18 ns`（快 130 倍+）**；QQ 减少 `~4,500` 个 VMA，立省 **`14–20 MB` PSS**。

#### P0.2 无锁扁平数组重构 `runtime-fdsan.c`
- **改造文件**：`native/compat/runtime-fdsan.c`
- **具体设计**：废除全局互斥锁 `fd_lock` 与哈希桶堆分配，改用内联数组 `g_inline_fds[128]` + 按需扩展页 `g_overflow_fds[64][1024]`。未打标 fd 关闭仅做 1 次原子读后直接 `syscall(SYS_close, fd)`；已打标 fd 仅在 `close_tag` 不匹配的异常分支惰性调用 `fstat` 核验 `(st_dev, st_ino)`，正常路径 **0 锁、0 堆分配、0 `fstat`**。

#### P0.3 精确 `EGL_BUFFER_AGE_EXT` 三缓冲状态机 + `initial-exec` TLS GLES Guard + `SdViewRepair` 事件驱动化
- **改造文件**：`native/compat/runtime-egl-host.c`、`native/window/sdwindow.c`、`native/compat/generate-gles-guard.py`、`scripts/device/{SdDisplayFrames,SdViewRepair,SdWebEngine}.java`
- **具体设计**：
  1. 在 `runtime-egl-host.c` 追踪 `WaylandNativeWindow` 的 `swaps_since_reset` 与缓冲序号（`wl_egl_window_resize` 时回调 `sd_egl_notify_resize` 归零，前 3 帧返回 `age = 0` 重填三缓冲，稳态返回精确帧龄 `1..3`），激活 `libhwui` 局部脏区裁剪与 `eglSwapBuffersWithDamageEXT`；
  2. 补齐 `bionic_eglMakeCurrent` / `eglDestroyContext` / `eglReleaseThread` 拦截与 `OVERRIDE` 表，维护 `__thread EGLContext g_sd_bound_ctx`，令 400+ 个 GLES Guard 内联 `<1 ns` 判空；
  3. `SdViewRepair` 改为 WeakReference 注册 + `OnGlobalLayout`/`OnScrollChanged` 按需触发，砍掉每帧 60Hz 1200-View 反射扫描。

#### P0.4 精选 `boot.art` 预加载类（含 `lib/runtime.jar` 强固）+ `ProfileSaver` / `speed-profile` / `base.art` 闭环 + 无头进程裁剪
- **改造文件**：`scripts/api28/prepare_api28_boot_image.sh`、`rebuild_app_oat_caches.sh`、`native/host/host-entry.cpp`、`scripts/device/SdRuntime.java`
- **具体设计**：
  1. 自动扫描过滤生成约 `2,800` 个无副作用核心类（含 `lib/runtime.jar` 纯净公共类）写入 `boot-image-classes.txt`，固化进 `boot.art`；确保 `lib/runtime.jar` 始终以 `speed` 编译为 ARM64 机器码；
  2. 开启 `-Xjitsaveprofilinginfo`、`-Xjitthreshold:2500` 与 `VMRuntime.registerAppInfo()`，中小型 APK（DEX `< 12 MB`）安装即编 `speed`，大型 APK 闲时由 `TIER_AOT_IDLE` 编译 `speed-profile + base.art` 并同步登记 `saidroid-cache-manifest.json`；
  3. `SdRuntime.java` 将 `serviceProcess` 无头判定前移至入口，后台服务进程跳过 `installGraphicsEnvironment()` 与 `Typeface.DEFAULT` 字库加载（立省 `350–500 ms` 与 `8–12 MB`）。

#### P0.5 Bionic Linker 4KB 按需头读取 + `bionic_*` 符号哈希拦截表 + CMake `-O2/-O3` 与符号收敛
- **改造文件**：`patches/third-party/bionic_translation.patch` (`linker.c`, `dlfcn.c`)、`native/CMakeLists.txt`
- **具体设计**：用 `pread(fd, hdr_buf, 4096, 0)` 替代整块 `.so` `calloc + read`；启动时一次性扫描兼容库 `.dynsym` 建立 4096 槽只读 `bionic_*` 哈希表，99% 重定位绕开 `dlsym(RTLD_DEFAULT)`；CMake 升级 `-Os` → `-O2 -ftree-vectorize`（热点文件 `-O3`），用 `--dynamic-list` 替代全局 `-rdynamic`。

#### P0.6 【公共组件原生化首批落地：R1 + R3 + R4】宿主遥测 `mmap` 页、预编译包清单索引与 C++ URI 启动器
- **改造模块**：
  - **R1 (`host-telemetry.bin`)**：在 `host-manager.cpp` 增加 Netlink + ConnMan D-Bus 信号 + udev 电源事件聚合器，按 SeqLock 写入 `/run/user/<uid>/saildroid/host-telemetry.bin`；`SdHostNetworkObservation`、`SdConnectivitySnapshot`、`SdNetworkStats`、`SdBattery`、`HostApi.wifi*` 统一改走 `libsdbridge.so` 零拷贝读取，彻底废除应用进程内 `ProcessBuilder(".../saildroid-network-snapshot")`！
  - **R3 (`compiled-package.bin` & `state-bits.bin`)**：新增 C++17（或可选 Rust `staticlib`）二进制 Manifest 编译器，在安装与 `rebuild_app_oat_caches.sh` 阶段产出只读 `compiled-package.bin`；`SdApkPackage` 与 `SdAppPermissions` 直接 `mmap` 查表，不再在每个进程启动时调用 `PackageParser` 与双 `AssetManager`！
  - **R4 (`saildroid-open` 原生化)**：将 `scripts/runtime/saildroid-open.py` 的 URI/MIME 匹配逻辑合入 C++17 `saildroid-launch` / `saildroid-host`，移除启动链路上的 Python 3 解释器。
  - 同步消除 `host-entry.cpp` 双 `execv` 与 `host-manager` 运行态 `SetState` 同步 `fsync`。

---

### 阶段 P1：核心架构跃迁与全系统原生化（预计收益：综合性能 78% → 90%+）

#### P1.1 引入 `saildroid-zygote64` 无头预热分叉守护进程
- **核心架构**：由 `host-manager` 守护单一 `saildroid-zygote64` 母体进程，预加载 `LD_PRELOAD` 兼容层、创建 ART VM (`-Xzygote`)、加载 `libandroid_runtime.so`、完成 `registerFrameworkNatives()`、`framework-res.apk`、`Typeface.DEFAULT` 与 `lib/runtime.jar` 核心类预热，调用 `Runtime::PreZygoteFork()` 后单线程监听 `0600` `zygote.sock`。
- **严守五大禁区**：母体严禁触碰 Wayland/`libhybris` EGL、Binder 设备 fd、应用级静态缓存类（如 `SdApkPackage.<clinit>`）、GDBus/PulseAudio 多线程客户端及应用态 seccomp；子进程 `fork()` 后在 `<45 ms` 内完成 `setsid()`、环境与包名属性注入、`PR_SET_NO_NEW_PRIVS` + seccomp 施加、`InitNonZygoteOrPostFork()`、Binder/图形栈按需绑定并直入 `handleBindApplication`。

#### P1.2 【公共组件原生化第二批：R2】原生 Qt5/QML Silica `saildroid-manager` + `libsdpackage` 全面替代 `manager.apk`
- **具体设计**：
  - 在 `host-manager` 内集成 `libsdpackage`（C++17 + `zlib`/`libpng`/OpenSSL CMS，或 Rust 静态库），统一承接 APK 验签、原生库抽取、R3 `compiled-package.bin` 生成、图标渲染与 `.desktop` 注册；
  - 新增 `native/manager/saildroid-manager`（基于 Sailfish Silica QtQuick 控件的轻量原生界面，`<220 ms` 秒开，`~18 MB` RSS），通过 Session D-Bus 调用 `host-manager` 安装/卸载/启停接口，彻底下线 `135 MB` 的 `share/manager.apk`。

#### P1.3 【公共组件原生化第三批：R5 + R6】WebView 二进制输入/Cookie 引擎 + PBO/`wl_subsurface` 零拷贝 + 封面 NEON 直出
- **具体设计**：
  1. **WebView 数据面**：按实际视口尺寸动态分配 SHM（立省 `81 MB` 虚拟空间），近期用离屏翻转 V 坐标 + 双 PBO 异步直写 SHM + 原生纹理直传；中期对标准矩形 WebView 直接复用 `sdwindow.c` 现有 `wl_subcompositor` 子表面或 `EGLImageKHR` 实现 **0 CPU 拷贝 `60 fps`**；
  2. **WebView 控制面与 Cookie（R5）**：`sdwebviewd` 集成 C++17 RFC 6265 Cookie 树 + WAL 日志，触摸滑动改走 SHM 头页 24 字节无锁二进制环；
  3. **后台卡片封面（R6）**：RenderThread 上直接 `glBlitFramebuffer` 缩小 16 倍读入 `cover_buffers` `wl_shm` + ARM64 NEON 通道重排，删除 `SdCoverSnapshot.java` 的 `9.3 MB` `int[]` 分配与三次中转拷贝。

#### P1.4 相机、GStreamer 视频与低延迟音频零冗余管线
- 删除 `camera-host.cpp:108` 与 `player-host.cpp:112` 调试哈希循环；相机预览改走 3 槽 `memfd` 环 + GPU Fragment Shader 一次性完成 NV21→RGB 与旋转 + `glTexSubImage2D` 复用纹理；GStreamer 优先硬解直出或 GPU NV12 着色；`AudioTrackHostStream` 复用成员缓冲消除每次 `write()` 的 `std::vector` 分配。

---

### 阶段 P2：框架垫片全面去反射化与 `@FastNative` 极致打磨（冲击 92%+）

1. **自动生成具体 `Stub`/接口类替代 `scripts/device/` 中的全部 `Proxy.newProxyInstance`**：覆盖 `SdActivityManagerService`、`SdWindowSession`、`SdPackageManagerService`、`SdNetworkStats`、`SdContentService`、`SdConnectivity` 等，彻底消灭本地系统调用的 `Object[]` 装箱与线性字符串分发。
2. **高频无阻塞 JNI 桥全面启用 `@FastNative` / `@CriticalNative`**：对 `SdWindowHost`、`SdBridge`（如读取 `host-telemetry.bin`、`compiled-package.bin`、帧同步通知）中不分配 Java 对象、不阻塞的短平快 C11 函数标注 `dalvik.annotation.optimization.FastNative`，将 ART JNI 调用开销从 `~110 ns` 压降至 **`~18 ns`**。
3. **清理 `bionic_translation` `libc.c` 冗余 EGL 空桩**，确保 `EGL_ANDROID_native_fence_sync` GPU 硬件围栏全链路生效。

---

## 五、四轮对抗性源码可行性与实际效果审计记录（Self-Audit Log）

为确保所有底层改造与跨语言公共组件重构在 SailDroid 真实代码库（`HEAD 8a5fa3a`）及 `bonito`（Linux `4.9.124`）上 **100% 可编译、不崩、不死锁、不破安全契约，且性能收益真实可复现**，我们执行了四轮对抗性源码精审（含第四轮**跨语言重构专项审计**），共捕获并修正 **14 处关键工程陷阱**：

### 第一轮审计：ABI 内存安全、Linux 4.9 内核限制与并发死锁审计（A1-1 ～ A1-5）

| 编号 | 初版设想 / 潜在方案 | 源码级审计发现的致命缺陷 | 审计修正后的最终工程方案 | 结论 |
| :--- | :--- | :--- | :--- | :--- |
| **A1-1** | 直接删掉 `libpthread.c:179` 的 `mincore()`，仅凭魔数解引用裸指针 | 未清零栈内存碰撞或 `destroy` 后重用已 `munmap` 旧指针会直接 `SIGSEGV` | **永不 `munmap` 的分段 `64B` Slab 池 + `(slot_idx, even_gen, keyed_magic)` 三元校验**，物理杜绝野指针解引用 | **通过** |
| **A1-2** | 在 `saildroid-zygote64` 母体提前初始化 Wayland/EGL 与 Binder | Wayland socket 多进程序列号撕裂；`/dev/kgsl-3d0` 与 `/dev/binder` `mmap` 内核态绑定创建进程 TGID | 划定 **Zygote 五大禁区**：母体绝不触碰 Wayland、EGL/GLES、Binder fd、GDBus/PulseAudio | **通过** |
| **A1-3** | 在母体直接调用 `SdRuntime.initializeFramework` 并加载 `SdApkPackage` | `SdRuntime.java:34` 会提前打开 Binder；`SdApkPackage.NAME` 在 `<clinit>` 静态缓存包名导致子进程全部串号 | 拆分为 `preForkZygoteInit()` 与 `postForkAppInit()`，子进程注入 `saidroid.package` 后才首次加载应用相关类与 `compiled-package.bin` | **通过** |
| **A1-4** | 使用 `pidfd_open` / `io_uring` / `close_range` 优化进程与 fd 治理 | 实测报告确认 `bonito` 为 **Linux `4.9.124`**，`pidfd_open_supported=false` | 严格限定在 Linux 4.9 系统调用集（`AF_NETLINK`、`inotify`、`memfd_create`、`O_CLOEXEC`） | **通过** |
| **A1-5** | GLES Guard 改用 TLS 标志，仅包裹 `bionic_eglMakeCurrent` | `runtime-egl-host.c:405-445` 当前缺失 `eglMakeCurrent`/`DestroyContext`/`ReleaseThread` 导出及 `OVERRIDE` 表项 | 补齐全部三个入口的 `bionic_*` 符号、无前缀别名及 `eglGetProcAddress` `OVERRIDE` 映射 | **通过** |

---

### 第二轮审计：ART 编译闭环、磁盘/内存权衡与图形正确性审计（A2-1 ～ A2-4）

| 编号 | 审计对象 | 深度核查与权衡分析 | 审计修正后的参数与防护措施 | 结论 |
| :--- | :--- | :--- | :--- | :--- |
| **A2-1** | `boot.art` 填入 `image-classes.txt` 构建期路径污染风险 | `prepare_api28_boot_image.sh:172` 构建时 `ANDROID_DATA=/tmp/...`，若预初始化读取环境变量的类会污染镜像静态字段 | 字节码静态分析剔除 `<clinit>` 含 `getenv`/`getProperty`/`loadLibrary`/`new Thread` 的类，并在脚本第 4 步断言无 `/tmp` 残留 | **通过** |
| **A2-2** | 大型 APK 编译耗时与 `base.art` 生成条件 | API 28 `dex2oat` 仅在提供非空 `--profile-file` 时才生成有效 `base.art`，且需在 `saidroid-cache-manifest.json` 登记 | DEX `<12 MB` 直编 `speed`；大型 APK 首轮 `-Xjitthreshold:2500` + `ProfileSaver`，闲时 `TIER_AOT_IDLE` 编 `speed-profile + base.art` 并更新缓存清单 | **通过** |
| **A2-3** | `EGL_BUFFER_AGE_EXT` 追踪位置与窗口 Resize 花屏防护 | HWUI 真正轮转的是 `libhybris` `WaylandNativeWindow` 的 3 个 GPU 缓冲，`wl_egl_window_resize` 会重建缓冲 | 在 `runtime-egl-host.c` 追踪缓冲代数，并在 `sdwindow.c:270` Resize 时回调归零，强制连续 **3 帧** 返回 `age=0` 重填三缓冲 | **通过** |
| **A2-4** | Zygote 模式下的进程权限与 seccomp 安全等价性 | 当前 `host-entry.cpp:785-797` 在进 ART 前丢弃 Capabilities、锁死 `NO_NEW_PRIVS` 并装 seccomp | 母体启动即清零 Capabilities；子进程 `fork` 后在加载任何应用代码前立即执行 `setsid`、`chdir("/")`、`NO_NEW_PRIVS` 与 seccomp | **通过** |

---

### 第三轮专项审计（新增）：公共组件跨语言重构的兼容性、JNI 陷阱与构建可行性审计（A3-1 ～ A3-5）

| 审计编号 | 跨语言重构议题 | 对抗性审计发现的潜在隐患（Why Naive Rewrites Fail） | 审计修正后的工程落地规范 | 审计结论 |
| :--- | :--- | :--- | :--- | :--- |
| **A3-1** | 能否把 `SdActivityManagerService`、`SdActivityHost`、`SdWindowSession` 也一并改写为 C++/Rust？ | **【高危负优化：JNI 跨界风暴】** 这些组件单次调用需读写十余个 `Intent`/`Bundle`/`ActivityInfo`/`LayoutParams` Java 字段。若改写为 C++/Rust，原本 `boot.oat` 内 `~2 ns` 的直接内存读写会变成十余次 `~180 ns` 的 JNI 反向回调（`GetFieldID`/`CallObjectMethod`），**反而变慢数十倍**，且易撑爆 512 槽 JNI 局部引用表！ | **严格执行“数据/I/O 下沉原生，Java 对象编排留驻 `boot.oat`”原则**：将网络/电源观测（R1）、包管理与安装器（R2）、Manifest 编译索引（R3）、启动器（R4）、Cookie/触摸环（R5）、封面缩放（R6）彻底改写为 C11/C++17/Rust；而框架状态机保留在 Java，通过**代码生成移除 `Proxy` 反射 + 强制编入 `boot.oat` `speed` 机器码**获得原生级吞吐。 | **通过（规避负优化，收益最大化）** |
| **A3-2** | 能否选用 Go (`cgo`) 改写应用进程内的网络/权限/Manifest 公共库？ | **【必现崩溃】** ① ART 依赖接管 `SIGSEGV` 实现零开销隐式空指针检查（`FaultManager`）及栈溢出检测，Go 运行时的信号处理器与协程小栈切换会直接引发 ART 致命崩溃；② Go 后台 GC 线程无法安全跨 `saildroid-zygote64` `fork()`。 | 进程内原生库**严禁引入任何带独立 GC/协程运行时的语言**；统一采用 **C11 / C++17 (`-fno-exceptions -fno-rtti`)** 或导出纯 C ABI 且配置 **`panic = "abort"` 的无线程 Rust `staticlib`**。 | **通过（100% 兼容 ART 与 Zygote）** |
| **A3-3** | R1 用 `host-telemetry.bin` 替代 `saildroid-network-snapshot` 子进程与 ConnMan D-Bus，是否会破坏蜂窝 `rmnet` 识别或泄露 Wi-Fi 密码？ | 核查 `scripts/device/tests/check-connectivity-snapshot.py` 与 `host-network.cpp:240` 发现三大硬契约：① 高通 `4.9` 内核 `rmnet_data*` 使用 `ARPHRD_RAWIP = 530`（主线为 `519`）且 `operstate = IF_OPER_UNKNOWN (0)`；② 无默认路由的 `rndis0` 共享网卡和 `rmnet_data2` (IMS) **严禁暴露**给应用；③ ConnMan 服务属性中可能含已保存的 Wi-Fi 凭据，**严禁跨边界写入共享内存**！ | 在 `host-manager` 的 C++17 遥测聚合器中 1:1 移植并单元测试验证 `530/519` + `IFF_UP\|IFF_RUNNING\|IFF_LOWER_UP` 判定、默认路由过滤及稳定 `netId (100..65535)` 映射；`host-telemetry.bin` 仅定义定长白名单字段（接口名、IP/前缀、网关、DNS、速率、状态位），物理上不存在凭据字段！ | **通过（契约与隐私 100% 保真）** |
| **A3-4** | R3 将 APK `AndroidManifest.xml` 预编译为 `compiled-package.bin`，若系统升级或 APK 覆盖安装会导致缓存失配吗？また `PackageParser.Package` 反射兼容如何保证？ | 第三方 SDK（如热修复/加固壳）有时会直接调用 `PackageManager.getPackageInfo(pkg, GET_ACTIVITIES \| GET_META_DATA)` 获取标准 `PackageInfo` 对象；若缓存未绑定 APK 与框架版本哈希，覆盖安装后可能读到旧组件列表。 | ① `compiled-package.bin` 文件头写入 `(magic, schema_ver, apk_sha256_or_mtime_size, framework_res_crc32)`，由 `host-manager` 安装/更新及 `rebuild_app_oat_caches.sh` 原子生成（`root`/`defaultuser` 只读校验），失配时自动回退构建；② `SdApkPackage` 从 `compiled-package.bin` 按需懒构造 `ActivityInfo`/`ServiceInfo`/`Bundle` 对象，对外 API 100% 兼容。 | **通过（零兼容性回退）** |
| **A3-5** | 引入 Rust 或原生 Qt5 Silica (`saildroid-manager`) 是否会破坏无 Qt / 无 Rust 环境下的 CI 构建？ | 查看 `native/CMakeLists.txt:26, 392-447`：仓库已设有 `option(SD_BUILD_QT_HELPERS ... ON)` 条件编译 `sdwebviewd` 与 `saildroid-permission-broker`。若强依赖联网 `cargo` 会导致离线 RPM 构建失败。 | ① 原生管理器 `saildroid-manager` 挂载在现有 `SD_BUILD_QT_HELPERS` 开关下，复用已探测的 `PkgConfig::QT5_PERMS` (`Qt5Quick`/`Qt5Qml`/`Qt5DBus`)，**零新增系统包依赖**；② `libsdpackage` 提供标准 C++17 默认实现（若启用 `SD_ENABLE_RUST_PARSERS=ON` 则链接离线 vendor 的 Rust `staticlib`），保证任何环境 100% 离线可编译！ | **通过（构建链平滑演进）** |

---

### 第四轮审计：≥80% 原生 Android 性能硬指标端到端数学预算核验（含公共组件原生化增益）

在同款 `bonito`（Snapdragon 670）硬件上，逐项核算合入 **底层优化 + R1～R6 公共组件原生化重构** 后的端到端表现：

#### 1. 启动时延逐阶段拆解验算（对标实测基线 `org.fossify.math` 与 `com.tencent.mobileqq`）

| 启动流水线阶段 | 当前实测耗时 (`Math` / `QQ`) | 优化与跨语言重构手段 | 优化后耗时 (`Math` / `QQ`) | 验算依据 |
| :--- | :--- | :--- | :--- | :--- |
| ① 桌面/URI 派发、宿主启动器、`RegisterHost` 与 Broker 就绪 | 桌面点击额外 `+180 ms` (`saildroid-open.py`) + 宿主固定开销 `~220 ms`（旧实测含 Java Broker 重叠 `2650 ms`） | **R4 C++17 `saildroid-open` (`<2ms`)** + S3.1 C11 Broker (`6ms`) + P0.6 单入口去 `fsync` | **`15 ms` / `19 ms`** | 全程纯 C/C++ 原生二进制 + 内存态注册 |
| ② Wayland 窗口建立与首帧前同步 | `~140 – 210 ms`（原串行阻塞在 VM 创建前） | P0.6 并行建窗 + P1.1 Zygote 子进程异步建窗 | **`14 ms` / `18 ms`** | 与主线程 `ActivityThread` 绑定并行重叠 |
| ③ `JNI_CreateJavaVM` + `boot.art` + `libandroid_runtime` + 框架/字体初始化 | `~1,850 ms` / `~1,950 ms` | P0.4 `2800` 预载类（含 `lib/runtime.jar` `speed` 固化）+ **P1.1 `saildroid-zygote64` `fork()`** | **`12 ms` / `15 ms`** | COW `fork()` + `InitNonZygoteOrPostFork` `<15 ms` |
| ④ APK Manifest/权限解析 + DEX 加载 + `.so` 动态链接重定位 | `~270 ms` / `~1,680 ms`（含 3 次 Java Manifest 重解析 + 整块 `.so` `calloc+read`） | **R3 C++/Rust 预编译 `compiled-package.bin` (`<0.8ms`)** + P0.4 `speed`/`base.art` + P0.5 Linker `pread(4KB)` & 哈希表 | **`28 ms` / `320 ms`** | 砍掉每进程 `90–260ms` Java XML 解析与 `40MB` `.so` 堆拷贝 |
| ⑤ `Application.onCreate` → 首屏网络/电量查询 → 首帧 Measure/Layout/HWUI Swap | `~950 ms` / `~2,900 ms`（含 `fork+exec` 网络快照、`quicken` 解释器、`mincore` 锁、AMS `Proxy` 反射） | **R1 `host-telemetry.bin` (`<50ns`)** + P0.1 零系统调用锁 + P0.4 原生机器码 + P2 去 `Proxy` 反射 | **`295 ms` / `1,310 ms`** | 消除启动期子进程 `fork` 与 JSON 解析，AOT 提速 6–12× |
| **总冷启动 `TTFF` 合计** | `5811.8 ms` / `6796.8 ms` | **全量合入后** | **`~364 ms` / `~1,682 ms`** | **对比 `bonito` 原生 Android 9（`~320 ms` / `~1,850 ms`）：达原生 88%–100%+！** |

#### 2. 系统与多进程内存（PSS）预算验算
- **系统级常驻/管理工具内存**：
  - S3.1 `saildroid-binder-broker`（已由 Java 改写为 C11）：`~135 MB` → **`0.16 MB`**；
  - **R2 `saildroid-manager`（由 `manager.apk` Java VM 改写为 C++17 `libsdpackage` + Qt5 Silica）**：`~135 MB` → **`~18 MB`（闲时退出后为 `0 MB`，后台安装仅 `host-manager` 增 `~2 MB`）**。
- **`com.tencent.mobileqq` 多进程家族内存（基线 `389.7 MB`）**：
  - P0.1 同步原语 Slab 池化：**`-17 MB`**；
  - **R3 `compiled-package.bin` 多进程 `MAP_SHARED` 替代各进程 Java `PackageParser` + 双 `AssetManager` 堆驻留**：主进程 + 子进程共 **`-14 MB`**；
  - P0.4 `boot.art` 预载类 + 无头 `:service` 跳过字体/图形预热：**`-22 MB`**；
  - P1.1 `saildroid-zygote64` COW 共享预热堆 + `base.art` App Image 多进程共享：**`-65 MB`**；
  - **优化后 QQ 家族总 PSS**：`389.7 MB` → **`~271.7 MB`**（优于原生 Android 9 同硬件表现）。

---

## 六、实施路线图与自动化回归验收标准（7 个独立可回滚 PR）

建议按以下 **7 个原子化 PR（S4.1 – S4.7）** 推进，每个 PR 合入前后在 `bonito` 真机运行 `python3 tools/bench-device.py --rounds 5 --compare baseline.json current.json` 及契约回归集：

1. **PR-1 (`S4.1` - Bionic 同步原语 Slab 池化与 `fdsan` 无锁扁平表重构)**：
   - 修改 `patches/third-party/bionic_translation.patch` (`libpthread.c`, `thread-identity.c`)、`native/compat/runtime-thread.c`、`runtime-fdsan.c`。
   - **门禁**：`strace -f -e trace=mincore` 稳态计数为 **0**；进程匿名 4KB 锁 VMA 下降 **>95%**。
2. **PR-2 (`S4.2` - HWUI `EGL_BUFFER_AGE_EXT` 三缓冲状态机、TLS GLES Guard 与 `SdViewRepair` 去轮询)**：
   - 修改 `native/window/sdwindow.c`、`native/compat/runtime-egl-host.c`、`generate-gles-guard.py`、`scripts/device/{SdDisplayFrames,SdViewRepair}.java`。
   - **门禁**：窗口 Resize/旋转无残影；局部动画帧 RenderThread 耗时下降 **>50%**。
3. **PR-3 (`S4.3` - 公共组件首批原生化 [R1 + R3 + R4]：`host-telemetry.bin`、`compiled-package.bin` 与 C++ `saildroid-open`)**：
   - 扩展 `native/host/host-manager.cpp` 与 `libsdbridge.so` 实现 C++17 网络/流量/电池 `mmap` SeqLock 页（退役应用内 `saildroid-network-snapshot` `fork+exec`）；实现安装期二进制 Manifest 编译器替代每次启动的 Java `PackageParser`；将 `saildroid-open.py` 合入 C++17 `saildroid-launch`/`saildroid-host`。
   - **门禁**：`check-connectivity-snapshot.py` 全用例（含 `530/519` `rmnet` 与 `rndis0` 过滤）100% 通过；应用进程启动期 `fork` 子进程数为 **0**；`apk_metadata` 阶段耗时 `< 2 ms`。
4. **PR-4 (`S4.4` - Bionic Linker 4KB 按需头读取、`bionic_*` 哈希拦截表与 CMake `-O2/-O3` 编译升级)**：
   - 修改 `patches/third-party/bionic_translation.patch` (`linker.c`, `dlfcn.c`) 与 `native/CMakeLists.txt`。
   - **门禁**：大型 Native APK `System.loadLibrary` 阶段耗时下降 **>60%**，峰值堆内存下降 `>30 MB`。
5. **PR-5 (`S4.5` - `boot-image-classes.txt` + `lib/runtime.jar` 去 `Proxy` 反射与 `speed` 固化 + `ProfileSaver`/`base.art` 闭环)**：
   - 修改 `scripts/api28/prepare_api28_boot_image.sh`、`rebuild_app_oat_caches.sh`、`SdRuntime.java`，并为 `SdActivityManagerService` / `SdWindowSession` / `SdPackageManagerService` 生成无反射 `Stub` 分发类 + `@FastNative` JNI。
   - **门禁**：`BOOT_IMAGE_LOAD_CHECK=PASS`；30s 生成非空 `primary.prof`；闲时生成 `base.art` 正常映射加载；本地 AMS/WMS 调用耗时下降 **>80%**。
6. **PR-6 (`S4.6` - `saildroid-zygote64` 预热池 + 原生 Qt5/C++ `saildroid-manager` 替代 `manager.apk` [R2])**：
   - 新增 Zygote 母体模式（`host-entry.cpp` + `SdRuntime.java` 前后切分）；新增 `libsdpackage` 与 Qt5/QML Silica `saildroid-manager`，下线 `share/manager.apk`。
   - **门禁**：`org.fossify.math` 冷启动 `TTFF < 480 ms`；`com.tencent.mobileqq` 冷启动 `TTFF < 1,980 ms`；管理器启动 `< 250 ms` 且 RSS `< 25 MB`；进程安全隔离（`no_new_privs=1`、seccomp、包名隔离）100% 等价。
7. **PR-7 (`S4.7` - WebView 二进制 Cookie/输入环 [R5]、PBO/`wl_subsurface` 零拷贝、封面 NEON 直出 [R6] 与媒体加速)**：
   - 修改 `sdwebviewd.cpp`、`SdWebCookies.java`、`SdWebEngine.java`、`sdwindow.c`、`SdCoverSnapshot.java`、`camera-host.cpp`、`player-host.cpp`、`host-audio-track.cpp`。
   - **门禁**：WebView 滚动稳定 `55–60 fps`、`setCookie` 主线程耗时 `< 10 µs`；退后台封面抓取 `< 2 ms` 且 0 大数组 GC；相机预览满 `30 fps` 且 CPU 占用降 **>60%**。

## 2026-11-30 实施记录

- Pixel 的 `0.4.0-7` 在应用的 Android 首帧提交后才允许冻结后台进程组。QQ 在后台时，同时启动的知乎和小红书切回前台后各自保持原 PID。VM 中的旧版对照复现了首帧前冻结，修正版也通过首帧后的冻结和 Wayland 唤醒用例。
- `0.4.0-7` 在应用回前台时用一份不可变的黑色 XRGB 缓冲区替换主 Wayland surface 上的旧卡片封面。VM 回归和 Pixel 上的两次计算器手势循环均确认了替换提交。QQ 实际会话里的图片返回场景仍需验收。
- S4.4 的 ELF 读取改为先读 4 KiB，程序头表超出时只补读该表。ARM64 Linux VM 中，同一份约 32 MiB 的合法测试库由读取 33,621,776 字节降至 4,112 字节，导出集合、程序头跨页、依赖组和 CFI 回归均通过。该改动在本地候选中，真机 `0.4.0-7` 的启动验收仍使用原有链接器。
- S4.4 的符号哈希表仍待实现，真实 APK 的重定位耗时待测。S4.5 的 `lib/runtime.jar` 启动映像、自动应用 AOT 与 `base.art`，以及 S4.6 的默认 Zygote 路径和整机性能基准仍待完成。

## 2026-12-01 Pixel 实机验证

- 播放小红书的一个片段时，运行时的 CPU 亲和性把 RedPlayer 软件解码线程限制在小核，线程占用接近一个完整核心。同一播放过程中，原亲和性、放开可用核心、优先大核和恢复原亲和性的提交速率依次为 10.09、20.67、30.00 和 8.79 帧/秒。优先大核时未观测到超过 100 毫秒的提交间隔。
- `0.4.0-16` 在前台软件解码持续高负载时优先使用在线大核，退到后台后恢复普通调度。三款应用同时驻留时，另一段小红书视频自动触发此策略，连续 30 秒约为 30 帧/秒。该片段刚开始的 15 秒仍有抖动，另一个未触发该策略的片段开头仍有长停顿。
- 同一台设备上，Adreno 615 处理画面合成，原生 Sailfish `droidvdec` 可完成 H.264 硬解。SaiDroid 的通用 `MediaPlayer` 仍优先使用软件解码，以保证当前应用内播放链路的兼容性。
- 安装器在 Pixel 上为测试 APK 用 `speed` 生成了 ARM64 ODEX 和 VDEX，耗时约 0.43 秒。首次启动映射了这两个文件，缓存标识与现有工具一致，QQ、知乎和小红书均保持原进程。

### 小红书 RedPlayer 硬解

- 在 Pixel 3a 的小红书 9.53.0 详情页重播科班吃货的《大缸臭豆腐》。两个完整的硬解样本均由 `OMX.qcom.video.decoder.avc` 配置输出 Surface，分别提交 3,124 和 3,126 帧。保留应用原始选项的重播也复现了硬解。
- 两次硬解的首分钟分别为 30.26 和 30.18 帧/秒，均无超过 100 毫秒的解码提交间隔。片尾前各观测到一次约 337 毫秒的间隔。应用窗口的渲染提交仍有长间隔。
- 首轮播放没有得到高通解码输出，软件渲染路径首分钟约 28.79 帧/秒，出现四次超过 100 毫秒的提交间隔。首轮日志里的两个硬解选项已为 `1`。在准备播放时重设这两个选项及恢复应用原始设置都出现了硬解，首轮解码选择仍需单独定位。
- `0.4.0-18` 重启后，RedPlayer 在两个播放器实例上都以整数 `1` 设置硬解选项。随后以 `video/avc` 创建高通解码器，配置和启动均返回成功。普通启动时也观察到 720×1280 的高通内核解码会话，输出计数在 38.17 秒内增加了 1,198 帧。
- 诊断重播中，首分钟高通输出为 30.29 帧/秒，无超过 100 毫秒的间隔。按同一个首帧时刻对齐后，详情页 Wayland 窗口首分钟提交约 7.59 帧/秒，并有 356 次超过 100 毫秒的提交间隔，最长 592 毫秒。
- 以只读方式检查首轮留下的 103.867 秒视频缓存，普通启动重播时打开了同一个 720×1280 AVC 文件。旧日志可确认首轮没有收到高通解码输出。重走手动搜索入口时仍使用高通硬解，首轮选路或早期初始化的具体触发条件尚未复现。RedPlayer 诊断仅在指定应用显式启用时加载。

### 小红书详情页与首次播放

- 慢速样本每分钟仍收到约 3,360 次 Wayland 帧回调。用普通链接器开启详细 Android 日志复现时，详情页开头 15 秒约 8.69 次窗口提交/秒，Android 主线程约占用 77% 的一个核心。两次线程采样位于 `VideoFeedItemView.onLayout`，另一次位于 XYCanvas 初始化和绘制。
- 小红书随 APK 提供的 `libj2v8.so` 导出了 `_setFlags`，慢速进程却未映射该库。实际 DEX 的加载代码忽略了库加载的布尔返回值，仍将 J2V8 标为已加载，后续进入反复的 JNI 异常重试。`0.4.0-19` 通过应用自身的类加载器加载随附库，普通和详细日志重播均未再出现这项异常。
- `0.4.0-19` 的首分钟窗口提交约 35.18 帧/秒，间隔第 95 百分位为 39.58 毫秒。点进同一篇详情后，H.264 在约 0.54 秒时已被识别，高通第一次向输出 Surface 提交却在约 6.54 秒。创建两个解码器时均记录到缺少 `media.resource_manager`。Android 等待服务超时后，实际 OMX 解码器约 0.2 秒内开始出帧。
- 私有 Binder 的服务注册表不提供 `media.resource_manager`。确认使用私有驱动后加载的兼容库让 Stagefright 直接使用既有的无资源管理器路径，保留真实 OMX 解码。运行时 JAR、ART 编译输入、Bionic 链接器和媒体二进制沿用前版字节。
- `0.4.0-20` 在同一段视频的诊断重播中，`OMX.qcom.video.decoder.avc` 向 Surface 提交首帧的时间从点击后 6.54 秒降至 1.30 秒。普通启动也启用了该路径，高通内核解码输出约为 30 帧/秒。
- 普通启动的早期开屏还会等待详情页布局。Wayland 收到请求后约 13–24 毫秒即回复，长间隔多数发生在应用发起下一次请求之前。使用真机 profile 编译后，详情页首次窗口提交从约 1.42 秒提前到 1.17 秒，首分钟平均 34.71 次窗口提交/秒。独立截图在点击后 1.74–3.16 秒的采集区间内已显示视频，后续截图里人物和字幕均在变化。
- `speed` 全量预编译的普通启动复测更慢，详情页首次窗口提交约 2.21 秒。测试恢复到较快的 `speed-profile` 缓存。
- `0.4.0-21` 重启后普通启动重播同一片段，进程实际映射 `speed-profile` 生成的 OAT 文件，且未记录 J2V8 JNI 缺失或媒体资源管理器超时。高通解码约 29.90 帧/秒，窗口首分钟平均 34.54 次提交/秒。
- 从触摸开始计时，`0.4.0-21` 详情窗口在 1.64 秒首次提交，约第 4 秒进入稳定提交。起步最大间隔 628 毫秒。高通开始出帧后的第 15 至 60 秒，窗口平均 35.51 次提交/秒，最长间隔 58.33 毫秒。
- 常规迭代在设备验收通过后清理被替换的构建包、AOT 传输副本和失败的构建目录，保留当前版本及可复核的记录。

### Activity 进入与返回

- `0.4.0-20` 小红书图文进入详情的首个窗口提交约为 1.39 秒，随后出现约 670 毫秒间隔。返回 Explore 的首个提交约为 0.46 秒，随后出现约 232 毫秒间隔。
- 公共窗口层只在新表面或再次进入可见状态时要求报告首帧，重复布局不再触发相同的 Wayland 几何更新。上一页的停止和销毁移出持有窗口会话锁的绘制回调，保留新页面先绘制、旧页面再退出的顺序。主机 Activity 和无头 Wayland 回归已验证这些路径。
- `0.4.0-21` 小红书 Explore 打开图文详情的首次窗口提交为 1.87 秒，最大间隔 649 毫秒。返回 Explore 为 0.62 秒，最大间隔 207 毫秒。两轮测试的推荐流呈现了不同笔记，数值分别记录各自的真机基线。
- `0.4.0-21` 知乎在重启后冷启动进入推荐页。推荐卡片及热榜入口均收到 Wayland 触摸，画面停留在原页，未观察到内容页 Activity。阻塞时主线程在等待 futex。QQ 到达登录页，会话切换需要有效登录态才能验收。
- 酷安 16.7.4 在 `0.4.0-20` 和 `0.4.0-21` 普通启动时，均在 `libnesec.so` 访问宿主 `libsdstrictmath-fdlibm.so` 的 ELF 信息时崩溃，故障地址等于记录中的宿主基址加已重定位的地址。真机导入表显示它已绑定 Bionic 的公开迭代接口，独立 ELF 测试也验证该接口只枚举实际的 Android 装载对象。应用启动兼容仍待解决。

### 前十秒追踪与清栈复测

- `0.4.0-22` 在普通启动后通过应用控制套接字开启计时。重播同一段《大缸臭豆腐》时，详情窗口在按下后 1.546 秒、松手后 1.414 秒首次提交。松手后 130 毫秒发起 Activity 请求，旧页暂停耗时 135 毫秒，从事务入队到确认新页启动耗时 673 毫秒，从新页请求首次布局到首次提交耗时 454 毫秒。
- 前十秒详情窗口每秒提交数为 0、1、2、10、32、36、34、36、34、33。帧间隔第 95 百分位为 52.3 毫秒，最大 700 毫秒。EGL 提交调用最长 35.1 毫秒，Wayland 请求到回调最长 39.1 毫秒。700 毫秒的间隔内只观察到一次帧请求和回调。高通内核继续出帧，约为 30.3 帧/秒。
- 前四秒主线程发生 676 次 major fault。主线程在第一秒触发 4,264 个 VDEX 页缓存插入，包含内核预读页。对同一片段预读这 4,264 个页后，第一次点击前的驻留页由 2,146 增至 4,264。试验的首秒 VDEX 插入降到 1,455，详情首帧却为 1.616 秒，最长帧间隔升到 967 毫秒。预读试验未作为默认策略。
- `0.4.0-22` 返回小红书首页时，搜索页在点击后约 584 毫秒先提交一帧，首页约在 874 毫秒提交。首页提交后，详情和搜索两次销毁通常仍在主线程执行，这轮分别耗时约 166 和 91 毫秒。清栈回归涵盖已排队的显式关闭和结果回调，中间页保持关闭流程，由最终保留的页面恢复和绘制。
- `0.4.0-22` 知乎冷启动先显示推荐页占位，列表完成加载后，从公开问题卡片进入正文，再通过页面返回键回到推荐流。新内容队列首帧约 1.32 秒，返回推荐页队列首帧约 0.39 秒。旧版点击无响应的问题在这次流程中未复现。
- 酷安第一处故障的地址已与 fdlibm 的 GNU 哈希表对应。使用只读动态段重建后，ARM64 装载测试验证了相对动态地址、导出和 StrictMath 行为。原版酷安在真机越过该点，随后在 `libnesec` 的初始化中跳到了低地址 `0xc15f0`。该值与库内可执行段的相对位置吻合，尚缺少生成该指针的调用证据。
- `0.4.0-23` 在普通入口重播同一段视频，详情首帧为按下后 2.231 秒、松手后 2.098 秒。应用在按下后 335 毫秒请求切换，旧页暂停耗时 136 毫秒，从入队到确认启动耗时 1.079 秒，首次布局请求至首帧耗时 589 毫秒。前十秒每秒窗口提交数为 0、0、2、0、1、3、14、34、30、37。帧间隔第 95 百分位为 117 毫秒，有 7 个间隔超过 100 毫秒，最长 1.374 秒。高通解码约 30.26 帧/秒。
- 同一段视频返回首页时，`0.4.0-23` 的首页首帧约为 0.66 秒，`0.4.0-22` 为 0.87 秒。新版只恢复首页，仍交付原来的 Activity 结果，并在首页完成绘制后销毁两个离开的页面。
- 在 `0.4.0-23` 上，另一篇知乎内容也通过进入正文和返回推荐流，首个目标队列提交分别约为 1.16 和 0.46 秒。运行时使用标准错误描述符记录诊断，应用重定向 Java 日志时仍能抓到触摸阶段及线程转储，测试结束时主线程已响应诊断。
- `0.4.0-23` 继续复现酷安的第二处故障，原版 APK 在显示首帧前退出。单独的 ARM64 测试发现 SailDroid 的公开 `dladdr` 路径与 Android 9 行为有差异，当前没有证据将该差异与新跳转故障关联。

### Activity 创建、首轮布局与 ART 应用映像

- `0.4.0-24` 普通启动重播同一段《大缸臭豆腐》。从事务入队到 Android 客户端开始执行为 56 毫秒。系统的 `LaunchActivityItem` 创建阶段为 621 毫秒，其中主线程耗用约 285 毫秒 CPU。创建回调返回到验证 Activity 已恢复为 85 毫秒。
- 从首次 relayout 到布局完成为 308 毫秒，从布局完成到首次提交为 123 毫秒，实际 EGL 提交为 4.5 毫秒。一次布局诊断采到主线程正在解析收藏按钮的矢量绘制资源。创建阶段的线程转储超时，现有记录只能给出完整创建阶段的耗时。
- 两次使用原缓存的普通重播，按下至详情窗口首帧分别为 1.717 和 1.716 秒。后一次高通解码约 30.21 帧/秒，前十秒有 6 个帧间隔超过 100 毫秒，第 95 百分位约 49 毫秒，最长 833 毫秒。首帧低于一秒的目标尚未达成。
- 按 profile 生成的应用映像被当前 ART 拒绝。手机上的独立对照进程打印了错位的两个位置，映像比较到 `base.apk!classes23.dex`，类加载器当前元素是 `org.apache.http.legacy.jar`。镜像验证按解析顺序裁去应用 DEX，采集侧却倒序收集了元素。
- 修复保持 ART 的类路径相等检查，并按访问顺序收集 DEX。手机隔离对照中，未修改库拒绝相同映像，修复库保持 `base.art` 映射。该构建的控制库与手机当前库的二进制不同，修复库相对当前库少三项弱符号。手机继续使用此前通过验证的 ART 和应用缓存。
- 酷安原版普通启动中，已直接读到 `libnesec` 相对槽位 `+0xcb228` 在崩溃前存有相对跳转地址 `0xc15f0`。该槽位在 ELF 的零填充区，静态重定位表未包含它，同一运行时调用点先进入库内分支。尚未捕获填充槽位的写入方。

### V25 工程复核与应用映像配对实测

- V25 纳入通过 ABI 验证的 DEX 顺序修复。原发布库的重建对照除 GNU build ID 外逐字节相同，修复库保留全部 8,393 项导出与动态依赖。隔离夹具使用相同 APK 和映像验证成功装载，使用错误共享库时仍触发拒绝。
- V25 纳入批量组件查询快照。Track B 验证查询内状态一致、原子替换后下一次查询可见，Activity 生命周期回归通过。首帧分析器限定单次触摸对应的 Activity 与窗口，按队列、缓冲代次和线程配对提交，线程 CPU 差值仅使用同一线程的标记。
- 同一 V25 及同一套 ODEX/VDEX 上，对《大缸臭豆腐》只切换 `base.art`。关闭组和开启组普通启动都成功播放，进程映射确认分别为 `false` 和 `true`。首帧从按下计为 1.440 秒和 1.495 秒，从松手计为 1.334 秒和 1.364 秒。创建阶段为 538 和 566 毫秒，布局为 341 和 283 毫秒。前十秒均有 5 个间隔超过 100 毫秒，最长分别为 699 和 678 毫秒。第一轮发布缓存的普通启动基线为 1.380 秒。
- 已完成应用映像的兼容验收。此次配对未观察到切页首帧收益，测试后恢复默认应用缓存。创建阶段与首屏工作仍是首帧优化的主要预算项。

### V26 主线程调用与开播空档

- 在同一台 Pixel 上用 SailDroid 普通入口重播科班吃货的 1:43《大缸臭豆腐》。一次完整调度采集验证了 692 毫秒的窗口空档。主线程使用 473 毫秒 CPU，负责该窗口的 RenderThread 使用 8 毫秒 CPU，高通 FBD 计数从 0 增至 25。进程到空档的第 503 毫秒才请求下一帧，约 18 毫秒后收到 Wayland 回调。另一个 569 毫秒空档在请求之前完成至少 12 个高通解码输出，主线程运行 450 毫秒，EGL 交换耗时 2.5 毫秒。FBD 计数只证明解码器完成输出。
- 同一次调度记录中，Activity 创建用时 516 毫秒，主线程运行约 355 毫秒，另有 72 毫秒等待调度和约 69 毫秒不可中断或可杀死等待。首次 relayout 到全局布局回调用时 292 毫秒，其中主线程运行约 247 毫秒。创建和布局阶段分别有 1,607 和 709 个归属于应用 VDEX 的页缓存插入，主要落在 DEX 代码区。插入计数包含预读页，不能用来推算缺页阻塞时长。
- 单线程诊断回放的创建阶段为 478 毫秒。22 个有效调用栈中有 19 个位于 `DetailFeedActivity.onCreate`。栈时间边界将这次 `onCreate` 夹在 395 到 428 毫秒之间，涉及详情控制器挂接、`VideoFeedProxyImpl.createDetailFeedV2Linker` 和资源加载。首屏布局的 13 个样本全部位于 `ViewRootImpl.performLayout`，六个包含 RecyclerView 创建条目，五个包含绑定条目，两个在同步可见性通知。首屏之后 1.5 秒的 66 个样本中有 30 个包含 `uxc.p0.invoke`，这一回调在两个延迟请求的空档里反复出现。
- SailDroid 现在为进程显示配置保留非零序号，只有有效配置变化才会推进序号。此前每次启动提交的序号都是零，API 28 会将其视为新配置并进入全局资源更新，可能重发应用回调。配置修复前采到 `XhsApplication.onConfigurationChanged`，修复后的诊断回放未再采到该调用。Java 回归覆盖调用方修改副本、显示尺寸变化和真实语言变化。单次主线程采样要求显式请求并启用帧时序。
- 装机后的 V26 普通回放从按下到详情窗口首帧为 1.765 秒，高通约 30.25 帧/秒。另以相同持续时间对两个编译缓存交替各测两轮。对照首帧为 1.662 和 1.178 秒，定向编译为 1.221 和 1.325 秒。运行映射核验了每轮实际使用的 ODEX/VDEX。定向配置将采样选中的 11 个方法从 0 个编译提升到全部编译，ODEX/VDEX 合计增加 88,512 字节。
- 对照的前四秒最长窗口间隔为 1,254 和 517 毫秒，定向编译为 590 和 1,561 毫秒。两组前十秒的窗口间隔第 95 百分位接近。候选的首帧中位数较短，开播连续性没有复现同向收益。1,561 毫秒那轮中主线程在 futex 等待点至少停留约 1 秒，期间高通输出计数在 13 暂停。该样本无法识别锁持有者或区分解码供给停顿和下游回压。
- 额外的启用诊断回放中，采样到的最长同一 futex 等待约 46 毫秒，约一秒的等待未复现。四轮结果保留原始普通入口数据，诊断回放不纳入性能对照。手机恢复 V26 默认应用缓存，并保留配置序号修复。

### `onAttach` 的入口与返回配对

- 同一台 Pixel、同一 APK 和默认应用缓存做了两次独立采集。诊断 ART 只记录发起追踪的主线程，分别取得 1,407,396 和 1,415,132 条双时钟事件，无缓冲区溢出。两个记录均从真实 Android `LaunchActivityItem` 内配到 `DetailFeedActivity.onCreate`、`di9.d0.onAttach` 和视频 Linker 的正常返回，目标范围内没有补栈修复。ART 方法追踪对这个应用启用了解释执行，下面数值属于诊断回放。

| 诊断范围 | 第一轮墙钟总耗时 / 独占（ms） | 第二轮墙钟总耗时 / 独占（ms） |
| --- | ---: | ---: |
| `di9.d0.onAttach` | 2454.781 / 0.519 | 3514.259 / 1.155 |
| `VideoFeedProxyImpl.createDetailFeedV2Linker` | 1188.265 / 0.869 | 1550.247 / 1.868 |
| Linker 内同步 Rx 信号回调 | 1178.663 / 6.090 | 1538.971 / 6.696 |
| `onAttach` 内 `XhsActivity.getResources` | 204.968 / 0.364 | 389.487 / 0.551 |
| 上述资源路径内 `SplitInstallHelper.loadResources` | 182.688 / 0.090 | 345.410 / 0.140 |

- 独占时长扣除直接子调用。Rx 行以嵌套回调覆盖的并集为总耗时，以匹配回调的独占时长之和为独占值。资源查找与 Rx 可重叠。按先归资源的口径拆分，资源占 `onAttach` 的 8.35% 和 11.08%，余下的同步信号回调子树占 49.33% 和 46.37%。在 Linker 内，两轮同步信号的并集均覆盖约 99.2% 的 Linker 墙钟时间。
- 两轮都在 `onAttach` 中配到 10 次 `getResources`、10 次 SplitInstall 资源辅助调用和该资源路径下 60 次 `File.exists`。相关 JNI 包装合计仅 2.339 和 4.422 毫秒。较大的解释执行账单包含路径合法性扫描和普通运行可用的 ART 字符串 intrinsic。资源代码读取当前 APK 资产和可变化的 split 文件状态。
- APK 字节码确认 `go7.o.attach` 显式检查主线程，随后挂接 View 和子状态。部分 Rx 回调创建视频 presenter 并挂接子组件，部分服务的同步返回值决定同一次订阅的分支。两轮 SailDroid resolver 代理各 68 次调用，独占仅 1.183 和 1.490 毫秒，同资源路径无交集。类型化转发候选通过六类网络 ID、非 DNS 转发、原异常和一次性后台 prime 的隔离测试。配对证据将它限定为兼容层微优化，尚无可由运行时后移的主导调用得到验证。
- 关闭诊断后，以同一台 Pixel、同一启动周期、同一 V26 包和 ODEX/VDEX 再从普通入口重播该视频。两次前测首帧为 1.736 和 1.430 秒，复测为 2.176 秒。三次在按下后前十秒均出现 6 个超过 100 毫秒的窗口提交间隔，高通约 29.69–29.91 帧/秒。保留原 V26 生产包和默认应用缓存，试验 ART 和运行时 JAR 已从手机移除，包校验通过。

- 对 2.176 秒的普通回放按阶段重查调度计数。创建和布局合计 1,306 毫秒，主线程占用 480 毫秒 CPU。两个阶段内完整落入采集边界的样本覆盖了 493 毫秒可运行队列等待。资源加载也出现了主缺页和 `filemap_fault`。
- 同一台 Pixel、同一 V26 及同一 ODEX/VDEX 使用普通入口复播，仅在两轮实验中将已验证的 UI 主线程从 `nice -4` 临时调到 `-8`，按下 4 秒后恢复。对照首帧 1.752、1.173 秒，实验首帧 1.191、1.014 秒。第二对的阶段内可运行等待均为约 28 毫秒，两个阶段的主缺页样本计数由 51 降为 10。最后恢复默认优先级再测为 1.405 秒。这个试验保留了优先级和页面驻留两个待隔离因素，手机保留原策略，包校验通过。

### 主缺页定位与定向 VDEX 预读

- 在 Pixel 上用 Linux 主缺页采样逐条记录 XHS 主线程的故障地址、指令位置和单调时间。测试文件三个已知偏移全部匹配。两轮普通入口训练用同一 V26 缓存，首屏布局完成前分别落到当前 `base.vdex` 403 和 136 次主缺页。点击前驻留位图与实际缺页交集得到 68 个重复缺页，合计 272 KiB，其中 52 页完全位于 DEX 代码区。第二轮中有 66 个目标页的缺页紧随主线程从 D 类等待后再次运行，两段事件对齐的等待合计约 81 毫秒。
- 两组反序对照都在 XHS 退出后仅对同一 VDEX 给出逐文件冷缓存建议。都从普通入口重播同一视频，保持默认优先级。只读入未驻留的目标页，后台读耗时约 17–25 毫秒。两个对照在布局结束前分别出现 53 和 57 次目标页主缺页，实验两轮均为零。首帧中位数从 1.846 秒到 1.562 秒，前十秒的最长窗口间隔中位数从约 680 毫秒到 604 毫秒。
- 不主动逐出 VDEX 页缓存的普通复测中，预读将目标缺页由 62 次降至零，首帧从 1.516 秒到 1.651 秒，全部早期 VDEX 缺页由 422 增至 433。两个状态下都证明了目标页控制生效，首帧收益仅在这次可复现的冷缓存对照中出现。保留默认运行时和策略，包校验通过。
- 两轮训练共有 237 次主缺页来自 `ClassLinker::ResolveMethodExceptionHandlerTypes` 读取 DEX `code_item.tries_size` 的同一条指令。其中 231 次读到零。对 23 个 DEX 的实际声明方法构建并验证了 183,500 字节的索引原型，覆盖 1,116,241 个无异常处理项的方法体。索引只对已校验的同一份 VDEX 表示可提前返回的零值，含处理项和未覆盖的方法须走原查询。原型仅离线核验，尚未接入 ART。

### VDEX 无处理项索引的 ART 试验接入

- 首版选取实际采到的 181 个方法和代码项偏移，覆盖 17 个 DEX。受信任发布器在启动前校验新建的 root 只读 VDEX 副本完整 SHA-256，并重新读取每条候选的 `tries_size`。运行时用实际映射 fd 的设备、inode、尺寸和时间戳绑定索引。类链接时再核对 DEX 的边界、校验字段、实际方法和代码项偏移。关联随 OAT 对象销毁清除，OAT/VDEX 布局和原动态符号均保留。
- Astra 复核后，在隔离 ARM64 SDK 夹具中对照发布 ART、候选禁用和候选启用。启用时实际执行索引快速返回，审计用 ART 自身的 accessor 对命中独立检查。候选开关的 27 条有序记录一致，缺失的 catch 类型先解析失败，随后合法类型成功并返回 42。原异常对象、`finally` 次数、跨 DEX 和无代码方法一致。损坏绑定、错误 DEX 校验字段、错误代码项偏移、同名同尺寸换 inode、同 inode 写后恢复原字节、缺少 OAT 均验证回退。
- 同一台 Pixel 普通入口重播同一片段，用同一临时 ART 库和同一个实际只读 VDEX inode 比较开关。每次切换都重新启动应用并核对实际 PID 的绑定与命中标记。冷组仅在启动前对该 VDEX 给出逐出建议，自然组省去这一步。181 个目标方法的冷缓存对照中，已索引方法在 `tries_size` 指令的主缺页 72 次降至零。同一批页仍有 73 次缺页由该指令读取其他方法触发。覆盖扩大到同一批页上 6,600 个已校验的零值方法后，这些页的冷组总缺页从 17 次降至 3 次。

| 索引覆盖 | 缓存 | 布局前主缺页 | 点击后四秒主缺页 | 首帧（秒） | 前十秒大于 100 ms 的窗口间隔 |
| --- | --- | ---: | ---: | ---: | ---: |
| 181 个方法 | 冷 | 203 → 199 | 359 → 314 | 1.290 → 1.278 | 6 → 5 |
| 181 个方法 | 自然 | 1 → 4 | 2 → 164 | 1.076 → 1.146 | 6 → 6 |
| 6,600 个方法 | 冷 | 22 → 37 | 131 → 186 | 1.403 → 1.653 | 5 → 6 |
| 6,600 个方法 | 自然 | 53 → 5 | 54 → 151 | 1.264 → 1.021 | 12 → 8 |

- 每格是一对关／开的普通启动回放。扩展索引的自然缓存一对显示出首帧和窗口间隔改善，冷组没有复现同向收益。试验验证了目标缺页消除，尚未建立稳定的端到端收益。
