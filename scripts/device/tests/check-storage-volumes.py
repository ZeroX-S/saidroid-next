#!/usr/bin/env python3
"""Run the API 28 canonical storage lookup with the real guest Binder provider."""
import argparse
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

PROBE = r'''
import android.os.storage.*;
import java.io.File;
import java.lang.reflect.Method;

public class StorageProbe {
    static Object state(IStorageManager service, String path) throws Throwable {
        Method method = StorageManager.class.getDeclaredMethod("getVolumeState", String.class);
        return java.lang.reflect.Proxy.getInvocationHandler(service).invoke(service, method, new Object[]{path});
    }
    public static void main(String[] args) throws Throwable {
        IStorageManager service = IStorageManager.Stub.asInterface(SdStorageManager.binder());
        StorageVolume[] volumes = service.getVolumeList(10000, "fixture", 0);
        VolumeInfo[] info = service.getVolumes(0);
        File primary = new File(System.getenv("EXTERNAL_STORAGE"));
        assert volumes.length == 1 && info.length == 1;
        assert primary.equals(volumes[0].getPathFile()) && primary.equals(info[0].getPath());
        String expected = primary.canWrite() ? "mounted" : "mounted_ro";
        assert expected.equals(args.length > 0 ? "mounted" : "mounted_ro");
        assert volumes[0].getState().equals(expected);
        assert VolumeInfo.getEnvironmentForState(info[0].state).equals(expected);
        for (String name : new String[]{primary.getPath(), "/sdcard", "/storage/self/primary",
                                        "/storage/emulated/0", "/home/art/data/shared"}) {
            assert state(service, name).equals(expected) : name;
        }
        assert state(service, "/storage/unrelated").equals("removed");
        Method lookup = StorageManager.class.getDeclaredMethod("getStorageVolume", StorageVolume[].class, File.class);
        lookup.setAccessible(true);
        assert lookup.invoke(null, volumes, new File(primary, "child")) == volumes[0];
        if (args.length > 0) {
            File alias = new File(args[0]);
            assert lookup.invoke(null, volumes, new File(alias, "child")) == volumes[0];
            assert lookup.invoke(null, volumes, new File(primary.getPath() + "-other")) == null;
        }
        System.out.println("STORAGE_VOLUME=PASS|state=" + expected);
    }
}
'''
parser = argparse.ArgumentParser()
parser.add_argument('--framework', required=True, type=Path)
parser.add_argument('--classes', required=True, type=Path)
args = parser.parse_args()
fixture = runpy.run_path(str(Path(__file__).with_name('check-clipboard.py')))
with tempfile.TemporaryDirectory(prefix='sd-volumes-') as tmp:
    work = Path(tmp)
    cp = os.pathsep.join(map(str, (work, args.classes, args.framework)))
    (work / 'Binder.java').write_text(fixture['BINDER_SHIM'])
    (work / 'VMRuntime.java').write_text(fixture['VMRUNTIME_SHIM'])
    (work / 'Process.java').write_text('''package android.os;
public class Process {
    public static UserHandle myUserHandle() { return new UserHandle(0); }
    public static int myUid() { return 10000; }
}''')
    (work / 'StorageProbe.java').write_text(PROBE)
    subprocess.run(['javac', '--release', '8', '-nowarn', '-cp', cp, '-d', work,
                    *work.glob('*.java')], check=True)
    primary = work / 'storage/emulated/0'
    primary.mkdir(parents=True)
    alias = work / 'sdcard'
    alias.symlink_to(primary)
    # procfs is readable but cannot be used to create regular files.
    for path, extra in ((primary, [alias]), (Path('/proc/sys'), [])):
        subprocess.run(['java', '-ea', '-cp', cp, 'StorageProbe', *extra],
                       env=dict(os.environ, EXTERNAL_STORAGE=str(path)), check=True, timeout=15)
