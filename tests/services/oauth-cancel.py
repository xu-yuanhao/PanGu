"""SIGINT during a held OAuth lock must end a real CLI request before unlock."""
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    auth = root/'auth.json'
    lock = root/'auth.json.lock'
    lock.mkdir()
    auth.write_text(json.dumps({'xai':dict(type='oauth',access='expired',refresh='fixture',expires=1)}))
    (root/'models.json').write_text(json.dumps({'providers':{'xai':dict(
        baseUrl='http://127.0.0.1:9',api='openai-responses',models=[dict(id='test')])}}))
    env = dict(PATH=os.environ['PATH'],HOME=folder)
    cli = subprocess.Popen([sys.argv[1],'create',str(root/'session'),'--cwd',folder,
                            '--agent-dir',folder,'--no-tools','--model','xai','test',
                            '--prompt','wait'],env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    try:
        start = time.monotonic()
        while not (root/'session').exists() and time.monotonic()-start < 4:
            time.sleep(.01)
        time.sleep(.35)
        assert cli.poll() is None
        cli.send_signal(signal.SIGINT)
        try:
            stdout,stderr = cli.communicate(timeout=1.5)
        except subprocess.TimeoutExpired:
            raise AssertionError('CLI still waiting for auth.json.lock after SIGINT') from None
        assert cli.returncode != -signal.SIGINT and cli.returncode != 0
        assert lock.is_dir() and json.loads(auth.read_text())['xai']['access'] == 'expired'
    finally:
        if cli.poll() is None:
            cli.kill()
            cli.wait()
