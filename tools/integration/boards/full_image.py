"""Assemble an isolated full-product disk from a Buildroot base without mounting it."""
from pathlib import Path
import hashlib
import json
import re
import shutil
import subprocess as sp
import sys

root = Path(__file__).resolve().parents[3]
arch = sys.argv[1]
assert arch in ('arm32', 'arm64')
base = Path.home() / 'embedded' / ('output-' + arch)
b = root / 'build/p1full' / arch
sdk = b/'sdk'
target = base/'target'
sysroot = b/'sysroot'
cross = base/'host/bin'/('arm-linux' if arch == 'arm32' else 'aarch64-linux')
sp.run(['cmake', '--install', b/'app', '--prefix', sdk], check=True, stdout=sp.DEVNULL)
cli = sdk/'bin/pangu_agent_cli'
from cli_layout import verify
verify(cli, b/'cli.order')
cli_dynamic = sp.check_output([str(cross)+'-readelf', '-d', cli], text=True)
if '(RELR)' not in cli_dynamic:
    raise RuntimeError('board CLI missing packed relative relocations')
stage = b/'overlay'
stage.mkdir(exist_ok=True)
def stripped(src, name):
    dst = stage/name
    sp.run([str(cross)+'-strip', '--strip-unneeded', '-o', dst, src], check=True)
    dst.chmod(0o755)
    return dst

def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()

overlay = {'/usr/bin/pangu':stripped(cli, 'pangu'),
           '/usr/bin/board-agent':stripped(b/'app/pangu_agent_profile', 'board-agent'),
           '/usr/bin/measure':b/'measure',
           '/usr/bin/curl':stripped(sysroot/'usr/bin/curl','curl'),
           '/etc/ssl/certs/ca-certificates.crt':Path('/etc/ssl/certs/ca-certificates.crt')}
queue = [overlay['/usr/bin/pangu']]
libraries = {}
while queue:
    path = queue.pop()
    elf = sp.check_output(['readelf', '-ld', path], text=True)
    names = re.findall(r'Shared library: \[(.*?)\]', elf)
    names += re.findall(r'Requesting program interpreter: /lib/(.*?)\]', elf)
    if path == overlay['/usr/bin/pangu'] and 'libgcc_s.so.1' in names:
        raise RuntimeError('unexpected dynamic unwinder in static runtime build')
    if path == overlay['/usr/bin/pangu'] and 'PANGU_SERVICES_CURL_LAZY:BOOL=ON' in (b/'app/CMakeCache.txt').read_text():
        if any(name.startswith('libcurl.') for name in names):
            raise RuntimeError('libcurl unexpectedly loaded on startup')
        names.append('libcurl.so.4')
    if path == overlay['/usr/bin/pangu'] and 'PANGU_SERVICES_CRYPTO_LAZY:BOOL=ON' in (b/'app/CMakeCache.txt').read_text():
        if any(name.startswith('libcrypto.') for name in names):
            raise RuntimeError('libcrypto unexpectedly loaded on startup')
        names.append('libcrypto.so.3')
    if path == overlay['/usr/bin/pangu'] and 'PANGU_AGENT_SQLITE_LAZY:BOOL=ON' in (b/'app/CMakeCache.txt').read_text():
        if 'libsqlite3.so.0' in names:
            raise RuntimeError('SQLite unexpectedly loaded on startup')
        names.append('libsqlite3.so.0')
    if path == overlay['/usr/bin/pangu'] and 'PANGU_SERVICES_LAZY_GIT2:BOOL=ON' in (b/'app/CMakeCache.txt').read_text():
        if any(name.startswith('libgit2.') for name in names):
            raise RuntimeError('libgit2 unexpectedly loaded on startup')
        names.append('libgit2.so.1.9')
    for name in names:
        candidates = [target/'lib'/name, target/'usr/lib'/name]
        if name.startswith('libcurl') or not any(p.is_file() for p in candidates):
            source = (sysroot/'usr/lib'/name).resolve(strict=True)
            if arch == 'arm64' and name in ('libcrypto.so.3', 'libssl.so.3', 'libcurl.so.4'):
                dynamic = sp.check_output([str(cross)+'-readelf', '-d', source], text=True)
                if '(RELR)' not in dynamic:
                    raise RuntimeError('rebuild ARM64 TLS libraries without --repack for DT_RELR')
                if name in ('libcrypto.so.3', 'libssl.so.3') and (
                        '(GNU_HASH)' not in dynamic or '(HASH)' in dynamic):
                    raise RuntimeError('rebuild ARM64 OpenSSL without --repack for GNU hash')
            dst = '/usr/lib/' + source.name
            file = stripped(source,source.name)
            overlay[dst] = file
            if name != source.name and not (target/'usr/lib'/name).is_symlink():
                overlay['/usr/lib/'+name] = 'symlink '+source.name
        else:
            file = next(p for p in candidates if p.is_file()).resolve()
            dst = '/'+str(file.relative_to(target))
        if dst not in libraries:
            libraries[dst] = dict(bytes=file.stat().st_size,sha256=digest(file))
            queue.append(file)
symbols = sp.check_output([str(cross)+'-nm', '--defined-only', cli], text=True)
if ' __cxa_throw' in symbols or any('libstdc++' in name or 'libc++' in name for name in libraries):
    raise RuntimeError('unexpected C++ runtime in board CLI')
if ' pcre2_compile_8' not in symbols or ' pg_schema_check' not in symbols:
    raise RuntimeError('missing C17 schema validator or static PCRE2')
static_small = 'PANGU_STATIC_SYSTEM_LIBS:BOOL=ON' in (b/'app/CMakeCache.txt').read_text()
small = ['libpcre2','libexpat','libyaml','libuv','libutf8proc']
if static_small:
    embedded = [name for name in libraries if any(name.startswith(lib) for lib in small)]
    if embedded:
        raise RuntimeError('static small-library build retained shared dependency '+embedded[0])
    small = []
# A static decoder is counted in libcurl. Check the actual link output
# before stripping, since the decoder is intentionally hidden from plugins.
curl_lib = sysroot/'usr/lib/libcurl.so.4'
symbols = sp.check_output([str(cross)+'-nm', '--defined-only', curl_lib], text=True)
if not re.search(r' [tT] ZSTD_decompressStream$', symbols, re.M):
    raise RuntimeError('embedded libcurl missing static Zstd decoder')
encoder = sp.check_output([str(cross)+'-nm', '--defined-only', cli], text=True)
if not re.search(r' [tT] ZSTD_compress$', encoder, re.M):
    raise RuntimeError('installed CLI missing static Codex Zstd encoder')
if any(name.startswith('libzstd.') for name in libraries):
    raise RuntimeError('unexpected second Zstd runtime')
for required in ['libgit2','libcrypto','libssl',
                 'libcurl','libsqlite3','libc.so', *small]:
    if not any(required in name for name in libraries):
        raise RuntimeError('missing runtime dependency '+required)
installed = {str(p.relative_to(sdk)):p.stat().st_size for p in sdk.rglob('*')
             if p.is_file() and not p.is_symlink()}
ca = overlay['/etc/ssl/certs/ca-certificates.crt'].stat().st_size
shared = sum(row['bytes'] for row in libraries.values())
size = overlay['/usr/bin/pangu'].stat().st_size
report = dict(sdk_files=installed,libraries=libraries,installed_bytes=sum(installed.values()),
              shared_bytes=shared,cli_bytes=cli.stat().st_size,stripped_cli_bytes=size,
              sdk_with_shared_bytes=sum(installed.values())+shared,ca_bytes=ca,
              runtime_with_ca_bytes=size+ca+shared,cli_sha256=digest(overlay['/usr/bin/pangu']))
report['order_sha256'] = digest(b/'cli.order')
disk = b/'full.ext2'
shutil.copyfile(base/'images/rootfs.ext2',disk)
sp.run(['e2fsck','-pf',disk],check=True)
sp.run(['resize2fs',disk,'512M'],check=True)
ops = []
for directory in ['/etc/ssl','/etc/ssl/certs']:
    if not (target/directory[1:]).exists():
        ops.append('mkdir '+directory)
for dst, src in overlay.items():
    if (target/dst[1:]).exists():
        ops.append('rm '+dst)
    if isinstance(src,str):
        ops.append('symlink '+dst+' '+src.split()[1])
    else:
        ops.append(f'write "{src}" {dst}')
        mode = '100644' if dst.endswith('.crt') else '100755'
        ops.append(f'set_inode_field {dst} mode 0{mode}')
result = sp.run(['debugfs','-w','-f','-',disk],input='\n'.join(ops)+'\n',
                text=True,capture_output=True,check=True)
if len(result.stderr.splitlines())>1:
    raise RuntimeError(result.stderr)
sp.run(['e2fsck','-fn',disk],check=True)
report['disk_sha256'] = digest(disk)
report['kernel_sha256'] = digest(base/'images'/('Image' if arch=='arm64' else 'zImage'))
(b/'size.json').write_text(json.dumps(report,indent=2)+'\n')
print(arch,report['runtime_with_ca_bytes'],report['sdk_with_shared_bytes'])
