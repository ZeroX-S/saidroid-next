#!/usr/bin/env python3
"""Sailfish OS device 5-round median benchmark & before/after comparison tool (S1.1).

Usage:
  # Collect 5-round baseline on target Sailfish OS device:
  python3 tools/bench-device.py --host user@<device-ip> --rounds 5 \
      --output build/bench/baseline-p1.json

  # Or via environment variable:
  SAILDROID_BENCH_HOST=user@<device-ip> python3 tools/bench-device.py --rounds 5 \
      --output build/bench/baseline-p1.json

  # Compare two benchmark JSON files offline:
  python3 tools/bench-device.py --diff build/bench/before.json build/bench/after.json
  python3 tools/bench-device.py --compare build/bench/before.json build/bench/after.json
"""
from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from typing import Any


SCHEMA = "saildroid-bench-device-v1"
ENV_HOST = "SAILDROID_BENCH_HOST"
DEFAULT_PACKAGE = "com.tencent.mobileqq"

METRIC_SPECS: list[tuple[str, str, str]] = [
    ("cold_ttff_ms", "Cold TTFF", "ms"),
    ("warm_ttff_ms", "Warm TTFF", "ms"),
    ("broker_ready_ms", "EnsureBroker -> Ready", "ms"),
    ("broker_wait_ms", "App Broker Wait", "ms"),
    ("remote_proc_ms", "Child Process Launch", "ms"),
    ("bg_idle_ctx_switches_per_sec", "BG Idle Ctx Switches/s (threads)", "/s"),
    ("bg_proc_status_ctx_switches_per_sec", "BG Idle Ctx Switches/s (tgid)", "/s"),
    ("total_pss_kb", "Total Family + Broker PSS", "KB"),
    ("pss_app_kb", "Main App PSS", "KB"),
    ("pss_children_kb", "Child Services PSS", "KB"),
    ("pss_helpers_kb", "Helper (WebView/Media) PSS", "KB"),
    ("pss_broker_kb", "Binder Broker PSS", "KB"),
]


REMOTE_PROBE = r"""
import ctypes
import errno
import json
import os
from pathlib import Path
import pwd
import re
import signal
import subprocess
import sys
import time

CFG = json.loads(sys.stdin.read())
PKG = CFG["package"]
ROUNDS = int(CFG["rounds"])
TIMEOUT_S = float(CFG["timeout"])
BG_SETTLE_S = float(CFG["bg_settle"])
BG_WINDOW_S = float(CFG["bg_seconds"])

def _detect_active_session_user():
    run_user = Path("/run/user")
    if run_user.is_dir():
        candidates = []
        for entry in run_user.iterdir():
            if not entry.name.isdigit():
                continue
            uid = int(entry.name)
            if uid < 1000:
                continue
            has_dbus = (entry / "dbus" / "user_bus_socket").exists()
            has_wayland = any(entry.glob("wayland-*"))
            if has_dbus or has_wayland:
                candidates.append((0 if has_dbus else 1, uid))
        for _, uid in sorted(candidates):
            try:
                return pwd.getpwuid(uid)
            except KeyError:
                continue
    for fallback_name in ("defaultuser", "nemo"):
        try:
            return pwd.getpwnam(fallback_name)
        except KeyError:
            continue
    non_system = [
        p for p in sorted(pwd.getpwall(), key=lambda x: x.pw_uid)
        if p.pw_uid >= 1000 and p.pw_name not in ("nobody", "nfsnobody")
    ]
    interactive = [
        p for p in non_system
        if not (p.pw_shell.endswith("nologin") or p.pw_shell.endswith("/false"))
    ]
    if interactive:
        return interactive[0]
    if non_system:
        return non_system[0]
    return pwd.getpwuid(os.getuid())

def resolve_target_user():
    if os.getuid() != 0:
        u = pwd.getpwuid(os.getuid())
    else:
        u = _detect_active_session_user()
    env = dict(os.environ)
    runtime_dir = f"/run/user/{u.pw_uid}"
    env.update(
        HOME=u.pw_dir,
        USER=u.pw_name,
        LOGNAME=u.pw_name,
        XDG_RUNTIME_DIR=runtime_dir,
        DBUS_SESSION_BUS_ADDRESS=f"unix:path={runtime_dir}/dbus/user_bus_socket",
    )
    run_kw = {}
    if os.getuid() == 0 and u.pw_uid != 0:
        run_kw = dict(
            user=u.pw_uid,
            group=u.pw_gid,
            extra_groups=os.getgrouplist(u.pw_name, u.pw_gid),
        )
    return u, Path(runtime_dir) / "saildroid", env, run_kw

USER_INFO, STATE_DIR, USER_ENV, USER_KW = resolve_target_user()

def parse_cpu_list(spec: str) -> list[int]:
    cpus: set[int] = set()
    for part in spec.strip().split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            lo_s, hi_s = part.split("-", 1)
            if lo_s.isdigit() and hi_s.isdigit():
                lo, hi = int(lo_s), int(hi_s)
                if hi >= lo:
                    cpus.update(range(lo, hi + 1))
        elif part.isdigit():
            cpus.add(int(part))
    return sorted(cpus)

def read_int_file(path: Path) -> int | None:
    try:
        raw = path.read_text(errors="replace").strip()
        if raw.isdigit():
            return int(raw)
    except OSError:
        pass
    return None

def probe_cpu_metadata() -> dict:
    cpu_root = Path("/sys/devices/system/cpu")
    online_raw = ""
    try:
        online_raw = (cpu_root / "online").read_text(errors="replace").strip()
    except OSError:
        pass
    cpu_online = parse_cpu_list(online_raw) if online_raw else list(range(os.cpu_count() or 1))

    present_raw = ""
    try:
        present_raw = (cpu_root / "present").read_text(errors="replace").strip()
    except OSError:
        pass
    cpu_present = parse_cpu_list(present_raw) if present_raw else list(cpu_online)

    cpu_dirs: list[tuple[int, Path]] = []
    if cpu_root.is_dir():
        for entry in cpu_root.iterdir():
            if entry.name.startswith("cpu") and entry.name[3:].isdigit():
                cpu_dirs.append((int(entry.name[3:]), entry))
    cpu_dirs.sort(key=lambda item: item[0])

    cap_map: dict[int, list[int]] = {}
    freq_map: dict[int, list[int]] = {}
    for cid, cdir in cpu_dirs:
        cap = read_int_file(cdir / "cpu_capacity")
        if cap is not None:
            cap_map.setdefault(cap, []).append(cid)
        freq = read_int_file(cdir / "cpufreq" / "cpuinfo_max_freq")
        if freq is None:
            freq = read_int_file(cdir / "cpufreq" / "scaling_max_freq")
        if freq is not None:
            freq_map.setdefault(freq, []).append(cid)

    clusters = []
    if cap_map:
        for val in sorted(cap_map):
            clusters.append({"metric": "cpu_capacity", "value": val, "cpus": sorted(cap_map[val])})
    elif freq_map:
        for val in sorted(freq_map):
            clusters.append({"metric": "cpuinfo_max_freq", "value": val, "cpus": sorted(freq_map[val])})
    else:
        all_cpus = [cid for cid, _ in cpu_dirs] or cpu_present
        clusters.append({"metric": "unknown", "value": None, "cpus": sorted(all_cpus)})

    return {
        "cpu_online": cpu_online,
        "cpu_present": cpu_present,
        "cpu_clusters": clusters,
    }

def probe_mem_total_kb() -> int | None:
    try:
        for line in Path("/proc/meminfo").read_text(errors="replace").splitlines():
            if line.startswith("MemTotal:"):
                parts = line.split()
                if len(parts) >= 2 and parts[1].isdigit():
                    return int(parts[1])
    except OSError:
        pass
    return None

def probe_pidfd_open_supported() -> bool:
    if hasattr(os, "pidfd_open"):
        try:
            fd = os.pidfd_open(os.getpid(), 0)
            os.close(fd)
            return True
        except OSError as exc:
            return exc.errno != errno.ENOSYS
    try:
        libc = ctypes.CDLL(None, use_errno=True)
        machine = os.uname().machine.lower()
        if machine.startswith("mips64"):
            sysno = 5434
        elif machine.startswith("mips"):
            sysno = 4434
        elif machine == "alpha":
            sysno = 544
        else:
            sysno = 434
        ctypes.set_errno(0)
        fd = libc.syscall(ctypes.c_long(sysno), ctypes.c_int(os.getpid()), ctypes.c_uint(0))
        if fd >= 0:
            os.close(fd)
            return True
        return ctypes.get_errno() != errno.ENOSYS
    except Exception:
        return False

def _parse_resolution(text: str) -> tuple[int, int] | None:
    match = re.search(r"(\d+)\s*[xX,]\s*(\d+)", text)
    if not match:
        return None
    w, h = int(match.group(1)), int(match.group(2))
    if w >= 100 and h >= 100:
        return w, h
    return None

def detect_display_size() -> tuple[int, int, str]:
    fb0 = Path("/sys/class/graphics/fb0/virtual_size")
    try:
        if fb0.is_file():
            parsed = _parse_resolution(fb0.read_text(errors="replace"))
            if parsed:
                return parsed[0], parsed[1], "fb0"
    except OSError:
        pass

    drm_root = Path("/sys/class/drm")
    if drm_root.is_dir():
        candidates = []
        for modes_path in sorted(drm_root.glob("*/modes")):
            try:
                lines = [ln.strip() for ln in modes_path.read_text(errors="replace").splitlines() if ln.strip()]
            except OSError:
                continue
            parsed = None
            for ln in lines:
                parsed = _parse_resolution(ln)
                if parsed:
                    break
            if not parsed:
                continue
            cdir = modes_path.parent
            try:
                enabled = (cdir / "enabled").read_text(errors="replace").strip().lower()
            except OSError:
                enabled = ""
            try:
                status = (cdir / "status").read_text(errors="replace").strip().lower()
            except OSError:
                status = ""
            is_virtual = "virtual" in cdir.name.lower()
            rank = (
                0 if enabled == "enabled" else 1,
                0 if status == "connected" else 1,
                1 if is_virtual else 0,
                cdir.name,
            )
            candidates.append((rank, parsed[0], parsed[1], f"drm:{cdir.name}"))
        if candidates:
            candidates.sort(key=lambda item: item[0])
            _, w, h, src = candidates[0]
            return w, h, src

    return 1080, 1920, "default"

def resolve_launcher() -> str:
    candidates = [
        "/home/art/current/libexec/saildroid-app",
        "/home/art/bin/saildroid-open",
    ]
    for path in candidates:
        if os.path.isfile(path) and os.access(path, os.X_OK):
            return path
    raise RuntimeError("No executable SailDroid launcher found under /home/art")

LAUNCHER = resolve_launcher()

def mono_ms() -> float:
    return time.monotonic() * 1000.0

def pid_alive(pid: int) -> bool:
    if not isinstance(pid, int) or pid <= 1:
        return False
    try:
        status_text = Path(f"/proc/{pid}/status").read_text(errors="replace")
        for line in status_text.splitlines():
            if line.startswith("State:") and "\tZ" in line:
                return False
        return True
    except OSError:
        return False

def read_json_safe(path: Path):
    try:
        return json.loads(path.read_text(errors="replace"))
    except Exception:
        return None

def list_uid_saildroid_pids(include_session: bool, include_broker: bool) -> list[int]:
    found = set()
    if STATE_DIR.is_dir():
        for entry in STATE_DIR.iterdir():
            if entry.suffix == ".json" or entry.name == "host-manager.state":
                if entry.name == "host-manager.state" and not include_session:
                    continue
                if entry.name == "org.saildroid.binder.json" and not include_broker:
                    continue
                data = read_json_safe(entry)
                if isinstance(data, dict) and isinstance(data.get("pid"), int):
                    pid = data["pid"]
                    if pid_alive(pid):
                        found.add(pid)
    for proc_entry in Path("/proc").iterdir():
        if not proc_entry.name.isdigit():
            continue
        pid = int(proc_entry.name)
        try:
            if proc_entry.stat().st_uid != USER_INFO.pw_uid:
                continue
            cmdline = (proc_entry / "cmdline").read_bytes().replace(b"\x00", b" ").decode("utf-8", "replace")
        except OSError:
            continue
        if PKG in cmdline or "sdwebviewd" in cmdline or "sdwebview-host" in cmdline:
            found.add(pid)
        elif include_broker and ("--broker" in cmdline or "org.saildroid.binder" in cmdline):
            found.add(pid)
        elif include_session and ("--session" in cmdline and "saildroid" in cmdline):
            found.add(pid)
    return sorted(found)

def stop_processes(cold: bool) -> None:
    subprocess.run(
        [LAUNCHER, "--package", PKG, "--close"],
        env=USER_ENV,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        timeout=20,
        **USER_KW,
    )
    if cold:
        subprocess.run(
            [LAUNCHER, "--broker", "--close"],
            env=USER_ENV,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=15,
            **USER_KW,
        )
    pids = list_uid_saildroid_pids(include_session=cold, include_broker=cold)
    for pid in pids:
        try:
            pgid = os.getpgid(pid)
            if pgid > 1 and pgid == pid:
                os.killpg(pgid, signal.SIGCONT)
                os.killpg(pgid, signal.SIGTERM)
            else:
                os.kill(pid, signal.SIGCONT)
                os.kill(pid, signal.SIGTERM)
        except OSError:
            pass
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        remaining = [
            p for p in list_uid_saildroid_pids(include_session=cold, include_broker=cold)
            if pid_alive(p)
        ]
        if not remaining:
            break
        time.sleep(0.1)
    for pid in list_uid_saildroid_pids(include_session=cold, include_broker=cold):
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError:
            pass
    if cold and STATE_DIR.is_dir():
        for name in (f"{PKG}.json", "org.saildroid.binder.json", "host-manager.state"):
            target = STATE_DIR / name
            try:
                target.unlink()
            except OSError:
                pass
    else:
        try:
            (STATE_DIR / f"{PKG}.json").unlink()
        except OSError:
            pass
    time.sleep(0.35)

PHASE_RE = re.compile(r"SDHOST=phase\|name=([A-Za-z0-9_.-]+)\|mono_ms=(\d+)")

def parse_phases(log_text: str) -> dict[str, int]:
    phases: dict[str, int] = {}
    for match in PHASE_RE.finditer(log_text):
        name, value = match.group(1), int(match.group(2))
        phases.setdefault(name, value)
    return phases

def parse_pss_kb(pid: int) -> int:
    rollup = Path(f"/proc/{pid}/smaps_rollup")
    try:
        if rollup.is_file():
            for line in rollup.read_text(errors="replace").splitlines():
                if line.startswith("Pss:"):
                    return int(line.split()[1])
    except OSError:
        pass
    smaps = Path(f"/proc/{pid}/smaps")
    total = 0
    try:
        with smaps.open("r", errors="replace") as handle:
            for line in handle:
                if line.startswith("Pss:"):
                    total += int(line.split()[1])
    except OSError:
        return 0
    return total

def parse_status_ctx_switches(status_path: Path) -> int:
    vol = 0
    nonvol = 0
    try:
        for line in status_path.read_text(errors="replace").splitlines():
            if line.startswith("voluntary_ctxt_switches:"):
                vol = int(line.split()[1])
            elif line.startswith("nonvoluntary_ctxt_switches:"):
                nonvol = int(line.split()[1])
    except OSError:
        return 0
    return vol + nonvol

def proc_ctx_switches(pid: int) -> tuple[int, int]:
    tgid_switches = parse_status_ctx_switches(Path(f"/proc/{pid}/status"))
    task_dir = Path(f"/proc/{pid}/task")
    thread_sum = 0
    counted = 0
    try:
        for tid_entry in task_dir.iterdir():
            if tid_entry.name.isdigit():
                thread_sum += parse_status_ctx_switches(tid_entry / "status")
                counted += 1
    except OSError:
        pass
    if counted == 0:
        thread_sum = tgid_switches
    return thread_sum, tgid_switches

def discover_family_pids() -> dict[str, list[int]]:
    app_pids: set[int] = set()
    child_pids: set[int] = set()
    helper_pids: set[int] = set()
    broker_pids: set[int] = set()
    session_pids: set[int] = set()
    app_pgids: set[int] = set()

    main_state = read_json_safe(STATE_DIR / f"{PKG}.json") or {}
    if isinstance(main_state.get("pid"), int) and pid_alive(main_state["pid"]):
        app_pids.add(main_state["pid"])
        try:
            app_pgids.add(os.getpgid(main_state["pid"]))
        except OSError:
            pass

    if STATE_DIR.is_dir():
        for entry in STATE_DIR.glob(f"{PKG}.service.*.json"):
            st = read_json_safe(entry) or {}
            pid = st.get("pid")
            if isinstance(pid, int) and pid_alive(pid):
                child_pids.add(pid)
                try:
                    app_pgids.add(os.getpgid(pid))
                except OSError:
                    pass
        broker_st = read_json_safe(STATE_DIR / "org.saildroid.binder.json") or {}
        if isinstance(broker_st.get("pid"), int) and pid_alive(broker_st["pid"]):
            broker_pids.add(broker_st["pid"])
        mgr_st = read_json_safe(STATE_DIR / "host-manager.state") or {}
        if isinstance(mgr_st.get("pid"), int) and pid_alive(mgr_st["pid"]):
            session_pids.add(mgr_st["pid"])

    known = app_pids | child_pids | broker_pids | session_pids
    for proc_entry in Path("/proc").iterdir():
        if not proc_entry.name.isdigit():
            continue
        pid = int(proc_entry.name)
        if pid in known or not pid_alive(pid):
            continue
        try:
            if proc_entry.stat().st_uid != USER_INFO.pw_uid:
                continue
            pgid = os.getpgid(pid)
            cmdline = (proc_entry / "cmdline").read_bytes().replace(b"\x00", b" ").decode("utf-8", "replace")
        except OSError:
            continue
        if pgid in app_pgids or "sdwebview" in cmdline or "WPEWebProcess" in cmdline or "WPENetworkProcess" in cmdline:
            helper_pids.add(pid)

    return {
        "app": sorted(app_pids),
        "children": sorted(child_pids),
        "helpers": sorted(helper_pids),
        "broker": sorted(broker_pids),
        "session": sorted(session_pids),
    }

def launch_and_measure_ttff() -> dict:
    state_file = STATE_DIR / f"{PKG}.json"
    old_state = read_json_safe(state_file) or {}
    old_launch_id = old_state.get("launch_id")

    spawn_mono_ms = mono_ms()
    proc = subprocess.Popen(
        [LAUNCHER, "--package", PKG],
        env=USER_ENV,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
        **USER_KW,
    )
    deadline = time.monotonic() + TIMEOUT_S
    active_state = None
    log_path: Path | None = None
    drawn_mono_ms: float | None = None
    remote_ready_mono_ms: float | None = None
    first_remote_seen_ms: float | None = None

    while time.monotonic() < deadline:
        st = read_json_safe(state_file)
        if isinstance(st, dict) and st.get("launch_id") and st.get("launch_id") != old_launch_id:
            active_state = st
            if st.get("log"):
                log_path = Path(st["log"])
            if st.get("state") == "exited":
                raise RuntimeError(f"Package {PKG} exited before first frame: {st}")

        if STATE_DIR.is_dir() and first_remote_seen_ms is None:
            if any(STATE_DIR.glob(f"{PKG}.service.*.json")):
                first_remote_seen_ms = mono_ms()

        if log_path and log_path.is_file():
            try:
                text = log_path.read_text(errors="replace")
            except OSError:
                text = ""
            if remote_ready_mono_ms is None and "SDSERVICE=remote_process_ready" in text:
                remote_ready_mono_ms = mono_ms()
            if (
                "SDWINDOW_SESSION=drawn" in text
                or "SDSURFACE=buffer_committed" in text
                or (active_state and active_state.get("first_frame_seen"))
            ):
                drawn_mono_ms = mono_ms()
                break
        time.sleep(0.015)

    try:
        proc.poll()
    except Exception:
        pass

    if drawn_mono_ms is None or active_state is None:
        raise TimeoutError(f"Timed out ({TIMEOUT_S}s) waiting for {PKG} SDWINDOW_SESSION=drawn")

    # Allow short window for broker/remote logs to flush if child spawn raced first frame.
    time.sleep(0.25)
    log_text = log_path.read_text(errors="replace") if (log_path and log_path.is_file()) else ""
    phases = parse_phases(log_text)
    launch_origin_ms = float(phases.get("launch", spawn_mono_ms))
    ttff_ms = max(0.0, drawn_mono_ms - launch_origin_ms)

    broker_wait_ms = None
    if "broker_wait_start" in phases and "broker_ready" in phases:
        broker_wait_ms = float(max(0, phases["broker_ready"] - phases["broker_wait_start"]))

    broker_ready_ms = None
    if "broker_requested" in phases and "broker_ready" in phases:
        broker_ready_ms = float(max(0, phases["broker_ready"] - phases["broker_requested"]))
    else:
        broker_st = read_json_safe(STATE_DIR / "org.saildroid.binder.json") or {}
        broker_log = Path(broker_st["log"]) if broker_st.get("log") else None
        if broker_log and broker_log.is_file():
            b_phases = parse_phases(broker_log.read_text(errors="replace"))
            if "launch" in b_phases and "registered" in b_phases and "broker_ready" in phases:
                broker_ready_ms = float(max(0, phases["broker_ready"] - b_phases["launch"]))

    remote_proc_ms = None
    if STATE_DIR.is_dir():
        child_durations = []
        for entry in sorted(STATE_DIR.glob(f"{PKG}.service.*.json")):
            cst = read_json_safe(entry) or {}
            clog = Path(cst["log"]) if cst.get("log") else None
            if clog and clog.is_file():
                ctext = clog.read_text(errors="replace")
                cphases = parse_phases(ctext)
                if "launch" in cphases and remote_ready_mono_ms is not None and remote_ready_mono_ms >= cphases["launch"]:
                    child_durations.append(float(remote_ready_mono_ms - cphases["launch"]))
                elif "launch" in cphases and "admission_acquired" in cphases:
                    child_durations.append(float(max(0, cphases["admission_acquired"] - cphases["launch"])))
        if child_durations:
            remote_proc_ms = round(child_durations[0], 2)
        elif first_remote_seen_ms is not None and remote_ready_mono_ms is not None and remote_ready_mono_ms >= first_remote_seen_ms:
            remote_proc_ms = round(remote_ready_mono_ms - first_remote_seen_ms, 2)

    return {
        "ttff_ms": round(ttff_ms, 2),
        "broker_ready_ms": round(broker_ready_ms, 2) if broker_ready_ms is not None else None,
        "broker_wait_ms": round(broker_wait_ms, 2) if broker_wait_ms is not None else None,
        "remote_proc_ms": remote_proc_ms,
        "launch_id": active_state.get("launch_id"),
        "pid": active_state.get("pid"),
    }

def _is_backgrounded(st: dict) -> bool:
    return bool(st.get("task_background")) or st.get("visibility") == 0 or st.get("focused") is False

def background_application() -> dict:
    methods_tried = []
    dbus_cmds = [
        [
            "gdbus", "call", "--session",
            "--dest", "org.nemomobile.lipstick",
            "--object-path", "/org/nemomobile/lipstick/windowmanager",
            "--method", "org.nemomobile.lipstick.WindowManager.showHome",
        ],
        [
            "dbus-send", "--session", "--print-reply",
            "--dest=org.nemomobile.lipstick",
            "/org/nemomobile/lipstick/windowmanager",
            "org.nemomobile.lipstick.WindowManager.showHome",
        ],
        [
            "gdbus", "call", "--session",
            "--dest", "org.nemomobile.lipstick",
            "--object-path", "/org/nemomobile/lipstick/windowmanager",
            "--method", "org.nemomobile.lipstick.WindowManager.minimizeActiveWindow",
        ],
        [
            "dbus-send", "--session", "--print-reply",
            "--dest=org.nemomobile.lipstick",
            "/org/nemomobile/lipstick/windowmanager",
            "org.nemomobile.lipstick.WindowManager.minimizeActiveWindow",
        ],
    ]
    for cmd in dbus_cmds:
        try:
            r = subprocess.run(cmd, env=USER_ENV, capture_output=True, text=True, timeout=5, **USER_KW)
            methods_tried.append(f"{cmd[0]}:{cmd[-1].rsplit('.', 1)[-1]}:{r.returncode}")
            if r.returncode == 0:
                break
        except Exception as exc:
            methods_tried.append(f"{cmd[0]}:{type(exc).__name__}")

    time.sleep(0.4)
    st = read_json_safe(STATE_DIR / f"{PKG}.json") or {}
    is_bg = _is_backgrounded(st)
    disp_w, disp_h, disp_src = detect_display_size()
    if not is_bg and os.path.isfile("/home/art/bin/sdinput") and os.access("/home/art/bin/sdinput", os.X_OK):
        x1, y1 = max(1, disp_w - 2), max(1, disp_h // 2)
        x2, y2 = max(1, disp_w // 3), y1
        try:
            r = subprocess.run(
                ["/home/art/bin/sdinput", "swipe", str(x1), str(y1), str(x2), str(y2), "300", "24"],
                capture_output=True, text=True, timeout=8,
            )
            methods_tried.append(f"sdinput({x1},{y1}->{x2},{y2}):{r.returncode}")
            wait_deadline = time.monotonic() + 1.5
            while time.monotonic() < wait_deadline:
                st = read_json_safe(STATE_DIR / f"{PKG}.json") or {}
                is_bg = _is_backgrounded(st)
                if is_bg:
                    break
                time.sleep(0.1)
        except Exception as exc:
            methods_tried.append(f"sdinput:{type(exc).__name__}")
    return {
        "backgrounded": is_bg,
        "methods": methods_tried,
        "display_size": [disp_w, disp_h],
        "display_source": disp_src,
    }

def measure_pss_and_bg_idle() -> dict:
    family = discover_family_pids()
    pss_app = sum(parse_pss_kb(p) for p in family["app"])
    pss_children = sum(parse_pss_kb(p) for p in family["children"])
    pss_helpers = sum(parse_pss_kb(p) for p in family["helpers"])
    pss_broker = sum(parse_pss_kb(p) for p in family["broker"])
    pss_session = sum(parse_pss_kb(p) for p in family["session"])
    total_pss = pss_app + pss_children + pss_helpers + pss_broker + pss_session

    bg_info = background_application()
    if BG_SETTLE_S > 0:
        time.sleep(BG_SETTLE_S)

    family_before = discover_family_pids()
    tracked_pids = sorted(set(family_before["app"] + family_before["children"] + family_before["helpers"]))
    before_sw = {pid: proc_ctx_switches(pid) for pid in tracked_pids if pid_alive(pid)}
    t0 = time.monotonic()
    time.sleep(BG_WINDOW_S)
    elapsed = max(1e-6, time.monotonic() - t0)
    family_after = discover_family_pids()
    after_pids = sorted(set(tracked_pids) | set(family_after["app"] + family_after["children"] + family_after["helpers"]))

    delta_threads = 0
    delta_tgid = 0
    alive_after = 0
    for pid in after_pids:
        if not pid_alive(pid):
            continue
        alive_after += 1
        cur_threads, cur_tgid = proc_ctx_switches(pid)
        prev_threads, prev_tgid = before_sw.get(pid, (0, 0))
        delta_threads += max(0, cur_threads - prev_threads)
        delta_tgid += max(0, cur_tgid - prev_tgid)

    return {
        "total_pss_kb": total_pss,
        "pss_app_kb": pss_app,
        "pss_children_kb": pss_children,
        "pss_helpers_kb": pss_helpers,
        "pss_broker_kb": pss_broker,
        "pss_session_kb": pss_session,
        "bg_idle_ctx_switches_per_sec": round(delta_threads / elapsed, 3),
        "bg_proc_status_ctx_switches_per_sec": round(delta_tgid / elapsed, 3),
        "bg_window_sec": round(elapsed, 2),
        "bg_tracked_pids": alive_after,
        "background_state": bg_info,
    }

rounds_out = []
for idx in range(1, ROUNDS + 1):
    stop_processes(cold=True)
    cold = launch_and_measure_ttff()

    stop_processes(cold=False)
    warm = launch_and_measure_ttff()
    time.sleep(1.0)
    steady = measure_pss_and_bg_idle()

    row = {
        "round": idx,
        "cold_ttff_ms": cold["ttff_ms"],
        "warm_ttff_ms": warm["ttff_ms"],
        "broker_ready_ms": cold["broker_ready_ms"],
        "broker_wait_ms": cold["broker_wait_ms"],
        "remote_proc_ms": cold["remote_proc_ms"] if cold["remote_proc_ms"] is not None else warm["remote_proc_ms"],
        **steady,
    }
    rounds_out.append(row)
    sys.stderr.write(
        f"[round {idx}/{ROUNDS}] cold={row['cold_ttff_ms']}ms warm={row['warm_ttff_ms']}ms "
        f"broker_ready={row['broker_ready_ms']}ms bg_ctx={row['bg_idle_ctx_switches_per_sec']}/s "
        f"pss={row['total_pss_kb']}KB\n"
    )
    sys.stderr.flush()

stop_processes(cold=False)
uname = os.uname()
cpu_meta = probe_cpu_metadata()
disp_w, disp_h, disp_src = detect_display_size()
print(json.dumps({
    "device": {
        "nodename": uname.nodename,
        "release": uname.release,
        "kernel_release": uname.release,
        "machine": uname.machine,
        "uid": USER_INFO.pw_uid,
        "user": USER_INFO.pw_name,
        "launcher": LAUNCHER,
        "display_size": {"width": disp_w, "height": disp_h, "source": disp_src},
        "cpu_online": cpu_meta["cpu_online"],
        "cpu_present": cpu_meta["cpu_present"],
        "cpu_clusters": cpu_meta["cpu_clusters"],
        "mem_total_kb": probe_mem_total_kb(),
        "pidfd_open_supported": probe_pidfd_open_supported(),
    },
    "rounds": rounds_out,
}))
"""


def summarize_values(values: list[float]) -> dict[str, Any] | None:
    clean = [float(v) for v in values if v is not None and not math.isnan(float(v))]
    if not clean:
        return None
    med = round(statistics.median(clean), 3)
    lo = round(min(clean), 3)
    hi = round(max(clean), 3)
    mean = round(statistics.fmean(clean), 3)
    return {
        "median": med,
        "min": lo,
        "max": hi,
        "mean": mean,
        "count": len(clean),
        "formatted": f"{med} [{lo}..{hi}]",
        "samples": clean,
    }


def aggregate_rounds(rounds: list[dict[str, Any]]) -> dict[str, Any]:
    metrics: dict[str, Any] = {}
    for key, label, unit in METRIC_SPECS:
        vals = [r.get(key) for r in rounds if r.get(key) is not None]
        summary = summarize_values(vals)
        if summary is not None:
            summary["label"] = label
            summary["unit"] = unit
        metrics[key] = summary
    return metrics


def format_summary_table(report: dict[str, Any]) -> str:
    lines = [
        f"# SailDroid Device Benchmark (`{report['package']}` on `{report['host']}`, {report['rounds_requested']} rounds)",
        "",
        "| Metric | Median [Min..Max] | Mean | Unit | N |",
        "|---|---:|---:|---|---:|",
    ]
    metrics = report.get("metrics", {})
    for key, label, unit in METRIC_SPECS:
        entry = metrics.get(key)
        if not entry:
            lines.append(f"| `{key}` ({label}) | n/a | n/a | {unit} | 0 |")
        else:
            lines.append(
                f"| `{key}` ({label}) | `{entry['formatted']}` | {entry['mean']} | {unit} | {entry['count']} |"
            )
    return "\n".join(lines)


def compare_reports(before_path: Path, after_path: Path) -> tuple[dict[str, Any], str]:
    before = json.loads(before_path.read_text(encoding="utf-8"))
    after = json.loads(after_path.read_text(encoding="utf-8"))
    if before.get("schema") != SCHEMA or after.get("schema") != SCHEMA:
        raise SystemExit(f"ERROR: expected schema {SCHEMA!r} in both input files")

    b_metrics = before.get("metrics") or {}
    a_metrics = after.get("metrics") or {}
    comparisons: dict[str, Any] = {}
    table = [
        f"# SailDroid Benchmark Diff: `{before_path.name}` -> `{after_path.name}`",
        "",
        "| Metric | Before (`median [min..max]`) | After (`median [min..max]`) | Delta (median) | Change % |",
        "|---|---:|---:|---:|---:|",
    ]
    for key, label, unit in METRIC_SPECS:
        bm = b_metrics.get(key)
        am = a_metrics.get(key)
        if not bm and not am:
            continue
        b_fmt = bm["formatted"] if bm else "n/a"
        a_fmt = am["formatted"] if am else "n/a"
        if bm and am:
            b_med = float(bm["median"])
            a_med = float(am["median"])
            delta = round(a_med - b_med, 3)
            pct = round(((a_med - b_med) / b_med) * 100.0, 2) if abs(b_med) > 1e-9 else None
            sign = "+" if delta > 0 else ""
            delta_str = f"{sign}{delta} {unit}"
            pct_str = f"{'+' if pct and pct > 0 else ''}{pct:.2f}%" if pct is not None else "n/a"
        else:
            delta = None
            pct = None
            delta_str = "n/a"
            pct_str = "n/a"
        comparisons[key] = {
            "label": label,
            "unit": unit,
            "before": bm,
            "after": am,
            "delta_median": delta,
            "delta_percent": pct,
        }
        table.append(f"| `{key}` ({label}) | `{b_fmt}` | `{a_fmt}` | {delta_str} | {pct_str} |")

    diff_obj = {
        "schema": "saildroid-bench-diff-v1",
        "before_file": str(before_path),
        "after_file": str(after_path),
        "before_package": before.get("package"),
        "after_package": after.get("package"),
        "metrics": comparisons,
    }
    return diff_obj, "\n".join(table)


def run_remote_benchmark(args: argparse.Namespace) -> dict[str, Any]:
    ssh_cmd = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
    run_env = dict(os.environ)
    askpass_path: str | None = None
    if os.environ.get("SSHPASS"):
        sshpass = shutil.which("sshpass")
        if sshpass:
            ssh_cmd = [sshpass, "-e", "ssh", "-o", "StrictHostKeyChecking=no", "-o", "ConnectTimeout=10"]
        else:
            with tempfile.NamedTemporaryFile("w", prefix="sd-askpass-", suffix=".sh", delete=False) as tf:
                tf.write("#!/bin/sh\nprintf '%s\\n' \"$SSHPASS\"\n")
                askpass_path = tf.name
            os.chmod(askpass_path, 0o700)
            ssh_cmd = ["ssh", "-o", "StrictHostKeyChecking=no", "-o", "ConnectTimeout=10"]
            run_env["SSH_ASKPASS"] = askpass_path
            run_env["SSH_ASKPASS_REQUIRE"] = "force"
            run_env.setdefault("DISPLAY", ":0")
    for opt in args.ssh_opt:
        ssh_cmd.extend(["-o", opt])
    ssh_cmd.append(args.host)

    payload = json.dumps({
        "package": args.package,
        "rounds": args.rounds,
        "timeout": args.timeout,
        "bg_settle": args.bg_settle,
        "bg_seconds": args.bg_seconds,
    })
    total_timeout = int(args.rounds * (args.timeout * 2 + args.bg_settle + args.bg_seconds + 45) + 60)

    # Pass both probe script and JSON config cleanly via python3 -c + stdin.
    remote_invocation = ssh_cmd + [
        "python3 -c 'import sys; code, cfg = sys.stdin.read().split(\"\\n__SD_BENCH_CFG__\\n\", 1); "
        "import io; sys.stdin = io.StringIO(cfg); exec(compile(code, \"<bench-probe>\", \"exec\"))'"
    ]
    combined_input = REMOTE_PROBE + "\n__SD_BENCH_CFG__\n" + payload
    try:
        proc = subprocess.run(
            remote_invocation,
            input=combined_input,
            text=True,
            capture_output=True,
            timeout=total_timeout,
            env=run_env,
        )
    finally:
        if askpass_path:
            try:
                os.unlink(askpass_path)
            except OSError:
                pass
    if proc.stderr:
        sys.stderr.write(proc.stderr)
        sys.stderr.flush()
    if proc.returncode != 0:
        raise SystemExit(
            f"ERROR: remote benchmark failed on {args.host} (rc={proc.returncode}):\n"
            f"{proc.stdout}\n{proc.stderr}"
        )
    lines = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
    if not lines:
        raise SystemExit("ERROR: remote probe produced empty output")
    raw = json.loads(lines[-1])
    rounds = raw["rounds"]
    return {
        "schema": SCHEMA,
        "host": args.host,
        "package": args.package,
        "rounds_requested": args.rounds,
        "bg_settle_seconds": args.bg_settle,
        "bg_window_seconds": args.bg_seconds,
        "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "device": raw.get("device", {}),
        "metrics": aggregate_rounds(rounds),
        "rounds": rounds,
    }


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument(
        "--host",
        default=os.environ.get(ENV_HOST) or None,
        help=f"Target Sailfish OS SSH host (or set {ENV_HOST})",
    )
    parser.add_argument("--package", default=DEFAULT_PACKAGE, help=f"Android package to benchmark (default: {DEFAULT_PACKAGE})")
    parser.add_argument("--rounds", type=int, default=5, help="Number of benchmark rounds (default: 5)")
    parser.add_argument("--bg-seconds", type=float, default=30.0, help="Background idle observation window in seconds (default: 30)")
    parser.add_argument("--bg-settle", type=float, default=5.0, help="Settle seconds after backgrounding before sampling (default: 5)")
    parser.add_argument("--timeout", type=float, default=60.0, help="Per-launch first-frame timeout in seconds (default: 60)")
    parser.add_argument("--ssh-opt", action="append", default=[], metavar="OPT", help="Extra ssh -o option (repeatable)")
    parser.add_argument("-o", "--output", type=Path, default=None, help="Write JSON report (or diff JSON) to this path")
    diff_group = parser.add_mutually_exclusive_group()
    diff_group.add_argument("--diff", nargs=2, metavar=("BEFORE_JSON", "AFTER_JSON"), type=Path, help="Compare two benchmark JSON reports")
    diff_group.add_argument("--compare", nargs=2, metavar=("BEFORE_JSON", "AFTER_JSON"), type=Path, help="Alias for --diff")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    pair = args.diff or args.compare
    if pair:
        diff_obj, markdown = compare_reports(pair[0], pair[1])
        print(markdown)
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(json.dumps(diff_obj, indent=2) + "\n", encoding="utf-8")
            print(f"\nWrote diff JSON to {args.output}", file=sys.stderr)
        return 0

    if not args.host:
        raise SystemExit(f"ERROR: --host or {ENV_HOST} is required")
    if args.rounds < 1:
        raise SystemExit("ERROR: --rounds must be >= 1")

    report = run_remote_benchmark(args)
    summary_md = format_summary_table(report)
    print(summary_md, file=sys.stderr)
    serialized = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(serialized, encoding="utf-8")
        print(f"\nWrote benchmark JSON to {args.output}", file=sys.stderr)
    print(serialized, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
