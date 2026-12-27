#!/usr/bin/env python3
"""Verify M2 writable SdMediaProvider security helpers, path containment, and write permission gating."""
import argparse
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile

PROBE = r'''
import android.content.ContentValues;
import android.content.Context;
import android.content.pm.PackageManager;
import android.net.Uri;
import java.io.File;
import java.lang.reflect.Method;

public class MediaStoreWriteProbe {
    static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Throwable {
        // Test static sanitization and extension helpers via reflection.
        Method sanitize = SdMediaProvider.class.getDeclaredMethod("sanitizeFileName", String.class, String.class);
        sanitize.setAccessible(true);
        Method extForMime = SdMediaProvider.class.getDeclaredMethod("extensionForMime", String.class, int.class);
        extForMime.setAccessible(true);

        String s1 = (String) sanitize.invoke(null, "../../etc/passwd", "jpg");
        require("passwd.jpg".equals(s1), "Path traversal was not stripped: " + s1);
        String s2 = (String) sanitize.invoke(null, "...hidden.png", "jpg");
        require("hidden.png".equals(s2), "Leading dots were not stripped: " + s2);
        String s3 = (String) sanitize.invoke(null, "vacation:2026*photo?.jpg", "jpg");
        require(!s3.contains(":") && !s3.contains("*") && !s3.contains("?") && s3.endsWith(".jpg"),
                "Unsafe characters remained: " + s3);
        String s4 = (String) sanitize.invoke(null, "   ", "png");
        require(s4.startsWith("IMG_") && s4.endsWith(".png"), "Blank filename fallback failed: " + s4);

        require("jpg".equals(extForMime.invoke(null, "image/jpeg", 1)), "jpeg ext failed");
        require("png".equals(extForMime.invoke(null, "image/png", 1)), "png ext failed");
        require("mp4".equals(extForMime.invoke(null, "video/mp4", 3)), "mp4 ext failed");

        // Verify WRITE_EXTERNAL_STORAGE enforcement throws SecurityException when denied.
        SdMediaProvider provider = new SdMediaProvider();
        java.lang.reflect.Field ctxField = android.content.ContentProvider.class.getDeclaredField("mContext");
        ctxField.setAccessible(true);
        ctxField.set(provider, new android.content.ContextWrapper(null) {
            @Override public void enforceCallingOrSelfPermission(String perm, String msg) {
                if ("android.permission.WRITE_EXTERNAL_STORAGE".equals(perm)) {
                    throw new SecurityException("denied: " + perm);
                }
            }
        });
        boolean deniedInsert = false;
        try {
            provider.insert(Uri.parse("content://media/external/images/media"), new ContentValues());
        } catch (SecurityException expected) {
            deniedInsert = expected.getMessage().contains("WRITE_EXTERNAL_STORAGE");
        }
        require(deniedInsert, "insert() did not enforce WRITE_EXTERNAL_STORAGE");

        boolean deniedUpdate = false;
        try {
            provider.update(Uri.parse("content://media/external/images/media/1"), new ContentValues(), null, null);
        } catch (SecurityException expected) {
            deniedUpdate = expected.getMessage().contains("WRITE_EXTERNAL_STORAGE");
        }
        require(deniedUpdate, "update() did not enforce WRITE_EXTERNAL_STORAGE");

        boolean deniedDelete = false;
        try {
            provider.delete(Uri.parse("content://media/external/images/media/1"), null, null);
        } catch (SecurityException expected) {
            deniedDelete = expected.getMessage().contains("WRITE_EXTERNAL_STORAGE");
        }
        require(deniedDelete, "delete() did not enforce WRITE_EXTERNAL_STORAGE");

        boolean deniedOpenWrite = false;
        try {
            provider.openFile(Uri.parse("content://media/external/images/media/1"), "rw");
        } catch (SecurityException expected) {
            deniedOpenWrite = expected.getMessage().contains("WRITE_EXTERNAL_STORAGE");
        }
        require(deniedOpenWrite, "openFile(rw) did not enforce WRITE_EXTERNAL_STORAGE");

        // Verify MediaStore.getVersion query (content://media/none/version) and call("get_version")
        android.database.Cursor verCur = provider.query(
                Uri.parse("content://media/none/version"), null, null, null, null);
        require(verCur != null && verCur.moveToFirst() && "800".equals(verCur.getString(0)),
                "Expected content://media/none/version -> 800");
        verCur.close();
        android.os.Bundle verBundle = provider.call("get_version", null, null);
        require(verBundle != null && "800".equals(verBundle.getString(android.content.Intent.EXTRA_TEXT)),
                "Expected call(get_version) -> EXTRA_TEXT=800");

        System.out.println("MEDIASTORE_WRITE=PASS|sanitize=ok|mime_ext=ok|write_permission_gates=4|version=800");
    }
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', required=True, type=Path)
    arguments = parser.parse_args()
    repo = Path(__file__).resolve().parents[3]
    spec = importlib.util.spec_from_file_location('text_fixture', Path(__file__).with_name('check-text-services.py'))
    fixture = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fixture)
    with tempfile.TemporaryDirectory(prefix='saildroid-mediastore-write-') as tmp:
        root = Path(tmp)
        binder = root / 'android/os/Binder.java'
        binder.parent.mkdir(parents=True, exist_ok=True)
        binder.write_text(fixture.BINDER, encoding='utf-8', newline='\n')
        provider = root / 'SdMediaProvider.java'
        provider.write_bytes((repo / 'scripts/device/SdMediaProvider.java').read_bytes())
        probe = root / 'MediaStoreWriteProbe.java'
        probe.write_text(PROBE, encoding='utf-8', newline='\n')
        classes = root / 'classes'
        classes.mkdir()
        subprocess.run([
            'javac', '--release', '8', '-nowarn', '-encoding', 'UTF-8',
            '-cp', str(arguments.framework), '-d', str(classes), str(binder), str(provider), str(probe),
        ], check=True)
        subprocess.run([
            'java', '-cp', os.pathsep.join([str(classes), str(arguments.framework)]),
            'MediaStoreWriteProbe',
        ], check=True)


if __name__ == '__main__':
    main()
