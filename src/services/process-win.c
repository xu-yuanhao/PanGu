/* The primary thread stays suspended until the entire tree belongs to our
 * job. Only stdin and the shared output pipe are inherited. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <pangu/services/execution.h>
#include <stdlib.h>
#include <wchar.h>

#include "win-child.h"

static pangu_status native_run(void *ctx, pangu_core *owner, const pg_process_request *r,
                               pg_process_output emit, void *out, int *code) {
  (void)ctx;
  if (!r || !r->argv || !r->argv[0] || !r->cwd || !emit || !code) return PANGU_INVALID;
  if (pangu_core_is_cancelled(owner)) return PANGU_CANCELLED;
  pangu_status status = PANGU_TOOL_ERROR;
  HANDLE job = NULL, reader = NULL, writer = NULL, input = INVALID_HANDLE_VALUE;
  SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
  HANDLE process = NULL;
  job = CreateJobObjectW(NULL, NULL);
  if (!job || !CreatePipe(&reader, &writer, &sa, 0) ||
      !SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0)) goto done;
  input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ|FILE_SHARE_WRITE,
                      &sa, OPEN_EXISTING, 0, NULL);
  if (input == INVALID_HANDLE_VALUE) goto done;
  DWORD error = win_child(job,r->argv,r->cwd,r->env,input,writer,writer,&process);
  if (error) {
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
      *code = PG_PROCESS_NOT_STARTED;
    if (error == ERROR_NOT_ENOUGH_MEMORY) status = PANGU_NOMEM;
    goto done;
  }
  CloseHandle(writer); writer = NULL;
  ULONGLONG start = GetTickCount64(), activity = start;
  int exited = 0;
  status = PANGU_OK;
  for (;;) {
    if (r->poll) r->poll(r->poll_ctx);
    ULONGLONG now = GetTickCount64();
    if (pangu_core_is_cancelled(owner)) status = PANGU_CANCELLED;
    else if (r->timeout_ms && now-start >= r->timeout_ms) status = PANGU_TOOL_ERROR;
    if (status) break;
    if (!exited && WaitForSingleObject(process, 0) == WAIT_OBJECT_0) {
      exited = 1;
      activity = now;
    }
    DWORD available = 0;
    BOOL open = PeekNamedPipe(reader, NULL, 0, NULL, &available, NULL);
    if (!open && GetLastError() != ERROR_BROKEN_PIPE) { status = PANGU_TOOL_ERROR; break; }
    if (available) {
      char buf[65536];
      DWORD n = 0;
      if (!ReadFile(reader, buf, available < sizeof(buf) ? available : sizeof(buf), &n, NULL)) {
        status = PANGU_TOOL_ERROR; break;
      }
      activity = now;
      status = emit(out, (pangu_slice){buf, n});
      if (status) break;
    } else if (exited && (!open || now-activity >= 100)) break;
    else Sleep(10);
  }
  if (status) TerminateJobObject(job, 1);
  WaitForSingleObject(process, INFINITE);
  DWORD exit_code;
  if (GetExitCodeProcess(process, &exit_code)) *code = (int)exit_code;
  else if (!status) status = PANGU_TOOL_ERROR;
done:
  if (process) CloseHandle(process);
  if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
  if (reader) CloseHandle(reader);
  if (writer) CloseHandle(writer);
  if (job) CloseHandle(job);
  return status;
}
pg_execution_environment pg_local_execution_environment(void) {
  return (pg_execution_environment){NULL, native_run};
}
