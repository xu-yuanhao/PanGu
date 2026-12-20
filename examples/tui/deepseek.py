"""Start or resume a real DeepSeek TUI using the project's private test config."""
import os
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[2]
windows = os.name == 'nt'
build = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else root/'build/product'
cli = build/'src/agent'/('pangu_agent_cli.exe' if windows else 'pangu_agent_cli')
if not cli.is_file():
    sys.exit(f'Missing product CLI: {cli}')
home = Path.home()/'PanGu-Playground'
work = home/'work'
user = home/'agent'
for directory in (work, user):
    directory.mkdir(parents=True, exist_ok=True)
session = home/'deepseek.jsonl'
mode = 'open' if session.exists() else 'create'
env = os.environ.copy()
if windows:
    env['PATH'] = r'C:\msys64\ucrt64\bin;' + env['PATH']
else:
    env['LD_LIBRARY_PATH'] = os.pathsep.join(filter(None, (
        str(root/'build/libgit2-prefix/lib'), env.get('LD_LIBRARY_PATH'))))
print(f'DeepSeek | {mode} {session} | work: {work}', flush=True)
sys.exit(subprocess.call([
    sys.executable, root/'examples/agent/with-private.py', root/'.private/deepseek.env',
    '--', cli, mode, session, '--cwd', work, '--agent-dir', user,
    '--approval', 'ask', '--tui'
], cwd=work, env=env))
