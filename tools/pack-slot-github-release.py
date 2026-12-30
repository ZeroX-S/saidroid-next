#!/usr/bin/env python3
"""Package an Android 13 (api33) container slot directory into GitHub Release assets.

Produces:
  - One or more <1.85 GiB split `.tar.gz` parts (stays safely under GitHub's 2.0 GiB
    per-asset limit while streaming seamlessly into ContainerSlotInstaller)
  - `saildroid-slot-api33-manifest.json` (`saildroid-slot-release-v1`)
  - `SHA256SUMS`
"""
from pathlib import Path
import argparse
import gzip
import hashlib
import json
import os
import stat
import sys
import tarfile

MAX_PART_BYTES = 1850 * 1024 * 1024  # 1.85 GiB (< GitHub's 2.0 GiB single-asset cap)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


class SplitFileWriter:
    def __init__(self, out_dir: Path, base_name: str, max_part_bytes: int):
        self.out_dir = out_dir
        self.base_name = base_name
        self.max_part_bytes = max_part_bytes
        self.part_paths = []
        self._fp = None
        self._cur_bytes = 0

    def _open_next(self):
        if self._fp is not None:
            self._fp.close()
        idx = len(self.part_paths)
        p = self.out_dir / f'{self.base_name}.part{idx:02d}'
        self.part_paths.append(p)
        self._fp = p.open('wb')
        self._cur_bytes = 0

    def write(self, data: bytes) -> int:
        mv = memoryview(data)
        off = 0
        total = len(mv)
        while off < total:
            if self._fp is None or self._cur_bytes >= self.max_part_bytes:
                self._open_next()
            space = self.max_part_bytes - self._cur_bytes
            chunk = mv[off:off + space]
            self._fp.write(chunk)
            n = len(chunk)
            self._cur_bytes += n
            off += n
        return total

    def flush(self):
        if self._fp is not None:
            self._fp.flush()

    def close(self):
        if self._fp is not None:
            self._fp.close()
            self._fp = None


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--slot-dir', type=Path, required=True,
                   help='Source api33 slot directory containing slot.json, system.img, vendor.img')
    p.add_argument('--output-dir', type=Path, required=True,
                   help='Output directory for GitHub Release assets')
    p.add_argument('--repo', default='ZeroX-S/saidroid-next',
                   help='GitHub owner/repo hosting the release')
    p.add_argument('--tag', required=True,
                   help='GitHub Release tag name (e.g. v0.4.4-slot-api33)')
    p.add_argument('--compress-level', type=int, default=6)
    p.add_argument('--max-part-mb', type=int, default=1850)
    a = p.parse_args()

    src = a.slot_dir.resolve()
    slot_json = src / 'slot.json'
    if not slot_json.is_file():
        raise SystemExit(f'Missing slot.json in {src}')
    meta = json.loads(slot_json.read_text(encoding='utf-8'))
    if meta.get('slot_id') != 'api33' or meta.get('api') != 33:
        raise SystemExit(f'Expected api33 slot.json, got: {meta}')
    if not (src / 'system.img').is_file() and not (src / 'rootfs').is_dir():
        raise SystemExit(f'Missing system.img / rootfs in {src}')

    version = str(meta.get('version') or meta.get('release_id') or '13.3-4')
    safe_ver = ''.join(c if (c.isalnum() or c in '._-') else '-' for c in version)
    base_archive = f'saildroid-slot-api33-{safe_ver}-aarch64.tar.gz'

    out = a.output_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)

    entries = sorted(p for p in src.rglob('*') if p.is_file())
    unpacked_bytes = sum(p.stat().st_size for p in entries)

    splitter = SplitFileWriter(out, base_archive, a.max_part_mb * 1024 * 1024)
    with gzip.GzipFile(filename='', mode='wb', fileobj=splitter,
                       compresslevel=a.compress_level, mtime=0) as gz:
        with tarfile.open(mode='w|', fileobj=gz, format=tarfile.PAX_FORMAT) as tf:
            for fpath in entries:
                rel = fpath.relative_to(src).as_posix()
                st = fpath.stat()
                ti = tarfile.TarInfo(name='api33/' + rel)
                ti.size = st.st_size
                ti.mtime = 1700000000
                ti.uid = 0
                ti.gid = 0
                ti.uname = 'root'
                ti.gname = 'root'
                is_exec = bool(stat.S_IMODE(st.st_mode) & 0o111) or rel.endswith('.so')
                ti.mode = 0o755 if is_exec else 0o644
                with fpath.open('rb') as fp:
                    tf.addfile(ti, fp)
    splitter.close()

    part_paths = splitter.part_paths
    if len(part_paths) == 1:
        single = out / base_archive
        if single.exists():
            single.unlink()
        part_paths[0].rename(single)
        part_paths = [single]

    dl_base = f'https://github.com/{a.repo}/releases/download/{a.tag}'
    parts_meta = []
    sums_lines = []
    for pp in part_paths:
        digest = sha256_file(pp)
        sz = pp.stat().st_size
        parts_meta.append({
            'name': pp.name,
            'url': f'{dl_base}/{pp.name}',
            'size': sz,
            'sha256': digest,
        })
        sums_lines.append(f'{digest}  {pp.name}')

    manifest = {
        'schema': 'saildroid-slot-release-v1',
        'slot_id': 'api33',
        'api': 33,
        'android_version': '13',
        'version': version,
        'arch': 'aarch64',
        'repo': a.repo,
        'release_tag': a.tag,
        'archive_format': 'tar.gz',
        'unpacked_size_bytes': unpacked_bytes,
        'parts': parts_meta,
    }
    manifest_path = out / 'saildroid-slot-api33-manifest.json'
    manifest_path.write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    sums_lines.append(f'{sha256_file(manifest_path)}  {manifest_path.name}')
    (out / 'SHA256SUMS.slot-api33').write_text('\n'.join(sums_lines) + '\n', encoding='utf-8')

    print(json.dumps({
        'ok': True,
        'manifest': str(manifest_path),
        'parts': [p['name'] for p in parts_meta],
        'total_download_mb': round(sum(p['size'] for p in parts_meta) / (1024 * 1024), 1),
        'unpacked_mb': round(unpacked_bytes / (1024 * 1024), 1),
    }, indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
