"""Exercise a complete resource consumer with and without its optional loader."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    broken = root/'broken'
    broken.mkdir()
    (broken/'libgit2.so.1.9').write_bytes(b'invalid')

    def invoke(args, block=False, fail=False):
        env = dict(os.environ, HOME=directory)
        if block:
            env['LD_LIBRARY_PATH'] = str(broken) + (':' + env['LD_LIBRARY_PATH']
                                                    if env.get('LD_LIBRARY_PATH') else '')
        result = subprocess.run([cli,*args,'--agent-dir','agent'], cwd=root, env=env,
                                text=True, capture_output=True, timeout=30)
        if fail:
            if result.returncode <= 0 or 'pangu.resources' not in result.stderr:
                raise RuntimeError('missing matcher was not reported', result)
        elif result.returncode or 'retained' not in result.stdout:
            raise RuntimeError('CLI failed', result)

    invoke(['create','session','--demo','retained'], block=True)
    skill = root/'agent/skills/sample'
    skill.mkdir(parents=True)
    (skill/'SKILL.md').write_text('---\nname: sample\ndescription: sample\n---\ntext\n')
    invoke(['open','session','--reload'], block=True, fail=True)
    invoke(['open','session','--reload'])
