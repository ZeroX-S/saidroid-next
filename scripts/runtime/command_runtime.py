"""Validate the unmodified Toybox input and the separate private package command."""
from pathlib import Path
import hashlib,json,subprocess
def validate_commands(directory,repo):
 m=json.loads((directory/'manifest.json').read_text())
 assert m['schema']=='saildroid-private-commands-v1' and m['commands']==['touch'] and m['source_changes']==[]
 assert m['upstream']==json.loads((repo/'native/commands/toybox-source.json').read_text())
 assert m['architecture']=='AArch64' and 'AArch64'in subprocess.check_output(['readelf','-h',str(directory/'toybox')],text=True)
 assert hashlib.sha256((directory/'toybox').read_bytes()).hexdigest()==m['binary_sha256']
 assert hashlib.sha256((directory/'NOTICE').read_bytes()).hexdigest()==m['notice_sha256']
 return dict(schema=m['schema'],commands=m['commands'],upstream='android-10.0.0_r16',binary_sha256=m['binary_sha256'],scope='All application processes; private PATH prefix, real user privileges')


def validate_pm(directory, repo):
    """Keep the repository command independent of the unmodified Toybox input."""
    metadata = json.loads((directory / 'manifest.json').read_text())
    assert metadata['schema'] == 'saildroid-private-pm-v1'
    assert metadata['architecture'] == 'AArch64'
    binary = directory / 'pm'
    assert not binary.is_symlink() and binary.stat().st_mode & 0o7777 == 0o755
    assert 'AArch64' in subprocess.check_output(['readelf', '-h', binary], text=True)
    for key, path in [('binary', binary), ('source', repo / 'native/commands/private-pm.cpp'),
                      ('header', repo / 'native/host/third_party/json.hpp')]:
        assert hashlib.sha256(path.read_bytes()).hexdigest() == metadata[key + '_sha256']
    return metadata
