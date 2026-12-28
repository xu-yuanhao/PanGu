"""Verify the installed CLI resolves the packaged libcurl without library overrides."""
import hashlib
import json
from pathlib import Path
import sys
import threading

import claw


def verify(prefix):
    cli = prefix / 'bin/pangu_agent_cli'
    library = (prefix / 'lib/libcurl.so.4').resolve(strict=True)
    # No developer search paths. The installed CLI must supply its own RUNPATH.
    claw.LIB = prefix / 'no-library-override'
    with claw.http.server.HTTPServer(('127.0.0.1', 0), claw.Endpoint) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            files = claw.lazy_curl_closure(cli, server)
        finally:
            server.shutdown()
    if library not in files:
        raise RuntimeError('wrong libcurl provider', files)
    for path in files:
        if path.name.startswith(('libzstd.', 'libpsl.', 'libidn2.', 'libunistring.', 'libbrotli')):
            raise RuntimeError('unexpected shared dependency', path)
    return {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(files | {cli})}


if __name__ == '__main__':
    print(json.dumps(verify(Path(sys.argv[1]).resolve(strict=True)), indent=2))
