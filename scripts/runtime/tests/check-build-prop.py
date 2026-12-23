#!/usr/bin/env python3
"""Verify the release property contract in an extracted runtime payload."""
import argparse
import re
import subprocess
from pathlib import Path

EXPECTED = {
    "ro.build.id": "PQ3A.190801.002",
    "ro.build.version.incremental": "5670241",
    "ro.build.tags": "release-keys",
    "ro.build.fingerprint":
        "generic/generic/generic:9/PQ3A.190801.002/5670241:user/release-keys",
    "ro.hardware": "generic",
    "ro.build.user": "android-build",
    "ro.build.host": "abfarm-0001",
    "ro.build.version.sdk": "28",
    "ro.build.version.release": "9",
    "ro.product.first_api_level": "28",
}
REQUIRED = {
    "ro.opengles.version": "196608",
    "debug.hwui.renderer": "skiagl",
    "ro.build.version.security_patch": "2019-09-05",
}
FORBIDDEN = ("SAILDROID28", "saidroid-api28", "dev-keys", "saidroid-wayland")
TEXT_SUFFIXES = {".prop", ".json", ".xml", ".txt", ".manifest"}


def main(root: Path) -> None:
    root = root.resolve()
    prop_path = root / "build.prop"
    lines = prop_path.read_text(encoding="utf-8").splitlines()
    props = {}
    for line in lines:
        if line and not line.startswith("#") and "=" in line:
            key, value = line.split("=", 1)
            props[key] = value
    for key, value in {**EXPECTED, **REQUIRED}.items():
        if props.get(key) != value:
            raise SystemExit(f"{key} expected {value!r}, got {props.get(key)!r}")
    for path in [prop_path, root / "bin/getprop", *root.glob("lib/**/libc_bio.so*")]:
        if b"saidroid" in path.read_bytes().lower():
            raise SystemExit(f"unexpected legacy default in {path.relative_to(root)}")
    for key in ("ro.build.user", "ro.build.host"):
        # getprop enforces trusted ancestry. Use a trusted test installation
        # of the extracted RPM and invoke its actual native property backend.
        value = subprocess.check_output([root / "bin/getprop", key], text=True).strip()
        if value != props[key]:
            raise SystemExit(f"getprop {key}: {value!r} differs from {props[key]!r}")
    text_files = [prop_path]
    for path in root.rglob("*"):
        if not path.is_file() or path == prop_path:
            continue
        if path.suffix.lower() in TEXT_SUFFIXES or "manifest" in path.name.lower() or "metadata" in path.name.lower():
            text_files.append(path)
    for path in text_files:
        data = path.read_text(encoding="utf-8", errors="ignore")
        match = re.search("|".join(re.escape(item) for item in FORBIDDEN), data, re.IGNORECASE)
        if match:
            raise SystemExit(f"stale property marker {match.group(0)!r} in {path.relative_to(root)}")
    print("BUILD_PROP=PASS|id=" + EXPECTED["ro.build.id"] +
          "|incremental=" + EXPECTED["ro.build.version.incremental"] +
          "|tags=" + EXPECTED["ro.build.tags"] + "|metadata_files=" + str(len(text_files)))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--runtime-root", type=Path, required=True)
    main(parser.parse_args().runtime_root)
