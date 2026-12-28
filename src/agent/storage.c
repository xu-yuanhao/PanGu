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
static int write_at(int fd, const char *p, size_t n, uint64_t offset) {
  size_t done = 0;
  if (offset > INT64_MAX || n > INT64_MAX - offset)
    return -1;
  while (done < n) {
    size_t chunk = n - done;
    if (chunk > INT_MAX)
      chunk = INT_MAX;
    uv_buf_t b = uv_buf_init((char *)p + done, (unsigned)chunk);
    uv_fs_t r;
    int z = uv_fs_write(NULL, &r, fd, &b, 1, (int64_t)(offset + done), NULL);
    uv_fs_req_cleanup(&r);
    if (z <= 0)
      return -1;
    done += (size_t)z;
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
  int rc = write_at(fd, p, n, offset);
  return rc ? rc : syncdata(fd);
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

/* The framed journal keeps one immutable committed prefix in a sibling data
 * file. The public path is a fixed-size, two-slot manifest naming the committed
 * end and the checksum of the last frame. Readers therefore keep a stable
 * manifest inode and length while the data file may grow; committed payload
 * bytes are never rewritten. Frames carry their length, xxHash64 checksum and
 * an explicit commit marker so a torn tail can be discarded without guessing. */
static uint64_t rotl64(uint64_t v, int bits) {
  return (v << bits) | (v >> (64 - bits));
}
static uint64_t xxh64_round(uint64_t acc, uint64_t input) {
  const uint64_t prime1 = 11400714785074694791ULL;
  const uint64_t prime2 = 14029467366897019727ULL;
  acc += input * prime2;
  acc = rotl64(acc, 31);
  return acc * prime1;
}
static uint64_t xxh64_merge(uint64_t acc, uint64_t lane) {
  const uint64_t prime1 = 11400714785074694791ULL;
  const uint64_t prime4 = 9650029242287828579ULL;
  acc ^= xxh64_round(0, lane);
  return acc * prime1 + prime4;
}
static uint64_t read64le(const unsigned char *p) {
  uint64_t v;
#if defined(_WIN32) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  /* Disk lanes may be unaligned. memcpy also avoids aliasing the payload. */
  memcpy(&v, p, sizeof v);
#else
  v = 0;
  for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
#endif
  return v;
}
static uint32_t read32le(const unsigned char *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t xxh64(const void *input, size_t len) {
  const uint64_t prime1 = 11400714785074694791ULL;
  const uint64_t prime2 = 14029467366897019727ULL;
  const uint64_t prime3 = 1609587929392839161ULL;
  const uint64_t prime4 = 9650029242287828579ULL;
  const uint64_t prime5 = 2870177450012600261ULL;
  const unsigned char *p = input, *end = p + len;
  uint64_t h;
  if (len >= 32) {
    uint64_t v1 = prime1 + prime2, v2 = prime2, v3 = 0, v4 = 0 - prime1;
    do {
      v1 = xxh64_round(v1, read64le(p));
      v2 = xxh64_round(v2, read64le(p + 8));
      v3 = xxh64_round(v3, read64le(p + 16));
      v4 = xxh64_round(v4, read64le(p + 24));
      p += 32;
    } while (end - p >= 32);
    h = rotl64(v1, 1) + rotl64(v2, 7) + rotl64(v3, 12) + rotl64(v4, 18);
    h = xxh64_merge(h, v1);
    h = xxh64_merge(h, v2);
    h = xxh64_merge(h, v3);
    h = xxh64_merge(h, v4);
  } else h = prime5;
  h += len;
  while (end - p >= 8) {
    h ^= xxh64_round(0, read64le(p));
    h = rotl64(h, 27) * prime1 + prime4;
    p += 8;
  }
  if (end - p >= 4) {
    h ^= (uint64_t)read32le(p) * prime1;
    h = rotl64(h, 23) * prime2 + prime3;
    p += 4;
  }
  while (p < end) {
    h ^= (uint64_t)*p++ * prime5;
    h = rotl64(h, 11) * prime1;
  }
  h ^= h >> 33;
  h *= prime2;
  h ^= h >> 29;
  h *= prime3;
  return h ^ (h >> 32);
}

typedef struct {
  char *path, *log_path;
  int fd, manifest_fd;
  unsigned repair_slots;
  uint64_t offset, last_hash, sequence;
} json_store;

#define FRAME_HEAD_LEN 40u
#define FRAME_TAIL "#PGCOMMIT\n"
#define FRAME_TAIL_LEN 10u
#define FRAME_OVERHEAD (FRAME_HEAD_LEN + FRAME_TAIL_LEN)
#define FRAME_ALIGN 512u

static int read_exact(int fd, char *out, size_t len, uint64_t offset) {
  size_t done = 0;
  while (done < len) {
    size_t chunk = len - done;
    if (chunk > INT_MAX) chunk = INT_MAX;
    uv_buf_t b = uv_buf_init(out + done, (unsigned)chunk);
    uv_fs_t r;
    int n = uv_fs_read(NULL, &r, fd, &b, 1, (int64_t)(offset + done), NULL);
    uv_fs_req_cleanup(&r);
    if (!n) return -2;
    if (n < 0) return -1;
    done += (size_t)n;
  }
  return 0;
}
static int writev_at(int fd, uv_buf_t *bufs, unsigned count, uint64_t offset) {
  while (count) {
    uv_fs_t r;
    int z = uv_fs_write(NULL, &r, fd, bufs, count, (int64_t)offset, NULL);
    uv_fs_req_cleanup(&r);
    if (z <= 0) return -1;
    offset += (uint64_t)z;
    unsigned left = (unsigned)z;
    while (left && count) {
      if ((size_t)left < bufs[0].len) {
        bufs[0].base += left;
        bufs[0].len -= left;
        left = 0;
      } else {
        left -= (unsigned)bufs[0].len;
        bufs++;
        count--;
      }
    }
  }
  return 0;
}
static int frame_header(char out[FRAME_HEAD_LEN + 1], uint64_t len,
                        uint64_t hash) {
  int n = snprintf(out, FRAME_HEAD_LEN + 1, "#PGJ3 %016llx %016llx\n",
                   (unsigned long long)len, (unsigned long long)hash);
  return n == (int)FRAME_HEAD_LEN ? n : -1;
}
static int frame_layout(uint64_t offset, uint64_t len, uint64_t *raw_out,
                        uint64_t *end_out) {
  if (!len || offset % FRAME_ALIGN || offset > UINT64_MAX - FRAME_OVERHEAD ||
      len > UINT64_MAX - FRAME_OVERHEAD - offset)
    return -1;
  uint64_t raw = offset + FRAME_OVERHEAD + len;
  uint64_t padding = (FRAME_ALIGN - raw % FRAME_ALIGN) % FRAME_ALIGN;
  if (raw > UINT64_MAX - padding) return -1;
  *raw_out = raw;
  *end_out = raw + padding;
  return 0;
}
static int write_frame(int fd, pangu_slice data, uint64_t offset,
                       uint64_t *hash_out, uint64_t *end_out) {
  uint64_t raw = 0, end = 0;
  if (frame_layout(offset, data.len, &raw, &end)) return -1;
  uint64_t hash = xxh64(data.data, data.len);
  char head[FRAME_HEAD_LEN + 1];
  int hn = frame_header(head, data.len, hash);
  if (hn < 0) return -1;
  /* Pad after the commit marker to a 512-byte boundary. Synchronous small
   * appends otherwise rewrite the same partially filled filesystem sector on
   * nearly every commit. Padding is deterministic from the payload length, so
   * it costs no extra header bytes and normally only a few dozen bytes. */
  static const char tail_padding[FRAME_TAIL_LEN + FRAME_ALIGN - 1] = FRAME_TAIL;
  uint64_t padding = end - raw;
  uint64_t tail_len = FRAME_TAIL_LEN + padding;
  int wrote;
  if (end - offset <= 2048) {
    /* Pack small frames instead of depending on the platform's positional
     * writev. Static libuv builds can otherwise emulate it with three separate
     * positioned writes; the copy is bounded and small beside fdatasync. */
    char packed[2048];
    memcpy(packed, head, (size_t)hn);
    memcpy(packed + hn, data.data, data.len);
    memcpy(packed + hn + data.len, tail_padding, (size_t)tail_len);
    wrote = write_at(fd, packed, (size_t)(end - offset), offset);
  } else if (data.len <= INT_MAX && end - offset <= INT_MAX) {
    uv_buf_t parts[3] = {
        uv_buf_init(head, (unsigned)hn),
        uv_buf_init((char *)data.data, (unsigned)data.len),
        uv_buf_init((char *)tail_padding, (unsigned)tail_len)};
    wrote = writev_at(fd, parts, 3, offset);
  } else {
    wrote = write_at(fd, head, (size_t)hn, offset) ||
            write_at(fd, data.data, data.len, offset + (uint64_t)hn) ||
            write_at(fd, tail_padding, (size_t)tail_len,
                     offset + (uint64_t)hn + data.len);
  }
  if (wrote || syncdata(fd))
    return -1;
  *hash_out = hash;
  *end_out = end;
  return 0;
}
#define MANIFEST_SLOT_LEN 128u
#define MANIFEST_FIELDS_LEN 40u
#define MANIFEST_LEN (2u * MANIFEST_SLOT_LEN)
#define MANIFEST_MAGIC "PGJ3SLT1"

static void put64le(char *out, uint64_t value) {
  for (unsigned i = 0; i < 8; i++) out[i] = (char)(value >> (8*i));
}
static uint64_t get64le(const char *in) {
  return read64le((const unsigned char *)in);
}
static int decode_manifest_slot(const char slot[MANIFEST_SLOT_LEN],
                                uint64_t *sequence, uint64_t *offset,
                                uint64_t *hash) {
  if (memcmp(slot, MANIFEST_MAGIC, 8)) return -1;
  uint64_t seq = get64le(slot + 8), end = get64le(slot + 16);
  uint64_t h = get64le(slot + 24), check = get64le(slot + 32);
  if (!seq || !end || end % FRAME_ALIGN || xxh64(slot, 32) != check)
    return -1;
  for (size_t i = MANIFEST_FIELDS_LEN; i < MANIFEST_SLOT_LEN; i++)
    if (slot[i]) return -1;
  *sequence = seq;
  *offset = end;
  *hash = h;
  return 0;
}
static pg_session_status read_manifest(int fd, unsigned *repair, uint64_t *sequence,
                                       uint64_t *offset, uint64_t *hash) {
  uv_fs_t r;
  int n = uv_fs_fstat(NULL, &r, fd, NULL);
  uint64_t size = n < 0 ? 0 : (uint64_t)r.statbuf.st_size;
  uv_fs_req_cleanup(&r);
  if (n < 0) return PG_SESSION_IO;
  if (size != MANIFEST_LEN) return PG_SESSION_CORRUPT;
  char manifest[MANIFEST_LEN];
  int rc = read_exact(fd, manifest, sizeof manifest, 0);
  if (rc) return rc == -1 ? PG_SESSION_IO : PG_SESSION_CORRUPT;
  uint64_t seq[2] = {0, 0}, end[2] = {0, 0}, h[2] = {0, 0};
  int valid[2] = {
      !decode_manifest_slot(manifest, seq, end, h),
      !decode_manifest_slot(manifest + MANIFEST_SLOT_LEN,
                            seq + 1, end + 1, h + 1)};
  if (!valid[0] && !valid[1]) return PG_SESSION_CORRUPT;
  /* A torn slot may contain nonzero padding. Repair that slot in full
   * when it is next published, without mutating the file during open. */
  *repair = (!valid[0] ? 1u : 0u) | (!valid[1] ? 2u : 0u);
  int newest = valid[1] && (!valid[0] || seq[1] > seq[0]);
  *sequence = seq[newest];
  *offset = end[newest];
  *hash = h[newest];
  return PG_SESSION_OK;
}
/* The manifest is a fixed-size, two-slot commit pointer. Each slot carries a
 * sequence, checksum and zero padding; a partially written slot is therefore
 * distinguishable from the previous slot without rename metadata traffic on
 * every commit. The data frame itself is fdatasynced before its slot update.
 * Power-loss durability of the commit-pointer update remains the same explicit
 * platform follow-up as directory ordering was in the prior replacement
 * journal; process-crash visibility is required by the storage contract. */
static int write_manifest_slot(int fd, uint64_t sequence, uint64_t offset,
                               uint64_t hash, unsigned repair) {
  char slot[MANIFEST_SLOT_LEN] = {0};
  memcpy(slot, MANIFEST_MAGIC, 8);
  put64le(slot + 8, sequence);
  put64le(slot + 16, offset);
  put64le(slot + 24, hash);
  put64le(slot + 32, xxh64(slot, 32));
  /* Creation zero-fills both slots via ftruncate. Validated padding is
   * invariant under serialized writers, including short prefix writes. */
  unsigned index = (unsigned)(sequence & 1u);
  size_t n = (repair & (1u << index)) ? sizeof slot : MANIFEST_FIELDS_LEN;
  return write_at(fd, slot, n, index * MANIFEST_SLOT_LEN);
}
static pg_session_status create_manifest(const char *path, uint64_t offset,
                                         uint64_t hash, int *fd_out,
                                         pg_session_diagnostic *diag) {
  uv_fs_t r;
  int fd = uv_fs_open(NULL, &r, path, O_RDWR | O_CREAT | O_EXCL, 0600, NULL);
  uv_fs_req_cleanup(&r);
  if (fd < 0) {
    if (diag) diag->native_code = fd;
    return PG_SESSION_IO;
  }
  int rc = uv_fs_ftruncate(NULL, &r, fd, MANIFEST_LEN, NULL);
  uv_fs_req_cleanup(&r);
  if (!rc) rc = write_manifest_slot(fd, 1, offset, hash, 0);
  if (!rc) rc = syncdata(fd);
  if (rc) {
    closefd(fd);
    return PG_SESSION_IO;
  }
  /* Creation owns the only synchronization of this small fixed file. Later
   * slot writes reuse the same blocks and only need process-crash visibility
   * under the journal's established durability contract. */
  *fd_out = fd;
  return PG_SESSION_OK;
}
static int parse_frame_header(const char head[FRAME_HEAD_LEN], uint64_t *len,
                              uint64_t *hash) {
  /* Accept exactly the lowercase, zero-padded wire representation. */
  if (memcmp(head, "#PGJ3 ", 6) || head[22] != ' ' || head[39] != '\n') return -1;
  uint64_t fields[2] = {0};
  for (unsigned k = 0; k < 2; k++) {
    for (unsigned i = 0; i < 16; i++) {
      unsigned c = (unsigned char)head[6 + 17*k + i];
      if (c - '0' <= 9) c -= '0';
      else if (c - 'a' <= 5) c = c - 'a' + 10;
      else return -1;
      fields[k] = (fields[k] << 4) | c;
    }
  }
  *len = fields[0];
  *hash = fields[1];
  return 0;
}
/* Prefetch only committed bytes. If a speculative read hits EOF or an I/O
 * error, retry just the required range to preserve per-frame diagnostics. */
typedef struct {
  uint64_t begin, end;
  char data[4096];
} replay_window;

static int replay_header(int fd, replay_window *w, uint64_t pos, uint64_t committed,
                         const char **head) {
  if (pos + FRAME_HEAD_LEN > w->end) {
    size_t n = committed - pos < sizeof w->data ? (size_t)(committed - pos) : sizeof w->data;
    if (read_exact(fd, w->data, n, pos)) {
      n = FRAME_HEAD_LEN;
      int rc = read_exact(fd, w->data, n, pos);
      if (rc) return rc;
    }
    w->begin = pos;
    w->end = pos + n;
  }
  *head = w->data + (size_t)(pos - w->begin);
  return 0;
}
static pg_session_status journal_replay(replay_window *window, int fd, uint64_t committed,
                                        uint64_t expected_hash,
                                        pg_storage_receive receive, void *ctx,
                                        pg_session_diagnostic *diag) {
  if (!committed || committed > INT64_MAX) return PG_SESSION_CORRUPT;
  uint64_t pos = 0, last_hash = 0, frame = 0;
  window->end = 0;
  while (pos < committed) {
    frame++;
    if (committed - pos < FRAME_OVERHEAD) {
      if (diag) diag->line = frame;
      return PG_SESSION_CORRUPT;
    }
    const char *head;
    int rc = replay_header(fd, window, pos, committed, &head);
    if (rc == -1) return PG_SESSION_IO;
    if (rc) {
      if (diag) diag->line = frame;
      return PG_SESSION_CORRUPT;
    }
    uint64_t len = 0, hash = 0, raw = 0, end = 0;
    if (parse_frame_header(head, &len, &hash) || len > SIZE_MAX ||
        frame_layout(pos, len, &raw, &end) || end > committed) {
      if (diag) diag->line = frame;
      return PG_SESSION_CORRUPT;
    }
    /* Read the adjacent commit marker with the payload. The receiver
     * still sees only the LF-terminated revision, never sector padding. */
    if (len > SIZE_MAX - FRAME_TAIL_LEN) return PG_SESSION_NOMEM;
    size_t bytes = (size_t)len + FRAME_TAIL_LEN;
    char *extra = NULL;
    const char *payload = head + FRAME_HEAD_LEN;
    if (raw > window->end) {
      size_t buffered = (size_t)(window->end - pos - FRAME_HEAD_LEN);
      extra = malloc(bytes);
      if (!extra) return PG_SESSION_NOMEM;
      memcpy(extra, payload, buffered);
      rc = read_exact(fd, extra + buffered, bytes - buffered, window->end);
      payload = extra;
    }
    const char *tail = payload + len;
    pg_session_status z = PG_SESSION_CORRUPT;
    if (rc == -1) z = PG_SESSION_IO;
    else if (rc && diag) diag->line = frame;
    if (!rc && !memcmp(tail, FRAME_TAIL, FRAME_TAIL_LEN) &&
             payload[len - 1] == '\n' &&
             !memchr(payload, '\n', (size_t)len - 1) &&
             xxh64(payload, (size_t)len) == hash)
      z = receive(ctx, (pangu_slice){payload, (size_t)len});
    free(extra);
    if (z != PG_SESSION_OK) {
      if (z == PG_SESSION_CORRUPT && diag && !diag->line) diag->line = frame;
      return z;
    }
    last_hash = hash;
    pos = end;
  }
  if (pos == committed && last_hash == expected_hash) return PG_SESSION_OK;
  if (diag && !diag->line) diag->line = frame;
  return PG_SESSION_CORRUPT;
}
static char *sibling_path(const char *path, const char *suffix) {
  size_t a = strlen(path), b = strlen(suffix);
  if (a > SIZE_MAX - b - 1) return NULL;
  char *out = malloc(a + b + 1);
  if (out) {
    memcpy(out, path, a);
    memcpy(out + a, suffix, b + 1);
  }
  return out;
}
static void json_close(void *handle) {
  json_store *store = handle;
  if (store->fd >= 0) closefd(store->fd);
  if (store->manifest_fd >= 0) closefd(store->manifest_fd);
  free(store->log_path);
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
  char *log_path = sibling_path(path, ".journal");
  if (!log_path) {
    free(path);
    return PG_SESSION_NOMEM;
  }
  json_store *store = calloc(1, sizeof(*store));
  if (!store) {
    free(log_path);
    free(path);
    return PG_SESSION_NOMEM;
  }
  store->path = path;
  store->log_path = log_path;
  store->fd = -1;
  store->manifest_fd = -1;
  pg_session_status status = PG_SESSION_OK;
  int created = 0;
  uv_fs_t r;
  if (o->create) {
    /* A manifest is the session's existence boundary. An orphan data file can
     * only come from an interrupted creation or explicit manifest removal. */
    int existing = uv_fs_open(NULL, &r, path, O_RDONLY, 0, NULL);
    uv_fs_req_cleanup(&r);
    if (existing >= 0) {
      closefd(existing);
      status = PG_SESSION_IO;
    } else if (existing != UV_ENOENT) {
      if (diag) diag->native_code = existing;
      status = PG_SESSION_IO;
    } else {
      unlinkpath(log_path);
      store->fd = uv_fs_open(NULL, &r, log_path,
                             O_RDWR | O_CREAT | O_EXCL, 0600, NULL);
      uv_fs_req_cleanup(&r);
      if (store->fd < 0) status = PG_SESSION_IO;
      else created = 1;
    }
    uint64_t end = 0, hash = 0;
    if (status == PG_SESSION_OK &&
        write_frame(store->fd, initial, 0, &hash, &end))
      status = PG_SESSION_IO;
    if (status == PG_SESSION_OK)
      status = create_manifest(path, end, hash, &store->manifest_fd, diag);
    if (status == PG_SESSION_OK) {
      store->offset = end;
      store->last_hash = hash;
      store->sequence = 1;
    }
  } else {
    store->manifest_fd = uv_fs_open(NULL, &r, path,
                                    o->read_only ? O_RDONLY : O_RDWR, 0600, NULL);
    uv_fs_req_cleanup(&r);
    if (store->manifest_fd < 0) {
      if (diag) diag->native_code = store->manifest_fd;
      status = store->manifest_fd == UV_ENOENT ? PG_SESSION_NOT_FOUND
                                               : PG_SESSION_IO;
      store->manifest_fd = -1;
    } else {
      status = read_manifest(store->manifest_fd, &store->repair_slots, &store->sequence,
                             &store->offset, &store->last_hash);
    }
    if (status == PG_SESSION_OK) {
      store->fd = uv_fs_open(NULL, &r, log_path,
                             o->read_only ? O_RDONLY : O_RDWR, 0600, NULL);
      uv_fs_req_cleanup(&r);
      if (store->fd < 0) {
        if (diag) diag->native_code = store->fd;
        status = store->fd == UV_ENOENT ? PG_SESSION_NOT_FOUND : PG_SESSION_IO;
        store->fd = -1;
      }
    }
  }
  if (status == PG_SESSION_OK) {
    replay_window *window = malloc(sizeof *window);
    if (!window) status = PG_SESSION_NOMEM;
    else {
      status = journal_replay(window, store->fd, store->offset, store->last_hash,
                              receive, target, diag);
      free(window);
    }
  }
  if (status == PG_SESSION_OK && !o->read_only) {
    /* Discard only bytes after the committed frame boundary. They are either
     * a torn tail or a complete transaction whose manifest never adopted. */
    int rc = uv_fs_ftruncate(NULL, &r, store->fd, (int64_t)store->offset, NULL);
    uv_fs_req_cleanup(&r);
    if (rc) status = PG_SESSION_IO;
  }
  if (status == PG_SESSION_OK) *out = store;
  else {
    json_close(store);
    if (created) {
      unlinkpath(path);
      unlinkpath(log_path);
    }
  }
  return status;
}

static pg_session_status journal_append(void *handle, pangu_slice data) {
  json_store *s = handle;
  if (!data.len || !data.data || data.data[data.len - 1] != '\n' ||
      memchr(data.data, '\n', data.len - 1))
    return PG_SESSION_INVALID;
  if (s->fd < 0) return PG_SESSION_READ_ONLY;
  uint64_t end = 0, hash = 0, sequence = s->sequence + 1;
  if (!sequence || write_frame(s->fd, data, s->offset, &hash, &end) ||
      write_manifest_slot(s->manifest_fd, sequence, end, hash, s->repair_slots))
    return PG_SESSION_IO;
  s->repair_slots &= ~(1u << (sequence & 1u));
  s->offset = end;
  s->last_hash = hash;
  s->sequence = sequence;
  return PG_SESSION_OK;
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
  pg_session_status z=PG_SESSION_OK;
  sqlite3_int64 id=0;
  int rc;
  while ((rc=sqlite3_step(q))==SQLITE_ROW) {
    const char *p=sqlite3_column_blob(q,1);
    int n=sqlite3_column_bytes(q,1);
    if (sqlite3_column_int64(q,0)!=id+1 || !p || n<2 || p[n-1]!='\n' || memchr(p,'\n',(size_t)n-1)) {
      z=PG_SESSION_CORRUPT;
      break;
    }
    id++;
    z=receive(target,(pangu_slice){p,(size_t)n});
    if (z!=PG_SESSION_OK) break;
  }
  if (sqlite3_finalize(q)!=SQLITE_OK || (z==PG_SESSION_OK && rc!=SQLITE_DONE))
    z=PG_SESSION_IO;
  if (z==PG_SESSION_OK && !id)
    z=PG_SESSION_CORRUPT;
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
