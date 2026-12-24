"""Join verified Release CLI, ARM, storage and Pi observations from one run."""
import json
import hashlib
from pathlib import Path
import sys

import claw
from claw_report import collect


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def archive(base, installed):
    def read(name):
        return json.loads((base / (name + '.json')).read_text())

    result = collect(base / 'full')
    cli = result['cli']['samples']['pangu']
    result['cli']['builds'] = ('PanGu full Release via claw-release.sh with Linux on-demand SQLite; '
                               'NullClaw ReleaseSmall; ZeroClaw locked Release defaults')
    result['cli']['size'] += ' Startup ELF excludes deferred SQLite. Both full size gates include it.'
    result['notes'] = [
        'Deterministic localhost model, actual file tool. Not an inference or physical board test.',
        'Four overlapping processes, max single peak, not total memory. One warmup and three rotations on Linux.',
        'Default competitors failed to retain 64 turns at request 52. Extended history uses 256 messages and '
        '131072 context for both. ZeroClaw native tools enabled on extension. NullClaw debounce included.',
        'ARM single-core QEMU, 256 MiB no swap. Three fresh boots. SQLite create, magic and reopen after workloads.',
        'ARM32 NullClaw Zig 0.16.0 unsupported atomic i64 in qq.zig. No disabled channel or substitute.',
        'ARM images include libgit2 1.9 on demand. Skill discovery and SQLite reopen checked after each timed run.',
        'Pi observations are a separate workload, including a verified reopen. No cross-suite ranking.'
    ]
    result['storage'] = read('io')
    if result['storage']['sha256']['after'] != cli['sha256']:
        raise ValueError('paired storage executable')
    result['journal'] = read('journal')
    result['reopen'] = read('reopen')
    result['pi'] = {}
    frozen = json.loads((claw.ROOT/'docs/measurements/c11-linux.json').read_text())
    for name in ['headless','parallel','tui','long']:
        data = read(name)
        for key, entry in data['inputs'].items():
            expected = (frozen[name]['inputs'][key] if key in ('node','pi_cli')
                        else digest(installed if key == 'default_cli' else base/'before'))
            if entry['sha256'] != expected:
                raise ValueError((name,key))
            data['inputs'][key] = expected
        if set(data['samples']) != {'pangu','baseline','pi'} or any(
                len(rows) != (12 if name=='parallel' else 3) for rows in data['samples'].values()):
            raise ValueError(name)
        result['pi'][name] = data
    for arch in ['arm32','arm64']:
        size = json.loads((claw.ROOT/'build/p1full'/arch/'size.json').read_text())
        folder = base/arch/'bin'
        result[arch]['binary_bytes'] = {k:(folder/k).stat().st_size for k in claw.BIN
                                        if k not in result[arch]['missing']}
        result[arch]['pangu_runtime'] = {k:size[k] for k in
            ['shared_bytes','ca_bytes','libraries','cli_sha256','runtime_with_ca_bytes']}
        if digest(folder/'pangu') != size['cli_sha256']:
            raise ValueError((arch,'image CLI mismatch'))
    extra = base / 'diagnostics.json'
    if extra.exists():
        diagnostics = json.loads(extra.read_text())
        if diagnostics['xfs']['sha256'] != result['storage']['sha256']:
            raise ValueError('XFS trial binaries differ from standard storage comparison')
        result['diagnostics'] = diagnostics
    return result


if __name__ == '__main__':
    print(json.dumps(archive(Path(sys.argv[1]),Path(sys.argv[2])),indent=2,allow_nan=False))
