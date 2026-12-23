#!/usr/bin/env python3
"""Package and sign the installer Activity for the API 28 framework."""
from pathlib import Path
import argparse,os,shutil,subprocess,zipfile,secrets,json,hashlib
p=argparse.ArgumentParser();p.add_argument('inputs',type=Path);p.add_argument('product',type=Path);p.add_argument('framework_apk',type=Path);p.add_argument('output',type=Path)
p.add_argument('--api',type=int,choices=(28,),default=28)
p.add_argument('--aapt-root',type=Path,default=Path('/var/tmp/saidroid-next-aapt-tools-20261025-r1/root'))
p.add_argument('--signing-dir',type=Path,default=Path('/var/tmp/saidroid-next-private-signing-20261025'))
args=p.parse_args()
product_inputs=args.product/'manifest.json'
if not product_inputs.is_file():
    preflight=json.loads((args.product/'compatibility/result.json').read_text())
    if preflight.get('api') != args.api or preflight.get('passed') is not True:
        raise ValueError('Manager APK requires a verified Java product')
    product_inputs=args.product/'java-sources.json'
assert not args.output.exists();args.output.mkdir(parents=True)
manifest=f'''<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="org.saildroid.manager" android:versionCode="2" android:versionName="0.2.0-api{args.api}"><uses-sdk android:minSdkVersion="{args.api}" android:targetSdkVersion="{args.api}"/><application android:label="SailDroid" android:theme="@android:style/Theme.Material.Light.NoActionBar" android:hardwareAccelerated="true" android:allowBackup="false"><activity android:name="org.saildroid.manager.InstallerActivity" android:exported="true" android:screenOrientation="portrait"><intent-filter><action android:name="android.intent.action.MAIN"/><category android:name="android.intent.category.LAUNCHER"/></intent-filter></activity></application></manifest>'''
(args.output/'AndroidManifest.xml').write_text(manifest)
tool=args.aapt_root
if (tool/'usr/bin/aapt').is_file():
 aapt_bin=str(tool/'usr/bin/aapt');env=dict(os.environ,LD_LIBRARY_PATH=os.pathsep.join(str(tool/rel) for rel in ('usr/lib/aarch64-linux-gnu/android','usr/lib/aarch64-linux-gnu')))
else:
 aapt_bin=shutil.which('aapt') or 'aapt';env=dict(os.environ)
subprocess.run([aapt_bin,'package','-f','-M',str(args.output/'AndroidManifest.xml'),'-I',str(args.framework_apk),'-F',str(args.output/'manager.apk')],env=env,check=True)
java_home=os.environ.get('JAVA_HOME')
if not java_home:
 legacy=Path('/tmp/jdkfull/jdk-21.0.13+9')
 java_home=str(legacy if legacy.is_dir() else Path(shutil.which('javac')).resolve().parents[1])
java=Path(java_home)/'bin'
fw=args.inputs/'android-all-9-robolectric-4913185-2.jar'
classes=args.product/'classes'
manager_classes=sorted((classes/'org/saildroid/manager').glob('*.class'))
# The installer APK has its own class loader. Include the same resolver that
# the runtime uses so install-time and launch-time classpaths have one source.
resolver=classes/'SdSharedLibraries.class'
if not manager_classes or not resolver.is_file():
    raise ValueError('Manager APK requires its installer classes and the shared-library resolver')
apk_classes=manager_classes+[resolver]+sorted(classes.glob('SdSharedLibraries$*.class'))
intent_reg=classes/'SdIntentRegistry.class'
if intent_reg.is_file():
    apk_classes=apk_classes+[intent_reg]+sorted(classes.glob('SdIntentRegistry$*.class'))
gms_policy=classes/'SdGmsPolicy.class'
if gms_policy.is_file():
    apk_classes=apk_classes+[gms_policy]+sorted(classes.glob('SdGmsPolicy$*.class'))
media_codec=classes/'SdMediaCodec.class'
if media_codec.is_file():
    apk_classes=apk_classes+[media_codec]
subprocess.run([
    str(java/'java'), '-cp', str(args.inputs/'r8-8.3.37.jar'), 'com.android.tools.r8.D8',
    '--release', '--min-api', str(args.api), '--lib', str(fw), '--output',
    str(args.output/'manager-dex.jar'), *map(str,apk_classes),
],check=True)
with zipfile.ZipFile(args.output/'manager.apk','a',zipfile.ZIP_DEFLATED)as target,zipfile.ZipFile(args.output/'manager-dex.jar')as source:
 for name in source.namelist():target.writestr(name,source.read(name))
key_dir=args.signing_dir;key_dir.mkdir(mode=0o700,exist_ok=True)
password_file=key_dir/'password';key=key_dir/'manager.jks'
if not password_file.exists():
 with open(password_file,'x',opener=lambda path,flags:os.open(path,flags,0o600))as output:output.write(secrets.token_hex(24))
env=dict(os.environ,SAILDROID_BUILD_KEY_PASSWORD=password_file.read_text())
if not key.exists():subprocess.run([str(java/'keytool'),'-genkeypair','-alias','saildroid','-keyalg','RSA','-keysize','2048','-validity','3650','-dname','CN=SailDroid component','-storetype','JKS','-keystore',str(key),'-storepass:env','SAILDROID_BUILD_KEY_PASSWORD','-keypass:env','SAILDROID_BUILD_KEY_PASSWORD'],env=env,check=True,capture_output=True)
key.chmod(0o600)
subprocess.run([str(java/'jarsigner'),'-keystore',str(key),'-storepass:env','SAILDROID_BUILD_KEY_PASSWORD','-keypass:env','SAILDROID_BUILD_KEY_PASSWORD','-sigalg','SHA256withRSA','-digestalg','SHA-256',str(args.output/'manager.apk'),'saildroid'],env=env,check=True,capture_output=True)
record=dict(api=args.api,sha256=hashlib.sha256((args.output/'manager.apk').read_bytes()).hexdigest(),product_manifest=product_inputs.name,product_manifest_sha256=hashlib.sha256(product_inputs.read_bytes()).hexdigest())
(args.output/'manifest.json').write_text(json.dumps(record,indent=2)+'\n');print('API'+str(args.api)+'_MANAGER=packaged|sha256='+record['sha256'])
