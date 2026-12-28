#!/usr/bin/env python3
"""Unified host regression test, live-daemon verification, AArch64 QEMU, and native build runner."""
from pathlib import Path
import argparse
import json
import os
import py_compile
import shutil
import stat
import subprocess
import sys
import tempfile
import time


REPO = Path(__file__).resolve().parents[1]
FRAMEWORK_JAR = 'android-all-9-robolectric-4913185-2.jar'


def resolve_java_home() -> Path:
    configured = os.environ.get('JAVA_HOME')
    if configured and (Path(configured) / 'bin/javac').is_file():
        return Path(configured)
    compiler = shutil.which('javac')
    if not compiler:
        raise SystemExit('ERROR: javac not found; set JAVA_HOME or install JDK 21')
    return Path(compiler).resolve().parents[1]


def run_step(label: str, command: list[str], env: dict[str, str] | None = None) -> float:
    started = time.monotonic()
    print(f'==> [{label}]', flush=True)
    subprocess.run(command, cwd=REPO, env=env, check=True)
    elapsed = time.monotonic() - started
    print(f'    PASS ({elapsed:.2f}s)', flush=True)
    return elapsed


def verify_native_builds(
    work: Path,
    jni_include: Path,
    build_dir: Path | None = None,
) -> Path:
    out = work / 'native'
    out.mkdir(parents=True, exist_ok=True)
    cmake_build = build_dir if build_dir is not None else (work / 'cmake-build')
    cmake_cmd = [
        'cmake',
        '-S', str(REPO / 'native'),
        '-B', str(cmake_build),
        '-G', 'Ninja',
        f'-DSD_JNI_INCLUDE_DIR={jni_include}',
        f'-DSD_OUTPUT_DIR={out}',
    ]
    art_libdir = os.environ.get('SAILDROID_ART_LIBDIR')
    if art_libdir:
        cmake_cmd.append(f'-DSD_ART_LIBDIR={art_libdir}')
    subprocess.run(cmake_cmd, check=True)
    subprocess.run(['cmake', '--build', str(cmake_build)], check=True)

    expected = [
        'libsdbridge.so',
        'libsdwindow.so',
        'libsdcompat.so',
        'libsdmaliit.so',
        'saildroid-app',
        'saildroid-launch',
        'saildroid-binder-broker',
        'libsdpermissions.so',
        'libsdhostapi.so',
        'libsdvoip.so',
        'libsdkeystore.so',
        'saildroid-host',
        'sdcamera-helper',
        'libsdcamera-host.so',
        'libsdmediaplayer-host.so',
        'sdwebview-host',
    ]
    moc = '/usr/lib/qt5/bin/moc' if Path('/usr/lib/qt5/bin/moc').is_file() else shutil.which('moc')
    if moc and subprocess.call(['pkg-config', '--exists', 'Qt5Quick', 'Qt5Qml', 'Qt5Gui', 'Qt5Core', 'glesv2', 'gobject-2.0', 'glib-2.0']) == 0:
        expected.append('sdwebviewd')
        if subprocess.call(['pkg-config', '--exists', 'Qt5DBus']) == 0:
            expected.append('saildroid-permission-broker')
    missing = [name for name in expected if not (out / name).is_file()]
    if missing:
        raise RuntimeError(f'Missing expected native build outputs in {out}: {", ".join(missing)}')
    # Guard against undefined-symbol regressions (such as bare-install headless
    # dalvikvm loading libsdbridge.so without libsdwindow.so preloaded).
    import ctypes
    for so_path in sorted(out.glob('libsd*.so')):
        if so_path.name == 'libsdwebview-bundle-preload.so':
            continue
        ctypes.CDLL(str(so_path), mode=os.RTLD_NOW | os.RTLD_LOCAL)
    # Guard against Qt > 5.6 ABI drift on Sailfish OS (qt5-qtcore 5.6.3).
    if (out / 'sdwebviewd').is_file():
        prebuilt = os.environ.get('SAILDROID_PREBUILT_SDWEBVIEWD')
        if prebuilt:
            import hashlib
            def sha256(path: Path) -> str:
                h = hashlib.sha256()
                with path.open('rb') as stream:
                    for chunk in iter(lambda: stream.read(1024 * 1024), b''):
                        h.update(chunk)
                return h.hexdigest()
            if sha256(out / 'sdwebviewd') != sha256(Path(prebuilt)):
                raise RuntimeError('Prebuilt sdwebviewd was not copied byte-for-byte')
        undef = subprocess.check_output(['nm', '-D', '-u', str(out / 'sdwebviewd')], text=True)
        bad_qt = [
            ln.strip() for ln in undef.splitlines()
            if any(tok in ln for tok in (
                'QSocketDescriptor', 'QJsonObjectC1ESt16initializer_list',
                'QJsonArrayC1ESt16initializer_list', 'QJsonObjectC1EOS_',
                'QJsonArrayC1EOS_', 'QJsonValue8toStringEv',
            ))
        ]
        if bad_qt:
            raise RuntimeError('sdwebviewd links Qt > 5.6 ABI symbols incompatible with Sailfish OS: ' + '; '.join(bad_qt))
    return out


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--inputs', type=Path, default=REPO / 'build/inputs')
    parser.add_argument('--skip-native', action='store_true')
    args = parser.parse_args()

    inputs = args.inputs.resolve()
    framework = inputs / FRAMEWORK_JAR
    if not framework.is_file():
        raise SystemExit(f'ERROR: missing {framework}; run bash tools/setup-dev-env.sh first')

    java_home = resolve_java_home()
    jni_include = java_home / 'include'
    env = dict(os.environ, JAVA_HOME=str(java_home))
    started_all = time.monotonic()
    passed = 0

    with tempfile.TemporaryDirectory(prefix='saildroid-test-suite-') as temp_dir:
        work = Path(temp_dir)
        product_out = work / 'product'
        classes_dir = product_out / 'classes'

        run_step(
            'product-compat-preflight',
            [sys.executable, 'scripts/runtime/build-product.py', str(inputs), str(product_out), '--compat-only'],
            env=env,
        )
        passed += 1

        native_out: Path | None = None
        runtime_root = env.get('SAILDROID_TEST_RUNTIME_ROOT')
        if not args.skip_native:
            print('==> [native-compile-all]', flush=True)
            t0 = time.monotonic()
            native_out = verify_native_builds(work, jni_include)
            print(f'    PASS ({time.monotonic() - t0:.2f}s)', flush=True)
            passed += 1

            run_step('gles-yuv-extension-filter', [
                sys.executable, 'native/compat/tests/check-gles-yuv-filter.py',
                '--sdcompat-so', str(native_out / 'libsdcompat.so'),
            ], env=env)
            passed += 1

            bridge_libs = Path(runtime_root) / 'lib' if runtime_root else native_out
            run_step('egl-producer-colors', [
                sys.executable, 'native/compat/tests/check-egl-producer.py',
                '--libdir', str(bridge_libs),
            ], env=env)
            passed += 1

            run_step('telephony-modem-order', [
                sys.executable, 'native/host/tests/check-telephony-modems.py',
                '--host-api', str(bridge_libs / 'libsdhostapi.so'), '--classes', str(classes_dir),
            ], env=env)
            passed += 1

            run_step('private-pm', [
                sys.executable, 'native/commands/tests/check-private-pm.py',
                '--framework', str(framework), '--classes', str(classes_dir),
            ], env=env)
            passed += 1

            run_step('platform-contracts', [
                sys.executable, 'native/compat/tests/check-platform-contracts.py',
                '--sdcompat-so', str(native_out / 'libsdcompat.so'),
            ], env=env)
            passed += 1

            # Packaged ART and ICU 63 headers are separate from the host SDK inputs.
            if runtime_root:
                run_step('host-loader-environment', [
                    sys.executable, 'native/host/tests/check-loader-environment.py',
                    '--runtime-root', runtime_root,
                ], env=env)
                passed += 1
                run_step('art-thread-exit', [
                    sys.executable, 'native/compat/tests/check-art-thread-exit.py',
                    '--runtime-root', runtime_root,
                ], env=env)
                passed += 1
                core_cmd = [sys.executable, 'native/compat/build-javacore-vm.py',
                            '--runtime-root', runtime_root, '--output', str(native_out)]
                if env.get('SAILDROID_JAVACORE_INCLUDE'):
                    core_cmd.extend(['--include', env['SAILDROID_JAVACORE_INCLUDE']])
                run_step('javacore-clean-build', core_cmd, env=env)
                run_step('javacore-art-views', [
                    sys.executable, 'native/compat/tests/check-javacore-views.py',
                    '--runtime-root', runtime_root, '--inputs', str(inputs),
                    '--native', str(native_out), '--runtime-jar', str(product_out / 'runtime.jar'),
                ], env=env)
                passed += 2
                run_step('hwbinder-jni-contract', [
                    sys.executable, 'scripts/runtime/tests/check-hwbinder-jni.py',
                    '--runtime-root', runtime_root, '--inputs', str(inputs),
                ], env=env)
                passed += 1
                run_step('binder-device-names', [
                    sys.executable, 'scripts/runtime/tests/check-hwbinder-jni.py',
                    '--runtime-root', runtime_root, '--inputs', str(inputs), '--device-names', str(classes_dir),
                ], env=env)
                passed += 1
                run_step('linker-diagnostics', [
                    sys.executable, 'native/compat/tests/check-linker-diagnostics.py',
                    '--runtime-root', runtime_root,
                ], env=env)
                passed += 1
                if os.uname().machine == 'aarch64':
                    run_step('linker-aarch64-ifunc', [
                        sys.executable, 'native/compat/tests/check-linker-ifunc.py',
                        '--runtime-root', runtime_root,
                    ], env=env)
                    passed += 1
                run_step('build-prop-contract', [
                    sys.executable, 'scripts/runtime/tests/check-build-prop.py',
                    '--runtime-root', runtime_root,
                ], env=env)
                passed += 1
                run_step('private-getprop', [
                    sys.executable, 'native/commands/tests/check-private-getprop.py',
                    '--runtime-root', runtime_root,
                ], env=env)
                passed += 1

        run_step(
            'compat-unit-tests',
            [sys.executable, '-m', 'unittest', 'discover', '-s', 'scripts/compat/tests'],
            env=env,
        )
        passed += 1

        run_step(
            'cts-unit-tests',
            [sys.executable, '-m', 'unittest', 'discover', '-s', 'scripts/cts/tests'],
            env=env,
        )
        passed += 1

        pa_cmd = [
            sys.executable, 'native/host/tests/test-pulseaudio-live.py',
            '--framework', str(framework), '--classes', str(classes_dir), '--jni-include', str(jni_include),
        ]
        if native_out and (native_out / 'libsdhostapi.so').is_file():
            pa_cmd.extend(['--hostapi-so', str(native_out / 'libsdhostapi.so')])

        wl_cmd = [
            sys.executable, 'native/window/tests/test-wayland-headless.py',
            '--framework', str(framework), '--classes', str(classes_dir), '--jni-include', str(jni_include),
        ]
        if native_out and (native_out / 'libsdwindow.so').is_file():
            wl_cmd.extend(['--window-so', str(native_out / 'libsdwindow.so')])

        broker_cmd = [sys.executable, 'native/binder/tests/test-binder-broker.py']
        if native_out and (native_out / 'saildroid-binder-broker').is_file():
            broker_cmd.extend(['--broker-bin', str(native_out / 'saildroid-binder-broker')])

        seccomp_cmd = [sys.executable, 'native/compat/tests/check-seccomp-bionic-compat.py']
        if native_out and (native_out / 'libsdcompat.so').is_file():
            seccomp_cmd.extend(['--sdcompat-so', str(native_out / 'libsdcompat.so')])

        gles_guard_cmd = [sys.executable, 'native/compat/tests/check-gles-no-context.py']
        if native_out and (native_out / 'libsdcompat.so').is_file():
            gles_guard_cmd.extend(['--sdcompat-so', str(native_out / 'libsdcompat.so')])

        timestamps_cmd = [sys.executable, 'native/compat/tests/check-egl-frame-timestamps.py']
        if native_out and runtime_root and os.uname().machine == 'aarch64':
            timestamps_cmd.extend(['--runtime-root', runtime_root])
        elif native_out:
            timestamps_cmd.extend(['--sdcompat-so', str(native_out / 'libsdcompat.so')])

        fs_sandbox_cmd = [sys.executable, 'native/host/tests/check-fs-sandbox-policy.py']
        if native_out and (native_out / 'libsdcompat.so').is_file():
            fs_sandbox_cmd.extend(['--sdcompat-so', str(native_out / 'libsdcompat.so')])

        for label, cmd in [
            ('binder-broker', broker_cmd),
            ('hardware-identity', [sys.executable, 'scripts/runtime/tests/check-hardware-identity.py']),
            ('webview-geometry', [sys.executable, 'scripts/runtime/tests/test-webview-geometry-vm.py', '--android-jar', str(framework)]),
            ('webview-shm', [sys.executable, 'scripts/runtime/tests/test-webview-shm.py', '--android-jar', str(framework)]),
            ('native-loader', [sys.executable, 'scripts/runtime/tests/test-native-loader-vm.py']),
            ('bionic-compat', [sys.executable, 'native/compat/tests/check-bionic-compat-vm.py']),
            ('seccomp-bionic-compat', seccomp_cmd),
            ('gles-no-context-guard', gles_guard_cmd),
            ('egl-frame-timestamps', timestamps_cmd),
            ('mesa-board-compat', [sys.executable, 'native/compat/tests/check-mesa-board-compat.py']),
            ('shared-props', [sys.executable, 'native/compat/tests/check-shared-props.py']),
            ('kernel-caps-matrix', [sys.executable, 'native/host/tests/check-kernel-caps-matrix.py']),
            ('memory-policy', [sys.executable, 'native/host/tests/check-memory-policy.py']),
            ('timing-ring', [sys.executable, 'native/window/tests/check-timing-ring.py']),
            ('frame-grant', [sys.executable, 'native/window/tests/check-frame-grant.py']),
            ('webview-zero-readback', [sys.executable, 'native/window/tests/check-webview-zero-readback.py', '--android-jar', str(framework)]),
            ('compass-sensor-unit', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'gcc -O2 -Wall -o "$tmp/test-compass" native/binder/tests/test-compass.c -lm -ldl && '
                '"$tmp/test-compass"',
            ]),
            ('ime-projection-isolation', ['bash', 'native/ime/tests/check-projection.sh']),
            ('ime-maliit-contract', [sys.executable, 'native/ime/tests/check-maliit-contract.py']),
            ('contracts-index', [sys.executable, 'scripts/perf/check-contracts-index.py']),
            ('saildroidctl-cli', [sys.executable, 'scripts/cli/tests/check-saildroidctl.py']),
            ('zero-scripts-gate', [sys.executable, 'scripts/packaging/test-zero-scripts-gate.py']),
            ('api-policy-matrix', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -o "$tmp/test-api-policy" '
                'native/host/tests/test-api-policy-matrix.cpp && "$tmp/test-api-policy"',
            ]),
            ('container-hal-broker', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -o "$tmp/test-broker" '
                'native/container/tests/test-container-broker.cpp && "$tmp/test-broker"',
            ]),
            ('container-net-dhcp', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -o "$tmp/test-cnet" '
                'native/container/tests/test-container-net.cpp && "$tmp/test-cnet"',
            ]),
            ('container-wl-proxy', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -o "$tmp/test-wlproxy" '
                'native/container/tests/test-container-wl-proxy.cpp && "$tmp/test-wlproxy"',
            ]),
            ('container-mem-governor', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -o "$tmp/test-cmem" '
                'native/container/tests/test-container-mem.cpp && "$tmp/test-cmem"',
            ]),
            ('container-power-governor', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -o "$tmp/test-cpower" '
                'native/container/tests/test-container-power.cpp && "$tmp/test-cpower"',
            ]),
            ('container-guestd-protocol', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'gcc -std=c11 -O2 -Wall -Wextra -Werror -o "$tmp/saildroid-guestd" '
                'native/container/saildroid-guestd.c && '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -o "$tmp/test-guestd" '
                'native/container/tests/test-guestd-protocol.cpp && '
                '"$tmp/test-guestd" "$tmp/saildroid-guestd"',
            ]),
            ('container-sensors-bridge', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -o "$tmp/test-csensors" '
                'native/container/tests/test-container-sensors.cpp && "$tmp/test-csensors"',
            ]),
            ('container-ime-maliit', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -o "$tmp/test-cime" '
                'native/container/tests/test-container-ime.cpp && "$tmp/test-cime"',
            ]),
            ('container-fusion-bridge', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -o "$tmp/test-cfusion" '
                'native/container/tests/test-container-fusion.cpp && "$tmp/test-cfusion"',
            ]),
            ('container-multi-cards', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -pthread -o "$tmp/test-ccards" '
                'native/container/tests/test-container-cards.cpp && "$tmp/test-ccards"',
            ]),
            ('container-identity', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -o "$tmp/test-cid" '
                'native/container/tests/test-container-identity.cpp && "$tmp/test-cid"',
            ]),
            ('container-cutout', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'g++ -std=c++17 -O2 -Wall -Wextra -Werror -o "$tmp/test-ccutout" '
                'native/container/tests/test-container-cutout.cpp -lcrypto && "$tmp/test-ccutout"',
            ]),
            ('container-egl-gpu-norm', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'gcc -std=c11 -O2 -Wall -Wextra -Werror -o "$tmp/test-eglnorm" '
                'native/container/tests/test-egl-gpu-norm.c && "$tmp/test-eglnorm"',
            ]),
            ('container-gralloc-ycbcr', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'gcc -std=c11 -O2 -Wall -Wextra -Werror -o "$tmp/test-gralloc" '
                'native/container/tests/test-gralloc-dmaheap.c && "$tmp/test-gralloc"',
            ]),
            ('fs-sandbox-policy', fs_sandbox_cmd),
            ('codec-reliability', [sys.executable, 'native/media/codec-host/tests/check-codec-reliability.py']),
            ('mediacodec-contract', [sys.executable, 'native/media/codec-host/tests/check-mediacodec-contract.py']),
            ('mediadrm-contract', [sys.executable, 'native/media/codec-host/tests/check-mediadrm.py']),
            ('zygote-fork-isolation', [sys.executable, 'native/host/tests/check-zygote-fork-isolation.py']),
            ('shared-dex-crc', [sys.executable, 'native/compat/tests/check-shared-dex-crc.py']),
            ('app-aot-cache', [sys.executable, 'scripts/perf/test-app-aot-cache-vm.py']),
            ('aarch64-contracts', [sys.executable, 'tools/test-aarch64-contracts.py']),
            ('host-manager-dbus', ['bash', 'native/host/tests/run-vm.sh']),
            ('gpu-graveyard-unit', [
                'bash', '-lc',
                'set -euo pipefail; tmp=$(mktemp -d); trap "rm -rf $tmp" EXIT; '
                'gcc -O2 -Wall -Wextra -Werror -o "$tmp/gpu-graveyard" '
                'native/window/sdgpu-graveyard.c native/window/tests/gpu-graveyard.c && '
                '"$tmp/gpu-graveyard"',
            ]),
            ('pulseaudio-live', pa_cmd),
            ('wayland-headless', wl_cmd),
            ('wayland-embed-proxy', [sys.executable, 'native/window/tests/test-wl-proxy.py']),
            ('audio-output-registration', [sys.executable, 'scripts/api28/tests/check-audio-output-registration.py', '--jni-include', str(jni_include)]),
            ('audio-sink-metadata', [sys.executable, 'scripts/api28/tests/check-audio-sink-metadata.py', '--jni-include', str(jni_include)]),
            ('basedex-inmemory-ctor', [sys.executable, 'scripts/api28/tests/check-basedex-inmemory-ctor.py', '--framework', str(framework)]),
            ('framework-icu63-coherency', [sys.executable, 'scripts/api28/tests/check-framework-icu63-coherency.py', '--inputs', str(inputs)]),
            ('component-identity', [sys.executable, 'scripts/api28/tests/check-component-identity.py', '--jni-include', str(jni_include)]),
        ]:
            run_step(label, cmd, env=env)
            passed += 1

        fakeroot = shutil.which('fakeroot')
        if os.geteuid() == 0 or fakeroot:
            prefix = [] if os.geteuid() == 0 else [fakeroot]
            for label, cmd in [
                ('binder-setup', [*prefix, sys.executable, 'scripts/packaging/test-binder-setup.py']),
                ('product-properties', [*prefix, sys.executable, 'native/compat/tests/check-product-properties.py']),
                ('host-timezone', [
                    *prefix, sys.executable, 'native/compat/tests/check-host-timezone.py',
                    '--framework', str(framework), '--jni-include', str(jni_include),
                ]),
            ]:
                run_step(label, cmd, env=env)
                passed += 1
            if os.geteuid() == 0:
                run_step('setup-vm', [sys.executable, 'scripts/packaging/test-setup-vm.py', '--output', str(work / 'setup-vm')], env=env)
                passed += 1
        else:
            print('==> [packaging-root-fixtures] SKIP (requires root or fakeroot)', flush=True)

        for test_name in (
            'test-process-startup.py',
            'test-activity-clear-top.py',
            'test-document-picker-render.py',
            'test-explicit-broadcast-dispatch.py',
            'test-popup-touch-target.py',
        ):
            run_step(f'runtime-{test_name}', [sys.executable, f'scripts/runtime/tests/{test_name}'], env=env)
            passed += 1

        device_tests_with_classes = {
            'check-activity-task-id.py',
            'check-audio-speakerphone.py',
            'check-clipboard.py',
            'check-connectivity-callbacks.py',
            'check-connectivity-snapshot.py',
            'check-coolapk-compat-and-exec.py',
            'check-cover-snapshot.py',
            'check-fingerprint-bridge.py',
            'check-gms-policy.py',
            'check-status-bar.py',
            'check-storage-volumes.py',
            'check-foreign-broadcast.py',
            'check-running-app-processes.py',
            'check-full-stack-audit-regressions.py',
            'check-hardware-bridges.py',
            'check-ime-insets-pan.py',
            'check-input-method-finish.py',
            'check-keep-screen-on.py',
            'check-keystore-contracts.py',
            'check-manager-progress-and-lifecycle.py',
            'check-package-safe-mode.py',
            'check-text-services.py',
            'check-track-b-contracts.py',
            'check-wake-locks.py',
        }
        device_tests_framework_only = {
            'check-app-widgets.py',
            'check-cross-app-intent.py',
            'check-mediastore-security.py',
            'check-mediastore-write.py',
            'check-notification-channel-arguments.py',
            'check-notification-delivery.py',
            'check-runtime-permissions.py',
            'check-window-haptics.py',
        }
        for script in sorted((REPO / 'scripts/device/tests').glob('check-*.py')):
            cmd = [sys.executable, str(script.relative_to(REPO))]
            if script.name in device_tests_with_classes:
                cmd.extend(['--framework', str(framework), '--classes', str(classes_dir)])
                if script.name == 'check-keystore-contracts.py' and native_out and (native_out / 'libsdkeystore.so').is_file():
                    cmd.extend(['--keystore-so', str(native_out / 'libsdkeystore.so')])
                if script.name == 'check-fingerprint-bridge.py' and native_out and (native_out / 'libsdhostapi.so').is_file():
                    cmd.extend(['--hostapi-so', str(native_out / 'libsdhostapi.so')])
            elif script.name in device_tests_framework_only:
                cmd.extend(['--framework', str(framework)])
            run_step(f'device-{script.name}', cmd, env=env)
            passed += 1

        run_step(
            'rpm-lifecycle-and-whitelist',
            [sys.executable, 'scripts/packaging/test-rpm-lifecycle-and-whitelist.py'],
            env=env,
        )
        passed += 1

        print('==> [packaging-syntax-and-scripts]', flush=True)
        for pkg_py in sorted((REPO / 'scripts/packaging').glob('*.py')):
            py_compile.compile(str(pkg_py), doraise=True)
        subprocess.run([
            sys.executable, '-c',
            'import importlib.util; '
            's=importlib.util.spec_from_file_location("m","scripts/packaging/saildroid-setup.py"); '
            'm=importlib.util.module_from_spec(s); s.loader.exec_module(m); '
            'scripts=m.rpm_install_scripts("api28-check"); '
            'assert "preinstall" in scripts and "posttrans" in scripts',
        ], cwd=REPO, check=True)
        print('    PASS', flush=True)
        passed += 1

    total_s = time.monotonic() - started_all
    print(f'\nSAILDROID_TESTS=PASS|suites={passed}|elapsed_s={total_s:.2f}', flush=True)


if __name__ == '__main__':
    main()
