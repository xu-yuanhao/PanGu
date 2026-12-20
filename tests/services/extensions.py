"""A trusted local package root, with no downloads or machine installation."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

exe, module, platform, arch = sys.argv[1:5]
with tempfile.TemporaryDirectory(prefix="PanGu extensions 本地 ") as folder:
    root = Path(folder)
    for name in ("example.workflow", "wrong", "escape", "foreign", "badabi", "alias"):
        package = root / "packages" / name
        package.mkdir(parents=True)
        path = package / "module.bin"
        if name == "alias":
            try:
                path.symlink_to(Path(module).resolve())
            except OSError:
                path.mkdir()
        else:
            shutil.copyfile(module, path)
        manifest = dict(name=name, version="1.0", config={"enabled": True},
                        entry="../module.bin" if name == "escape" else path.name,
                        abi=4 if name == "badabi" else 5, platform=platform,
                        arch="other" if name == "foreign" else arch)
        (package / "pangu.json").write_text(json.dumps(manifest))
    if len(sys.argv)>5:
        package=root/'packages/ui-demo'
        package.mkdir()
        shutil.copyfile(sys.argv[5],package/'module.bin')
        (package/'pangu.json').write_text(json.dumps(dict(name='ui-demo',version='1',
            entry='module.bin',abi=5,platform=platform,arch=arch)))
    subprocess.run([exe, folder], check=True, timeout=20)
    assert json.loads((root / 'extensions.json').read_text()) == []
    assert (root / 'packages/example.workflow/module.bin').is_file()
