#!/usr/bin/env python3
"""Exercise native AArch64 IFUNCs, including Android packed RELA and RELR."""
import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
CC = ['gcc', '-O2', '-Wall', '-Wextra', '-Werror']
DSO = [*CC, '-fPIC', '-shared', '-nostdlib', '-Wl,--hash-style=both,-z,relro,-z,now']
CONSUMER = """
typedef int (*function)(void);
extern int fixture_zero(void), fixture_caps(void);
/* Repeat references to exercise both symbol caching and queue growth. */
function const fixture_absolute[] = {
    fixture_zero, fixture_caps, fixture_zero, fixture_caps, fixture_zero,
    fixture_caps, fixture_zero, fixture_caps, fixture_zero, fixture_caps
};
function fixture_got(void) { return fixture_zero; }
int fixture_jump(void) { return fixture_caps(); }
"""


def readelf(path, option):
    return subprocess.check_output(['readelf', '-W', option, path], text=True,
                                   env=dict(os.environ, LC_ALL='C'))


def inspect(path):
    headers = readelf(path, '-l')
    relro = next(line.split() for line in headers.splitlines() if line.strip().startswith('GNU_RELRO'))
    start, size = int(relro[2], 16), int(relro[5], 16)
    sections = {}
    for line in readelf(path, '-r').splitlines():
        if line.startswith("Relocation section '"):
            section = line.split("'")[1]
        elif 'R_AARCH64_IRELATIVE' in line:
            offset, info, _, addend = line.split()
            assert int(info, 16) == 1032 and start <= int(offset, 16) <= start + size - 8
            sections.setdefault(section, {})[int(offset, 16)] = int(addend, 16)
    symbols = readelf(path, '--dyn-syms')
    slots = int(next(s.split()[1] for s in symbols.splitlines() if s.endswith(' fixture_slots')), 16)
    for i, name in enumerate(('fixture_zero', 'fixture_caps')):
        sym = next(s.split() for s in symbols.splitlines() if s.endswith(' ' + name))
        assert sym[3] == 'IFUNC' and sections['.rela.dyn'][slots + 8 * i] == int(sym[1], 16)
    assert len(sections['.rela.plt']) == 2, sections
    offsets = [hex(addr) for group in sections.values() for addr in group]
    print(f'IFUNC_ELF|relro={start:#x}..{start+size:#x}|irelative={sections}', flush=True)
    return [hex(slots), *offsets]


def sleb128(value):
    result = bytearray()
    while not -64 <= value < 64:
        result.append((value & 127) | 128)
        value >>= 7
    result.append(value & 127)
    return result


def pack_relocations(path):
    """GNU ld lacks Android packing. Re-encode the same three .rela.dyn
    entries in place, retaining real code, PLT, load addresses and RELRO."""
    data = bytearray(path.read_bytes())
    headers = [s.split() for s in readelf(path, '-l').splitlines()]
    dynamic = next(h for h in headers if h and h[0] == 'DYNAMIC')

    def file_offset(addr):
        for h in headers:
            if h and h[0] == 'LOAD':
                delta = addr - int(h[2], 16)
                if 0 <= delta < int(h[4], 16):
                    return int(h[1], 16) + delta
        raise ValueError(addr)

    tags = {}
    begin = int(dynamic[1], 16)
    end = begin + int(dynamic[4], 16)
    for pos in range(begin, end, 16):
        tag, value = struct.unpack_from('<QQ', data, pos)
        tags[tag] = (pos, value)
        if not tag:
            break
    addr = tags[7][1]  # DT_RELA
    offset = file_offset(addr)
    assert tags[8][1] == 3 * 24 and tags[9][1] == 24  # DT_RELASZ, DT_RELAENT
    entries = list(struct.iter_unpack('<QQq', data[offset:offset + 3 * 24]))
    pointer, kind, target = entries.pop(0)
    assert kind == 1027 and all(info == 1032 for _, info, _ in entries)
    # RELR uses the implicit addend stored in the relocated global.
    struct.pack_into('<Q', data, file_offset(pointer), target)
    struct.pack_into('<Q', data, offset, pointer)
    # One APS2 group, grouped by info with per-entry addend deltas.
    values = [len(entries), 0, len(entries), 1 | 8, 1032]
    prev_addr = prev_addend = 0
    for dest, _, addend in entries:
        values.extend([dest - prev_addr, addend - prev_addend])
        prev_addr, prev_addend = dest, addend
    packed = b'APS2' + b''.join(map(sleb128, values))
    assert len(packed) <= 3 * 24 - 8
    data[offset + 8:offset + 8 + len(packed)] = packed
    # Reuse the RELA tags and one spare dynamic tag for RELR and ANDROID_RELA.
    assert tags[0][0] + 32 <= end
    for old, new, value in [(7, 36, addr), (8, 35, 8), (9, 37, 8),
                            (0x6ffffff9, 0x60000011, addr + 8), (0, 0x60000012, len(packed))]:
        struct.pack_into('<QQ', data, tags[old][0], new, value)
    path.write_bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime-root', type=Path, required=True)
    parser.add_argument('--linker', type=Path, help='Test a fresh linker before staging')
    args = parser.parse_args()
    root = args.runtime_root.resolve()
    linker = (args.linker or root / 'lib/linker/libdl_bio.so.0').resolve()
    with tempfile.TemporaryDirectory(prefix='sd-ifunc-') as tmp:
        work = Path(tmp)
        env = dict(os.environ, LC_ALL='C', SAILDROID_STRICT_LINK='1',
                   LD_LIBRARY_PATH=f'{linker.parent}:{root}/lib',
                   BIONIC_LD_LIBRARY_PATH=tmp, BIONIC_TRANSLATION_CONFIG_DIR=str(root / 'linker-config'))
        subprocess.run([*CC, '-rdynamic', HERE / 'linker-ifunc-probe.c', '-ldl', '-o', 'probe'],
                       cwd=work, check=True)
        provider = work / 'provider.so'
        subprocess.run([*DSO, HERE / 'linker-ifunc.c', '-o', provider], check=True)
        offsets = inspect(provider)
        subprocess.run([*DSO, '-x', 'c', '-', '-L.', '-l:provider.so', '-o', 'consumer.so'],
                       input=CONSUMER, cwd=work, text=True, check=True)
        relocs = readelf(work / 'consumer.so', '-r')
        for kind in ('ABS64', 'GLOB_DAT', 'JUMP_SLOT'):
            assert re.search(rf'R_AARCH64_{kind}\s+\w+ fixture_', relocs), relocs
        for mode in ('rela', 'packed'):
            if mode == 'packed':
                pack_relocations(provider)
            subprocess.run(['./probe', linker, provider, *offsets], cwd=work, env=env, timeout=15, check=True)
            print(f'IFUNC_{mode.upper()}=PASS|text=rx|relro=ro|dlsym=2|named=ABS64,GLOB_DAT,JUMP_SLOT')


if __name__ == '__main__':
    main()
