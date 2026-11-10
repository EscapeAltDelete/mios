"""Publish only the two installable development binaries after a successful CI run.

A development prerelease is immutable and tied to the exact tested source commit.
The normal hardware-accepted vX.Y release process remains separate.
"""
import hashlib
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import urllib.error
import urllib.parse
import urllib.request

REPO = os.environ["GITHUB_REPOSITORY"]
COMMIT = os.environ["GITHUB_SHA"]
RUN = os.environ["GITHUB_RUN_ID"]
TOKEN = os.environ["MIOS_RELEASE_TOKEN"]
ROOT = Path("build-assets")
NAMES = ("mios.exe", "mios-roothide.deb")
ACCOUNT = "escapealtdelete"
TAG = "dev-" + COMMIT[:12]


def request(path, data=None, method=None, binary=False):
    host = "uploads.github.com" if binary else "api.github.com"
    body = data if binary else (json.dumps(data).encode() if data is not None else None)
    address = "https://" + host + "/" + path
    req = urllib.request.Request(address, data=body, method=method,
        headers={"Authorization": "Bearer " + TOKEN,
                 "Accept": "application/vnd.github+json",
                 "X-GitHub-Api-Version": "2022-11-28",
                 "Content-Type": "application/octet-stream" if binary else "application/json"})
    with urllib.request.urlopen(req, timeout=20) as response:
        raw = response.read()
    return json.loads(raw) if raw else None


def maybe(path):
    try:
        return request(path)
    except urllib.error.HTTPError as error:
        if error.code == 404:
            return None
        raise


assert REPO == "EscapeAltDelete/mios", "Unexpected release repository"
assert re.fullmatch(r"[0-9a-f]{40}", COMMIT) and RUN.isdigit()
assert request("user")["login"].casefold() == ACCOUNT, "Use the owner's release token"

provenance = json.loads((ROOT / "build-provenance.json").read_text(encoding="utf-8-sig"))
assert provenance["repository"] == REPO and provenance["commit"] == COMMIT
assert str(provenance["run_id"]) == RUN, "Mismatched CI build provenance"
checksums = {}
for line in (ROOT / "SHA256SUMS.txt").read_text().splitlines():
    digest, name = line.split("  ", 1)
    assert re.fullmatch(r"[0-9a-f]{64}", digest) and name not in checksums
    checksums[name] = digest
for name in NAMES:
    assert name in checksums
    assert hashlib.sha256((ROOT / name).read_bytes()).hexdigest() == checksums[name]
assert checksums["mios.exe"] == provenance["exe_sha256"]
assert checksums["mios-roothide.deb"] == provenance["deb_sha256"]

prefix = "repos/" + REPO + "/"
reference = maybe(prefix + "git/ref/tags/" + TAG)
if reference is None:
    tag = request(prefix + "git/tags",
        {"tag": TAG, "message": "mios CI development build " + COMMIT,
         "object": COMMIT, "type": "commit",
         "tagger": {"name": "escapealtdelete",
                    "email": "96600150+EscapeAltDelete@users.noreply.github.com",
                    "date": datetime.now(timezone.utc).isoformat()}},
        method="POST")
    reference = request(prefix + "git/refs", {"ref": "refs/tags/" + TAG, "sha": tag["sha"]}, method="POST")
assert reference["object"]["type"] == "tag", "Development tags must be annotated"
tag = request(prefix + "git/tags/" + reference["object"]["sha"])
assert tag["object"]["sha"] == COMMIT and tag["object"]["type"] == "commit"
assert tag["tagger"]["name"] == "escapealtdelete"

release = maybe(prefix + "releases/tags/" + TAG)
if release is not None:
    assert release["tag_name"] == TAG
    assert release["author"]["login"].casefold() == ACCOUNT
    assert not release["draft"] and release["prerelease"], "Never modify published releases"
    assets = {a["name"]: a for a in request(prefix + "releases/" + str(release["id"]) + "/assets")}
    assert set(assets) == set(NAMES), "Published development release has unexpected assets"
    for name in NAMES:
        assert assets[name]["size"] == (ROOT / name).stat().st_size
        assert assets[name]["digest"] == "sha256:" + checksums[name]
    print("Already published immutable development build:", release["html_url"])
else:
    version = Path("VERSION").read_text().strip()
    notes = (
        "**Development preview — not hardware accepted.** These files come from one "
        "successful GitHub Actions run. CI compilation and package tests do not establish "
        "real iPad / Windows GPU, audio, USB or Wi-Fi acceptance.\n\n"
        "Install **mios-roothide.deb** via Sileo; run **mios.exe** on Windows. "
        "The small foreground iPad pairing app is included in the Debian package.\n\n"
        f"Version: `{version}` · Commit: `{COMMIT}` · "
        f"[GitHub Actions evidence](https://github.com/{REPO}/actions/runs/{RUN}).\n\n"
        "Licensing, source and relinking instructions: "
        f"[README](https://github.com/{REPO}/blob/{COMMIT}/README.md), "
        f"[third-party notices](https://github.com/{REPO}/blob/{COMMIT}/THIRD-PARTY-NOTICES.txt), "
        f"[FFmpeg build recipe](https://github.com/{REPO}/blob/{COMMIT}/windows/ffmpeg.ps1). "
        "The corresponding FFmpeg 9.0.2 source is available from the FFmpeg project.\n\n"
        "**SHA-256**\n\n" + "\n".join(f"`{name}`: `{checksums[name]}`" for name in NAMES)
    )
    release = request(prefix + "releases",
        {"tag_name": TAG, "target_commitish": COMMIT,
         "name": f"mios {version} development ({COMMIT[:12]})",
         "body": notes, "draft": True, "prerelease": True,
         "make_latest": "false"}, method="POST")
    assert release["draft"] and release["author"]["login"].casefold() == ACCOUNT
    assert not request(prefix + "releases/" + str(release["id"]) + "/assets")
    for name in NAMES:
        path = prefix + "releases/" + str(release["id"]) + "/assets?name=" + urllib.parse.quote(name)
        asset = request(path, (ROOT / name).read_bytes(), method="POST", binary=True)
        assert asset["size"] == (ROOT / name).stat().st_size
        assert asset["digest"] == "sha256:" + checksums[name]
        assert asset["uploader"]["login"].casefold() == ACCOUNT
    release = request(prefix + "releases/" + str(release["id"]),
        {"draft": False}, method="PATCH")
    assert not release["draft"] and release["prerelease"]
    print("Direct development downloads:", release["html_url"])
