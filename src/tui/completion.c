#define _POSIX_C_SOURCE 200809L
#include <pangu/tui/completion.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
typedef struct {
  char *text;
  size_t length, count;
} prefix;
static int candidate(prefix *p, const char *s, size_t n, const char *token,
                     size_t len) {
  if (n < len || memcmp(s, token, len))
    return 1;
  if (!p->count) {
    p->text = malloc(n + 1);
    if (!p->text)
      return 0;
    memcpy(p->text, s, n);
    p->text[n] = 0;
    p->length = n;
  } else {
    size_t i = 0;
    while (i < p->length && i < n && p->text[i] == s[i])
      i++;
    /* Common prefix must end before any partial UTF-8 scalar. */
    while (i && ((unsigned char)p->text[i] & 0xc0) == 0x80)
      i--;
    p->length = i;
    p->text[i] = 0;
  }
  p->count++;
  return 1;
}
char *pg_tui_complete(void *ctx, const char *token, size_t len, size_t *out) {
  if (out)
    *out = 0;
  if (!out || (!token && len) || !len || memchr(token, 0, len))
    return NULL;
  pg_tui_completion_catalog *cat = ctx;
  prefix p = {0};
  if (token[0] == '/' || token[0] == '@') {
    static const char *defaults[] = {"/help", "/quit", "/tree", "/switch", "/branch", "/reset", "/handoff", "/compact", "/usage"};
    for (size_t i = 0; i < 2; i++)
      if (!candidate(&p, defaults[i], strlen(defaults[i]), token, len))
        goto failed;
    if (cat)
      for (size_t i = 0; i < cat->count; i++)
        if (!candidate(&p, cat->entries[i].text, cat->entries[i].length, token,
                       len))
          goto failed;
    /* A leading slash can also be an absolute filesystem path. */
    if (p.count || token[0] == '@')
      goto done;
  }
  size_t slash = len;
  while (slash && token[slash - 1] != '/')
    slash--;
  size_t cwd = cat && cat->cwd ? strlen(cat->cwd) : 0;
  if (cwd > SIZE_MAX - slash - 3)
    goto failed;
  char *dir = malloc(cwd + slash + 3);
  if (!dir)
    goto failed;
  size_t used = 0;
  if (cwd && token[0] != '/') {
    memcpy(dir, cat->cwd, cwd);
    used = cwd;
    dir[used++] = '/';
  }
  if (slash) {
    memcpy(dir + used, token, slash);
    used += slash;
  } else {
    dir[used++] = '.';
  }
  dir[used] = 0;
  uv_fs_t req;
  int rc = uv_fs_scandir(NULL, &req, dir, 0, NULL);
  free(dir);
  if (rc >= 0) {
    uv_dirent_t entry;
    while (uv_fs_scandir_next(&req, &entry) == 0) {
      size_t n = strlen(entry.name);
      if (entry.name[0] == '.' && (slash == len || token[slash] != '.'))
        continue;
      if (slash > SIZE_MAX - n - 2) {
        uv_fs_req_cleanup(&req);
        goto failed;
      }
      char *s = malloc(slash + n + 2);
      if (!s) {
        uv_fs_req_cleanup(&req);
        goto failed;
      }
      if (slash)
        memcpy(s, token, slash);
      memcpy(s + slash, entry.name, n);
      n += slash;
      if (entry.type == UV_DIRENT_DIR)
        s[n++] = '/';
      s[n] = 0;
      int ok = candidate(&p, s, n, token, len);
      free(s);
      if (!ok) {
        uv_fs_req_cleanup(&req);
        goto failed;
      }
    }
  }
  uv_fs_req_cleanup(&req);
done:
  if (!p.count)
    return NULL;
  *out = p.length;
  return p.text;
failed:
  free(p.text);
  return NULL;
}

/* List provider for the chat completion menu. Catalog matches keep catalog
 * order; filesystem candidates are sorted by value for deterministic menus. */
typedef struct {
  char **v;
  size_t n, cap;
} namelist;
static int namelist_add(namelist *l, char *s) {
  if (!s) return 0;
  if (l->n == PANGU_TUI_COMPLETION_MAX) {
    free(s);
    return 1;
  }
  if (l->n == l->cap) {
    size_t cap = l->cap ? l->cap * 2 : 16;
    char **v = realloc(l->v, cap * sizeof *v);
    if (!v) { free(s); return 0; }
    l->v = v;
    l->cap = cap;
  }
  l->v[l->n++] = s;
  return 1;
}
static int namecmp(const void *a, const void *b) {
  const char *const *x = a, *const *y = b;
  return strcmp(*x, *y);
}
static void namelist_free(namelist *l) {
  for (size_t i = 0; i < l->n; i++)
    free(l->v[i]);
  free(l->v);
}
static pg_tui_completion_result *items_result(namelist *catalog,
                                            namelist *paths) {
  if (!catalog->n && !paths->n)
    return NULL;
  pg_tui_completion_result *r = calloc(1, sizeof *r);
  if (!r)
    return NULL;
  r->count = catalog->n + paths->n;
  r->items = calloc(r->count, sizeof *r->items);
  if (!r->items) {
    free(r);
    return NULL;
  }
  size_t i = 0;
  for (; i < catalog->n; i++)
    r->items[i].value = catalog->v[i];
  for (size_t j = 0; j < paths->n; j++, i++)
    r->items[i].value = paths->v[j];
  catalog->n = paths->n = 0; /* ownership moved */
  return r;
}
static char *name_dup(const char *s, size_t n) {
  char *p = malloc(n + 1);
  if (p) {
    memcpy(p, s, n);
    p[n] = 0;
  }
  return p;
}
pg_tui_completion_result *pg_tui_complete_items(void *ctx, const char *token,
                                              size_t len) {
  if ((!token && len) || !len || memchr(token, 0, len))
    return NULL;
  pg_tui_completion_catalog *cat = ctx;
  namelist commands = {0}, paths = {0};
  if (token[0] == '/' || token[0] == '@') {
    static const char *defaults[] = {"/help", "/quit"};
    for (size_t i = 0; i < 2; i++) {
      size_t n = strlen(defaults[i]);
      if (n >= len && !memcmp(defaults[i], token, len) &&
          !namelist_add(&commands, name_dup(defaults[i], n)))
        goto failed;
    }
    if (cat)
      for (size_t i = 0; i < cat->count; i++) {
        const char *s = cat->entries[i].text;
        size_t n = cat->entries[i].length;
        if (n >= len && !memcmp(s, token, len) &&
            !namelist_add(&commands, name_dup(s, n)))
          goto failed;
      }
    /* A leading slash can also be an absolute filesystem path. */
    if (commands.n || token[0] == '@')
      goto finish;
  }
  size_t slash = len;
  while (slash && token[slash - 1] != '/')
    slash--;
  size_t cwd = cat && cat->cwd ? strlen(cat->cwd) : 0;
  if (cwd > SIZE_MAX - slash - 3)
    goto failed;
  char *dir = malloc(cwd + slash + 3);
  if (!dir)
    goto failed;
  size_t used = 0;
  if (cwd && token[0] != '/') {
    memcpy(dir, cat->cwd, cwd);
    used = cwd;
    dir[used++] = '/';
  }
  if (slash) {
    memcpy(dir + used, token, slash);
    used += slash;
  } else {
    dir[used++] = '.';
  }
  dir[used] = 0;
  uv_fs_t req;
  int rc = uv_fs_scandir(NULL, &req, dir, 0, NULL);
  free(dir);
  if (rc >= 0) {
    /* The typed suffix after the last '/' must prefix-match the entry name. */
    size_t partial = len - slash;
    uv_dirent_t entry;
    while (uv_fs_scandir_next(&req, &entry) == 0 &&
           paths.n < PANGU_TUI_COMPLETION_MAX) {
      size_t n = strlen(entry.name);
      if (n < partial || memcmp(entry.name, token + slash, partial))
        continue;
      if (entry.name[0] == '.' && (slash == len || token[slash] != '.'))
        continue;
      if (slash > SIZE_MAX - n - 2)
        break;
      char *s = malloc(slash + n + 2);
      if (!s)
        break;
      if (slash)
        memcpy(s, token, slash);
      memcpy(s + slash, entry.name, n);
      n += slash;
      if (entry.type == UV_DIRENT_DIR)
        s[n++] = '/';
      s[n] = 0;
      if (!namelist_add(&paths, s))
        break;
    }
  }
  uv_fs_req_cleanup(&req);
finish:
  if (paths.n > 1) qsort(paths.v, paths.n, sizeof *paths.v, namecmp);
  pg_tui_completion_result *r = items_result(&commands, &paths);
  namelist_free(&commands);
  namelist_free(&paths);
  return r;
failed:
  namelist_free(&commands);
  namelist_free(&paths);
  return NULL;
}
