"""Run the identical synthetic file challenge and 64-turn load on QEMU."""
import argparse
from contextlib import ExitStack
import hashlib
import json
import os
from pathlib import Path
import re
import select
import shlex
import subprocess as sp
import sys
import tempfile
import threading
import time

from run import ARCH, command

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from claw_load import Handler, Work, prepare, CHATS
import claw

BASE = claw.ROOT/'build/p1race'


def job(stack, tmp, name, mode, number, ops):
    home = f'/root/case{number}'
    wd = tmp/f'case{number}'
    wd.mkdir()
    srv = stack.enter_context(claw.http.server.HTTPServer(('127.0.0.1', 0), Handler))
    state = srv.state = Work(name,mode)
    threading.Thread(target=srv.serve_forever, args=(.05,), daemon=True).start()
    stack.callback(srv.shutdown)
    env, args, stdin = prepare(name,wd,f'http://10.0.2.2:{srv.server_port}/v1',state)
    env.pop('LD_LIBRARY_PATH', None)
    env['PATH'] = '/usr/bin:/bin:/sbin:/usr/sbin'
    flags = []
    if mode == 'history':
        flags = ['--interactive-history' if stdin else '--batch-history']
    call = shlex.join(['env', *(k+'='+v for k,v in env.items()),
                       '/usr/bin/observer', *flags, '/usr/bin/'+name, *args])
    script = f'cd {home} || exit 1\n'
    script += call+' >out 2>&1 || exit 1\n'
    if mode != 'history':
        script += f'grep -Fq {state.proof} out || exit 2\n'
    script += f"grep '^CLAW_' out > /tmp/result{number}\n"
    (wd/'job').write_text(script.replace(str(wd),home))
    ops.append('mkdir '+home)
    for path in sorted(wd.rglob('*')):
        guest = home+'/'+str(path.relative_to(wd))
        ops.append('mkdir '+guest if path.is_dir() else f'write "{path}" {guest}')
    return state


def trial(arch, names, trial_index, modes, resume_before=None, disk_usage=False,
          memory_attribution=False, idle_disk=False):
    if idle_disk and (disk_usage or memory_attribution or resume_before or
                      names != ['pangu'] or modes != ['history']):
        raise ValueError('idle control requires only --names pangu --modes history')
    if disk_usage and (names != ["pangu"] or modes != ["history"] or resume_before):
        raise ValueError("storage diagnostic requires only --names pangu --modes history")
    base = BASE/arch
    with ExitStack() as stack:
        tmp = Path(stack.enter_context(tempfile.TemporaryDirectory(dir=base)))
        disk = tmp/'guest.img'
        sp.run(['cp','--sparse=always',claw.ROOT/'build/p1full'/arch/'full.ext2',disk],check=True)
        ops = ['rm /usr/bin/pangu']
        hashes = {}
        for name in ['observer', *names]:
            path = base/'bin'/('observer-status' if name == 'observer' and memory_attribution else name)
            hashes[name] = hashlib.sha256(path.read_bytes()).hexdigest()
            ops += [f'write "{path}" /usr/bin/{name}', f'set_inode_field /usr/bin/{name} mode 0100755']
        if resume_before:
            if names!=['pangu'] or modes!=['history']:
                raise ValueError('resume diagnostic requires --names pangu --modes history')
            hashes['before']=hashlib.sha256(resume_before.read_bytes()).hexdigest()
            ops += [f'write "{resume_before.resolve()}" /usr/bin/before',
                    'set_inode_field /usr/bin/before mode 0100755']
        cases = []
        number = 0
        for mode in modes:
            j = (trial_index-1)%len(names)
            for name in names[j:]+names[:j]:
                states = {}
                for _ in range(4 if mode=='parallel' else 1):
                    states[number] = job(stack,tmp,name,mode,number,ops)
                    number += 1
                cases.append((mode,name,states))
        result = sp.run(['/usr/sbin/debugfs','-w','-f','-',disk],input='\n'.join(ops)+'\n',
                        text=True,capture_output=True,check=True)
        if len(result.stderr.splitlines())>1:
            raise RuntimeError(result.stderr)
        vm = sp.Popen(command(arch,256,disk),stdin=sp.PIPE,stdout=sp.PIPE,stderr=sp.STDOUT)
        stack.callback(vm.wait)
        stack.callback(vm.kill)
        buf = bytearray()

        def send(s):
            vm.stdin.write((s+'\n').encode())
            vm.stdin.flush()

        def expect(pattern, deadline):
            while True:
                m = re.search(pattern, bytes(buf), re.M)
                if m:
                    del buf[:m.end()]
                    return m
                t = deadline-time.monotonic()
                if t<=0 or not select.select([vm.stdout],[],[],t)[0]:
                    raise TimeoutError(pattern,bytes(buf[-250:]))
                block=os.read(vm.stdout.fileno(),8192)
                if not block:
                    raise EOFError(pattern)
                buf.extend(block)

        def record(**kw):
            print(json.dumps(dict(arch=arch,trial=trial_index,**kw)), flush=True)

        start=time.monotonic()
        limit=start+180
        expect(rb'Memory: \d+K/262144K available',limit)
        expect(rb'login: ',limit)
        send('root')
        expect(rb'^# ',limit)
        seconds=time.monotonic()-start
        send('uname -m; grep -E "MemTotal|SwapTotal" /proc/meminfo')
        machine=expect(rb'^(armv7l|aarch64)\r?$',limit)[1].decode()
        mem=int(expect(rb'^MemTotal:\s+(\d+)\s+kB',limit)[1])
        expect(rb'^SwapTotal:\s+0\s+kB',limit)
        if machine!=ARCH[arch] or seconds>180:
            raise ValueError(machine)
        record(mode='boot',seconds=seconds,usable_kib=mem,sha256=hashes)
        # Host diagnostics bracket the job including shell overhead. Keep
        # them separate from observer timestamps and all acceptance gates.
        def vm_cpu():
            fields = Path(f'/proc/{vm.pid}/stat').read_text().rsplit(')',1)[1].split()
            return (int(fields[11])+int(fields[12])) / os.sysconf('SC_CLK_TCK')

        def disk_counters():
            send("cat /proc/diskstats; echo DISK-END")
            lines = expect(rb'([\s\S]*?)^DISK-END\r?$',time.monotonic()+30)[1]
            for line in lines.splitlines():
                fields = line.split()
                if len(fields)>=14 and fields[2] in (b'mmcblk0',b'vda'):
                    return dict(zip(('reads','read_sectors','writes','write_sectors'),
                                    (int(fields[k]) for k in (3,5,7,9))))
            raise ValueError('missing virtual disk accounting',lines[-300:])

        if idle_disk:
            # Prepare exactly the history disk, but never start the CLI. This
            # control must not warm or change the scored guest in any way.
            previous = disk_counters()
            for second in range(1, 11):
                send('sleep 1; echo IDLE-FINISH')
                expect(rb'^IDLE-FINISH\r?$', time.monotonic()+30)
                current = disk_counters()
                record(mode='idle', second=second,
                       **{k: current[k]-previous[k] for k in current})
                previous = current
            send('sync; reboot -f')
            if vm.wait(timeout=30):
                raise RuntimeError('guest shutdown')
            for label, path in [('base', claw.ROOT/'build/p1full'/arch/'full.ext2'),
                                ('guest', disk)]:
                info = sp.check_output(['/usr/sbin/dumpe2fs', path], text=True,
                                       stderr=sp.DEVNULL, env={**os.environ, 'LC_ALL':'C'})
                record(mode='inode-tables', image=label, zeroed=info.count('ITABLE_ZEROED'))
            return

        for mode,name,states in cases:
            if disk_usage:
                baseline = disk_counters()
            cpu_start = vm_cpu()
            wall_start = time.monotonic()
            send(' '.join(f'sh /root/case{i}/job &' for i in states)+' wait; echo DONE-$?')
            deadline=time.monotonic()+900
            expect(rb'^DONE-\d+\r?\n',deadline)
            host_wall = time.monotonic() - wall_start
            host_cpu = vm_cpu() - cpu_start
            rows=[]
            cpu_rows=[]
            rss_rows=[]
            for i,state in states.items():
                send(f'cat /tmp/result{i} || echo MISSING-{i}')
                cpu=expect(rb'^(?:CLAW_CPU (\d+) (\d+) (\d+) (\d+)|MISSING-\d+)\r?\n',deadline)
                if cpu[1] is None:
                    raise ValueError('missing guest process accounting',name,mode)
                cpu_rows.append(dict(zip(('user_us','system_us','minor_faults','major_faults'),
                                         map(int,cpu.groups()))))
                if memory_attribution:
                    rss=expect(rb'^CLAW_RSS_STATUS((?: \d+)+)\r?\n',deadline)
                    values=list(map(int,rss[1].split()))
                    group_names=('anon','heap','stack','executable','libc','curl','crypto','ssl',
                                 'zstd','sqlite','git2','other_file','shmem')
                    if len(values)!=7+len(group_names):
                        raise ValueError('unexpected RSS attribution shape',values)
                    rss_rows.append(dict(zip(('total_kib','anon_kib','file_kib','shmem_kib',
                                              'tree_rss_kib','tree_pss_kib'),values[:6]),
                                         exe_offset_64k=values[-1],
                                         groups=dict(zip(group_names,values[6:-1]))))
                match=expect(rb'^(CLAW_OBSERVER (\d+) (\d+) (\d+)|MISSING-\d+)\r?\n',deadline)
                if not match[2] or state.error or state.calls!=(64 if mode=='history' else 2):
                    send(f'tail -c 200 /root/case{i}/out; echo FAIL-$?')
                    diag=expect(rb'([\s\S]*)FAIL-\d+\r?\n',deadline)
                    raise ValueError(name,mode,state.calls,state.error,diag[1][-220:])
                rows.append(tuple(map(int,match.groups()[1:])))
            if max(x[0] for x in rows)>=min(x[1] for x in rows):
                raise ValueError('processes did not overlap')
            extra = {}
            if rss_rows:
                extra['rss_at_sampled_peak'] = max(rss_rows, key=lambda x: x['total_kib'])
            if disk_usage:
                counters = disk_counters()
                extra = dict(disk={k:v-baseline[k] for k,v in counters.items()})
            suffix = '-rss-attribution' if memory_attribution else ''
            record(name=name,mode='storage-diagnostic' if disk_usage else mode+suffix,**extra,elapsed_ms=(max(x[1] for x in rows)-min(x[0] for x in rows))/1e6,
                   peak_kib=max(x[2] for x in rows),processes=rows,
                   host_wall_s=host_wall, qemu_cpu_s=host_cpu,guest_usage=cpu_rows)
        if resume_before:
            # Dedicated diagnostic only. The source was produced on this
            # boot by the checked 64-turn CLI workload above.
            for binary in ['before','pangu'][::(-1)**(trial_index-1)]:
                send(f'cd /root/case0 && cp session {binary}.log && chmod 600 {binary}.log && '
                     f'sync && observer /usr/bin/{binary} open {binary}.log --agent-dir agent '
                     f'--name revision-a --name revision-b </dev/null >resume.out 2>&1 && '
                     "grep '^CLAW_OBSERVER ' resume.out && echo RESUMED || echo RESUME_FAIL")
                deadline=time.monotonic()+600
                m=expect(rb'^(?:CLAW_OBSERVER (\d+) (\d+) (\d+)|RESUME_FAIL)\r?\n',deadline)
                if not m[1]:
                    raise ValueError('resume failed',binary)
                expect(rb'^RESUMED\r?\n',deadline)
                record(name=binary,mode='resume',elapsed_ms=(int(m[2])-int(m[1]))/1e6,
                       peak_kib=int(m[3]))
            send('cmp before.log pangu.log && grep -q revision-a pangu.log && '
                 'grep -q revision-b pangu.log && test "$(wc -l <session)" -eq 130 && test "$(wc -l <pangu.log)" -eq 132; echo MATCH-$?')
            if expect(rb'^MATCH-(\d+)\r?\n',time.monotonic()+180)[1]!=b'0':
                raise ValueError('resumed journal files differ or missing commits')
        if 'pangu' in names:
            # After the timed workloads, verify the on-demand provider on the
            # same guest image. A JSONL fallback cannot pass the magic check.
            send('cd /tmp && pangu create probe.db --sqlite --demo retained --agent-dir probe-agent >create.out'
                 ' && grep -q retained create.out && head -c 15 probe.db | grep -q "SQLite format 3"'
                 ' && pangu open probe.db --sqlite --agent-dir probe-agent >open.out'
                 ' && grep -q retained open.out; echo SQLITE-$?')
            result=expect(rb'^SQLITE-(\d+)\r?\n',time.monotonic()+90)
            if result[1]!=b'0':
                raise ValueError('guest SQLite create/reopen failed')
            send("cd /tmp && mkdir -p probe-agent/skills/sample && "
                 "printf '%s\\n' --- 'name: sample' 'description: sample' --- body "
                 ">probe-agent/skills/sample/SKILL.md && "
                 "pangu open probe.db --sqlite --agent-dir probe-agent --reload >reload.out "
                 "&& grep -q retained reload.out; echo SKILL-$?")
            result=expect(rb'^SKILL-(\d+)\r?\n',time.monotonic()+90)
            if result[1]!=b'0':
                raise ValueError('guest skill discovery and reload failed')
        send('sync; reboot -f')
        if vm.wait(timeout=30):
            raise RuntimeError('guest shutdown')


if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('arch',choices=ARCH)
    parser.add_argument('--names',nargs='+',choices=list(claw.BIN),default=list(claw.BIN))
    parser.add_argument('--modes',nargs='+',choices=['read','parallel','history'],
                        default=['read','parallel','history'])
    parser.add_argument('--trials',type=int,default=3)
    parser.add_argument('--resume-before',type=Path,help='prior CLI for separate journal reopen diagnostic')
    parser.add_argument('--disk-usage',action='store_true',help='diagnostic only, measure guest sectors for the journal')
    parser.add_argument('--memory-attribution',action='store_true',
                        help='diagnostic only, sample detailed smaps and descendant-tree Rss/Pss')
    parser.add_argument('--idle-disk', action='store_true',
                        help='diagnostic only, boot history disk without running the CLI')
    args=parser.parse_args()
    for i in range(1,args.trials+1):
        trial(args.arch,args.names,i,args.modes,args.resume_before,args.disk_usage,
              args.memory_attribution,args.idle_disk)
