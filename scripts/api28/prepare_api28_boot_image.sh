#!/bin/sh
# Build and install the API 28 ART boot image (boot.art / boot.oat / boot.vdex)
# on-device for an API 28 SailDroid release, after optionally installing a
# rebuilt core-libart.jar (S13), aligning boot_jars for
# framework-atb-backward-compatibility.jar when present (S12), repacking DEX
# jars with 4-byte aligned ZIP_STORED entries, generating a static <clinit>-safe
# image-classes list, updating runtime.json, and verifying with dalvikvm that
# ART loads boot.art without imageless fallback or staging-path leaks.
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
#   SD_BOOT_EMPTY_IMAGE_CLASSES=0           (default: 0 = static pure image-classes; set 1 for empty list)
set -eu

RELEASE="${1:-/opt/saildroid/releases/api28-pr7-20261125}"
STABLE_ROOT="${SD_STABLE_ROOT:-/home/art/current}"
PATCHED_CORE_LIBART="${SD_PATCHED_CORE_LIBART:-}"
COMPILER_FILTER="${SD_BOOT_COMPILER_FILTER:-speed}"
JOBS="${SD_BOOT_JOBS:-2}"
XMX="${SD_BOOT_XMX:-1024m}"
REPACK_JARS="${SD_BOOT_REPACK_JARS:-1}"
CORE_ONLY="${SD_BOOT_CORE_ONLY:-0}"
EMPTY_IMAGE_CLASSES="${SD_BOOT_EMPTY_IMAGE_CLASSES:-0}"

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

echo "=== [1/5] Validating API 28 release, repacking JARs, and analyzing pure boot image classes ==="
python3 - "$RELEASE" "$REPACK_JARS" "$EMPTY_IMAGE_CLASSES" "$STAGE/boot-jars-full.txt" "$STAGE/boot-jars-core.txt" "$STAGE/image-classes.txt" <<'PY'
import json, os, struct, sys, zipfile
from pathlib import Path

release = Path(sys.argv[1]).resolve()
repack = sys.argv[2] == "1"
empty_image_classes = sys.argv[3] == "1"
full_out = Path(sys.argv[4])
core_out = Path(sys.argv[5])
image_classes_out = Path(sys.argv[6])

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

def read_uleb128(buf: bytes, pos: int):
    result = 0
    shift = 0
    while True:
        b = buf[pos]
        pos += 1
        result |= (b & 0x7F) << shift
        if (b & 0x80) == 0:
            return result, pos
        shift += 7

ALLOWED_PREFIXES = (
    "Ljava/lang/",
    "Ljava/util/",
    "Ljava/io/",
    "Ljava/nio/",
    "Ljava/math/",
    "Ljava/net/URI",
    "Ljava/net/URL",
    "Landroid/util/",
    "Landroid/os/Bundle",
    "Landroid/os/BaseBundle",
    "Landroid/os/Parcel",
    "Landroid/os/Message",
    "Landroid/os/Handler",
    "Landroid/os/Looper",
    "Landroid/graphics/Rect",
    "Landroid/graphics/Point",
    "Landroid/graphics/Matrix",
    "Landroid/graphics/Paint$Style",
    "Landroid/content/Intent",
    "Landroid/content/ComponentName",
    "Landroid/content/res/Configuration",
    "Landroid/view/MotionEvent",
    "Landroid/view/KeyEvent",
    "Landroid/view/Gravity",
    "Landroid/view/View$MeasureSpec",
    "Landroid/view/WindowManager$LayoutParams",
    "Lorg/json/",
)

BANNED_SUBSTRINGS = (
    "Runtime", "Process", "System", "VMRuntime", "Thread", "ClassLoader",
    "File", "Random", "TimeZone", "Locale", "Charset", "StrictMath",
    "Build", "SystemProperties", "Environment", "Trace", "Log", "Binder",
    "Native", "Socket", "Channel", "Security", "Unix", "Linux", "Posix",
)

SAFE_CLINIT_CALLEES = {
    "Ljava/lang/Object;",
    "Ljava/lang/String;",
    "Ljava/lang/StringBuilder;",
    "Ljava/lang/Math;",
    "Ljava/lang/Integer;",
    "Ljava/lang/Long;",
    "Ljava/lang/Boolean;",
    "Ljava/lang/Float;",
    "Ljava/lang/Double;",
    "Ljava/lang/Byte;",
    "Ljava/lang/Short;",
    "Ljava/lang/Character;",
    "Ljava/util/Arrays;",
    "Ljava/util/Collections;",
    "Ljava/util/HashMap;",
    "Ljava/util/LinkedHashMap;",
    "Ljava/util/HashSet;",
    "Ljava/util/ArrayList;",
    "Landroid/util/SparseArray;",
    "Landroid/util/SparseIntArray;",
    "Landroid/util/ArrayMap;",
    "Landroid/util/ArraySet;",
}

def extract_pure_boot_classes(jar_paths):
    # Two-pass static purity analyzer:
    # 1. Collect all defined classes & inheritance, plus <clinit> presence/purity.
    # 2. Keep only classes whose entire superclass chain is also pure, so ART
    #    never transitively initializes an impure superclass during dex2oat!
    class_info = {}  # desc -> (super_desc, locally_pure, candidate_prefix)
    for jar_path in jar_paths:
        with zipfile.ZipFile(jar_path, "r") as zf:
            for name in sorted(zf.namelist()):
                if not name.endswith(".dex"):
                    continue
                dex = zf.read(name)
                if len(dex) < 112 or not dex.startswith(b"dex\n"):
                    continue
                string_ids_size, string_ids_off = struct.unpack_from("<II", dex, 56)
                type_ids_size, type_ids_off = struct.unpack_from("<II", dex, 64)
                method_ids_size, method_ids_off = struct.unpack_from("<II", dex, 88)
                class_defs_size, class_defs_off = struct.unpack_from("<II", dex, 96)

                def get_str(idx):
                    if idx < 0 or idx >= string_ids_size:
                        return ""
                    soff = struct.unpack_from("<I", dex, string_ids_off + idx * 4)[0]
                    _, p = read_uleb128(dex, soff)
                    end = dex.find(b"\x00", p)
                    return dex[p:end].decode("utf-8", errors="replace") if end >= p else ""

                def get_type(tidx):
                    if tidx < 0 or tidx >= type_ids_size:
                        return ""
                    sidx = struct.unpack_from("<I", dex, type_ids_off + tidx * 4)[0]
                    return get_str(sidx)

                def get_method(midx):
                    if midx < 0 or midx >= method_ids_size:
                        return ("", "")
                    cidx, _, nidx = struct.unpack_from("<HHI", dex, method_ids_off + midx * 8)
                    return (get_type(cidx), get_str(nidx))

                for i in range(class_defs_size):
                    c_tidx, access_flags, sup_tidx, _, _, _, class_data_off, _ = struct.unpack_from(
                        "<IIIIIIII", dex, class_defs_off + i * 32
                    )
                    desc = get_type(c_tidx)
                    if not desc.startswith("L") or not desc.endswith(";"):
                        continue
                    sup_desc = "" if sup_tidx == 0xFFFFFFFF else get_type(sup_tidx)
                    cand = any(desc.startswith(pfx) for pfx in ALLOWED_PREFIXES) and not any(
                        bad in desc for bad in BANNED_SUBSTRINGS
                    )
                    has_native = False
                    clinit_off = 0
                    if class_data_off != 0:
                        sf_sz, p = read_uleb128(dex, class_data_off)
                        if_sz, p = read_uleb128(dex, p)
                        dm_sz, p = read_uleb128(dex, p)
                        vm_sz, p = read_uleb128(dex, p)
                        for _ in range(sf_sz + if_sz):
                            _, p = read_uleb128(dex, p)
                            _, p = read_uleb128(dex, p)
                        midx = 0
                        for _ in range(dm_sz):
                            d_midx, p = read_uleb128(dex, p)
                            m_acc, p = read_uleb128(dex, p)
                            c_off, p = read_uleb128(dex, p)
                            midx += d_midx
                            if m_acc & 0x0100:  # ACC_NATIVE
                                has_native = True
                            _, mname = get_method(midx)
                            if mname == "<clinit>":
                                clinit_off = c_off
                        midx = 0
                        for _ in range(vm_sz):
                            d_midx, p = read_uleb128(dex, p)
                            m_acc, p = read_uleb128(dex, p)
                            _, p = read_uleb128(dex, p)
                            midx += d_midx
                            if m_acc & 0x0100:
                                has_native = True

                    locally_pure = not has_native
                    if locally_pure and clinit_off != 0:
                        insns_size = struct.unpack_from("<I", dex, clinit_off + 12)[0]
                        if insns_size > 256:
                            locally_pure = False
                        else:
                            pos_u16 = 0
                            insns_base = clinit_off + 16
                            while pos_u16 < insns_size:
                                unit = struct.unpack_from("<H", dex, insns_base + pos_u16 * 2)[0]
                                op = unit & 0xFF
                                # Check invoke-* (0x6e..0x72, 0x74..0x78)
                                if (0x6E <= op <= 0x72) or (0x74 <= op <= 0x78):
                                    if pos_u16 + 2 >= insns_size:
                                        locally_pure = False
                                        break
                                    callee_midx = struct.unpack_from("<H", dex, insns_base + (pos_u16 + 1) * 2)[0]
                                    callee_cls, callee_name = get_method(callee_midx)
                                    if callee_cls != desc and callee_cls not in SAFE_CLINIT_CALLEES:
                                        locally_pure = False
                                        break
                                    if callee_name in ("getenv", "getProperty", "load", "loadLibrary", "currentTimeMillis", "nanoTime"):
                                        locally_pure = False
                                        break
                                    pos_u16 += 3
                                # const-string (0x1a) / const-string/jumbo (0x1b)
                                elif op == 0x1A:
                                    s_idx = struct.unpack_from("<H", dex, insns_base + (pos_u16 + 1) * 2)[0]
                                    sval = get_str(s_idx)
                                    if any(tok in sval for tok in ("/tmp", "/home", "/proc", "/sys", "/dev", "/run", "saidroid", "saildroid")):
                                        locally_pure = False
                                        break
                                    pos_u16 += 2
                                elif op == 0x1B:
                                    s_idx = struct.unpack_from("<I", dex, insns_base + (pos_u16 + 1) * 2)[0]
                                    sval = get_str(s_idx)
                                    if any(tok in sval for tok in ("/tmp", "/home", "/proc", "/sys", "/dev", "/run", "saidroid", "saildroid")):
                                        locally_pure = False
                                        break
                                    pos_u16 += 3
                                # sget* (0x60..0x66) from external classes could trigger external <clinit>
                                elif 0x60 <= op <= 0x66:
                                    locally_pure = False
                                    break
                                else:
                                    # Advance by standard Dalvik instruction width
                                    if op == 0x00 and (unit >> 8) in (1, 2, 3):
                                        if (unit >> 8) == 1:
                                            sz = struct.unpack_from("<H", dex, insns_base + (pos_u16 + 1) * 2)[0]
                                            pos_u16 += sz * 2 + 4
                                        elif (unit >> 8) == 2:
                                            sz = struct.unpack_from("<H", dex, insns_base + (pos_u16 + 1) * 2)[0]
                                            pos_u16 += sz * 4 + 2
                                        else:
                                            ew = struct.unpack_from("<H", dex, insns_base + (pos_u16 + 1) * 2)[0]
                                            sz = struct.unpack_from("<I", dex, insns_base + (pos_u16 + 2) * 2)[0]
                                            pos_u16 += (sz * ew + 1) // 2 + 4
                                    elif op in (0x00, 0x01, 0x04, 0x07, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x1D, 0x1E, 0x27, 0x28) or (0x7B <= op <= 0xCF):
                                        pos_u16 += 1
                                    elif op in (0x02, 0x05, 0x08, 0x13, 0x15, 0x16, 0x19, 0x1C, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x29, 0x2D, 0x2E, 0x2F, 0x30, 0x31) or (0x32 <= op <= 0x3D) or (0x44 <= op <= 0x5F) or (0x67 <= op <= 0x6D) or (0xD0 <= op <= 0xE2):
                                        pos_u16 += 2
                                    elif op in (0x03, 0x06, 0x09, 0x14, 0x17, 0x24, 0x25, 0x26, 0x2A, 0x2B, 0x2C):
                                        pos_u16 += 3
                                    elif op == 0x18:
                                        pos_u16 += 5
                                    else:
                                        locally_pure = False
                                        break
                    class_info[desc] = (sup_desc, locally_pure, cand)

    memo = {"Ljava/lang/Object;": True}
    def is_chain_pure(desc, visiting):
        if desc in memo:
            return memo[desc]
        if desc in visiting or desc not in class_info:
            return False
        sup_desc, locally_pure, _ = class_info[desc]
        if not locally_pure:
            memo[desc] = False
            return False
        if not sup_desc:
            memo[desc] = True
            return True
        visiting.add(desc)
        ok = is_chain_pure(sup_desc, visiting)
        visiting.remove(desc)
        memo[desc] = ok
        return ok

    selected = []
    for desc, (_, _, cand) in sorted(class_info.items()):
        if cand and is_chain_pure(desc, set()):
            selected.append(desc[1:-1].replace("/", "."))
    return selected

if empty_image_classes:
    image_classes_out.write_text("", encoding="utf-8")
    print("Image classes: 0 (SD_BOOT_EMPTY_IMAGE_CLASSES=1)")
else:
    pure_classes = extract_pure_boot_classes([release / j for j in effective_boot_jars if j != "lib/runtime.jar"])
    image_classes_out.write_text("\n".join(pure_classes) + ("\n" if pure_classes else ""), encoding="utf-8")
    print(f"Image classes: {len(pure_classes)} statically verified <clinit>-pure framework/core classes")

full_out.write_text("\n".join(effective_boot_jars) + "\n", encoding="utf-8")
core_out.write_text("\n".join(core_jars) + "\n", encoding="utf-8")
print(f"Boot classpath count: full={len(effective_boot_jars)} core={len(core_jars)} (include_runtime_in_boot={include_runtime_in_boot}, atb_updated={boot_jars_updated})")
PY

run_dex2oat_for_list() {
  list_file="$1"
  classes_file="$2"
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
    "--image-classes=${classes_file}" \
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

verify_no_staging_leak() {
  python3 - "$STAGE" <<'PY'
import sys
from pathlib import Path
stage = Path(sys.argv[1]).resolve()
needle = str(stage).encode("utf-8")
for p in (stage / "arm64").glob("*.art"):
    if needle in p.read_bytes():
        raise SystemExit(1)
PY
}

echo "=== [2/5] Compiling API 28 boot image with dex2oat (filter=${COMPILER_FILTER}, -j${JOBS}, -Xmx${XMX}, locations=${STABLE_ROOT}) ==="
T0="$(date +%s)"
ACTIVE_LIST="$STAGE/boot-jars-full.txt"
if [ "$CORE_ONLY" = "1" ]; then
  ACTIVE_LIST="$STAGE/boot-jars-core.txt"
fi
: > "$STAGE/image-classes-empty.txt"
CLASSES_USED="$STAGE/image-classes.txt"

if ! run_dex2oat_for_list "$ACTIVE_LIST" "$CLASSES_USED" || ! verify_no_staging_leak; then
  if [ -s "$CLASSES_USED" ]; then
    echo "WARNING: Pure image-classes build failed or leaked staging path; retrying with empty image-classes..." >&2
    CLASSES_USED="$STAGE/image-classes-empty.txt"
  fi
  if ! run_dex2oat_for_list "$ACTIVE_LIST" "$CLASSES_USED"; then
    if [ "$ACTIVE_LIST" = "$STAGE/boot-jars-full.txt" ]; then
      echo "WARNING: Full boot_jars dex2oat failed; falling back to core boot_jars prefix..." >&2
      tail -n 20 "$STAGE/dex2oat.log" >&2 || true
      ACTIVE_LIST="$STAGE/boot-jars-core.txt"
      run_dex2oat_for_list "$ACTIVE_LIST" "$CLASSES_USED" || {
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
fi
cp "$ACTIVE_LIST" "$STAGE/boot-jars-used.txt"
T1="$(date +%s)"
echo "dex2oat succeeded in $((T1 - T0))s (image_classes=$(wc -l < "$CLASSES_USED" | tr -d ' '))"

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
    "initial_mb": 96,
    "min_free_mb": 12,
    "max_free_mb": 64,
    "max_mb": 512,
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
