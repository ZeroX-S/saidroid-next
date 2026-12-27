#!/bin/sh
# Compile and atomically install API 28 per-app OAT/VDEX caches
# (oat/arm64/{base.odex,base.vdex,saidroid-cache-manifest.json}) on-device
# against the active API 28 release's boot.art so ART skips runtime DEX
# extraction and DexFileVerifier, matching runtime ClassLoaderContext (S12)
# and leveraging JIT profiles (speed-profile) or full ARM64 AOT (speed) (S4.5).
#
# Usage (run as root via devel-su AFTER prepare_api28_boot_image.sh):
#   sh scripts/api28/rebuild_app_oat_caches.sh [/opt/saildroid/releases/<release>] [pkg1 pkg2 ...]
#
# Optional environment overrides:
#   SD_STABLE_ROOT=/home/art/current   (default: /home/art/current)
#   SD_AOT_FILTER=auto                 (default: auto -> speed-profile if profile exists, speed if DEX < 12 MiB, else quicken)
#   SD_AOT_JOBS=3                      (default: 3)
#   SD_AOT_XMX=1280m                   (default: 1280m)
set -eu

RELEASE="${1:-/opt/saildroid/releases/api28-pr7-20261125}"
if [ $# -ge 1 ]; then
  shift
fi

if [ "$(id -u)" -ne 0 ]; then
  echo "ERROR: Run as root (via devel-su); script drops to defaultuser for /home/art/apps writes." >&2
  exit 1
fi

RELEASE="$(cd -- "$RELEASE" && pwd -P)"

if [ ! -f "$RELEASE/framework/arm64/boot.art" ] || [ ! -s "$RELEASE/framework/arm64/boot.art" ]; then
  echo "ERROR: Missing $RELEASE/framework/arm64/boot.art — run prepare_api28_boot_image.sh first!" >&2
  exit 1
fi

echo "=== Stopping any active SailDroid app/session processes before OAT cache swap ==="
python3 - <<'PY'
import os, signal, time
from pathlib import Path

def find_hosts():
    pids = []
    for p in Path("/proc").iterdir():
        if not p.name.isdigit():
            continue
        pid = int(p.name)
        if pid == os.getpid():
            continue
        try:
            exe = os.readlink(p / "exe")
        except OSError:
            continue
        if exe.endswith("/libexec/saildroid-host") or exe.endswith("/libexec/sdwebviewd") or exe.endswith("/libexec/sdwebview-host"):
            pids.append(pid)
    return pids

for sig in (signal.SIGTERM, signal.SIGKILL):
    pids = find_hosts()
    if not pids:
        break
    for pid in pids:
        try:
            os.kill(pid, sig)
        except OSError:
            pass
    time.sleep(0.5)
PY

echo "=== Compiling and installing API 28 per-app OAT/VDEX caches ==="
python3 - "$RELEASE" "$@" <<'PY'
import hashlib, json, os, pwd, re, shutil, struct, subprocess, sys, tempfile, time, xml.etree.ElementTree as ET, zipfile
from pathlib import Path

release = Path(sys.argv[1]).resolve()
requested_pkgs = sys.argv[2:]

stable_root = os.environ.get("SD_STABLE_ROOT", "/home/art/current").rstrip("/")
requested_filter = os.environ.get("SD_AOT_FILTER", "auto")
aot_jobs = os.environ.get("SD_AOT_JOBS", "3")
aot_xmx = os.environ.get("SD_AOT_XMX", "1280m")

pw = pwd.getpwnam("defaultuser")
app_uid, app_gid = pw.pw_uid, pw.pw_gid

runtime = json.loads((release / "runtime.json").read_text(encoding="utf-8"))
if runtime.get("api") != 28:
    raise SystemExit(f"ERROR: Expected API 28 release, got api={runtime.get('api')!r}")

boot_jars = list(runtime["boot_jars"])
hidden_api = runtime.get("hidden_api") or {}
if hidden_api and hidden_api.get("platform_runtime_boot") and "lib/runtime.jar" not in boot_jars:
    boot_jars.append("lib/runtime.jar")

boot_cp = ":".join(str((release / j).resolve()) for j in boot_jars)
boot_locs = ":".join(f"{stable_root}/{j}" for j in boot_jars)
boot_image = str(release / "framework/boot.art")
compiler = release / "compiler/bin/dex2oat"
compiler_libexec = release / "compiler/libexec/dex2oat"

def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()

def apk_total_dex_bytes(apk_path: Path) -> int:
    total = 0
    with zipfile.ZipFile(apk_path, "r") as zf:
        for info in zf.infolist():
            if info.filename.endswith(".dex"):
                total += info.file_size
    return total

def boot_defines_atb_updater(root: Path, jars: list[str]) -> bool:
    for rel in jars:
        jar_path = root / rel
        if not jar_path.is_file():
            continue
        try:
            with zipfile.ZipFile(jar_path, "r") as zf:
                names = set(zf.namelist())
                if "android/content/pm/AndroidTestBaseUpdater.class" in names:
                    return True
                for name in names:
                    if name.endswith(".dex") and b"Landroid/content/pm/AndroidTestBaseUpdater;" in zf.read(name):
                        return True
        except Exception:
            continue
    return False

has_atb_updater = boot_defines_atb_updater(release, boot_jars)
print(f"Bootclasspath AndroidTestBaseUpdater present: {has_atb_updater}")

def load_shared_lib_registry(root: Path):
    reg = {}
    perm_dir = root / "system/etc/permissions"
    if perm_dir.is_dir():
        for xml_file in sorted(perm_dir.iterdir()):
            if xml_file.suffix != ".xml":
                continue
            try:
                tree = ET.parse(xml_file)
            except Exception:
                continue
            for elem in tree.iter("library"):
                name = elem.attrib.get("name")
                fpath = elem.attrib.get("file")
                dep = elem.attrib.get("dependency")
                if name and fpath and fpath.startswith("/system/framework/") and ".." not in fpath:
                    jar = root / fpath.lstrip("/")
                    if jar.is_file():
                        deps = [d for d in dep.split(":") if d] if dep else []
                        reg[name] = (str(jar.resolve()), fpath.lstrip("/"), deps)
    return reg

lib_registry = load_shared_lib_registry(release)

def resolve_manifest_shared_libraries(target_sdk: int, uses_libs: list[str], uses_opt_libs: list[str],
                                      registry: dict, atb_updater_present: bool):
    runner = ("android.test.runner" in uses_libs) or ("android.test.runner" in uses_opt_libs)
    req_libs = list(uses_libs)
    opt_libs = list(uses_opt_libs)
    if not atb_updater_present:
        req_libs = [x for x in req_libs if x != "android.test.base"]
        opt_libs = [x for x in opt_libs if x != "android.test.base"]

    resolved = []
    seen = set()
    def resolve_lib(name, active):
        if name not in registry:
            return
        if name in active:
            raise RuntimeError(f"Cyclic shared library {name}")
        active.add(name)
        abs_p, rel_p, deps = registry[name]
        for d in deps:
            resolve_lib(d, active)
        if (abs_p, rel_p) not in seen:
            seen.add((abs_p, rel_p))
            resolved.append((abs_p, rel_p))
        active.remove(name)

    if target_sdk <= 28 or runner:
        resolve_lib("android.test.base", set())
    if runner:
        resolve_lib("android.test.mock", set())
    if target_sdk < 28:
        resolve_lib("org.apache.http.legacy", set())
    for n in req_libs:
        resolve_lib(n, set())
    for n in opt_libs:
        resolve_lib(n, set())
    return resolved

def parse_apk_manifest_libs(apk_path: Path):
    with zipfile.ZipFile(apk_path, "r") as zf:
        data = zf.read("AndroidManifest.xml")

    magic, _ = struct.unpack_from("<II", data, 0)
    if magic != 0x00080003:
        raise ValueError(f"Unexpected AXML magic {magic:#x} in {apk_path}")

    strings = []
    pos = 8
    ANDROID_NS = "http://schemas.android.com/apk/res/android"
    RES_NAME = 0x01010003
    RES_REQUIRED = 0x0101028E
    RES_MIN_SDK = 0x0101020C
    RES_TARGET_SDK = 0x01010270
    attr_res_ids = []

    min_sdk = 1
    target_sdk = None
    uses_libs = []
    uses_opt_libs = []

    while pos + 8 <= len(data):
        ctype, hdr_size, csize = struct.unpack_from("<HHI", data, pos)
        if csize < 8 or pos + csize > len(data):
            break
        if ctype == 0x0001:
            scount, _, flags, sstart, _ = struct.unpack_from("<IIIII", data, pos + 8)
            is_utf8 = (flags & (1 << 8)) != 0
            offsets = [struct.unpack_from("<I", data, pos + 28 + 4 * i)[0] for i in range(scount)]
            base = pos + sstart
            for off in offsets:
                p = base + off
                if is_utf8:
                    if data[p] & 0x80:
                        p += 2
                    else:
                        p += 1
                    blen = data[p]
                    if blen & 0x80:
                        blen = ((blen & 0x7F) << 8) | data[p + 1]
                        p += 2
                    else:
                        p += 1
                    strings.append(data[p:p + blen].decode("utf-8", errors="replace"))
                else:
                    ulen = struct.unpack_from("<H", data, p)[0]
                    if ulen & 0x8000:
                        ulen = ((ulen & 0x7FFF) << 16) | struct.unpack_from("<H", data, p + 2)[0]
                        p += 4
                    else:
                        p += 2
                    strings.append(data[p:p + 2 * ulen].decode("utf-16le", errors="replace"))
        elif ctype == 0x0180:
            count = (csize - hdr_size) // 4
            attr_res_ids = list(struct.unpack_from(f"<{count}I", data, pos + hdr_size))
        elif ctype == 0x0102:
            _, name_idx, attr_start, attr_size, attr_count = struct.unpack_from("<iiHHH", data, pos + 16)
            tag = strings[name_idx] if 0 <= name_idx < len(strings) else ""
            attrs = {}
            abase = pos + 16 + attr_start
            for i in range(attr_count):
                ap = abase + i * attr_size
                ns_idx, aname_idx, raw_idx, _, _, dtype, dval = struct.unpack_from("<iiiHBBI", data, ap)
                res_id = attr_res_ids[aname_idx] if 0 <= aname_idx < len(attr_res_ids) else 0
                aname = strings[aname_idx] if 0 <= aname_idx < len(strings) else ""
                ns = strings[ns_idx] if 0 <= ns_idx < len(strings) else ""
                if dtype == 0x03 and 0 <= dval < len(strings):
                    val = strings[dval]
                elif 0 <= raw_idx < len(strings) and dtype == 0x03:
                    val = strings[raw_idx]
                elif dtype == 0x12:
                    val = (dval != 0)
                else:
                    val = dval
                attrs[(ns, aname, res_id)] = val

            def get_attr(target_name, target_res):
                for (ns, aname, rid), v in attrs.items():
                    if rid == target_res or (aname == target_name and (ns == ANDROID_NS or not ns)):
                        return v
                return None

            if tag == "uses-sdk":
                ms = get_attr("minSdkVersion", RES_MIN_SDK)
                ts = get_attr("targetSdkVersion", RES_TARGET_SDK)
                if isinstance(ms, int) and ms > 0:
                    min_sdk = ms
                elif isinstance(ms, str) and ms.isdigit():
                    min_sdk = int(ms)
                if isinstance(ts, int) and ts > 0:
                    target_sdk = ts
                elif isinstance(ts, str) and ts.isdigit():
                    target_sdk = int(ts)
            elif tag == "uses-library":
                lname = get_attr("name", RES_NAME)
                req = get_attr("required", RES_REQUIRED)
                if isinstance(lname, str) and lname:
                    is_req = True if req is None else bool(req)
                    if is_req:
                        if lname not in uses_libs:
                            uses_libs.append(lname)
                    else:
                        if lname not in uses_opt_libs:
                            uses_opt_libs.append(lname)
        pos += csize

    if target_sdk is None:
        target_sdk = min_sdk

    resolved = resolve_manifest_shared_libraries(
        target_sdk, uses_libs, uses_opt_libs, lib_registry, has_atb_updater
    )
    return target_sdk, resolved

def verify_stored_context(oat_path: Path, expected_clc: str, shared_libs):
    with oat_path.open("rb") as f:
        header = f.read(1024 * 1024)
    marker = b"\x00classpath\x00"
    if header.count(marker) != 1:
        raise RuntimeError(f"Missing or ambiguous classpath key in {oat_path}")
    val = header.split(marker, 1)[1].split(b"\x00", 1)[0].decode("ascii")
    stripped = re.sub(r"\*[0-9]+", "", val)
    expected_inner = expected_clc[4:-1] if expected_clc.startswith("PCL[") and expected_clc.endswith("]") else expected_clc
    if stripped not in (expected_clc, expected_inner):
        raise RuntimeError(f"OAT header classpath mismatch: got {stripped!r}, expected {expected_clc!r}")
    for lib in shared_libs:
        if len(lib["dex"]) == 1:
            token = f"{lib['stored_path']}*{lib['dex'][0]['crc32']}"
            if token not in val:
                raise RuntimeError(f"OAT header shared lib CRC mismatch: expected {token} in {val}")
    return val

apps_root = Path("/home/art/apps")
if requested_pkgs:
    packages = requested_pkgs
else:
    packages = sorted([p.parent.name for p in apps_root.glob("*/record.json")])

runtime_input_hashes = {j: sha256_file(release / j) for j in boot_jars}
runtime_jar_sha = sha256_file(release / "lib/runtime.jar")
runtime_input_hashes["lib/runtime.jar"] = runtime_jar_sha
for f in sorted((release / "framework/arm64").iterdir()):
    if f.is_file() and f.suffix in (".art", ".oat", ".vdex"):
        runtime_input_hashes[f"system/framework/arm64/{f.name}"] = sha256_file(f)
compiler_sha = sha256_file(compiler_libexec)

def chown_recursive_defaultuser(p: Path):
    os.chown(p, app_uid, app_gid)
    if p.is_dir():
        for child in p.iterdir():
            chown_recursive_defaultuser(child)

def select_filter_and_profile(pkg: str, apk_path: Path, free_mb: int):
    prof_path = Path("/home/art/data/cur_profile") / pkg / "primary.prof"
    has_profile = prof_path.is_file() and not prof_path.is_symlink() and prof_path.stat().st_size >= 128
    dex_bytes = apk_total_dex_bytes(apk_path)
    if requested_filter != "auto":
        return requested_filter, (prof_path if requested_filter == "speed-profile" and has_profile else None), dex_bytes
    if has_profile:
        return "speed-profile", prof_path, dex_bytes
    if dex_bytes < 12 * 1024 * 1024 and free_mb >= 600:
        return "speed", None, dex_bytes
    return "quicken", None, dex_bytes

compiled_summary = []
for pkg in packages:
    rec_path = apps_root / pkg / "record.json"
    if not rec_path.is_file():
        print(f"  [skip] {pkg}: no record.json")
        continue
    rec = json.loads(rec_path.read_text(encoding="utf-8"))
    apk_path = Path(rec["apk"]).resolve()
    if not apk_path.is_file():
        print(f"  [skip] {pkg}: missing APK {apk_path}")
        continue

    free_mb = shutil.disk_usage(apk_path.parent).free // (1024 * 1024)
    if free_mb < 350:
        print(f"  [skip] {pkg}: low disk space ({free_mb} MiB free < 350 MiB safety floor)")
        continue

    target_sdk, resolved_libs = parse_apk_manifest_libs(apk_path)
    shared_lib_entries = []
    stored_paths = []
    for abs_p, rel_p in resolved_libs:
        lp = Path(abs_p)
        with zipfile.ZipFile(lp, "r") as lzf:
            dex_info = [
                {"name": i.filename, "bytes": i.file_size, "crc32": i.CRC}
                for i in lzf.infolist() if i.filename.endswith(".dex")
            ]
        stored_p = f"{release}/{rel_p}"
        stored_paths.append(stored_p)
        shared_lib_entries.append({
            "relative": rel_p,
            "stored_path": stored_p,
            "source": str(lp),
            "sha256": sha256_file(lp),
            "bytes": lp.stat().st_size,
            "dex": dex_info,
        })

    clc = "PCL[" + ":".join(stored_paths) + "]" if stored_paths else "PCL[]"
    debuggable = bool(rec.get("debuggable", False))
    aot_filter, profile_path, dex_bytes = select_filter_and_profile(pkg, apk_path, free_mb)

    print(
        f"\n--- [{pkg}] targetSdk={target_sdk} dex={dex_bytes / (1024*1024):.1f}MiB "
        f"filter={aot_filter} profile={profile_path is not None} clc={clc} ---",
        flush=True,
    )
    t0 = time.monotonic()

    with tempfile.TemporaryDirectory(prefix=f"sdaot-{pkg}-", dir="/tmp") as tmp_s:
        tmp = Path(tmp_s)
        (tmp / "data").mkdir(mode=0o700)
        odex_tmp = tmp / "base.odex"
        vdex_tmp = tmp / "base.vdex"
        log_tmp = tmp / "dex2oat.log"

        guest_dex_location = f"/data/app/{pkg}-1/base.apk"

        def build_cmd(flt: str, prof):
            c = [
                str(compiler),
                "--host",
                "--instruction-set=arm64",
                f"--compiler-filter={flt}",
                f"-j{aot_jobs}",
                "--runtime-arg", f"-Xmx{aot_xmx}",
                f"--boot-image={boot_image}",
                "--runtime-arg", f"-Xbootclasspath:{boot_cp}",
                "--runtime-arg", f"-Xbootclasspath-locations:{boot_locs}",
                f"--dex-file={apk_path}",
                f"--dex-location={guest_dex_location}",
                f"--oat-file={odex_tmp}",
                f"--class-loader-context={clc}",
                f"--stored-class-loader-context={clc}",
            ]
            if prof is not None:
                c.append(f"--profile-file={prof}")
            if debuggable:
                c.append("--debuggable")
            return c

        env = {
            "PATH": "/usr/bin:/bin",
            "LC_ALL": "C",
            "ANDROID_ROOT": str(release),
            "ANDROID_DATA": str(tmp / "data"),
            "SD_BUILD_PROP": str(release / "build.prop"),
        }

        def apply_aot_idle_tier():
            try:
                allowed = sorted(os.sched_getaffinity(0))
            except OSError:
                allowed = []
            if allowed:
                caps = []
                for c in allowed:
                    p = Path(f"/sys/devices/system/cpu/cpu{c}/cpu_capacity")
                    if p.is_file():
                        try:
                            v = float(p.read_text().strip())
                            if v > 0:
                                caps.append((c, v))
                        except ValueError:
                            pass
                if len(caps) != len(allowed):
                    caps = []
                    for c in allowed:
                        p = Path(f"/sys/devices/system/cpu/cpu{c}/cpufreq/cpuinfo_max_freq")
                        if p.is_file():
                            try:
                                v = float(p.read_text().strip())
                                if v > 0:
                                    caps.append((c, v))
                            except ValueError:
                                pass
                aot_cpus = list(allowed)
                if len(caps) == len(allowed) and len(allowed) > 2:
                    min_c = min(v for _, v in caps)
                    max_c = max(v for _, v in caps)
                    if max_c > 0 and (max_c - min_c) >= 0.08 * max_c:
                        thresh = min_c + 0.35 * (max_c - min_c)
                        little = [c for c, v in caps if v < thresh]
                        if little:
                            aot_cpus = little
                    elif len(allowed) >= 4:
                        aot_cpus = allowed[: len(allowed) // 2]
                elif len(allowed) >= 4:
                    aot_cpus = allowed[: len(allowed) // 2]
                try:
                    os.sched_setaffinity(0, aot_cpus)
                except OSError:
                    pass
            for pol in (getattr(os, "SCHED_IDLE", 5), getattr(os, "SCHED_BATCH", 3)):
                try:
                    os.sched_setscheduler(0, pol, os.sched_param(0))
                    break
                except OSError:
                    pass
            try:
                os.nice(19)
            except OSError:
                pass
            try:
                import ctypes, platform
                libc = ctypes.CDLL(None, use_errno=True)
                arch = platform.machine()
                nr = {"aarch64": 30, "x86_64": 251, "armv7l": 314, "riscv64": 30}.get(arch)
                if nr is not None:
                    libc.syscall(nr, 1, 0, 3 << 13)
            except Exception:
                pass

        cmd = build_cmd(aot_filter, profile_path)
        with log_tmp.open("wb") as lf:
            proc = subprocess.run(cmd, env=env, stdout=lf, stderr=subprocess.STDOUT, timeout=900, preexec_fn=apply_aot_idle_tier)
        if proc.returncode != 0 and requested_filter == "auto" and aot_filter == "speed-profile":
            fallback_flt = "speed" if (dex_bytes < 12 * 1024 * 1024 and free_mb >= 600) else "quicken"
            print(f"  [fallback] speed-profile failed for {pkg}; retrying with {fallback_flt}", flush=True)
            aot_filter = fallback_flt
            profile_path = None
            odex_tmp.unlink(missing_ok=True)
            vdex_tmp.unlink(missing_ok=True)
            cmd = build_cmd(aot_filter, None)
            with log_tmp.open("wb") as lf:
                proc = subprocess.run(cmd, env=env, stdout=lf, stderr=subprocess.STDOUT, timeout=900, preexec_fn=apply_aot_idle_tier)
        if proc.returncode != 0:
            tail = "\n".join(log_tmp.read_text(encoding="utf-8", errors="replace").splitlines()[-30:])
            raise SystemExit(f"ERROR: dex2oat failed for {pkg} (rc={proc.returncode}):\n{tail}")

        if not odex_tmp.is_file() or odex_tmp.stat().st_size == 0 or not vdex_tmp.is_file() or vdex_tmp.stat().st_size == 0:
            raise SystemExit(f"ERROR: Empty base.odex/base.vdex for {pkg}")

        emitted_clc = verify_stored_context(odex_tmp, clc, shared_lib_entries)

        files_meta = {
            "base.odex": {"bytes": odex_tmp.stat().st_size, "sha256": sha256_file(odex_tmp)},
            "base.vdex": {"bytes": vdex_tmp.stat().st_size, "sha256": sha256_file(vdex_tmp)},
        }
        apk_sha = rec.get("apkSha256") or sha256_file(apk_path)
        identity = {
            "schema": "saildroid-app-aot-key-v1",
            "package": pkg,
            "apk_sha256": apk_sha,
            "dex_location": guest_dex_location,
            "boot_order": boot_jars,
            "logical_boot_locations": boot_locs,
            "inputs": runtime_input_hashes,
            "compiler_sha256": compiler_sha,
            "isa": "arm64",
            "compiler_filter": aot_filter,
            "class_loader_context": clc,
            "shared_libraries": shared_lib_entries,
            "debuggable": debuggable,
        }
        cache_key = hashlib.sha256(json.dumps(identity, sort_keys=True, separators=(",", ":")).encode("utf-8")).hexdigest()
        manifest = {
            "schema": "saidroid-app-aot-cache-v2",
            "cache_key": cache_key,
            "identity": identity,
            "files": files_meta,
            "install_preconditions": {
                "package": pkg,
                "apk": str(apk_path),
                "apk_sha256": apk_sha,
                "signers": rec.get("signers", []),
                "runtime_sha256": runtime_jar_sha,
                "runtime_inputs": runtime_input_hashes,
                "shared_library_context": clc,
                "shared_libraries": shared_lib_entries,
                "no_owned_runtime_processes": True,
                "preserve_previous_cache": True,
                "atomically_switch_complete_directory": True,
                "verify_target_art_acceptance": True,
            },
            "target_acceptance": "verified-header",
        }

        oat_dir = apk_path.parent / "oat"
        oat_dir.mkdir(mode=0o755, exist_ok=True)
        os.chown(oat_dir, app_uid, app_gid)

        pending = oat_dir / "arm64.pending-api28"
        if pending.exists():
            shutil.rmtree(pending)
        pending.mkdir(mode=0o755)

        for fname, src_f in (("base.odex", odex_tmp), ("base.vdex", vdex_tmp)):
            dst_f = pending / fname
            shutil.copy2(src_f, dst_f)
            os.chmod(dst_f, 0o644)

        manifest_path = pending / "saidroid-cache-manifest.json"
        manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        os.chmod(manifest_path, 0o644)
        chown_recursive_defaultuser(pending)

        target_arm64 = oat_dir / "arm64"
        temp_old = oat_dir / "arm64.old-api28"
        if temp_old.exists():
            shutil.rmtree(temp_old)

        if target_arm64.exists():
            target_arm64.rename(temp_old)

        pending.rename(target_arm64)
        if temp_old.exists():
            shutil.rmtree(temp_old)

        data_dir = Path(rec.get("data", f"/home/art/apps/{pkg}/data"))
        for legacy_dex_dir in ("shared-dex-v1", "shared-dex-v2"):
            ld = data_dir / "code_cache" / legacy_dex_dir
            if ld.is_dir() and not ld.is_symlink():
                shutil.rmtree(ld, ignore_errors=True)

        dt = time.monotonic() - t0
        mb = (files_meta["base.odex"]["bytes"] + files_meta["base.vdex"]["bytes"]) / (1024 * 1024)
        print(f"  [installed] {pkg} ({aot_filter}): {mb:.1f} MiB in {dt:.1f}s (emitted={emitted_clc})", flush=True)
        compiled_summary.append((pkg, aot_filter, round(mb, 1), round(dt, 1), clc))

print("\n=== APP_AOT_SUMMARY ===")
for pkg, flt, mb, sec, clc in compiled_summary:
    print(f"  {pkg} [{flt}]: {mb} MiB in {sec}s | {clc}")
PY
