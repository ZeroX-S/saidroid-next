#!/usr/bin/env python3
"""Build-time only helper to compile & sign org.saildroid.ime (saildroid-ime.apk).

Never shipped in the runtime RPM. Uses javac + r8/D8 + aapt2 + jarsigner to
produce a tiny (~15 KB) zero-JNI Android InputMethodService APK that bridges
high-API Android containers directly to Sailfish OS native Maliit keyboard.
"""
from pathlib import Path
import argparse
import shutil
import subprocess
import tempfile
import zipfile


def main() -> None:
    repo = Path(__file__).resolve().parents[2]
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--inputs', type=Path, default=repo / 'build/inputs')
    p.add_argument('--signing-dir', type=Path, default=repo / 'build/signing')
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()

    inputs = a.inputs.resolve()
    fw = inputs / 'android-all-9-robolectric-4913185-2.jar'
    r8 = next(inputs.glob('r8-*.jar'))
    ime_dir = repo / 'android/ime'
    jks = a.signing_dir / 'manager.jks'
    pw = (a.signing_dir / 'password').read_text(encoding='utf-8').strip()

    with tempfile.TemporaryDirectory(prefix='sd-ime-apk-') as td:
        tmp = Path(td)
        stub_classes = tmp / 'stub_classes'
        stub_classes.mkdir()
        classes = tmp / 'classes'
        classes.mkdir()
        dex_dir = tmp / 'dex'
        dex_dir.mkdir()
        res_zip = tmp / 'res.zip'
        unsigned_apk = tmp / 'unsigned.apk'

        # 0. Compile Android 13 com.android.location.provider compile-only stubs (NOT packaged into DEX!)
        stub_srcs = sorted((ime_dir / 'stubs').rglob('*.java')) if (ime_dir / 'stubs').is_dir() else []
        cp_entries = [str(fw)]
        d8_libs = ['--lib', str(fw)]
        if stub_srcs:
            subprocess.run([
                'javac', '--release', '8',
                '-classpath', str(fw),
                '-d', str(stub_classes),
                *map(str, stub_srcs),
            ], check=True)
            cp_entries.append(str(stub_classes))
            d8_libs.extend(['--lib', str(stub_classes)])

        # 1. Compile pure-Java InputMethodService + Home + LocationProvider services
        java_srcs = sorted((ime_dir / 'src').rglob('*.java'))
        subprocess.run([
            'javac', '--release', '8',
            '-classpath', ':'.join(cp_entries),
            '-d', str(classes),
            *map(str, java_srcs),
        ], check=True)

        # 2. Convert ONLY app classes to DEX via D8 (runtime resolves com.android.location.provider.jar!)
        class_files = sorted(classes.rglob('*.class'))
        subprocess.run([
            'java', '-Xmx1g', '-cp', str(r8), 'com.android.tools.r8.D8',
            '--release', '--min-api', '28',
            *d8_libs,
            '--output', str(dex_dir),
            *map(str, class_files),
        ], check=True)

        # 3. Compile XML resources & link base APK via aapt2
        subprocess.run([
            'aapt2', 'compile', '--dir', str(ime_dir / 'res'), '-o', str(res_zip),
        ], check=True)
        subprocess.run([
            'aapt2', 'link',
            '-I', str(fw),
            '--manifest', str(ime_dir / 'AndroidManifest.xml'),
            '-o', str(unsigned_apk),
            str(res_zip),
        ], check=True)

        # 4. Pack classes.dex into APK
        with zipfile.ZipFile(unsigned_apk, 'a', compression=zipfile.ZIP_DEFLATED) as zf:
            zf.write(dex_dir / 'classes.dex', 'classes.dex')

        # 5. Sign with SailDroid signing key (JAR v1 SHA256withRSA, accepted natively on API 28-33)
        if jks.is_file():
            subprocess.run([
                'jarsigner',
                '-keystore', str(jks),
                '-storepass', pw,
                '-keypass', pw,
                '-sigalg', 'SHA256withRSA',
                '-digestalg', 'SHA-256',
                str(unsigned_apk),
                'saildroid',
            ], check=True, stdout=subprocess.DEVNULL)
        else:
            # Generate ephemeral dev key if signing dir absent in unit tests
            dev_jks = tmp / 'dev.jks'
            subprocess.run([
                'keytool', '-genkeypair', '-v',
                '-keystore', str(dev_jks), '-storepass', 'saildroid', '-keypass', 'saildroid',
                '-alias', 'ime', '-keyalg', 'RSA', '-keysize', '2048', '-validity', '3650',
                '-dname', 'CN=SailDroid IME,O=SailDroid',
            ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            subprocess.run([
                'jarsigner', '-keystore', str(dev_jks),
                '-storepass', 'saildroid', '-keypass', 'saildroid',
                '-sigalg', 'SHA256withRSA', '-digestalg', 'SHA-256',
                str(unsigned_apk), 'ime',
            ], check=True, stdout=subprocess.DEVNULL)

        a.output.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(unsigned_apk, a.output)
        a.output.chmod(0o644)
        print(f'SAILDROID_IME_APK=BUILT|path={a.output}|bytes={a.output.stat().st_size}')


if __name__ == '__main__':
    main()
