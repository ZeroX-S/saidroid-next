# 安装、激活与在线安装 Android 13（API 33）

SaiDroid Next 采用 **基础运行时单 RPM + GitHub 在线安装 Android 13（API 33）容器槽位** 的分发方式：

- **基础包 `saildroid-runtime-<release>.aarch64.rpm`**：全部由原生编译的 `aarch64` 可执行文件、运行库与内置 API 28 运行时组成（包内零 Python / Shell 运行时脚本），安装后即可直接打开 **SailDroid** 管理器。
- **Android 13 容器槽位（`api33`）**：通过管理器界面或 `saildroidctl` 从 GitHub Releases 流式下载并直接部署到 **`/home/art/runtimes/api33`**，避免占用容量较小的 `/` 系统根分区。

---

## 1. 核对与安装基础 RPM

从 [GitHub Releases](https://github.com/ZeroX-S/saidroid-next/releases) 下载 `saildroid-runtime-<release>.aarch64.rpm` 与 `SHA256SUMS`：

```sh
sha256sum -c SHA256SUMS
rpm -qp --qf '%{NAME}-%{VERSION}-%{RELEASE}.%{ARCH}\n' saildroid-runtime-*.aarch64.rpm
```

先正常关闭正在运行的 SailDroid 应用与管理器，再通过 `devel-su` 安装或升级（包内 `%posttrans` 会自动调用原生 `saildroid-setup activate` 完成完整性校验、Binder 节点挂载、用户 systemd 服务注册及 `/home/art/current` 原子切换）：

```sh
devel-su zypper in ./saildroid-runtime-*.aarch64.rpm
```

安装后可随时查看激活状态：

```sh
/opt/saildroid/releases/<release-id>/bin/saildroid-setup status
/home/art/current/bin/saildroidctl slot list
```

> **提示**：宿主依赖仅限 Sailfish OS 5.x 基础库（`glibc >= 2.38`、`libstdc++`、Wayland、EGL/GLES、PulseAudio、D-Bus、`libcurl`、`zlib`、`libcrypto`），请勿使用 `--nodeps` 强装。

---

## 2. 通过 GitHub 在线安装或更新 Android 13（API 33）

### 方式一：SailDroid 管理器图形界面（推荐）

1. 在旗鱼应用网格中打开 **SailDroid**。
2. 在 **「应用」** 首页顶部或 **「引擎」** 页找到 **「Android 13 原生容器 (API 33)」** 卡片：
   - 若网络访问 GitHub 较慢，可先点击 **「镜像 / 仓库设置」** 填写加速镜像前缀（留空则直连 `ZeroX-S/saidroid-next`）。
   - 点击 **「通过 GitHub 安装 Android 13 容器 (API 33)」**，界面会实时展示流式下载与解压进度、传输速率，支持中途取消。
3. 下载与 SHA-256 校验通过后，系统原子激活 `/home/art/runtimes/api33`，自动将主引擎切换为 **Android 13 (API 33)** 并在后台静默预热至 `standby_frozen` 常驻待命态。
4. 后续可在「引擎」页点击 **「检查 GitHub 更新」** 在线升级容器镜像。

### 方式二：`saildroidctl` 命令行

以普通用户 `defaultuser` 执行：

```sh
# 检查 GitHub 最新可用的 API 33 容器镜像版本
/home/art/current/bin/saildroidctl slot check-update api33

# 流式下载并安装 API 33 到 /home/art/runtimes/api33（支持 --repo 与 --mirror）
/home/art/current/bin/saildroidctl slot install api33

# 查看槽位状态与激活引擎
/home/art/current/bin/saildroidctl slot list
```

若需移除通过在线安装部署在 `/home/art/runtimes/api33` 的容器镜像以释放空间（不影响用户应用数据目录 `/home/art/containers/api33/data`）：

```sh
/home/art/current/bin/saildroidctl slot remove api33
```

---

## 3. 内核与存储说明

- **内核要求（API 33 容器）**：宿主机 Linux 内核需开启 `binderfs`（或可用 Binder 节点）、挂载/PID/UTS/IPC 命名空间、`loop` 块设备及 `cgroup v2`（含 `cgroup.freeze`）。可通过 `saildroidctl slot list` 检查 `kernel_eligible`。
- **目录布局**：
  - 基础运行时版本目录：`/opt/saildroid/releases/<release-id>`（活动软链 `/home/art/current`）
  - 在线安装的容器镜像：`/home/art/runtimes/api33`（优先于 `/opt/saildroid/runtimes/api33`）
  - Android 13 容器数据与用户文件：`/home/art/containers/api33/data`（自动建立 `~/Pictures/Android`、`~/Pictures/AndroidCamera`、`~/Downloads/Android`、`~/Documents/Android` 快捷软链）

---

## 4. 版本回退与故障恢复

正常关闭所有 SailDroid 应用与管理器后，以 root 执行当前版本的原生 `saildroid-setup` 即可原子回退到上一激活版本（保留已安装的 APK、容器槽位与应用数据）：

```sh
devel-su /opt/saildroid/releases/<release-id>/bin/saildroid-setup rollback
```

若激活事务因意外断电中断，执行 `recover` 恢复事务后再检查 `status`：

```sh
devel-su /opt/saildroid/releases/<release-id>/bin/saildroid-setup recover
/opt/saildroid/releases/<release-id>/bin/saildroid-setup status
```
