import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
with tempfile.TemporaryDirectory(prefix='pangu 执行 space ') as directory:
    root = pathlib.Path(directory)
    folder = root / '搜索 空格'
    (folder / 'sub').mkdir(parents=True)
    (folder / 'a.txt').write_text('needle\n', encoding='utf-8')
    (folder / 'sub/b.txt').write_text('needle two\n', encoding='utf-8')
    (root / '.gitignore').write_text('ignored.txt\n', encoding='utf-8')
    (root / '.git').mkdir()
    (folder / 'ignored.txt').write_text('needle ignored\n', encoding='utf-8')
    # The child gets an isolated environment. Resolve Homebrew and other
    # non-system tool locations before the caller's PATH is removed.
    # Fork after interpreter startup. The parent exits immediately while the
    # descendant writes for longer than the 100 ms idle grace interval.
    (root / "output-peer.py").write_text(
        "import os, time\n"
        "if os.fork(): os._exit(0)\n"
        "for _ in range(8):\n"
        "    time.sleep(0.025)\n"
        "    os.write(1, b'tick')\n", encoding='utf-8')
    (root / "peer-python").symlink_to(sys.executable)
    dirs = ['/usr/bin', '/bin']
    for name in ('rg', 'fd'):
        command = shutil.which(name)
        if not command:
            raise RuntimeError(f'{name} is required for the execution test')
        dirs.append(str(pathlib.Path(command).absolute().parent))
    subprocess.run([sys.argv[1], str(root.resolve()), 'PATH=' + os.pathsep.join(dict.fromkeys(dirs))],
                   check=True, timeout=20)
