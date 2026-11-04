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
names = {'mios.exe', 'mios-licenses.zip', 'ffmpeg-9.0.2.tar.xz',
         'build-provenance.json', 'mios.exe.sigstore.json'}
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
try:
    ref = request(prefix + 'git/ref/tags/v0.1')
except urllib.error.HTTPError as error:
    if error.code != 404:
        raise
    tag = request(prefix + 'git/tags', {'tag': 'v0.1', 'message': 'mios 0.1', 'object': commit,
        'type': 'commit', 'tagger': {'name': 'escapealtdelete',
        'email': '96600150+EscapeAltDelete@users.noreply.github.com',
        'date': datetime.now(timezone.utc).isoformat()}})
    ref = request(prefix + 'git/refs', {'ref': 'refs/tags/v0.1', 'sha': tag['sha']})
assert ref['object']['type'] == 'tag'
tag = request(prefix + 'git/tags/' + ref['object']['sha'])
assert tag['object']['sha'] == commit and tag['object']['type'] == 'commit'
assert tag['tagger']['name'] == 'escapealtdelete'
releases = request(prefix + 'releases?per_page=100')
release = next((r for r in releases if r['tag_name'] == 'v0.1'), None)
if release is None:
    release = request(prefix + 'releases', {'tag_name': 'v0.1', 'target_commitish': commit,
        'name': 'mios 0.1', 'body': Path('RELEASE_NOTES.md').read_text(),
        'draft': True, 'prerelease': True})
assert release['draft'], 'Release is already published; never replace public assets'
assert release['author']['login'].casefold() == 'escapealtdelete'
existing = {a['name']: a for a in request(prefix + 'releases/' + str(release['id']) + '/assets')}
assert set(existing) <= names | {'SHA256SUMS.txt'}
for name in sorted(names | {'SHA256SUMS.txt'}):
    asset = existing.get(name)
    if asset is None:
        asset = request(prefix + 'releases/' + str(release['id']) + '/assets?name=' + name,
                        (root / name).read_bytes(), method='POST', upload=True)
    assert asset['size'] == (root / name).stat().st_size
    assert asset['uploader']['login'].casefold() == 'escapealtdelete'
    assert asset['digest'] == 'sha256:' + hashlib.sha256((root / name).read_bytes()).hexdigest()
published = request(prefix + 'releases/' + str(release['id']), {'draft': False}, method='PATCH')
print(published['html_url'])
