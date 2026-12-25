#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
/* An installed-SDK consumer. The logical session path never exists on disk. */
#include <pangu/agent/session.h>
#include <pangu/services/dynamic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#endif

static const pg_plugin_host_api *host;
typedef struct {
  char *path, *tmp;
#ifdef _WIN32
  HANDLE lock;
#else
  int lock, directory;
#endif
} record;
static void dispose(record *r) {
#ifdef _WIN32
  if (r->lock != INVALID_HANDLE_VALUE) CloseHandle(r->lock);
#else
  if (r->lock >= 0) close(r->lock);
  if (r->directory >= 0) close(r->directory);
#endif
  free(r->path);
  free(r);
}
static void interrupt_at(const char *stage) {
#ifndef _WIN32
  const char *cut = getenv("PANGU_TEST_STORAGE_PAUSE");
  if (cut && !strcmp(cut,stage)) {
    fprintf(stderr,"CUT:%s\n",stage);
    fflush(stderr);
    for (;;) pause();
  }
#endif
  const char *requested = getenv("PANGU_TEST_STORAGE_CRASH");
  if (requested && !strcmp(requested,stage)) _Exit(73);
}
static int write_record(FILE *file, pangu_slice bytes) {
  size_t first = bytes.len/2;
  if (fwrite(bytes.data,1,first,file)!=first || fflush(file)) return 0;
  interrupt_at("partial");
  if (fwrite(bytes.data+first,1,bytes.len-first,file)!=bytes.len-first || fflush(file))
    return 0;
#ifdef _WIN32
  return _commit(_fileno(file)) == 0;
#else
  return fsync(fileno(file)) == 0;
#endif
}
static pg_session_status publish(record *r, pangu_slice bytes, int create) {
#ifdef _WIN32
  /* The legacy Microsoft CRT does not support the C11 fopen x flag. */
  int fd = _open(r->tmp, _O_BINARY | _O_WRONLY | _O_CREAT | _O_EXCL, _S_IREAD | _S_IWRITE);
  if (fd < 0) return PG_SESSION_IO;
  FILE *stream = _fdopen(fd, "wb");
  if (!stream) { _close(fd); remove(r->tmp); return PG_SESSION_IO; }
#else
  FILE *stream = fopen(r->tmp,"wbx");
#endif
  if (!stream) return PG_SESSION_IO;
  int ok = write_record(stream,bytes);
  if (fclose(stream)) ok = 0;
  if (ok) {
    interrupt_at("prepared");
    if (getenv("PANGU_TEST_STORAGE_FAIL")) {
      fputs("journal publish refused\n",stderr);
      ok = 0;
    } else {
#ifdef _WIN32
      ok = MoveFileExA(r->tmp,r->path,MOVEFILE_WRITE_THROUGH |
                        (create ? 0 : MOVEFILE_REPLACE_EXISTING)) != 0;
#else
      ok = (create ? link(r->tmp,r->path) : rename(r->tmp,r->path)) == 0;
#endif
    }
  }
  if (!ok) {
    remove(r->tmp);
    return PG_SESSION_IO;
  }
  interrupt_at("published");
#ifndef _WIN32
  if (create) unlink(r->tmp);
  /* Publication is irreversible. A failed directory barrier must never
   * return a false rollback or acknowledge durability to the caller. */
  if (fsync(r->directory)) _Exit(74);
#endif
  interrupt_at("synced");
  return PG_SESSION_OK;
}
static pg_session_status replay_lines(pg_storage_receive receive, void *target,
                                      const char *bytes, size_t length) {
  size_t pos = 0;
  while (pos < length) {
    const char *end = memchr(bytes + pos, '\n', length - pos);
    if (!end) return PG_SESSION_CORRUPT;
    size_t n = (size_t)(end - (bytes + pos)) + 1;
    pg_session_status z = receive(target, (pangu_slice){bytes + pos, n});
    if (z != PG_SESSION_OK) return z;
    pos += n;
  }
  return pos ? PG_SESSION_OK : PG_SESSION_CORRUPT;
}
static pg_session_status append_record(void *handle, pangu_slice bytes) {
  record *r=handle;
  FILE *file=fopen(r->path,"rb");
  if (!file) return PG_SESSION_IO;
  long end=fseek(file,0,SEEK_END) ? -1 : ftell(file);
  if (end<=0 || bytes.len>SIZE_MAX-(size_t)end || fseek(file,0,SEEK_SET)) {
    fclose(file);
    return PG_SESSION_IO;
  }
  size_t n=(size_t)end;
  char *data=malloc(n+bytes.len);
  if (!data) { fclose(file); return PG_SESSION_NOMEM; }
  int ok=fread(data,1,n,file)==n;
  fclose(file);
  memcpy(data+n,bytes.data,bytes.len);
  pg_session_status status=ok ? publish(r,(pangu_slice){data,n+bytes.len},0) : PG_SESSION_IO;
  free(data);
  return status;
}
static pg_session_status load(void *ctx, const pg_session_options *options,
                              pangu_slice initial, pg_storage_receive receive,
                              void *target, void **out, pg_session_diagnostic *diag) {
  (void)ctx; (void)diag;
  pangu_slice key = options->path;
  if (!key.data || !key.len || key.len > SIZE_MAX/3 - 32 ||
      memchr(key.data, 0, key.len)) return PG_SESSION_INVALID;
  record *r = calloc(1,sizeof(*r));
  if (!r) return PG_SESSION_NOMEM;
  size_t cap = key.len+32;
  char *path = r->path = malloc(3*cap);
  if (!path) { free(r); return PG_SESSION_NOMEM; }
  memcpy(path,key.data,key.len);
  strcpy(path+key.len,".journal");
  r->tmp = path+cap;
  char *lock = path+2*cap;
  memcpy(r->tmp,key.data,key.len);
  strcpy(r->tmp+key.len,".journal.tmp");
  memcpy(lock,key.data,key.len);
  strcpy(lock+key.len,".journal.lock");
  /* Lock a stable sidecar, never the inode replaced by rename. A process
   * exit releases the lock even if the pending write was interrupted. */
#ifdef _WIN32
  r->lock = CreateFileA(lock,GENERIC_WRITE,0,NULL,OPEN_ALWAYS,FILE_FLAG_DELETE_ON_CLOSE,NULL);
  if (r->lock == INVALID_HANDLE_VALUE) { dispose(r); return PG_SESSION_IO; }
#else
  r->directory = -1;
  r->lock = open(lock,O_CREAT|O_RDWR|O_CLOEXEC|O_NOFOLLOW,0600);
  if (r->lock < 0 || flock(r->lock,LOCK_EX|LOCK_NB)) { dispose(r); return PG_SESSION_IO; }
  char *slash = strrchr(lock,'/');
  if (slash) slash[1] = 0;
  r->directory = open(slash ? lock : ".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (r->directory < 0) { dispose(r); return PG_SESSION_IO; }
#endif
  if (remove(r->tmp) && errno != ENOENT) { dispose(r); return PG_SESSION_IO; }
  pg_session_status status = PG_SESSION_IO;
  FILE *stream = options->create ? NULL : fopen(path,"rb");
  if (options->create) {
    status = receive(target,initial);
    if (status == PG_SESSION_OK) status = publish(r,initial,1);
  } else if (stream) {
    long length = fseek(stream, 0, SEEK_END) ? -1 : ftell(stream);
    if (length > 0 && !fseek(stream, 0, SEEK_SET)) {
      size_t n = (size_t)length;
      char *data = malloc(n);
      if (!data) status = PG_SESSION_NOMEM;
      else if (fread(data, 1, n, stream) == n)
        status = replay_lines(receive, target, data, n);
      free(data);
    }
    fclose(stream);
  }
  if (status == PG_SESSION_OK) *out = r;
  else dispose(r);
  return status;
}
static void release(void *handle) {
  dispose(handle);
  fputs("journal closed\n", stderr);
}
static pg_status install(pg_scope *scope, const void *config, size_t size) {
  (void)config; (void)size;
  static const pg_storage_service store = {sizeof(store),load,append_record,release};
  return host->register_service(scope, PG_NAME(PG_STORAGE_SERVICE), PG_STORAGE_ABI,
                                &store, NULL);
}
static const pg_plugin *factory(const pg_plugin_host_api *api) {
  static const pg_plugin plugin = {PANGU_SERVICES_ABI,sizeof(pg_plugin),
      {"test.journal",12},NULL,0,install};
  host = api;
  return &plugin;
}
PG_PLUGIN_EXPORT const pg_dynamic_descriptor pangu_plugin_descriptor_v1 = {
    PG_DYNAMIC_ABI,sizeof(pg_dynamic_descriptor),factory};
