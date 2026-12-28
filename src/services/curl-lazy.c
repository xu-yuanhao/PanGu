#define PG_LAZY_CURL_IMPLEMENTATION
#define CURL_DISABLE_TYPECHECK
#include "curl-lazy.h"

#ifdef PG_LAZY_CURL
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <string.h>

/* Keep the first successfully loaded process-wide provider pinned. This is
 * the same lifetime rule as the lazy SQLite provider: libcurl may retain
 * thread-global resolver, TLS and connection state outside one easy handle. */
#define CURL_SYMBOLS(X) \
  X(curl_easy_cleanup) \
  X(curl_easy_escape) \
  X(curl_easy_getinfo) \
  X(curl_easy_header) \
  X(curl_easy_init) \
  X(curl_easy_perform) \
  X(curl_easy_reset) \
  X(curl_easy_setopt) \
  X(curl_easy_unescape) \
  X(curl_free) \
  X(curl_getdate) \
  X(curl_global_init) \
  X(curl_global_cleanup) \
  X(curl_multi_add_handle) \
  X(curl_multi_cleanup) \
  X(curl_multi_info_read) \
  X(curl_multi_init) \
  X(curl_multi_perform) \
  X(curl_multi_poll) \
  X(curl_multi_remove_handle) \
  X(curl_slist_append) \
  X(curl_slist_free_all) \
  X(curl_strequal) \
  X(curl_strnequal) \
  X(curl_url) \
  X(curl_url_cleanup) \
  X(curl_url_get) \
  X(curl_url_set) \
  X(curl_version_info) \
  X(curl_ws_recv) \
  X(curl_ws_send)

struct curl_api {
#define DECLARE(name) __typeof__(&name) name;
  CURL_SYMBOLS(DECLARE)
#undef DECLARE
};

static struct curl_api api;
static int ready;
static pg_crc32_fn curl_crc32;

static int load_curl(void) {
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  int ok = 0;
  if (pthread_mutex_lock(&lock))
    return 0;
  if (ready)
    ok = 1;
  else {
    void *library = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
    if (library) {
      int missing = 0;
#define RESOLVE(name) do { \
      void *sym = dlsym(library, #name); \
      if (!sym) missing = 1; \
      else { \
        _Static_assert(sizeof(api.name) == sizeof(sym), \
          "POSIX function pointer size"); \
        memcpy(&api.name, &sym, sizeof(sym)); \
      } \
    } while (0);
        CURL_SYMBOLS(RESOLVE)
#undef RESOLVE
      if (missing)
        dlclose(library);
      else {
        /* Optional zlib in the pinned curl dependency tree. */
        void *crc = dlsym(library, "crc32_z");
        _Static_assert(sizeof(curl_crc32) == sizeof(crc), "POSIX function pointer size");
        if (crc) memcpy(&curl_crc32, &crc, sizeof(crc));
        ready = 1;
        ok = 1;
      }
    }
  }
  pthread_mutex_unlock(&lock);
  return ok;
}

pg_crc32_fn pg_curl_crc32(void) {
  return load_curl() ? curl_crc32 : NULL;
}

void pg_lazy_curl_easy_cleanup(CURL *curl) {
  if (load_curl()) api.curl_easy_cleanup(curl);
}
char *pg_lazy_curl_easy_escape(CURL *handle, const char *string, int length) {
  return load_curl() ? api.curl_easy_escape(handle, string, length) : NULL;
}
CURLcode pg_lazy_curl_easy_getinfo(CURL *curl, CURLINFO info, ...) {
  if (!load_curl()) return CURLE_FAILED_INIT;
  va_list args;
  va_start(args, info);
  void *value = va_arg(args, void *);
  va_end(args);
  return api.curl_easy_getinfo(curl, info, value);
}
CURLHcode pg_lazy_curl_easy_header(CURL *easy, const char *name, size_t index,
    unsigned int origin, int request, struct curl_header **hout) {
  return load_curl()
    ? api.curl_easy_header(easy, name, index, origin, request, hout)
    : CURLHE_BAD_ARGUMENT;
}
CURL *pg_lazy_curl_easy_init(void) {
  return load_curl() ? api.curl_easy_init() : NULL;
}
CURLcode pg_lazy_curl_easy_perform(CURL *curl) {
  return load_curl() ? api.curl_easy_perform(curl) : CURLE_FAILED_INIT;
}
void pg_lazy_curl_easy_reset(CURL *curl) {
  if (load_curl()) api.curl_easy_reset(curl);
}
CURLcode pg_lazy_curl_easy_setopt(CURL *curl, CURLoption option, ...) {
  /* POSIX targets use one word or one curl_off_t for every public option.
   * Keeping the range split preserves 64-bit alignment on 32-bit ABI. */
  if (!load_curl()) return CURLE_FAILED_INIT;
  va_list args;
  va_start(args, option);
  CURLcode rc;
  if (option < CURLOPTTYPE_OBJECTPOINT) {
    long value = va_arg(args, long);
    rc = api.curl_easy_setopt(curl, option, value);
  } else if (option < CURLOPTTYPE_FUNCTIONPOINT) {
    void *value = va_arg(args, void *);
    rc = api.curl_easy_setopt(curl, option, value);
  } else if (option < CURLOPTTYPE_OFF_T) {
    void *value = va_arg(args, void *);
    rc = api.curl_easy_setopt(curl, option, value);
  } else if (option < CURLOPTTYPE_BLOB) {
    curl_off_t value = va_arg(args, curl_off_t);
    rc = api.curl_easy_setopt(curl, option, value);
  } else {
    void *value = va_arg(args, void *);
    rc = api.curl_easy_setopt(curl, option, value);
  }
  va_end(args);
  return rc;
}
char *pg_lazy_curl_easy_unescape(CURL *handle, const char *string, int length,
    int *outlength) {
  return load_curl()
    ? api.curl_easy_unescape(handle, string, length, outlength) : NULL;
}
void pg_lazy_curl_free(void *p) {
  if (load_curl()) api.curl_free(p);
}
time_t pg_lazy_curl_getdate(const char *p, const time_t *unused) {
  return load_curl() ? api.curl_getdate(p, unused) : 0;
}
CURLcode pg_lazy_curl_global_init(long flags) {
  return load_curl() ? api.curl_global_init(flags) : CURLE_FAILED_INIT;
}
void pg_lazy_curl_global_cleanup(void) {
  if (load_curl()) api.curl_global_cleanup();
}
CURLMcode pg_lazy_curl_multi_add_handle(CURLM *multi_handle, CURL *curl_handle) {
  return load_curl()
    ? api.curl_multi_add_handle(multi_handle, curl_handle) : CURLM_BAD_HANDLE;
}
CURLMcode pg_lazy_curl_multi_cleanup(CURLM *multi_handle) {
  return load_curl() ? api.curl_multi_cleanup(multi_handle) : CURLM_BAD_HANDLE;
}
CURLMsg *pg_lazy_curl_multi_info_read(CURLM *multi_handle, int *msgs_in_queue) {
  return load_curl() ? api.curl_multi_info_read(multi_handle, msgs_in_queue) : NULL;
}
CURLM *pg_lazy_curl_multi_init(void) {
  return load_curl() ? api.curl_multi_init() : NULL;
}
CURLMcode pg_lazy_curl_multi_perform(CURLM *multi_handle, int *running_handles) {
  return load_curl()
    ? api.curl_multi_perform(multi_handle, running_handles) : CURLM_BAD_HANDLE;
}
CURLMcode pg_lazy_curl_multi_poll(CURLM *multi_handle,
    struct curl_waitfd extra_fds[], unsigned int extra_nfds, int timeout_ms,
    int *ret) {
  return load_curl()
    ? api.curl_multi_poll(multi_handle, extra_fds, extra_nfds, timeout_ms, ret)
    : CURLM_BAD_HANDLE;
}
CURLMcode pg_lazy_curl_multi_remove_handle(CURLM *multi_handle,
    CURL *curl_handle) {
  return load_curl()
    ? api.curl_multi_remove_handle(multi_handle, curl_handle) : CURLM_BAD_HANDLE;
}
struct curl_slist *pg_lazy_curl_slist_append(struct curl_slist *list,
    const char *string) {
  return load_curl() ? api.curl_slist_append(list, string) : NULL;
}
void pg_lazy_curl_slist_free_all(struct curl_slist *list) {
  if (load_curl()) api.curl_slist_free_all(list);
}
int pg_lazy_curl_strequal(const char *s1, const char *s2) {
  return load_curl() ? api.curl_strequal(s1, s2) : 0;
}
int pg_lazy_curl_strnequal(const char *s1, const char *s2, size_t n) {
  return load_curl() ? api.curl_strnequal(s1, s2, n) : 0;
}
CURLU *pg_lazy_curl_url(void) {
  return load_curl() ? api.curl_url() : NULL;
}
void pg_lazy_curl_url_cleanup(CURLU *handle) {
  if (load_curl()) api.curl_url_cleanup(handle);
}
CURLUcode pg_lazy_curl_url_get(CURLU *handle, CURLUPart what, char **part,
    unsigned int flags) {
  return load_curl() ? api.curl_url_get(handle, what, part, flags) : CURLUE_BAD_HANDLE;
}
CURLUcode pg_lazy_curl_url_set(CURLU *handle, CURLUPart what, const char *part,
    unsigned int flags) {
  return load_curl() ? api.curl_url_set(handle, what, part, flags) : CURLUE_BAD_HANDLE;
}
curl_version_info_data *pg_lazy_curl_version_info(CURLversion version) {
  return load_curl() ? api.curl_version_info(version) : NULL;
}
CURLcode pg_lazy_curl_ws_recv(CURL *curl, void *buffer, size_t buflen,
    size_t *recv, const struct curl_ws_frame **metap) {
  return load_curl()
    ? api.curl_ws_recv(curl, buffer, buflen, recv, metap) : CURLE_FAILED_INIT;
}
CURLcode pg_lazy_curl_ws_send(CURL *curl, const void *buffer, size_t buflen,
    size_t *sent, curl_off_t fragsize, unsigned int flags) {
  return load_curl()
    ? api.curl_ws_send(curl, buffer, buflen, sent, fragsize, flags)
    : CURLE_FAILED_INIT;
}
#endif
