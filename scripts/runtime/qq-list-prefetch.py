#!/usr/bin/env python3
"""Enable or disable QQ list-idle prefetch for subsequent QQ launches."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import pwd
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('on', 'off', 'status'))
    mode = parser.parse_args().mode
    if os.getuid() == 0:
        account = pwd.getpwnam('defaultuser')
        os.initgroups(account.pw_name, account.pw_gid)
        os.setgid(account.pw_gid)
        os.setuid(account.pw_uid)
    app = Path('/home/art/apps/com.tencent.mobileqq')
    record = json.loads((app / 'record.json').read_text())
    files = Path(record['data']) / 'files'
    if files.resolve() != app / 'data/files':
        raise ValueError('Unexpected QQ data path')
    flag = files / 'saildroid-qq-list-prefetch.enabled'
    if mode == 'off':
        flag.unlink(missing_ok=True)
        print('off')
        return
    apk = Path(record['apk'])
    if apk != apk.resolve(strict=True) or app / 'versions' not in apk.parents:
        raise ValueError('Unexpected QQ APK location')
    oat = apk.parent / 'oat/arm64'
    cache = json.loads((oat / 'saidroid-cache-manifest.json').read_text())
    current = cache['files']['base.vdex']['sha256']
    if mode == 'status':
        print('on' if flag.is_file() and flag.read_text().strip() == current else 'off')
        return
    profile = json.loads((Path(__file__).resolve().parents[1] / 'share/qq-list-prefetch.json').read_text())
    identity = cache['identity']
    if (identity['apk_sha256'] != profile['apk_sha256'] or record['apkSha256'] != profile['apk_sha256']
            or identity['dex_location'] != str(apk) or identity['package'] != app.name):
        raise ValueError('No matching QQ profile')
    digest = hashlib.sha256()
    with (oat / 'base.vdex').open('rb') as stream:
        if os.fstat(stream.fileno()).st_size != profile['vdex_size']:
            raise ValueError('Unsupported VDEX layout')
        for position in profile['offsets']:
            stream.seek(position)
            digest.update(stream.read(profile['page_size']))
    if digest.hexdigest() != profile['pages_sha256']:
        raise ValueError('Recorded VDEX pages differ from the profile')
    files.mkdir(exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=files, mode='w', delete=False) as tmp:
        try:
            tmp.write(current + '\n')
            tmp.flush()
            os.fsync(tmp.fileno())
            os.replace(tmp.name, flag)
        finally:
            Path(tmp.name).unlink(missing_ok=True)
    print('on')


if __name__ == '__main__':
    main()
