#!/usr/bin/env python3
"""Replace mismatched ICU 60 android/icu/* classes in framework28-classes.jar with coherent ICU 63 classes.

Standalone core-libart.jar and native libicuuc/libicui18n ship ICU 63, whereas
earlier framework28-classes.jar builds retained ICU 60 classes (such as
android.icu.number.FormattedNumber without nextFieldPosition(FieldPosition))
whenever a class name existed in both Android 9 and Android 10. This script
compiles all non-core android/icu/*.class files from the ICU 63 core-deps JAR
with D8 (--min-api 28) and atomically replaces all Landroid/icu/* definitions
in a baseline framework28-classes.jar or classes.dex.
"""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import zipfile


REPLACE_ICU_DEX_JAVA = r"""
import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.util.Map;
import java.util.TreeMap;
import org.jf.dexlib2.Opcodes;
import org.jf.dexlib2.ReferenceType;
import org.jf.dexlib2.dexbacked.DexBackedDexFile;
import org.jf.dexlib2.iface.ClassDef;
import org.jf.dexlib2.iface.Method;
import org.jf.dexlib2.iface.instruction.DualReferenceInstruction;
import org.jf.dexlib2.iface.instruction.Instruction;
import org.jf.dexlib2.iface.reference.MethodProtoReference;
import org.jf.dexlib2.writer.io.FileDataStore;
import org.jf.dexlib2.writer.pool.DexPool;

public final class ReplaceIcuDex {
    private static DexBackedDexFile read(String path) throws Exception {
        try (BufferedInputStream input = new BufferedInputStream(new FileInputStream(path))) {
            return DexBackedDexFile.fromInputStream(Opcodes.forApi(28), input);
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 3) {
            throw new IllegalArgumentException("Expected baseline.dex icu63-overlay.dex output.dex");
        }
        Map<String, ClassDef> classes = new TreeMap<>();
        int removed = 0;
        for (ClassDef def : read(args[0]).getClasses()) {
            if (def.getType().startsWith("Landroid/icu/")) {
                removed++;
                continue;
            }
            classes.put(def.getType(), def);
        }
        int added = 0;
        for (ClassDef def : read(args[1]).getClasses()) {
            if (classes.put(def.getType(), def) != null) {
                throw new IllegalStateException("Unexpected duplicate class: " + def.getType());
            }
            added++;
        }
        DexPool pool = new DexPool(Opcodes.forApi(28));
        for (ClassDef def : classes.values()) {
            pool.internClass(def);
            for (Method method : def.getMethods()) {
                if (method.getImplementation() == null) continue;
                for (Instruction insn : method.getImplementation().getInstructions()) {
                    if (insn instanceof DualReferenceInstruction) {
                        DualReferenceInstruction dual = (DualReferenceInstruction) insn;
                        if (dual.getReferenceType2() != ReferenceType.METHOD_PROTO) {
                            throw new IllegalStateException("Unsupported second reference");
                        }
                        pool.protoSection.intern((MethodProtoReference) dual.getReference2());
                    }
                }
            }
        }
        FileDataStore out = new FileDataStore(new File(args[2]));
        try {
            pool.writeTo(out);
        } finally {
            out.close();
        }
        System.out.println("ICU63_PATCH_REMOVED=" + removed);
        System.out.println("ICU63_PATCH_ADDED=" + added);
        System.out.println("ICU63_PATCH_TOTAL=" + classes.size());
    }
}
"""


def parse_dex_classes_and_methods(dex_bytes: bytes) -> tuple[set[str], dict[str, set[str]]]:
    assert dex_bytes[:8] == b"dex\n039\0", f"Unexpected DEX magic: {dex_bytes[:8]!r}"
    _, string_ids_off = struct.unpack_from("<II", dex_bytes, 56)
    _, type_ids_off = struct.unpack_from("<II", dex_bytes, 64)
    _, proto_ids_off = struct.unpack_from("<II", dex_bytes, 72)
    _, method_ids_off = struct.unpack_from("<II", dex_bytes, 88)
    class_defs_size, class_defs_off = struct.unpack_from("<II", dex_bytes, 96)

    def read_uleb(off: int) -> tuple[int, int]:
        res = 0
        shift = 0
        while True:
            b = dex_bytes[off]
            off += 1
            res |= (b & 0x7F) << shift
            if not (b & 0x80):
                return res, off
            shift += 7

    def get_str(idx: int) -> str:
        soff = struct.unpack_from("<I", dex_bytes, string_ids_off + idx * 4)[0]
        _, p = read_uleb(soff)
        return dex_bytes[p:dex_bytes.index(0, p)].decode("utf-8")

    def get_type(idx: int) -> str:
        sidx = struct.unpack_from("<I", dex_bytes, type_ids_off + idx * 4)[0]
        return get_str(sidx)

    def get_proto(idx: int) -> str:
        _, ret_idx, params_off = struct.unpack_from("<III", dex_bytes, proto_ids_off + idx * 12)
        params = []
        if params_off:
            sz = struct.unpack_from("<I", dex_bytes, params_off)[0]
            for i in range(sz):
                tidx = struct.unpack_from("<H", dex_bytes, params_off + 4 + i * 2)[0]
                params.append(get_type(tidx))
        return "(" + "".join(params) + ")" + get_type(ret_idx)

    def get_method_sig(idx: int) -> str:
        _, pidx, nidx = struct.unpack_from("<HHI", dex_bytes, method_ids_off + idx * 8)
        return get_str(nidx) + get_proto(pidx)

    classes: set[str] = set()
    methods: dict[str, set[str]] = {}
    for i in range(class_defs_size):
        off = class_defs_off + i * 32
        cidx, _, _, _, _, _, class_data_off, _ = struct.unpack_from("<IIIIIIII", dex_bytes, off)
        desc = get_type(cidx)
        classes.add(desc)
        if not class_data_off:
            continue
        p = class_data_off
        sf, p = read_uleb(p)
        inf, p = read_uleb(p)
        dm, p = read_uleb(p)
        vm, p = read_uleb(p)
        for _ in range(sf + inf):
            _, p = read_uleb(p)
            _, p = read_uleb(p)
        ms: set[str] = set()
        for count in (dm, vm):
            midx = 0
            for _ in range(count):
                diff, p = read_uleb(p)
                midx += diff
                _, p = read_uleb(p)
                _, p = read_uleb(p)
                ms.add(get_method_sig(midx))
        methods[desc] = ms
    return classes, methods


def repack_jar_stored_aligned(src_jar: Path, new_dex: bytes, dst_jar: Path) -> None:
    with zipfile.ZipFile(src_jar, "r") as src, open(dst_jar, "wb") as raw_out:
        with zipfile.ZipFile(raw_out, "w") as dst:
            for info in src.infolist():
                data = new_dex if info.filename == "classes.dex" else src.read(info.filename)
                out_info = zipfile.ZipInfo(filename=info.filename, date_time=info.date_time)
                out_info.external_attr = info.external_attr or (0o644 << 16)
                if info.filename.endswith(".dex"):
                    out_info.compress_type = zipfile.ZIP_STORED
                    raw_out.flush()
                    cur_offset = raw_out.tell()
                    fname_len = len(info.filename.encode("utf-8"))
                    pad = (4 - ((cur_offset + 30 + fname_len) % 4)) % 4
                    out_info.extra = b"\x00" * pad
                    dst.writestr(out_info, data, compress_type=zipfile.ZIP_STORED)
                else:
                    out_info.compress_type = info.compress_type
                    dst.writestr(out_info, data, compress_type=info.compress_type)
    with open(dst_jar, "rb") as f, zipfile.ZipFile(f, "r") as zf:
        for info in zf.infolist():
            if not info.filename.endswith(".dex"):
                continue
            assert info.compress_type == zipfile.ZIP_STORED
            f.seek(info.header_offset)
            hdr = struct.unpack("<IHHHHHIIIHH", f.read(30))
            assert hdr[0] == 0x04034B50
            assert (info.header_offset + 30 + hdr[9] + hdr[10]) % 4 == 0


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core-deps", type=Path, required=True, help="android-all-10-robolectric-5803371.jar (ICU 63)")
    parser.add_argument("--core-libart", type=Path, required=True, help="Standalone core-libart.jar")
    parser.add_argument("--r8", type=Path, required=True, help="r8-8.3.37.jar")
    parser.add_argument("--baseline-dex", type=Path, help="Baseline framework28 classes.dex (or .dex.gz)")
    parser.add_argument("--baseline-jar", type=Path, help="Baseline framework28-classes.jar")
    parser.add_argument("--output-dex", type=Path, help="Write patched classes.dex here")
    parser.add_argument("--output-jar", type=Path, help="Write patched ZIP_STORED 4-byte aligned framework28-classes.jar here")
    parser.add_argument("--dexlib-classpath", default="/usr/share/java/dexlib2.jar:/usr/share/java/guava.jar")
    args = parser.parse_args()

    if bool(args.baseline_dex) == bool(args.baseline_jar):
        raise SystemExit("Specify exactly one of --baseline-dex or --baseline-jar")
    if not args.output_dex and not args.output_jar:
        raise SystemExit("Specify at least one of --output-dex or --output-jar")
    if args.output_jar and not args.baseline_jar:
        raise SystemExit("--output-jar requires --baseline-jar")

    with zipfile.ZipFile(args.core_libart, "r") as cz:
        core_classes, core_methods = parse_dex_classes_and_methods(cz.read("classes.dex"))
    core_icu_classes = {c for c in core_classes if c.startswith("Landroid/icu/")}
    assert "Landroid/icu/text/DecimalFormat;" in core_icu_classes

    with tempfile.TemporaryDirectory(prefix="sd-patch-icu63-") as tmp_str:
        tmp = Path(tmp_str)
        baseline_dex = tmp / "baseline.dex"
        if args.baseline_jar:
            with zipfile.ZipFile(args.baseline_jar, "r") as zf:
                baseline_dex.write_bytes(zf.read("classes.dex"))
        else:
            raw = args.baseline_dex.read_bytes()
            if args.baseline_dex.name.endswith(".gz"):
                raw = gzip.decompress(raw)
            baseline_dex.write_bytes(raw)

        icu_input_jar = tmp / "icu63-missing.jar"
        extracted = 0
        with zipfile.ZipFile(args.core_deps, "r") as src, zipfile.ZipFile(icu_input_jar, "w", zipfile.ZIP_DEFLATED) as dst:
            for name in sorted(src.namelist()):
                if not (name.startswith("android/icu/") and name.endswith(".class")):
                    continue
                desc = "L" + name[:-6] + ";"
                if desc in core_icu_classes:
                    continue
                dst.writestr(name, src.read(name))
                extracted += 1
        assert extracted > 200, f"Unexpectedly few ICU 63 classes extracted: {extracted}"

        overlay_jar = tmp / "icu63-overlay.jar"
        subprocess.run([
            "java", "-Xmx2g", "-cp", str(args.r8), "com.android.tools.r8.D8",
            "--release", "--min-api", "28",
            "--lib", str(args.core_deps),
            "--output", str(overlay_jar),
            str(icu_input_jar),
        ], check=True)
        overlay_dex = tmp / "icu63-overlay.dex"
        with zipfile.ZipFile(overlay_jar, "r") as zf:
            dex_names = [n for n in zf.namelist() if n.endswith(".dex")]
            assert dex_names == ["classes.dex"], f"Expected single overlay dex, got {dex_names}"
            overlay_dex.write_bytes(zf.read("classes.dex"))

        tools_dir = tmp / "tools"
        tools_dir.mkdir()
        java_src = tools_dir / "ReplaceIcuDex.java"
        java_src.write_text(REPLACE_ICU_DEX_JAVA, encoding="utf-8")
        subprocess.run([
            "javac", "-classpath", args.dexlib_classpath, "-d", str(tools_dir), str(java_src),
        ], check=True)
        merged_dex = tmp / "merged.dex"
        subprocess.run([
            "java", "-Xmx2g", "-cp", f"{tools_dir}{os.pathsep}{args.dexlib_classpath}",
            "ReplaceIcuDex", str(baseline_dex), str(overlay_dex), str(merged_dex),
        ], check=True)

        merged_bytes = merged_dex.read_bytes()
        merged_classes, merged_methods = parse_dex_classes_and_methods(merged_bytes)
        merged_icu = {c for c in merged_classes if c.startswith("Landroid/icu/")}
        assert not (merged_icu & core_icu_classes), f"Overlap with core-libart: {sorted(merged_icu & core_icu_classes)[:10]}"

        fn_desc = "Landroid/icu/number/FormattedNumber;"
        assert fn_desc in merged_methods, "FormattedNumber missing from patched dex"
        fn_methods = merged_methods[fn_desc]
        assert "nextFieldPosition(Ljava/text/FieldPosition;)Z" in fn_methods, fn_methods
        assert "toCharacterIterator()Ljava/text/AttributedCharacterIterator;" in fn_methods, fn_methods
        assert "Landroid/icu/number/Grouper;" not in merged_classes, "Stale ICU 60 class remained"

        # Verify all API 28 public android.icu.* classes exist in core_libart U patched framework
        repo = Path(__file__).resolve().parents[2]
        pub_path = repo / "scripts/api28/sdk28-public-members.txt.gz"
        if pub_path.is_file():
            all_classes = core_classes | merged_classes
            pub_icu = set()
            for line in gzip.open(pub_path, "rt", encoding="utf-8"):
                if line.startswith("Landroid/icu/"):
                    pub_icu.add(line.split(";", 1)[0] + ";")
            missing_pub = sorted(pub_icu - all_classes)
            assert not missing_pub, f"Missing API 28 public ICU classes: {missing_pub[:10]}"

        if args.output_dex:
            args.output_dex.parent.mkdir(parents=True, exist_ok=True)
            args.output_dex.write_bytes(merged_bytes)
        if args.output_jar:
            args.output_jar.parent.mkdir(parents=True, exist_ok=True)
            repack_jar_stored_aligned(args.baseline_jar, merged_bytes, args.output_jar)

        summary = {
            "extracted_icu63_classes": extracted,
            "merged_icu_classes": len(merged_icu),
            "merged_total_classes": len(merged_classes),
            "dex_bytes": len(merged_bytes),
            "dex_sha256": hashlib.sha256(merged_bytes).hexdigest(),
        }
        print("PATCH_FRAMEWORK_ICU63=PASS|" + json.dumps(summary, sort_keys=True))


if __name__ == "__main__":
    main()
