# SaiDroid Next

面向 Sailfish OS 5.x（`aarch64`）的现代 Android 应用兼容与深度融合系统，采用 **「Android 13（API 33）定制原生容器 + Android 9（API 28）独立 ART 宿主」** 双引擎架构：

- **Android 13（API 33）原生容器主引擎**：基于深度裁剪与特征净化的定制 Android 13 镜像与纯 C++17 宿主监督器（`saildroid-containerd`），实现 Wayland `dma-buf` 零拷贝合成、5:8 Switcher 实时动态封面与卡片顺序锁定、Adreno GPU / Vulkan 直通、Maliit 原生输入法、Geoclue2 卫星 + Wi-Fi 场强加权室内定位、`sensorfwd` 9 轴硬件传感器与 64 位计步器、`org.sailfishos.fingerprint1` 系统指纹识别、Lipstick 通知与双向剪贴板、SFOS 氛围深浅色联动、`~/Pictures/Android` 等用户目录互通，以及 Cgroup v2 动态内存与 `standby_frozen` 开机常驻零功耗秒开。
- **Android 9（API 28）独立 ART 引擎**：随基础 RPM 内置（无需容器镜像即可启动），运行原生 **SailDroid 管理器**，并在不具备容器内核特性的设备上提供独立用户态应用运行支持。

## 快速安装（单包直装 + GitHub 在线安装 API 33）

- [安装包与校验文件（GitHub Releases）](https://github.com/ZeroX-S/saidroid-next/releases)
- [详细安装、在线槽位管理与回退说明](docs/INSTALL.md)
- [当前功能融合矩阵与验证范围](docs/STATUS.md)

### 1. 安装基础运行时 RPM

从 [Releases](https://github.com/ZeroX-S/saidroid-next/releases) 下载最新的 `saildroid-runtime-*.aarch64.rpm` 与 `SHA256SUMS`，在设备上通过 `devel-su` 安装（零 Python 运行时依赖，自动完成完整性校验与激活）：

```sh
sha256sum -c SHA256SUMS
devel-su zypper in ./saildroid-runtime-*.aarch64.rpm
```

### 2. 在线安装 Android 13（API 33）容器槽位

基础 RPM 安装完成后，无需手动拷入大体积容器包：

- **图形界面一键安装**：打开旗鱼桌面上的 **SailDroid** 管理器，在「应用」或「引擎」页点击 **「通过 GitHub 安装 Android 13 容器 (API 33)」**（网络受限时可在卡片上点击「镜像 / 仓库设置」填写加速前缀）。
- **命令行安装**：普通用户直接执行：
  ```sh
  /home/art/current/bin/saildroidctl slot install api33
  ```

安装器会从 `ZeroX-S/saidroid-next` 的 GitHub Releases 流式下载、实时校验 SHA-256 并直接解压至用户大分区 **`/home/art/runtimes/api33`**（不占用 `/` 系统根分区，也不产生双份临时压缩包占用），完成后自动切换全局主引擎为 API 33 并在后台静默预热待命。

---

### WPE WebView 依赖（仅 API 28 独立引擎使用 WebView 时可选）

API 33 容器自带完整 Android Chromium WebView；若在 API 28 独立 ART 引擎中使用 WPE WebView，可从 Atlantic Engine 仓库安装以下 `aarch64` 软件包：

| 软件包 | 最低版本 |
| --- | --- |
| libepoxy | 1.5.11-768.1 |
| libwpe | 1.17.0-768.1 |
| wpebackend-fdo | 1.17.0-768.1 |
| wpewebkit2 | 2.54.2-768.1 |
| wpewebkit2-qt5 | 2.54.2-768.1 |

```sh
rpm --import https://specsierra.github.io/atlantic-engine/RPM-GPG-KEY-atlantic-ci
zypper ar -f https://specsierra.github.io/atlantic-engine/atlantic-ci.repo
zypper ref atlantic-ci
zypper in libepoxy libwpe wpebackend-fdo wpewebkit2 wpewebkit2-qt5
```

软件源公钥完整指纹为 `A6CCF45E59F159B687BF268C5AE893A84F8F9C4B`（[aarch64 下载目录](https://specsierra.github.io/atlantic-engine/aarch64/) · [上游项目](https://github.com/SpecSierra/atlantic-engine)）。

本仓库与发布包不包含任何第三方商业应用 APK、账号凭据、用户签名私钥或调试密钥。

## 源码结构

```text
native/container/       Android 13 容器监督器、Wayland 代理、5:8 封面卡片、传感器/定位/指纹/音频 HAL 与 GitHub 流式槽位安装器
native/host/            API 28 独立宿主、多槽位策略路由（/home 与 /opt 双路径发现）、调度与特权桥接
native/commands/        原生零脚本激活工具（saildroid-setup）与统一 CLI（saildroidctl）
android/                容器侧系统融合组件（Maliit 输入法桥、网络定位 Provider、外部链接路由、无导航栏静态 RRO）
scripts/device/         Java 运行时服务适配与 SailDroid Manager v2 管理器界面
scripts/api28/          API 28 框架、SDK 公共成员与原生加载器构建工具
scripts/runtime/        共享核心覆盖层、组件打包与回归测试套件
scripts/packaging/      版本隔离零脚本 RPM 打包、ELF 依赖白名单校验与清单封签工具
tools/                  定制容器裁剪与 GitHub Release 槽位分卷/清单打包工具（pack-slot-github-release.py）
third_party/            固定版本的上游 Git 子模块
```

构建说明见 [docs/BUILD.md](docs/BUILD.md)，安装与槽位管理见 [docs/INSTALL.md](docs/INSTALL.md)，当前验证状态见 [docs/STATUS.md](docs/STATUS.md)。

## 许可

项目原创代码采用 Apache-2.0。已有上游代码和衍生文件继续遵循各自的文件头、LICENSE 和 NOTICE，包括 Apache、BSD/MIT、GPL Classpath exception 及 LGPL 等许可，详见 [THIRD-PARTY.md](THIRD-PARTY.md)。
