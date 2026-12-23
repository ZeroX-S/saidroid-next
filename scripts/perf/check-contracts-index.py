#!/usr/bin/env python3
"""Contract governance gate (W5).

Verifies that every versioned cross-process contract in docs/contracts/*.md:
1. Declares valid metadata headers (Contract-ID, Version, Status, Owners, Tests).
2. References existing source owners and existing executable regression tests.
3. Binds every contract to at least one test suite registered in tools/run-tests.py.
"""
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
CONTRACTS_DIR = REPO / 'docs/contracts'
RUN_TESTS = (REPO / 'tools/run-tests.py').read_text(encoding='utf-8')

REQUIRED_CONTRACTS = {
    'sdwlproxy-v1.md',
    'host-manager-dbus-v1.md',
    'binder-broker-v1.md',
    'webview-bridge-v1.md',
    'ime-maliit-v1.md',
    'clipboard-v2.md',
}

FIELD_RE = re.compile(r'^- \*\*([A-Za-z0-9-]+)\*\*:\s*(.+)$', re.M)
CODE_SPAN_RE = re.compile(r'`([^`]+)`')


def main() -> int:
    if not CONTRACTS_DIR.is_dir():
        print('CONTRACTS_GATE=FAIL|missing docs/contracts', file=sys.stderr)
        return 1

    files = sorted(p for p in CONTRACTS_DIR.glob('*-v*.md') if p.is_file())
    found_names = {p.name for p in files}
    missing = sorted(REQUIRED_CONTRACTS - found_names)
    if missing:
        print(f'CONTRACTS_GATE=FAIL|missing_contracts={",".join(missing)}', file=sys.stderr)
        return 1

    checked_tests = 0
    for path in files:
        text = path.read_text(encoding='utf-8')
        fields = {m.group(1): m.group(2).strip() for m in FIELD_RE.finditer(text)}
        for req in ('Contract-ID', 'Version', 'Status', 'Owners', 'Tests'):
            if req not in fields:
                print(f'CONTRACTS_GATE=FAIL|file={path.name}|missing_field={req}', file=sys.stderr)
                return 1
        cid = CODE_SPAN_RE.findall(fields['Contract-ID'])
        if not cid or cid[0] != path.stem:
            print(f'CONTRACTS_GATE=FAIL|file={path.name}|id_mismatch={fields["Contract-ID"]}', file=sys.stderr)
            return 1

        owners = CODE_SPAN_RE.findall(fields['Owners'])
        if not owners:
            print(f'CONTRACTS_GATE=FAIL|file={path.name}|no_owners', file=sys.stderr)
            return 1
        for rel in owners:
            if not (REPO / rel).exists():
                print(f'CONTRACTS_GATE=FAIL|file={path.name}|missing_owner={rel}', file=sys.stderr)
                return 1

        tests = CODE_SPAN_RE.findall(fields['Tests'])
        if not tests:
            print(f'CONTRACTS_GATE=FAIL|file={path.name}|no_tests', file=sys.stderr)
            return 1
        registered = 0
        for rel in tests:
            tpath = REPO / rel
            if not tpath.is_file():
                print(f'CONTRACTS_GATE=FAIL|file={path.name}|missing_test={rel}', file=sys.stderr)
                return 1
            checked_tests += 1
            # Test is registered in run-tests.py either directly by path or via auto-discovered device/check-*.py
            if rel in RUN_TESTS or rel.startswith('scripts/device/tests/check-'):
                registered += 1
        if registered == 0:
            print(f'CONTRACTS_GATE=FAIL|file={path.name}|no_test_in_run_tests', file=sys.stderr)
            return 1

    print(f'CONTRACTS_GATE=PASS|contracts={len(files)}|bound_tests={checked_tests}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
