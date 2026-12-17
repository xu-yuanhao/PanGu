#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <pangu/services/execution.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s, win32=%lu\n", __LINE__, #x, GetLastError()); exit(1); } } while (0)

static char output[4096];
static size_t used;
static pangu_status capture(void *ctx, pangu_slice data) {
  CHECK(data.len < sizeof(output)-used);
  memcpy(output+used, data.data, data.len);
  used += data.len;
  output[used] = 0;
  return ctx ? PANGU_CANCELLED : PANGU_OK;
}

/* A full pipe must drain while the child is still producing output. */
enum { chunk_bytes=8192, chunks=64 };
static pangu_status verify_stream(void *ctx,pangu_slice data) {
  size_t *offset=ctx;
  for (size_t i=0;i<data.len;i++,(*offset)++)
    CHECK(data.data[i]=='A'+(*offset/chunk_bytes)%26);
  return PANGU_OK;
}

int main(int argc, char **argv) {
  if (argc>1 && !strcmp(argv[1],"bulk")) {
    char buf[chunk_bytes];
    for (int i=0;i<chunks;i++) {
      memset(buf,'A'+i%26,sizeof(buf));
      FILE *stream=i%2 ? stderr : stdout;
      CHECK(fwrite(buf,1,sizeof(buf),stream)==sizeof(buf));
      CHECK(!fflush(stream));
    }
    return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "tree")) {
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    si.cb = sizeof(si);
    wchar_t command[] = L"cmd.exe /d /c ping -n 20 127.0.0.1 >NUL";
    CHECK(CreateProcessW(NULL, command, NULL,NULL,FALSE,CREATE_NO_WINDOW,NULL,NULL,&si,&pi));
    printf("%lu", pi.dwProcessId);
    fflush(stdout);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Sleep(15000);
    return 1;
  }
  if (argc > 1 && !strcmp(argv[1], "args")) {
    CHECK(argc == 5 && !strcmp(argv[2], "") && !strcmp(argv[3], "a \"b\"\\") && !strcmp(argv[4], "x y"));
    CHECK(!wcscmp(_wgetenv(L"PANGU_CHECK"), L"\u4e2d\u6587"));
    fputs("first", stdout); fflush(stdout);
    fputs("second", stderr); fflush(stderr);
    return 7;
  }
  wchar_t module[32768];
  char exe[131072];
  CHECK(GetModuleFileNameW(NULL,module,32768));
  CHECK(WideCharToMultiByte(CP_UTF8,0,module,-1,exe,sizeof(exe),NULL,NULL));
  pg_execution_environment env = pg_local_execution_environment();
  const char *args[] = {exe,"args","","a \"b\"\\","x y",NULL};
  const char *vars[] = {"PANGU_CHECK=\xe4\xb8\xad\xe6\x96\x87",NULL};
  pg_process_request r = {.argv=args,.cwd=".",.env=vars,.timeout_ms=5000};
  int code = 0;
  CHECK(env.run(env.ctx,NULL,&r,capture,NULL,&code)==PANGU_OK);
  CHECK(code == 7 && !strcmp(output,"firstsecond"));
  const char *ps[] = {"powershell.exe","-NoProfile","-NonInteractive","-Command",
    "[Console]::OutputEncoding=[System.Text.UTF8Encoding]::new($false); [Console]::Write('\xe4\xb8\xad\xe6\x96\x87')",NULL};
  r.argv=ps; r.env=NULL; used=0;
  CHECK(env.run(env.ctx,NULL,&r,capture,NULL,&code)==PANGU_OK);
  CHECK(!code && strstr(output,"\xe4\xb8\xad\xe6\x96\x87"));
  const char *bulk[]={exe,"bulk",NULL};
  r.argv=bulk;
  size_t offset=0;
  CHECK(env.run(env.ctx,NULL,&r,verify_stream,&offset,&code)==PANGU_OK);
  CHECK(!code && offset==chunk_bytes*chunks);
  const char *tree[] = {exe,"tree",NULL};
  r.argv=tree;
  for (int cancel=0;cancel<2;++cancel) {
    r.timeout_ms=cancel ? 5000 : 1500;
    used=0; output[0]=0;
    CHECK(env.run(env.ctx,NULL,&r,capture,cancel ? &code : NULL,&code)==
          (cancel ? PANGU_CANCELLED : PANGU_TOOL_ERROR));
    DWORD id = strtoul(output,NULL,10);
    CHECK(id);
    HANDLE child = OpenProcess(SYNCHRONIZE,FALSE,id);
    if (child) {
      CHECK(WaitForSingleObject(child,2000)==WAIT_OBJECT_0);
      CloseHandle(child);
    } else CHECK(GetLastError()==ERROR_INVALID_PARAMETER);
  }
  puts("Windows native process: argv, env, streams, PowerShell, timeout and cancellation tree passed");
  return 0;
}
