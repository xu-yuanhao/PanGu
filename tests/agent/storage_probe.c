/* Minimal direct storage-ABI probe for cross-architecture filesystem measurements. */
#define _POSIX_C_SOURCE 200809L
#include <pangu/agent/session.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
  size_t record_len;
  size_t commits;
  size_t seen;
  int failed;
} capture;

static void fill_record(char *record, size_t len, size_t commit) {
  memset(record, 'a' + (int)(commit % 26), len - 1);
  record[len - 1] = '\n';
}

static int matches_record(const char *at, size_t len, size_t commit) {
  char expect[256];
  size_t pos = 0;
  while (pos + 1 < len) {
    size_t chunk = len - 1 - pos;
    if (chunk > sizeof expect) chunk = sizeof expect;
    memset(expect, 'a' + (int)(commit % 26), chunk);
    if (memcmp(at + pos, expect, chunk)) return 0;
    pos += chunk;
  }
  return at[len - 1] == '\n';
}

static pg_session_status receive_log(void *ctx, pangu_slice bytes) {
  capture *c = ctx;
  int ok;
  if (!c->seen) ok = bytes.len == 2 && !memcmp(bytes.data, "0\n", 2);
  else ok = bytes.len == c->record_len &&
            matches_record(bytes.data, bytes.len, c->seen - 1);
  if (!ok || c->seen > c->commits) {
    c->failed = 1;
    return PG_SESSION_CORRUPT;
  }
  ++c->seen;
  return PG_SESSION_OK;
}

typedef struct { unsigned long long wchar, write_bytes, syscw; } io_counters;
static io_counters read_io(void) {
  io_counters out = {0};
  FILE *f = fopen("/proc/self/io", "r");
  if (!f) return out;
  char key[64];
  unsigned long long value;
  while (fscanf(f, "%63[^:]: %llu\n", key, &value) == 2) {
    if (!strcmp(key, "wchar")) out.wchar = value;
    else if (!strcmp(key, "write_bytes")) out.write_bytes = value;
    else if (!strcmp(key, "syscw")) out.syscw = value;
  }
  fclose(f);
  return out;
}

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
}

static pg_session_status open_store(const pg_storage_service *service,
    const char *path, int create, int read_only, capture *capture_, void **handle) {
  pg_session_options options = {{path, strlen(path)}, PG_STORE_JSONL, create, read_only};
  pg_session_diagnostic diagnostic = {0};
  capture_->seen = 0;
  pg_session_status status = service->open(NULL, &options, (pangu_slice){"0\n", 2},
                                           receive_log, capture_, handle, &diagnostic);
  if (status == PG_SESSION_OK && capture_->seen != capture_->commits + 1) {
    capture_->failed = 1;
    service->close(*handle);
    *handle = NULL;
    return PG_SESSION_CORRUPT;
  }
  return status;
}

int main(int argc, char **argv) {
  if (argc != 4 && argc != 5) return 2;
  const char *path = argv[1];
  size_t commits = (size_t)strtoul(argv[2], NULL, 10);
  size_t record_len = (size_t)strtoul(argv[3], NULL, 10);
  size_t reader_limit = argc == 5 ? (size_t)strtoul(argv[4], NULL, 10) : 0;
  if (!commits || record_len < 2 || record_len > 1024 * 1024 || reader_limit > 16) return 2;
  const pg_storage_service *service = pg_storage_builtin(PG_STORE_JSONL);
  char *record = malloc(record_len);
  if (!service || !record) return 3;
  remove(path);
  capture cap = {.record_len = record_len};
  void *store = NULL;
  if (open_store(service, path, 1, 0, &cap, &store) != PG_SESSION_OK) return 4;
  int readers[16];
  for (size_t i = 0; i < 16; ++i) readers[i] = -1;
  size_t reader_count = 0;
  io_counters before = read_io();
  double started = now_ms();
  for (size_t i = 0; i < commits; ++i) {
    fill_record(record, record_len, i);
    if (service->append(store, (pangu_slice){record, record_len}) != PG_SESSION_OK) return 5;
    ++cap.commits;
    if (reader_limit) {
      if (reader_count == reader_limit) {
        close(readers[0]);
        memmove(readers, readers + 1, (reader_limit - 1) * sizeof(*readers));
        --reader_count;
      }
      readers[reader_count++] = open(path, O_RDONLY | O_CLOEXEC);
      if (readers[reader_count - 1] < 0) return 10;
    }
  }
  double finished = now_ms();
  io_counters after = read_io();
  for (size_t i = 0; i < reader_count; ++i) close(readers[i]);
  service->close(store);

  store = NULL;
  if (open_store(service, path, 0, 0, &cap, &store) != PG_SESSION_OK) return 6;
  fill_record(record, record_len, cap.commits);
  if (service->append(store, (pangu_slice){record, record_len}) != PG_SESSION_OK) return 7;
  ++cap.commits;
  service->close(store);

  store = NULL;
  if (open_store(service, path, 0, 1, &cap, &store) != PG_SESSION_OK) return 8;
  service->close(store);
  free(record);
  if (cap.failed) return 9;
  printf("{\"commits\":%zu,\"record_len\":%zu,\"readers\":%zu,\"work_ms\":%.3f,"
         "\"wchar\":%llu,\"write_bytes\":%llu,\"syscw\":%llu}\n",
         commits, record_len, reader_limit, finished - started,
         after.wchar - before.wchar, after.write_bytes - before.write_bytes,
         after.syscw - before.syscw);
  return 0;
}
