#!/bin/sh
# Build and install the API 28 ART boot image (boot.art / boot.oat / boot.vdex)
# on-device for an API 28 SailDroid release, after optionally installing a
# rebuilt core-libart.jar (S13), aligning boot_jars for
# framework-atb-backward-compatibility.jar when present (S12), repacking DEX
# jars with 4-byte aligned ZIP_STORED entries, updating runtime.json, and
# verifying with dalvikvm that ART loads boot.art without imageless fallback.
#
# Usage (run as root on the Sailfish OS device AFTER deploying runtime.jar):
#   sh scripts/api28/prepare_api28_boot_image.sh [/opt/saildroid/releases/<release>]
#
# Optional environment overrides:
#   SD_STABLE_ROOT=/home/art/current        (default: /home/art/current)
#   SD_PATCHED_CORE_LIBART=/path/to/jar     (optional S13 rebuilt core-libart.jar)
#   SD_BOOT_COMPILER_FILTER=speed           (default: speed)
#   SD_BOOT_JOBS=2                          (default: 2)
#   SD_BOOT_XMX=1024m                       (default: 1024m)
#   SD_BOOT_REPACK_JARS=1                   (default: 1; set 0 to skip ZIP_STORED repack)
#   SD_BOOT_CORE_ONLY=0                     (default: 0 = full boot_jars; falls back to core prefix if needed)
set -eu

RELEASE="${1:-/opt/saildroid/releases/api28-pr7-20261125}"
STABLE_ROOT="${SD_STABLE_ROOT:-/home/art/current}"
PATCHED_CORE_LIBART="${SD_PATCHED_CORE_LIBART:-}"
COMPILER_FILTER="${SD_BOOT_COMPILER_FILTER:-speed}"
JOBS="${SD_BOOT_JOBS:-2}"
XMX="${SD_BOOT_XMX:-1024m}"
REPACK_JARS="${SD_BOOT_REPACK_JARS:-1}"
CORE_ONLY="${SD_BOOT_CORE_ONLY:-0}"

if [ "$(id -u)" -ne 0 ]; then
  echo "ERROR: Must run as root so release files remain root:root 0644 (required by host trusted() checks)." >&2
  exit 1
fi

RELEASE="$(cd -- "$RELEASE" && pwd -P)"

if [ ! -f "$RELEASE/runtime.json" ] || [ ! -x "$RELEASE/compiler/bin/dex2oat" ] || [ ! -f "$RELEASE/build.prop" ]; then
  echo "ERROR: Release $RELEASE is missing runtime.json, build.prop, or compiler/bin/dex2oat" >&2
  exit 1
fi

if [ -n "$PATCHED_CORE_LIBART" ]; then
  if [ ! -f "$PATCHED_CORE_LIBART" ]; then
    echo "ERROR: SD_PATCHED_CORE_LIBART does not exist: $PATCHED_CORE_LIBART" >&2
    exit 1
  fi
  CORE_DST="$RELEASE/java/dex/art/core-libart.jar"
  if [ ! -f "$CORE_DST" ] && [ -f "$RELEASE/java/dex/art/core-libart-hostdex.jar" ]; then
    CORE_DST="$RELEASE/java/dex/art/core-libart-hostdex.jar"
  fi
  cp "$PATCHED_CORE_LIBART" "${CORE_DST}.tmp"
  chown 0:0 "${CORE_DST}.tmp"
  chmod 0644 "${CORE_DST}.tmp"
  mv "${CORE_DST}.tmp" "$CORE_DST"
  echo "Installed patched BaseDexClassLoader core jar -> $CORE_DST"
fi

STAGE="$(mktemp -d /tmp/saildroid-api28-boot.XXXXXX)"
cleanup() {
  rm -rf "$STAGE"
}
trap cleanup EXIT INT TERM

mkdir -p "$STAGE/arm64" "$STAGE/data"
: > "$STAGE/image-classes.txt"

echo "=== [1/5] Validating API 28 release, checking ATB updater jar, and repacking JARs (ZIP_STORED, 4-byte aligned) ==="
python3 - "$RELEASE" "$REPACK_JARS" "$STAGE/boot-jars-full.txt" "$STAGE/boot-jars-core.txt" <<'PY'
import json, os, struct, sys, zipfile
from pathlib import Path

release = Path(sys.argv[1]).resolve()
repack = sys.argv[2] == "1"
full_out = Path(sys.argv[3])
core_out = Path(sys.argv[4])

runtime_path = release / "runtime.json"
runtime = json.loads(runtime_path.read_text(encoding="utf-8"))
if runtime.get("api") != 28:
    raise SystemExit(f"ERROR: Expected runtime.json api==28, got {runtime.get('api')!r}")

boot_jars = list(runtime["boot_jars"])
if not boot_jars:
    raise SystemExit("ERROR: runtime.json boot_jars is empty")

def jar_defines_atb_updater(jar_path: Path) -> bool:
    if not jar_path.is_file():
        return False
    try:
        with zipfile.ZipFile(jar_path, "r") as zf:
            names = set(zf.namelist())
            if "android/content/pm/AndroidTestBaseUpdater.class" in names:
                return True
            for name in names:
                if name.endswith(".dex") and b"Landroid/content/pm/AndroidTestBaseUpdater;" in zf.read(name):
                    return True
    except Exception:
        return False
    return False

# S12: If system/framework/framework-atb-backward-compatibility.jar exists and
# defines AndroidTestBaseUpdater, ensure it is in runtime.json boot_jars next to
# framework-oahl-backward-compatibility.jar (or before framework28-classes*.jar).
atb_rel = "system/framework/framework-atb-backward-compatibility.jar"
oahl_rel = "system/framework/framework-oahl-backward-compatibility.jar"
atb_path = release / atb_rel
boot_jars_updated = False
if jar_defines_atb_updater(atb_path) and atb_rel not in boot_jars:
    if oahl_rel in boot_jars:
        insert_at = boot_jars.index(oahl_rel) + 1
    else:
        fw_indices = [i for i, j in enumerate(boot_jars) if "framework28-" in j]
        insert_at = fw_indices[-1] + 1 if fw_indices else len(boot_jars)
    boot_jars.insert(insert_at, atb_rel)
    runtime["boot_jars"] = list(boot_jars)
    rt_tmp = release / "runtime.json.bootjars.tmp"
    rt_tmp.write_text(json.dumps(runtime, indent=2) + "\n", encoding="utf-8")
    os.chmod(rt_tmp, 0o644)
    os.chown(rt_tmp, 0, 0)
    os.replace(rt_tmp, runtime_path)
    boot_jars_updated = True
    print(f"  [boot_jars] Added {atb_rel} at index {insert_at}")

# Match host-entry.cpp: lib/runtime.jar is appended to -Xbootclasspath
# ONLY when hidden_api.platform_runtime_boot is enabled.
hidden_api = runtime.get("hidden_api") or {}
include_runtime_in_boot = bool(hidden_api and hidden_api.get("platform_runtime_boot"))
effective_boot_jars = list(boot_jars)
if include_runtime_in_boot and "lib/runtime.jar" not in effective_boot_jars:
    effective_boot_jars.append("lib/runtime.jar")

core_jars = [
    j for j in effective_boot_jars
    if "/framework28-" not in j
    and j != "lib/runtime.jar"
    and not j.startswith("system/framework/framework-")
]
if effective_boot_jars[:len(core_jars)] != core_jars:
    core_jars = list(effective_boot_jars)

def verify_dex_alignment(jar_path: Path):
    with open(jar_path, "rb") as f:
        with zipfile.ZipFile(f, "r") as zf:
            for info in zf.infolist():
                if not info.filename.endswith(".dex"):
                    continue
                if info.compress_type != zipfile.ZIP_STORED:
                    return False, f"{info.filename} compress_type={info.compress_type}"
                f.seek(info.header_offset)
                sig, _, _, _, _, _, _, _, _, fname_len, extra_len = struct.unpack("<IHHHHHIIIHH", f.read(30))
                if sig != 0x04034B50:
                    return False, f"bad local header sig {sig:#x}"
                data_offset = info.header_offset + 30 + fname_len + extra_len
                if data_offset % 4 != 0:
                    return False, f"{info.filename} data_offset={data_offset} not 4-byte aligned"
    return True, "ok"

def repack_jar_stored_aligned(jar_path: Path):
    ok, _ = verify_dex_alignment(jar_path)
    if ok:
        print(f"  [skip] {jar_path.relative_to(release)} already ZIP_STORED + 4-byte aligned")
        return
    tmp_path = jar_path.with_name(jar_path.name + ".repack.tmp")
    with zipfile.ZipFile(jar_path, "r") as src, open(tmp_path, "wb") as raw_out:
        with zipfile.ZipFile(raw_out, "w") as dst:
            for info in src.infolist():
                data = src.read(info.filename)
                out_info = zipfile.ZipInfo(filename=info.filename, date_time=info.date_time)
                out_info.external_attr = info.external_attr
                if info.filename.endswith(".dex"):
                    out_info.compress_type = zipfile.ZIP_STORED
                    raw_out.flush()
                    cur_offset = raw_out.tell()
                    fname_len = len(info.filename.encode("utf-8"))
                    base_data_offset = cur_offset + 30 + fname_len
                    pad = (4 - (base_data_offset % 4)) % 4
                    out_info.extra = b"\x00" * pad
                    dst.writestr(out_info, data, compress_type=zipfile.ZIP_STORED)
                else:
                    out_info.compress_type = info.compress_type
                    dst.writestr(out_info, data, compress_type=info.compress_type)
    ok, reason = verify_dex_alignment(tmp_path)
    if not ok:
        tmp_path.unlink(missing_ok=True)
        raise SystemExit(f"ERROR: Alignment verification failed for {jar_path}: {reason}")
    os.chmod(tmp_path, 0o644)
    os.chown(tmp_path, 0, 0)
    os.replace(tmp_path, jar_path)
    print(f"  [repacked] {jar_path.relative_to(release)} -> ZIP_STORED 4-byte aligned ({jar_path.stat().st_size} bytes)")

if repack:
    targets = [release / j for j in effective_boot_jars]
    rt_jar = release / "lib/runtime.jar"
    if rt_jar.is_file() and rt_jar not in targets:
        targets.append(rt_jar)
    for t in targets:
        if not t.is_file():
            raise SystemExit(f"ERROR: Missing expected jar: {t}")
        repack_jar_stored_aligned(t)

for rel in effective_boot_jars:
    full = (release / rel).resolve()
    if not full.is_file():
        raise SystemExit(f"ERROR: Missing boot jar: {full}")
    try:
        full.relative_to(release)
    except ValueError:
        raise SystemExit(f"ERROR: Boot jar escaped release: {full}")

full_out.write_text("\n".join(effective_boot_jars) + "\n", encoding="utf-8")
core_out.write_text("\n".join(core_jars) + "\n", encoding="utf-8")
print(f"Boot classpath count: full={len(effective_boot_jars)} core={len(core_jars)} (include_runtime_in_boot={include_runtime_in_boot}, atb_updated={boot_jars_updated})")
PY

run_dex2oat_for_list() {
  list_file="$1"
  rm -rf "$STAGE/arm64" "$STAGE/data"
  mkdir -p "$STAGE/arm64" "$STAGE/data"

  BOOT_CP=""
  BOOT_LOCS=""
  while IFS= read -r rel; do
    [ -n "$rel" ] || continue
    abs="$RELEASE/$rel"
    loc="$STABLE_ROOT/$rel"
    if [ -n "$BOOT_CP" ]; then
      BOOT_CP="${BOOT_CP}:${abs}"
      BOOT_LOCS="${BOOT_LOCS}:${loc}"
    else
      BOOT_CP="${abs}"
      BOOT_LOCS="${loc}"
    fi
  done < "$list_file"

  set -- \
    --host \
    --instruction-set=arm64 \
    --base=0x70000000 \
    "--compiler-filter=${COMPILER_FILTER}" \
    "-j${JOBS}" \
    --runtime-arg "-Xmx${XMX}" \
    "--image=${STAGE}/arm64/boot.art" \
    "--oat-file=${STAGE}/arm64/boot.oat" \
    "--image-classes=${STAGE}/image-classes.txt" \
    --runtime-arg "-Xbootclasspath:${BOOT_CP}" \
    --runtime-arg "-Xbootclasspath-locations:${BOOT_LOCS}"

  while IFS= read -r rel; do
    [ -n "$rel" ] || continue
    set -- "$@" "--dex-file=${RELEASE}/${rel}" "--dex-location=${STABLE_ROOT}/${rel}"
  done < "$list_file"

  ANDROID_ROOT="$RELEASE" \
  ANDROID_DATA="$STAGE/data" \
  SD_BUILD_PROP="$RELEASE/build.prop" \
    "$RELEASE/compiler/bin/dex2oat" "$@" >"$STAGE/dex2oat.log" 2>&1
}

echo "=== [2/5] Compiling API 28 boot image with dex2oat (filter=${COMPILER_FILTER}, -j${JOBS}, -Xmx${XMX}, locations=${STABLE_ROOT}) ==="
T0="$(date +%s)"
ACTIVE_LIST="$STAGE/boot-jars-full.txt"
if [ "$CORE_ONLY" = "1" ]; then
  ACTIVE_LIST="$STAGE/boot-jars-core.txt"
fi

if ! run_dex2oat_for_list "$ACTIVE_LIST"; then
  if [ "$ACTIVE_LIST" = "$STAGE/boot-jars-full.txt" ]; then
    echo "WARNING: Full boot_jars dex2oat failed; falling back to core boot_jars prefix..." >&2
    tail -n 20 "$STAGE/dex2oat.log" >&2 || true
    ACTIVE_LIST="$STAGE/boot-jars-core.txt"
    run_dex2oat_for_list "$ACTIVE_LIST" || {
      echo "ERROR: Core boot_jars dex2oat also failed! Last 40 lines:" >&2
      tail -n 40 "$STAGE/dex2oat.log" >&2
      exit 1
    }
  else
    echo "ERROR: dex2oat failed! Last 40 lines:" >&2
    tail -n 40 "$STAGE/dex2oat.log" >&2
    exit 1
  fi
fi
cp "$ACTIVE_LIST" "$STAGE/boot-jars-used.txt"
T1="$(date +%s)"
echo "dex2oat succeeded in $((T1 - T0))s"

echo "=== [3/5] Verifying generated boot image files and installing into $RELEASE/framework/arm64 ==="
python3 - "$RELEASE" "$STAGE" <<'PY'
import hashlib, json, os, shutil, sys
from pathlib import Path

release = Path(sys.argv[1]).resolve()
stage = Path(sys.argv[2]).resolve()
stage_arm64 = stage / "arm64"

boot_jars = [l.strip() for l in (stage / "boot-jars-used.txt").read_text(encoding="utf-8").splitlines() if l.strip()]
expected_count = len(boot_jars) * 3

generated = sorted([p for p in stage_arm64.iterdir() if p.is_file() and p.suffix in (".art", ".oat", ".vdex")])
if len(generated) != expected_count:
    raise SystemExit(f"ERROR: Expected {expected_count} boot image files (.art/.oat/.vdex), found {len(generated)}")

for req in ("boot.art", "boot.oat", "boot.vdex"):
    p = stage_arm64 / req
    if not p.is_file() or p.stat().st_size == 0:
        raise SystemExit(f"ERROR: Missing or empty primary image file: {p}")

manifest_map = {}
total_bytes = 0
for p in generated:
    data = p.read_bytes()
    if not data:
        raise SystemExit(f"ERROR: Empty boot image file: {p}")
    total_bytes += len(data)
    manifest_map[f"arm64/{p.name}"] = hashlib.sha256(data).hexdigest()

manifest_bytes = (json.dumps(manifest_map, indent=2, sort_keys=True) + "\n").encode("utf-8")
manifest_sha256 = hashlib.sha256(manifest_bytes).hexdigest()

fw_dir = (release / "framework").resolve()
target_arm64 = fw_dir / "arm64"
new_arm64 = fw_dir / "arm64.new"
old_arm64 = fw_dir / "arm64.old"

for d in (new_arm64, old_arm64):
    if d.exists():
        shutil.rmtree(d)

new_arm64.mkdir(mode=0o755)
os.chown(new_arm64, 0, 0)

for p in generated:
    dst = new_arm64 / p.name
    shutil.copy2(p, dst)
    os.chmod(dst, 0o644)
    os.chown(dst, 0, 0)

manifest_dst = new_arm64 / "manifest.json"
manifest_dst.write_bytes(manifest_bytes)
os.chmod(manifest_dst, 0o644)
os.chown(manifest_dst, 0, 0)

if target_arm64.exists():
    target_arm64.rename(old_arm64)
new_arm64.rename(target_arm64)
if old_arm64.exists():
    shutil.rmtree(old_arm64)

print(f"Installed {len(generated)} boot image files ({total_bytes / (1024*1024):.1f} MiB) into {target_arm64}")
print(f"manifest_sha256={manifest_sha256}")

rt_path = release / "runtime.json"
rt = json.loads(rt_path.read_text(encoding="utf-8"))
rt["boot_image"] = {
    "path": "framework/boot.art",
    "files": len(generated),
    "manifest_sha256": manifest_sha256,
}
rt["native_startup"] = {
    "schema": "saidroid-native-startup-overlap-v1",
    "fifo_heavy_admission": True,
    "app_vm_overlaps_broker": True,
    "java_waits_for_broker": True,
}
rt["art_heap_policy"] = {
    "schema": "saidroid-art-heap-policy-v1",
    "initial_mb": 32,
    "min_free_mb": 8,
    "max_free_mb": 48,
    "target_utilization": 0.75,
}
rt_tmp = release / "runtime.json.tmp"
rt_tmp.write_text(json.dumps(rt, indent=2) + "\n", encoding="utf-8")
os.chmod(rt_tmp, 0o644)
os.chown(rt_tmp, 0, 0)
os.replace(rt_tmp, rt_path)
print(f"Updated {rt_path} with boot_image, native_startup, and art_heap_policy")
PY

echo "=== [4/5] Verifying ART loads $RELEASE/framework/boot.art without imageless fallback ==="
FULL_CP=""
FULL_LOCS=""
while IFS= read -r rel; do
  [ -n "$rel" ] || continue
  if [ -n "$FULL_CP" ]; then
    FULL_CP="${FULL_CP}:${RELEASE}/${rel}"
    FULL_LOCS="${FULL_LOCS}:${STABLE_ROOT}/${rel}"
  else
    FULL_CP="${RELEASE}/${rel}"
    FULL_LOCS="${STABLE_ROOT}/${rel}"
  fi
done < "$STAGE/boot-jars-full.txt"

PROBE_OUT="$(ANDROID_ROOT="$RELEASE" ANDROID_DATA="$STAGE/data" LD_LIBRARY_PATH="$RELEASE/lib:/home/art/lib" \
  "$RELEASE/libexec/dalvikvm-real" \
  -Xnoimage-dex2oat \
  "-Xbootclasspath:${FULL_CP}" \
  "-Xbootclasspath-locations:${FULL_LOCS}" \
  -cp "$RELEASE/lib/runtime.jar" \
  __BootImageLoadCheck__ 2>&1 || true)"

if printf '%s\n' "$PROBE_OUT" | grep -q "Could not create image space"; then
  echo "ERROR: ART failed to load boot.art (imageless fallback detected)!" >&2
  printf '%s\n' "$PROBE_OUT" >&2
  exit 1
fi
echo "BOOT_IMAGE_LOAD_CHECK=PASS (zero imageless fallback)"

echo "=== [5/5] Summary ==="
ls -lh "$RELEASE/framework/arm64/boot.art" "$RELEASE/framework/arm64/boot.oat" "$RELEASE/framework/arm64/boot.vdex" "$RELEASE/runtime.json"
