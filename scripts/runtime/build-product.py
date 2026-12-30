#!/usr/bin/env python3
"""Build the API28 product and run compatibility checks from source."""
from pathlib import Path
import argparse,subprocess,os,json,hashlib,shutil,sys
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('inputs', type=Path)
p.add_argument('output', type=Path)
p.add_argument('--hwui-helper', type=Path)
p.add_argument('--pthread-helper', type=Path)
p.add_argument('--framework', type=Path)
p.add_argument('--r8', type=Path)
p.add_argument('--api', type=int, choices=(28,), default=28)
p.add_argument('--compat-only', action='store_true', help='Run Java/D8/source checks, or packaged ART checks with --compat-runtime-root')
p.add_argument('--compat-runtime-root', type=Path)
p.add_argument('--compat-core', type=Path, action='append', default=[], help='Additional standalone-core class/JAR providers for the source gate')
p.add_argument('--compat-apk', type=Path, action='append', default=[])
p.add_argument('--prebuilt-sdwebviewd', type=Path,
               help='Copy an existing daemon without compiling it')
args = p.parse_args()
repo = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(repo / 'scripts/compat'))
from product_sources import JAVA_DIRECTORIES

java_directories = [repo / name for name in JAVA_DIRECTORIES]
compatibility = ['python3', str(repo / 'scripts/compat/run-preflight.py')]
for apk in args.compat_apk:
    compatibility.extend(['--apk', str(apk)])
r8 = args.r8 or args.inputs / 'r8-8.3.37.jar'
framework_names = {28: 'android-all-9-robolectric-4913185-2.jar'}
if args.compat_only and args.compat_runtime_root:
    if args.compat_core:
        p.error('--compat-core applies to Java source checks')
    api = json.loads((args.compat_runtime_root / 'runtime.json').read_text())['api']
    if api != 28:
        p.error('Only API28 packaged runtimes are supported')
    fw = args.framework or args.inputs / framework_names[api]
    compatibility.extend(['--runtime-root', str(args.compat_runtime_root), '--framework', str(fw),
                          '--r8', str(r8), '--output', str(args.output), '--headless', '--elf'])
    raise SystemExit(subprocess.call(compatibility))
if args.compat_runtime_root:
    p.error('--compat-runtime-root is used with --compat-only')
assert not args.output.exists()
args.output.mkdir(parents=True)
java_home = os.environ.get('JAVA_HOME')
if not java_home:
    legacy_java = Path('/tmp/jdkfull/jdk-21.0.13+9')
    compiler = shutil.which('javac')
    if not legacy_java.is_dir() and not compiler:
        p.error('Set JAVA_HOME or install a JDK providing javac')
    java_home = legacy_java if legacy_java.is_dir() else Path(compiler).resolve().parents[1]
java = Path(java_home) / 'bin'
api = 28
fw = args.framework or args.inputs / framework_names[api]
voip_references = args.output / 'sip-references'
subprocess.run(['python3', str(repo / 'scripts/api28/build-sip-service.py'), '--references-only',
                '--framework', str(fw), '--output', str(voip_references)], check=True)
subprocess.run(['python3',str(repo/'native/webview/tools/check-clinit-safety.py'),str(repo/'scripts/device/SdWebViewProvider.java')],check=True)
classes=args.output/'classes';classes.mkdir()
names='SdBridge SdStartup SdClassLoaderNamespaces SdGraphicsEnvironment SdRuntime SdRuntimeDiagnostics SdViewDump SdViewRepair SdRuntimeControl SdKernelServices SdBinderRegistry SdSensorService SdServiceEndpoint SdRemoteServices SdApkPackage SdAppPermissions SdActivityManagerService SdActivityTaskManager SdTaskPolicy SdActivityHost SdServiceHost SdServiceManagerStub SdServices SdPackageManagerService SdStorageManager SdUsers SdDisplayShim SdWindowHost SdCoverSnapshot SdStatusBar SdWindowManager SdWindowSession SdDisplayFrames SdSurfaceStore SdSurfaceControls SdMaliit SdInputManager SdInputMethods SdConnectivity SdHostState SdPower SdKeyguard SdNotificationPolicy SdContentService SdContentProviders SdSettingsProvider SdWebEngine SdWebInterfaces SdWebCookies SdWebViewProvider SdCryptoProvider'.split()
names.extend(['SdRemoteActivities','SdProcessStartup','SdBattery','SdAudio','SdInstrumentation','SdNetworkStats','SdThermal','SdDeviceIdle'])
names.extend(['SdDocumentPicker','SdCameraCapture','SdDocumentsProvider','SdExternalIntents','SdPackageInstaller','SdIntentRegistry','SdTimeZone','SdPendingIntents','SdManifestReceivers'])
names.extend(['SdComponentState','SdAlarmManager','SdJobScheduler','SdLocationManager','SdVibratorService','SdBluetoothService','SdAccounts','SdTelephonyRegistry','SdTelephonyService','SdUiModeManager','SdCameraService','SdShortcuts','SdClipboard','SdClipboardProvider','SdDeviceIdentifiers','SdKeystoreService','SdFingerprintService','SdCallerIdentity','SdGmsPolicy'])
sources=[repo/'scripts/device'/(name+'.java')for name in names]+sorted((repo/'scripts/device/org/saildroid/manager').glob('*.java'))+sorted((repo/'scripts/device/org/saildroid/host').glob('*.java'))
sources.append(repo/'scripts/device/SdSharedLibraries.java')
sources.append(repo/'scripts/device/SdPackageCommand.java')
sources.append(repo/'scripts/device/SdInstrumentationFiles.java')
sources.append(repo/'scripts/device/SdWifi.java')
sources.append(repo/'scripts/device/SdTls.java')
sources.append(repo/'scripts/device/SdDownloadsProvider.java')
sources.append(repo/'native/media/gstreamer-player/SdMediaDataSource.java')
sources.append(repo/'scripts/device/SdMediaCodec.java')
sources.append(repo/'scripts/device/com/android/webview/chromium/WebViewChromiumFactoryProviderForP.java')
with (args.output / 'javac.log').open('xb') as log:
    subprocess.run([str(java / 'javac'), '--release', '8', '-encoding', 'UTF-8', '-nowarn',
                    '-cp', os.pathsep.join([str(voip_references / 'references.jar'), str(fw)]),
                    '-sourcepath', os.pathsep.join(map(str, java_directories)), '-d', str(classes),
                    *map(str, sources)], check=True, stdout=log, stderr=subprocess.STDOUT)
compiled_sources = set(sources)
for compiled in classes.rglob('*.class'):
    relative = compiled.relative_to(classes).with_name(compiled.stem.split('$', 1)[0] + '.java')
    for directory in java_directories:
        source = directory / relative
        if source.is_file():
            compiled_sources.add(source)
            break
sources = sorted(compiled_sources)
(args.output / 'java-sources.json').write_text(json.dumps({str(source.relative_to(repo)):
    hashlib.sha256(source.read_bytes()).hexdigest() for source in sources}, indent=2) + '\n', encoding='utf-8')
runtime_classes = [
    p for p in sorted(classes.rglob('*.class'))
    if p.relative_to(classes).as_posix() != 'org/saildroid/manager/InstallAotCli.class'
    and not p.relative_to(classes).as_posix().startswith('org/saildroid/manager/InstallAotCli$')
]
with (args.output / 'd8.log').open('xb') as log:
    subprocess.run([str(java / 'java'), '-Xmx2g', '-cp', str(r8), 'com.android.tools.r8.D8',
                    '--release', '--min-api', str(api), '--lib', str(fw),
                    '--classpath', str(voip_references / 'references.jar'),
                    '--output', str(args.output / 'runtime.jar'),
                    *map(str, runtime_classes)],
                   check=True, stdout=log, stderr=subprocess.STDOUT)
compatibility.extend(['--framework', str(fw), '--api', str(api), '--classes', str(args.output / 'runtime.jar'),
                      '--classes', str(voip_references / 'references.jar'),
                      '--output', str(args.output / 'compatibility')])
for core in args.compat_core:
    compatibility.extend(['--classes', str(core)])
subprocess.run(compatibility, check=True)
if args.compat_only:
    print('API' + str(api) + '_PRODUCT=compatibility_checked|' + str(args.output))
    raise SystemExit(0)
subprocess.run([sys.executable, repo / 'native/commands/build-private-pm-vm.py',
                args.output / 'private-pm'], check=True)
cmake_build = args.output / 'cmake-build'
cmake_cmd = [
    'cmake', '-S', str(repo / 'native'), '-B', str(cmake_build), '-G', 'Ninja',
    f'-DSD_JNI_INCLUDE_DIR={java.parent / "include"}',
    f'-DSD_OUTPUT_DIR={args.output}',
]
if os.environ.get('SAILDROID_ART_LIBDIR'):
    cmake_cmd.append(f'-DSD_ART_LIBDIR={os.environ["SAILDROID_ART_LIBDIR"]}')
with (args.output / 'native-build.log').open('xb') as log:
    build_env = dict(os.environ)
    prebuilt = args.prebuilt_sdwebviewd or build_env.get('SAILDROID_PREBUILT_SDWEBVIEWD')
    if prebuilt:
        daemon = Path(prebuilt).resolve()
        if not daemon.is_file():
            raise SystemExit(f'Missing prebuilt sdwebviewd: {daemon}')
        build_env['SAILDROID_PREBUILT_SDWEBVIEWD'] = str(daemon)
        daemon_hash = hashlib.sha256(daemon.read_bytes()).hexdigest()
    subprocess.run(cmake_cmd, check=True, stdout=log, stderr=subprocess.STDOUT, env=build_env)
    subprocess.run(['cmake', '--build', str(cmake_build)], check=True, stdout=log,
                   stderr=subprocess.STDOUT, env=build_env)
if prebuilt and (hashlib.sha256((args.output / 'sdwebviewd').read_bytes()).hexdigest() != daemon_hash
                 or not (args.output / 'sdwebview-host').is_file()):
    raise SystemExit('Prebuilt daemon did not survive the native build intact')
webview_host_dir = args.output / 'webview-host'
if (args.output / 'sdwebviewd').is_file() and (args.output / 'sdwebview-host').is_file():
    webview_host_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(args.output / 'sdwebviewd', webview_host_dir / 'sdwebviewd')
    shutil.copy2(args.output / 'sdwebview-host', webview_host_dir / 'sdwebview-host')
    shutil.copyfile(repo / 'native/webview/qt-helper/runtime-env.sailfish52.json', webview_host_dir / 'webview-host-env.json')
else:
    subprocess.run(['bash', str(repo / 'native/webview/qt-helper/build-host-vm.sh'), str(webview_host_dir)], check=True)
record=dict(api=api,native_nice_limit=40,native_bootstrap=dict(schema='saildroid-native-bootstrap-v1',capabilities='cap_chown,cap_dac_override,cap_sys_admin,cap_sys_resource=ep'),sources={str(f.relative_to(repo)):hashlib.sha256(f.read_bytes()).hexdigest()for f in sources},files={n:hashlib.sha256((args.output/n).read_bytes()).hexdigest()for n in ['runtime.jar','libsdbridge.so','libsdwindow.so','libsdcompat.so','libsdmediaresources.so','libsdmaliit.so','saildroid-app','saildroid-host','saildroid-binder-broker','libsdhostapi.so','libsdvoip.so','libsdkeystore.so']})
for name in ('saildroid-launch', 'private-pm/pm', 'libsdmediaplayer-host.so',
             'libsdcamera-host.so', 'libsdtexture-host.so',
             'dex2oat-wrapper', 'saildroid-binder-setup', 'saildroid-permissions',
             'saildroid-setup', 'saildroidctl', 'saildroid-containerd',
             'saildroid-guestd', 'saildroid-sensors-hal', 'saildroid-gnss-hal',
             'saildroid-vibrator-hal', 'saildroid-fingerprint-hal'):
    if (args.output / name).is_file():
        record['files'][name] = hashlib.sha256((args.output / name).read_bytes()).hexdigest()
if (args.output / 'saildroid-permission-broker').is_file():
    record['files']['saildroid-permission-broker'] = hashlib.sha256((args.output / 'saildroid-permission-broker').read_bytes()).hexdigest()
record['compatibility_preflight'] = dict(result='compatibility/result.json',
    sha256=hashlib.sha256((args.output / 'compatibility/result.json').read_bytes()).hexdigest())
wv_files = [name for name in ['sdwebviewd', 'sdwebview-host', 'webview-host-env.json'] if (webview_host_dir / name).is_file()]
record['webview_host']=dict(files={name:hashlib.sha256((webview_host_dir/name).read_bytes()).hexdigest() for name in wv_files},sources={str(f.relative_to(repo)):hashlib.sha256(f.read_bytes()).hexdigest() for f in sorted((repo/'native/webview/qt-helper').rglob('*')) if f.is_file() and f.suffix in ['.cpp','.h','.qml','.sh','.md','.json']})
native_sources=[repo/'native/heap-policy.h',repo/'native/commands/private-pm.cpp',repo/'native/CMakeLists.txt',repo/'native/api28-jni-entries.inc',repo/'scripts/device/sdbridge.c']
native_sources+=sorted((repo/'native/binder').glob('*.[ch]'))
native_sources+=sorted((repo/'native/compat').glob('*.[ch]'))+sorted((repo/'native/window').glob('*.c'))+sorted((repo/'native/hwui').glob('*.c'))+sorted((repo/'native/hwui').glob('*.cpp'))
native_sources+=sorted((repo/'native/host').glob('*.cpp'))+sorted((repo/'native/host').glob('*.hpp'))+sorted((repo/'native/host').glob('*.c'))+sorted((repo/'native/host').glob('*.sh'))+sorted((repo/'native/host/third_party').glob('*'))
native_sources+=sorted((repo/'native/rtp').glob('*'))
native_sources+=sorted((repo/'native/keystore/prod').glob('*.cpp'))+[repo/'native/keystore/private-blob-store.hpp']
# Include actual transitive compiler inputs (headers, generated .inc files,
# inline C++ definitions), including dependencies outside the hand-written list.
deps = subprocess.check_output(['ninja', '-C', str(cmake_build), '-t', 'deps'], text=True)
for line in deps.splitlines():
    if not line.startswith('    '):
        continue
    dep = (cmake_build / line.strip()).resolve()
    if dep.is_relative_to(repo / 'native') or dep.is_relative_to(repo / 'scripts'):
        native_sources.append(dep)
native_sources = sorted(set(native_sources))
if prebuilt:
    record['webview_host']['prebuilt_sdwebviewd_sha256'] = daemon_hash
record['native_sources']={str(f.relative_to(repo)):hashlib.sha256(f.read_bytes()).hexdigest() for f in native_sources}
record['application_filesystem_policy']=dict(schema='saildroid-app-filesystem-v1',backend='kernel-seccomp-tsync',hardlinks_errno='EACCES',scope='application-and-declared-processes',excluded_roles=['manager','broker','session'],source_sha256=record['native_sources']['native/host/app-filesystem-policy.hpp'])
if args.hwui_helper:
 import shutil
 helper=args.hwui_helper;assert helper.is_file()
 assert 'AArch64' in subprocess.check_output(['readelf','-h',str(helper)],text=True)
 shutil.copyfile(helper,args.output/'libsdhwui-native.so')
 record['hwui_helper']=dict(sha256=hashlib.sha256(helper.read_bytes()).hexdigest(),source_sha256=hashlib.sha256((repo/'native/hwui/sd-hwui-native.cpp').read_bytes()).hexdigest())
if args.pthread_helper:
 import shutil
 helper=args.pthread_helper;assert helper.is_file()
 assert 'AArch64' in subprocess.check_output(['readelf','-h',str(helper)],text=True)
 shutil.copyfile(helper,args.output/'libpthread_bio.so.0')
 record['pthread_helper']=dict(sha256=hashlib.sha256(helper.read_bytes()).hexdigest())
(args.output/'manifest.json').write_text(json.dumps(record,indent=2)+'\n');print('API'+str(api)+'_PRODUCT=compiled|'+str(args.output))
