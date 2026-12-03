# SailDroid (`codex/saidroid-s4-next` @ `0f97ecf`) 全栈深度代码审查报告

## 一、审查范围与总体评估

本次审查针对当前分支 `codex/saidroid-s4-next`（与 `main` 同处于 `0f97ecf`）全部核心实现展开逐行精读与跨层交叉核验，覆盖：
1. **原生宿主与沙箱层**：[host-manager.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-manager.cpp)、[host-entry.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-entry.cpp)、[saildroid-app.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/saildroid-app.cpp)、[host-api.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-api.cpp)、[host-hardware-bridges.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-hardware-bridges.cpp)、[app-filesystem-policy.hpp](file:///Users/zerox/WorkSpace/saildroid/native/host/app-filesystem-policy.hpp)、[kernel-caps.hpp](file:///Users/zerox/WorkSpace/saildroid/native/host/kernel-caps.hpp)
2. **Bionic 转译、兼容桥与窗口层**：[bionic_translation.patch](file:///Users/zerox/WorkSpace/saildroid/patches/third-party/bionic_translation.patch)（`linker.c`、`dlfcn.c`、`libpthread.c`、`thread-identity.c`、`props.c`）、[runtime-sandbox-path.c](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-sandbox-path.c)、[runtime-shared-dex.c](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-shared-dex.c)、[runtime-vulkan-host.c](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-vulkan-host.c)、[runtime-egl-host.c](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-egl-host.c)、[runtime-host.c](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-host.c)、[sdwindow.c](file:///Users/zerox/WorkSpace/saildroid/native/window/sdwindow.c)、[sdactivate.c](file:///Users/zerox/WorkSpace/saildroid/native/window/sdactivate.c)
3. **多媒体、权限守护与 WebView 层**：[codec-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp)、[player-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/gstreamer-player/player-host.cpp)、[camera-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/droid-camera/camera-host.cpp)、[broker.cpp](file:///Users/zerox/WorkSpace/saildroid/native/permissions/broker.cpp)、[sdwebviewd.cpp](file:///Users/zerox/WorkSpace/saildroid/native/webview/qt-helper/sdwebviewd.cpp)、[webview-bundle-preload.c](file:///Users/zerox/WorkSpace/saildroid/native/webview/qt-helper/webview-bundle-preload.c)
4. **Java API 28 框架服务层**：`scripts/device/Sd*.java` 全套进程内系统服务
5. **Material 3 管理中心、RPM 生命周期与自动化测试门禁**：`scripts/device/org/saildroid/manager/*`、`scripts/packaging/*`、`tools/run-tests.py` 及 62 个测试套件

> [!IMPORTANT]
> **总体结论**：当前 `0.4.2` 版本在真机主路径（7 款主流/内置应用冷启、AOT、基础窗口合成与管理中心交互）上表现稳健，但在**同 UID 多应用安全隔离边界、Zygote 分叉后 ART 内部线程/JIT 完整性、M3/M5/M6 新增模块的深水区边界以及跨机型/跨版本 RPM 升级生命周期**上，仍存在 **12 项 P0 级缺陷、18 项 P1 级缺陷、8 项未完成/半成品功能点与 10 项高收益性能/功耗优化空间**。

### 问题分布概览

| 维度 | P0（致命/高危） | P1（严重缺陷） | P2/P3（优化/完备性/测试盲区） | 代表性核心风险 |
|---|:---:|:---:|:---:|---|
| **安全与沙箱隔离** | 5 | 4 | 2 | 权限 Broker 自授权与伪造 Manager、纯 Java 与 `bionic_open` 绕过 Tier-2 沙箱、MediaStore SQL 注入删相册、跨应用拉起私有 Activity |
| **运行期崩溃与并发** | 5 | 8 | 3 | Zygote 缺失 `-Xzygote` 且 `post_fork` 符号失效、`libpthread` `settstack` 拼写与缺 `*attr`、加壳 `DexFile` 16B 堆越界、`sdwindow`/`codec-host` UAF |
| **未完成 / 半成品功能** | — | — | 8（含 3 项关联 P0/P1） | 视频编码管线写反、`MediaCodec` 异步回调空置、`AMediaCodec` 前缀未接线、`SdSensorService` Binder 返回 0 传感器、`SdAppPermissions` 漏放行定位权限 |
| **打包、升级与测试门禁** | 2 | 3 | 4 | 同版本升级 `%pre` 被常驻权限服务锁死、Ubuntu 24.04 `ICU 73`/`glibc 2.38` 依赖外泄、`rpm -e` 残留失效服务、62 套件对 Manager/Broker 零运行覆盖 |
| **性能与息屏功耗** | — | 3 | 10 | 后台单应用每秒 5 次 `poll` 唤醒、Surface 解码 4 重内存拷贝、`SdMediaProvider` 每次查询全盘 `realpath`、`SdQqListPrefetch` 超 800 节点每秒空转 |

```mermaid
flowchart TD
    subgraph Security["同 UID (defaultuser=100000) 隔离薄弱面"]
        A["不可信 Android 应用"] -->|"直连系统 D-Bus SetPermissions"| B["root 权限 Broker (P0-1)"]
        A -->|"写 /run/user/100000/saildroid/*.json"| B
        A -->|"Java FileInputStream -> glibc libjavacore"| C["绕过 Tier-2 路径沙箱 (P0-2)"]
        A -->|"写 shared-registry/intents.json"| D["跨应用 URL/OAuth 劫持 (P0-3)"]
        A -->|"selection 注入 0) OR (1=1"| E["SdMediaProvider 越界删相册 (P0-4)"]
    end
    subgraph Runtime["运行期与打包关键风险面"]
        Z["sd-zygote 未传 -Xzygote + post_fork 符号缺失 (P0-6)"] --> Z1["子进程 GC/Finalizer/JIT 线程缺失 & debuggable 必崩"]
        R["saildroid-permissions.service 常驻"] --> R1["同 release_id RPM %pre 检活锁死升级 (P0-11)"]
        U["Ubuntu 24.04 构建容器"] --> U1["RPM Requires 混入 libicu73 / glibc>=2.38 (P0-12)"]
    end
```

---

## 二、P0 致命缺陷与高危安全漏洞（12 项）

### P0-1 [Security] SFOS 权限 Broker 允许任意应用直接 `SetPermissions` 自授权，且可伪造 `org.saildroid.manager` 篡改全机权限
- **位置**：[broker.cpp](file:///Users/zerox/WorkSpace/saildroid/native/permissions/broker.cpp#L141-L179)、[broker.cpp](file:///Users/zerox/WorkSpace/saildroid/native/permissions/broker.cpp#L480-L506)、[org.saildroid.Permissions.conf](file:///Users/zerox/WorkSpace/saildroid/native/permissions/org.saildroid.Permissions.conf#L5-L8)、[app-filesystem-policy.hpp](file:///Users/zerox/WorkSpace/saildroid/native/host/app-filesystem-policy.hpp#L244-L253)
- **问题详情**：
  1. **直接自授权绕过弹窗**：`org.saildroid.Permissions.conf` 允许默认上下文任何本地进程发送消息，`SetPermissions` 调用 `identifyCallerOrManager()`，而该函数第一行 `if (identify(message, bus, targetPackage, targetOwner)) return true;` 对应用自身直接放行。任意第三方 APK 只需发一条系统 D-Bus 调用（或反射 `SdPermissionController.nativeSetPermissions`），即可将自身 `CAMERA`、`RECORD_AUDIO`、`WRITE_EXTERNAL_STORAGE` 永久写入 `/var/lib/saildroid-app-permissions/<pkg>.properties` 为 `granted`，100% 绕过 Lipstick 原生弹窗。
  2. **伪造管理中心会话**：`verifyRunningSession()` 通过读取 `/run/user/100000/saildroid/*.json` 判断调用者是否为 `org.saildroid.manager`，而所有应用均以 UID `100000` 运行在同一 `saildroid-host` 可执行文件下，且 Landlock 显式授予了 `$XDG_RUNTIME_DIR/saildroid` 的 `rw_dir | rw_file` 权限。恶意应用写入一个包含自身 `pid` 与 `start_ticks` 的 `org.saildroid.manager-fake.json` 即可冒充管理中心篡改任意应用权限。
- **修复建议**：
  1. `SetPermissions` 严禁对普通应用放行（删除 `identify()` 分支，仅限经受信凭据验证的管理中心或 root CLI 调用）；同时在 [SdAppPermissions.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdAppPermissions.java#L342-L348) 中禁止应用可写 `data/saildroid-runtime-permissions.properties` 覆盖 SFOS `denied` 状态为 `granted`。
  2. 将会话注册表移入应用只读目录（仅 `host-manager` 可写），将每应用 `window-*.sock` 隔离到子目录 `/run/user/<uid>/saildroid/apps/<pkg>/`。

### P0-2 [Security / Bug] 双层文件系统沙箱双向失守：Tier-2 被纯 Java I/O 与覆盖失效的 `bionic_open` 完全穿透，Tier-1 Landlock 写错路径致存储与权限损坏
- **位置**：[runtime-sandbox-path.c](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-sandbox-path.c#L256-L301)、[runtime-sandbox-path.c](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-sandbox-path.c#L363-L370)、[sdbridge.c](file:///Users/zerox/WorkSpace/saildroid/scripts/device/sdbridge.c#L291-L298)、[app-filesystem-policy.hpp](file:///Users/zerox/WorkSpace/saildroid/native/host/app-filesystem-policy.hpp#L205-L243)
- **问题详情**：
  1. **Tier-2（Linux 4.9–5.12，含当前 Pixel 3a XL）三大穿透口**：
     - **纯 Java I/O 零拦截**：`libjavacore.so` / `libopenjdk.so` 直接链接宿主 glibc `libc.so.6`，`new FileInputStream("/home/defaultuser/.ssh/id_rsa")` 不经过任何 `bionic_*` 函数，100% 绕过 `runtime-sandbox-path.c`。
     - **`bionic_open` / `bionic_fopen` 钩子从未生效**：`libsdcompat.so` 经 `LD_PRELOAD` 先于 `libc_bio.so.0` 初始化，`dlsym("libc_bio_set_apply_path_overrides_func")` 返回 `NULL`；随后 `sdbridge.c:298` 加载 `libc_bio.so.0` 时执行 `set_paths(private_system_font_path)` 覆盖了唯一的回调槽位。
     - **`sd_openat_check` 超长相对路径 Fail-Open 与未初始化栈内存**：传入合法 `dirfd` + 4000 字节 `././../.ssh/id_rsa` 时，`snprintf(combined, PATH_MAX, ...)` 溢出后直接落入第 300 行 `return 1;`（放行）；且第 256–265 行当 `normalize_lexical()` 返回 `0` 且目标不存在时读取未初始化栈数组 `norm[0]`。此外 `unlink*`/`rename*`/`symlink*`/`stat*`/`freopen*`/`scandir` 均未包装。
  2. **Tier-1（Linux ≥ 5.13 Landlock）路径失配**：`rw_paths` 写成了不存在的 `"/home/art/shared"` 和 `"/home/art/profiles"`（真实路径为 `"/home/art/data/shared"` 与 `"/home/art/data/cur_profile/<pkg>"`，见 [host-entry.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-entry.cpp#L410-L419)），且 `ro_paths` 漏掉了 `"/var/lib/saildroid-app-permissions"`，导致新内核设备上共享存储与权限读取直接 `EACCES`。
- **修复建议**：
  1. 修正 `app-filesystem-policy.hpp`（及 [host-manager.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-manager.cpp#L1885)）中的真实目录路径，补入 `"/var/lib/saildroid-app-permissions"` 为只读。
  2. 在 `libsdcompat.so` 直接导出 `bionic_open*`/`bionic_fopen*`/`bionic_freopen*`/`bionic_unlink*`/`bionic_rename*`/`bionic_stat*` 等完整入口（串联字体重写与沙箱检查），所有错误/超长分支一律 Fail-Closed（`return 0`），并在 Java `IoBridge`/`Posix` 层统一接入 `sd_path_sandbox_allowed`。

### P0-3 [Security / Concurrency] 跨应用 Intent 未校验目标 `exported`/`permission`，且 `shared-registry` 对所有应用可写并在 Landlock 下自毁索引
- **位置**：[SdExternalIntents.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdExternalIntents.java#L593-L615)、[SdActivityHost.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdActivityHost.java#L775-L788)、[SdIntentRegistry.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdIntentRegistry.java#L208-L268)、[app-filesystem-policy.hpp](file:///Users/zerox/WorkSpace/saildroid/native/host/app-filesystem-policy.hpp#L230)
- **问题详情**：
  1. `launchCrossAppIntent()` 复用应用内跳转逻辑，完全未校验目标 Activity 的 `info.exported` 与 `info.permission`，任意应用可通过显式 `componentCls` 强行拉起其他应用的私有内部页面。
  2. `/home/art/data/shared-registry` 对所有不可信应用开放写权限，恶意应用可篡改 `intents.json` 劫持全机 `https://` 或微信/QQ OAuth 回调；而在启用 Landlock 的设备上，普通应用触发无锁 `scanInstalledApps()` 时因无权读取兄弟包目录，会将只含自身的残缺索引写回磁盘，清空全机跨应用注册表。
- **修复建议**：`launchCrossAppIntent` 强制校验 `act.info.enabled && act.info.exported && act.info.permission == null`；将 `shared-registry` 设为对普通应用只读，仅由管理中心在 `FileLock` 下维护索引。

### P0-4 [Security] `SdMediaProvider` 的 `update()` / `delete()` / `query(order)` 存在 SQL 注入，可越过单文件 URI 删空宿主相册
- **位置**：[SdMediaProvider.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdMediaProvider.java#L394)、[SdMediaProvider.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdMediaProvider.java#L478-L486)、[SdMediaProvider.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdMediaProvider.java#L534-L538)
- **问题详情**：`"(" + baseWhere + ") AND (" + selection + ")"` 直接拼接用户传入的 `selection`。传入 `0) OR (1=1` 会构造出 `(media_type=1 AND _id=42) AND (0) OR (1=1)`，绕过单记录约束并在循环中物理删除用户 `~/Pictures`、`~/Videos` 下的全部媒体文件；`query()` 在 API 28 下未校验 `order` 参数同样可注入。
- **修复建议**：校验 `selection` 括号平衡并禁止 `--` / `/*` / `;`（或先单独按 `baseWhere` 查出允许操作的 `_id` 白名单集合），对 `order` 使用列名正则白名单校验。

### P0-5 [Security / Bug] 卸载未清理 SFOS 权限记录且 `SdAppPermissions` 漏校验哈希/签名，导致异签同名包静默继承权限、合法升级三端脑裂
- **位置**：[SdAppRegistry.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/org/saildroid/manager/SdAppRegistry.java#L127)、[SdAppPermissions.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdAppPermissions.java#L291-L293)、[AppPermissionManager.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/org/saildroid/manager/AppPermissionManager.java#L259-L260)
- **问题详情**：`uninstall()` 不删除 `/var/lib/saildroid-app-permissions/<pkg>.properties`；而应用进程内 `SdAppPermissions` 只核对 `package` 名不核对 `apk.sha256`/签名，Manager UI 与 `broker.cpp` 却核对 `apk.sha256`。结果：① 卸载后安装不同签名的同名包会静默获得旧包遗留的相机/麦克风/存储权限，而 Manager UI 却显示“未授权”；② 合法应用升级版本后 `apk.sha256` 改变，Manager 与 Broker 判定权限失效，应用内却仍判定已授权。
- **修复建议**：卸载时通知 Broker 清理 `<pkg>.properties`；将权限绑定凭证由 `apk.sha256` 改为签名证书指纹 `signers`，并在应用内、Manager、Broker 三端统一校验。

### P0-6 [Bug / Concurrency] Zygote 未传 `-Xzygote` 即对多线程 ART 执行 `fork()`，且 `DidForkFromZygote` 符号不存在导致子进程守护线程/JIT 全灭、`debuggable` 应用必崩
- **位置**：[host-entry.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-entry.cpp#L984-L994)、[saildroid-app.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/saildroid-app.cpp#L287-L292)、[saildroid-app.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/saildroid-app.cpp#L401-L446)、[SdRuntime.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdRuntime.java#L196-L197)
- **问题详情**：
  1. 创建 Zygote JVM 时未传 `-Xzygote`，母体已启动 `HeapTaskDaemon`、`FinalizerDaemon`、`ReferenceQueueDaemon` 等 10+ 后台线程，直接 `fork()` 存在锁残留死锁风险。
  2. `dlsym(art, "_ZN3art7Runtime17DidForkFromZygoteEP7_JNIEnvbPKc")` 在 API 28 ART 中**不存在**（真实符号为 `Runtime::InitNonZygoteOrPostFork`），`post_fork` 恒为 `nullptr` 且无告警：导致所有 Zygote 子进程主线程 `tid` 仍为母体 PID，后台 GC / `FinalizerDaemon` / `Cleaner` 线程全部消失（长期运行泄漏 Native 内存与 FD），且 `PreZygoteFork()` 停止的 JIT 线程池在父子进程均永不恢复。
  3. 仅调用了 `Dbg::SetJdwpAllowed(debuggable)` 而未置 `Runtime::SetJavaDebuggable(true)`，任何 `android:debuggable="true"` 的开发版 APK 在默认 Zygote 路径启动均在 `SdRuntime.java:196` 抛 `SecurityException` 退出。
- **修复建议**：Zygote 启动参数加入 `-Xzygote`，改用 Android 标准 `dalvik.system.ZygoteHooks`（`preFork` → `fork` → `postForkChild` + `postForkCommon`）替代手工 `dlsym` 内部符号。

### P0-7 [Bug] M5 定位权限被 `SdAppPermissions.supported()` 硬编码漏掉，导致 `SdLocationManager` 在所有真实应用中 100% 拒权不可用
- **位置**：[SdAppPermissions.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdAppPermissions.java#L378-L389)
- **问题详情**：`supported()` 仅放行了相机、麦克风、SIP 和存储权限，未加入 `ACCESS_FINE_LOCATION` 与 `ACCESS_COARSE_LOCATION`。真实应用请求定位权限时直接返回 `PERMISSION_DENIED`，调用 `LocationManager` 必抛 `SecurityException`（单测因注入 Mock 权限检查器未能暴露）。
- **修复建议**：在 `SdAppPermissions.supported()`、`AppPermissionManager.isPermissionBackendSupported()` 与 `broker.cpp:supportedPermissions()` 中同步补齐 `ACCESS_FINE_LOCATION` 与 `ACCESS_COARSE_LOCATION`。

### P0-8 [Concurrency / Bug] `bionic_dlclose` 无锁遍历 `apkenv_solist` 竞态崩溃，且 `libpthread.c` 拼错 `settstack` 并漏包装多个 `*attr` 函数写坏 Slab 指针
- **位置**：[dlfcn.c](file:///Users/zerox/WorkSpace/saildroid/third_party/bionic_translation/linker/dlfcn.c#L466-L476)、[libpthread.c](file:///Users/zerox/WorkSpace/saildroid/third_party/bionic_translation/pthread_wrapper/libpthread.c#L749)、[thread-identity.c](file:///Users/zerox/WorkSpace/saildroid/third_party/bionic_translation/pthread_wrapper/thread-identity.c#L187)
- **问题详情**：
  1. `bionic_dlclose` 在锁外调用 `do_we_have_this_handle(handle)` 遍历 `apkenv_solist`，并发卸载时节点被挂入 `apkenv_freelist`，一旦漏判会把 Bionic `soinfo*` 传给宿主 glibc `dlclose()` 直接 `SIGSEGV`；`sdbridge.c:270` 也无锁调用了 `dl_parse_library_path`。
  2. `libpthread.c:749` 将 `bionic_pthread_attr_setstack` 误拼为双 `t` 的 `settstack`，且漏掉了 `pthread_condattr_getclock/setpshared`、`pthread_mutexattr_gettype`、`pthread_attr_setinheritsched`、`pthread_rwlockattr_*` 等包装，导致调用回退至宿主 glibc 直接覆写 `attr` 首字的 Slab 指针触发 `SIGSEGV` / `assert`；`thread-identity.c:187` 亦未校验 `attr->host` 有效性。
- **修复建议**：将 `do_we_have_this_handle` 移入 `apkenv_dl_lock` 内；修正 `bionic_pthread_attr_setstack` 拼写并补齐全部 `*attr` 包装及 `sd_is_valid_attr_ptr` 检查。

### P0-9 [Bug / Security] `runtime-shared-dex.c` 原地转换加壳 `StandardDexFile` 存在 16 字节堆缓冲区溢出与未转换 `std::string` 崩溃
- **位置**：[runtime-shared-dex.c](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-shared-dex.c#L633-L654)
- **问题详情**：当壳库在自身 `.so` 而非 `libdexfile.so` 内分配 184–192 字节的 Bionic `StandardDexFile` 时：① 未经 256B 扩容却强行写到 `slots[24]`（第 200 字节），越界破坏相邻 glibc `malloc_chunk` 头部；② `from_android_dexfile == false` 分支跳过了 `convert_libcpp_string_to_gnu_inplace(&slots[5])`，后续宿主 ART 调用 `GetLocation()` 即解引用非法指针崩溃。
- **修复建议**：转换前调用 `malloc_usable_size()` 校验容量（不足 200B 时走旁路安全副本或统一扩容壳分配），且只要判定为 Bionic `DexFile` 布局就无条件转换 `std::string` 与宿主 vptr。

### P0-10 [Concurrency] `sdwindow.c` 退出阶段锁外销毁 `wl_display` 与 `codec-host.cpp` 无会话注册表锁，均存在多线程 Use-After-Free
- **位置**：[sdwindow.c](file:///Users/zerox/WorkSpace/saildroid/native/window/sdwindow.c#L754-L787)、[sdwindow.c](file:///Users/zerox/WorkSpace/saildroid/native/window/sdwindow.c#L1744-L1755)、[codec-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L239-L259)、[codec-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L1018-L1027)
- **问题详情**：
  1. `sdwindow.c` 的 `run_window` 退出清理在锁外销毁 `surface` 与 `display`，与 RenderThread 上的 `sd_window_gpu_window_acquire` 并发解引用已释放对象；且 `gy_destroy_egl_surface` 在 `publish()` 中途释放 `&lock` 破坏状态机原子性。
  2. `codec-host.cpp` 将裸 `SdCodecSession*` 存入 Java 字段，当工作线程阻塞在 `dequeueOutputBuffer`（`output_cv.wait`）或 `queue_input`（锁外使用未 `gst_object_ref` 的 `appsrc`）时，另一线程调用 `release()` 直接 `delete s` 销毁正在等待的互斥锁与管线。
- **修复建议**：`sdwindow.c` 在 `&lock` 保护下置 `teardown` 标志并禁止中途放锁；`codec-host.cpp` 改用全局句柄表 + `std::shared_ptr<SdCodecSession>` 管理生命周期，锁外操作 `appsrc`/`ANativeWindow` 时增加引用计数与独立 `surface_lock`。

### P0-11 [Bug] RPM `%pre` 检活与常驻 `saildroid-permissions.service` 互锁：同 `release_id` 升级必被拦截，跨版本升级漏检辅助进程
- **位置**：[saildroid-setup.py](file:///Users/zerox/WorkSpace/saildroid/scripts/packaging/saildroid-setup.py#L43-L61)、[saildroid-setup.py](file:///Users/zerox/WorkSpace/saildroid/scripts/packaging/saildroid-setup.py#L364-L386)
- **问题详情**：`0.4.2` 激活后 `saildroid-permissions.service` 常驻运行 `/opt/saildroid/releases/0.4.2/libexec/saildroid-permission-broker`。后续执行同 `release_id` 修订升级（如 `0.4.2-2 -> 0.4.2-3`）时，`%pre` 的 `executable.startswith(release + '/')` 会命中该 root 服务并直接报错中止安装，普通用户在桌面无法关闭该服务；而跨 `release_id` 升级（`0.4.2 -> 0.4.3`）仅按 5 个固定二进制名过滤，完全漏检了 `saildroid-permission-broker`、`sdwebviewd`、`WPEWebProcess`、`sdcamera-helper` 与 `dex2oat`。
- **修复建议**：`%pre` 与 `Setup.change/rollback` 在无活跃 `--prompt` 弹窗时先由 root 自动 `systemctl stop saildroid-permissions.service`，随后将 `/opt/saildroid/releases/` 下一切非僵尸进程统一纳入检活范围。

### P0-12 [Bug] `build-runtime-rpm-vm.py` 硬编码高版本 `glibc`/`libstdc++` 并泄漏构建容器 `ICU 73` 等传递依赖，阻断跨 SFOS 版本可移植性
- **位置**：[build-runtime-rpm-vm.py](file:///Users/zerox/WorkSpace/saildroid/scripts/packaging/build-runtime-rpm-vm.py#L106)、[build-runtime-rpm-vm.py](file:///Users/zerox/WorkSpace/saildroid/scripts/packaging/build-runtime-rpm-vm.py#L181-L189)
- **问题详情**：第 106 行硬编码 `glibc >= 2.38`、`libstdc++ >= 13.2`，且 `forbidden_prefixes` 黑名单未拦截 Ubuntu 24.04 容器的传递依赖（生成的 RPM `Requires` 含 `libicudata.so.73`、`libgstwebrtc-1.0.so.0`、`libsharpyuv.so.0`、`libwebp.so.7`、`libpsl.so.5`）。在 ICU 版本非 73 或未预装 `gstwebrtc` 的 Sailfish OS 5.2/5.3 设备上将无法安装激活。
- **修复建议**：将 WPE 传递依赖一并收入 `lib/webview/`，把黑名单改为 **Sailfish OS 系统基础库白名单门禁**，并使用目标 SFOS 5.2 sysroot 编译宿主二进制、移除硬编码工具链版本号。

---

## 三、P1 严重缺陷汇总（18 项）

| 编号 | 模块 | 位置 | 问题描述与修复要点 |
|---|---|---|---|
| **P1-1** | Host / Freeze | [host-manager.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-manager.cpp#L958-L1005), [L2508](file:///Users/zerox/WorkSpace/saildroid/native/host/host-manager.cpp#L2508-L2515) | **`cgroup.freeze` 持久化解冻失效与共享组误伤**：未将 `cgroup_freeze_file` 存入 JSON，`host-manager` 重启后只发 `SIGCONT` 导致应用永久冰封；同包主进程与子服务共用一个 cgroup，单独解冻回收子服务会连带解冻后台主进程且不重冻。应按实例 `key` 建独立叶 cgroup 并持久化路径。 |
| **P1-2** | Host / Sec | [host-bootstrap.c](file:///Users/zerox/WorkSpace/saildroid/native/host/host-bootstrap.c#L174-L179), [host-entry.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-entry.cpp#L880-L886) | **特权文件能力滥用**：`0755` 的 `saildroid-app` 赋予 `RLIMIT_NICE=40`（`nice -20`）且 `--aot-idle` 可 `execvp` 任意外部程序，非特权进程可借此抢占全核 CPU。应将上限收紧至 `28`，`--aot-idle` 仅允许执行内置 `dex2oat` 并在 `exec` 前清零 `RLIMIT_NICE`。 |
| **P1-3** | Host / IPC | [host-manager.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-manager.cpp#L1797-L1850), [L2085-L2248](file:///Users/zerox/WorkSpace/saildroid/native/host/host-manager.cpp#L2085-L2248) | **`HostManager1` 缺少调用方包归属鉴权与路径归一化**：应用可调 `ShareToHost` 外发宿主任意可读文件（如 `~/.ssh`）、伪造他包名发/删通知、通过 `GetState` 拿到 `launch_id` 调 `Close` 强杀他包、后台静默 `ClipboardGet`。应按 `caller.pid` 绑定调用方 `package` 并对分享/图标路径强制 `fs::canonical` 白名单校验。 |
| **P1-4** | Host / JNI | [host-hardware-bridges.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-hardware-bridges.cpp#L252), [sdruntime-control.c](file:///Users/zerox/WorkSpace/saildroid/native/launcher/sdruntime-control.c#L21), [host-manager.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-manager.cpp#L675-L713) | **Emoji 触发 ART `NewStringUTF` 崩溃 & `zygote.pid` 误杀/FD 泄漏**：蓝牙设备名等 4 字节 UTF-8 Emoji 直传 `NewStringUTF` 违反 Modified UTF-8 触发 ART abort（应统一走 `jstring_from_utf8`）；`try_zygote_launch` 单参 `fs::canonical` 抛异常泄漏 `fd`；`zygote.pid` 仅存裸 PID 存在复用误杀风险。 |
| **P1-5** | WebView | [sdwebviewd.cpp](file:///Users/zerox/WorkSpace/saildroid/native/webview/qt-helper/sdwebviewd.cpp#L232-L234), [webview-bundle-preload.c](file:///Users/zerox/WorkSpace/saildroid/native/webview/qt-helper/webview-bundle-preload.c#L49-L55) | **硬编码 `/usr/lib64` 破坏自包含 WebView & Preload 悬垂指针**：`sdwebviewd.cpp`、`webkit-boundary.h`、`webkit-ime.h` 仍硬编码 `QLibrary::resolve("/usr/lib64/libWPEWebKit-2.0.so.1", ...)`，无外部 RPM 的纯净设备直接报错，有旧 RPM 的设备则加载双份库冲突；`webview-bundle-preload.c` 首次 `dlopen("libgio")` 后立即 `dlclose` 导致调用已卸载指针崩溃，且未对非 WPE 子进程清理 `LD_PRELOAD`。 |
| **P1-6** | MediaCodec | [codec-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L345-L348), [L605-L635](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L605-L635), [L727-L811](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L727-L811) | **硬解假阳性死锁、静默丢帧、音频 `csd-0` 损坏与 `DirectByteBuffer` UAF**：① ART 进程内 `droidvdec` 异步协商失败不会触发软件回退（对比 `player-host.cpp:195` 已禁 `droidvdec`）；② `appsrc` 无背压，`ready_frames >= 16` 静默丢帧；③ AAC/Opus 的 `csd-0` 被错误拼进首帧载荷而非写入 `codec_data` caps；④ `getOutputBuffers()` 启动后返回全 `null` 且 `output_slots[idx]` 重分配导致悬垂指针。 |
| **P1-7** | Camera / Player | [camera-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/droid-camera/camera-host.cpp#L170-L174), [L289-L292](file:///Users/zerox/WorkSpace/saildroid/native/media/droid-camera/camera-host.cpp#L289-L292), [player-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/gstreamer-player/player-host.cpp#L218-L233) | **`dup2(3,3)` `CLOEXEC` 陷阱与 `GpuSurface` 析构 UAF**：`pair[1]==3` 时 `dup2(3,3)` 不清除 `FD_CLOEXEC` 致 `sdcamera-helper` 断连；释放 `window` 前未先 `gpu.reset()` 引发 EGL UAF；`player-host.cpp` `source_fd(null)` 崩溃且 `stop()->prepare()` 未归零 `cursor` 导致无法重播。 |
| **P1-8** | Permissions | [broker.cpp](file:///Users/zerox/WorkSpace/saildroid/native/permissions/broker.cpp#L31-L61), [L262-L269](file:///Users/zerox/WorkSpace/saildroid/native/permissions/broker.cpp#L262-L269), [L349-L352](file:///Users/zerox/WorkSpace/saildroid/native/permissions/broker.cpp#L349-L352) | **取消弹窗误判永久拒绝、多线程 `fork` 死锁与 FIFO DoS**：弹窗取消/超时（`code==5`）返回 `status=0` 与点击“拒绝”相同，被 Java 端永久落盘为 `denied`；`setupChildProcess` 在多线程 `fork` 后调非信号安全的 `getpwuid`/`initgroups`；root 守护无 `O_NOFOLLOW | O_NONBLOCK` 读取用户目录易被 FIFO 挂死。 |
| **P1-9** | Bionic TLS | [runtime-host.c](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-host.c#L382-L431), [linker.c](file:///Users/zerox/WorkSpace/saildroid/third_party/bionic_translation/linker/linker.c#L2771-L2788), [linker_tls.c](file:///Users/zerox/WorkSpace/saildroid/third_party/bionic_translation/linker/linker_tls.c#L39-L120) | **TLS 析构与重定位缺陷**：`__cxa_thread_atexit_impl` 忽略 `dso_handle`，模块 `dlclose` 后线程退出跳入已卸载代码页崩溃；`R_AARCH64_TLSDESC` 跨模块未用定义库 `def_si->tls_slot_id` 与 `s->st_value`，`R_AARCH64_TLS_TPREL64` 为空操作覆写 `tcbhead_t.dtv`；`linker_tls.c` 无锁 `realloc` 竞态且线程退出泄漏全部模块 `tls_block`。 |
| **P1-10** | Bionic Thread | [thread-identity.c](file:///Users/zerox/WorkSpace/saildroid/third_party/bionic_translation/pthread_wrapper/thread-identity.c#L80-L100), [libpthread.c](file:///Users/zerox/WorkSpace/saildroid/third_party/bionic_translation/pthread_wrapper/libpthread.c#L235), [props.c](file:///Users/zerox/WorkSpace/saildroid/third_party/bionic_translation/libc/props.c#L55-L70) | **Java 线程 `[tpidr_el0+8]` 空槽崩溃、Slab 26 万槽 `assert` 自杀与 `props.c` 竞态**：ART 新建 Java 线程首次进加壳 JNI 时 `[tpidr_el0+8]` 仍为 `NULL`；16 个未 join 线程退出后 `pending_reap_count` 永久 `>=16` 引发每次锁内全表扫描；未调 `mutex_destroy` 的池化对象耗尽 26 万槽后 `assert` 强退；`props.c` 与 `AndroidBitmap_*` 初始化无锁且 `ALPHA_8` 错判为 4B/px 堆越界。 |
| **P1-11** | EGL / Window | [runtime-egl-host.c](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-egl-host.c#L55-L63), [L248](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-egl-host.c#L248), [L501](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-egl-host.c#L501), [sdwindow.c](file:///Users/zerox/WorkSpace/saildroid/native/window/sdwindow.c#L567), [L1335](file:///Users/zerox/WorkSpace/saildroid/native/window/sdwindow.c#L1335) | **EGL 漏锁与提前清 TLS、纯色层 0 尺寸 `_exit(125)` 自杀**：`eglSetDamageRegionKHR`/`eglPresentationTimeANDROID` 漏加 `wm_rdlock`；`eglDestroyContext` 违背延迟销毁规范立即置空 `g_sd_bound_ctx` 吞掉后续纹理释放；`libc.c` 帧时序桩返回 `EGL_TRUE` 却输出未初始化栈垃圾；`sdwindow.c` 纯色层宽高为 0 时直接 `_exit(125)` 杀进程，且 `seat_caps` 重复注册 `wl_touch` 致双倍点击。 |
| **P1-12** | Java AIDL | [SdInputMethods.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdInputMethods.java#L95-L107), [SdWindowSession.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdWindowSession.java#L405-L461), [SdActivityManagerService.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdActivityManagerService.java#L231), [SdPackageManagerService.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdPackageManagerService.java#L21) | **高频 API 28 AIDL 缺口与跨包可见性断裂**：缺失 `IInputMethodSession.finishInput()`、`IWindowSession.prepareToReplaceWindows`（调 `Activity.recreate()` 必崩）、`performDrag`（长按选词微移闪退）、`reportActivityFullyDrawn`、有序广播、`canShowBadge`；`SdActivityTaskManager` 漏注册 `isActivityStartAllowedOnDisplay`；`SdPackageManagerService.info()` 对他包一律返回 `null` 导致微信/QQ SDK 判定未安装而拒绝发起跨应用分享/登录。 |
| **P1-13** | Java Media | [SdRuntime.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdRuntime.java#L115-L117), [L178-L180](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdRuntime.java#L178-L180), [SdMediaCodec.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdMediaCodec.java#L9-L27) | **后台 `:service`/`:provider` 进程漏注册 `MediaCodec` JNI**：`headlessBackground == true` 跳过了 `SdMediaPlayer.installBackend()`，独立后台服务调用 `MediaCodec` / `MediaMetadataRetriever` 必崩 `UnsatisfiedLinkError`。 |
| **P1-14** | Java Thread / UI | [SdActivityHost.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdActivityHost.java#L18-L20), [SdInputMethods.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdInputMethods.java#L53-L68), [SdWindowSession.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdWindowSession.java#L309-L310) | **无锁 Activity 栈、非主线程 `removeView` 崩溃与 IME 二次跳变**：`SdActivityHost.stack` 跨线程无锁访问；后台 IME 线程调用 `hideSoftInput` 触发非主线程 `dismissRoot.removeView` 崩溃，且窗口移除后静态强引用泄漏 `DecorView`；`computeTopStatusInset` 用偏移后 `frame.top` 而非 `baseFrame.top` 导致居中弹窗键盘高度更新时二次跳变。 |
| **P1-15** | Privacy / Cache | [SdBluetoothService.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdBluetoothService.java#L230-L251), [SdAppPermissions.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdAppPermissions.java#L326-L329), [SdPackageManagerService.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdPackageManagerService.java#L113) | **蓝牙真实 MAC 泄露与 M4 缓存失步**：`SdBluetoothService` 无 `BLUETOOTH` 权限检查且暴露真实硬件 MAC（API 28 要求返回 `02:00:00:00:00:00`）；同进程 3 份独立 `SdAppPermissions` 实例缓存互不失效且秒级 `mtime` 碰撞；`loadedDex` 无界追加泄漏。 |
| **P1-16** | MediaStore | [SdMediaProvider.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdMediaProvider.java#L203), [L347-L358](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdMediaProvider.java#L347-L358) | **增量刷新抹除元数据与符号链接越界建目录**：`scan()` 使用 `CONFLICT_REPLACE` 覆盖抹掉 `is_pending`/`is_favorite`/`title` 并误删 `.heic`/`.avif` 等新插入记录；`resolveTargetDirectory` 先 `mkdirs()` 后 `getCanonicalFile()` 可顺着软链越界建目录。 |
| **P1-17** | Manager | [SdAppRegistry.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/org/saildroid/manager/SdAppRegistry.java#L98-L128), [InstallerActivity.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/org/saildroid/manager/InstallerActivity.java#L1806-L1975), [CompatStatusProbe.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/org/saildroid/manager/CompatStatusProbe.java#L418-L428) | **悬空软链卸载失败、历史版本堆积、裸线程重开假死与 AOT 假绿灯**：`deleteTree` 用 `File.exists()` 漏删 Chromium `SingletonLock` 悬空软链致卸载中断；应用升级从不清理旧 `versions/<sha>-<nanoTime>` 目录；`InstallerActivity` 4 处裸 `new Thread` 重开时与 `refreshLaunchers()` 锁冲突假死；`isAppAotReady` 不核对 `runtime.jar`/`boot.art` 哈希导致跨版本升级后“仅编缺失项”全部漏编。 |
| **P1-18** | Packaging | [saildroid-setup.py](file:///Users/zerox/WorkSpace/saildroid/scripts/packaging/saildroid-setup.py#L290-L315), [build-runtime-rpm-vm.py](file:///Users/zerox/WorkSpace/saildroid/scripts/packaging/build-runtime-rpm-vm.py#L232-L233) | **回滚与 `rpm -e` 卸载遗留悬空系统服务**：缺少 `%preun`/`%postun` 与 `deactivate` 清理，卸载 RPM 后 `/etc/systemd/system/saildroid-permissions.service`、`saildroid-binder.service`、`/home/art/current` 与桌面 `.desktop` 全部残留报错；`rollback` 亦未同步停用或重启权限服务。 |

---

## 四、未完成点与半成品功能清单（Incomplete & Stubs，8 项）

1. **M3 视频编码器管线未实现（[codec-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L446-L463), [L561-L578](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L561-L578), [L1325](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L1325)）**：`MediaCodecList` 宣称支持 H.264 编码器，但 `build_and_start_pipeline` 完全忽略 `is_encoder`（按解码器方向拼装必定失败，随后回退启动解码器 `avdec_h264`），且 `createInputSurface` 与 `getImage` 恒返回 `null`。
2. **M3 `MediaCodec` 异步回调模式空置（[codec-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L41), [L1045-L1048](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L1045-L1048)）**：查找了 `postEventFromNative` 并记录了 `s->async_callback = true`，但全文件零调用，使用 `MediaCodec.Callback` 的现代播放器（ExoPlayer 异步模式、WebRTC）进入永久死等。
3. **M3 NDK `AMediaCodec` 符号未接入 Bionic 转发层（[codec-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L1385-L1450)）**：导出的符号名为 `sd_AMediaCodec_*` / `sd_AMediaFormat_*`，而 Bionic Linker 查找的是 `bionic_AMediaCodec_*` / `AMediaCodec_*`，第三方 NDK 原生播放器调用 `libmediandk.so` 并未真正落到该实现。
4. **M3 Surface 视频输出尚无零拷贝通路（[codec-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L286-L296), [L802](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L802), [L836-L845](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L836-L845)）**：当前 Surface 模式完全依赖 CPU `videoconvert` 转 RGBA 并经 4 次内存传递送入 `ANativeWindow_lock`，尚未建立 `EGLImage` / `DMABuf` / 独立 DroidMedia 辅助进程零拷贝呈现。
5. **M5 传感器服务仅完成诊断探针，应用侧 Binder 仍为空桩（[SdSensorService.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdSensorService.java#L67), [L119-L120](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdSensorService.java#L119-L120)）**：`availableHostSensors()` 仅被管理中心状态页调用，实际 `android.gui.SensorServer` 事务仍硬编码返回 `0` 个传感器与 `-EINVAL (-22)`，摇一摇、计步、陀螺仪、自动旋转在应用内不可用。
6. **M5 Geoclue 1 定位未调用 `AddReference` 激活硬件引擎（[host-hardware-bridges.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-hardware-bridges.cpp#L70-L96)）**：仅被动读取 `GetPosition` 而未调用 `org.freedesktop.Geoclue.AddReference` / `SetOptions` 唤醒 GNSS/MLS 提供方，当后台无原生地图应用并发运行时通常返回空坐标（`fields == 0`）。
7. **M6 Vulkan WSI 仅完成无驱动降级，真有宿主 ICD 时链路未闭环（[runtime-vulkan-host.c](file:///Users/zerox/WorkSpace/saildroid/native/compat/runtime-vulkan-host.c#L238-L284)）**：缺少 `linker-config/runtime.cfg` 的 `libvulkan.so` PLT 全符号映射（会落入 `android-libs/libvulkan.so` 解引用宿主句柄崩溃）、缺少独立 `wl_subsurface` 与 `vkQueuePresentKHR` 首帧映射通知，且无宿主 `libvulkan.so.1` 时 `vkGetInstanceProcAddr(NULL, "vkCreateInstance")` 提前返回 `NULL`。
8. **组件打包脚本与测试覆盖断层（[package-component.py](file:///Users/zerox/WorkSpace/saildroid/scripts/runtime/package-component.py#L16-L24), [run-tests.py](file:///Users/zerox/WorkSpace/saildroid/tools/run-tests.py#L61-L93)）**：`package-component.py` 漏拷 `libsdmediaplayer-host.so`、`libsdcamera-host.so`、`sdcamera-helper`、`libsdtexture-host.so` 且硬编码 `0.3.0`；全量 62 个测试套件对 `org.saildroid.manager.*`、`build-manager.py`、`saildroid-permission-broker` 及 `SdMediaProvider` 真实 SQLite CRUD 均为 0% 运行覆盖。

---

## 五、性能与息屏功耗优化点（10 项）

1. **消除后台进程每秒 5 次空闲定时器唤醒（[sdactivate.c](file:///Users/zerox/WorkSpace/saildroid/native/window/sdactivate.c#L29-L31), [sdwindow.c](file:///Users/zerox/WorkSpace/saildroid/native/window/sdwindow.c#L1685)）**：`sdactivate.c` 被同时编入 `libsdbridge.so` 与 `libsdwindow.so` 产生两个 `poll(..., 500ms)` 线程，叠加 `sdwindow.c` 的 1000ms 空闲唤醒，使未被冻结的前台/宽限期进程每秒空转唤醒 5 次。改为 `eventfd` + `poll(..., -1)` 可将静置唤醒降至 **0 次/秒**，并同时消除 `sd_activation_stop()` 最长 500ms 的停机等待。
2. **削减 `MediaCodec` Surface 模式每帧 ~16 MB 冗余内存分配与拷贝 + 轻量 `flush()`（[codec-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L658-L669), [L802](file:///Users/zerox/WorkSpace/saildroid/native/media/codec-host/codec-host.cpp#L802)）**：Surface 模式下无需向 `s->output_slots[idx]` 深拷贝 8MB RGBA 缓冲，直接在 `OutputFrame` 中持有 `GstSample*` 并在 `release_output` 时映射写入 `ANativeWindow` 即可立省每帧 2 次整帧拷贝；`flush()` 改发 `gst_event_new_flush_start/stop` 替代销毁重建整条管线，可将视频拖拽 Seek 耗时从百毫秒级降至毫秒级。
3. **`host-manager` GLib 单线程主循环去阻塞化与硬件桥接 D-Bus 连接复用（[host-manager.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-manager.cpp#L1237), [host-hardware-bridges.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-hardware-bridges.cpp#L13-L21)）**：将 `Notify`、`ShareToHost`、`showSettings` 改为异步 D-Bus 回调，合并 `caller_credentials` 为单次 `GetConnectionCredentials`；在 `host-hardware-bridges.cpp` 中持久缓存系统 `GDBusConnection*` 单例（同时修复 `ngfStop` 异步发送后立刻 `unref` 丢包），并将 `locationAvailable` 的 3 次 `ListActivatableNames` 合并为 1 次。
4. **`SdMediaProvider.query()` 全盘同步扫描改为 TTL 节流 + 增量索引（[SdMediaProvider.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdMediaProvider.java#L374-L381)）**：当前每次 `query()` 都持锁同步遍历最多 10,000 个文件并调用 20,000+ 次 `realpath`，社交应用选图页连发多条查询时严重卡顿主线程；增加 3 秒节流窗口（写入已走增量维护）即可消除 95% 重复磁盘扫描。
5. **修复 `SdQqListPrefetch` 在复杂界面（>800 视图节点）每秒永久空转（[SdQqListPrefetch.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdQqListPrefetch.java#L36), [L56-L70](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdQqListPrefetch.java#L56-L70)）**：QQ NT 主窗口 View 节点常超 800，`return views.isEmpty() && hasRow` 恒为 `false` 导致每秒无限唤醒主线程遍历 800 个节点；改为命中 `hasRow && !hasChat` 即放行并设置最大重试次数上限。
6. **Bionic 同步原语在 LP64 下原地内联（[libpthread.c](file:///Users/zerox/WorkSpace/saildroid/third_party/bionic_translation/pthread_wrapper/libpthread.c#L170-L245)）**：ARM64 LP64 下 Bionic 与 glibc 的 `pthread_mutex_t`（40B）、`pthread_cond_t`（48B）、`pthread_rwlock_t`（56B）尺寸完全相等；对 8 字节对齐的对象直接原地放置 glibc 原语（仅对 4 字节对齐或 `sem_t` 走 Slab），既省去一次指针间接寻址与原子查找，又根除不调 `destroy` 导致的 Slab 耗尽崩溃并原生支持 `PTHREAD_PROCESS_SHARED`。
7. **恢复安全的确定性 `AssetManager` 释放（[SdAppRegistry.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/org/saildroid/manager/SdAppRegistry.java#L91-L95), [AppPermissionManager.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/org/saildroid/manager/AppPermissionManager.java#L215-L222)）**：将应用声明权限列表在 `SdAppRegistry.install()` 阶段一次性写入 `record.json`（彻底省去管理中心运行期打开 APK `AssetManager`），并在图标渲染完成后先释放 `Drawable`/`Resources` 缓存再安全关闭 `AssetManager`，避免微信/QQ 等数百 MB APK `mmap` 驻留至 GC。
8. **清理 `$XDG_RUNTIME_DIR` 内存盘暂存泄漏（[SdExternalIntents.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdExternalIntents.java#L310), [SdNotificationPolicy.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/SdNotificationPolicy.java#L313), [host-manager.cpp](file:///Users/zerox/WorkSpace/saildroid/native/host/host-manager.cpp#L1695-L1703)）**：为 `share-staging/`（单文件最高 64MB）、`notif-icons/` 与 `intents/*.json` 增加消费后删除及过期回收，防止长期使用耗尽 `/run/user/100000` `tmpfs` 内存。
9. **管理中心图标异步 `LruCache` 与 `NativeHost` 反射缓存（[InstallerActivity.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/org/saildroid/manager/InstallerActivity.java#L901-L906), [NativeHost.java](file:///Users/zerox/WorkSpace/saildroid/scripts/device/org/saildroid/manager/NativeHost.java#L11-L24)）**：在后台线程解码应用图标 `Bitmap` 缓存后交给 UI 线程直接绑定，并在 `NativeHost` 中静态缓存 `HostApi` `Method` 对象。
10. **GStreamer `MediaDataSource` 读线程 JNI `Env` 线程局部化（[player-host.cpp](file:///Users/zerox/WorkSpace/saildroid/native/media/gstreamer-player/player-host.cpp#L104)）**：将每 64KB 构造/析构的栈上 `Env`（反复 `AttachCurrentThreadAsDaemon` / `DetachCurrentThread`）改为 `thread_local`，消除流式音视频播放期间的 ART 线程注册锁与 GC 安全点抖动。

---

## 六、分阶段演进与修复路线建议

1. **第一阶段（安全隔离与升级/分叉止血，建议作为 `0.4.3` 首要目标）**：
   - 闭环 **P0-1 ~ P0-5**（锁死 `SetPermissions` 仅限受控管理端、补齐 Java/Bionic 统一路径沙箱与 Landlock 真实路径、修复 `SdMediaProvider` SQL 注入、补齐跨应用 `exported` 校验与权限签名绑定）；
   - 闭环 **P0-6 ~ P0-12**（Zygote 切换 `-Xzygote` + `ZygoteHooks`、放行定位权限、修复 `libpthread` `settstack`/`*attr` 与 `dlclose` 锁、`StandardDexFile` 容量保护、`sdwindow`/`codec-host` UAF、`%pre` 权限服务停启协调与 `%preun` 卸载清理、收敛 RPM `Requires` 白名单）。
2. **第二阶段（核心兼容度与未完成能力补齐）**：
   - 补齐 `SdSensorService` Binder 数据流、Geoclue `AddReference`、`MediaCodec` 编码管线与异步 `Callback`、NDK `bionic_AMediaCodec_*` 导出、后台服务进程 `MediaCodec` JNI 注册，以及高频 API 28 AIDL 缺口（`finishInput`、`prepareToReplaceWindows`、`performDrag`、`reportActivityFullyDrawn`、受限跨包 `getPackageInfo`）；
   - 修复 `sdwebviewd.cpp` 硬编码 `/usr/lib64` 路径，确保纯净无旧包设备 WebView 100% 自包含可用。
3. **第三阶段（续航、零拷贝与测试门禁加固）**：
   - 落地 `eventfd` 零待机唤醒、`MediaCodec` Surface 减拷贝与事件级 `flush`、`SdMediaProvider` 查询节流、`SdQqListPrefetch` 轮询收敛及 LP64 原地 `pthread` 原语；
   - 在 `tools/run-tests.py` 补齐 `build-manager.py`、`SdAppRegistry` 生命周期、私有 `dbus-daemon` 权限 Broker 鉴权与真实 Java `FileInputStream` 沙箱拦截测试。
