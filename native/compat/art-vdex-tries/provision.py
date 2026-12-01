"""Offline-generate and root-provision a sparse ART VDEX no-handler index."""

import argparse
import hashlib
import json
import mmap
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import tempfile
import zlib


def u32(d, i):
    return struct.unpack_from('<I', d, i)[0]


def u16(d, i):
    return struct.unpack_from('<H', d, i)[0]


def leb(data, p, end):
    value = 0
    for shift in range(0, 35, 7):
        if p >= end:
            raise ValueError('Truncated ULEB128')
        byte = data[p]
        p += 1
        value |= (byte & 127) << shift
        if byte < 128 and value <= 0xffffffff:
            return value, p
    raise ValueError('Invalid ULEB128')


def methods(data, start, length, limit):
    defs, defs_off = struct.unpack_from('<II', data, start + 96)
    assert defs_off + defs * 32 <= length
    end = start + length
    seen = set()
    for i in range(defs):
        off = u32(data, start + defs_off + i * 32 + 24)
        if not off:
            continue
        p = start + off
        sizes = []
        for _ in range(4):
            size, p = leb(data, p, end)
            sizes.append(size)
        for _ in range(sizes[0] + sizes[1]):
            _, p = leb(data, p, end)
            _, p = leb(data, p, end)
        for count in sizes[2:]:
            index = 0
            for _ in range(count):
                diff, p = leb(data, p, end)
                index += diff
                _, p = leb(data, p, end)
                body, p = leb(data, p, end)
                assert index < limit and index not in seen
                seen.add(index)
                if body:
                    assert body % 4 == 0 and body + 16 <= length
                    yield index, body


def index_bytes(fd, selected, pages=None):
    """Return the SHA, file length and exact method/code-offset tuples."""
    with mmap.mmap(fd, 0, access=mmap.ACCESS_READ) as d:
        assert d[:12] == b'vdex021\0' + b'002\0'
        digest = hashlib.sha256(d).hexdigest()
        count = u32(d, 12)
        assert 0 < count <= 256
        section = 28 + 4 * count
        section_size = u32(d, section)
        pos = section + 12
        slots = []
        matched = set()
        for ordinal in range(count):
            start = pos + 4
            assert d[start:start+4] == b'dex\n' and u32(d, start+36) == 112
            assert u32(d, start+40) == 0x12345678
            length = u32(d, start+32)
            assert length >= 112 and start + length <= len(d)
            limit = u32(d, start+88)
            assert limit <= 65536
            entries = []
            for method, body in methods(d, start, length, limit):
                physical = start + body
                if selected is not None and physical not in selected:
                    continue
                if pages is not None and (physical + 6) // 4096 not in pages:
                    continue
                if u16(d, physical + 6) == 0:
                    entries.append([method, body])
                    matched.add(physical)
            if entries:
                slots.append(dict(start=start, length=length, method_ids=limit,
                                  checksum=u32(d, 28+ordinal*4),
                                  entries=sorted(entries)))
            pos = (start + length + 3) & ~3
        assert pos == section + 12 + section_size
        if selected is not None and matched != selected:
            raise ValueError('A selected offset is absent or actually has handlers')
        if not slots:
            raise ValueError('No verified zero-tries rows')
        return digest, len(d), slots


def new_index(args):
    selected = None if args.offsets is None else set(json.loads(args.offsets.read_text()))
    pages = None if args.pages is None else set(json.loads(args.pages.read_text()))
    if selected is not None:
        assert selected and all(type(o) is int and o > 0 for o in selected)
    if pages is not None:
        assert pages and all(type(p) is int and p >= 0 for p in pages)
    with args.vdex.open('rb') as source:
        digest, size, slots = index_bytes(source.fileno(), selected, pages)
    if args.sha256 is not None and digest != args.sha256:
        raise ValueError('VDEX SHA-256 mismatch')
    with args.output.open('x') as fd:
        json.dump(dict(schema=1, vdex_sha256=digest, size=size, slots=slots), fd,
                  separators=(',', ':'), sort_keys=True)
        fd.write('\n')
    print('SD_TRIES_INDEX='+json.dumps(dict(sha256=digest, dex_slots=len(slots),
          rows=sum(len(x['entries']) for x in slots))),flush=True)


def root_directory(path):
    for p in (path, *path.parents):
        st = p.lstat()
        if not stat.S_ISDIR(st.st_mode) or st.st_uid != 0 or st.st_mode & 0o022:
            raise ValueError('Untrusted directory: '+str(p))


def bind_bytes(index, identity, cache_path, flags):
    stamp = (identity.st_dev, identity.st_ino, identity.st_size,
             *divmod(identity.st_mtime_ns, 10**9), *divmod(identity.st_ctime_ns, 10**9))
    path = os.fsencode(cache_path)
    assert path.startswith(b'/') and len(path) <= 4096 and b'\0' not in path
    out = bytearray(b'SDTRI030')
    out.extend(struct.pack('<III7Q', 1, flags, len(index['slots']), *stamp))
    out.extend(bytes.fromhex(index['vdex_sha256']))
    out.extend(struct.pack('<I', len(path)))
    out.extend(path)
    for slot in index['slots']:
        out.extend(struct.pack('<5I', slot['start'], slot['length'],
                               slot['checksum'], slot['method_ids'], len(slot['entries'])))
        for row in slot['entries']:
            out.extend(struct.pack('<II', *row))
    out.extend(struct.pack('<I', zlib.crc32(out)))
    if len(out) > 512*1024:
        raise ValueError('Index exceeds the bounded binding format')
    return out


def publish(args):
    # Only a trusted installer may instantiate this binding. The cache alias may
    # later be replaced atomically. The ART mapping fd must still match the
    # freshly created backing inode under the root-only directory.
    if os.geteuid() != 0:
        raise PermissionError('Root provisioning is required')
    storage = Path('/home/.saildroid-vdex-tries')
    state = Path('/run/saildroid-vdex-tries')
    root_directory(storage.parent)
    root_directory(state.parent)
    existing = args.use_pinned
    if existing:
        root_directory(storage)
        root_directory(state)
    else:
        storage.mkdir(mode=0o755)
        state.mkdir(mode=0o755)
        storage.chmod(0o755)
        state.chmod(0o755)
    data = json.loads(args.index.read_text())
    assert data['schema'] == 1 and re.fullmatch('[a-f0-9]{64}', data['vdex_sha256'])
    path = storage/'backing.vdex'
    if not existing:
        fd = os.open(path, os.O_WRONLY | os.O_EXCL | os.O_CREAT | os.O_NOFOLLOW, 0o600)
        with args.vdex.open('rb') as source, os.fdopen(fd, 'wb') as dest:
            shutil.copyfileobj(source, dest)
            dest.flush()
            os.fsync(dest.fileno())
        path.chmod(0o444)
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        identity = os.fstat(fd)
        assert identity.st_uid == 0 and identity.st_mode & 0o222 == 0
        assert identity.st_size == data['size']
        # Check exact source bytes and every proposed row independently of the
        # JSON. Do this during provisioning, outside the launch window.
        offsets = {slot['start']+body for slot in data['slots'] for _,body in slot['entries']}
        digest, sz, computed = index_bytes(fd, offsets)
        if (digest,sz,computed) != (data['vdex_sha256'],data['size'],data['slots']):
            raise ValueError('Verified VDEX bytes do not match the proposed index')
        flags = int(args.enable) + 2*int(args.audit)
        blob = bind_bytes(data, identity, args.cache_path, flags)
    finally:
        os.close(fd)
    with tempfile.NamedTemporaryFile('wb',dir=state,prefix='.binding-',delete=False) as dst:
        temp = Path(dst.name)
        try:
            dst.write(blob)
            dst.flush()
            os.fsync(dst.fileno())
            os.fchmod(dst.fileno(),0o444)
            os.replace(temp,state/'binding.bin')
        finally:
            temp.unlink(missing_ok=True)
    print('SD_TRIES_PUBLISH='+json.dumps(dict(sha256=digest, flags=flags, dev=identity.st_dev,
          ino=identity.st_ino, rows=sum(len(s['entries']) for s in data['slots']))),flush=True)


def toggle(args):
    """Switch a root-sealed trial without reading or warming the VDEX."""
    if os.geteuid() != 0:
        raise PermissionError('Root provisioning is required')
    storage=Path('/home/.saildroid-vdex-tries')
    state=Path('/run/saildroid-vdex-tries')
    root_directory(storage)
    root_directory(state)
    target=state/'binding.bin'
    current=target.lstat()
    backing=(storage/'backing.vdex').lstat()
    for st in (current,backing):
        if not stat.S_ISREG(st.st_mode) or st.st_uid != 0 or st.st_mode & 0o222:
            raise ValueError('The verified binding is no longer read-only')
    blob=bytearray(target.read_bytes())
    stamp=(backing.st_dev,backing.st_ino,backing.st_size,
           *divmod(backing.st_mtime_ns,10**9),*divmod(backing.st_ctime_ns,10**9))
    if (len(blob)<108 or blob[:8]!=b'SDTRI030' or u32(blob,8)!=1 or
            struct.unpack_from('<7Q',blob,20)!=stamp or
            zlib.crc32(blob[:-4])!=u32(blob,len(blob)-4)):
        raise ValueError('Binding no longer matches the pinned backing')
    flags=int(args.enable)+2*int(args.audit)
    struct.pack_into('<I',blob,12,flags)
    struct.pack_into('<I',blob,len(blob)-4,zlib.crc32(blob[:-4]))
    with tempfile.NamedTemporaryFile('wb',dir=state,prefix='.binding-',delete=False) as dst:
        temp=Path(dst.name)
        try:
            dst.write(blob)
            dst.flush()
            os.fsync(dst.fileno())
            os.fchmod(dst.fileno(),0o444)
            os.replace(temp,target)
        finally:
            temp.unlink(missing_ok=True)
    print(f'SD_TRIES_TOGGLE=ready|flags={flags}|inode={backing.st_ino}',flush=True)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    sub=parser.add_subparsers(required=True)
    gen=sub.add_parser('index')
    gen.add_argument('vdex',type=Path)
    gen.add_argument('output',type=Path)
    selector=gen.add_mutually_exclusive_group()
    selector.add_argument('--offsets',type=Path)
    selector.add_argument('--pages',type=Path)
    gen.add_argument('--sha256')
    gen.set_defaults(run=new_index)
    install=sub.add_parser('publish')
    install.add_argument('vdex',type=Path)
    install.add_argument('index',type=Path)
    install.add_argument('cache_path',type=Path)
    install.add_argument('--enable',action='store_true')
    install.add_argument('--audit',action='store_true')
    install.add_argument('--use-pinned',action='store_true')
    install.set_defaults(run=publish)
    change=sub.add_parser('toggle')
    change.add_argument('--enable',action='store_true')
    change.add_argument('--audit',action='store_true')
    change.set_defaults(run=toggle)
    args=parser.parse_args()
    args.run(args)


if __name__=='__main__':
    main()
