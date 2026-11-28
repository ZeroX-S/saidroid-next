#!/usr/bin/env python3
"""Rebuild dalvik.system.BaseDexClassLoader into an existing core-libart.jar (S13).

Compiles scripts/runtime/core/BaseDexClassLoader.java with D8 (--min-api 28),
replaces BaseDexClassLoader (and its nested classes) inside the baseline
core-libart.jar via MergeRuntimeDex, preserves any existing hidden-API flags
table via encode-platform-dex.py, and repacks classes.dex ZIP_STORED + 4-byte
aligned while retaining all non-DEX resources.

Example:
  python3 scripts/api28/patch-core-dexclassloader.py \
      --framework build/inputs/android-all-9-robolectric-4913185-2.jar \
      --r8 build/inputs/r8-8.3.37.jar \
      --dexlib-classpath /usr/share/java/dexlib2.jar:/usr/share/java/guava.jar \
      --baseline-core /path/to/core-libart.jar \
      --output /tmp/core-libart-rebuilt
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import zipfile


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def repack_stored_aligned(src_jar: Path, dst_jar: Path) -> None:
    with zipfile.ZipFile(src_jar, "r") as src, open(dst_jar, "wb") as raw_out:
        with zipfile.ZipFile(raw_out, "w") as dst:
            for info in src.infolist():
                data = src.read(info.filename)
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
    for name in ("framework", "r8", "baseline-core", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--dexlib-classpath", default="/usr/share/java/dexlib2.jar:/usr/share/java/guava.jar")
    args = parser.parse_args()

    repo = Path(__file__).resolve().parents[2]
    module = Path(__file__).resolve().parent
    bdcl_src = repo / "scripts/runtime/core/BaseDexClassLoader.java"
    output = args.output.resolve()
    assert not output.exists(), f"Output already exists: {output}"
    output.mkdir(parents=True)

    stubs = output / "stubs"
    classes = output / "classes"
    tools = output / "tools"
    for d in (stubs, classes, tools):
        d.mkdir()

    # Minimal compile-time signatures for core-internal peers referenced by BaseDexClassLoader.java
    (stubs / "dalvik/system").mkdir(parents=True)
    (stubs / "sun/misc").mkdir(parents=True)
    (stubs / "dalvik/system/DexPathList.java").write_text(
        "package dalvik.system;\n"
        "import java.io.File;\n"
        "import java.net.URL;\n"
        "import java.nio.ByteBuffer;\n"
        "import java.util.*;\n"
        "final class DexPathList {\n"
        "    DexPathList(ClassLoader definingContext, ByteBuffer[] dexFiles) {}\n"
        "    DexPathList(ClassLoader definingContext, ByteBuffer[] dexFiles, String librarySearchPath) {}\n"
        "    DexPathList(ClassLoader definingContext, String dexPath, String librarySearchPath, File optimizedDirectory) {}\n"
        "    void addNativePath(Collection<String> libPaths) {}\n"
        "    void markTrusted() {}\n"
        "    List<String> getDexPaths() { return Collections.emptyList(); }\n"
        "    Class<?> findClass(String name, List<Throwable> suppressed) { return null; }\n"
        "    void addDexPath(String dexPath, File optimizedDirectory) {}\n"
        "    void addDexPath(String dexPath, File optimizedDirectory, boolean isTrusted) {}\n"
        "    URL findResource(String name) { return null; }\n"
        "    Enumeration<URL> findResources(String name) { return Collections.emptyEnumeration(); }\n"
        "    String findLibrary(String libraryName) { return null; }\n"
        "    List<File> getNativeLibraryDirectories() { return Collections.emptyList(); }\n"
        "}\n",
        encoding="utf-8",
    )
    (stubs / "sun/misc/CompoundEnumeration.java").write_text(
        "package sun.misc;\n"
        "import java.util.Enumeration;\n"
        "public class CompoundEnumeration<E> implements Enumeration<E> {\n"
        "    public CompoundEnumeration(Enumeration<E>[] enums) {}\n"
        "    public boolean hasMoreElements() { return false; }\n"
        "    public E nextElement() { return null; }\n"
        "}\n",
        encoding="utf-8",
    )

    subprocess.run([
        "javac", "-encoding", "UTF-8", "-source", "8", "-target", "8", "-nowarn",
        "-classpath", str(args.framework), "-d", str(stubs),
        str(stubs / "dalvik/system/DexPathList.java"),
        str(stubs / "sun/misc/CompoundEnumeration.java"),
    ], check=True)

    subprocess.run([
        "javac", "-encoding", "UTF-8", "-source", "8", "-target", "8", "-nowarn",
        "-classpath", str(stubs) + os.pathsep + str(args.framework),
        "-d", str(classes), str(bdcl_src),
    ], check=True)

    bdcl_classes = sorted(classes.rglob("*.class"))
    assert bdcl_classes and all(
        p.relative_to(classes).as_posix().startswith("dalvik/system/BaseDexClassLoader")
        for p in bdcl_classes
    ), bdcl_classes

    overlay_jar = output / "overlay.jar"
    subprocess.run([
        "java", "-Xmx2g", "-cp", str(args.r8), "com.android.tools.r8.D8",
        "--release", "--min-api", "28",
        "--classpath", str(stubs),
        "--lib", str(args.framework),
        "--output", str(overlay_jar),
        *[str(p) for p in bdcl_classes],
    ], check=True)

    baseline_dex = output / "baseline.dex"
    overlay_dex = output / "overlay.dex"
    merged_dex = output / "merged.dex"
    with zipfile.ZipFile(args.baseline_core, "r") as zf:
        baseline_dex.write_bytes(zf.read("classes.dex"))
    with zipfile.ZipFile(overlay_jar, "r") as zf:
        overlay_dex.write_bytes(zf.read("classes.dex"))

    subprocess.run([
        "javac", "-classpath", args.dexlib_classpath, "-d", str(tools),
        str(module / "MergeRuntimeDex.java"),
    ], check=True)
    subprocess.run([
        "java", "-cp", str(tools) + os.pathsep + args.dexlib_classpath,
        "MergeRuntimeDex", str(baseline_dex), str(overlay_dex), str(merged_dex),
    ], check=True)

    merged_jar = output / "merged.jar"
    with zipfile.ZipFile(args.baseline_core, "r") as src, zipfile.ZipFile(merged_jar, "x", zipfile.ZIP_DEFLATED) as dst:
        for item in src.infolist():
            dst.writestr(item, merged_dex.read_bytes() if item.filename == "classes.dex" else src.read(item.filename))

    spec = importlib.util.spec_from_file_location("platform_encoder", module / "encode-platform-dex.py")
    encoder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(encoder)
    _, before_flags, _, hidden = encoder.read_members(baseline_dex.read_bytes())

    encoded_jar = output / "encoded.jar"
    if hidden is not None:
        public_members = encoder.api28_public_members()
        raw_merged = merged_dex.read_bytes()
        classes_sigs, current, entries, cur_hidden = encoder.read_members(raw_merged)
        assert cur_hidden is None
        flags = {name: before_flags.get(name, 2) for name in current}
        for name in current.keys() & public_members:
            flags[name] = 0
        cutoff = struct.unpack_from("<I", raw_merged, 52)[0]
        section = bytearray(4 + 4 * len(classes_sigs))
        for idx, sigs in enumerate(classes_sigs):
            if not sigs:
                continue
            struct.pack_into("<I", section, 4 + 4 * idx, len(section))
            for sig in sigs:
                val = flags[sig]
                while val >= 128:
                    section.append((val & 127) | 128)
                    val >>= 7
                section.append(val)
        struct.pack_into("<I", section, 0, len(section))
        import zlib
        dex_out = bytearray(raw_merged[:cutoff]) + section
        dex_out.extend(b"\0" * (-len(dex_out) % 4))
        map_offset = len(dex_out)
        entries = [
            (kind, unused, count, map_offset if kind == 0x1000 else offset)
            for kind, unused, count, offset in entries if kind != 0xf000
        ]
        entries.append((0xf000, 0, 1, cutoff))
        entries.sort(key=lambda entry: entry[3])
        dex_out.extend(struct.pack("<I", len(entries)))
        for entry in entries:
            dex_out.extend(struct.pack("<HHII", *entry))
        struct.pack_into("<I", dex_out, 32, len(dex_out))
        struct.pack_into("<I", dex_out, 52, map_offset)
        struct.pack_into("<I", dex_out, 104, len(dex_out) - struct.unpack_from("<I", dex_out, 108)[0])
        dex_out[12:32] = hashlib.sha1(dex_out[32:]).digest()
        struct.pack_into("<I", dex_out, 8, zlib.adler32(dex_out[12:]) & 0xffffffff)
        assert encoder.read_members(dex_out)[1] == flags
        assert all(
            flags[name] == val
            for name, val in before_flags.items()
            if name in current and name not in public_members
        )
        with zipfile.ZipFile(merged_jar, "r") as before_zf, zipfile.ZipFile(encoded_jar, "x", zipfile.ZIP_DEFLATED) as after_zf:
            for item in before_zf.infolist():
                after_zf.writestr(item, bytes(dex_out) if item.filename == "classes.dex" else before_zf.read(item.filename))
    else:
        encoded_jar = merged_jar

    final_jar = output / "core-libart.jar"
    repack_stored_aligned(encoded_jar, final_jar)

    with zipfile.ZipFile(final_jar, "r") as zf:
        _, final_members, _, _ = encoder.read_members(zf.read("classes.dex"))
    for required_ctor in (
        "Ldalvik/system/BaseDexClassLoader;-><init>([Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V",
        "Ldalvik/system/BaseDexClassLoader;-><init>([Ljava/nio/ByteBuffer;Ljava/lang/String;Ljava/lang/ClassLoader;)V",
    ):
        assert required_ctor in final_members, f"Missing rebuilt constructor {required_ctor}"

    record = {
        "passed": True,
        "source": "scripts/runtime/core/BaseDexClassLoader.java",
        "source_sha256": digest(bdcl_src),
        "baseline_core_sha256": digest(args.baseline_core),
        "core_libart_sha256": digest(final_jar),
        "hiddenapi_encoded": hidden is not None,
        "replaced_classes": [p.relative_to(classes).as_posix() for p in bdcl_classes],
    }
    (output / "build-result.json").write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(record, indent=2))


if __name__ == "__main__":
    main()
