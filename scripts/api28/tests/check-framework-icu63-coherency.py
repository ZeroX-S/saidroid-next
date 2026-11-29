#!/usr/bin/env python3
"""Verify API 28 framework-source keeps android/icu/* coherently on ICU 63."""
import argparse
import gzip
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile


REPO = Path(__file__).resolve().parents[3]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--inputs', type=Path, required=True)
    args = parser.parse_args()

    api28 = args.inputs / 'android-all-9-robolectric-4913185-2.jar'
    core_deps = args.inputs / 'android-all-10-robolectric-5803371.jar'
    assert api28.is_file(), f'missing {api28}'
    assert core_deps.is_file(), f'missing {core_deps}'

    with tempfile.TemporaryDirectory(prefix='sd-icu63-coherency-') as tmp:
        out_jar = Path(tmp) / 'framework-source.jar'
        subprocess.run([
            sys.executable,
            str(REPO / 'scripts/api28/build-framework-source.py'),
            '--api28', str(api28),
            '--core-deps', str(core_deps),
            '--output', str(out_jar),
        ], check=True)
        manifest = json.loads(out_jar.with_suffix('.json').read_text(encoding='utf-8'))
        assert manifest['icu_replaced_count'] > 100, manifest['icu_replaced_count']
        assert manifest['icu_dropped_count'] > 0, manifest['icu_dropped_count']

        with zipfile.ZipFile(core_deps, 'r') as cd, zipfile.ZipFile(out_jar, 'r') as out:
            names = set(out.namelist())
            fn_name = 'android/icu/number/FormattedNumber.class'
            assert fn_name in names
            fn_bytes = out.read(fn_name)
            assert fn_bytes == cd.read(fn_name), 'FormattedNumber was not taken from ICU 63 core-deps'
            assert b'nextFieldPosition' in fn_bytes, 'FormattedNumber missing ICU 63 nextFieldPosition'
            assert 'android/icu/number/Grouper.class' not in names, 'Stale ICU 60-only class remained'

            pub_icu = set()
            for line in gzip.open(REPO / 'scripts/api28/sdk28-public-members.txt.gz', 'rt', encoding='utf-8'):
                if line.startswith('Landroid/icu/'):
                    pub_icu.add(line.split(';', 1)[0][1:] + '.class')
            missing_pub = sorted(pub_icu - names)
            assert not missing_pub, f'Missing API 28 public ICU classes: {missing_pub[:10]}'

    print(
        f"FRAMEWORK_ICU63_COHERENCY=PASS|icu_replaced={manifest['icu_replaced_count']}"
        f"|icu_dropped={manifest['icu_dropped_count']}|pub_icu={len(pub_icu)}"
    )


if __name__ == '__main__':
    main()
