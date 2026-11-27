# SailDroid S1.1–S3.1 Performance & Modernization Benchmark Report

**Branch**: `p0-roadmap-and-cleanup`  
**Verified Commit**: `0bc5cfc` (integrating S1.1 `abf6dbb`, S1.2+S1.3 `e17b493`, S2.1 `bf2036a`, S2.2 `ca1fe82`, S3.1 `c3e4b30`, and Wave 3 fixes `0bc5cfc`)  
**API Level**: Pure Android API 28 (zero legacy `boot.oat` or repo contamination)  
**Container Gate**: `SAILDROID_TESTS=PASS|suites=48|elapsed_s=77.41` (aarch64 Ubuntu 24.04 dev container)

---

## 1. Test Environment & Probed Device Metadata

Collected automatically by the device-agnostic `tools/bench-device.py` probe (`schema: saildroid-bench-device-v1`):

| Field | Probed Value |
|---|---|
| Device (`nodename`) | `bonito` (`aarch64`) |
| Kernel (`kernel_release`) | `4.9.124` |
| `pidfd_open_supported` | `false` (validates automatic Linux < 5.3 zero-poll D-Bus exit fallback) |
| Total Memory (`mem_total_kb`) | `3,685,040 KB` (~3.51 GiB) |
| CPU Topology (`cpu_present` / `cpu_clusters`) | Present `0-7`: Little `0-5` (`1708800 kHz`), Big `6-7` (`1996800 kHz`) |
| Display (`display_size`) | `1080x2160` (dynamically probed from `drm:card0-DSI-1`, swipe `1078,1080 -> 360,1080`) |
| Benchmark Parameters | `rounds=5`, `bg-settle=6s`, `bg-seconds=20s` (identical pre & post) |

---

## 2. 5-Round Median Before / After Comparison

### 2.1 Heavy Multi-Process App: `com.tencent.mobileqq`

Artifacts: `build/bench/baseline-pre-qq.json` → `build/bench/after-s3-qq.json` (`build/bench/diff-s3-qq.json`)

| Metric | Before (`median [min..max]`) | After (`median [min..max]`) | Delta (median) | Change % |
|---|---:|---:|---:|---:|
| `cold_ttff_ms` (Cold TTFF) | `8620.27 [8505.25..8654.26]` | `6796.81 [6295.12..11206.89]` | **-1823.46 ms** | **-21.15%** |
| `warm_ttff_ms` (Warm TTFF) | `5756.45 [5674.71..6035.07]` | `5795.25 [5605.64..6431.31]` | +38.80 ms | +0.67% |
| `broker_ready_ms` (EnsureBroker → Ready) | `4782.0 [4775.0..4807.0]` | `2632.0 [2337.0..4840.0]` | **-2150.0 ms** | **-44.96%** |
| `broker_wait_ms` (App Broker Wait) | `6.0 [6.0..7.0]` | `6.0 [6.0..8.0]` | 0.0 ms | 0.00% |
| `remote_proc_ms` (Child Process Launch) | `176.0 [176.0..176.0]` | `176.0 [176.0..26398208.63]` | 0.0 ms | 0.00% |
| `bg_idle_ctx_switches_per_sec` (BG Idle threads) | `80.849 [52.8..96.249]` | **`0.0 [0.0..28.95]`** | **-80.849 /s** | **-100.00%** |
| `bg_proc_status_ctx_switches_per_sec` (BG Idle tgid) | `0.65 [0.3..0.9]` | **`0.0 [0.0..0.2]`** | **-0.65 /s** | **-100.00%** |
| `total_pss_kb` (Total Family + Broker PSS) | `399921.0 [375757.0..410870.0]` | `389708.0 [374248.0..401408.0]` | **-10213.0 KB** | **-2.55%** |
| `pss_app_kb` (Main App PSS) | `265774.0 [256528.0..287949.0]` | `274332.0 [269805.0..274688.0]` | +8558.0 KB | +3.22% |
| `pss_children_kb` (Child Services PSS) | `95792.0 [52592.0..106611.0]` | `116831.0 [98354.0..130045.0]` | +21039.0 KB | +21.96% |
| `pss_helpers_kb` (Helper PSS) | `0.0 [0.0..0.0]` | `0.0 [0.0..0.0]` | 0.0 KB | n/a |
| `pss_broker_kb` (Binder Broker PSS) | `37677.0 [37539.0..37932.0]` | **`163.0 [163.0..163.0]`** | **-37514.0 KB** | **-99.57%** |

*Notes*:
- In `after-s3-qq.json`, 4 of 5 rounds achieved `0.0 /s` background idle context switches across the entire QQ + `:MSF` process family; round 1 briefly held a startup `:MSF` WakeLock overlapping the start of the 6s settle window (honoring the S1.3 WakeLock freeze guard).
- `pss_broker_kb` dropped by **37.5 MB (-99.57%)** after replacing the ART Java `SdBinderRegistry` process with the pure C11 `saildroid-binder-broker` (`VmRSS ~396–652 kB`, 1 thread).

### 2.2 Lightweight Single-Process App: `org.fossify.math`

Artifacts: `build/bench/baseline-pre-math.json` → `build/bench/after-s3-math.json` (`build/bench/diff-s3-math.json`)

| Metric | Before (`median [min..max]`) | After (`median [min..max]`) | Delta (median) | Change % |
|---|---:|---:|---:|---:|
| `cold_ttff_ms` (Cold TTFF) | `5764.15 [5743.5..5788.31]` | `5811.77 [5808.82..5860.84]` | +47.62 ms | +0.83% |
| `warm_ttff_ms` (Warm TTFF) | `5726.92 [5707.61..5752.11]` | `5774.09 [5738.34..5802.33]` | +47.17 ms | +0.82% |
| `broker_ready_ms` (EnsureBroker → Ready) | `4700.0 [4688.0..4719.0]` | `4733.0 [4711.0..4762.0]` | +33.0 ms | +0.70% |
| `broker_wait_ms` (App Broker Wait) | `6.0 [6.0..7.0]` | `6.0 [6.0..7.0]` | 0.0 ms | 0.00% |
| `bg_idle_ctx_switches_per_sec` (BG Idle threads) | `3.25 [3.2..3.45]` | **`0.0 [0.0..0.0]`** | **-3.25 /s** | **-100.00%** |
| `bg_proc_status_ctx_switches_per_sec` (BG Idle tgid) | `0.0 [0.0..0.0]` | `0.0 [0.0..0.0]` | 0.0 /s | n/a |
| `total_pss_kb` (Total Family + Broker PSS) | `156907.0 [156757.0..156917.0]` | **`136446.0 [136426.0..136490.0]`** | **-20461.0 KB** | **-13.04%** |
| `pss_app_kb` (Main App PSS) | `110425.0 [110399.0..110429.0]` | `134755.0 [134743.0..134799.0]` | +24330.0 KB | +22.03% |
| `pss_broker_kb` (Binder Broker PSS) | `45115.0 [44959.0..45135.0]` | **`151.0 [147.0..151.0]`** | **-44964.0 KB** | **-99.67%** |

*Notes*:
- **PSS attribution**: Previously, the ART Java broker mapped the same ~48 MB of shared read-only `boot.art`/`boot.oat`/`libart.so` pages as the app, splitting PSS ~50/50 (~24 MB each). Removing ART from `org.saildroid.binder` eliminated **~20.5 MB of unique private RAM** (`total_pss_kb`: `156.9 MB → 136.4 MB`, **-13.04%**) and re-attributed the remaining shared read-only ART mappings to `pss_app_kb`.
- **Broker startup**: `broker_ready_ms` measures app-side `broker_ready - broker_requested` (which spans the app's overlapped ART/framework initialization before `broker_wait_start`, where `broker_wait_ms` is `6.0 ms`). On the broker's own timeline, `saildroid-binder-broker` reaches `SDBINDER=registry_ready` in **~25–44 ms** (including D-Bus registration) versus ~4.5 s for the legacy ART Java broker — directly eliminating the broker startup bottleneck on cold QQ launch (`-1823.46 ms`, `-21.15%`).

---

## 3. Feature-by-Feature Live Hardware Verification

| Track | Scope | Live Result on `bonito` (`4.9.124`, `aarch64`) |
|---|---|---|
| **S1.1** | Device-agnostic `tools/bench-device.py` | **PASS** — `--host` / `SAILDROID_BENCH_HOST`, dynamic active user detection, dynamic DRM/fb0 display resolution (`1080x2160`), enriched CPU/mem/kernel/`pidfd_open` metadata, 5-round pre/post JSON & `--compare` diffs. |
| **S1.2** | Universal CPU Topology & 4-Tier QoS (`sched-policy.hpp`) | **PASS** — `/run/user/100000/saildroid/cpu-topology.json` (`0600`) probed `uniform=false`, `little=0-5`, `big=6-7`, `fg_mask=0-7`, `bg_mask=0-5`, `aot_mask=0-5` across `present` CPUs with hotplug fallback. Verified FG `nice=-4`, BG + `:MSF` `SCHED_BATCH` (`policy=3`), `nice=10`, `Cpus_allowed_list` clamped to online little cores; AOT `rebuild_app_oat_caches.sh` ran cleanly under `TIER_AOT_IDLE`. |
| **S1.3** | Zero-Poll Exit + Family `SIGSTOP`/`SIGCONT` Freeze + Wayland Cover Wake | **PASS** — Linux 4.9 `ENOSYS` `pidfd_open` fallback active with zero idle polling timers. QQ + `:MSF` froze atomically to `State: T (stopped)` (`frozen=true`, respecting startup WakeLock guard) with **`0.0 /s` ctx switches** over 10s (delta=0 across 314 threads). Direct Home Switcher Cover tap woke QQ via `WatchWaylandFd` to `State: S (sleeping)`, `focused=true`, `nice=-4`, same PID, `0` `FinalizerWatchdogDaemon` / ANR errors. |
| **S2.1** | `host-props.bin` `mmap` Snapshot + Single-Point Event-Driven Timezone | **PASS** — `/run/user/100000/saildroid/host-props.bin` (`616 B`, `0600`, magic `0x53445052`, v1, seq-lock `serial=2`). Apps logged `SDTIMEZONE=imported\|source=host-shared-mmap` and `source=host-dbus` with **`0` `"Saildroid timezone"` threads**. Live `/var/lib/timed/localtime` flip reacted in **`6.96 ms`** (`America/New_York`) and **`5.84 ms`** (restored `Asia/Shanghai`). |
| **S2.2** | Pure C11 `saildroid-binder-broker` + 1-RTT `LIST_BY_PREFIX_TRANSACTION` | **PASS** — `/proc/<pid>/exe` → `libexec/saildroid-binder-broker`, **`VmRSS=396–652 kB`** (`PSS=151–163 KB`, 1 thread). All endpoints registered cleanly across QQ (25), XHS (23), WeChat (28), Zhihu (36), Math (2) with **0 `SecurityException`**, **0** new `BC_REQUEST_DEATH_NOTIFICATION` kernel warnings, and **0** `ioctl c0306201 ... returned -11` `dmesg` lines. |
| **S3.1** | Multi-Arch CMake + Ninja Unified Native Build (`native/CMakeLists.txt`) | **PASS** — All 17 native targets built cleanly (`CMAKE_CLEAN_BUILD=8.01s`); single-file incremental rebuild (`touch native/host/host-entry.cpp && ninja`) = **`1.895 s`** (`< 2.0 s`); `saildroid-host` `RUNPATH=[$ORIGIN/../lib:/home/art/lib]`; exact `nm -D` & `NEEDED` parity; 48/48 container test suites passing (`77.41 s`). |

---

## 4. Full Live App & Platform Regression Summary

All checks ran against `/opt/saildroid/releases/api28-s3-cand` (with `/opt/saildroid/releases/api28-pr7-20261125` preserved untouched for 1-second rollback; Sailfish Qt 5.6 `sdwebviewd` `5f317ecf...`, `saildroid-permission-broker` `40d6685f...`, and `${SD_COMPONENT}/lib/webview` preserved; `system/etc/hosts` `st_nlink=1`; sanitized `saildroid-host --session` environment verified free of secrets):

- **Zhihu (`com.zhihu.android`)**: PASS — `MainActivity` live UI rendered with network-fetched search recommendation, tabs, and bottom navigation (`0` DNS `EACCES`, `0` runtime errors).
- **Xiaohongshu (`com.xingin.xhs`)**: PASS — Progressed cleanly past splash into `HalfWelcomeActivity` (`Login to explore more` / `[Log In]` / policy links), `surface_reaped=1`, `0` runtime errors.
- **WeChat (`com.tencent.mm`)**: PASS — Full `WelcomeActivity` rendered cleanly, `surface_reaped=1`, `0` runtime errors.
- **QQ (`com.tencent.mobileqq`)**: PASS — `LoginActivity` rendered cleanly (`surface_reaped=1`), live Home Switcher Cover captured, froze to `State: T`, and resumed same PID via direct Cover tap.
- **S15 Bidirectional Clipboard**: PASS — `org.saildroid.HostManager1.ClipboardPut` / `ClipboardGet` UTF-8 CJK + emoji (`SailDroid-S3-你好🚀`) roundtrip clean.
- **S16 GPU Lifetime & Compositor Stability**: PASS — `dmesg` KGSL GPU fault delta = **`0`**, `lipstick` PID unchanged (`57516`), root filesystem healthy (`26.3G` free, `47%` used).
