#ifndef PG_WIN_CHILD_H
#define PG_WIN_CHILD_H
#include <windows.h>
#include <stdlib.h>
#include <wchar.h>
static wchar_t *wide(const char *s) {
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
  if (!n) return NULL;
  wchar_t *p = malloc((size_t)n * sizeof(*p));
  if (p && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, p, n)) {
    free(p);
    return NULL;
  }
  return p;
}

/* CRT argv quoting: double runs of backslashes before a quote or at end. */
static wchar_t *command_line(const char *const *argv) {
  wchar_t *line = malloc(32768 * sizeof(*line));
  if (!line) return NULL;
  size_t n = 0;
  for (; *argv; ++argv) {
    wchar_t *arg = wide(*argv);
    if (!arg) { free(line); return NULL; }
    if (n) line[n++] = L' ';
    if (n >= 32765) { free(arg); free(line); return NULL; }
    line[n++] = L'"';
    size_t slashes = 0;
    for (wchar_t *p = arg; ; ++p) {
      if (*p == L'\\') { ++slashes; continue; }
      if (!*p || *p == L'"') slashes = 2 * slashes + (*p == L'"');
      if (slashes > 32765 - n || n >= 32765) { free(arg); free(line); return NULL; }
      while (slashes) { line[n++] = L'\\'; --slashes; }
      if (!*p) break;
      line[n++] = *p;
    }
    line[n++] = L'"';
    free(arg);
  }
  line[n] = 0;
  return line;
}
static int compare_env(const void *a, const void *b) {
  return _wcsicmp(*(const wchar_t *const *)a, *(const wchar_t *const *)b);
}
static wchar_t *environment(const char *const *env) {
  size_t count = 0, total = 2;
  while (env[count]) ++count;
  wchar_t **items = calloc(count+1, sizeof(*items));
  if (!items) return NULL;
  wchar_t *block = NULL;
  for (size_t i = 0; i < count; ++i) {
    items[i] = wide(env[i]);
    if (!items[i]) goto done;
    size_t n = wcslen(items[i])+1;
    if (n > SIZE_MAX/sizeof(*block)-total) goto done;
    total += n;
  }
  qsort(items, count, sizeof(*items), compare_env);
  block = calloc(total, sizeof(*block));
  if (block) {
    wchar_t *next = block;
    for (size_t i = 0; i < count; ++i) {
      size_t n = wcslen(items[i])+1;
      memcpy(next, items[i], n*sizeof(*next));
      next += n;
    }
  }
done:
  for (size_t i = 0; i < count; ++i) free(items[i]);
  free(items);
  return block;
}

/* Start suspended so no descendant can escape before job assignment.
 * The parent owns the job and all three inheritable handles. */
static DWORD win_child(HANDLE job,const char *const *argv,const char *dir,
                       const char *const *envp,HANDLE input,HANDLE output,
                       HANDLE error,HANDLE *process) {
  PROCESS_INFORMATION child = {0};
  STARTUPINFOEXW startup = {0};
  SIZE_T bytes = 0;
  int initialized = 0;
  DWORD rc = ERROR_NOT_ENOUGH_MEMORY;
  wchar_t *line = command_line(argv), *cwd = dir ? wide(dir) : NULL;
  wchar_t *env = envp ? environment(envp) : NULL;
  if (!line || (dir && !cwd) || (envp && !env)) goto done;
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = input;
  startup.StartupInfo.hStdOutput = output;
  startup.StartupInfo.hStdError = error;
  HANDLE handles[] = {input, output, error};
  InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
  startup.lpAttributeList = malloc(bytes);
  if (!startup.lpAttributeList) goto done;
  if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) {
    rc = GetLastError();
    goto done;
  }
  initialized = 1;
  if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                 handles, (output == error ? 2 : 3)*sizeof(HANDLE), NULL, NULL) ||
      !CreateProcessW(NULL, line, NULL, NULL, TRUE,
                      CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT |
                      CREATE_UNICODE_ENVIRONMENT, env, cwd, &startup.StartupInfo, &child)) {
    rc = GetLastError();
    goto done;
  }
  if (!AssignProcessToJobObject(job, child.hProcess) || ResumeThread(child.hThread) == (DWORD)-1) {
    rc = GetLastError();
    TerminateProcess(child.hProcess, 1);
    WaitForSingleObject(child.hProcess, INFINITE);
    CloseHandle(child.hProcess);
    goto done;
  }
  *process = child.hProcess;
  rc = ERROR_SUCCESS;
done:
  if (child.hThread) CloseHandle(child.hThread);
  if (initialized) DeleteProcThreadAttributeList(startup.lpAttributeList);
  free(startup.lpAttributeList);
  free(line); free(cwd); free(env);
  return rc;
}
#endif
