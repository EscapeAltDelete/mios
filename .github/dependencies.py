"""Build pinned TLS/SRTP static libraries inside GitHub Actions."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import urllib.request

assert os.environ.get('GITHUB_ACTIONS') == 'true', 'Compilation belongs in GitHub Actions'
root = Path.home() / 'Downloads/mios/security'
root.mkdir(parents=True, exist_ok=True)
install = root / 'install'
target = sys.argv[1]
if (install / 'complete').is_file():
    sys.exit(0)
sources = [
    ('openssl-3.5.9', 'https://github.com/openssl/openssl/releases/download/openssl-3.5.9/openssl-3.5.9.tar.gz',
     '603f5602e2eef00d77fbd429d34dcd5822bb301757a1bc9cdb24c670f1eb859a'),
    ('libsrtp-2.8.1', 'https://github.com/cisco/libsrtp/archive/refs/tags/v2.8.1.tar.gz',
     'ef5569220749529d778013aae1178391d972570a2b4f7288dda22effa875b07c'),
]
for name, url, expected in sources:
    archive = root / (name + '.tar.gz')
    if not archive.exists():
        with urllib.request.urlopen(url, timeout=60) as response:
            archive.write_bytes(response.read())
    assert hashlib.sha256(archive.read_bytes()).hexdigest() == expected, 'Security dependency hash mismatch'
    with tarfile.open(archive) as package:
        package.extractall(root, filter='data')

def run(*args, cwd=root):
    subprocess.run(args, cwd=cwd, check=True)

openssl = root / 'openssl-3.5.9'
run('perl', 'Configure', 'VC-WIN64A' if target == 'windows' else 'ios64-xcrun',
    'no-shared', 'no-tests', 'no-apps', 'no-module', 'no-dso', 'no-legacy', 'no-asm' if target == 'windows' else '-miphoneos-version-min=17.0',
    '--prefix=' + str(install), '--libdir=lib', cwd=openssl)
run('nmake' if target == 'windows' else 'make', *([] if target == 'windows' else ['-j4']), cwd=openssl)
run('nmake' if target == 'windows' else 'make', 'install_sw', cwd=openssl)
options = ['-DBUILD_SHARED_LIBS=OFF', '-DLIBSRTP_TEST_APPS=OFF', '-DBUILD_TESTING=OFF',
           '-DCMAKE_INSTALL_PREFIX=' + str(install), '-DCMAKE_BUILD_TYPE=Release']
if target == 'windows':
    options += ['-DENABLE_OPENSSL=OFF', '-G', 'NMake Makefiles', '-DCMAKE_POLICY_DEFAULT_CMP0091=NEW',
                '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded']
else:
    options += ['-DCMAKE_SYSTEM_NAME=iOS', '-DCMAKE_OSX_ARCHITECTURES=arm64', '-DCMAKE_OSX_SYSROOT=iphoneos',
                '-DCMAKE_OSX_DEPLOYMENT_TARGET=17.0', '-DCMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED=NO',
                '-DENABLE_OPENSSL=ON', '-DOPENSSL_INCLUDE_DIR=' + str(install / 'include'),
                '-DOPENSSL_CRYPTO_LIBRARY=' + str(install / 'lib/libcrypto.a'),
                '-DOPENSSL_SSL_LIBRARY=' + str(install / 'lib/libssl.a')]
run('cmake', '-S', str(root / 'libsrtp-2.8.1'), '-B', str(root / 'srtp-build'), *options)
run('cmake', '--build', str(root / 'srtp-build'), '--config', 'Release', '--parallel', '4')
run('cmake', '--install', str(root / 'srtp-build'), '--config', 'Release')
(install / 'complete').write_text('OpenSSL3.5.9/libsrtp2.8.1 ' + target)
