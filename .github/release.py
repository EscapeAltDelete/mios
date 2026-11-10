"""Publish existing tested binaries; never rebuild during release publication."""
import hashlib
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import urllib.request
import urllib.error

token = os.environ['MIOS_RELEASE_TOKEN']
repository = os.environ['GITHUB_REPOSITORY']
commit = os.environ['SOURCE_COMMIT']
expected = os.environ['EXE_SHA256']
version = Path('VERSION').read_text().strip()
assert re.fullmatch(r'0\.[1-9][0-9]*(?:\.[1-9][0-9]*)?', version) and version != '0.1'
tag_name = 'v' + version
title = 'mios ' + version
notes = Path('RELEASE_NOTES.md').read_text()
assert notes.startswith('# ' + title + '\n'), 'Release notes must describe the selected version'
assert repository == 'EscapeAltDelete/mios'
assert re.fullmatch(r'[0-9a-f]{40}', commit) and re.fullmatch(r'[0-9a-f]{64}', expected)


def request(path, data=None, method=None, upload=False):
    host = 'uploads.github.com' if upload else 'api.github.com'
    body = data if upload else json.dumps(data).encode() if data is not None else None
    req = urllib.request.Request('https://' + host + '/' + path, data=body, method=method,
        headers={'Authorization': 'Bearer ' + token, 'Accept': 'application/vnd.github+json',
                 'Content-Type': 'application/octet-stream' if upload else 'application/json'})
    with urllib.request.urlopen(req, timeout=30) as response:
        payload = response.read()
    return json.loads(payload) if payload else None


assert request('user')['login'].casefold() == 'escapealtdelete'
prefix = 'repos/' + repository + '/'
assert request(prefix + 'commits/main')['sha'] == commit, 'main changed after hardware acceptance'
root = Path('release-assets')
names = {'mios.exe', 'mios-roothide.deb', 'mios-licenses.zip', 'ffmpeg-9.0.2.tar.xz',
         'build-provenance.json'}
checksums = {}
for line in (root / 'SHA256SUMS.txt').read_text().splitlines():
    digest, name = line.split('  ', 1)
    assert name in names and name not in checksums and re.fullmatch(r'[0-9a-f]{64}', digest)
    assert hashlib.sha256((root / name).read_bytes()).hexdigest() == digest
    checksums[name] = digest
assert set(checksums) == names and checksums['mios.exe'] == expected
provenance = json.loads((root / 'build-provenance.json').read_text(encoding='utf-8-sig'))
assert provenance['commit'] == commit and provenance['run_id'] == os.environ['BUILD_RUN']
assert provenance['exe_sha256'] == expected
assert provenance['deb_sha256'] == checksums['mios-roothide.deb']
notes += '\n\n## SHA-256\n\n```text\n' + (root / 'SHA256SUMS.txt').read_text() + '```\n'
notes += '\n## Build provenance\n\n```json\n' + json.dumps(provenance, indent=2) + '\n```\n'
notes += ('\n## Source, licences and relinking\n\n'
    f'[Third-party notices](https://github.com/{repository}/blob/{commit}/THIRD-PARTY-NOTICES.txt), '
    f'[LGPL decoder build instructions](https://github.com/{repository}/blob/{commit}/windows/ffmpeg.ps1), '
    f'[licence texts](https://github.com/{repository}/tree/{commit}/licenses), and '
    f'[relinking documentation](https://github.com/{repository}/blob/{commit}/README.md). '
    'The complete FFmpeg 9.0.2 corresponding source is available from the FFmpeg project.\n')

releases = request(prefix + 'releases?per_page=100')
release = next((r for r in releases if r['tag_name'] == tag_name), None)
assert release is None or release['draft'], 'Published releases and tags are immutable'
try:
    ref = request(prefix + 'git/ref/tags/' + tag_name)
except urllib.error.HTTPError as error:
    if error.code != 404:
        raise
    tag = request(prefix + 'git/tags', {'tag': tag_name, 'message': title, 'object': commit,
        'type': 'commit', 'tagger': {'name': 'escapealtdelete',
        'email': '96600150+EscapeAltDelete@users.noreply.github.com',
        'date': datetime.now(timezone.utc).isoformat()}})
    ref = request(prefix + 'git/refs', {'ref': 'refs/tags/' + tag_name, 'sha': tag['sha']})
assert ref['object']['type'] == 'tag'
tag = request(prefix + 'git/tags/' + ref['object']['sha'])
if tag['object']['sha'] != commit:
    assert release is None, 'Never move a published or drafted release tag'
    assert ref['object']['sha'] == os.environ.get('EXPECTED_PENDING_TAG'), 'The unpublished tag was not explicitly identified'
    assert tag['tagger']['name'] == 'escapealtdelete' and tag['object']['type'] == 'commit'
    tag = request(prefix + 'git/tags', {'tag': tag_name, 'message': title, 'object': commit,
        'type': 'commit', 'tagger': {'name': 'escapealtdelete',
        'email': '96600150+EscapeAltDelete@users.noreply.github.com',
        'date': datetime.now(timezone.utc).isoformat()}})
    ref = request(prefix + 'git/refs/tags/' + tag_name, {'sha': tag['sha'], 'force': True}, method='PATCH')
assert tag['object']['sha'] == commit and tag['object']['type'] == 'commit'
assert tag['tagger']['name'] == 'escapealtdelete'
if release is None:
    release = request(prefix + 'releases', {'tag_name': tag_name, 'target_commitish': commit,
        'name': title, 'body': notes,
        'draft': True, 'prerelease': True})
assert release['draft'], 'Release is already published; never replace public assets'
assert release['author']['login'].casefold() == 'escapealtdelete'
existing = {a['name']: a for a in request(prefix + 'releases/' + str(release['id']) + '/assets')}
# The executable and iPad package are the only direct release downloads.
# Other inputs remain verified CI evidence and source/relinking documentation.
assets = {'mios.exe', 'mios-roothide.deb'}
assert set(existing) <= assets
for name in sorted(assets):
    asset = existing.get(name)
    if asset is None:
        asset = request(prefix + 'releases/' + str(release['id']) + '/assets?name=' + name,
                        (root / name).read_bytes(), method='POST', upload=True)
    assert asset['size'] == (root / name).stat().st_size
    assert asset['uploader']['login'].casefold() == 'escapealtdelete'
    assert asset['digest'] == 'sha256:' + hashlib.sha256((root / name).read_bytes()).hexdigest()
published = request(prefix + 'releases/' + str(release['id']), {'draft': False}, method='PATCH')
print(published['html_url'])
