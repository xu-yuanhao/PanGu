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
    # The peer forks only after its executable has loaded. This isolates
    # the idle grace check from interpreter startup and framework warnings.
    (root / "output-peer").symlink_to(pathlib.Path(sys.argv[1]).resolve())
    dirs = ['/usr/bin', '/bin']
    for name in ('rg', 'fd'):
        command = shutil.which(name)
        if not command:
            raise RuntimeError(f'{name} is required for the execution test')
        dirs.append(str(pathlib.Path(command).absolute().parent))
    subprocess.run([sys.argv[1], str(root.resolve()), 'PATH=' + os.pathsep.join(dict.fromkeys(dirs))],
                   check=True, timeout=20)
