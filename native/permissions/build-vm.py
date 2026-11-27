#!/usr/bin/env python3
"""Build saildroid-permission-broker and libsdpermissions.so against Sailfish Qt 5.6."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import shutil
import subprocess


def resolve_java_home(explicit: Path | None) -> Path:
    if explicit and (explicit / "include/jni.h").is_file():
        return explicit
    configured = os.environ.get("JAVA_HOME")
    if configured and (Path(configured) / "include/jni.h").is_file():
        return Path(configured)
    legacy = Path("/tmp/jdkfull/jdk-21.0.13+9")
    if (legacy / "include/jni.h").is_file():
        return legacy
    compiler = shutil.which("javac")
    if not compiler:
        raise SystemExit("ERROR: javac not found; set JAVA_HOME or pass --java-home")
    return Path(compiler).resolve().parents[1]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument(
        "--sdk",
        type=Path,
        default=Path(os.environ.get("SAILDROID_QT_SYSROOT", "/srv/mer/targets/bonito53-aarch64")),
    )
    parser.add_argument("--qtdbus-include", type=Path, default=None)
    parser.add_argument("--java-home", type=Path, default=None)
    args = parser.parse_args()

    output = args.output
    output.mkdir(parents=True, exist_ok=True)
    source = Path(__file__).resolve().parent
    sdk = args.sdk.resolve()
    java = resolve_java_home(args.java_home)

    moc = sdk / "usr/lib64/qt5/bin/moc"
    if not moc.is_file():
        moc = sdk / "usr/bin/moc"

    qt_includes = [
        f"-I{sdk / 'usr/include/qt5'}",
        *[f"-I{sdk / 'usr/include/qt5' / name}" for name in ("QtCore", "QtGui", "QtQml", "QtQuick")],
    ]
    sdk_qtdbus = sdk / "usr/include/qt5/QtDBus"
    if args.qtdbus_include:
        qt_includes.append(f"-I{args.qtdbus_include.resolve()}")
        qt_includes.append(f"-I{args.qtdbus_include.resolve().parent}")
    elif sdk_qtdbus.is_dir():
        qt_includes.append(f"-I{sdk_qtdbus}")
    else:
        multiarch_qtdbus = Path("/usr/include/aarch64-linux-gnu/qt5/QtDBus")
        if multiarch_qtdbus.is_dir():
            qt_includes.extend([f"-I{multiarch_qtdbus}", f"-I{multiarch_qtdbus.parent}"])
        else:
            qt_includes.extend(subprocess.check_output(["pkg-config", "--cflags", "Qt5DBus"], text=True).split())

    commands = [
        [moc, source / "decision.h", "-o", output / "moc-decision.cpp"],
        [
            "g++", "-std=c++14", "-O2", "-fPIC", "-Wall", "-Wextra", "-Werror",
            "-Wno-deprecated-copy", "-Wno-stringop-overread", "-DQT_NO_KEYWORDS",
            *qt_includes,
            source / "broker.cpp", output / "moc-decision.cpp",
            "-o", output / "saildroid-permission-broker",
            "-Wl,-z,defs", "-Wl,--allow-shlib-undefined",
            "-Wl,-rpath-link," + str(sdk / "usr/lib64"),
            *[sdk / "usr/lib64" / f"libQt5{name}.so.5" for name in ("Quick", "Qml", "Gui", "DBus", "Core")],
        ],
        [
            "gcc", "-shared", "-fPIC", "-O2", "-Wall", "-Wextra", "-Werror",
            "-I" + str(java / "include"), "-I" + str(java / "include/linux"),
            source / "client.c", "-o", output / "libsdpermissions.so",
            *subprocess.check_output(["pkg-config", "--cflags", "--libs", "gio-2.0"], text=True).split(),
        ],
    ]
    for command in commands:
        subprocess.run(command, check=True, timeout=90)

    sha = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
    (output / "native-build.json").write_text(
        json.dumps(
            dict(
                sources={path.name: sha(path) for path in sorted(source.iterdir()) if path.is_file()},
                files={name: sha(output / name) for name in ("saildroid-permission-broker", "libsdpermissions.so")},
                commands=[[str(arg) for arg in command] for command in commands],
            ),
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )


if __name__ == "__main__":
    main()
