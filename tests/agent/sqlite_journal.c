/* Direct SQLite journal fault injection: statement reuse, borrowed binding
 * lifetime, WAL reopen, concurrent readers and crash recovery. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <pangu/agent/session.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <io.h>
#include <process.h>
#else
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#endif

#define S(s) ((pangu_slice){s, sizeof(s) - 1})

static sqlite3_mem_methods base_mem, fault_mem;
static int faulted;
static unsigned allocation_serial, fault_at;

static int take_fault(void) {
  ++allocation_serial;
  if (fault_at && allocation_serial >= fault_at) {
    fault_at = 0;
    ++faulted;
    return 1;
  }
  return 0;
}
static void *fault_malloc(int n) {
  return take_fault() ? NULL : base_mem.xMalloc(n);
}
static void fault_free(void *p) { base_mem.xFree(p); }
static void *fault_realloc(void *p, int n) {
  return take_fault() ? NULL : base_mem.xRealloc(p, n);
}
static int fault_size(void *p) { return base_mem.xSize(p); }
static int fault_roundup(int n) { return base_mem.xRoundup(n); }
static int fault_init(void *p) {
  (void)p;
  return base_mem.xInit ? base_mem.xInit(base_mem.pAppData) : SQLITE_OK;
}
static void fault_shutdown(void *p) {
  (void)p;
  if (base_mem.xShutdown) base_mem.xShutdown(base_mem.pAppData);
}
static void install_fault_allocator(void) {
  memset(&base_mem, 0, sizeof(base_mem));
  assert(sqlite3_config(SQLITE_CONFIG_GETMALLOC, &base_mem) == SQLITE_OK);
  fault_mem = base_mem;
  fault_mem.xMalloc = fault_malloc;
  fault_mem.xFree = fault_free;
  fault_mem.xRealloc = fault_realloc;
  fault_mem.xSize = fault_size;
  fault_mem.xRoundup = fault_roundup;
  fault_mem.xInit = fault_init;
  fault_mem.xShutdown = fault_shutdown;
  assert(sqlite3_config(SQLITE_CONFIG_MALLOC, &fault_mem) == SQLITE_OK);
}

typedef struct {
  char *bytes;
  size_t len;
  size_t calls;
} capture;
static pg_session_status capture_receive(void *ctx, pangu_slice bytes) {
  capture *c = ctx;
  assert(bytes.len);
  if (bytes.len > SIZE_MAX - c->len - 1) return PG_SESSION_NOMEM;
  char *joined = realloc(c->bytes, c->len + bytes.len + 1);
  if (!joined) return PG_SESSION_NOMEM;
  c->bytes = joined;
  memcpy(c->bytes + c->len, bytes.data, bytes.len);
  c->len += bytes.len;
  c->bytes[c->len] = 0;
  ++c->calls;
  return PG_SESSION_OK;
}
static void capture_free(capture *c) {
  free(c->bytes);
  memset(c, 0, sizeof(*c));
}
static void expect_capture(capture *c, const char *expected) {
  size_t n = strlen(expected);
  assert(c->calls == 1 && c->len == n && !memcmp(c->bytes, expected, n));
}
typedef struct {
  const char *prefix;
  size_t len;
} record_spec;
static char *heap_record(const char *prefix, size_t len);
static void expect_capture_records(capture *c, const record_spec *specs,
                                   size_t count) {
  size_t n = 2, off = 2;
  for (size_t k = 0; k < count; k++) n += specs[k].len;
  assert(c->calls == count + 1 && c->len == n && !memcmp(c->bytes, "0\n", 2));
  for (size_t k = 0; k < count; k++) {
    char *record = heap_record(specs[k].prefix, specs[k].len);
    assert(!memcmp(c->bytes + off, record, specs[k].len));
    free(record);
    off += specs[k].len;
  }
}

static void sidecar_path(char *out, size_t capacity, const char *path,
                         const char *suffix) {
  size_t a = strlen(path), b = strlen(suffix);
  assert(a + b < capacity);
  memcpy(out, path, a);
  memcpy(out + a, suffix, b + 1);
}
static void remove_sidecars(const char *path) {
  char side[1024];
  remove(path);
  sidecar_path(side, sizeof(side), path, "-wal");
  remove(side);
  sidecar_path(side, sizeof(side), path, "-shm");
  remove(side);
  sidecar_path(side, sizeof(side), path, "-journal");
  remove(side);
}
static int exists(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  fclose(f);
  return 1;
}
static int sidecar_exists(const char *path, const char *suffix) {
  char side[1024];
  sidecar_path(side, sizeof(side), path, suffix);
  return exists(side);
}

static pg_session_status open_store_status(const pg_storage_service *service,
    const char *path, int create, int read_only, void **out, capture *c) {
  memset(c, 0, sizeof(*c));
  pg_session_options options = {{path, strlen(path)}, PG_STORE_SQLITE, create, read_only};
  return service->open(NULL, &options, S("0\n"), capture_receive, c, out, NULL);
}
static void open_store(const pg_storage_service *service, const char *path,
                       int create, int read_only, void **out, capture *c) {
  pg_session_status z = open_store_status(service, path, create, read_only, out, c);
  assert(z == PG_SESSION_OK && *out && c->calls);
}

static void journal_mode(const char *path, char *out, size_t capacity) {
  sqlite3 *db = NULL;
  assert(sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
  sqlite3_stmt *q = NULL;
  assert(sqlite3_prepare_v2(db, "PRAGMA journal_mode", -1, &q, NULL) == SQLITE_OK);
  assert(sqlite3_step(q) == SQLITE_ROW);
  const unsigned char *mode = sqlite3_column_text(q, 0);
  assert(mode && strlen((const char *)mode) < capacity);
  strcpy(out, (const char *)mode);
  assert(sqlite3_finalize(q) == SQLITE_OK);
  assert(sqlite3_close(db) == SQLITE_OK);
}
static void expect_mode(const char *path, const char *expected) {
  char mode[32];
  journal_mode(path, mode, sizeof(mode));
  assert(!strcmp(mode, expected));
}
static void expect_single_file(const char *path) {
  expect_mode(path, "delete");
  assert(!sidecar_exists(path, "-wal"));
  assert(!sidecar_exists(path, "-shm"));
  assert(!sidecar_exists(path, "-journal"));
}

static char *heap_record(const char *prefix, size_t len) {
  size_t at = strlen(prefix);
  assert(at + 1 < len);
  char *p = malloc(len + 1);
  assert(p);
  memcpy(p, prefix, at);
  memset(p + at, 'x', len - at);
  p[len - 1] = '\n';
  p[len] = 0;
  return p;
}
static void exec_sql(sqlite3 *db, const char *sql) {
  char *error = NULL;
  assert(sqlite3_exec(db, sql, NULL, NULL, &error) == SQLITE_OK);
  assert(!error);
}

static void fault_retry_and_lifetime(const pg_storage_service *service) {
  const char *path = "sqlite-journal-retry.db";
  remove_sidecars(path);
  capture c;
  void *store = NULL;
  open_store(service, path, 1, 0, &store, &c);
  expect_capture(&c, "0\n");
  capture_free(&c);
  expect_mode(path, "wal");

  sqlite3 *control = NULL;
  assert(sqlite3_open_v2(path, &control, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK);
  exec_sql(control, "CREATE TRIGGER fail_insert BEFORE INSERT ON pangu_journal "
                    "BEGIN SELECT RAISE(ABORT,'fixture'); END");
  char *lost = heap_record("lost", 32);
  assert(service->append(store, (pangu_slice){lost, 32}) == PG_SESSION_IO);
  free(lost);
  exec_sql(control, "DROP TRIGGER fail_insert");
  assert(sqlite3_close(control) == SQLITE_OK);

  char *kept = heap_record("kept", 32);
  assert(service->append(store, (pangu_slice){kept, 32}) == PG_SESSION_OK);
  free(kept);
  service->close(store);
  expect_single_file(path);

  open_store(service, path, 0, 1, &store, &c);
  service->close(store);
  expect_capture_records(&c, &(record_spec){"kept", 32}, 1);
  capture_free(&c);

  open_store(service, path, 0, 0, &store, &c);
  capture_free(&c);
  expect_mode(path, "wal");
  char *again = heap_record("again", 32);
  assert(service->append(store, (pangu_slice){again, 32}) == PG_SESSION_OK);
  free(again);
  service->close(store);
  expect_single_file(path);

  open_store(service, path, 0, 1, &store, &c);
  service->close(store);
  {
    const record_spec records[] = {{"kept", 32}, {"again", 32}};
    expect_capture_records(&c, records, 2);
  }
  capture_free(&c);
  remove_sidecars(path);
}

static void wal_concurrent_reader(const pg_storage_service *service) {
  const char *path = "sqlite-journal-reader.db";
  remove_sidecars(path);
  capture c;
  void *writer = NULL;
  open_store(service, path, 1, 0, &writer, &c);
  capture_free(&c);
  expect_mode(path, "wal");

  void *readonly = NULL;
  open_store(service, path, 0, 1, &readonly, &c);
  service->close(readonly);
  expect_capture(&c, "0\n");
  capture_free(&c);

  sqlite3 *reader = NULL;
  assert(sqlite3_open_v2(path, &reader, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
  exec_sql(reader, "BEGIN");
  sqlite3_stmt *q = NULL;
  assert(sqlite3_prepare_v2(reader, "SELECT count(*) FROM pangu_journal", -1, &q, NULL) == SQLITE_OK);
  assert(sqlite3_step(q) == SQLITE_ROW);
  assert(sqlite3_column_int64(q, 0) == 1);
  assert(sqlite3_finalize(q) == SQLITE_OK);

  char *commit = heap_record("commit", 32);
  assert(service->append(writer, (pangu_slice){commit, 32}) == PG_SESSION_OK);
  free(commit);
  service->close(writer);

  open_store(service, path, 0, 1, &writer, &c);
  service->close(writer);
  expect_capture_records(&c, &(record_spec){"commit", 32}, 1);
  capture_free(&c);
  exec_sql(reader, "COMMIT");
  assert(sqlite3_close(reader) == SQLITE_OK);

  open_store(service, path, 0, 0, &writer, &c);
  capture_free(&c);
  expect_mode(path, "wal");
  service->close(writer);
  expect_single_file(path);
  remove_sidecars(path);
}

static void open_allocation_failure_cleanup(const pg_storage_service *service) {
  const char *path = "sqlite-journal-open-nomem.db";
  remove_sidecars(path);
  capture c;
  void *store = NULL;
  allocation_serial = 0;
  fault_at = 0;
  open_store(service, path, 1, 0, &store, &c);
  capture_free(&c);
  unsigned total = allocation_serial;
  service->close(store);
  remove_sidecars(path);

  int saw_failure = 0;
  for (unsigned offset = 0; offset < 6; offset++) {
    allocation_serial = 0;
    faulted = 0;
    fault_at = total > offset ? total - offset : 1;
    store = NULL;
    pg_session_status z = open_store_status(service, path, 1, 0, &store, &c);
    fault_at = 0;
    if (z == PG_SESSION_OK) {
      service->close(store);
      capture_free(&c);
    } else {
      saw_failure = 1;
      assert(!store && faulted);
      capture_free(&c);
    }
    remove_sidecars(path);
  }
  assert(saw_failure);

  faulted = 0;
  open_store(service, path, 1, 0, &store, &c);
  capture_free(&c);
  service->close(store);
  expect_single_file(path);
  remove_sidecars(path);
}

static void allocation_failure_retry(const pg_storage_service *service) {
  const char *path = "sqlite-journal-nomem.db";
  remove_sidecars(path);
  capture c;
  void *store = NULL;
  open_store(service, path, 1, 0, &store, &c);
  capture_free(&c);

  enum { record_len = 200000 };
  char *large = heap_record("large", record_len);
  faulted = 0;
  fault_at = allocation_serial + 1;
  assert(service->append(store, (pangu_slice){large, record_len}) == PG_SESSION_IO);
  assert(faulted);
  assert(service->append(store, (pangu_slice){large, record_len}) == PG_SESSION_OK);
  free(large);
  service->close(store);
  expect_single_file(path);

  open_store(service, path, 0, 1, &store, &c);
  service->close(store);
  assert(c.len == 2 + record_len && !memcmp(c.bytes, "0\n", 2) &&
         !memcmp(c.bytes + 2, "large", 5) && c.bytes[c.len - 1] == '\n');
  capture_free(&c);
  remove_sidecars(path);
}

static void crash_child(const char *path) {
  const pg_storage_service *service = pg_storage_builtin(PG_STORE_SQLITE);
  capture c;
  void *store = NULL;
  open_store(service, path, 1, 0, &store, &c);
  capture_free(&c);
  char *kept = heap_record("crash", 32);
  assert(service->append(store, (pangu_slice){kept, 32}) == PG_SESSION_OK);
  free(kept);
  _Exit(73);
}

static void crash_recovery(const pg_storage_service *service, const char *self) {
  const char *path = "sqlite-journal-crash.db";
  remove_sidecars(path);
#if defined(_WIN32)
  intptr_t rc = _spawnl(_P_WAIT, self, self, "crash-child", path, NULL);
  assert(rc == 73);
#else
  pid_t pid = fork();
  assert(pid >= 0);
  if (!pid) {
    if (strchr(self, '/'))
      execl(self, self, "crash-child", path, (char *)NULL);
    else
      execlp(self, self, "crash-child", path, (char *)NULL);
    _Exit(127);
  }
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 73);
#endif
  capture c;
  void *store = NULL;
  open_store(service, path, 0, 1, &store, &c);
  service->close(store);
  expect_capture_records(&c, &(record_spec){"crash", 32}, 1);
  capture_free(&c);

  open_store(service, path, 0, 0, &store, &c);
  capture_free(&c);
  expect_mode(path, "wal");
  service->close(store);
  expect_single_file(path);
  remove_sidecars(path);
}

int main(int argc, char **argv) {
  install_fault_allocator();
  if (argc == 3 && !strcmp(argv[1], "crash-child"))
    crash_child(argv[2]);
  const pg_storage_service *service = pg_storage_builtin(PG_STORE_SQLITE);
  assert(service && service->size == sizeof(*service));
  fault_retry_and_lifetime(service);
  wal_concurrent_reader(service);
  open_allocation_failure_cleanup(service);
  allocation_failure_retry(service);
  crash_recovery(service, argv[0]);
  puts("sqlite journal: fault retry, binding lifetime, WAL reopen/readers, allocation failure, crash recovery passed");
  return 0;
}
