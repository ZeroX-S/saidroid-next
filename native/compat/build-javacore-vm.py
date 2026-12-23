#!/usr/bin/env python3
"""Clean host libjavacore build against an API28 component and matching ICU 63 headers.

Requires the patched ART checkout, g++ 13, libcap/expat/zlib headers and the
common/unicode and i18n/unicode headers from Android's ICU 63.2. Use --include
for a private header root. No previous object directory or system ICU linkage.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

COMPAT = Path(__file__).resolve().parent
ART = COMPAT.parents[1] / 'third_party/art-standalone'
LUNI = Path('libcore/luni/src/main/native')
DALVIK = Path('libcore/dalvik/src/main/native')


def exports(lib):
    lines = subprocess.check_output(['nm', '-D', '--defined-only', '-P', lib], text=True)
    return {tuple(line.split()[:2]) for line in lines.splitlines()}


def dynamic(lib):
    lines = subprocess.check_output(['readelf', '-d', lib], text=True)
    return [line.split('(', 1)[1] for line in lines.splitlines()
            if any(f'({tag})' in line for tag in ('NEEDED', 'SONAME', 'RPATH', 'RUNPATH'))]


def build(lib, includes, work, output):
    # The shipping host JNI includes the splice and socket constant ports, the
    # fdsan owner contract and the private resolver. Apply only to this build.
    for folder in (DALVIK, LUNI):
        shutil.copytree(ART / folder, work / folder)
    for patch in ('libcore-linux-io-splice-v2', 'libcore-io-constants-v1', 'libcore-host-io'):
        subprocess.run(['git', 'apply', COMPAT / 'patches' / (patch + '.patch')],
                       cwd=work, check=True)

    flags = [
        'g++', '-std=gnu++23', '-O2', '-g', '-fPIC', '-fno-exceptions',
        '-fno-strict-aliasing', '-fstack-protector', '-fpermissive', '-DNDEBUG',
        '-U_FORTIFY_SOURCE', '-D_FORTIFY_SOURCE=0', '-DANDROID', '-D__STDC_FORMAT_MACROS',
        '-D__STDC_CONSTANT_MACROS', '-DU_USING_ICU_NAMESPACE=0',
        '-include', 'build/core/combo/include/arch/linux-any/AndroidConfig.h',
        '-Ilibcore/include', '-Ilibcore/ojluni/src/main/native', '-Iexternal/fdlibm',
        '-Ilibcore', '-Ilibnativehelper/include/nativehelper', '-Ilibbase/include',
        '-Ilibziparchive/include', '-isystem', 'system/core/include', '-isystem',
        'libnativehelper/include', '-I' + str(COMPAT), '-ffile-prefix-map=' + str(work) + '=.',
        f'-ffile-prefix-map={ART}=third_party/art-standalone',
        f'-ffile-prefix-map={COMPAT}=native/compat',
        *[f'-ffile-prefix-map={p.resolve()}=include' for p in includes],
        *['-I' + str(p.resolve()) for p in includes],
    ]

    def compile_one(source):
        obj = source.with_suffix('.o')
        subprocess.run([*flags, '-c', source, '-o', obj], cwd=ART, check=True)
        return obj

    sources = [src for folder in (DALVIK, LUNI) for src in sorted((work / folder).glob('*.cpp'))]
    with ThreadPoolExecutor(max_workers=min(4, os.cpu_count() or 1)) as pool:
        objects = list(pool.map(compile_one, sources))
    result = work / 'libjavacore.so'
    subprocess.run([
        'g++', '-shared', '-Wl,-soname,libjavacore.so', '-Wl,-z,noexecstack,-z,relro,-z,now',
        '-Wl,-rpath,${ORIGIN},--disable-new-dtags', '-Wl,-rpath-link=' + str(lib),
        '-L' + str(lib), *objects, '-llog', '-lnativehelper', '-lbase', '-lziparchive',
        '-ldl', '-lpthread', '-l:libexpat.so.1', '-lz', lib / 'libicuuc.so.63',
        lib / 'libicui18n.so.63', '-lrt', '-o', result,
    ], check=True)
    baseline = lib / result.name
    old, new = exports(baseline), exports(result)
    if old != new:
        raise SystemExit(f'Export mismatch: removed={old - new}, added={new - old}')
    if dynamic(result) != dynamic(baseline):
        raise SystemExit(f'ELF dependency or path mismatch: {dynamic(result)}')
    output.mkdir(parents=True, exist_ok=True)
    shutil.copy2(result, output / result.name)
    print(f'JAVACORE_BUILD=PASS|objects={len(objects)}|exports={len(old)}|dynamic=matched')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime-root', type=Path, required=True)
    parser.add_argument('--include', type=Path, action='append', default=[])
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    lib = args.runtime_root.resolve() / 'lib'
    if (args.output / 'libjavacore.so').resolve() == (lib / 'libjavacore.so').resolve():
        parser.error('Use a separate verification output directory')
    with tempfile.TemporaryDirectory(prefix='sd-javacore-') as tmp:
        build(lib, args.include, Path(tmp), args.output)


if __name__ == '__main__':
    main()
