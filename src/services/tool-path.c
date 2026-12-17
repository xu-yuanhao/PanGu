/* Pi d5b3de22 utils/paths.ts and core/tools/path-utils.ts */
#include "tool-path.h"
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>
#include <utf8proc.h>
#include <uv.h>
static int separator(char c) {
#ifdef _WIN32
  if (c == '\\') return 1;
#endif
  return c == '/';
}
/* Exact Unicode space set from Coding Agent utils/paths.ts. */
static size_t space_width(const unsigned char *p, size_t left) {
  if (left >= 2 && p[0] == 0xc2 && p[1] == 0xa0) return 2;
  if (left < 3) return 0;
  if (p[0] == 0xe2 && p[1] == 0x80 &&
      ((p[2] >= 0x80 && p[2] <= 0x8a) || p[2] == 0xaf)) return 3;
  if (p[0] == 0xe2 && p[1] == 0x81 && p[2] == 0x9f) return 3;
  return p[0] == 0xe3 && p[1] == 0x80 && p[2] == 0x80 ? 3 : 0;
}
static char *resolve(const char *cwd, pangu_slice path) {
  char *home = NULL;
  size_t start = 0;
  if (start < path.len && path.data[start] == '~' &&
      (path.len == start + 1 || separator(path.data[start+1]))) {
    size_t cap = 256;
    home = malloc(cap);
    if (!home) return NULL;
    int rc = uv_os_homedir(home, &cap);
    if (rc == UV_ENOBUFS) {
      free(home);
      home = malloc(cap);
      if (!home) return NULL;
      rc = uv_os_homedir(home, &cap);
    }
    if (rc) { free(home); return NULL; }
    cwd = home;
    start += 1;
    while (start < path.len && separator(path.data[start])) ++start;
  }
  int absolute = start < path.len && separator(path.data[start]);
#ifdef _WIN32
  if (path.len - start >= 3 && path.data[start+1] == ':' &&
      separator(path.data[start+2])) absolute = 1;
#endif
  size_t prefix = absolute ? 0 : strlen(cwd) + 1;
  if (path.len > SIZE_MAX - prefix - 1) { free(home); return NULL; }
  char *p = malloc(prefix + path.len + 1);
  if (!p) { free(home); return NULL; }
  if (prefix) {
    memcpy(p, cwd, prefix - 1);
    p[prefix - 1] = '/';
  }
  free(home);
  size_t n = prefix;
  memcpy(p + n, path.data + start, path.len - start);
  n += path.len - start;
  p[n] = 0;
  /* Collapse dot segments before realpath, even for files yet to be created. */
  size_t root = 1;
#ifdef _WIN32
  if (n >= 2 && separator(p[0]) && separator(p[1])) return p;
  if (n >= 3 && p[1] == ':') root = 3;
#endif
  if (n < root || !separator(p[root-1])) return p;
  size_t end = root;
  for (size_t pos = root; pos < n;) {
    if (separator(p[pos])) { ++pos; continue; }
    size_t first = pos;
    while (pos < n && !separator(p[pos])) ++pos;
    size_t count = pos - first;
    if (count == 1 && p[first] == '.') continue;
    if (count == 2 && !memcmp(p + first, "..", 2)) {
      while (end > root && !separator(p[end-1])) --end;
      if (end > root) --end;
      continue;
    }
    if (end > root) p[end++] = '/';
    memmove(p + end, p + first, count);
    end += count;
  }
  p[end] = 0;
  return p;
}

static int exists(const char *name) {
  uv_fs_t req;
  int rc = uv_fs_access(NULL, &req, name, 0, NULL);
  uv_fs_req_cleanup(&req);
  return rc == 0;
}
static char *variant(const char *name, int ampm) {
  size_t n = strlen(name);
  if (n > (SIZE_MAX-1)/3) return NULL;
  char *out = malloc(n*3+1);
  if (!out) return NULL;
  size_t end = 0;
  for (size_t i = 0; i < n; ++i) {
    if (ampm && name[i] == ' ' && n-i >= 4 &&
        (name[i+1] == 'A' || name[i+1] == 'a' || name[i+1] == 'P' || name[i+1] == 'p') &&
        (name[i+2] == 'M' || name[i+2] == 'm') && name[i+3] == '.') {
      memcpy(out+end, "\xe2\x80\xaf", 3); end += 3;
    } else if (!ampm && name[i] == '\'') {
      memcpy(out+end, "\xe2\x80\x99", 3); end += 3;
    } else out[end++] = name[i];
  }
  out[end] = 0;
  return out;
}
static pangu_status read_variant(char **name) {
  if (exists(*name)) return PANGU_OK;
  char *nfd = NULL;
  for (int i = 0; i < 4; ++i) {
    char *next;
    if (i == 1) {
      utf8proc_uint8_t *bytes = NULL;
      utf8proc_ssize_t rc = utf8proc_map((const utf8proc_uint8_t *)*name, 0, &bytes,
          UTF8PROC_NULLTERM | UTF8PROC_STABLE | UTF8PROC_DECOMPOSE);
      if (rc < 0) return rc == UTF8PROC_ERROR_NOMEM ? PANGU_NOMEM : PANGU_INVALID;
      next = (char *)bytes;
    } else next = variant(i == 3 ? nfd : *name, i == 0);
    if (!next) { free(nfd); return PANGU_NOMEM; }
    if (strcmp(next, *name) && exists(next)) {
      free(*name); *name = next; free(nfd); return PANGU_OK;
    }
    if (i == 1) nfd = next;
    else free(next);
  }
  free(nfd);
  return PANGU_OK;
}

static pangu_status file_url(const char *input, char **decoded) {
  CURLU *url = curl_url();
  if (!url) return PANGU_NOMEM;
  CURLUcode rc = curl_url_set(url, CURLUPART_URL, input, CURLU_ALLOW_SPACE);
  char *raw = NULL;
  if (!rc) rc = curl_url_get(url, CURLUPART_PATH, &raw, 0);
  if (!rc) {
    for (const char *p = raw; *p; ++p) {
      if (*p != '%') continue;
      if (!p[1] || !p[2] || !strchr("0123456789abcdefABCDEF", p[1]) ||
          !strchr("0123456789abcdefABCDEF", p[2]) ||
          (p[1] == '2' && (p[2] == 'f' || p[2] == 'F')) ||
          (p[1] == '0' && p[2] == '0')
#ifdef _WIN32
          || (p[1] == '5' && (p[2] == 'c' || p[2] == 'C'))
#endif
      ) { rc = CURLUE_BAD_PATH; break; }
      p += 2;
    }
  }
  if (!rc) rc = curl_url_get(url, CURLUPART_PATH, decoded, CURLU_URLDECODE);
  curl_free(raw);
  curl_url_cleanup(url);
  return !rc ? PANGU_OK : rc == CURLUE_OUT_OF_MEMORY ? PANGU_NOMEM : PANGU_TOOL_ERROR;
}

pangu_status pg_tool_path(const char *cwd, pangu_slice path, int variants, char **out) {
  *out = NULL;
  if (!cwd || !path.data || !path.len || path.len > SIZE_MAX-3 ||
      memchr(path.data, 0, path.len)) return PANGU_INVALID;
  char *input = malloc(path.len + 3);
  if (!input) return PANGU_NOMEM;
  size_t n = 0;
  for (size_t i = path.data[0] == '@'; i < path.len;) {
    size_t w = space_width((const unsigned char *)path.data + i, path.len-i);
    input[n++] = w ? ' ' : path.data[i];
    i += w ? w : 1;
  }
  input[n] = 0;
#ifdef _WIN32
  if (input[0] == '/' && input[1] != '/' && !strchr(input, '\\')) {
    char *drive = input + (!strncmp(input, "/mnt/", 5) ? 5 :
                           !strncmp(input, "/cygdrive/", 10) ? 10 : 1);
    char c = *drive;
    if (((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) &&
        (!drive[1] || drive[1] == '/')) {
      const char *suffix = drive + (drive[1] ? 2 : 1);
      memmove(input+3, suffix, strlen(suffix)+1);
      input[0] = c >= 'a' ? c - 'a' + 'A' : c;
      input[1] = ':'; input[2] = '/';
    }
  }
#endif
  char *decoded = NULL;
  pangu_status st = PANGU_OK;
  if (!strncmp(input, "file://", 7)) st = file_url(input, &decoded);
  if (!st) {
    const char *name = decoded ? decoded : input;
    *out = resolve(cwd, (pangu_slice){name, strlen(name)});
    if (!*out) st = PANGU_NOMEM;
    else if (variants) st = read_variant(out);
  }
  curl_free(decoded);
  free(input);
  if (st) { free(*out); *out = NULL; }
  return st;
}
