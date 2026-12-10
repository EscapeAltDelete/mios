"""Inspect the complete Debian archive and unpack it with real dpkg in an isolated root."""
import hashlib
import io
import plistlib
import os
from pathlib import Path, PurePosixPath
import signal
import stat
import subprocess
import sys
import tarfile
import tempfile
import time

assert os.environ.get('GITHUB_ACTIONS') == 'true'
started = time.monotonic()
deadline = started + 14

def expired(*_):
    raise TimeoutError('Package validation exceeded its cleanup reserve')

signal.signal(signal.SIGALRM, expired)
signal.alarm(15)
package = Path(sys.argv[1]).resolve()
expected_capture = Path(sys.argv[2]).read_text(encoding="ascii").strip()
root = Path(__file__).resolve().parent.parent

def run(*args):
    return subprocess.check_output(args, timeout=max(.1, deadline - time.monotonic()))

with tarfile.open(fileobj=io.BytesIO(run('dpkg-deb', '--fsys-tarfile', str(package)))) as archive:
    entries = archive.getmembers()
    paths = {}
    for entry in entries:
        path = PurePosixPath(entry.name)
        assert not path.is_absolute() and '..' not in path.parts
        name = str(path)
        assert name not in paths and entry.uid == entry.gid == 0
        assert entry.isdir() or entry.isfile(), 'No symlinks or special nodes belong in this package'
        for parent in path.parents:
            assert str(parent) in paths and paths[str(parent)].isdir(), f'Missing preceding directory: {parent}'
        paths[name] = entry
        assert stat.S_IMODE(entry.mode) == (0o700 if name == 'var/lib/mios' else 0o755 if entry.isdir() or name in ('usr/libexec/mios-service', 'Applications/MiosPair.app/MiosPair') else 0o644)
    assert paths['var/lib/mios'].isdir()
    assert paths['var/mp'].isdir()
    assert set(name for name, entry in paths.items() if entry.isfile()) == {
        'usr/libexec/mios-service', 'Library/LaunchDaemons/com.escapealtdelete.mios.plist',
        'Applications/MiosPair.app/MiosPair', 'Applications/MiosPair.app/Info.plist',
        'usr/share/doc/mios/LICENSE', 'usr/share/doc/mios/THIRD-PARTY-NOTICES.txt',
        *('usr/share/doc/mios/licenses/' + path.name for path in (root / 'licenses').iterdir() if path.is_file()),
    }
    assert archive.extractfile(paths['usr/share/doc/mios/LICENSE']).read() == (root / 'LICENSE').read_bytes()
    with archive.extractfile(paths['usr/libexec/mios-service']) as capture:
        assert hashlib.file_digest(capture, 'sha256').hexdigest() == expected_capture
    app_info = plistlib.loads(archive.extractfile(paths['Applications/MiosPair.app/Info.plist']).read())
    assert app_info['CFBundleIdentifier'] == 'com.escapealtdelete.miospair'
    assert app_info['CFBundleExecutable'] == 'MiosPair'
    assert app_info['CFBundlePackageType'] == 'APPL'
    assert app_info['CFBundleShortVersionString'] == (root / 'VERSION').read_text().strip()
    assert app_info['MinimumOSVersion'] == '17.0'
    assert app_info['UIDeviceFamily'] == [1, 2]
    assert app_info['LSRequiresIPhoneOS'] is True

with tarfile.open(fileobj=io.BytesIO(run('dpkg-deb', '--ctrl-tarfile', str(package)))) as archive:
    entries = {str(PurePosixPath(entry.name)): entry for entry in archive.getmembers()}
    assert set(entries) == {'.', 'control', 'postinst', 'prerm', 'postrm'}
    for name in ('postinst', 'prerm', 'postrm'):
        entry = entries[name]
        assert entry.isfile() and entry.mode == 0o755 and entry.uid == entry.gid == 0
        assert archive.extractfile(entry).read() == (root / 'package' / name).read_bytes()
        run('sh', '-n', str(root / 'package' / name))
    expected = (root / 'package/control').read_text().replace('@VERSION@', (root / 'VERSION').read_text().strip())
    assert archive.extractfile(entries['control']).read().decode() == expected
    assert run('dpkg-deb', '--field', str(package), 'Architecture').strip() == b'iphoneos-arm64e'

base = Path(os.environ['MIOS_PACKAGE_TEST_ROOT']).resolve()
base.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix='unpack-', dir=base) as temporary:
    target = Path(temporary)
    target.chmod(0o755)
    database = target / 'var/lib/dpkg'
    database.mkdir(parents=True)
    (database / 'status').touch()
    run('dpkg', '--root=' + str(target), '--force-architecture', '--unpack', str(package))
    for name, entry in paths.items():
        installed = target / name
        assert installed.is_dir() if entry.isdir() else installed.is_file()
        assert stat.S_IMODE(installed.stat().st_mode) == stat.S_IMODE(entry.mode)
    assert (target / 'usr/share/doc/mios/LICENSE').read_bytes() == (root / 'LICENSE').read_bytes()
    assert (target / 'var/lib/mios').stat().st_uid == 0
    assert (target / 'Applications/MiosPair.app/MiosPair').is_file()
signal.alarm(0)
assert time.monotonic() - started < 17
print('Complete archive, parent ordering, ownership/modes, control/dependencies, script syntax and real dpkg unpack passed.')
print('RootHide configuration, service startup and package-manager lifecycle still require actual-device acceptance.')
