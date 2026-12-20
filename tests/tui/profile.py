"""Linux PTY, 80x24. Pass pangu_agent_cli for a real product with local SSE,
or pangu_tui_chat for the deterministic Core stream. Run from repo root."""
import os
from pathlib import Path
import pty
import statistics
import subprocess
import sys
import termios
import time

from session_pty import Terminal
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/integration'))
from resource_sampling import proc


def sample(command, ready, env):
    t = Terminal.__new__(Terminal)
    t.master, t.slave = pty.openpty()
    t.saved = termios.tcgetattr(t.slave)
    termios.tcsetwinsize(t.slave, (24, 80))
    t.output, t.cursor = bytearray(), 0
    start = time.monotonic()
    t.proc = subprocess.Popen(command, stdin=t.slave, stdout=t.slave, stderr=t.slave,
                              env={**os.environ, **env, 'TERM': 'xterm-256color',
                                   'PANGU_TUI_ALT_SCREEN': '1'})
    try:
        t.until(ready)
        startup = (time.monotonic() - start) * 1000
        before, rss, _ = proc(t.proc.pid)
        time.sleep(1)
        idle, _, _ = proc(t.proc.pid)
        t.send(b'profile\r')
        t.until(b'Assistant:')
        first = t.cursor
        t.until(b'Tokens:')
        stream = t.output[first:t.cursor]
        t.close()
        return dict(startup_ms=startup, idle_rss_KiB=rss,
                    idle_cpu_ms=(idle - before) * 1000 / os.sysconf('SC_CLK_TCK'),
                    stream_bytes=len(stream), clears=stream.count(b'\x1b[2J'))
    finally:
        t.dispose()


if __name__ == '__main__':
    import tempfile
    import threading
    from product import Handler, ThreadingHTTPServer
    exe = Path(sys.argv[1]).resolve()
    samples = []
    with ThreadingHTTPServer(('127.0.0.1',0), Handler) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            for _ in range(3):
                with tempfile.TemporaryDirectory() as directory:
                    root = Path(directory)
                    if exe.name == 'pangu_tui_chat':
                        result = sample([exe], b'Deterministic demo', {})
                    else:
                        command = [exe, 'create', root/'session.jsonl', '--agent-dir', root,
                                   '--cwd', root, '--tui']
                        env = dict(DEEPSEEK_API_KEY='fixture-only', PANGU_MODEL='deepseek-chat',
                                   PANGU_DEEPSEEK_ENDPOINT=f'http://127.0.0.1:{server.server_port}/v1/chat/completions')
                        result = sample(command, b'/reload refreshes', env)
                    samples.append(result)
        finally:
            server.shutdown()
    print({key: round(statistics.median(s[key] for s in samples), 2)
           for key in samples[0]})
