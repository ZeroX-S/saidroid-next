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
import struct
import subprocess
import tempfile
import zipfile


def _verify_arsc_uncompressed_and_aligned(apk_path: Path) -> int:
    with zipfile.ZipFile(apk_path, 'r') as zf:
        info = zf.getinfo('resources.arsc')
        assert info.compress_type == zipfile.ZIP_STORED, (
            f'resources.arsc must be ZIP_STORED (got {info.compress_type})'
        )
        with apk_path.open('rb') as fp:
            fp.seek(info.header_offset)
            lh = fp.read(30)
            _, _, _, comp, _, _, _, _, _, fn_len, ex_len = struct.unpack('<IHHHHHIIIHH', lh)
            assert comp == 0, f'resources.arsc local header compress_type={comp}'
            data_offset = info.header_offset + 30 + fn_len + ex_len
    assert (data_offset % 4) == 0, (
        f'resources.arsc must be 4-byte aligned (offset={data_offset}, mod4={data_offset % 4}); '
        'unaligned static RRO breaks Android 13 PackageParser2 containsAllocatedTable() for targetSdk>=30 APKs!'
    )
    return data_offset


def _zipalign_4_fallback(src_apk: Path, dst_apk: Path) -> None:
    """Pure-Python 4-byte zipalign for STORED entries (preserves JAR v1 signatures)."""
    with zipfile.ZipFile(src_apk, 'r') as zin, zipfile.ZipFile(dst_apk, 'w') as zout:
        for item in zin.infolist():
            data = zin.read(item.filename)
            zi = zipfile.ZipInfo(item.filename, date_time=item.date_time)
            zi.compress_type = item.compress_type
            zi.external_attr = item.external_attr
            zi.comment = item.comment
            zi.extra = b''
            if item.compress_type == zipfile.ZIP_STORED:
                # Predict local header end: current file offset + 30 + len(name)
                cur = zout.fp.tell()
                base = cur + 30 + len(item.filename.encode('utf-8'))
                pad = (4 - (base % 4)) % 4
                if pad:
                    zi.extra = b'\x00' * pad
            zout.writestr(zi, data, compress_type=item.compress_type)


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

        # Align STORED resources.arsc on a 4-byte boundary AFTER jarsigner (v1 JAR
        # signing preserves alignment cleanly; unaligned static RRO causes Android 13
        # AssetManager.containsAllocatedTable() to reject all targetSdk>=30 APK installs!).
        aligned = tmp / 'aligned.apk'
        if shutil.which('zipalign'):
            subprocess.run(['zipalign', '-p', '-f', '4', str(apk), str(aligned)], check=True)
        else:
            _zipalign_4_fallback(apk, aligned)

        data_off = _verify_arsc_uncompressed_and_aligned(aligned)

        a.output.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(aligned, a.output)
        a.output.chmod(0o644)
        print(
            f'SAILDROID_NONAV_RRO=BUILT|path={a.output}|bytes={a.output.stat().st_size}'
            f'|arsc_off={data_off}|mod4={data_off % 4}'
        )


if __name__ == '__main__':
    main()
