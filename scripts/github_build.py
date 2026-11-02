"""Dispatch a build, download its output, then remove the GitHub run and logs."""
import hashlib
import io
import json
from pathlib import Path
import subprocess
import time
import urllib.error
import urllib.request
import zipfile

base = Path.home() / 'Downloads' / 'mios'
p = subprocess.run(['git','-c','credential.helper=','-c','credential.helper=store','credential','fill'],input='protocol=https\nhost=github.com\nusername=EscapeAltDelete\n\n',text=True,capture_output=True,check=True)
c = dict(line.split('=',1) for line in p.stdout.splitlines() if '=' in line)
class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None
opener = urllib.request.build_opener(NoRedirect)
def api(path, data=None, method=None, binary=False):
    req = urllib.request.Request('https://api.github.com/'+path,
        data=None if data is None else json.dumps(data).encode(), method=method,
        headers={'Authorization':'Bearer '+c['password'],'Accept':'application/vnd.github+json','Content-Type':'application/json'})
    try:
        response = opener.open(req, timeout=30)
    except urllib.error.HTTPError as error:
        if error.code not in (301,302,303,307,308): raise
        # Never forward the GitHub credential to artifact storage.
        response = urllib.request.urlopen(error.headers['Location'], timeout=60)
    with response:
        payload = response.read()
    return payload if binary else json.loads(payload) if payload else None

if api('user')['login'].casefold() != 'escapealtdelete':
    raise SystemExit('Stored credential does not belong to EscapeAltDelete.')
repo = 'repos/EscapeAltDelete/mios/'
sha = subprocess.check_output(['git','-C',str(base/'repo'),'rev-parse','HEAD'],text=True).strip()
if api(repo+'commits/main')['sha'] != sha:
    raise SystemExit('Push the current commit before building.')
api(repo+'actions/workflows/native-probe.yml/dispatches',{'ref':'main'})
run = None
deadline = time.monotonic()+360
while time.monotonic()<deadline:
    runs=api(repo+'actions/runs?per_page=10')['workflow_runs']
    matching=[r for r in runs if r['head_sha']==sha and r['event']=='workflow_dispatch']
    if matching:
        run=matching[0]
        break
    time.sleep(2)
if not run: raise SystemExit('Build dispatch was not found.')
run_id=str(run['id'])
output=base/'artifacts'/run_id
output.mkdir(parents=True,exist_ok=True)
print('GitHub Actions native build:', run_id, flush=True)
try:
    while run['status']!='completed' and time.monotonic()<deadline:
        time.sleep(3)
        run=api(repo+'actions/runs/'+run_id)
    if run['status']!='completed':
        raise SystemExit('Build exceeded six minutes.')
    if run['conclusion']!='success':
        logs=api(repo+'actions/runs/'+run_id+'/logs',binary=True)
        (output/'build-logs.zip').write_bytes(logs)
        raise SystemExit('Build failed; logs saved on host.')
    artifacts=api(repo+'actions/runs/'+run_id+'/artifacts')['artifacts']
    artifact=next(a for a in artifacts if a['name']=='native-probe')
    archive=api(repo+'actions/artifacts/'+str(artifact['id'])+'/zip',binary=True)
    with zipfile.ZipFile(io.BytesIO(archive)) as package:
        executable=package.read('probe')
        consumer=package.read('consumer.metallib')
        capture=package.read('mios-capture')
    (output/'probe').write_bytes(executable)
    (output/'consumer.metallib').write_bytes(consumer)
    (output/'mios-capture').write_bytes(capture)
    windows_artifact=next(a for a in artifacts if a['name']=='windows-hardware')
    windows_archive=api(repo+'actions/artifacts/'+str(windows_artifact['id'])+'/zip',binary=True)
    with zipfile.ZipFile(io.BytesIO(windows_archive)) as package:
        windows=package.read('mios-hardware.exe')
        viewer=package.read('mios-viewer.exe')
    (output/'mios-hardware.exe').write_bytes(windows)
    (output/'mios-viewer.exe').write_bytes(viewer)
    (output/'build.json').write_text(json.dumps({'commit':sha,'run_id':run_id,
        'sha256':hashlib.sha256(executable).hexdigest(),'consumer_sha256':hashlib.sha256(consumer).hexdigest(),
        'windows_sha256':hashlib.sha256(windows).hexdigest(),'viewer_sha256':hashlib.sha256(viewer).hexdigest(),
        'capture_sha256':hashlib.sha256(capture).hexdigest(),'conclusion':run['conclusion']},indent=2))
    print('CI-built probe saved on host:',run_id,flush=True)
finally:
    if run['status']!='completed':
        run=api(repo+'actions/runs/'+run_id)
        if run['status']!='completed':
            api(repo+'actions/runs/'+run_id+'/cancel',method='POST')
            for attempt in range(30):
                time.sleep(1)
                run=api(repo+'actions/runs/'+run_id)
                if run['status']=='completed': break
    if run['status']=='completed':
        api(repo+'actions/runs/'+run_id,method='DELETE')
        print('GitHub build run, logs and artifacts deleted.',flush=True)
    else:
        (output/'cleanup-required.json').write_text(json.dumps({'run_id':run_id}))
        raise SystemExit('GitHub cancellation is still pending; cleanup is required.')
