#!/usr/bin/env python3
"""Assemble an isolated, reviewable SailDroid API28 component; no device writes."""
from pathlib import Path
import argparse,subprocess,shutil,json,hashlib,tarfile,os,zipfile,re
import sys
from product_artifacts import check_product, refresh_component, write_receipt

properties='''ro.build.version.sdk=28
ro.build.version.release=9
ro.build.version.preview_sdk=0
ro.build.version.codename=REL
ro.build.version.all_codenames=REL
ro.build.version.security_patch=2019-09-05
ro.build.version.incremental=5670241
ro.build.id=PQ3A.190801.002
ro.build.type=user
ro.build.user=android-build
ro.build.host=abfarm-0001
ro.build.tags=release-keys
ro.build.fingerprint=generic/generic/generic:9/PQ3A.190801.002/5670241:user/release-keys
ro.product.brand=Android
ro.product.manufacturer=Android
ro.product.name=generic
ro.product.model=Generic
ro.product.device=generic
ro.hardware=generic
ro.product.first_api_level=28
ro.product.cpu.abi=arm64-v8a
ro.product.cpu.abilist=arm64-v8a
ro.product.cpu.abilist64=arm64-v8a
ro.product.cpu.abilist32=
ro.sf.lcd_density=420
ro.opengles.version=0
ro.debuggable=0
'''

if sys.argv[1:2] == ['refresh']:
    parser = argparse.ArgumentParser(description='Refresh an extracted component from verified builds')
    for argument in ('base', 'output', 'product', 'linker', 'getprop'):
        parser.add_argument('--' + argument, required=True, type=Path)
    refresh_component(**vars(parser.parse_args(sys.argv[2:])), properties=properties)
    raise SystemExit(0)

p=argparse.ArgumentParser()
for name in ['inputs','framework','core','product','manager','native','linker','output']:p.add_argument(name,type=Path)
p.add_argument('--command-runtime',type=Path)
p.add_argument('--getprop-runtime', type=Path)
p.add_argument('--hardware-profile',type=Path,help='Public hardware profile captured on the target phone; no persistent identifiers')
p.add_argument('--binder-device',choices=['/home/art/runtime/binder/binder'])
p.add_argument('--boot-image',type=Path,help='Verified ART boot image directory with recipe.json and manifest.json')
a=p.parse_args()
receipt=check_product(a.product, a.linker, a.getprop_runtime)
assert not a.output.exists();a.output.mkdir(parents=True);root=a.output/'root';root.mkdir()
repo=Path(__file__).resolve().parents[2]
def copy(source,relative):
 target=root/relative;target.parent.mkdir(parents=True,exist_ok=True);shutil.copyfile(source,target);target.chmod(0o644);return target
# Current-process glibc helpers are kept separate from Android ELF libraries.
for name in ['runtime.jar','libsdbridge.so','libsdwindow.so','libsdcompat.so','libsdmediaresources.so','libsdmaliit.so','libsdhostapi.so','libsdvoip.so','libsdkeystore.so']:copy(a.product/name,'lib/'+name)
for opt_lib in ['libsdmediaplayer-host.so','libsdcamera-host.so','libsdtexture-host.so']:
 if (a.product/opt_lib).is_file():copy(a.product/opt_lib,'lib/'+opt_lib)
for name in ['saildroid-app','saildroid-launch','saildroid-host','saildroid-binder-broker','saildroid-binder-setup','saildroid-containerd','saildroid-guestd','saildroid-sensors-hal','saildroid-gnss-hal','saildroid-vibrator-hal','saildroid-fingerprint-hal','gralloc.dmaheap.so','libEGL_gpu.so','libGLESv2_gpu.so','libGLESv1_CM_gpu.so']:
 if (a.product/name).is_file():copy(a.product/name,'libexec/'+name).chmod(0o755)
if (a.product/'sdcamera-helper').is_file():copy(a.product/'sdcamera-helper','libexec/sdcamera-helper').chmod(0o755)
for name in ['sdwebviewd','sdwebview-host','webview-host-env.json']:
 if (a.product/'webview-host'/name).is_file():
  copy(a.product/'webview-host'/name,'libexec/'+name).chmod(0o644 if name.endswith('.json') else 0o755)
copy(a.linker/'libdl_bio.so.0','lib/linker/libdl_bio.so.0')
copy(a.linker/'libdl_bio.so.0','lib/libdl_bio.so.0')
if (a.linker/'libc_bio.so.0').is_file():
 copy(a.linker/'libc_bio.so.0','lib/libc_bio.so.0')
if (a.linker/'libpthread_bio.so.0').is_file() and not (a.product/'libpthread_bio.so.0').is_file():
 copy(a.linker/'libpthread_bio.so.0','lib/libpthread_bio.so.0')
if (a.product/'libpthread_bio.so.0').is_file():copy(a.product/'libpthread_bio.so.0','lib/libpthread_bio.so.0')
if (a.product/'libsdpermissions.so').is_file():copy(a.product/'libsdpermissions.so','lib/libsdpermissions.so')
if (a.product/'saildroid-permission-broker').is_file():copy(a.product/'saildroid-permission-broker','libexec/saildroid-permission-broker').chmod(0o755)
for elf_name, dest_rel in (('saildroid-setup','bin/saildroid-setup'),('saildroidctl','bin/saildroidctl'),('saildroid-permissions','bin/saildroid-permissions'),('dex2oat-wrapper','compiler/bin/dex2oat')):
 if (a.product/elf_name).is_file():copy(a.product/elf_name,dest_rel).chmod(0o755)
if (root/'bin/saildroid-setup').is_file():(root/'bin/saildroid-rpm-preun').symlink_to('saildroid-setup')
if (root/'bin/saildroid-permissions').is_file():(root/'bin/saildroid-permission-service').symlink_to('saildroid-permissions')
for perm_name in ['org.saildroid.Permissions.conf','saildroid-permissions.unit']:copy(repo/'native/permissions'/perm_name,'share/permissions/'+perm_name)
copy(a.manager/'manager.apk','share/manager.apk')
(root/'libexec/saildroid-open').symlink_to('saildroid-app')
(root/'empty-libs').mkdir()
(root/'mntroot').mkdir()
(root/'linker-config').mkdir();(root/'linker-config/runtime.cfg').write_text('libc.so libc_bio.so.0\nlibstdc++.so libstdc++_bio.so.0\nlibm.so libm.so.6\nlibdl.so libdl.so.2\nlibEGL.so libEGL.so.1\nlibGLESv2.so libGLESv2.so.2\nlibGLESv3.so libGLESv2.so.2\nlibGLESv1_CM.so libGLESv2.so.2\n')
if (a.product/'libsdhwui-native.so').is_file():
 copy(a.product/'libsdhwui-native.so','android-libs/libsdhwui-native.so')
# All boot entries carry DEX; preserve real core resources and original extra jars.
base=['core-oj','apachehttp','apache-xml','bouncycastle','core-junit','core-libart','hamcrest','junit-runner','okhttp','wolfssljni'];boot=[]
for component in base:
 source=(a.core if component in ['core-oj','core-libart']else Path('/home/art/java/dex/art'))/(component+'-hostdex.jar')
 target='java/dex/art/'+source.name;copy(source,target);boot.append(target)
for source in sorted(a.framework.glob('framework28-*.jar')):target='java/dex/art/'+source.name;copy(source,target);boot.append(target)
for compat_name in ['framework-oahl-backward-compatibility.jar','framework-atb-backward-compatibility.jar']:
 compat_src=a.native/'framework'/compat_name
 if compat_src.is_file():
  if compat_name=='framework-atb-backward-compatibility.jar':
   with zipfile.ZipFile(compat_src)as cz:
    cnames=set(cz.namelist())
    has_atb='android/content/pm/AndroidTestBaseUpdater.class'in cnames or any(n.endswith('.dex')and b'Landroid/content/pm/AndroidTestBaseUpdater;'in cz.read(n)for n in cnames)
   if not has_atb:continue
  target='system/framework/'+compat_name;copy(compat_src,target);boot.append(target)
# Resolve the dependency closure from matching API28 system libraries.
locations=[a.native/'lib64',a.native/'vendor/lib64']
libraries={}
for directory in locations:
 if directory.is_dir():
  for f in directory.iterdir():
   if f.is_file()and f.name.endswith('.so'):libraries.setdefault(f.name,f)
queue=['libandroid_runtime.so','libandroid.so','libjavacrypto.so','libOpenSLES.so','libOpenMAXAL.so'];visited=set();host={'libc.so','libm.so','libdl.so','libstdc++.so'}
while queue:
 name=queue.pop()
 if name in visited or name in host:continue
 if name not in libraries:raise RuntimeError('Missing matching Android dependency '+name)
 visited.add(name);file=libraries[name];copy(file,'android-libs/'+name)
 dynamic=subprocess.check_output(['readelf','-d',str(file)],text=True);queue.extend(re.findall(r'\(NEEDED\).*\[([^]]+)\]',dynamic))
# Custom application loaders inspect the real platform ELF dependency files.
# Core execution remains translated by the linker's immutable-path aliases.
for name in sorted(host):
 if name not in libraries:raise RuntimeError('Missing Android core ELF '+name)
 copy(libraries[name],'android-libs/'+name)
# The Java framework's exact resources, not a different system build's IDs.
resources=Path('/home/art/current/system/framework/framework-res.apk');copy(resources,'system/framework/framework-res.apk')
for directory in ['fonts','etc','usr']:
 source=a.native/directory;target=root/'system'/directory
 shutil.copytree(source,target,symlinks=False,ignore_dangling_symlinks=True)
# Keep the actual private host CA snapshot validated by the earlier TLS gate.
certs=root/'system/etc/security/cacerts'
if certs.exists():shutil.rmtree(certs)
shutil.copytree('/home/art/etc/security/cacerts',certs)
for f in Path('/home/art/usr/icu').glob('*.dat'):copy(f,'usr/icu/'+f.name)
with zipfile.ZipFile(a.inputs/'android-all-9-robolectric-4913185-2.jar')as z:
 target=root/'usr/share/zoneinfo/tzdata';target.parent.mkdir(parents=True);target.write_bytes(z.read('usr/share/zoneinfo/tzdata'))
(root/'framework').symlink_to('system/framework',target_is_directory=True);(root/'etc').symlink_to('system/etc',target_is_directory=True);(root/'fonts').symlink_to('system/fonts',target_is_directory=True)
(root/'apex/com.android.runtime.debug/etc/icu').mkdir(parents=True)
for f in (root/'usr/icu').glob('icudt63*.dat'):(root/'apex/com.android.runtime.debug/etc/icu'/f.name).symlink_to('../../../../usr/icu/'+f.name)
boot_image=None
if a.boot_image:
 recipe=json.loads((a.boot_image/'recipe.json').read_text());images=json.loads((a.boot_image/'manifest.json').read_text())
 expected=[name for name in boot if '/framework28-' not in name]
 assert {Path(name).name for name in recipe['files']}=={Path(name).name for name in expected}
 for source,sha in recipe['files'].items():
  target=root/'java/dex/art'/Path(source).name;assert target.is_file() and hashlib.sha256(target.read_bytes()).hexdigest()==sha
 for name,sha in images.items():
  relative=Path(name);assert len(relative.parts)==2 and relative.parts[0]=='arm64' and relative.suffix in ['.art','.oat','.vdex']
  source=a.boot_image/relative;assert hashlib.sha256(source.read_bytes()).hexdigest()==sha
  copy(source,'framework/'+name)
 boot_image=dict(path='framework/boot.art',files=len(images),manifest_sha256=hashlib.sha256((a.boot_image/'manifest.json').read_bytes()).hexdigest())
 copy(a.boot_image/'manifest.json','share/build/boot-image-manifest.json')
hardware=(root/'android-libs/libsdhwui-native.so').is_file()
if hardware:properties=properties.replace('ro.opengles.version=0','ro.opengles.version=196608')+'debug.hwui.renderer=skiagl\n'
if a.hardware_profile:
 from hardware_identity import apply_identity
 properties,identity=apply_identity(properties,json.loads(a.hardware_profile.read_text()))
 copy(a.hardware_profile,'share/build/hardware-identity/profile.json')
 target=root/'share/build/hardware-identity/resolution.json';target.write_text(json.dumps(identity,indent=2)+'\n')
 for source in ['hardware_identity.py','capture-hardware-identity-phone.py','hardware-identity-aliases.json']:
  copy(repo/'scripts/runtime'/source,'share/build/hardware-identity/'+source)
(root/'build.prop').write_text(properties)
product_manifest=json.loads((a.product/'manifest.json').read_text())
component_version=product_manifest.get('version','0.4.0')
(root/'runtime.json').write_text(json.dumps(dict(schema='saildroid-api28-component-v1',api=28,version=component_version,boot_jars=boot,renderer='hwui-gles-wayland' if hardware else 'software-wayland',native_namespaces='application-process',native_host=True,native_nice_limit=product_manifest.get('native_nice_limit',40),native_bootstrap=product_manifest.get('native_bootstrap'),binder_device=a.binder_device,boot_image=boot_image),indent=2)+'\n')
icons=root/'share/icons';icons.mkdir(parents=True);(icons/'saildroid.svg').write_text('''<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128" viewBox="0 0 128 128"><rect x="0" y="0" width="128" height="128" rx="28" fill="#0b57d0"/><polygon points="26,82 60,24 60,82" fill="#ffffff"/><polygon points="102,82 68,24 68,82" fill="#ffffff"/><rect x="26" y="92" width="76" height="10" rx="5" fill="#7fcfff"/></svg>''')
subprocess.run(['python3',str(repo/'scripts/runtime/make-startup-icon.py'),str(icons/'saildroid.png')],check=True)
for source in [repo/'native/ime/LICENSE.LGPL',repo/'native/ime/UPSTREAM.md',repo/'native/window/surface-extension.xml']:copy(source,'share/licenses/'+source.name)
copy(repo/'native/host/third_party/LICENSE.json.MIT','share/licenses/host-json-LICENSE.MIT')
copy(repo/'native/host/third_party/manifest.json','share/licenses/host-json-manifest.json')
command_metadata = dict(schema='saildroid-private-commands-v1', commands=[])
if a.command_runtime:
 from command_runtime import validate_commands
 command_metadata=validate_commands(a.command_runtime,repo)
 copy(a.command_runtime/'toybox','bin/touch').chmod(0o755)
 copy(a.command_runtime/'manifest.json','share/build/android-commands/manifest.json')
 copy(a.command_runtime/'NOTICE','share/licenses/android-commands-NOTICE')
if a.getprop_runtime:
 from private_getprop_runtime import validate_getprop
 getprop = validate_getprop(a.getprop_runtime, repo)
 copy(a.getprop_runtime / 'getprop', 'bin/getprop').chmod(0o755)
 copy(a.getprop_runtime / 'libc_bio.so.0', 'lib/private-getprop/libc_bio.so.0')
 copy(a.getprop_runtime / 'NOTICE', 'share/licenses/private-getprop-NOTICE')
 command_metadata['commands'].append('getprop')
 command_metadata['getprop_sha256'] = getprop['binary_sha256']
if 'private-pm/pm' in product_manifest['files']:
 from command_runtime import validate_pm
 pm = validate_pm(a.product / 'private-pm', repo)
 assert pm['binary_sha256'] == product_manifest['files']['private-pm/pm']
 copy(a.product / 'private-pm/pm', 'bin/pm').chmod(0o755)
 copy(a.product / 'private-pm/manifest.json', 'share/build/private-pm/manifest.json')
 command_metadata['commands'].append('pm')
 command_metadata['pm_sha256'] = pm['binary_sha256']
if command_metadata['commands']:
 metadata=json.loads((root/'runtime.json').read_text());metadata['private_commands']=command_metadata
 (root/'runtime.json').write_text(json.dumps(metadata,indent=2)+'\n')

copy(repo/'native/webview/qt-helper/UPSTREAM.md','share/licenses/webview-UPSTREAM.md')
if hardware:copy(repo/'native/hwui/UPSTREAM.md','share/licenses/hwui-UPSTREAM.md')
copy(repo/'native/webview/qt-helper/include/wpe-input.h','share/licenses/wpe-input.h')
write_receipt(root, receipt)
# Normalize only our new component, never an existing phone/runtime directory.
files={};symlinks={}
for path in sorted(root.rglob('*')):
 if path.is_symlink():symlinks[str(path.relative_to(root))]=os.readlink(path)
 elif path.is_dir():path.chmod(0o755)
 elif path.is_file():
  if not str(path.relative_to(root)).startswith(('libexec/','bin/')):path.chmod(0o644)
  files[str(path.relative_to(root))]=dict(sha256=hashlib.sha256(path.read_bytes()).hexdigest(),size=path.stat().st_size,mode=path.stat().st_mode&0o777)
record=dict(schema='saildroid-api28-component-v1',api=28,files=files,symlinks=symlinks,bytes=sum(f['size']for f in files.values()))
(a.output/'manifest.json').write_text(json.dumps(record,indent=2)+'\n')
with tarfile.open(a.output/'component.tar.gz','w:gz')as tar:tar.add(root,arcname='root',recursive=True);tar.add(a.output/'manifest.json',arcname='manifest.json')
print('API28_COMPONENT=packaged|files='+str(len(files))+'|bytes='+str(record['bytes'])+'|sha256='+hashlib.sha256((a.output/'component.tar.gz').read_bytes()).hexdigest())
