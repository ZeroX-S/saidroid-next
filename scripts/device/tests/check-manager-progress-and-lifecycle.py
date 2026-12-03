#!/usr/bin/env python3
"""Verify SailDroid Manager D8 packaging, non-cancellable AOT progress contract, dangling-symlink deleteTree, and AOT manifest validation."""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile

PROBE = r'''
import java.io.File;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import org.json.JSONArray;
import org.json.JSONObject;
import org.saildroid.manager.CompatStatusProbe;
import org.saildroid.manager.SdAppRegistry;

public final class ManagerProgressProbe {
    private static void require(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Exception {
        // 1. ProgressInfo clamping and default lambda compatibility
        SdAppRegistry.ProgressInfo clampedLow = new SdAppRegistry.ProgressInfo("aot", "step", "meta", -15, false, -5);
        require(clampedLow.percent == 0 && clampedLow.elapsedMs == 0, "Expected 0 clamp");
        SdAppRegistry.ProgressInfo clampedHigh = new SdAppRegistry.ProgressInfo("aot", "step", "meta", 150, false, 1234);
        require(clampedHigh.percent == 100 && clampedHigh.elapsedMs == 1234, "Expected 100 clamp");

        final List<String> legacyMsgs = new ArrayList<String>();
        SdAppRegistry.Progress legacy = new SdAppRegistry.Progress() {
            @Override public void update(String message) { legacyMsgs.add(message); }
        };
        legacy.update(new SdAppRegistry.ProgressInfo("aot", "compiling", "arm64", 42, false, 5000));
        require(legacyMsgs.size() == 1 && "compiling".equals(legacyMsgs.get(0)), "Default method should delegate to update(String)");

        // 2. scaledProgress linear mapping (via reflection on package-private helper)
        Method scaled = SdAppRegistry.class.getDeclaredMethod(
                "scaledProgress", SdAppRegistry.Progress.class, int.class, int.class, long.class, String.class);
        scaled.setAccessible(true);
        final List<SdAppRegistry.ProgressInfo> received = new ArrayList<SdAppRegistry.ProgressInfo>();
        SdAppRegistry.Progress capture = new SdAppRegistry.Progress() {
            @Override public void update(String message) {}
            @Override public void update(SdAppRegistry.ProgressInfo info) { received.add(info); }
        };
        SdAppRegistry.Progress mapped = (SdAppRegistry.Progress) scaled.invoke(
                null, capture, Integer.valueOf(42), Integer.valueOf(92), Long.valueOf(System.nanoTime()), "(1/2) App · ");
        mapped.update(new SdAppRegistry.ProgressInfo("aot", "quicken", "arm64 · 2 threads", 50, false, 15000));
        require(received.size() == 1, "Expected 1 mapped event");
        require(received.get(0).percent == 67, "Expected 42 + 25 = 67%, got " + received.get(0).percent);
        require(received.get(0).detail.equals("(1/2) App · quicken"), "Unexpected prefix: " + received.get(0).detail);
        require(received.get(0).meta.equals("arm64 · 2 threads"), "Meta lost");

        // 3. deleteTree handles dangling symlinks cleanly without failing or following target (P1-17)
        Path tmp = Files.createTempDirectory("sd-delete-tree-");
        Path outside = Files.createTempDirectory("sd-outside-");
        Path outsideFile = outside.resolve("keep.txt");
        Files.write(outsideFile, "untouched".getBytes(StandardCharsets.UTF_8));
        Path sub = tmp.resolve("app-dir");
        Files.createDirectories(sub);
        Files.createSymbolicLink(sub.resolve("dangling-link"), tmp.resolve("nonexistent-target"));
        Files.createSymbolicLink(sub.resolve("escape-link"), outside);
        Method deleteTree = SdAppRegistry.class.getDeclaredMethod("deleteTree", File.class);
        deleteTree.setAccessible(true);
        deleteTree.invoke(null, sub.toFile());
        require(!Files.exists(sub) && !Files.isSymbolicLink(sub), "deleteTree left app-dir behind");
        require(Files.isRegularFile(outsideFile), "deleteTree must not traverse symlink into outside dir");
        Files.deleteIfExists(outsideFile);
        Files.deleteIfExists(outside);
        Files.deleteIfExists(tmp);

        // 4. CompatStatusProbe.isAppAotReady rejects stale runtime_sha256 (P1-17)
        Path fakeApp = Files.createTempDirectory("sd-aot-check-");
        Path oatDir = fakeApp.resolve("oat/arm64");
        Files.createDirectories(oatDir);
        Files.write(fakeApp.resolve("base.apk"), new byte[]{1, 2, 3});
        Files.write(oatDir.resolve("base.odex"), new byte[]{1, 2, 3});
        Files.write(oatDir.resolve("base.vdex"), new byte[]{1, 2, 3});
        JSONObject staleManifest = new JSONObject()
                .put("install_preconditions", new JSONObject()
                        .put("runtime_sha256", "0000000000000000000000000000000000000000000000000000000000000000")
                        .put("runtime_inputs", new JSONObject()
                                .put("framework/arm64/boot.art", "1111111111111111111111111111111111111111111111111111111111111111")));
        Files.write(oatDir.resolve("saidroid-cache-manifest.json"),
                staleManifest.toString().getBytes(StandardCharsets.UTF_8));
        JSONObject appRec = new JSONObject().put("apk", fakeApp.resolve("base.apk").toString());
        // With ANDROID_ROOT pointing to fakeRoot with a real lib/runtime.jar, stale manifest must be false.
        boolean ready = CompatStatusProbe.isAppAotReady(appRec);
        require(!ready, "Stale AOT cache manifest should not report ready");
        deleteTree.invoke(null, fakeApp.toFile());

        System.out.println("MANAGER_PROGRESS_LIFECYCLE=PASS|clamping=ok|scaled=ok|dangling_symlink=ok|stale_aot_rejected=ok");
    }
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', type=Path, required=True)
    parser.add_argument('--classes', type=Path, required=True, action='append')
    args = parser.parse_args()

    repo = Path(__file__).resolve().parents[3]
    installer_src = (repo / 'scripts/device/org/saildroid/manager/InstallerActivity.java').read_text(encoding='utf-8')
    # Static contract check: non-cancellable AOT/install progress dialog
    assert 'class TaskProgressDialog' in installer_src
    assert 'dialog.setCancelable(false)' in installer_src
    assert 'dialog.setCanceledOnTouchOutside(false)' in installer_src
    assert 'KeyEvent.KEYCODE_BACK' in installer_src
    # Extract TaskProgressDialog body and verify it has NO cancel/negative/skip button
    dlg_start = installer_src.index('private final class TaskProgressDialog')
    dlg_end = installer_src.index('private void buildPersistentShell()', dlg_start)
    dlg_body = installer_src[dlg_start:dlg_end]
    assert 'setNegativeButton' not in dlg_body and 'setNeutralButton' not in dlg_body, (
        'TaskProgressDialog must not expose cancel/skip buttons'
    )

    with tempfile.TemporaryDirectory(prefix='sd-manager-progress-') as tmp:
        work = Path(tmp)
        fake_root = work / 'fake-android-root'
        (fake_root / 'lib').mkdir(parents=True)
        (fake_root / 'lib/runtime.jar').write_bytes(b'fake-runtime-jar-content')
        probe_src = work / 'ManagerProgressProbe.java'
        probe_src.write_text(PROBE, encoding='utf-8')
        out = work / 'out'
        out.mkdir()
        cp = os.pathsep.join(map(str, [*args.classes, args.framework]))
        subprocess.run([
            'javac', '--release', '8', '-encoding', 'UTF-8', '-nowarn',
            '-classpath', cp, '-d', str(out), str(probe_src),
        ], check=True)
        env = dict(os.environ, ANDROID_ROOT=str(fake_root))
        subprocess.run([
            'java', '-classpath', str(out) + os.pathsep + cp,
            'ManagerProgressProbe',
        ], env=env, check=True, timeout=30)


if __name__ == '__main__':
    main()
