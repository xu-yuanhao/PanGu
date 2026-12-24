from pathlib import Path
import subprocess,hashlib,concurrent.futures
def get(item):
 pkg,url=item
 dest=Path('build/p1full')/pkg
 sha,name=next(l.split()[1:3] for l in (Path.home()/'embedded/buildroot/package'/pkg/(pkg+'.hash')).read_text().splitlines() if l.startswith('sha256') and 'tar.' in l)
 for site in [url,'https://sources.buildroot.net/'+pkg]:
  if subprocess.call(['curl','-fsSL','--max-time','55',site+'/'+name,'-o',str(dest)+'.tar'])==0 and hashlib.sha256(Path(str(dest)+'.tar').read_bytes()).hexdigest()==sha:
   dest.mkdir(exist_ok=True)
   subprocess.run(['tar','xf',str(dest)+'.tar','-C',dest,'--strip-components=1'],check=True)
   print(pkg,'ok',flush=True);return
 raise RuntimeError('failed to fetch verified archive: '+pkg)
with concurrent.futures.ThreadPoolExecutor(3) as pool:
 list(pool.map(get,[('libyaml','https://pyyaml.org/download/libyaml'),('expat','https://github.com/libexpat/libexpat/releases/download/R_2_11_0'),('zstd','https://github.com/facebook/zstd/releases/download/v1.6.0')]))
