"""Linux Release CLI comparison. Run after sourcing build/p1session/env."""
import hashlib
import http.server
import json
import os
import platform
from pathlib import Path
import re
import signal
import statistics
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
BASE = ROOT / 'build/claw'
APP = Path(os.environ.get('PANGU_CLAW_BUILD', ROOT/'build/p1session')).resolve()
LIB = Path(os.environ.get('PANGU_CLAW_LIB', ROOT/'build/libgit2-prefix/lib')).resolve()
STAGE = Path(os.environ.get('PANGU_CLAW_STAGE', BASE)).resolve()
PINS = {'nullclaw': '5f1cade05c19b6ecdfb9565ae3305e892e484da9',
        'zeroclaw': '405c81fac7239a808bf00ebbb6b06d4d6c5483bb'}
BIN = {'pangu': APP / 'src/agent/pangu_agent_cli',
       'nullclaw': BASE / 'install/bin/nullclaw',
       'zeroclaw': BASE / 'target/release/zeroclaw'}
PROMPT = 'Reply with the benchmark response only.'
MODEL = 'deepseek-chat'


class Endpoint(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        stamp = time.monotonic_ns()
        data = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.server.calls.append((stamp, data.get('model'), self.path,
                                  PROMPT in str(data.get('messages', [])[-1:])))
        content = {'role': 'assistant', 'content': self.server.proof}
        stream = data.get('stream', False)
        reply = dict(id='chatcmpl-local', model=MODEL, created=1,
                     object='chat.completion.chunk' if stream else 'chat.completion',
                     choices=[{'index': 0, 'finish_reason': 'stop',
                               'delta' if stream else 'message': content}],
                     usage=dict(prompt_tokens=10, completion_tokens=4, total_tokens=14))
        body = json.dumps(reply)
        if stream:
            body = 'data: ' + body + '\n\ndata: [DONE]\n\n'
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream' if stream else 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body.encode())


def setup(name, home, url):
    env = dict(HOME=str(home), PATH='/usr/local/bin:/usr/bin:/bin', LANG='C.UTF-8',
               TERM='dumb', NO_COLOR='1')
    if name == 'pangu':
        env.update(DEEPSEEK_API_KEY='fixture', PANGU_DEEPSEEK_ENDPOINT=url+'/chat/completions',
                   LD_LIBRARY_PATH=str(LIB))
        return env, ['create', 'session', '--agent-dir', 'agent', '--cwd', str(home),
                     '--prompt', PROMPT]
    config = home / ('.' + name)
    config.mkdir()
    if name == 'nullclaw':
        provider = 'custom:' + url
        settings = {'models': {'providers': {provider: {'api_key': 'fixture'}}}}
        (config/'config.json').write_text(json.dumps(settings))
        (config/'workspace').mkdir()
        return env, ['agent', '--provider', provider, '--model', MODEL, '-m', PROMPT]
    (config/'config.toml').write_text(f'''schema_version = 4
[providers.models.custom.local]
uri = "{url}"
model = "{MODEL}"
api_key = "fixture"
[agents.local]
model_provider = "custom.local"
risk_profile = "supervised"
[risk_profiles.supervised]
level = "supervised"
workspace_only = true
''')
    return env, ['agent', '-a', 'local', '-m', PROMPT]


def run(name, binary, server, mode, probe=False):
    with tempfile.TemporaryDirectory(dir=BASE) as tmp:
        wd = Path(tmp)
        env, args = setup(name, wd, f'http://127.0.0.1:{server.server_port}/v1')
        if probe:
            wrapper = wd / 'curl'
            wrapper.write_text('#!/bin/sh\n: > "$HOME/curl-used"\nexec /usr/bin/curl "$@"\n')
            wrapper.chmod(0o755)
            env['PATH'] = str(wd) + ':' + env['PATH']
        server.calls = []
        server.proof = 'OK_' + os.urandom(8).hex()
        if mode == 'help':
            args = ['--help']
        with subprocess.Popen([BASE/'observer', binary, *args], env=env, cwd=wd,
                              stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, start_new_session=True) as child:
            try:
                output = child.communicate(timeout=30)[0]
            except subprocess.TimeoutExpired:
                os.killpg(child.pid, signal.SIGKILL)
                child.communicate()
                raise
        text, mark, counters = output.decode(errors='replace').rpartition('CLAW_OBSERVER ')
        if not mark:
            raise ValueError((name, text[-300:]))
        start, end, peak = map(int, counters.split())
        status = child.returncode
        row = dict(exit=status, elapsed_ms=(end-start)/1e6, peak_kib=peak)
        if mode == 'help':
            if status or 'usage' not in text.lower() or server.calls:
                raise ValueError((name, text[-500:]))
        else:
            calls = server.calls
            if (status or len(calls) != 1 or calls[0][1:] != (MODEL, '/v1/chat/completions', True)
                    or server.proof not in text):
                raise ValueError((name, calls, text[-600:]))
            row['request_ms'] = (calls[0][0]-start)/1e6
        if probe:
            return (wd/'curl-used').exists()
        return row


def lazy_curl_closure(binary, server):
    """Measure the actual libcurl provider selected by a network run.

    Keep LD_DEBUG outside timed runs. Use the same local success fixture to
    avoid triggering connection retries against a closed port.
    The provider and its shared-library dependencies remain part of the full
    runtime closure even though they are correctly absent at process startup.
    """
    with tempfile.TemporaryDirectory(dir=BASE) as wd:
        server.calls = []
        server.proof = 'OK_' + os.urandom(8).hex()
        env, args = setup('pangu', Path(wd), f'http://127.0.0.1:{server.server_port}/v1')
        env['LD_DEBUG'] = 'libs'
        probe = subprocess.run([binary, *args], cwd=wd, env=env,
                               stdin=subprocess.DEVNULL, capture_output=True,
                               text=True, timeout=30, check=True)
        if len(server.calls) != 1 or server.proof not in probe.stdout:
            raise ValueError('lazy curl probe did not complete the local turn')
        found = re.findall(r'calling init: (/\S*libcurl[.]so[.]4(?:[.]\d+)*)\s',
                           probe.stderr)
        if not found:
            raise ValueError(('lazy curl provider not observed', probe.stderr[-1000:]))
        lib = str(Path(found[-1]).resolve(strict=True))
        runtime = {'PATH': '/usr/local/bin:/usr/bin:/bin',
                   'LD_LIBRARY_PATH': str(LIB)}
        deps = subprocess.check_output(['ldd', lib], env=runtime, text=True)
        if 'not found' in deps:
            raise ValueError(deps)
        files = {Path(lib)}
        files.update(Path(p).resolve() for p in re.findall(r'(/\S+) \(0x', deps))
        return files


def compare(names):
    cache = (APP/'CMakeCache.txt').read_text().splitlines()
    required = set("""AGENT_CODEMODE_ADAPTER AGENT_PI_COMPACTION AGENT_SQLITE
        BUILD_AGENT BUILD_SERVICES BUILD_TUI SERVICES_DYNAMIC SERVICES_MCP
        SERVICES_MCP_HTTP SERVICES_MODELS SERVICES_NETWORK SERVICES_RESOURCES
        SERVICES_SCHEMA SERVICES_SNAPSHOT SERVICES_TOOLS""".split())
    missing = [k for k in required if f'PANGU_{k}:BOOL=ON' not in cache]
    if missing or 'CMAKE_BUILD_TYPE:STRING=Release' not in cache:
        raise ValueError(('full Release required', missing))
    result = {}
    closure_paths = {}
    for name in names:
        if name in PINS:
            repo = ROOT/'references'/name
            if subprocess.check_output(['git','status','--porcelain'],cwd=repo):
                raise ValueError('modified reference: '+name)
            if subprocess.check_output(['git','rev-parse','HEAD'],cwd=repo,text=True).strip() != PINS[name]:
                raise ValueError(name)
        STAGE.mkdir(parents=True, exist_ok=True)
        target = STAGE/name
        subprocess.run(['strip', '--strip-unneeded', '-o', target, BIN[name]], check=True)
        target.chmod(0o755)
        runtime = {'PATH':'/usr/local/bin:/usr/bin:/bin'}
        if name == 'pangu':
            runtime['LD_LIBRARY_PATH'] = str(LIB)
        deps = subprocess.run(['ldd', target], capture_output=True, text=True, env=runtime)
        if 'not found' in deps.stdout or (deps.returncode and 'not a dynamic executable' not in deps.stderr):
            raise ValueError(deps.stdout + deps.stderr)
        files = {Path(p).resolve() for p in re.findall(r'(/\S+) \(0x', deps.stdout)}
        startup_bytes = target.stat().st_size + sum(p.stat().st_size for p in files)
        if name == 'pangu' and 'PANGU_AGENT_SQLITE_LAZY:BOOL=ON' in cache:
            if any(p.name.startswith('libsqlite3.') for p in files):
                raise ValueError('SQLite linked at startup')
            # Confirm the actual runtime provider. Keep it and its dependencies
            # in both full-size gates even though the normal run never loads it.
            with tempfile.TemporaryDirectory(dir=BASE) as wd:
                probe = subprocess.run([target,'create','db','--sqlite','--demo','probe',
                                        '--agent-dir','agent'], cwd=wd, check=True,
                                       env={**runtime,'LD_DEBUG':'libs','HOME':wd},
                                       capture_output=True, text=True)
                lib, = re.findall(r'calling init: (/\S+/libsqlite3[.]so[.]0)\s', probe.stderr)
                files.add(Path(lib).resolve(strict=True))
                deps = subprocess.check_output(['ldd',lib], env=runtime, text=True)
                if 'not found' in deps:
                    raise ValueError(deps)
                files.update(Path(p).resolve() for p in re.findall(r'(/\S+) \(0x', deps))
        closure_paths[name] = files
        result[name] = dict(startup_elf_bytes=startup_bytes, commit=PINS.get(name), sha256=hashlib.sha256(target.read_bytes()).hexdigest(),
                            binary_bytes=target.stat().st_size,
                            elf_bytes=target.stat().st_size+sum(p.stat().st_size for p in files),
                            libraries={p.name:p.stat().st_size for p in sorted(files)},
                            help=[], turn=[])
    with http.server.HTTPServer(('127.0.0.1', 0), Endpoint) as server:
        threading.Thread(target=server.serve_forever,daemon=True).start()
        for mode in ('help','turn'):
            for i in range(-1, 9):
                j = i % len(names)
                for name in names[j:]+names[:j]:
                    row = run(name, STAGE/name, server, mode)
                    if i >= 0:
                        result[name][mode].append(row)
        for name in names:
            used = run(name, STAGE/name, server, 'turn', probe=True)
            item = result[name]
            item['exec_curl'] = used
            if name == 'pangu' and 'PANGU_SERVICES_CURL_LAZY:BOOL=ON' in cache:
                for path in lazy_curl_closure(STAGE/name, server):
                    if path not in closure_paths[name]:
                        closure_paths[name].add(path)
                        size = path.stat().st_size
                        item['elf_bytes'] += size
                        item['libraries'][path.name] = size
            item['elf_plus_curl_bytes'] = item['elf_bytes']
            if used:
                curl = Path('/usr/bin/curl')
                listing = subprocess.check_output(['ldd', curl], text=True)
                additional = {Path(p).resolve() for p in re.findall(r'(/\S+) \(0x', listing)}
                additional.add(curl.resolve())
                version = subprocess.check_output([str(curl), '--version'], text=True).splitlines()[0]
                item['external_curl'] = {
                    'path': str(curl), 'version': version,
                    'bytes': {p.name: p.stat().st_size for p in sorted(additional)}}
                item['elf_plus_curl_bytes'] += sum(p.stat().st_size for p in additional
                                                   if p.name not in item['libraries'])
        server.shutdown()
    for item in result.values():
        for mode in ('help','turn'):
            item[mode+'_median'] = {k:statistics.median(r[k] for r in item[mode])
                                    for k in item[mode][0]}
    return result


def report(rows):
    """Compute strictly-better gates. A valid measurement may still lose."""
    metrics = ['binary_bytes', 'elf_bytes', 'elf_plus_curl_bytes',
               'help_median.elapsed_ms', 'help_median.peak_kib',
               'turn_median.request_ms', 'turn_median.elapsed_ms', 'turn_median.peak_kib']

    def value(name, metric):
        obj = rows[name]
        for key in metric.split('.'):
            obj = obj[key]
        return obj

    gates = {metric: all(value('pangu', metric) < value(peer, metric) for peer in PINS)
             for metric in metrics}
    mem = int(Path('/proc/meminfo').read_text().split()[1]) // 1024
    system = platform.freedesktop_os_release()['PRETTY_NAME']
    return dict(platform=f'{platform.machine()} {system} {platform.release()} {mem} MiB',
                builds='PanGu default Release, NullClaw ReleaseSmall, '
                       'ZeroClaw cargo --locked --release defaults',
                workload='One warmup, nine rotations per case, clean HOME per process. '
                         'CLI help and one loopback chat completion, no tool calls. '
                         'Not a TUI, hardware cold boot or model inference benchmark.',
                prompt=PROMPT, model=MODEL,
                timing='Monotonic fork to server POST header read and process exit.',
                memory='Linux wait4 ru_maxrss KiB, not simultaneous sum of descendants.',
                size='Stripped executable, plus ldd files and observed PanGu lazy runtime '
                     'providers, plus separately probed external curl and its additional '
                     'libraries. Excludes CA, SDK and other external tools.',
                dependency_note='NullClaw uses the distribution curl executable when its '
                                'workload invokes curl; PanGu uses its pinned private curl '
                                'provider. Lazy curl and lazy SQLite remain in the PanGu '
                                'full runtime size gate even though absent at startup.',
                beats_both=gates, all_metrics_pass=all(gates.values()), samples=rows)


if __name__ == '__main__':
    print(json.dumps(report(compare(list(BIN))), indent=2))
