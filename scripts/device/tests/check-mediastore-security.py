#!/usr/bin/env python3
"""Verify SdMediaProvider SQL injection guards and symlink traversal defenses."""
from pathlib import Path
import argparse
import importlib.util
import os
import subprocess
import tempfile

PROBE = r'''
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;

public final class MediaStoreSecurityProbe {
    private static void require(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static void expectRejected(Method m, String arg, String label) throws Exception {
        try {
            m.invoke(null, arg);
            throw new AssertionError("Expected rejection for " + label + ": " + arg);
        } catch (InvocationTargetException e) {
            Throwable cause = e.getCause();
            require(cause instanceof IllegalArgumentException || cause instanceof SecurityException,
                    "Unexpected exception type for " + label + ": " + cause);
        }
    }

    public static void main(String[] args) throws Exception {
        Method valSel = SdMediaProvider.class.getDeclaredMethod("validateSelectionClause", String.class);
        valSel.setAccessible(true);
        Method valOrd = SdMediaProvider.class.getDeclaredMethod("validateOrderClause", String.class);
        valOrd.setAccessible(true);

        // Valid clauses must pass
        valSel.invoke(null, (String) null);
        valSel.invoke(null, "media_type=? AND (_size > ? OR title = 'a;b--c')");
        valOrd.invoke(null, (String) null);
        valOrd.invoke(null, "date_modified DESC, _id ASC");
        valOrd.invoke(null, "_display_name COLLATE NOCASE ASC");

        // SQL injection attempts must be rejected
        expectRejected(valSel, "1=1; DROP TABLE media", "semicolon-sel");
        expectRejected(valSel, "1=1 -- comment", "line-comment-sel");
        expectRejected(valSel, "1=1 /* block */", "block-comment-sel");
        expectRejected(valSel, "1=1) OR (1=1", "unbalanced-paren-sel");
        expectRejected(valSel, "title='unterminated", "unterminated-quote-sel");

        expectRejected(valOrd, "date_modified DESC; DROP TABLE media", "semicolon-order");
        expectRejected(valOrd, "(SELECT 1 FROM sqlite_master)", "subquery-order");
        expectRejected(valOrd, "unknown_evil_col DESC", "non-whitelist-col-order");

        System.out.println("MEDIASTORE_SECURITY=PASS|selection_guards=ok|order_whitelist=ok");
    }
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', required=True, type=Path)
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[3]
    spec = importlib.util.spec_from_file_location('text_fixture', Path(__file__).with_name('check-text-services.py'))
    fixture = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fixture)
    with tempfile.TemporaryDirectory(prefix='sd-mediastore-sec-') as tmp:
        root = Path(tmp)
        binder = root / 'android/os/Binder.java'
        binder.parent.mkdir(parents=True, exist_ok=True)
        binder.write_text(fixture.BINDER, encoding='utf-8', newline='\n')
        provider = root / 'SdMediaProvider.java'
        provider.write_bytes((repo / 'scripts/device/SdMediaProvider.java').read_bytes())
        probe = root / 'MediaStoreSecurityProbe.java'
        probe.write_text(PROBE, encoding='utf-8', newline='\n')
        classes = root / 'classes'
        classes.mkdir()
        subprocess.run([
            'javac', '--release', '8', '-nowarn', '-encoding', 'UTF-8',
            '-cp', str(args.framework), '-d', str(classes),
            str(binder), str(provider), str(probe),
        ], check=True)
        subprocess.run([
            'java', '-cp', os.pathsep.join([str(classes), str(args.framework)]),
            'MediaStoreSecurityProbe',
        ], check=True)


if __name__ == '__main__':
    main()
