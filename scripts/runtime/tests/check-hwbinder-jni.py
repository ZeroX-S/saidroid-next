#!/usr/bin/env python3
"""Run API28 Binder contracts in the selected runtime's headless ART."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


HERE = Path(__file__).resolve()
REPO = HERE.parents[3]


def run(args):
    root = args.runtime_root.resolve()
    inputs = args.inputs.resolve()
    framework = inputs / "android-all-9-robolectric-4913185-2.jar"
    r8 = inputs / "r8-8.3.37.jar"
    main = "DeviceNamesContract" if args.device_names else "HwBinderJniContract"
    source = HERE.parent / "hwbinder" / (main + ".java")
    with tempfile.TemporaryDirectory(prefix="saildroid-hwbinder-", dir="/var/tmp") as folder:
        work = Path(folder)
        work.chmod(0o755)
        classes = work / "classes"
        classes.mkdir()
        classpath = os.pathsep.join([str(framework), str(args.device_names)]) if args.device_names else framework
        subprocess.run(
            ["javac", "--release", "8", "-nowarn", "-cp", classpath,
             "-d", classes, source],
            check=True,
        )
        dex = work / "contract.jar"
        subprocess.run(
            ["java", "-cp", r8, "com.android.tools.r8.D8", "--release",
             "--min-api", "28", "--lib", framework, "--output", dex,
             *sorted(classes.glob("*.class"))],
            check=True,
        )
        runtime = json.loads((root / "runtime.json").read_text())
        config = (root / "linker-config/runtime.cfg").read_text()
        installed = "/opt/saildroid/releases/" + runtime["rpm_activation"]["release_id"]
        config_dir = work / "config"
        config_dir.mkdir()
        (config_dir / "runtime.cfg").write_text(config.replace(installed, str(root)))
        data = work / "data"
        data.mkdir()
        os.chown(data, 65534, 65534)
        application_dex = data / "contract.jar"
        shutil.copyfile(dex, application_dex)
        os.chown(application_dex, 65534, 65534)
        lib = root / "lib"
        preload = [
            lib / name for name in (
                "libsdtexture-host.so", "libsdcompat.so", "libpthread_bio.so.0",
                "libsdstrictmath-fdlibm.so", "libsdcharacter-icu63.so",
                "linker/libdl_bio.so.0",
            )
        ] + [Path("libresolv.so.2")]
        env = dict(
            os.environ,
            ANDROID_ROOT=str(root),
            ANDROID_DATA=str(data),
            HOME=str(data),
            ICU_DATA=str(root / "usr/icu"),
            ANDROID_RUNTIME_ROOT=str(root / "apex/com.android.runtime.debug"),
            ANDROID_TZDATA_ROOT=str(root / "apex/com.android.tzdata"),
            SD_BUILD_PROP=str(root / "build.prop"),
            BIONIC_TRANSLATION_CONFIG_DIR=str(config_dir),
            SAILDROID_STRICT_LINK="1",
            SAILDROID_ANDROID_LOG_STDERR="1",
            SAILDROID_HWUI="0",
            LD_LIBRARY_PATH=str(lib),
            LD_PRELOAD=":".join(map(str, preload)),
        )
        boot = runtime["boot_jars"] + ["lib/runtime.jar", "lib/java-cli-bootstrap.jar"]
        command = [
            str(root / "libexec/dalvikvm-real"),
            "-XXlib:" + str(lib / "libart.so"), "-Xnoimage-dex2oat",
            "-Xusejit:false", "-Ximage:" + str(data / "missing.art"),
            "-Xbootclasspath:" + ":".join(str(root / item) for item in boot),
            "-Xbootclasspath-locations:" + ":".join(
                "/home/art/current/" + item for item in boot
            ),
            "-Xtarget-sdk-version:28",
            "-Djava.library.path=" + str(lib) + ":" + str(root / "android-libs"),
            "-Dsaidroid.framework.api=28",
            "-Dsaidroid.bridge.library=" + str(lib / "libsdbridge.so"),
            "-cp", str(application_dex), "SdJavaCommand", main,
            "missing-service",
        ]
        drop = {}
        if os.geteuid() == 0:
            drop = {"user": 65534, "group": 65534, "extra_groups": []}
        result = subprocess.run(
            command, cwd=data, env=env, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30, **drop,
        )
        output = result.stdout
        if result.returncode:
            print(output)
            raise SystemExit(main + " failed")
        if "SDBRIDGE registered=106 missing=0" not in output:
            print(output)
            raise SystemExit("HIDL JNI registration count mismatch")
        required = (["DEVICE_NAMES=PASS"] if args.device_names else
                    ["BUILD_PROVENANCE=PASS", "HWBINDER_JNI_CONTRACT=PASS", "HWBINDER_MISSING_SERVICE=PASS"])
        if any(marker not in output for marker in required):
            print(output)
            raise SystemExit(main + " result missing")
        if "UnsatisfiedLinkError" in output or "FATAL EXCEPTION" in output:
            print(output)
            raise SystemExit("HIDL JNI contract reported a linkage or runtime failure")
        for line in output.replace("\0", "").splitlines():
            if line.startswith(("SDBRIDGE registered=", "HWBINDER_", "BUILD_PROVENANCE=", "DEVICE_NAMES=")):
                print(line)
        if not args.device_names:
            print("HWBINDER_JNI=PASS")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--runtime-root", type=Path, required=True)
    parser.add_argument("--device-names", type=Path, metavar="CLASSES", help="Test public input and sensor descriptors")
    parser.add_argument("--inputs", type=Path, default=REPO / "build/inputs")
    run(parser.parse_args())
