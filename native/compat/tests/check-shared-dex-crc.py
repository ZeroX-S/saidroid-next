#!/usr/bin/env python3
"""Check the shared DEX cache CRC-32 against zlib on every available code path."""
from pathlib import Path
import subprocess
import tempfile


def main():
    repository = Path(__file__).resolve().parents[3]
    source = repository / 'native/compat/tests/shared-dex-crc.c'
    with tempfile.TemporaryDirectory(prefix='saildroid-shared-dex-crc-') as temporary:
        executable = Path(temporary) / 'shared-dex-crc'
        subprocess.run(['gcc', '-O2', '-Wall', '-Werror', '-o', str(executable), str(source),
                        '-ldl', '-pthread', '-lz'], check=True)
        result = subprocess.run([str(executable)], check=True, capture_output=True, text=True)
        print(result.stdout, end='')
        assert 'SHARED_DEX_CRC=PASS' in result.stdout


if __name__ == '__main__':
    main()
