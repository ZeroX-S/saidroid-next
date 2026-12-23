#!/usr/bin/env python3
"""Build bionic_translation libraries from source and verify symbol closure & export parity."""
from pathlib import Path
import argparse
import hashlib
import json
import shutil
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[2]
BT_SOURCE = REPO / 'third_party/bionic_translation'


def defined_exports(elf: Path) -> set[str]:
    out = subprocess.check_output(['nm', '-D', '--defined-only', str(elf)], text=True)
    symbols: set[str] = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            symbols.add(parts[-1].split('@', 1)[0])
    return symbols


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def build_bionic_translation(out_dir: Path, verify_ref: Path | None = None) -> dict:
    out_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='sd-bionic-build-') as tmp:
        build_dir = Path(tmp) / 'meson-build'
        subprocess.run([
            'meson', 'setup', '-Doptimization=2', '-Ddebug=false',
            '-Dc_args=-U_FORTIFY_SOURCE',
            # Copies live in lib/ and in one-level linker/private subdirectories.
            # The loader also opens translated libc by SONAME at runtime.
            '-Dc_link_args=-Wl,--hash-style=both,-rpath,$ORIGIN:$ORIGIN/..',
            '-Dcpp_link_args=-Wl,--hash-style=both,-rpath,$ORIGIN:$ORIGIN/..',
            str(build_dir), str(BT_SOURCE),
        ], check=True)
        subprocess.run([
            'ninja', '-C', str(build_dir),
            'libdl_bio.so.0.0.1', 'libc_bio.so.0', 'libpthread_bio.so.0', 'libstdc++_bio.so.0',
        ], check=True)

        targets = {
            'libdl_bio.so.0': build_dir / 'libdl_bio.so.0.0.1',
            'libc_bio.so.0': build_dir / 'libc_bio.so.0',
            'libpthread_bio.so.0': build_dir / 'libpthread_bio.so.0',
            'libstdc++_bio.so.0': build_dir / 'libstdc++_bio.so.0',
        }
        files_meta = {}
        for dst_name, src_path in targets.items():
            dst = out_dir / dst_name
            shutil.copy2(src_path, dst)
            hdr = subprocess.check_output(['readelf', '-h', str(dst)], text=True)
            assert 'ELF64' in hdr, hdr
            files_meta[dst_name] = {
                'bytes': dst.stat().st_size,
                'sha256': sha256_file(dst),
                'exports': len(defined_exports(dst)),
            }

    # A global search path would conceal broken transitive dependencies.
    ld_env = {'PATH': '/usr/bin:/bin'}
    for name in targets:
        ldd_out = subprocess.check_output(['ldd', '-r', str(out_dir / name)], env=ld_env, stderr=subprocess.STDOUT, text=True)
        if 'undefined symbol:' in ldd_out or 'not found' in ldd_out:
            raise SystemExit(f'ERROR: Symbol closure check failed for {name}:\n{ldd_out}')

    # Verify required new/ported symbols and absence of broken TracerPid override.
    libc_exports = defined_exports(out_dir / 'libc_bio.so.0')
    for sym in (
        '__system_property_find_nth',
        'bionic___system_property_find_nth',
        'bionic_fputs',
        'bionic_fprintf',
        'bionic_vfprintf',
        'bionic_fgets',
        'bionic_fread',
        'bionic_fscanf',
        'bionic_fwprintf',
        'bionic_fseeko',
        'bionic_ftello',
        'bionic___fgets_chk',
        'bionic___fread_chk',
        'bionic___fwrite_chk',
        'bionic_getnameinfo',
    ):
        assert sym in libc_exports, f'Missing {sym} in libc_bio.so.0'
    assert b'TracerPid:' not in (out_dir / 'libc_bio.so.0').read_bytes(), 'Broken TracerPid override still present in libc_bio.so.0'
    for forbidden in ('bionic___system_properties_init', '__system_properties_init'):
        assert forbidden not in libc_exports, (
            f'Forbidden libhybris-colliding symbol {forbidden} exported by libc_bio.so.0'
        )

    libdl_exports = defined_exports(out_dir / 'libdl_bio.so.0')
    for sym in ('bionic_dl_iterate_phdr', 'sd_mixed_dl_iterate_phdr', 'bionic_cfi_check', 'rtld_db_dlactivity'):
        assert sym in libdl_exports, f'Missing {sym} in libdl_bio.so.0'

    pthread_exports = defined_exports(out_dir / 'libpthread_bio.so.0')
    for sym in ('bionic_pthread_self', 'bionic_pthread_create', 'bionic_pthread_attr_setstack'):
        assert sym in pthread_exports, f'Missing {sym} in libpthread_bio.so.0'

    parity = {}
    if verify_ref and verify_ref.is_dir():
        for name in ('libc_bio.so.0', 'libdl_bio.so.0', 'libpthread_bio.so.0'):
            ref_file = verify_ref / name
            if not ref_file.is_file():
                continue
            ref_syms = defined_exports(ref_file)
            if name == 'libc_bio.so.0':
                ref_syms -= {'bionic___system_properties_init', '__system_properties_init'}
            new_syms = defined_exports(out_dir / name)
            missing = sorted(ref_syms - new_syms)
            if missing:
                raise SystemExit(f'ERROR: Rebuilt {name} is missing deployed exports: {missing}')
            parity[name] = {
                'deployed_exports': len(ref_syms),
                'rebuilt_exports': len(new_syms),
                'added_exports': sorted(new_syms - ref_syms),
            }

    manifest = {
        'schema': 'saildroid-bionic-translation-build-v1',
        'files': files_meta,
        'sources': {name: sha256_file(BT_SOURCE / name) for name in
                    ('libc/props.c', 'libc/libc.c', 'linker/linker.c', 'linker/dlfcn.c', 'meson.build')},
        'parity': parity,
    }
    (out_dir / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    return manifest


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--verify-exports', type=Path)
    args = parser.parse_args()
    manifest = build_bionic_translation(args.output.resolve(), args.verify_exports.resolve() if args.verify_exports else None)
    print('SAILDROID_BIONIC_BUILD=PASS|files=' + ','.join(sorted(manifest['files'])))


if __name__ == '__main__':
    main()
