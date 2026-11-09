"""Produce a deterministic RootHide Debian archive; dpkg applies RootHide signing/path hooks."""
import io
import os
from pathlib import Path, PurePosixPath
import subprocess
import tarfile

assert os.environ.get('GITHUB_ACTIONS') == 'true', 'Release packaging belongs in GitHub Actions'
root = Path(__file__).resolve().parent.parent
build = Path.home() / 'Downloads/mios/build'
epoch = int(subprocess.check_output(['git', 'show', '-s', '--format=%ct', 'HEAD'], text=True))
version = (root / 'VERSION').read_text().strip()

def archive(files, directories=None):
    directories = dict(directories or {})
    for name in [name for name, _, _ in files] + list(directories):
        for parent in PurePosixPath(name).parents:
            directories.setdefault(str(parent), 0o755)
    entries = [(name, None, directories[name]) for name in sorted(directories, key=lambda name: (len(PurePosixPath(name).parts), name))] + files
    stream = io.BytesIO()
    with tarfile.open(fileobj=stream, mode='w:xz', format=tarfile.USTAR_FORMAT) as output:
        for name, data, mode in entries:
            info = tarfile.TarInfo('./' if name == '.' else './' + name)
            info.uid = info.gid = 0
            info.uname = 'root'
            info.gname = 'wheel'
            info.type = tarfile.DIRTYPE if data is None else tarfile.REGTYPE
            info.mode, info.mtime, info.size = mode, epoch, 0 if data is None else len(data)
            output.addfile(info, None if data is None else io.BytesIO(data))
    return stream.getvalue()

control = []
for name in ['control', 'postinst', 'prerm', 'postrm']:
    data = (root / 'package' / name).read_bytes().replace(b'@VERSION@', version.encode())
    control.append((name, data, 0o644 if name == 'control' else 0o755))
payload = [('usr/libexec/mios-service', (build / 'mios-capture').read_bytes(), 0o755),
           ('Library/LaunchDaemons/com.escapealtdelete.mios.plist', (root / 'package/com.escapealtdelete.mios.plist').read_bytes(), 0o644),
           ('Applications/MiosPair.app/MiosPair', (build / 'MiosPair').read_bytes(), 0o755),
           ('Applications/MiosPair.app/Info.plist',
            (root / 'package/MiosPair-Info.plist').read_bytes().replace(b'@VERSION@', version.encode()), 0o644)]
for name in ['LICENSE', 'THIRD-PARTY-NOTICES.txt']:
    payload.append(('usr/share/doc/mios/' + name, (root / name).read_bytes(), 0o644))
for path in sorted((root / 'licenses').glob('*')):
    payload.append(('usr/share/doc/mios/licenses/' + path.name, path.read_bytes(), 0o644))
with (build / 'mios-roothide.deb').open('wb') as output:
    output.write(b'!<arch>\n')
    for name, data in [('debian-binary', b'2.0\n'), ('control.tar.xz', archive(control)),
                       ('data.tar.xz', archive(payload, {'var/lib/mios': 0o700, 'var/mp': 0o755}))]:
        header = f'{name + "/":<16}{epoch:<12}{0:<6}{0:<6}{0o100644:<8o}{len(data):<10}`\n'.encode('ascii')
        assert len(header) == 60
        output.write(header + data + (b'\n' if len(data) % 2 else b''))
