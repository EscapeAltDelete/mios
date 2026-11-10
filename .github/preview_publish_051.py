"""One-time owner-authorized v0.5.1 preview release of an already passing CI build.

Remove this script and its workflow after publishing. Never change a published tag.
"""
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import urllib.error
import urllib.parse
import urllib.request

REPOSITORY = "EscapeAltDelete/mios"
COMMIT = "57d719387b3b2cfc988dfa3e99435cd19ed50ac2"
BUILD_RUN = "42747207278"
TAG = "v0.5.1"
FILES = ("mios.exe", "mios-roothide.deb")
TOKEN = os.environ["MIOS_RELEASE_TOKEN"]
ROOT = Path("release-assets")


def api(path, data=None, *, method=None, upload=False):
    host = "uploads.github.com" if upload else "api.github.com"
    payload = data if upload else json.dumps(data).encode() if data is not None else None
    req = urllib.request.Request(
        f"https://{host}/{path}", data=payload, method=method,
        headers={"Authorization": "Bearer " + TOKEN,
                 "Accept": "application/vnd.github+json",
                 "X-GitHub-Api-Version": "2022-11-28",
                 "Content-Type": "application/octet-stream" if upload else "application/json"})
    with urllib.request.urlopen(req, timeout=45) as response:
        body = response.read()
    return json.loads(body) if body else None


def find(path):
    try:
        return api(path)
    except urllib.error.HTTPError as exc:
        if exc.code != 404:
            raise
        return None


assert os.environ["GITHUB_REPOSITORY"] == REPOSITORY
assert Path("VERSION").read_text().strip() == "0.5.1"
assert api("user")["login"].casefold() == "escapealtdelete"
prefix = f"repos/{REPOSITORY}/"
build = api(prefix + f"actions/runs/{BUILD_RUN}")
assert build["head_sha"] == COMMIT and build["conclusion"] == "success"
assert build["repository"]["full_name"] == REPOSITORY
assert build["path"] == ".github/workflows/build.yml"
notes = Path("RELEASE_NOTES.md").read_text(encoding="utf-8")
assert notes.startswith("# mios 0.5.1\n")
assert "acceptance remains pending" in notes
checksums = {}
for name in FILES:
    file = ROOT / name
    assert file.is_file() and file.stat().st_size > 100_000, "Missing verified binary " + name
    checksums[name] = hashlib.sha256(file.read_bytes()).hexdigest()
artifacts = api(prefix + f"actions/runs/{BUILD_RUN}/artifacts")["artifacts"]
matching = {x["name"]: x for x in artifacts}
assert set(matching) == set(FILES), "Source CI run must contain exactly two binary artifacts"
for name, digest in checksums.items():
    assert matching[name]["digest"] == "sha256:" + digest, "Source artifact digest mismatch: " + name
    print("Verified source binary:", name, digest)

reference = find(prefix + "git/ref/tags/" + TAG)
if reference:
    assert reference["object"]["type"] == "tag"
    tag = api(prefix + "git/tags/" + reference["object"]["sha"])
    assert tag["object"]["sha"] == COMMIT
else:
    tag = api(prefix + "git/tags", {
        "tag": TAG, "message": "mios 0.5.1 — iPhone capture development preview",
        "object": COMMIT, "type": "commit",
        "tagger": {"name": "escapealtdelete",
                   "email": "96600150+EscapeAltDelete@users.noreply.github.com",
                   "date": datetime.now(timezone.utc).isoformat()}}, method="POST")
    api(prefix + "git/refs",
        {"ref": "refs/tags/" + TAG, "sha": tag["sha"]}, method="POST")

release = find(prefix + "releases/tags/" + TAG)
if release is None:
    release = api(prefix + "releases", {
        "tag_name": TAG, "target_commitish": COMMIT,
        "name": "mios 0.5.1",
        "body": notes.removeprefix("# mios 0.5.1\n").strip(),
        "draft": True, "prerelease": True, "make_latest": "false"}, method="POST")
else:
    assert release["draft"] and release["tag_name"] == TAG, "Published release is immutable"
assert release["author"]["login"].casefold() == "escapealtdelete"
assets = {a["name"]: a for a in api(prefix + f"releases/{release['id']}/assets")}
assert set(assets).issubset(FILES)
for name in FILES:
    if name not in assets:
        data = (ROOT / name).read_bytes()
        path = prefix + f"releases/{release['id']}/assets?name=" + urllib.parse.quote(name)
        assets[name] = api(path, data, method="POST", upload=True)
    asset = assets[name]
    assert asset["size"] == (ROOT / name).stat().st_size
    assert asset.get("digest") == "sha256:" + checksums[name]
    assert asset["uploader"]["login"].casefold() == "escapealtdelete"
published = api(prefix + f"releases/{release['id']}", {"draft": False}, method="PATCH")
assert published["tag_name"] == TAG and published["prerelease"] and not published["draft"]
print("Published 0.5.1 preview with two direct assets:", published["html_url"])
