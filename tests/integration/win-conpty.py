"""Exercise the Win32 TUI through a native pseudoconsole."""
import ctypes as C
from ctypes import wintypes as W
import pathlib, subprocess, sys, tempfile, threading, time

k=C.WinDLL('kernel32',use_last_error=True)
H=W.HANDLE
P=C.c_void_p
Z=C.c_size_t
class Coord(C.Structure):
    _fields_=[('x',C.c_short),('y',C.c_short)]
class Startup(C.Structure):
    _fields_=[('cb',W.DWORD),('reserved',P),('desktop',P),('title',P),
              ('values',W.DWORD*8),('show',W.WORD),('reserved2',W.WORD),
              ('reserved3',P),('stdin',H),('stdout',H),('stderr',H),('attrs',P)]
class Process(C.Structure):
    _fields_=[('process',H),('thread',H),('pid',W.DWORD),('tid',W.DWORD)]

def bind(name, result, *args):
    fn=getattr(k,name)
    fn.argtypes=args
    fn.restype=result
    return fn

pipe=bind('CreatePipe',W.BOOL,C.POINTER(H),C.POINTER(H),P,W.DWORD)
pty=bind('CreatePseudoConsole',C.c_long,Coord,H,H,W.DWORD,C.POINTER(H))
init=bind('InitializeProcThreadAttributeList',W.BOOL,P,W.DWORD,W.DWORD,C.POINTER(Z))
update=bind('UpdateProcThreadAttribute',W.BOOL,P,W.DWORD,Z,P,Z,P,P)
launch=bind('CreateProcessW',W.BOOL,W.LPCWSTR,W.LPWSTR,P,P,W.BOOL,W.DWORD,P,W.LPCWSTR,C.POINTER(Startup),C.POINTER(Process))
close=bind('CloseHandle',W.BOOL,H)
read=bind('ReadFile',W.BOOL,H,P,W.DWORD,C.POINTER(W.DWORD),P)
write=bind('WriteFile',W.BOOL,H,P,W.DWORD,C.POINTER(W.DWORD),P)
wait=bind('WaitForSingleObject',W.DWORD,H,W.DWORD)
terminate=bind('TerminateProcess',W.BOOL,H,W.UINT)
end=bind('ClosePseudoConsole',None,H)
status=bind('GetExitCodeProcess',W.BOOL,H,C.POINTER(W.DWORD))
delete=bind('DeleteProcThreadAttributeList',None,P)

def check(ok):
    if not ok: raise C.WinError(C.get_last_error())

def smoke(cli, session):
    flags=['--sqlite'] if session.suffix=='.db' else []
    input_read,input_write,output_read,output_write,console=(H() for _ in range(5))
    check(pipe(C.byref(input_read),C.byref(input_write),None,0))
    check(pipe(C.byref(output_read),C.byref(output_write),None,0))
    assert pty(Coord(100,30),input_read,output_write,0,C.byref(console))==0
    close(input_read)
    close(output_write)
    size=Z()
    init(None,1,0,C.byref(size))
    attrs=C.create_string_buffer(size.value)
    check(init(attrs,1,0,C.byref(size)))
    check(update(attrs,0,0x20016,console,C.sizeof(H),None,None))
    si=Startup(cb=C.sizeof(Startup),attrs=C.cast(attrs,P))
    proc=Process()
    cmd=C.create_unicode_buffer(subprocess.list2cmdline([str(cli),'create',str(session),*flags,'--tui-demo']))
    getstd=bind('GetStdHandle',H,W.DWORD)
    setstd=bind('SetStdHandle',W.BOOL,W.DWORD,H)
    # CTest redirects our standard streams. Let the child get its own console handles.
    std={i:getstd(i) for i in (-10,-11,-12)}
    for i in std: check(setstd(i,None))
    check(launch(str(cli),cmd,None,None,False,0x80000,None,str(session.parent),C.byref(si),C.byref(proc)))
    for i,h in std.items(): check(setstd(i,h))
    delete(attrs)
    close(proc.thread)
    output=bytearray()
    def drain():
        buf=C.create_string_buffer(8192)
        count=W.DWORD()
        while read(output_read,buf,len(buf),C.byref(count),None) and count.value:
            output.extend(buf.raw[:count.value])
    thread=threading.Thread(target=drain,daemon=True)
    thread.start()
    def observe(needle):
        deadline=time.monotonic()+10
        while needle not in output and time.monotonic()<deadline:
            time.sleep(.04)
        assert needle in output,(needle,bytes(output[-3000:]))
    def send(data):
        count=W.DWORD()
        check(write(input_write,data,len(data),C.byref(count),None))
        assert count.value==len(data)
    try:
        observe(b'Current leaf:')
        send(b'windows conpty prompt\r')
        # ConPTY can emit the response as cursor-positioned fragments.
        observe(b'Assistant:')
        observe(b'Tokens:')
        send(b'/quit\r')
        assert wait(proc.process,10000)==0,bytes(output[-3000:])
        code=W.DWORD()
        check(status(proc.process,C.byref(code)))
        assert code.value==0,code.value
    finally:
        if wait(proc.process,0)!=0:
            terminate(proc.process,1)
        close(input_write)
        end(console)
        thread.join(2)
        close(output_read)
        close(proc.process)
    reopen=subprocess.check_output([cli,'open',session,*flags],cwd=session.parent)
    assert b'windows conpty prompt' in reopen,reopen
    assert b'PanGu deterministic demo response' in reopen,reopen
    print('ConPTY submit, streamed response, /quit and persisted reopen passed')



if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='pangu-conpty-') as directory:
        smoke(pathlib.Path(sys.argv[1]), pathlib.Path(directory)/sys.argv[2])
