/* Pi d5b3de22 core/mcp-servers.ts and mcp/src/oauth/flow.ts.
 * POSIX host only. Protocol, PKCE and credential validation belong to Services. */
#include "mcp_config.h"
#include <arpa/inet.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <openssl/sha.h>
#include <poll.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <uv.h>

extern char **environ;
struct pg_cli_oauth {
  pg_mcp_oauth_config cfg;
  char *host, *path, *redirect, *document;
  char registered_path[sizeof("/callback/") + 12];
  unsigned port;
  int listener, dir, lock;
  char file[70], authority[64];
  char *decoded[3];
  pangu_status (*poll)(void *);
  pid_t opener;
};

static void clear_reply(pg_cli_oauth *a) {
  for (int i = 0; i < 3; i++) {
    if (a->decoded[i]) OPENSSL_cleanse(a->decoded[i], strlen(a->decoded[i]));
    curl_free(a->decoded[i]);
    a->decoded[i] = NULL;
  }
}

static void clear_secret(pg_cli_oauth *a) {
  if (a->cfg.client_secret.data) {
    OPENSSL_cleanse((void *)a->cfg.client_secret.data, a->cfg.client_secret.len);
    free((void *)a->cfg.client_secret.data);
    a->cfg.client_secret = (pangu_slice){0};
  }
}

void pg_cli_oauth_free(pg_cli_oauth *a) {
  if (!a) return;
  clear_reply(a);
  clear_secret(a);
  free(a->document);
  if (a->listener >= 0) close(a->listener);
  if (a->lock >= 0) close(a->lock);
  if (a->dir >= 0) close(a->dir);
  if (a->opener > 0) waitpid(a->opener, NULL, WNOHANG);
  curl_free(a->host);
  curl_free(a->path);
  free(a->redirect);
  free(a);
}

static int parse_url(const char *url, pg_cli_oauth *callback) {
  CURLU *u = curl_url();
  char *scheme = NULL, *host = NULL, *port = NULL;
  int ok = 0;
  if (!u || strchr(url, '#') || strpbrk(url, "\\\t\r\n ") ||
      curl_url_set(u, CURLUPART_URL, url, CURLU_DISALLOW_USER) ||
      curl_url_get(u, CURLUPART_SCHEME, &scheme, 0) ||
      curl_url_get(u, CURLUPART_HOST, &host, 0)) goto done;
  int local = !strcmp(host, "127.0.0.1") || !strcmp(host, "localhost") ||
              !strcmp(host, "[::1]");
  if (!callback) {
    ok = !strcmp(scheme, "https") || (local && !strcmp(scheme, "http"));
    goto done;
  }
  if (!local || strcmp(scheme, "http") || strchr(url, '?') ||
      curl_url_get(u, CURLUPART_PATH, &callback->path, 0)) goto done;
  CURLUcode code = curl_url_get(u, CURLUPART_PORT, &port, 0);
  if (code == CURLUE_OK) {
    unsigned n = (unsigned)strtoul(port, NULL, 10);
    if (!n || n > 65535 || (callback->port && n != callback->port)) goto done;
    callback->port = n;
  } else if (code != CURLUE_NO_PORT) goto done;
  callback->host = host;
  host = NULL;
  ok = 1;
done:
  curl_free(host);
  curl_free(port);
  curl_free(scheme);
  curl_url_cleanup(u);
  return ok;
}

/* Pi extensions/mcp/oauth.ts callbackId. The host supplies the publication
 * base. Select a distinct document before discovery even when iss is available. */
static int configure_document(pg_cli_oauth *a, const char *endpoint) {
  const char *base = getenv("PANGU_MCP_CIMD_BASE_URL");
  if (!base || strncmp(base, "https://", 8) || strchr(base, '?') ||
      !parse_url(base, NULL)) {
    fputs("MCP CIMD requires an HTTPS PANGU_MCP_CIMD_BASE_URL\n", stderr);
    return 0;
  }
  size_t len = strlen(base);
  while (len && base[len - 1] == '/') --len;
  unsigned char digest[SHA256_DIGEST_LENGTH];
  if (!SHA256((const unsigned char *)endpoint, strlen(endpoint), digest)) return 0;
  static const char alphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  char id[13] = {0};
  for (unsigned i = 0; i < 3; i++) {
    unsigned bits = ((unsigned)digest[i*3] << 16) |
                    ((unsigned)digest[i*3+1] << 8) | digest[i*3+2];
    for (unsigned j = 0; j < 4; j++)
      id[i*4+j] = alphabet[(bits >> (18 - 6*j)) & 63];
  }
  size_t suffix = sizeof("//client.json") + 12;
  if (len > SIZE_MAX - suffix) return 0;
  a->document = malloc(len + suffix);
  if (!a->document) return 0;
  memcpy(a->document, base, len);
  snprintf(a->document + len, suffix, "/%s/client.json", id);
  a->cfg.client_document_url = (pangu_slice){a->document, strlen(a->document)};
  snprintf(a->registered_path, sizeof(a->registered_path), "/callback/%s", id);
  return 1;
}

static const char *callback_path(const pg_cli_oauth *a) {
  return a->document ? a->registered_path : a->path;
}

pg_cli_oauth *pg_cli_oauth_parse(yyjson_val *obj, const char *endpoint, int enabled) {
  if (!yyjson_is_obj(obj) || !parse_url(endpoint, NULL)) return NULL;
  pg_cli_oauth *a = calloc(1, sizeof(*a));
  if (!a) return NULL;
  a->listener = a->dir = a->lock = -1;
  int cimd = 0;
  const char *secret = NULL;
  const char *redirect = "http://127.0.0.1/callback";
  size_t i, n;
  yyjson_val *k, *v;
  yyjson_obj_foreach(obj, i, n, k, v) {
    if (yyjson_equals_str(k, "callbackPort")) {
      if (!yyjson_is_uint(v) || !yyjson_get_uint(v) || yyjson_get_uint(v) > 65535)
        goto fail;
      a->port = (unsigned)yyjson_get_uint(v);
      continue;
    }
    const char *s = yyjson_get_str(v);
    if (!s || !*s || strlen(s) != yyjson_get_len(v) || strpbrk(s, "\r\n")) goto fail;
    pangu_slice value = {s, strlen(s)};
    if (yyjson_equals_str(k, "clientId")) a->cfg.client_id = value;
    else if (yyjson_equals_str(k, "clientSecret")) secret = s;
    else if (yyjson_equals_str(k, "clientName")) {
      if (!s[strspn(s, " \t\v\f")]) goto fail;
      a->cfg.client_name = value;
    }
    else if (yyjson_equals_str(k, "scope")) a->cfg.scope = value;
    else if (yyjson_equals_str(k, "authServerMetadataUrl") && parse_url(s, NULL))
      a->cfg.metadata_url = value;
    else if (yyjson_equals_str(k, "callbackUrl")) redirect = s;
    else if (yyjson_equals_str(k, "clientRegistration")) {
      cimd = !strcmp(s, "cimd");
      if (!cimd && strcmp(s, "dcr")) goto fail;
    } else goto fail;
  }
  if (!parse_url(redirect, a)) goto fail;
  if (cimd && (a->cfg.client_id.len || a->cfg.client_name.len || secret ||
               !strcmp(a->host, "[::1]") || strcmp(a->path, "/callback") ||
               (enabled && !configure_document(a, endpoint)))) goto fail;
  if (secret) {
    if (!a->cfg.client_id.len) goto fail;
    pg_status status = PG_OK;
    char *expanded = pg_cli_mcp_expand(secret, &status);
    if (!expanded) goto fail;
    a->cfg.client_secret = (pangu_slice){expanded, strlen(expanded)};
  }
  return a;
fail:
  pg_cli_oauth_free(a);
  return NULL;
}

static int private_fd(int fd, int directory) {
  struct stat st;
  return fd >= 0 && !fstat(fd, &st) && st.st_uid == geteuid() &&
         !(st.st_mode & 077) && (directory ? S_ISDIR(st.st_mode) :
          (S_ISREG(st.st_mode) && st.st_nlink == 1));
}

/* Serialize refresh across CLI instances. Keep the lock through app close. */
static int open_store(pg_cli_oauth *a, const char *agent, pg_name url) {
  if (!agent || *agent != '/') return 0;
  char *path = strdup(agent);
  if (!path) return 0;
  for (char *p = path + 1; ; p++) {
    if (*p && *p != '/') continue;
    char ch = *p;
    *p = 0;
    if (mkdir(path, 0700) && errno != EEXIST) { free(path); return 0; }
    *p = ch;
    if (!ch) break;
  }
  int flags = O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY;
  int base = open(path, flags);
  free(path);
  if (base < 0) return 0;
  struct stat st;
  if (!fstat(base, &st) && st.st_uid == geteuid() && !(st.st_mode & 022) &&
      (!mkdirat(base, "mcp-oauth", 0700) || errno == EEXIST))
    a->dir = openat(base, "mcp-oauth", flags);
  close(base);
  if (!private_fd(a->dir, 1)) return 0;
  unsigned char hash[SHA256_DIGEST_LENGTH];
  if (!SHA256((const unsigned char *)url.data, url.size, hash)) return 0;
  for (size_t i = 0; i < sizeof(hash); i++)
    snprintf(a->file + 2*i, 3, "%02x", hash[i]);
  strcpy(a->file + 64, ".lock");
  a->lock = openat(a->dir, a->file, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (!private_fd(a->lock, 0) || flock(a->lock, LOCK_EX | LOCK_NB)) return 0;
  strcpy(a->file + 64, ".json");
  int fd = openat(a->dir, a->file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return errno == ENOENT;
  int ok = 0;
  if (private_fd(fd, 0) && !fstat(fd, &st) && st.st_size > 0 && st.st_size <= 1048576) {
    size_t size = (size_t)st.st_size;
    char *buf = malloc(size);
    if (buf && read(fd, buf, size) == (ssize_t)size) {
      a->cfg.saved_json = (pangu_slice){buf, size};
      ok = 1;
    } else free(buf);
  }
  close(fd);
  return ok;
}

static pangu_status save(void *ctx, pangu_slice json) {
  pg_cli_oauth *a = ctx;
  if (!json.len || json.len > 1048576) return PANGU_INVALID;
  char tmp[70];
  memcpy(tmp, a->file, 64);
  strcpy(tmp + 64, ".tmp");
  /* A crashed writer can leave this name behind under our exclusive lock. */
  unlinkat(a->dir, tmp, 0);
  int fd = openat(a->dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) return PANGU_TOOL_ERROR;
  int ok = write(fd, json.data, json.len) == (ssize_t)json.len && !fsync(fd);
  if (close(fd) || !ok || renameat(a->dir, tmp, a->dir, a->file)) {
    unlinkat(a->dir, tmp, 0);
    return PANGU_TOOL_ERROR;
  }
  return fsync(a->dir) ? PANGU_TOOL_ERROR : PANGU_OK;
}

static int bind_callback(pg_cli_oauth *a) {
  int v6 = !strcmp(a->host, "[::1]");
  struct sockaddr_in v4addr = {.sin_family = AF_INET, .sin_port = htons(a->port),
                               .sin_addr = {htonl(INADDR_LOOPBACK)}};
  struct sockaddr_in6 v6addr = {.sin6_family = AF_INET6, .sin6_port = htons(a->port),
                                .sin6_addr = IN6ADDR_LOOPBACK_INIT};
  struct sockaddr *address = v6 ? (struct sockaddr *)&v6addr : (struct sockaddr *)&v4addr;
  socklen_t size = v6 ? sizeof(v6addr) : sizeof(v4addr);
  int fd = a->listener = socket(address->sa_family, SOCK_STREAM, 0);
  int yes = 1;
  if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) ||
      fcntl(fd, F_SETFL, O_NONBLOCK) ||
      setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) ||
      bind(fd, address, size) || getsockname(fd, address, &size) || listen(fd, 8)) {
    if (fd >= 0) close(fd);
    a->listener = -1;
    return 0;
  }
  a->port = ntohs(v6 ? v6addr.sin6_port : v4addr.sin_port);
  return 1;
}

static int redirect_uri(pg_cli_oauth *a) {
  /* Reserve a kernel-selected port before registration. Fixed ports only
   * need a listener during login, including a later scope upgrade. */
  if (!a->port && !bind_callback(a)) return 0;
  if (a->port == 80) snprintf(a->authority, sizeof(a->authority), "%s", a->host);
  else snprintf(a->authority, sizeof(a->authority), "%s:%u", a->host, a->port);
  size_t n = strlen(callback_path(a)) + sizeof(a->authority) + 8;
  a->redirect = malloc(n);
  if (!a->redirect) return 0;
  snprintf(a->redirect, n, "http://%s%s", a->authority, callback_path(a));
  a->cfg.redirect_uri = (pangu_slice){a->redirect, strlen(a->redirect)};
  return 1;
}

static pangu_status poll_auth(void *ctx) {
  pg_cli_oauth *a = ctx;
  return a->poll(a->cfg.http.poll_ctx);
}

/* No shell, no URL on the terminal, and no inherited standard streams. */
static int launch(pg_cli_oauth *a, pangu_slice url) {
  const char *program = getenv("BROWSER");
#ifdef __APPLE__
  if (!program || !*program) program = "/usr/bin/open";
#else
  if (!program || !*program) program = "xdg-open";
#endif
  char *link = strndup(url.data, url.len);
  if (!link) return 0;
  char *argv[] = {(char *)program, link, NULL};
  posix_spawn_file_actions_t actions;
  int ok = 0;
  if (!posix_spawn_file_actions_init(&actions)) {
    if (!posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0) &&
        !posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0) &&
        !posix_spawn_file_actions_adddup2(&actions, 1, 2))
      ok = !posix_spawnp(&a->opener, program, &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
  }
  free(link);
  return ok;
}

static char *decode(char *s) {
  for (char *p = s; *p; p++) if (*p == '+') *p = ' ';
  int len = 0;
  char *value = curl_easy_unescape(NULL, s, 0, &len);
  if (!value || !len || strlen(value) != (size_t)len || strpbrk(value, "\r\n")) {
    curl_free(value);
    return NULL;
  }
  return value;
}

/* Only origin-form GET to this listener's exact authority and path.
 * The service verifies state and issuer before exchanging the code. */
static int callback(pg_cli_oauth *a, char *request) {
  clear_reply(a);
  char *line = strstr(request, "\r\n");
  if (!line || strncmp(request, "GET ", 4)) return 0;
  *line = 0;
  char *target = request + 4, *space = strchr(target, ' ');
  if (!space || strcmp(space, " HTTP/1.1")) return 0;
  *space = 0;
  char *query = strchr(target, '?');
  if (!query || strchr(target, '#')) return 0;
  *query++ = 0;
  if (strcmp(target, callback_path(a))) return 0;
  int host = 0;
  for (char *h = line + 2; *h != '\r'; h = line + 2) {
    line = strstr(h, "\r\n");
    if (!line) return 0;
    *line = 0;
    if (!strncasecmp(h, "Host:", 5)) {
      h += 5;
      h += strspn(h, " \t");
      if (host++ || strcasecmp(h, a->authority)) return 0;
    }
  }
  if (!host) return 0;
  char *next = NULL;
  for (char *p = strtok_r(query, "&", &next); p; p = strtok_r(NULL, "&", &next)) {
    char *value = strchr(p, '=');
    if (!value) return 0;
    *value++ = 0;
    char *key = decode(p);
    if (!key) return 0;
    int i = !strcmp(key, "code") ? 0 : !strcmp(key, "state") ? 1 :
            !strcmp(key, "iss") ? 2 : !strcmp(key, "error") ? 3 : -1;
    curl_free(key);
    if (i == 3) return -1;
    if (i >= 0 && (a->decoded[i] || !(a->decoded[i] = decode(value)))) return 0;
  }
  return a->decoded[0] && a->decoded[1];
}

static pangu_status browser(void *ctx, pangu_slice url, pangu_slice *code,
                            pangu_slice *state, pangu_slice *issuer) {
  pg_cli_oauth *a = ctx;
  if (poll_auth(a)) return PANGU_CANCELLED;
  if (a->listener < 0 && !bind_callback(a)) return PANGU_TOOL_ERROR;
  if (!launch(a, url)) {
    close(a->listener);
    a->listener = -1;
    return PANGU_TOOL_ERROR;
  }
  fputs("MCP OAuth: waiting for browser authorization (Ctrl+C to cancel)\n", stderr);
  uint64_t deadline = uv_hrtime() + UINT64_C(180000000000);
  int client = -1;
  char buf[16384];
  size_t used = 0;
  uint64_t expire = 0;
  pangu_status result = PANGU_CANCELLED;
  while (uv_hrtime() < deadline && !poll_auth(a)) {
    int status;
    if (a->opener > 0 && waitpid(a->opener, &status, WNOHANG) > 0) {
      a->opener = 0;
      if (!WIFEXITED(status) || WEXITSTATUS(status)) { result = PANGU_TOOL_ERROR; break; }
    }
    if (client >= 0 && uv_hrtime() > expire) { close(client); client = -1; }
    struct pollfd p = {.fd = client < 0 ? a->listener : client, .events = POLLIN};
    int rc = poll(&p, 1, 50);
    if (!rc || (rc < 0 && errno == EINTR)) continue;
    if (rc < 0 || (p.revents & POLLNVAL)) { result = PANGU_TOOL_ERROR; break; }
    if (client < 0) {
      client = accept(a->listener, NULL, NULL);
      if (client < 0) continue;
      used = 0;
      expire = uv_hrtime() + UINT64_C(2000000000);
      continue;
    }
    ssize_t n = recv(client, buf + used, sizeof(buf) - used - 1, 0);
    int accepted = 0;
    if (n > 0 && !memchr(buf + used, 0, (size_t)n)) {
      used += (size_t)n;
      buf[used] = 0;
      if (!strstr(buf, "\r\n\r\n") && used < sizeof(buf)-1) continue;
      if (strstr(buf, "\r\n\r\n")) accepted = callback(a, buf);
    }
    const char *reply = accepted == 1 ?
        "HTTP/1.1 200 OK\r\nCache-Control: no-store\r\nConnection: close\r\n\r\nReturn to PanGu." :
        "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n";
    send(client, reply, strlen(reply), MSG_NOSIGNAL);
    close(client);
    client = -1;
    if (accepted < 0) break;
    if (accepted) {
      pangu_slice *out[] = {code, state, issuer};
      for (int i = 0; i < 3; i++)
        *out[i] = (pangu_slice){a->decoded[i], a->decoded[i] ? strlen(a->decoded[i]) : 0};
      result = PANGU_OK;
      break;
    }
  }
  if (client >= 0) close(client);
  close(a->listener);
  a->listener = -1;
  OPENSSL_cleanse(buf, sizeof(buf));
  return result;
}

pg_status pg_cli_oauth_install(pg_cli_oauth *a, pg_scope *root,
                               const pg_mcp_http_config *http, const char *dir,
                               pangu_status (*poll_fn)(void *)) {
  a->cfg.http = *http;
  a->cfg.ctx = a;
  a->cfg.browser = browser;
  a->cfg.save = save;
  a->cfg.poll = poll_auth;
  a->poll = poll_fn;
  if (!redirect_uri(a) || !open_store(a, dir, http->url)) return PG_INVALID;
  pg_scope *scope = NULL;
  pg_status st = pg_plugin_install(root, &pg_mcp_oauth_plugin, &a->cfg, sizeof(a->cfg), &scope);
  clear_secret(a);
  if (a->listener >= 0) {
    close(a->listener);
    a->listener = -1;
  }
  if (a->cfg.saved_json.data) {
    OPENSSL_cleanse((void *)a->cfg.saved_json.data, a->cfg.saved_json.len);
    free((void *)a->cfg.saved_json.data);
    a->cfg.saved_json = (pangu_slice){0};
  }
  return st;
}
