#!/usr/bin/env python3
"""Compile the application-private read-only package command."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('output', type=Path)
args = parser.parse_args()
out = args.output.resolve()
out.mkdir(parents=True)
source = Path(__file__).with_name('private-pm.cpp').resolve()
header = source.parents[1] / 'host/third_party/json.hpp'
binary = out / 'pm'
command = ['g++', '-std=c++17', '-O2', '-DNDEBUG', '-Wall', '-Wextra', '-Werror',
           '-fvisibility=hidden', '-fvisibility-inlines-hidden', '-Wl,-z,relro,-z,now',
           str(source), '-o', str(binary)]
subprocess.run(command, check=True)
binary.chmod(0o755)
elf = subprocess.check_output(['readelf', '-h', binary], text=True)
assert 'AArch64' in elf and 'ELF64' in elf

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

manifest = dict(schema='saildroid-private-pm-v1', architecture='AArch64',
                binary_sha256=sha(binary), source_sha256=sha(source),
                header_sha256=sha(header), command=command)
(out / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
print('PRIVATE_PM=compiled|architecture=AArch64')
