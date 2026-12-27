#!/usr/bin/env python3
"""Exercise the compiled pm through a shell with the actual framework projection."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import zipfile

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'scripts/runtime'))
from command_runtime import validate_pm

# Replace only platform services that need a running device or VM. The real
# package service, intent registry, feature and library discovery run on the JVM.
STUBS = {
    'android/os/Process.java': '''
package android.os;
public class Process {
    public static final int SYSTEM_UID = 1000;
    public static int myUid() { return Integer.parseInt(System.getenv("TEST_UID")); }
}''',
    'android/os/Bundle.java': '''
package android.os;
public class Bundle {
    public void putString(String key, String value) {}
}''',
    'android/system/Os.java': '''
package android.system;
public final class Os {
    public static final java.util.Map<String,String> values = new java.util.TreeMap<>();
    public static void setenv(String name, String value, boolean overwrite) { values.put(name, value); }
    public static void unsetenv(String name) { values.remove(name); }
}''',
    'android/content/pm/PackageParser.java': '''
package android.content.pm;
public class PackageParser {
    public static class Package {
        public java.util.ArrayList<String> requestedPermissions = new java.util.ArrayList<>();
    }
}''',
    'SdApkPackage.java': '''
import android.content.pm.*;
public final class SdApkPackage {
    public static final String NAME = System.getenv("SAILDROID_PACKAGE");
    public static final String APK = System.getenv("TEST_APK");
    public static PackageParser.Package parsed() {
        PackageParser.Package pkg = new PackageParser.Package();
        if (Boolean.getBoolean("test.all"))
            pkg.requestedPermissions.add("android.permission.QUERY_ALL_PACKAGES");
        return pkg;
    }
    public static ApplicationInfo applicationInfo() {
        ApplicationInfo ai = new ApplicationInfo();
        ai.packageName = NAME;
        ai.sourceDir = APK;
        return ai;
    }
}''',
    'android/content/res/AssetManager.java': '''
package android.content.res;
import java.lang.reflect.Proxy;
import java.util.zip.ZipFile;
import org.xmlpull.v1.XmlPullParser;
public class AssetManager {
    private String path;
    public int addAssetPath(String apk) { path = apk; return 1; }
    public XmlResourceParser openXmlResourceParser(int cookie, String name) throws Exception {
        ZipFile zip = new ZipFile(path);
        XmlPullParser parser = android.util.Xml.newPullParser();
        parser.setInput(zip.getInputStream(zip.getEntry(name)), "UTF-8");
        return (XmlResourceParser)Proxy.newProxyInstance(getClass().getClassLoader(),
                new Class<?>[]{XmlResourceParser.class}, (proxy, method, args) -> {
                    if ("close".equals(method.getName())) { zip.close(); return null; }
                    return method.invoke(parser, args);
                });
    }
}''',
    'PmFixture.java': '''
import android.content.pm.FeatureInfo;
import java.util.*;
public class PmFixture {
    public static void main(String[] args) throws Exception {
        SdPackageCommand.publish();
        if (android.system.Os.values.isEmpty()) throw new AssertionError("no projection");
        Set<String> features = new TreeSet<>();
        for (Object f : SdPackageManagerService.service().getSystemAvailableFeatures().getList())
            features.add(((FeatureInfo) f).name);
        org.json.JSONObject out = new org.json.JSONObject();
        out.put("env", new org.json.JSONObject(android.system.Os.values));
        out.put("features", new org.json.JSONArray(features));
        out.put("libraries", new org.json.JSONArray(Arrays.asList(
                SdPackageManagerService.service().getSystemSharedLibraryNames())));
        if (args.length == 2) {
            java.nio.file.Files.delete(java.nio.file.Paths.get(args[1]));
            SdPackageManagerService.invalidateCrossAppCache(args[0]);
            out.put("updated", new org.json.JSONObject(android.system.Os.values));
        }
        System.out.println(out);
    }
}''',
}


def compile_fixture(root, classpath):
    spec = importlib.util.spec_from_file_location('fixture', REPO / 'scripts/device/tests/check-text-services.py')
    fixture = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fixture)
    sources = []
    for name, text in dict(STUBS, **{'android/os/Binder.java': fixture.BINDER}).items():
        path = root / name
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_text(text)
        sources.append(path)
    subprocess.run(['javac', '--release', '8', '-cp', classpath, '-d', root, *sources], check=True)


def check(args, root):
    uid = 65534 if os.getuid() == 0 else os.getuid()
    user = str(uid // 100000)
    command = root / 'bin'
    if args.pm_dir:
        shutil.copytree(args.pm_dir, command)
    else:
        subprocess.run([sys.executable, REPO / 'native/commands/build-private-pm-vm.py', command], check=True)
    validate_pm(command, REPO)
    root.chmod(0o755)
    classpath = os.pathsep.join(map(str, [root, args.classes, args.framework]))
    compile_fixture(root, classpath)
    apps = root / 'apps'
    caller, other, queried = 'fixture.caller', 'fixture.unlisted', 'fixture.queried'
    via_intent, via_provider = 'fixture.handler', 'fixture.provider'
    manifest = f'''<manifest package="{caller}" xmlns:android="http://schemas.android.com/apk/res/android">
        <queries><package android:name="{queried}"/><package android:name="fixture.missing"/>
        <intent><action android:name="fixture.ACTION"/></intent>
        <provider android:authorities="fixture.authority"/></queries>
        <application><package android:name="{other}"/></application></manifest>'''

    def apk(path, xml):
        path.parent.mkdir(exist_ok=True, parents=True)
        with zipfile.ZipFile(path, 'w') as out:
            out.writestr('AndroidManifest.xml', xml)
        return str(path)

    paths = {'android': apk(root / 'framework/framework-res.apk', '<manifest package="android"/>')}
    split = apk(apps / queried / 'split_config.apk', f'<manifest package="{queried}" split="config"/>')
    registry = {}
    for name in (caller, other, queried, via_intent, via_provider):
        xml = manifest if name == caller else f'<manifest package="{name}"/>'
        base = apk(apps / name / 'versions/one/base.apk', xml)
        paths[name] = apk(apps / name / 'base.apk', xml) if name == caller else base
        (apps / name / 'record.json').write_text(json.dumps(dict(
            package=name, apk=base, splitApks=[split] if name == queried else [])))
        registry[name] = dict(apk=base)
    registry[via_provider]['providers'] = [dict(exported=True, authority='fixture.authority')]
    registry[via_intent]['activities'] = [dict(exported=True, name='Handler',
                                             filters=[dict(actions=['fixture.ACTION'])])]
    registry[other]['activities'] = [dict(exported=False, name='Private',
                                        filters=[dict(actions=['fixture.ACTION'])])]
    index = root / 'intents.json'
    index.write_text(json.dumps(dict(schema='saildroid-intent-registry-v1', packages=registry)))
    runtime = os.environ.get('SAILDROID_TEST_RUNTIME_ROOT')
    if runtime:
        (root / 'system').symlink_to(Path(runtime).resolve() / 'system')
    else:
        permissions = root / 'system/etc/permissions'
        permissions.mkdir(parents=True)
        (permissions / 'library.xml').write_text(
            '<permissions><library name="fixture.lib" file="/system/framework/test.jar"/></permissions>')
        folder = root / 'system/framework'
        folder.mkdir()
        (folder / 'test.jar').touch()

    def view(all_packages, *changes):
        env = dict(os.environ, ANDROID_ROOT=str(root), SAILDROID_PACKAGE=caller,
                   SAILDROID_DISPLAY_WIDTH='1080', SAILDROID_DISPLAY_HEIGHT='2400',
                   SAILDROID_DISPLAY_DENSITY='440',
                   TEST_APK=registry[caller]['apk'], TEST_UID=str(uid))
        out = subprocess.check_output(['java', '-cp', classpath, '-Dsaidroid.apps.directory=' + str(apps),
                                       '-Dsaildroid.intent.registry=' + str(index),
                                       '-Dtest.all=' + str(all_packages).lower(), 'PmFixture', *changes],
                                      env=env, text=True, timeout=25)
        return json.loads(out.strip().splitlines()[-1])

    restricted, full = view(False), view(True)
    assert other not in str(restricted['env']) and other in str(full['env'])
    checks = 0

    def run(*argv, expected='', snapshot=restricted, good=True, error=False, **extra):
        nonlocal checks
        env = dict(snapshot['env'], PATH=str(command) + ':/usr/bin:/bin', SAILDROID_PACKAGE=caller)
        env.update(extra)
        identity = dict(user=uid, group=uid, extra_groups=[]) if os.getuid() == 0 else {}
        result = subprocess.run(['/bin/sh', '-c', 'pm "$@"', 'sh', *argv], cwd=root, env=env,
                                text=True, capture_output=True, timeout=5, **identity)
        assert ((result.returncode == 0) == good and result.stdout == expected
                and bool(result.stderr) == error), (argv, result, expected)
        checks += 1

    def lines(names, files=False):
        return ''.join('package:' + (paths[n] + '=' if files else '') + n + '\n' for n in sorted(names))

    visible = set(paths) - {other}
    run('path', caller, expected=lines_for_path(paths[caller]))
    run('path', '--user', user, queried, expected=lines_for_path(paths[queried], split))
    run('path', queried, '--user', user, expected=lines_for_path(paths[queried], split))
    run('path', other, good=False)
    run('path', other, snapshot=full, expected=lines_for_path(paths[other]))
    run('path', 'fixture.missing', snapshot=full, good=False)
    run('list', 'packages', expected=lines(visible))
    run('list', 'packages', '-a', expected=lines(visible))
    run('list', 'packages', 'quer', '--user', user, expected=lines([queried]))
    run('list', 'package', expected=lines(visible))
    run('list', 'package', '-e', expected=lines(visible))
    run('list', 'packages', '-d')
    run('list', 'packages', '-3f', expected=lines(visible - {'android'}, True))
    run('list', 'packages', '-f', '--user', user, expected=lines(visible, True))
    run('list', 'packages', '-3', expected=lines(visible - {'android'}))
    run('list', 'packages', '-s', expected=lines({'android'}))
    run('list', 'packages', '-3', '-s')
    run('list', 'packages', '-f', 'quer', expected=lines([queried], True))
    run('list', 'packages', other)
    run('list', 'packages', '-3', snapshot=full, expected=lines(set(paths) - {'android'}))
    run('list', 'packages', '-i', expected=''.join(
        f'package:{n}  installer=null\n' for n in sorted(visible)))
    run('list', 'packages', '-U', expected=''.join(
        f'package:{n} uid:{1000 if n == "android" else uid}\n' for n in sorted(visible)))
    run('list', 'packages', '--show-versioncode', caller, expected=f'package:{caller} versionCode:1\n')
    run('list', 'packages', '--uid', str(uid), expected=lines(visible - {'android'}))
    run('list', 'users', expected=f'Users:\n\tUserInfo{{{user}:Owner:13}} running\n')
    run('get-install-location', expected='0[auto]\n')
    run('dump', other, expected=f'Unable to find package: {other}\n', good=False)
    run('list', 'instrumentation', expected='')
    run('list', 'instrumentation', '-f', caller, expected='')
    for alias in ('cmd', 'wm', 'am'):
        link = command / alias
        if not link.exists():
            link.symlink_to('pm')

    def run_tool(tool, *argv, expected='', snapshot=restricted, good=True, error=False, **extra):
        nonlocal checks
        env = dict(snapshot['env'], PATH=str(command) + ':/usr/bin:/bin', SAILDROID_PACKAGE=caller)
        env.update(extra)
        identity = dict(user=uid, group=uid, extra_groups=[]) if os.getuid() == 0 else {}
        result = subprocess.run(['/bin/sh', '-c', f'{tool} "$@"', 'sh', *argv], cwd=root, env=env,
                                text=True, capture_output=True, timeout=5, **identity)
        assert ((result.returncode == 0) == good and result.stdout == expected
                and bool(result.stderr) == error), (tool, argv, result, expected)
        checks += 1

    run_tool('cmd', 'package', 'list', 'packages', expected=lines(visible))
    run_tool('cmd', 'window', 'size', expected='Physical size: 1080x2400\n')
    run_tool('wm', 'density', expected='Physical density: 440\n')
    env_cfg = dict(restricted['env'], PATH=str(command) + ':/usr/bin:/bin', SAILDROID_PACKAGE=caller)
    id_cfg = dict(user=uid, group=uid, extra_groups=[]) if os.getuid() == 0 else {}
    am_res = subprocess.run(['/bin/sh', '-c', 'am get-config'], cwd=root, env=env_cfg,
                            text=True, capture_output=True, timeout=5, **id_cfg)
    assert am_res.returncode == 0 and not am_res.stderr and 'config: ' in am_res.stdout and 'abi: ' in am_res.stdout, am_res
    checks += 1
    for key, prefix in [('features', 'feature:'), ('libraries', 'library:')]:
        assert restricted[key]
        run('list', key, expected=''.join(prefix + name + '\n' for name in sorted(set(restricted[key]))))
    for verb in ('install', 'uninstall', 'clear', 'grant', 'revoke', 'disable', 'enable', 'unknown'):
        run(verb, caller, good=False, error=True)
    run('path', '--user', str(int(user) + 1), caller, good=False, error=True)
    run('list', 'packages', '--user', '-1', good=False, error=True)
    run('list', 'packages', '-x', good=False, error=True)
    run('path', caller, other, good=False, error=True)
    run('path', caller, SAILDROID_PACKAGE=other, good=False, error=True)
    run('list', 'packages', SAILDROID_PM_PARTS='0', good=False, error=True)
    changed = view(True, other, paths[other])
    run('path', other, snapshot={'env': changed['updated']}, good=False)
    print(f'PRIVATE_PM=PASS|checks={checks}|uid={uid}|features={len(restricted["features"])}'
          f'|libraries={len(restricted["libraries"])}')


def lines_for_path(*paths):
    return ''.join('package:' + path + '\n' for path in paths)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', type=Path, required=True)
    parser.add_argument('--classes', type=Path, required=True)
    parser.add_argument('--pm-dir', type=Path)
    with tempfile.TemporaryDirectory(prefix='sd-command-') as temp:
        check(parser.parse_args(), Path(temp))
