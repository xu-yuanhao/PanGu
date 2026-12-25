#if defined(__linux__) && !defined(__ANDROID__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "internal.h"
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/stat.h>
#include <unistd.h>
#include <signal.h>
#if defined(F_SETLEASE) && defined(F_SETSIG)
#define PG_RECYCLE_LOG
#include <sys/inotify.h>
#include <sys/statvfs.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <poll.h>
#include <errno.h>
#include <sys/syscall.h>
#endif
#endif
#ifdef PANGU_AGENT_SQLITE
#include <sqlite3.h>
#include "sqlite_init.h"
#if defined(__linux__)
#include <pthread.h>
#endif

#ifdef PG_SQLITE_LAZY
#include <dlfcn.h>
const sqlite3_api_routines *pg_agent_sqlite_api;
static int load_sqlite(void) {
  /* Called under the existing initialization lock. Pin the same process-wide
   * library as direct linking, including after the last database closes. */
  static sqlite3_api_routines api;
  static int (*initialize)(void);
  if (pg_agent_sqlite_api) return initialize();
  void *lib=dlopen("libsqlite3.so.0",RTLD_NOW|RTLD_LOCAL);
  if (!lib) return SQLITE_ERROR;
#define RESOLVE(dest,name) do { \
    void *sym=dlsym(lib,"sqlite3_" #name); \
    if (!sym) goto missing; \
    _Static_assert(sizeof(dest)==sizeof(sym),"POSIX function pointer size"); \
    memcpy(&(dest),&sym,sizeof(sym)); \
  } while (0)
  RESOLVE(initialize,initialize);
#define LOAD(name) RESOLVE(api.name,name)
  LOAD(bind_text64); LOAD(blob_bytes); LOAD(blob_close); LOAD(blob_open);
  LOAD(blob_read); LOAD(blob_write); LOAD(changes); LOAD(clear_bindings);
  LOAD(close); LOAD(close_v2); LOAD(column_blob); LOAD(column_bytes);
  LOAD(column_int64); LOAD(exec); LOAD(finalize); LOAD(get_autocommit);
  LOAD(open_v2); LOAD(prepare_v2); LOAD(reset); LOAD(step);
#undef LOAD
#undef RESOLVE
  pg_agent_sqlite_api=&api;
  return initialize();
missing:
  dlclose(lib);
  return SQLITE_ERROR;
}
#endif

int pg_sqlite_initialize(void) {
#if defined(__linux__)
  static pthread_mutex_t init=PTHREAD_MUTEX_INITIALIZER;
  if (pthread_mutex_lock(&init)) return SQLITE_ERROR;
#ifdef PG_SQLITE_LAZY
  int rc=load_sqlite();
#else
  int rc=sqlite3_initialize();
#endif
  pthread_mutex_unlock(&init);
  return rc;
#else
  return SQLITE_OK; /* sqlite3_open_v2 performs normal automatic initialization */
#endif
}
#endif
static int closefd(int fd) {
  uv_fs_t r;
  int n = uv_fs_close(NULL, &r, fd, NULL);
  uv_fs_req_cleanup(&r);
  return n;
}
static int unlinkpath(const char *p) {
  uv_fs_t r;
  int n = uv_fs_unlink(NULL, &r, p, NULL);
  uv_fs_req_cleanup(&r);
  return n;
}
static int writeparts(int fd, const char *p, size_t n, size_t offset) {
  while (offset < n) {
    size_t chunk = n - offset;
    if (chunk > INT_MAX)
      chunk = INT_MAX;
    uv_buf_t b = uv_buf_init((char *)p + offset, (unsigned)chunk);
    uv_fs_t r;
    int z = uv_fs_write(NULL, &r, fd, &b, 1, (int64_t)offset, NULL);
    uv_fs_req_cleanup(&r);
    if (z <= 0)
      return -1;
    offset += (size_t)z;
  }
  return 0;
}
static int syncdata(int fd) {
  uv_fs_t r;
  int z = uv_fs_fdatasync(NULL, &r, fd, NULL);
  uv_fs_req_cleanup(&r);
  return z;
}
static int writefrom(int fd, const char *p, size_t n, size_t offset) {
  int rc = writeparts(fd, p, n, offset);
  return rc ? rc : syncdata(fd);
}
#ifdef PG_RECYCLE_LOG
typedef struct {
  char *path;
  struct stat identity;
  int watch;
} stage_file;
#endif

typedef struct {
  char *path, *history;
  size_t used, capacity;
#ifdef PG_RECYCLE_LOG
  int current_watch;
  struct stat published;
  stage_file spare, delayed;
  unsigned grace;
  int clone_bad;
#endif
} json_store;

static pg_session_status file_read(const char *path, pg_storage_receive receive, void *ctx,
                                   char **keep, size_t *used,
                                   pg_session_diagnostic *diag) {
  uv_fs_t r;
  int fd = uv_fs_open(NULL, &r, path, O_RDONLY, 0, NULL);
  uv_fs_req_cleanup(&r);
  if (fd < 0) {
    if (diag)
      diag->native_code = fd;
    return fd == UV_ENOENT ? PG_SESSION_NOT_FOUND : PG_SESSION_IO;
  }
  int n = uv_fs_fstat(NULL, &r, fd, NULL);
  uint64_t len = n < 0 ? 0 : r.statbuf.st_size;
  uv_fs_req_cleanup(&r);
  if (n < 0 || len > SIZE_MAX - 1) {
    closefd(fd);
    return PG_SESSION_IO;
  }
  char *log = malloc((size_t)len + 1);
  if (!log) {
    closefd(fd);
    return PG_SESSION_NOMEM;
  }
  size_t off = 0;
  while (off < len) {
    size_t chunk = (size_t)len - off;
    if (chunk > INT_MAX)
      chunk = INT_MAX;
    uv_buf_t b = uv_buf_init(log + off, (unsigned)chunk);
    n = uv_fs_read(NULL, &r, fd, &b, 1, (int64_t)off, NULL);
    uv_fs_req_cleanup(&r);
    if (n <= 0) {
      free(log);
      closefd(fd);
      return PG_SESSION_IO;
    }
    off += (size_t)n;
  }
  closefd(fd);
  pg_session_status status = receive(ctx, (pangu_slice){log, off});
  if (status==PG_SESSION_OK && keep) {
    *keep=log;
    *used=off;
  } else free(log);
  return status;
}

static pg_session_status create_file(const char *path, pangu_slice bytes,
                                     pg_session_diagnostic *diag) {
  uv_fs_t r;
  int fd = uv_fs_open(NULL, &r, path, O_WRONLY | O_CREAT | O_EXCL, 0600, NULL);
  uv_fs_req_cleanup(&r);
  if (fd < 0) {
    if (diag) diag->native_code = fd;
    return PG_SESSION_IO;
  }
  int rc = bytes.len ? writefrom(fd, bytes.data, bytes.len, 0) : 0;
  if (closefd(fd) < 0 || rc < 0) {
    unlinkpath(path);
    return PG_SESSION_IO;
  }
  return PG_SESSION_OK;
}

static char *copy_path(pangu_slice path) {
  if (!path.len || !path.data || path.len == SIZE_MAX) return NULL;
  char *p = malloc(path.len + 1);
  if (p) {
    memcpy(p, path.data, path.len);
    p[path.len] = 0;
  }
  return p;
}

static pg_session_status memory_open(void *ctx, const pg_session_options *o,
    pangu_slice initial, pg_storage_receive receive, void *target,
    void **out, pg_session_diagnostic *diag) {
  (void)ctx;
  (void)diag;
  if (!o->create) return PG_SESSION_NOT_FOUND;
  pg_session_status status = receive(target, initial);
  /* Session owns the state. No separate backend allocation. */
  if (status == PG_SESSION_OK) *out = target;
  return status;
}
static pg_session_status memory_write(void *handle, pangu_slice bytes) {
  (void)handle;
  (void)bytes;
  return PG_SESSION_OK;
}
static void memory_close(void *handle) { (void)handle; }

#ifdef PG_RECYCLE_LOG
/* The public name is never appended to. Retain the previous inode across
 * one rename, and only use it as staging if no reader can observe changes.
 * Check bytes too: a host can edit a file between two transactions. */
static int same_file(const char *path, const struct stat *saved) {
  struct stat st;
  return saved->st_ino && !lstat(path,&st) && S_ISREG(st.st_mode) &&
         st.st_dev==saved->st_dev && st.st_ino==saved->st_ino;
}
static int watch_stage(int fd) {
  char name[64];
  snprintf(name,sizeof name,"/proc/self/fd/%d",fd);
  int w=inotify_init1(IN_NONBLOCK|IN_CLOEXEC);
  if (w>=0 && inotify_add_watch(w,name,IN_MODIFY|IN_CLOSE_WRITE|IN_DELETE_SELF)<0) {
    close(w);
    return -1;
  }
  return w;
}
/* Retain a watch across reuse of the same inode. During our exclusive
 * lease, consume only our own modification. After close require exactly
 * the expected close event. A later writable mapping also produces a
 * close event, even if its owner restores the original mtime. */
static int consume_event(int watch, uint32_t expected) {
  if (watch<0) return -1;
  struct inotify_event event;
  if (read(watch,&event,sizeof event)==(ssize_t)sizeof event &&
      event.mask==expected) return watch;
  close(watch);
  return -1;
}
static void discard_stage(stage_file *stage) {
  if (stage->path && same_file(stage->path,&stage->identity))
    unlinkpath(stage->path);
  if (stage->watch>=0) close(stage->watch);
  free(stage->path);
  *stage=(stage_file){.watch=-1};
}
static void discard_spares(json_store *store) {
  discard_stage(&store->spare);
  discard_stage(&store->delayed);
  store->grace=0;
}
static int reusable(stage_file *stage, pangu_slice bytes, int *busy) {
  if (!stage->path) return -1;
  int fd=open(stage->path,O_RDWR|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
  if (fd<0) return -1;
  struct stat st;
  if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_nlink!=1 ||
      st.st_dev!=stage->identity.st_dev || st.st_ino!=stage->identity.st_ino ||
      st.st_size<=0 || (uint64_t)st.st_size>=bytes.len ||
      st.st_uid!=geteuid() || (st.st_mode & 0777)!=0600 ||
      /* A write lease fails for an outstanding reader or mapping. Avoid
       * SIGIO's default termination if a scanner opens the private stage. */
      fcntl(fd,F_SETSIG,SIGURG)<0)
    goto fail;
  if (fcntl(fd,F_SETLEASE,F_WRLCK)<0) {
    if (busy && errno==EAGAIN) *busy=1;
    goto fail;
  }
  /* Only append services guarantee an unchanged input prefix. Missing
   * watches, queue overflow and external modifications take the slow path. */
  char events[4096];
  if (stage->watch>=0 && st.st_size==stage->identity.st_size &&
      st.st_mtim.tv_sec==stage->identity.st_mtim.tv_sec &&
      st.st_mtim.tv_nsec==stage->identity.st_mtim.tv_nsec &&
      read(stage->watch,events,sizeof events)<0 && errno==EAGAIN)
    return fd;
  char buffer[8192];
  for (off_t off=0;off<st.st_size;) {
    size_t n=(size_t)(st.st_size-off);
    if (n>sizeof buffer) n=sizeof buffer;
    if (pread(fd,buffer,n,off)!=(ssize_t)n || memcmp(buffer,bytes.data+off,n))
      goto fail;
    off+=(off_t)n;
  }
  stage->identity.st_size=st.st_size;
  return fd;
fail:
  closefd(fd);
  return -1;
}
/* Never budget the optional extra generation against space needed for
 * another full replacement. A failed space query disables this cache. */
static int stage_room(const char *path,size_t len) {
  struct statvfs fs;
  return !statvfs(path,&fs) && fs.f_frsize &&
         fs.f_bavail/2>len/fs.f_frsize;
}

static int watch_pending(int watch) {
  if (watch < 0) return 1;
  struct pollfd p = {.fd = watch, .events = POLLIN};
  int rc;
  do rc = poll(&p, 1, 0);
  while (rc < 0 && errno == EINTR);
  return rc != 0;
}
static int rename_exchange(const char *a, const char *b) {
#if defined(SYS_renameat2) && defined(RENAME_EXCHANGE)
  return syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, RENAME_EXCHANGE);
#else
  (void)a;
  (void)b;
  errno = ENOSYS;
  return -1;
#endif
}
static size_t align_down(size_t v, size_t block) {
  return v - v % block;
}
static int verify_clone(int fd, const char *expected, size_t start,
                        size_t end) {
  char buffer[8192];
  while (start < end) {
    size_t n = end - start;
    if (n > sizeof buffer) n = sizeof buffer;
    ssize_t got;
    do got = pread(fd, buffer, n, (off_t)start);
    while (got < 0 && errno == EINTR);
    if (got != (ssize_t)n || memcmp(buffer, expected + start, n))
      return -1;
    start += n;
  }
  return 0;
}
/* Clone stable full filesystem blocks from the currently published
 * generation. Start at the containing block: the staging file already holds
 * bytes before it, and replacing the whole block with a shared block avoids
 * rewriting stable content that crossed the staging EOF. The continuous
 * inotify watch plus a read lease make the source quiescent for the copy.
 * Unsupported or unaligned ranges keep the existing byte-for-byte rewrite.
 * Verification remains the authoritative in-memory journal, while publication
 * still happens only after fdatasync and rename. On any post-clone mismatch
 * the caller rewrites from the block boundary, since the clone may already
 * have replaced bytes before the staging EOF. */
static int clone_published(json_store *store, int dst, pangu_slice bytes,
                           size_t offset, size_t *write_start) {
  *write_start = offset;
  if (store->clone_bad || watch_pending(store->current_watch) ||
      !same_file(store->path, &store->published))
    return -1;
  int src = open(store->path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (src < 0)
    return -1;
  int rc = -1;
  struct stat st;
  struct statvfs fs;
  if (!fstat(src, &st) && st.st_dev == store->published.st_dev &&
      st.st_ino == store->published.st_ino &&
      (uint64_t)st.st_size == (uint64_t)store->published.st_size &&
      !fstatvfs(dst, &fs) && fs.f_bsize && fs.f_bsize <= 65536 &&
      !fcntl(src, F_SETSIG, SIGURG) &&
      !fcntl(src, F_SETLEASE, F_RDLCK)) {
    size_t block = fs.f_bsize;
    size_t start = align_down(offset, block);
    size_t end = (uint64_t)st.st_size < bytes.len
                     ? (size_t)st.st_size
                     : bytes.len;
    end = align_down(end, block);
    if (start < end) {
      struct file_clone_range range = {
          .src_fd = src, .src_offset = start,
          .src_length = end - start, .dest_offset = start};
      if (!ioctl(dst, FICLONERANGE, &range)) {
        if (!watch_pending(store->current_watch) &&
            !verify_clone(dst, bytes.data, start, end) &&
            !watch_pending(store->current_watch)) {
          *write_start = end;
          rc = 0;
        } else
          *write_start = start;
      } else if (errno == EOPNOTSUPP || errno == ENOSYS)
        store->clone_bad = 1;
    }
  }
  closefd(src);
  return rc;
}

/* A reader can pin every other revision while a model is running. Don't
 * wait for it or write to its inode. Keep one blocked candidate for at
 * most two further commits, retrying all identity, lease and byte checks.
 * The extra link costs no new data blocks while the reader holds it. */
static int take_stage(json_store *store,pangu_slice bytes) {
  int busy=0;
  int fd=reusable(&store->spare,bytes,&busy);
  if (fd>=0) {
    if (store->grace && (!--store->grace || !stage_room(store->path,bytes.len))) {
      discard_stage(&store->delayed);
      store->grace=0;
    }
    return fd;
  }
  if (store->delayed.path)
    fd=reusable(&store->delayed,bytes,NULL);
  if (fd<0) discard_stage(&store->delayed);
  stage_file next=store->delayed;
  store->delayed=(stage_file){.watch=-1};
  store->grace=0;
  /* Journal bursts also alternate user and assistant commits. Holding
   * one leased-out candidate avoids a full copy and watch teardown on
   * every turn. */
  if (busy && bytes.len>=65536 &&
      stage_room(store->spare.path,bytes.len)) {
    store->delayed=store->spare;
    store->grace=2;
  } else discard_stage(&store->spare);
  store->spare=next;
  return fd;
}
#endif
static void json_close(void *handle) {
  json_store *store=handle;
#ifdef PG_RECYCLE_LOG
  discard_spares(store);
  if (store->current_watch>=0) close(store->current_watch);
#endif
  free(store->history);
  free(store->path);
  free(store);
}

static pg_session_status journal_open(void *ctx, const pg_session_options *o,
    pangu_slice initial, pg_storage_receive receive, void *target,
    void **out, pg_session_diagnostic *diag) {
  (void)ctx;
  if (!o->path.len) return PG_SESSION_INVALID;
  char *path = copy_path(o->path);
  if (!path) return PG_SESSION_NOMEM;
  json_store *store = calloc(1,sizeof(*store));
  if (!store) { free(path); return PG_SESSION_NOMEM; }
  store->path=path;
#ifdef PG_RECYCLE_LOG
  store->delayed.watch=store->spare.watch=store->current_watch=-1;
#endif
  pg_session_status status = o->create ? create_file(path, initial, diag)
                                        : PG_SESSION_OK;
  if (status == PG_SESSION_OK) {
    status=file_read(path,receive,target,
                     !o->read_only ? &store->history : NULL,&store->used,diag);
    store->capacity=store->used;
    if (status!=PG_SESSION_OK && o->create) unlinkpath(path);
  }
  if (status == PG_SESSION_OK) *out = store;
  else json_close(store);
  return status;
}

static pg_session_status json_write(json_store *store, pangu_slice bytes) {
  const char *path = store->path;
  /* Build a replacement log in the same directory. rename is the adoption
   * boundary: a failed pre-rename write leaves the old log byte-for-byte
   * intact. fsync of the file protects process-crash reopen; parent-directory
   * fsync / power-loss guarantees remain an explicit platform follow-up. */
  static _Thread_local uint64_t temp_counter;
  size_t plen = strlen(path);
  if (plen > SIZE_MAX - 64)
    return PG_SESSION_NOMEM;
  char *temp = malloc(plen + 64);
  if (!temp)
    return PG_SESSION_NOMEM;
  snprintf(temp, plen + 64, "%s.tmp.%llu.%llu", path,
           (unsigned long long)uv_hrtime(),
           (unsigned long long)++temp_counter);
  uv_fs_t r;
  int fd=-1;
  size_t offset=0;
#ifdef PG_RECYCLE_LOG
  char *backup=NULL;
  struct stat next={0};
  int watch=-1;
  fd=take_stage(store,bytes);
  if (fd>=0) {
    offset=(size_t)store->spare.identity.st_size;
    backup=temp;
    temp=store->spare.path;
    store->spare.path=NULL;
    watch=store->spare.watch;
    store->spare.watch=-1;
  }
#endif
  if (fd<0) {
    fd = uv_fs_open(NULL,&r,temp,O_WRONLY | O_CREAT | O_EXCL,0600,NULL);
    uv_fs_req_cleanup(&r);
    if (fd<0) {
#ifdef PG_RECYCLE_LOG
      discard_spares(store);
#endif
      free(temp);
      return PG_SESSION_IO;
    }
  }
  size_t write_start=offset;
#ifdef PG_RECYCLE_LOG
  if (offset)
    clone_published(store,fd,bytes,offset,&write_start);
#endif
  int rc=writeparts(fd,bytes.data,bytes.len,write_start);
  if (!rc) rc=syncdata(fd);
#ifdef PG_RECYCLE_LOG
  if (fstat(fd,&next)) rc=-1;
  if (watch>=0) watch=consume_event(watch,IN_MODIFY);
  if (watch<0 && !rc)
    watch=watch_stage(fd);
#endif
  if (closefd(fd)<0) rc=-1;
#ifdef PG_RECYCLE_LOG
  watch=consume_event(watch,IN_CLOSE_WRITE);
  if (!rc && !same_file(temp,&next)) rc=-1;
  int exchanged=0;
  if (!rc && same_file(path,&store->published)) {
    /* RENAME_EXCHANGE atomically installs the staged inode and moves the
     * previously published inode to the private staging name. That preserves
     * the same no-gap adoption boundary while avoiding a separate hardlink
     * and replacement rename on filesystems which implement it. */
    char *exchange_spare=strdup(temp);
    if (exchange_spare && !rename_exchange(temp,path)) {
      store->spare.path=exchange_spare;
      store->spare.identity=store->published;
      store->spare.watch=store->current_watch;
      store->current_watch=-1;
      exchanged=1;
    } else {
      free(exchange_spare);
      if (!backup) {
        backup=malloc(plen+64);
        if (backup) snprintf(backup,plen+64,"%s.tmp.%llu.%llu",path,
          (unsigned long long)uv_hrtime(),(unsigned long long)++temp_counter);
      }
      if (backup && !link(path,backup)) {
        store->spare.path=backup;
        store->spare.identity=store->published;
        store->spare.watch=store->current_watch;
        store->current_watch=-1;
        backup=NULL;
      }
    }
  }
  free(backup);
#endif
  if (!rc && !exchanged) {
    rc=uv_fs_rename(NULL,&r,temp,path,NULL);
    uv_fs_req_cleanup(&r);
  }
#ifdef PG_RECYCLE_LOG
  if (!rc) {
    if (store->current_watch>=0) close(store->current_watch);
    store->current_watch=watch;
    store->published=next;
  } else {
    if (watch>=0) close(watch);
    discard_spares(store);
  }
#endif
#ifdef PG_RECYCLE_LOG
  if (rc<0 && same_file(temp,&next)) unlinkpath(temp);
#else
  if (rc<0) unlinkpath(temp);
#endif
  free(temp);
  return rc < 0 ? PG_SESSION_IO : PG_SESSION_OK;
}

static pg_session_status extend_log(json_store *s, pangu_slice data) {
  if (!data.len || !data.data)
    return PG_SESSION_CORRUPT;
  if (data.len>SIZE_MAX-s->used) return PG_SESSION_NOMEM;
  size_t n=s->used+data.len;
  if (s->capacity<n) {
    size_t cap=n>SIZE_MAX/2 ? n : n*2;
    char *p=realloc(s->history,cap);
    if (!p) return PG_SESSION_NOMEM;
    s->history=p;
    s->capacity=cap;
  }
  memcpy(s->history+s->used,data.data,data.len);
  s->used=n;
  return PG_SESSION_OK;
}

static pg_session_status journal_append(void *handle, pangu_slice data) {
  json_store *s=handle;
  if (!data.len || !data.data || data.data[data.len-1]!='\n')
    return PG_SESSION_INVALID;
  size_t before=s->used;
  pg_session_status z=extend_log(s,data);
  if (z==PG_SESSION_OK) z=json_write(s,(pangu_slice){s->history,s->used});
  if (z!=PG_SESSION_OK) s->used=before;
  return z;
}

#ifdef PANGU_AGENT_SQLITE
typedef struct {
  sqlite3 *db;
  sqlite3_stmt *insert;
} sql_store;
static void sql_dispose(sql_store *store) {
  if (store->insert) {
    sqlite3_finalize(store->insert);
    store->insert=NULL;
  }
  if (store->db) {
    sqlite3_close(store->db);
    store->db=NULL;
  }
}
static void sql_close(void *handle) {
  sql_store *store=handle;
  if (store->insert) {
    sqlite3_finalize(store->insert);
    store->insert=NULL;
  }
  /* Keep the hot journal append-oriented only while the writable owner is
   * active. A clean close checkpoints and returns the database to rollback
   * mode when no reader still pins a WAL frame, preserving dependency-free
   * read-only opens and single-file copies. If a reader prevents that
   * conversion, the consistent WAL files remain recoverable instead. */
  /* A schema query makes externally committed schema frames visible before
   * the mode change; otherwise SQLite can checkpoint this connection's stale
   * schema image over a concurrent trigger/schema update. */
  sqlite3_exec(store->db,"PRAGMA schema_version",NULL,NULL,NULL);
  sqlite3_exec(store->db,"PRAGMA journal_mode=DELETE",NULL,NULL,NULL);
  sql_dispose(store);
  free(store);
}
static void sql_release_bindings(sqlite3_stmt *q) {
  /* reset reports the previous step result, so neither call can be folded
   * into the status of the next append. Clearing is required because record
   * bytes are borrowed only for this call while the statement is cached. */
  (void)sqlite3_reset(q);
  (void)sqlite3_clear_bindings(q);
}
static pg_session_status sql_append(void *handle, pangu_slice bytes) {
  sql_store *store=handle;
  sqlite3 *db=store->db;
  if (!store->insert) {
    int rc=sqlite3_prepare_v2(db,"INSERT INTO pangu_journal(record) VALUES(?)",-1,&store->insert,NULL);
    if (rc!=SQLITE_OK) return PG_SESSION_IO;
  }
  sqlite3_stmt *q=store->insert;
  sql_release_bindings(q);
  int rc=sqlite3_bind_text64(q,1,bytes.data,bytes.len,SQLITE_STATIC,SQLITE_UTF8);
  if (rc==SQLITE_OK) rc=sqlite3_step(q);
  int ok=rc==SQLITE_DONE && sqlite3_changes(db)==1;
  sql_release_bindings(q);
  return ok ? PG_SESSION_OK : PG_SESSION_IO;
}
static pg_session_status sql_replay(sql_store *store, int create, int writable,
                                    pangu_slice initial,
                                    pg_storage_receive receive, void *target) {
  sqlite3 *db=store->db;
  if (sqlite3_exec(db,"PRAGMA synchronous=FULL",NULL,NULL,NULL)!=SQLITE_OK)
    return PG_SESSION_IO;
  /* This table is an append-only large-record journal. WAL avoids rewriting
   * each dirty B-tree page through a rollback journal on every transaction;
   * FULL still synchronizes every commit before success. A small page reduces
   * frame payload amplification for the fixed revision records. Reopening a
   * clean database starts in rollback mode because close restores single-file
   * delivery, so writable opens opt back into WAL. A concurrent rollback-mode
   * reader can temporarily pin the old mode; keeping that correct fallback is
   * better than rejecting the session, while the uncontended hot path uses WAL. */
  if (create && sqlite3_exec(db,"PRAGMA page_size=1024",NULL,NULL,NULL)!=SQLITE_OK)
    return PG_SESSION_IO;
  if (writable) {
    int rc=sqlite3_exec(db,"PRAGMA journal_mode=WAL",NULL,NULL,NULL);
    if (rc!=SQLITE_OK && (create || (rc!=SQLITE_BUSY && rc!=SQLITE_LOCKED)))
      return PG_SESSION_IO;
  }
  if (create && (sqlite3_exec(db,"CREATE TABLE pangu_journal(id INTEGER PRIMARY KEY,"
      "record TEXT NOT NULL)",NULL,NULL,NULL)!=SQLITE_OK ||
      sql_append(store,initial)!=PG_SESSION_OK)) return PG_SESSION_IO;
  sqlite3_stmt *q=NULL;
  if (sqlite3_prepare_v2(db,"SELECT id,record FROM pangu_journal ORDER BY id",
                         -1,&q,NULL)!=SQLITE_OK) return PG_SESSION_CORRUPT;
  json_store log={0};
  pg_session_status z=PG_SESSION_OK;
  sqlite3_int64 id=0;
  int rc;
  while ((rc=sqlite3_step(q))==SQLITE_ROW) {
    const char *p=sqlite3_column_blob(q,1);
    int n=sqlite3_column_bytes(q,1);
    if (sqlite3_column_int64(q,0)!=++id || !p || n<2 || p[n-1]!='\n' || memchr(p,'\n',(size_t)n-1)) {
      z=PG_SESSION_CORRUPT;
      break;
    }
    z=extend_log(&log,(pangu_slice){p,(size_t)n});
    if (z!=PG_SESSION_OK) break;
  }
  if (sqlite3_finalize(q)!=SQLITE_OK || (z==PG_SESSION_OK && rc!=SQLITE_DONE))
    z=PG_SESSION_IO;
  if (z==PG_SESSION_OK)
    z=log.used ? receive(target,(pangu_slice){log.history,log.used}) : PG_SESSION_CORRUPT;
  free(log.history);
  return z;
}
static pg_session_status sql_journal_open(void *ctx, const pg_session_options *o,
    pangu_slice initial, pg_storage_receive receive, void *target,
    void **out, pg_session_diagnostic *diag) {
  (void)ctx;
  if (!o->path.len) return PG_SESSION_INVALID;
  char *path = copy_path(o->path);
  if (!path) return PG_SESSION_NOMEM;
  sqlite3 *db = NULL;
  sql_store *store=calloc(1,sizeof(*store));
  if (!store) { free(path); return PG_SESSION_NOMEM; }
  pg_session_status status = o->create ? create_file(path, (pangu_slice){0}, diag)
                                        : PG_SESSION_OK;
  if (status == PG_SESSION_OK) {
    int rc = pg_sqlite_initialize();
    if (rc == SQLITE_OK)
      rc = sqlite3_open_v2(path, &db, o->read_only ? SQLITE_OPEN_READONLY
                                                     : SQLITE_OPEN_READWRITE, NULL);
    store->db=db;
    if (rc != SQLITE_OK) {
      if (diag) diag->native_code = rc;
      status = rc == SQLITE_CANTOPEN ? PG_SESSION_NOT_FOUND : PG_SESSION_IO;
    } else {
      status = sql_replay(store, o->create, !o->read_only, initial, receive, target);
    }
    if (status != PG_SESSION_OK) {
      sql_dispose(store);
      free(store);
      if (o->create) unlinkpath(path);
    } else *out = store;
  } else free(store);
  free(path);
  return status;
}

#endif

const pg_storage_service *pg_storage_builtin(pg_session_backend backend) {
  static const pg_storage_service memory = {
      sizeof(memory), memory_open, memory_write, memory_close};
  switch (backend) {
    case PG_STORE_MEMORY: return &memory;
    case PG_STORE_JSONL: {
      static const pg_storage_service journal = {
          sizeof(journal), journal_open, journal_append, json_close};
      return &journal;
    }
#ifdef PANGU_AGENT_SQLITE
    case PG_STORE_SQLITE: {
      static const pg_storage_service journal = {
          sizeof(journal), sql_journal_open, sql_append, sql_close};
      return &journal;
    }

#endif
    default: return NULL;
  }
}
