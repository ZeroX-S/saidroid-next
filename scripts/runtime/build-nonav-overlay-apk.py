#!/usr/bin/env python3
"""Build-time only helper to compile & sign org.saildroid.overlay.nonav.

Never shipped in the runtime RPM. Produces a tiny (~4 KB) static Android RRO
APK mounted read-only into /system/product/overlay/ inside high-API containers
so DisplayPolicy disables the bottom navigation bar from boot without setting
qemu.hw.mainkeys.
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
    rro_dir = repo / 'android/overlay-nonav'
    jks = a.signing_dir / 'manager.jks'
    pw = (a.signing_dir / 'password').read_text(encoding='utf-8').strip()

    with tempfile.TemporaryDirectory(prefix='sd-nonav-rro-') as td:
        tmp = Path(td)
        res_zip = tmp / 'res.zip'
        apk = tmp / 'unsigned.apk'

        subprocess.run([
            'aapt2', 'compile', '--dir', str(rro_dir / 'res'), '-o', str(res_zip),
        ], check=True)
        subprocess.run([
            'aapt2', 'link',
            '-I', str(fw),
            '--manifest', str(rro_dir / 'AndroidManifest.xml'),
            '--no-resource-removal',
            '-o', str(apk),
            str(res_zip),
        ], check=True)

        if jks.is_file():
            subprocess.run([
                'jarsigner',
                '-keystore', str(jks),
                '-storepass', pw,
                '-keypass', pw,
                '-sigalg', 'SHA256withRSA',
                '-digestalg', 'SHA-256',
                str(apk),
                'saildroid',
            ], check=True, stdout=subprocess.DEVNULL)
        else:
            dev_jks = tmp / 'dev.jks'
            subprocess.run([
                'keytool', '-genkeypair', '-v',
                '-keystore', str(dev_jks), '-storepass', 'saildroid', '-keypass', 'saildroid',
                '-alias', 'rro', '-keyalg', 'RSA', '-keysize', '2048', '-validity', '3650',
                '-dname', 'CN=SailDroid Overlay,O=SailDroid',
            ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            subprocess.run([
                'jarsigner', '-keystore', str(dev_jks),
                '-storepass', 'saildroid', '-keypass', 'saildroid',
                '-sigalg', 'SHA256withRSA', '-digestalg', 'SHA-256',
                str(apk), 'rro',
            ], check=True, stdout=subprocess.DEVNULL)

        # Sanity-check resources.arsc is stored uncompressed for idmap2 fast load
        with zipfile.ZipFile(apk, 'r') as zf:
            info = zf.getinfo('resources.arsc')
            assert info.compress_type == zipfile.ZIP_STORED, (
                f'resources.arsc must be ZIP_STORED (got {info.compress_type})'
            )

        a.output.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(apk, a.output)
        a.output.chmod(0o644)
        print(f'SAILDROID_NONAV_RRO=BUILT|path={a.output}|bytes={a.output.stat().st_size}')


if __name__ == '__main__':
    main()
