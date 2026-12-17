#include "extension-internal.h"
#include "resource-ignore.h"
#include "copilot-internal.h"
#include "classifier-key.h"
#include "bedrock-profile.h"
#include "vertex-internal.h"
#include "login-internal.h"
#include "radius-internal.h"
#include "codex-claim.h"
#include <ctype.h>
#include <fcntl.h>
#include <pangu/services/resources.h>
#include <pangu/services/availability.h>
#include <pangu/services/oauth.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <uv.h>
#include <yaml.h>
#include <yyjson.h>
typedef struct {
  char *data;
  size_t len, cap;
} buffer;
static int add(buffer *b, const char *s, size_t n) {
  if (n > SIZE_MAX - b->len - 1)
    return 0;
  size_t need = b->len + n + 1;
  if (need > b->cap) {
    size_t cap = need > SIZE_MAX / 2 ? need : need * 2;
    char *p = realloc(b->data, cap);
    if (!p)
      return 0;
    b->data = p;
    b->cap = cap;
  }
  if (n)
    memcpy(b->data + b->len, s, n);
  b->len += n;
  b->data[b->len] = 0;
  return 1;
}
static int str(buffer *b, const char *s) { return add(b, s, strlen(s)); }
static char *copy(const char *s, size_t n) {
  char *p = malloc(n + 1);
  if (p) {
    if (n)
      memcpy(p, s, n);
    p[n] = 0;
  }
  return p;
}
static char *join(const char *a, const char *b) {
  buffer out = {0};
  if (!str(&out, a) || !str(&out, "/") || !str(&out, b)) {
    free(out.data);
    return NULL;
  }
  return out.data;
}
pg_status pg_store_read(const char *path, char **out, size_t *size) {
  *out = NULL;
  *size = 0;
  uv_fs_t req;
  int fd = uv_fs_open(NULL, &req, path, O_RDONLY, 0, NULL);
  uv_fs_req_cleanup(&req);
  if (fd < 0)
    return fd == UV_ENOENT ? PG_NOT_FOUND : PG_FAILED;
  buffer b = {0};
  pg_status st = PG_OK;
  for (;;) {
    char chunk[16384];
    uv_buf_t v = uv_buf_init(chunk, sizeof(chunk));
    int n = uv_fs_read(NULL, &req, fd, &v, 1, -1, NULL);
    uv_fs_req_cleanup(&req);
    if (n < 0) {
      st = PG_FAILED;
      break;
    }
    if (!n)
      break;
    if (!add(&b, chunk, (size_t)n)) {
      st = PG_NOMEM;
      break;
    }
  }
  int rc = uv_fs_close(NULL, &req, fd, NULL);
  uv_fs_req_cleanup(&req);
  if (rc < 0)
    st = PG_FAILED;
  if (!st && b.len >= 3 && !memcmp(b.data, "\xef\xbb\xbf", 3)) {
    memmove(b.data, b.data + 3, b.len - 3);
    b.len -= 3;
    b.data[b.len] = 0;
  }
  if (!st && b.len && memchr(b.data, 0, b.len))
    st = PG_INVALID;
  if (st) {
    free(b.data);
    return st;
  }
  if (!b.data)
    b.data = copy("", 0);
  if (!b.data)
    return PG_NOMEM;
  *out = b.data;
  *size = b.len;
  return PG_OK;
}
typedef struct {
  const char *base;
  yyjson_val *entries;
  int automatic, agents;
} resource_selection;
struct pg_resource_snapshot {
  /* Borrowed only during discovery. Cleared before snapshot publication. */
  resource_selection selection;
  atomic_size_t refs;
  char *settings, *system, *custom, *append, *cwd;
  size_t custom_len, append_len;
  buffer diagnostics;
  size_t settings_len, system_len;
  char **visited;
  size_t visited_count;
  pg_resource *items;
  size_t count;
};
typedef struct {
  pg_resources_service service;
  pg_credentials_service credentials;
  pg_credential_probe_service probe;
  pg_credential_request_service request;
  pg_cloudflare_ids_service cloudflare;
  pg_copilot_account copilot;
  pg_classifier_key classifier;
  pg_bedrock_store bedrock;
  pg_vertex_adc vertex;
  pg_login_store login;
  pg_scope *scope;
  char *user, *cwd, *project, *overrides;
  int trusted, allow_default_trust;
  pg_resource_snapshot *current;
} resources;
void pg_resource_snapshot_release(pg_resource_snapshot *s) {
  if (!s || atomic_fetch_sub(&s->refs, 1) != 1)
    return;
  for (size_t i = 0; i < s->count; ++i) {
    pg_resource *r = &s->items[i];
    free((void *)r->name.data);
    free((void *)r->description.data);
    free((void *)r->path.data);
    free((void *)r->body.data);
  }
  for (size_t i = 0; i < s->visited_count; ++i)
    free(s->visited[i]);
  free(s->visited);
  free(s->items);
  free(s->diagnostics.data);
  free(s->settings);
  free(s->system);
  free(s->custom);
  free(s->append);
  free(s->cwd);
  free(s);
}
pangu_slice pg_resource_settings(const pg_resource_snapshot *s) {
  return s ? (pangu_slice){s->settings, s->settings_len} : (pangu_slice){0};
}
pangu_slice pg_resource_system_prompt(const pg_resource_snapshot *s) {
  return s ? (pangu_slice){s->system, s->system_len} : (pangu_slice){0};
}
pangu_slice pg_resource_diagnostics(const pg_resource_snapshot *s) {
  return s ? (pangu_slice){s->diagnostics.data, s->diagnostics.len}
           : (pangu_slice){0};
}
static pg_status diagnostic(pg_resource_snapshot *s, const char *path,
                            const char *message) {
  yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
  if (!d)
    return PG_NOMEM;
  yyjson_mut_val *o = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, o);
  int ok = o && yyjson_mut_obj_add_strcpy(d, o, "path", path) &&
           yyjson_mut_obj_add_strcpy(d, o, "message", message);
  size_t n = 0;
  char *text = ok ? yyjson_mut_write(d, 0, &n) : NULL;
  if (s->diagnostics.len && s->diagnostics.data[s->diagnostics.len - 1] == ']')
    --s->diagnostics.len;
  if (s->diagnostics.len > 1)
    ok = ok && str(&s->diagnostics, ",");
  ok = ok && text && add(&s->diagnostics, text, n) && str(&s->diagnostics, "]");
  free(text);
  yyjson_mut_doc_free(d);
  return ok ? PG_OK : PG_NOMEM;
}
size_t pg_resource_count(const pg_resource_snapshot *s) {
  return s ? s->count : 0;
}
const pg_resource *pg_resource_at(const pg_resource_snapshot *s, size_t i) {
  return s && i < s->count ? &s->items[i] : NULL;
}
static yyjson_mut_val *merge(yyjson_mut_doc *d, yyjson_mut_val *base,
                             yyjson_val *layer) {
  if (!yyjson_is_obj(layer))
    return NULL;
  size_t i, n;
  yyjson_val *key, *value;
  yyjson_obj_foreach(layer, i, n, key, value) {
    const char *k = yyjson_get_str(key);
    yyjson_mut_val *old = yyjson_mut_obj_get(base, k), *next;
    if (yyjson_is_obj(value) && yyjson_mut_is_obj(old))
      next = merge(d, old, value);
    else
      next = yyjson_val_mut_copy(d, value);
    yyjson_mut_val *name = yyjson_mut_strcpy(d, k);
    if (!next || !name || !yyjson_mut_obj_put(base, name, next))
      return NULL;
  }
  return base;
}
static yyjson_mut_val *merge_settings(yyjson_mut_doc *d, yyjson_mut_val *base,
                                      yyjson_val *layer) {
  yyjson_mut_val *old = yyjson_mut_obj_get(base, "defaultTools");
  yyjson_val *tools = yyjson_obj_get(layer, "defaultTools");
  int modifiers = yyjson_is_arr(tools);
  size_t i, n;
  yyjson_val *v;
  yyjson_arr_foreach(tools, i, n, v) {
    const char *text = yyjson_get_str(v);
    if (!text || (*text != '+' && *text != '-'))
      modifiers = 0;
  }
  if (!merge(d, base, layer))
    return NULL;
  if (modifiers && yyjson_mut_is_arr(old)) {
    yyjson_mut_val *next = yyjson_mut_arr(d);
    if (!next)
      return NULL;
    size_t size = yyjson_mut_arr_size(old);
    for (i = 0; i < size; ++i) {
      yyjson_mut_val *item =
          yyjson_mut_val_mut_copy(d, yyjson_mut_arr_get(old, i));
      if (!item || !yyjson_mut_arr_append(next, item))
        return NULL;
    }
    yyjson_arr_foreach(tools, i, n, v) {
      yyjson_mut_val *item = yyjson_val_mut_copy(d, v);
      if (!item || !yyjson_mut_arr_append(next, item))
        return NULL;
    }
    if (!yyjson_mut_obj_put(base, yyjson_mut_str(d, "defaultTools"), next))
      return NULL;
  }
  return base;
}
static int normalize_tools(yyjson_mut_doc *d, yyjson_mut_val *root) {
  yyjson_mut_val *input = yyjson_mut_obj_get(root, "defaultTools");
  if (!yyjson_mut_is_arr(input))
    return 1;
  size_t n = yyjson_mut_arr_size(input);
  int has_plain = 0;
  for (size_t i = 0; i < n; ++i) {
    const char *v = yyjson_mut_get_str(yyjson_mut_arr_get(input, i));
    if (v && *v != '+' && *v != '-')
      has_plain = 1;
  }
  const char **names = calloc(n + 4, sizeof(*names));
  if (!names)
    return 0;
  size_t count = 0;
  if (!has_plain && n) {
    names[count++] = "read";
#ifdef _WIN32
    names[count++] = "powershell";
#else
    names[count++] = "bash";
#endif
    names[count++] = "edit";
    names[count++] = "write";
  }
  /* settings-manager.ts resolves the plain list before applying modifiers. */
  for (int pass = 0; pass < 2; ++pass) {
    for (size_t i = 0; i < n; ++i) {
      const char *v = yyjson_mut_get_str(yyjson_mut_arr_get(input, i));
      if (!v || !*v) continue;
      int remove = *v == '-', modifier = *v == '+' || remove;
      if (modifier != pass) continue;
      const char *name = v + modifier;
      size_t found = count;
      for (size_t j = 0; j < count; ++j)
        if (!strcmp(names[j], name)) { found = j; break; }
      if (remove && found < count) {
        memmove(names + found, names + found + 1,
                (count - found - 1) * sizeof(*names));
        --count;
      } else if (!remove && found == count && *name)
        names[count++] = name;
    }
  }
  yyjson_mut_val *out = yyjson_mut_arr(d);
  int ok = out != NULL;
  for (size_t i = 0; i < count && ok; ++i)
    ok = yyjson_mut_arr_add_strcpy(d, out, names[i]);
  free(names);
  return ok && yyjson_mut_obj_put(root, yyjson_mut_str(d, "defaultTools"), out);
}

/* Pi settings-manager.ts migrateSettings. Migrate each layer before merging
 * so a legacy project key can still override the current user key. */
static pg_status migrate_settings(yyjson_doc **source) {
  yyjson_val *input = yyjson_doc_get_root(*source);
  if (!yyjson_is_obj(input)) return PG_INVALID;
  if (!yyjson_obj_get(input, "queueMode") &&
      !yyjson_obj_get(input, "websockets") &&
      !yyjson_is_obj(yyjson_obj_get(input, "skills")) &&
      !yyjson_obj_get(yyjson_obj_get(input, "retry"), "maxDelayMs")) return PG_OK;
  yyjson_mut_doc *d = yyjson_doc_mut_copy(*source, NULL);
  if (!d) return PG_NOMEM;
  yyjson_mut_val *root = yyjson_mut_doc_get_root(d);
  if (yyjson_mut_obj_get(root, "queueMode") && !yyjson_mut_obj_get(root, "steeringMode") &&
      !yyjson_mut_obj_rename_key(d, root, "queueMode", "steeringMode")) goto fail;
  yyjson_mut_val *ws = yyjson_mut_obj_get(root, "websockets");
  if (yyjson_mut_is_bool(ws) && !yyjson_mut_obj_get(root, "transport")) {
    if (!yyjson_mut_obj_add_str(d, root, "transport",
                                yyjson_mut_get_bool(ws) ? "websocket" : "sse")) goto fail;
    yyjson_mut_obj_remove_key(root, "websockets");
  }
  yyjson_mut_val *skills = yyjson_mut_obj_get(root, "skills");
  if (yyjson_mut_is_obj(skills)) {
    yyjson_mut_val *commands = yyjson_mut_obj_remove_key(skills, "enableSkillCommands");
    yyjson_mut_val *paths = yyjson_mut_obj_remove_key(skills, "customDirectories");
    if (commands && !yyjson_mut_obj_get(root, "enableSkillCommands") &&
        !yyjson_mut_obj_add_val(d, root, "enableSkillCommands", commands)) goto fail;
    yyjson_mut_obj_remove_key(root, "skills");
    if (yyjson_mut_arr_size(paths) && !yyjson_mut_obj_add_val(d, root, "skills", paths)) goto fail;
  }
  yyjson_mut_val *retry = yyjson_mut_obj_get(root, "retry");
  yyjson_mut_val *delay = yyjson_mut_obj_remove_key(retry, "maxDelayMs");
  if (yyjson_mut_is_num(delay)) {
    yyjson_mut_val *provider = yyjson_mut_obj_get(retry, "provider");
    if (!yyjson_mut_is_obj(provider)) {
      yyjson_mut_obj_remove_key(retry, "provider");
      provider = yyjson_mut_obj_add_obj(d, retry, "provider");
      if (!provider) goto fail;
    }
    yyjson_mut_val *value = yyjson_mut_obj_get(provider, "maxRetryDelayMs");
    if (!value || yyjson_mut_is_null(value)) {
      yyjson_mut_obj_remove_key(provider, "maxRetryDelayMs");
      if (!yyjson_mut_obj_add_val(d, provider, "maxRetryDelayMs", delay)) goto fail;
    }
  }
  yyjson_doc *migrated = yyjson_mut_doc_imut_copy(d, NULL);
  if (!migrated) goto fail;
  yyjson_doc_free(*source);
  *source = migrated;
  yyjson_mut_doc_free(d);
  return PG_OK;
fail:
  yyjson_mut_doc_free(d);
  return PG_NOMEM;
}
static pg_status layer(yyjson_mut_doc *d, yyjson_mut_val *base,
                       const char *path, yyjson_doc **source) {
  char *data;
  size_t n;
  pg_status st = pg_store_read(path, &data, &n);
  if (st == PG_NOT_FOUND)
    return PG_OK;
  if (st)
    return st;
  yyjson_doc *doc = yyjson_read(
      data, n, YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS);
  free(data);
  if (!doc)
    return PG_INVALID;
  st = migrate_settings(&doc);
  if (!st && !merge_settings(d, base, yyjson_doc_get_root(doc))) st = PG_NOMEM;
  if (source) *source = doc;
  else yyjson_doc_free(doc);
  return st;
}
static pg_status settings(resources *r, pg_resource_snapshot *s, yyjson_doc **layers) {
  yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
  if (!d)
    return PG_NOMEM;
  yyjson_mut_val *root = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, root);
  char *u = join(r->user, "settings.json"),
       *p = join(r->project, "settings.json");
  pg_status st = u && p && root ? layer(d, root, u, layers) : PG_NOMEM;
  if (!st && r->trusted)
    st = layer(d, root, p, layers+1);
  if (!st) {
    yyjson_doc *o = yyjson_read(r->overrides, strlen(r->overrides), 0);
    if (!o)
      st = PG_INVALID;
    else {
      st = migrate_settings(&o);
      if (!st && !merge_settings(d, root, yyjson_doc_get_root(o))) st = PG_NOMEM;
      layers[2] = o;
    }
  }
  if (!st) {
    if (!normalize_tools(d, root)) {
      free(u);
      free(p);
      yyjson_mut_doc_free(d);
      return PG_NOMEM;
    }
    s->settings = yyjson_mut_write(d, 0, &s->settings_len);
    if (!s->settings)
      st = PG_NOMEM;
  }
  free(u);
  free(p);
  yyjson_mut_doc_free(d);
  return st;
}
static pg_status append_resource(pg_resource_snapshot *s, pg_resource_kind kind,
                                 const char *name, const char *description,
                                 const char *path, const char *body, size_t len,
                                 int project, int disabled) {
  if (s->count == SIZE_MAX / sizeof(pg_resource))
    return PG_NOMEM;
  pg_resource *items = realloc(s->items, (s->count + 1) * sizeof(*items));
  if (!items)
    return PG_NOMEM;
  s->items = items;
  pg_resource v = {
      .kind = kind, .project = project, .disable_model_invocation = disabled};
  v.name = (pangu_slice){copy(name, strlen(name)), strlen(name)};
  v.description = (pangu_slice){copy(description, strlen(description)),
                                strlen(description)};
  v.path = (pangu_slice){copy(path, strlen(path)), strlen(path)};
  v.body = (pangu_slice){copy(body, len), len};
  if (!v.name.data || !v.description.data || !v.path.data || !v.body.data) {
    free((void *)v.name.data);
    free((void *)v.description.data);
    free((void *)v.path.data);
    free((void *)v.body.data);
    return PG_NOMEM;
  }
  /* Pi keeps the first resource of each name in discovery order. */
  for (size_t i = 0; i < s->count; ++i)
    if (kind != PG_RESOURCE_CONTEXT && s->items[i].kind == kind &&
        s->items[i].name.len == v.name.len &&
        !memcmp(s->items[i].name.data, v.name.data, v.name.len)) {
      free((void *)v.name.data);
      free((void *)v.description.data);
      free((void *)v.path.data);
      free((void *)v.body.data);
      return diagnostic(
          s, path,
          "duplicate resource name; first discovered resource retained");
    }
  s->items[s->count++] = v;
  return PG_OK;
}
static const char *yaml_value(yaml_document_t *d, const char *name) {
  yaml_node_t *root = yaml_document_get_root_node(d);
  if (!root || root->type != YAML_MAPPING_NODE)
    return NULL;
  for (yaml_node_pair_t *p = root->data.mapping.pairs.start;
       p < root->data.mapping.pairs.top; ++p) {
    yaml_node_t *k = yaml_document_get_node(d, p->key),
                *v = yaml_document_get_node(d, p->value);
    if (k && v && k->type == YAML_SCALAR_NODE && v->type == YAML_SCALAR_NODE &&
        !strcmp((char *)k->data.scalar.value, name))
      return (char *)v->data.scalar.value;
  }
  return NULL;
}
static char *resource_path(const char *base, const char *path);

/* Pi package-manager.ts splitPatterns/applyPatterns. One row of reachable
 * UTF-8 byte boundaries avoids backtracking on overlapping globstars. */
static int glob_match(const char *pattern, const char *path) {
  size_t n = strlen(path);
  unsigned char *at = calloc(n+1, 1);
  if (!at) return -1;
  at[0] = 1;
  while (*pattern) {
    char c = *pattern++;
    if (c == '*') {
      int recursive = *pattern == '*';
      while (*pattern == '*') ++pattern;
      if (recursive && *pattern == '/') {
        ++pattern;
        int reachable = 0;
        for (size_t i = 0; i < n; ++i) {
          reachable |= at[i];
          if (reachable && path[i] == '/') at[i+1] = 1;
        }
      } else {
        for (size_t i = 0; i < n; ++i)
          if (at[i] && (recursive || path[i] != '/')) at[i+1] = 1;
      }
    } else if (c == '?') {
      for (size_t i = n; i; --i) {
        size_t start = i-1;
        while (start && ((unsigned char)path[start] & 0xc0) == 0x80) --start;
        at[i] = at[start] && path[start] != '/' &&
                ((unsigned char)path[i] & 0xc0) != 0x80;
      }
      at[0] = 0;
    } else {
      for (size_t i = n; i; --i) at[i] = at[i-1] && path[i-1] == c;
      at[0] = 0;
    }
  }
  int match = at[n];
  free(at);
  return match;
}
static int match_path(const char *path, const char *base, const char *pattern,
                      int exact) {
  size_t n = strlen(base);
  const char *relative = !strncmp(path, base, n) && path[n] == '/' ? path+n+1 : path;
  const char *name = strrchr(path, '/');
  if (exact) return !strcmp(pattern, relative) || !strcmp(pattern, path);
  int found = glob_match(pattern, relative);
  if (!found && name) found = glob_match(pattern, name+1);
  if (!found && relative != path) found = glob_match(pattern, path);
  return found;
}
static int is_pattern(const char *p) {
  return (*p && strchr("!+-", *p)) || strpbrk(p, "*?");
}
static pg_status selected(resource_selection filter, const char *path, int *enabled) {
  *enabled = 1;
  if (!filter.entries) return PG_OK;
  int includes = 0, matched = 0, exclude = 0, force = 0, deny = 0;
  const char *name = strrchr(path, '/');
  char *parent = NULL;
  if (name && !strcmp(name, "/SKILL.md")) {
    parent = copy(path, (size_t)(name-path));
    if (!parent) return PG_NOMEM;
  }
  pg_status st = PG_OK;
  size_t i, n;
  yyjson_val *v;
  yyjson_arr_foreach(filter.entries, i, n, v) {
    const char *entry = yyjson_get_str(v);
    if (!entry || strlen(entry) != yyjson_get_len(v) || !is_pattern(entry)) continue;
    char op = strchr("!+-", entry[0]) ? *entry++ : 0;
    if (!op && filter.automatic) continue;
    if (!op) includes = 1;
    int exact = op == '+' || op == '-';
    if (exact && (!strncmp(entry, "./", 2) || !strncmp(entry, ".\\", 2))) entry += 2;
    char *pattern = *entry == '~' ? resource_path(filter.base, entry) : copy(entry, strlen(entry));
    if (!pattern) { st = PG_NOMEM; break; }
    for (char *p = pattern; *p; ++p) if (*p == '\\') *p = '/';
    int hit = match_path(path, filter.base, pattern, exact);
    if (!hit && parent) hit = match_path(parent, filter.base, pattern, exact);
    free(pattern);
    if (hit < 0) { st = PG_NOMEM; break; }
    if (!hit) continue;
    if (op == '-') deny = 1;
    else if (op == '+') force = 1;
    else if (op == '!') exclude = 1;
    else matched = 1;
  }
  free(parent);
  *enabled = !deny && (force || ((!includes || matched) && !exclude));
  return st;
}

static pg_status markdown(pg_resource_snapshot *s, const char *path,
                          const char *fallback, int skill, int project) {
  char *raw;
  size_t n;
  int enabled;
  pg_status st = selected(s->selection, path, &enabled);
  if (st || !enabled) return st;
  st = pg_store_read(path, &raw, &n);
  if (st == PG_NOT_FOUND)
    return PG_OK;
  if (st)
    return st;
  /* YAML accepts CRLF; normalize markdown line endings before delimiter scan.
   */
  size_t normalized = 0;
  for (size_t i = 0; i < n; ++i) {
    if (raw[i] == '\r' && i + 1 < n && raw[i + 1] == '\n')
      continue;
    raw[normalized++] = raw[i];
  }
  n = normalized;
  raw[n] = 0;
  size_t start = 0;
  yaml_document_t doc;
  int loaded = 0;
  const char *name = fallback, *description = "", *disabled = "false";
  if (n >= 4 && !memcmp(raw, "---\n", 4)) {
    size_t end = 4;
    while (end + 3 < n &&
           !(raw[end] == '-' && raw[end + 1] == '-' && raw[end + 2] == '-' &&
             (raw[end + 3] == '\n' || raw[end + 3] == '\r'))) {
      while (end < n && raw[end] != '\n')
        ++end;
      ++end;
    }
    if (end + 3 >= n) {
      free(raw);
      return diagnostic(s, path, "unterminated frontmatter");
    }
    yaml_parser_t parser;
    if (!yaml_parser_initialize(&parser)) {
      free(raw);
      return PG_NOMEM;
    }
    yaml_parser_set_input_string(&parser, (unsigned char *)raw + 4, end - 4);
    loaded = yaml_parser_load(&parser, &doc);
    yaml_parser_delete(&parser);
    if (!loaded) {
      free(raw);
      return diagnostic(s, path, "invalid YAML frontmatter");
    }
    const char *v = yaml_value(&doc, "name");
    if (skill && v)
      name = v;
    v = yaml_value(&doc, "description");
    if (v)
      description = v;
    v = yaml_value(&doc, "disable-model-invocation");
    if (v)
      disabled = v;
    start = end + 3;
    while (start < n && (raw[start] == '\r' || raw[start] == '\n'))
      ++start;
  }
  char *first_description = NULL;
  if (!skill && !*description) {
    size_t first = start;
    while (first < n && isspace((unsigned char)raw[first]))
      ++first;
    size_t end = first;
    while (end < n && raw[end] != '\n')
      ++end;
    if (end - first > 60)
      end = first + 60;
    first_description = copy(raw + first, end - first);
    if (!first_description) {
      if (loaded)
        yaml_document_delete(&doc);
      free(raw);
      return PG_NOMEM;
    }
    description = first_description;
  }
  if (skill) {
    int invalid = strlen(name) > 64 || !*name || name[0] == '-' ||
                  name[strlen(name) - 1] == '-' || strstr(name, "--");
    for (const char *p = name; *p; ++p)
      if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-'))
        invalid = 1;
    if (invalid)
      st = diagnostic(s, path,
                      "skill name must use lowercase letters, digits and "
                      "single internal hyphens, at most 64 characters");
    if (strlen(description) > 1024 && !st)
      st = diagnostic(s, path, "skill description exceeds 1024 bytes");
  }
  if (!st && skill && !*description)
    st = diagnostic(s, path, "skill description is required");
  else if (!st)
    st = append_resource(s, skill ? PG_RESOURCE_SKILL : PG_RESOURCE_PROMPT,
                         name, description, path, raw + start, n - start,
                         project, !strcmp(disabled, "true"));
  if (loaded)
    yaml_document_delete(&doc);
  free(first_description);
  free(raw);
  return st;
}
static int is_dir(const char *path) {
  uv_fs_t req;
  int rc = uv_fs_stat(NULL, &req, path, NULL);
  int result = rc == 0 && (req.statbuf.st_mode & S_IFMT) == S_IFDIR;
  uv_fs_req_cleanup(&req);
  return result;
}
static pg_status discover_walk(pg_resource_snapshot *s, const char *path,
                               int skill, int project, unsigned depth,
                               pg_resource_ignore *ignore) {
  if (depth > 1024)
    return diagnostic(s, path, "resource discovery nesting limit reached");
  uv_fs_t canonical;
  if (uv_fs_realpath(NULL, &canonical, path, NULL) == 0) {
    const char *real = canonical.ptr;
    size_t len = strlen(real);
    char *key = malloc(len + 2);
    if (!key) {
      uv_fs_req_cleanup(&canonical);
      return PG_NOMEM;
    }
    key[0] = (char)('0' + skill);
    memcpy(key + 1, real, len + 1);
    uv_fs_req_cleanup(&canonical);
    for (size_t i = 0; i < s->visited_count; ++i)
      if (!strcmp(s->visited[i], key)) {
        free(key);
        return PG_OK;
      }
    char **next = realloc(s->visited, (s->visited_count + 1) * sizeof(*next));
    if (!next) {
      free(key);
      return PG_NOMEM;
    }
    s->visited = next;
    s->visited[s->visited_count++] = key;
  } else
    uv_fs_req_cleanup(&canonical);
  if (!is_dir(path)) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t n = strlen(base);
    if (n < 3 || strcmp(base + n - 3, ".md"))
      return PG_OK;
    char *name = copy(base, n - 3);
    if (!name)
      return PG_NOMEM;
    pg_status st = markdown(s, path, name, skill, project);
    free(name);
    return st;
  }
  if (ignore) {
    pg_status st = pg_resource_ignore_directory(ignore, path);
    if (st)
      return st;
  }
  if (skill) {
    char *root = join(path, "SKILL.md");
    if (!root)
      return PG_NOMEM;
    uv_fs_t stat;
    int found = uv_fs_stat(NULL, &stat, root, NULL) == 0;
    uv_fs_req_cleanup(&stat);
    if (found && ignore) {
      int ignored = 0;
      pg_status st = pg_resource_ignore_test(ignore, root, &ignored);
      if (st) {
        free(root);
        return st;
      }
      if (ignored)
        found = 0;
    }
    if (found) {
      const char *base = strrchr(path, '/');
      pg_status st = markdown(s, root, base ? base + 1 : path, 1, project);
      free(root);
      return st;
    }
    free(root);
  }
  uv_fs_t req;
  int rc = uv_fs_scandir(NULL, &req, path, 0, NULL);
  if (rc == UV_ENOENT) {
    uv_fs_req_cleanup(&req);
    return PG_OK;
  }
  if (rc < 0) {
    uv_fs_req_cleanup(&req);
    return PG_FAILED;
  }
  pg_status st = PG_OK;
  uv_dirent_t entry;
  while (!st && uv_fs_scandir_next(&req, &entry) == 0) {
    if (entry.name[0] == '.' || !strcmp(entry.name, "node_modules"))
      continue;
    char *child = join(path, entry.name);
    if (!child) {
      st = PG_NOMEM;
      break;
    }
    if (ignore) {
      int ignored = 0;
      st = pg_resource_ignore_test(ignore, child, &ignored);
      if (st || ignored) {
        free(child);
        if (st)
          break;
        continue;
      }
    }
    if ((entry.type == UV_DIRENT_DIR ||
         (entry.type == UV_DIRENT_LINK && is_dir(child))) &&
        skill)
      st = discover_walk(s, child, skill, project, depth + 1, ignore);
    else if ((entry.type == UV_DIRENT_FILE ||
              (entry.type == UV_DIRENT_LINK && !is_dir(child))) &&
             (!skill || (s->selection.agents ? depth != 0 : depth == 0)))
      st = discover_walk(s, child, skill, project, depth + 1, ignore);
    free(child);
  }
  uv_fs_req_cleanup(&req);
  return st;
}
static pg_status discover(pg_resource_snapshot *s, const char *path, int skill,
                          int project, unsigned depth) {
  pg_resource_ignore *ignore = NULL;
  pg_status st = PG_OK;
  if (skill && is_dir(path))
    st = pg_resource_ignore_create(path, &ignore);
  if (!st)
    st = discover_walk(s, path, skill, project, depth, ignore);
  pg_resource_ignore_destroy(ignore);
  return st;
}
static const char *const context_names[] = {
    "AGENTS.override.md", "AGENTS.md", "AGENTS.MD", "CLAUDE.md", "CLAUDE.MD"};
static int regular_file(const char *path) {
  uv_fs_t req;
  int rc = uv_fs_stat(NULL, &req, path, NULL);
  int yes = rc == 0 && (req.statbuf.st_mode & S_IFMT) == S_IFREG;
  uv_fs_req_cleanup(&req);
  return yes;
}
static pg_status canonical_path(const char *path, char **out) {
  *out = NULL;
  uv_fs_t req;
  int rc = uv_fs_realpath(NULL, &req, path, NULL);
  if (!rc)
    *out = copy(req.ptr, strlen(req.ptr));
  uv_fs_req_cleanup(&req);
  return rc ? PG_NOT_FOUND : *out ? PG_OK : PG_NOMEM;
}
static int parent_path(char *path) {
  char *slash = strrchr(path, '/');
#ifdef _WIN32
  char *back = strrchr(path, '\\');
  if (back && (!slash || back > slash))
    slash = back;
  if (slash && slash - path == 2 && path[1] == ':') {
    if (!slash[1]) return 0;
    slash[1] = 0;
    return 1;
  }
  if (!strncmp(path, "\\\\", 2) || !strncmp(path, "//", 2)) {
    const char *server = strpbrk(path + 2, "/\\");
    if (!server || server == slash) return 0;
  }
#endif
  if (!slash || (slash == path && !slash[1]))
    return 0;
  if (slash == path)
    slash[1] = 0;
  else
    *slash = 0;
  return 1;
}
static void trim_end(char *text, size_t *length) {
  while (*length && isspace((unsigned char)text[*length - 1]))
    --*length;
  text[*length] = 0;
}
/* Mirrors resource-loader.findShadowedContextFile + footer findGitPaths.
 * Compare canonical directories, never the target of an AGENTS symlink. */
static pg_status context_shadow(const char *cwd, char **out) {
  *out = NULL;
  char *dir = copy(cwd, strlen(cwd));
  if (!dir)
    return PG_NOMEM;
  char *git = NULL, *gitdir = NULL, *common = NULL, *mainroot = NULL,
       *candidate = NULL;
  char *data = NULL;
  size_t n = 0;
  pg_status st = PG_OK;
  for (;;) {
    git = join(dir, ".git");
    if (!git) {
      st = PG_NOMEM;
      goto done;
    }
    uv_fs_t probe;
    int exists = uv_fs_stat(NULL, &probe, git, NULL) == 0;
    uv_fs_req_cleanup(&probe);
    if (exists)
      break;
    free(git);
    git = NULL;
    if (!parent_path(dir))
      goto done;
  }
  if (!regular_file(git))
    goto done;
  st = pg_store_read(git, &data, &n);
  if (st) {
    if (st != PG_NOMEM)
      st = PG_OK;
    goto done;
  }
  trim_end(data, &n);
  if (n < 8 || memcmp(data, "gitdir: ", 8))
    goto done;
  char *value = data + 8;
  while (isspace((unsigned char)*value))
    ++value;
  candidate = value[0] == '/' || (strlen(value) > 2 && value[1] == ':')
                  ? copy(value, strlen(value))
                  : join(dir, value);
  if (!candidate) {
    st = PG_NOMEM;
    goto done;
  }
  st = canonical_path(candidate, &gitdir);
  free(candidate);
  candidate = NULL;
  if (st) {
    if (st != PG_NOMEM)
      st = PG_OK;
    goto done;
  }
  candidate = join(gitdir, "HEAD");
  if (!candidate) {
    st = PG_NOMEM;
    goto done;
  }
  int has_head = regular_file(candidate);
  free(candidate);
  candidate = NULL;
  if (!has_head)
    goto done;
  free(data);
  data = NULL;
  candidate = join(gitdir, "commondir");
  if (!candidate) {
    st = PG_NOMEM;
    goto done;
  }
  st = pg_store_read(candidate, &data, &n);
  free(candidate);
  candidate = NULL;
  if (st == PG_NOT_FOUND) {
    st = PG_OK;
    goto done;
  }
  if (st) {
    if (st != PG_NOMEM)
      st = PG_OK;
    goto done;
  }
  trim_end(data, &n);
  candidate = data[0] == '/' || (n > 2 && data[1] == ':') ? copy(data, n)
                                                          : join(gitdir, data);
  if (!candidate) {
    st = PG_NOMEM;
    goto done;
  }
  st = canonical_path(candidate, &common);
  free(candidate);
  candidate = NULL;
  if (st) {
    if (st != PG_NOMEM)
      st = PG_OK;
    goto done;
  }
  mainroot = copy(common, strlen(common));
  if (!mainroot) {
    st = PG_NOMEM;
    goto done;
  }
  if (!parent_path(mainroot))
    goto done;
  size_t len = strlen(mainroot);
  if (strncmp(dir, mainroot, len))
    goto done;
#ifdef _WIN32
  if (dir[len] != '/' && dir[len] != '\\')
#else
  if (dir[len] != '/')
#endif
    goto done;
  candidate = join(mainroot, ".git");
  if (!candidate) {
    st = PG_NOMEM;
    goto done;
  }
  char *actual = NULL;
  st = canonical_path(candidate, &actual);
  free(candidate);
  candidate = NULL;
  if (st) {
    if (st != PG_NOMEM)
      st = PG_OK;
    free(actual);
    goto done;
  }
  int same = !strcmp(actual, common);
  free(actual);
  if (!same)
    goto done;
  for (size_t i = 0; i < sizeof(context_names) / sizeof(*context_names); ++i) {
    candidate = join(dir, context_names[i]);
    if (!candidate) {
      st = PG_NOMEM;
      goto done;
    }
    int found = regular_file(candidate);
    free(candidate);
    candidate = NULL;
    if (found) {
      *out = join(mainroot, context_names[i]);
      if (!*out)
        st = PG_NOMEM;
      break;
    }
  }
done:
  free(dir);
  free(git);
  free(gitdir);
  free(common);
  free(mainroot);
  free(candidate);
  free(data);
  return st;
}

static pg_status context(pg_resource_snapshot *s, const char *dir, int project,
                         const char *shadow) {
  for (size_t i = 0; i < 5; ++i) {
    char *path = join(dir, context_names[i]);
    if (!path)
      return PG_NOMEM;
    if (!regular_file(path)) {
      free(path);
      continue;
    }
    if (shadow) {
      char *canonical = NULL;
      pg_status resolved = canonical_path(dir, &canonical);
      if (resolved == PG_NOMEM) {
        free(path);
        return resolved;
      }
      char *key = canonical ? join(canonical, context_names[i]) : NULL;
      free(canonical);
      if (resolved == PG_OK && !key) {
        free(path);
        return PG_NOMEM;
      }
      int skip = key && !strcmp(key, shadow);
      free(key);
      if (skip) {
        free(path);
        return PG_OK;
      }
    }
    char *text;
    size_t n;
    pg_status st = pg_store_read(path, &text, &n);
    if (st == PG_NOT_FOUND) {
      free(path);
      continue;
    }
    if (!st) {
      st = append_resource(s, PG_RESOURCE_CONTEXT, context_names[i], "", path,
                           text, n, project, 0);
      free(text);
    }
    free(path);
    return st;
  }
  return PG_OK;
}
static pg_status ancestors(pg_resource_snapshot *s, const char *dir,
                           const char *shadow) {
  char *parent = copy(dir, strlen(dir));
  if (!parent)
    return PG_NOMEM;
  pg_status st = PG_OK;
  if (parent_path(parent))
    st = ancestors(s, parent, shadow);
  free(parent);
  return st ? st : context(s, dir, 1, shadow);
}
static pg_status special(resources *r, const char *name, char **text,
                         size_t *n) {
  pg_status st = PG_NOT_FOUND;
  if (r->trusted) {
    char *p = join(r->project, name);
    if (!p)
      return PG_NOMEM;
    st = pg_store_read(p, text, n);
    free(p);
  }
  if (st == PG_NOT_FOUND) {
    char *p = join(r->user, name);
    if (!p)
      return PG_NOMEM;
    st = pg_store_read(p, text, n);
    free(p);
  }
  return st;
}
static int xml(buffer *b, pangu_slice text) {
  for (size_t i = 0; i < text.len; ++i) {
    const char *entity = text.data[i] == '&'    ? "&amp;"
                         : text.data[i] == '<'  ? "&lt;"
                         : text.data[i] == '>'  ? "&gt;"
                         : text.data[i] == '\"' ? "&quot;"
                         : text.data[i] == '\'' ? "&apos;"
                                                : NULL;
    if (entity) {
      if (!str(b, entity))
        return 0;
    } else if (!add(b, text.data + i, 1))
      return 0;
  }
  return 1;
}
static int section(buffer *b, const char *tag, const char *text, size_t len) {
  return str(b, "\n\n<") && str(b, tag) && str(b, ">\n") && add(b, text, len) &&
         str(b, "\n</") && str(b, tag) && str(b, ">");
}
static char *resource_path(const char *base, const char *path) {
  if (path[0] == '/' || (strlen(path) > 2 && path[1] == ':'))
    return copy(path, strlen(path));
  if (path[0] == '~' && (!path[1] || path[1] == '/')) {
    char home[4096];
    size_t n = sizeof(home);
    if (uv_os_homedir(home, &n))
      return NULL;
    return path[1] ? join(home, path + 2) : copy(home, strlen(home));
  }
  return join(base, path);
}
static yyjson_val *resource_entries(yyjson_doc *layer, int skill) {
  return layer ? yyjson_obj_get(yyjson_doc_get_root(layer), skill ? "skills" : "prompts") : NULL;
}
static pg_status explicit_resources(pg_resource_snapshot *s, yyjson_doc *layer,
                                    const char *base, int project) {
  for (int skill = 0; skill < 2; ++skill) {
    yyjson_val *array = resource_entries(layer, skill);
    if (!array) continue;
    if (!yyjson_is_arr(array)) {
      pg_status st = diagnostic(s, base, "resource paths must be an array");
      if (st) return st;
      continue;
    }
    s->selection = (resource_selection){base, array, 0, 0};
    size_t i, n;
    yyjson_val *v;
    yyjson_arr_foreach(array, i, n, v) {
      const char *item = yyjson_get_str(v);
      if (!item || !*item || strlen(item) != yyjson_get_len(v)) {
        pg_status st = diagnostic(s, base, "resource path must be a nonempty string");
        if (st) return st;
        continue;
      }
      if (is_pattern(item)) continue;
      if (!strncmp(item, "./", 2)) item += 2;
      char *path = resource_path(base, item);
      if (!path) return PG_NOMEM;
      pg_status st = discover(s, path, skill, project, 0);
      free(path);
      if (st) return st;
    }
  }
  return PG_OK;
}
static pg_status automatic_resources(pg_resource_snapshot *s, yyjson_doc *layer,
                                     const char *base, int project, int agents) {
  for (int skill = agents; skill < 2; ++skill) {
    yyjson_val *array = resource_entries(layer, skill);
    s->selection = (resource_selection){base, yyjson_is_arr(array) ? array : NULL, 1, agents};
    char *path = join(base, skill ? "skills" : "prompts");
    if (!path) return PG_NOMEM;
    pg_status st = discover(s, path, skill, project, 0);
    free(path);
    if (st) return st;
  }
  return PG_OK;
}
static pg_status agent_skills(resources *r, pg_resource_snapshot *s,
                              yyjson_doc **layers, int project) {
  char home[4096];
  size_t n = sizeof(home);
  if (uv_os_homedir(home, &n)) return PG_OK;
  if (!project) {
    char *base = join(home, ".agents");
    if (!base) return PG_NOMEM;
    pg_status st = automatic_resources(s, layers[0], base, 0, 1);
    free(base);
    return st;
  }
  char *dir = copy(r->cwd, strlen(r->cwd));
  if (!dir) return PG_NOMEM;
  pg_status st = PG_OK;
  do {
    char *base = join(dir, ".agents");
    char *git = join(dir, ".git");
    if (!base || !git) st = PG_NOMEM;
    else if (strcmp(dir, home)) st = automatic_resources(s, layers[1], base, 1, 1);
    int stop = st || is_dir(git) || regular_file(git);
    free(base);
    free(git);
    if (stop) break;
  } while (parent_path(dir));
  free(dir);
  return st;
}
static pg_status load_resources(resources *r, pg_resource_snapshot *s, yyjson_doc **layers) {
  pg_status st = explicit_resources(s, layers[2], r->cwd, 0);
  if (!st && r->trusted) st = explicit_resources(s, layers[1], r->project, 1);
  if (!st) st = explicit_resources(s, layers[0], r->user, 0);
  for (int project = r->trusted; project >= 0 && !st; --project) {
    st = automatic_resources(s, layers[project], project ? r->project : r->user, project, 0);
    if (!st) st = agent_skills(r, s, layers, project);
  }
  s->selection = (resource_selection){0};
  return st;
}

/* Pi system-prompt.ts and built-in tool contributions. Do not advertise
 * upstream-only SDK files or shell environment variables. */
enum { READ, BASH, EDIT, WRITE, POWERSHELL, GREP, FIND, LS, BUILTINS };
static const struct {
  const char *name, *snippet, *rules;
} contributions[BUILTINS] = {
  {"read", "Read file contents", "- Use read to examine files instead of cat or sed.\n"},
  {"bash", "Execute bash commands (ls, grep, find, etc.)", NULL},
  {"edit", "Make precise file edits with exact text replacement, including multiple disjoint edits in one call",
   "- Use edit for precise changes (edits[].oldText must match exactly)\n"
   "- When changing multiple separate locations in one file, use one edit call with multiple entries in edits[] instead of multiple edit calls\n"
   "- Each edits[].oldText is matched against the original file, not after earlier edits are applied. Do not emit overlapping or nested edits. Merge nearby changes into one edit.\n"
   "- Keep edits[].oldText as small as possible while still being unique in the file. Do not pad with large unchanged regions.\n"},
  {"write", "Create or overwrite files", "- Use write only for new files or complete rewrites.\n"},
  {"powershell", "Execute PowerShell commands", NULL},
  {"grep", "Search file contents for patterns (respects .gitignore)", NULL},
  {"find", "Find files by glob pattern (respects .gitignore)", NULL},
  {"ls", "List directory contents", NULL}
};
typedef struct {
  int enabled[BUILTINS];
  size_t order[BUILTINS], count;
} prompt_tools;
static pg_status prompt_selection(const pg_resource_snapshot *s, prompt_tools *tools) {
  yyjson_doc *doc = yyjson_read(s->settings, s->settings_len, 0);
  if (!doc) return PG_NOMEM;
  yyjson_val *array = yyjson_obj_get(yyjson_doc_get_root(doc), "defaultTools");
  if (!yyjson_is_arr(array)) {
    for (size_t i = 0; i < 4; ++i) {
      size_t builtin = i;
#ifdef _WIN32
      if (builtin == BASH) builtin = POWERSHELL;
#endif
      tools->enabled[builtin] = 1;
      tools->order[tools->count++] = builtin;
    }
  } else {
    size_t i, n;
    yyjson_val *value;
    yyjson_arr_foreach(array, i, n, value) {
      for (size_t j = 0; j < BUILTINS; ++j)
        if (!tools->enabled[j] && yyjson_equals_str(value, contributions[j].name)) {
          tools->enabled[j] = 1;
          tools->order[tools->count++] = j;
        }
    }
  }
  yyjson_doc_free(doc);
  return PG_OK;
}
static pg_status default_prompt(buffer *prompt, const prompt_tools *tools) {
  buffer list = {0}, rules = {0};
  const int *on = tools->enabled;
  int ok = str(prompt, "You are an expert assistant operating inside PanGu, an agent harness. "
               "You help users by reading files, executing commands, editing code, and writing new files.");
  if ((on[BASH] || on[POWERSHELL]) && !on[GREP] && !on[FIND] && !on[LS])
    ok = ok && str(&rules, !on[POWERSHELL] ? "- Use bash for file operations like ls, rg, find\n" :
         on[BASH] ? "- Use bash or PowerShell for file operations like listing, searching, and finding files\n" :
                    "- Use PowerShell for file operations like listing, searching, and finding files\n");
  for (size_t i = 0; ok && i < tools->count; ++i) {
    size_t j = tools->order[i];
    ok = str(&list, i ? "\n- " : "- ") && str(&list, contributions[j].name) &&
         str(&list, ": ") && str(&list, contributions[j].snippet);
    if (contributions[j].rules) ok = ok && str(&rules, contributions[j].rules);
  }
  if (!tools->count) ok = ok && str(&list, "(none)");
  static const char docs[] =
      "PanGu documentation (read only when the user asks about PanGu itself, its SDK, extensions, skills, or TUI):\n"
      "- Main documentation: README.md in the PanGu source tree\n"
      "- Examples: examples/core/, examples/agent/, examples/services/ and examples/tui/ in the PanGu source tree\n"
      "- Follow related documentation links before implementing changes to PanGu.";
  ok = ok && str(&list, "\n\nIn addition to the tools above, you may have access to other custom tools depending on the project.") &&
       str(&rules, "- Be concise in your responses\n- Show file paths clearly when working with files") &&
       section(prompt, "tools", list.data, list.len) && section(prompt, "rules", rules.data, rules.len) &&
       section(prompt, "docs", docs, sizeof(docs)-1);
  free(list.data);
  free(rules.data);
  return ok ? PG_OK : PG_NOMEM;
}

static pg_status render_prompt(const pg_resource_snapshot *s, const prompt_tools *tools,
                               pangu_slice *out) {
  buffer prompt = {0};
  pg_status st = PG_OK;
  if (!s->custom_len) st = default_prompt(&prompt, tools);
  else if (!add(&prompt, s->custom, s->custom_len)) st = PG_NOMEM;
  if (!st && s->append_len && !section(&prompt, "addendum", s->append, s->append_len))
    st = PG_NOMEM;
  buffer contexts = {0};
  for (size_t i = 0; i < s->count && !st; ++i) {
    pg_resource *v = &s->items[i];
    if (v->kind != PG_RESOURCE_CONTEXT) continue;
    if ((!contexts.len && !str(&contexts, "Project-specific instructions and guidelines:")) ||
        !str(&contexts, "\n\n<project_instructions path=\"") || !xml(&contexts, v->path) ||
        !str(&contexts, "\">\n") || !add(&contexts, v->body.data, v->body.len) ||
        !str(&contexts, "\n</project_instructions>")) st = PG_NOMEM;
  }
  if (!st && contexts.len && !section(&prompt, "project_context", contexts.data, contexts.len))
    st = PG_NOMEM;
  free(contexts.data);
  buffer skills = {0};
  int read_tool = tools->enabled[READ], bash_tool = tools->enabled[BASH];
  size_t visible_skills = 0;
  for (size_t i = 0; i < s->count; ++i)
    if ((read_tool || bash_tool) && s->items[i].kind == PG_RESOURCE_SKILL &&
        !s->items[i].disable_model_invocation)
      ++visible_skills;
  if (visible_skills &&
      (!str(&skills, "The following skills provide specialized instructions for specific tasks.\n") ||
       !str(&skills, read_tool ? "Use the read tool to load a skill's file when the task matches its description.\n"
                               : "Use bash to load a skill's file when the task matches its description.\n") ||
       !str(&skills, "When a skill file references a relative "
           "path, resolve it against the skill directory (parent of SKILL.md / "
           "dirname of the path) and use that absolute path in tool "
           "commands.\n\n<available_skills>")))
    st = PG_NOMEM;
  for (size_t i = 0; i < s->count && !st; ++i) {
    pg_resource *v = &s->items[i];
    if ((read_tool || bash_tool) && v->kind == PG_RESOURCE_SKILL &&
        !v->disable_model_invocation) {
      if (!str(&skills, "\n  <skill>\n    <name>") || !xml(&skills, v->name) ||
          !str(&skills, "</name>\n    <description>") ||
          !xml(&skills, v->description) ||
          !str(&skills, "</description>\n    <location>") ||
          !xml(&skills, v->path) || !str(&skills, "</location>\n  </skill>"))
        st = PG_NOMEM;
    }
  }
  if (visible_skills && (!str(&skills, "\n</available_skills>") ||
                         !section(&prompt, "skills", skills.data, skills.len)))
    st = PG_NOMEM;
  free(skills.data);
  if (!st && !section(&prompt, "cwd", s->cwd, strlen(s->cwd)))
    st = PG_NOMEM;
  if (st) free(prompt.data);
  else *out = (pangu_slice){prompt.data, prompt.len};
  return st;
}

pg_status pg_resource_bind_tools(const pg_resource_snapshot *s, const pangu_tool *available,
                                 size_t count, int use_defaults, pg_resource_binding *out) {
  if (!out) return PG_INVALID;
  *out = (pg_resource_binding){0};
  if (!s || (count && !available) || count > SIZE_MAX / sizeof(*available)) return PG_INVALID;
  prompt_tools allowed = {0}, active = {0};
  pg_status st = use_defaults ? prompt_selection(s, &allowed) : PG_OK;
  if (st) return st;
  pangu_tool *tools = count ? malloc(count * sizeof(*tools)) : NULL;
  if (count && !tools) return PG_NOMEM;
  size_t used = 0;
  for (size_t i = 0; i < count; ++i) {
    pangu_slice name = available[i].name;
    if (!name.data || !name.len || memchr(name.data, 0, name.len)) {
      free(tools);
      return PG_INVALID;
    }
    size_t j = 0;
    while (j < BUILTINS && (strlen(contributions[j].name) != name.len ||
           memcmp(contributions[j].name, name.data, name.len))) ++j;
    if (j < BUILTINS) {
      if (use_defaults && !allowed.enabled[j]) continue;
      if (!active.enabled[j]) {
        active.enabled[j] = 1;
        active.order[active.count++] = j;
      }
    }
    tools[used++] = available[i];
  }
  st = render_prompt(s, &active, &out->prompt);
  if (st) { free(tools); return st; }
  out->tools = tools;
  out->count = used;
  return PG_OK;
}
void pg_resource_binding_release(pg_resource_binding *binding) {
  if (!binding) return;
  free((void *)binding->tools);
  free((void *)binding->prompt.data);
  *binding = (pg_resource_binding){0};
}

static pg_status build(resources *r, pg_resource_snapshot **out) {
  *out = NULL;
  pg_resource_snapshot *s = calloc(1, sizeof(*s));
  if (!s)
    return PG_NOMEM;
  atomic_init(&s->refs, 1);
  if (!str(&s->diagnostics, "[]")) {
    pg_resource_snapshot_release(s);
    return PG_NOMEM;
  }
  yyjson_doc *layers[3] = {0};
  pg_status st = settings(r, s, layers);
  if (!st)
    st = context(s, r->user, 0, NULL);
  char *shadow = NULL;
  if (!st)
    st = context_shadow(r->cwd, &shadow);
  if (!st)
    st = ancestors(s, r->cwd, shadow);
  free(shadow);
  if (!st) st = load_resources(r, s, layers);
  for (size_t i = 0; i < 3; ++i) yyjson_doc_free(layers[i]);
  prompt_tools tools = {0};
  if (!st) st = prompt_selection(s, &tools);
  if (!st) {
    s->cwd = copy(r->cwd, strlen(r->cwd));
    if (!s->cwd) st = PG_NOMEM;
    else for (char *p = s->cwd; *p; ++p) if (*p == '\\') *p = '/';
  }
  if (!st) {
    st = special(r, "SYSTEM.md", &s->custom, &s->custom_len);
    if (st == PG_NOT_FOUND) st = PG_OK;
  }
  if (!st) {
    st = special(r, "APPEND_SYSTEM.md", &s->append, &s->append_len);
    if (st == PG_NOT_FOUND) st = PG_OK;
  }
  pangu_slice prompt = {0};
  if (!st) st = render_prompt(s, &tools, &prompt);
  if (st) {
    pg_resource_snapshot_release(s);
    return st;
  }
  s->system = (char *)prompt.data;
  s->system_len = prompt.len;
  *out = s;
  return PG_OK;
}
static pg_status reload(void *ctx) {
  resources *r = ctx;
  pg_resource_snapshot *s;
  pg_status st = build(r, &s);
  if (st)
    return st;
  pg_resource_snapshot *old = r->current;
  r->current = s;
  pg_resource_snapshot_release(old);
  return PG_OK;
}
static pg_status snapshot(void *ctx, pg_resource_snapshot **out) {
  if (!out)
    return PG_INVALID;
  resources *r = ctx;
  *out = r->current;
  atomic_fetch_add(&r->current->refs, 1);
  return PG_OK;
}
static pg_status trust(void *ctx, int trusted) {
  resources *r = ctx;
  if (trusted != 0 && trusted != 1) return PG_INVALID;
  int old = r->trusted;
  r->trusted = trusted;
  pg_status st = reload(r);
  if (st)
    r->trusted = old;
  return st;
}
pg_status pg_store_write(const char *path, const char *data, size_t n) {
  char *name = copy(path, strlen(path));
  if (!name)
    return PG_NOMEM;
  uv_fs_t req;
  for (char *p = name + 1; *p; ++p)
    if (*p == '/') {
      *p = 0;
      int rc = uv_fs_mkdir(NULL, &req, name, 0700, NULL);
      uv_fs_req_cleanup(&req);
      *p = '/';
      if (rc < 0 && rc != UV_EEXIST) {
        free(name);
        return PG_FAILED;
      }
    }
  free(name);
  name = malloc(strlen(path) + 12);
  if (!name)
    return PG_NOMEM;
  sprintf(name, "%s.XXXXXX", path);
  int fd = uv_fs_mkstemp(NULL, &req, name, NULL);
  if (fd >= 0)
    strcpy(name, req.path);
  uv_fs_req_cleanup(&req);
  if (fd < 0) {
    free(name);
    return PG_FAILED;
  }
  pg_status st = PG_OK;
  for (size_t off = 0; off < n;) {
    size_t amount = n - off;
    if (amount > 65536)
      amount = 65536;
    uv_buf_t b = uv_buf_init((char *)data + off, (unsigned)amount);
    int rc = uv_fs_write(NULL, &req, fd, &b, 1, -1, NULL);
    uv_fs_req_cleanup(&req);
    if (rc <= 0) {
      st = PG_FAILED;
      break;
    }
    off += (size_t)rc;
  }
  if (!st) {
    int rc = uv_fs_fsync(NULL, &req, fd, NULL);
    uv_fs_req_cleanup(&req);
    if (rc)
      st = PG_FAILED;
  }
  int rc = uv_fs_close(NULL, &req, fd, NULL);
  uv_fs_req_cleanup(&req);
  if (rc)
    st = PG_FAILED;
  if (!st) {
    rc = uv_fs_rename(NULL, &req, name, path, NULL);
    uv_fs_req_cleanup(&req);
    if (rc)
      st = PG_FAILED;
  }
  if (st) {
    uv_fs_unlink(NULL, &req, name, NULL);
    uv_fs_req_cleanup(&req);
  }
  free(name);
  return st;
}
static pg_status patch_unlocked(void *ctx, int project, pangu_slice input) {
  resources *r = ctx;
  if (project && !r->trusted)
    return PG_CLOSED;
  yyjson_doc *doc = yyjson_read(input.data, input.len, 0);
  if (!doc || !yyjson_is_obj(yyjson_doc_get_root(doc))) {
    yyjson_doc_free(doc);
    return PG_INVALID;
  }
  char *path = join(project ? r->project : r->user, "settings.json");
  yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
  if (!path || !d) {
    free(path);
    yyjson_doc_free(doc);
    yyjson_mut_doc_free(d);
    return PG_NOMEM;
  }
  yyjson_mut_val *root = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, root);
  pg_status st = root ? layer(d, root, path, NULL) : PG_NOMEM;
  if (!st && !merge(d, root, yyjson_doc_get_root(doc)))
    st = PG_NOMEM;
  size_t n = 0;
  char *data =
      st ? NULL : yyjson_mut_write(d, YYJSON_WRITE_PRETTY_TWO_SPACES, &n);
  if (!st)
    st = data ? pg_store_write(path, data, n) : PG_NOMEM;
  free(path);
  free(data);
  yyjson_mut_doc_free(d);
  yyjson_doc_free(doc);
  return st ? st : reload(r);
}
/* trust-manager.ts: trust.json is a strict, separate store. Validate every
 * decision before either lookup or read/modify/write, including unrelated keys. */
static pg_status read_trust(const char *path, yyjson_mut_doc **out) {
  *out = NULL;
  char *data;
  size_t n;
  pg_status st = pg_store_read(path, &data, &n);
  if (st == PG_NOT_FOUND) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = d ? yyjson_mut_obj(d) : NULL;
    if (!root) { yyjson_mut_doc_free(d); return PG_NOMEM; }
    yyjson_mut_doc_set_root(d, root);
    *out = d;
    return PG_OK;
  }
  if (st) return st;
  yyjson_doc *doc = yyjson_read(data, n, 0);
  free(data);
  yyjson_val *root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) st = PG_INVALID;
  size_t i, count;
  yyjson_val *key, *value;
  yyjson_obj_foreach(root, i, count, key, value) {
    if ((!yyjson_is_bool(value) && !yyjson_is_null(value)) ||
        memchr(yyjson_get_str(key), 0, yyjson_get_len(key))) {
      st = PG_INVALID;
      break;
    }
  }
  if (!st && !(*out = yyjson_doc_mut_copy(doc, NULL))) st = PG_NOMEM;
  yyjson_doc_free(doc);
  return st;
}

static pg_status trust_decision(resources *r, yyjson_mut_val *root, int *out) {
  *out = 0;
  char *candidate = copy(r->cwd, strlen(r->cwd));
  if (!candidate) return PG_NOMEM;
  do {
    yyjson_mut_val *value = yyjson_mut_obj_get(root, candidate);
    if (yyjson_mut_is_bool(value)) {
      *out = yyjson_mut_get_bool(value);
      free(candidate);
      return PG_OK;
    }
  } while (parent_path(candidate));
  free(candidate);
  if (!r->allow_default_trust) return PG_OK;
  /* Never consult project settings to authorize the project itself. */
  char *path = join(r->user, "settings.json");
  yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
  yyjson_mut_val *settings = d ? yyjson_mut_obj(d) : NULL;
  pg_status st = settings && path ? layer(d, settings, path, NULL) : PG_NOMEM;
  if (!st) *out = yyjson_mut_equals_str(yyjson_mut_obj_get(settings, "defaultProjectTrust"), "always");
  free(path);
  yyjson_mut_doc_free(d);
  return st;
}
static pg_status remember_unlocked(void *ctx, int trusted) {
  resources *r = ctx;
  char *path = join(r->user, "trust.json");
  if (!path) return PG_NOMEM;
  yyjson_mut_doc *d = NULL;
  pg_status st = read_trust(path, &d);
  if (!st) {
    yyjson_mut_val *root = yyjson_mut_doc_get_root(d);
    yyjson_mut_obj_remove_key(root, r->cwd);
    if (trusted == -1) st = trust_decision(r, root, &trusted);
    else if (!yyjson_mut_obj_add_bool(d, root, r->cwd, trusted)) st = PG_NOMEM;
  }
  if (!st) {
    size_t n = 0;
    char *data = yyjson_mut_write(d, YYJSON_WRITE_PRETTY_TWO_SPACES, &n);
    st = data ? pg_store_write(path, data, n) : PG_NOMEM;
    free(data);
  }
  free(path);
  yyjson_mut_doc_free(d);
  return st ? st : trust(r, trusted);
}
static int valid_name(pangu_slice name) {
  return name.data && name.len && !memchr(name.data, 0, name.len);
}
static pg_status auth_read(resources *r, yyjson_doc **out) {
  *out = NULL;
  char *path = join(r->user, "auth.json");
  if (!path)
    return PG_NOMEM;
  char *data;
  size_t n;
  pg_status st = pg_store_read(path, &data, &n);
  free(path);
  if (st)
    return st;
  *out = yyjson_read(data, n, 0);
  free(data);
  if (!*out || !yyjson_is_obj(yyjson_doc_get_root(*out))) {
    yyjson_doc_free(*out);
    *out = NULL;
    return PG_INVALID;
  }
  return PG_OK;
}
static pg_status environment_value(yyjson_val *local, const char *name,
                                   char **out, size_t *length) {
  *out = NULL;
  *length = 0;
  yyjson_val *v = yyjson_obj_get(local, name);
  if (yyjson_is_str(v) && yyjson_get_len(v)) {
    *length = yyjson_get_len(v);
    *out = copy(yyjson_get_str(v), *length);
    return *out ? PG_OK : PG_NOMEM;
  }
  char initial[1];
  size_t n = sizeof(initial);
  int rc = uv_os_getenv(name, initial, &n);
  if (rc == UV_ENOENT)
    return PG_NOT_FOUND;
  if (!rc) {
    *out = copy(initial, n);
    *length = n;
    return *out ? PG_OK : PG_NOMEM;
  }
  if (rc != UV_ENOBUFS)
    return PG_FAILED;
  char *text = malloc(n);
  if (!text)
    return PG_NOMEM;
  rc = uv_os_getenv(name, text, &n);
  if (rc) {
    free(text);
    return PG_FAILED;
  }
  *out = text;
  *length = n;
  return n ? PG_OK : PG_NOT_FOUND;
}
static pg_status resolve_key(const char *value, size_t n, yyjson_val *local,
                             char **out, size_t *length) {
  buffer b = {0};
  pg_status st = PG_OK;
  for (size_t i = 0; i < n && !st;) {
    if (value[i] != '$') {
      if (!add(&b, value + i++, 1))
        st = PG_NOMEM;
      continue;
    }
    ++i;
    if (i < n && (value[i] == '$' || value[i] == '!')) {
      if (!add(&b, value + i++, 1))
        st = PG_NOMEM;
      continue;
    }
    int brace = i < n && value[i] == '{';
    size_t begin = i + brace, end = begin;
    if (end < n && (isalpha((unsigned char)value[end]) || value[end] == '_')) {
      ++end;
      while (end < n &&
             (isalnum((unsigned char)value[end]) || value[end] == '_'))
        ++end;
    }
    if (end == begin || (brace && (end == n || value[end] != '}'))) {
      if (!str(&b, "$"))
        st = PG_NOMEM;
      continue;
    }
    char *name = copy(value + begin, end - begin);
    if (!name) {
      st = PG_NOMEM;
      break;
    }
    char *text = NULL;
    size_t len = 0;
    st = environment_value(local, name, &text, &len);
    free(name);
    if (!st && !add(&b, text, len))
      st = PG_NOMEM;
    free(text);
    i = end + brace;
  }
  if (st) {
    free(b.data);
    return st;
  }
  if (!b.data)
    b.data = copy("", 0);
  if (!b.data)
    return PG_NOMEM;
  *out = b.data;
  *length = b.len;
  return PG_OK;
}

typedef struct {
  pangu_core *owner;
  pg_lease *lease;
  pangu_status status;
  const pg_device_login_request *login;
  int classifier;
  pg_auth_source *probe;
} auth_wait;
static int interrupted(auth_wait *wait) {
  if (wait && wait->login) {
    if (!wait->status && wait->login->poll) wait->status=wait->login->poll(wait->login->ctx);
    return wait->status!=PANGU_OK;
  }
  if (!wait || !wait->owner) return 0;
  if (wait->lease && !pangu_core_is_cancelled(wait->owner)) {
    const pg_oauth_service *api = pg_lease_table(wait->lease);
    if (api->poll) wait->status = api->poll(pg_lease_context(wait->lease),wait->owner);
  }
  if (pangu_core_is_cancelled(wait->owner)) wait->status = PANGU_CANCELLED;
  return wait->status != PANGU_OK;
}
static pg_status store_lock_wait(const char *, char **, unsigned, auth_wait *);
static void secret_free(char *data, size_t n) {
  if (!data) return;
  volatile char *p = data;
  while (n--) *p++ = 0;
  free(data);
}
static int usable(const char *data, size_t len) {
  return data && len && !memchr(data,0,len) && !memchr(data,'\r',len) && !memchr(data,'\n',len);
}
static pg_status save_rotation(const char *path, yyjson_doc *doc, pangu_slice provider,
                               const pg_oauth_result *tokens, yyjson_mut_doc *models,int login,const char *issued) {
  yyjson_mut_doc *next = doc ? yyjson_doc_mut_copy(doc,NULL) : yyjson_mut_doc_new(NULL);
  if (!next) return PG_NOMEM;
  if (!doc) yyjson_mut_doc_set_root(next,yyjson_mut_obj(next));
  yyjson_mut_val *entry = yyjson_mut_obj_getn(yyjson_mut_doc_get_root(next),provider.data,provider.len);
  if (login) {
    entry=yyjson_mut_obj(next);
    if (!entry || !yyjson_mut_obj_add_str(next,entry,"type","oauth") ||
        !yyjson_mut_obj_put(yyjson_mut_doc_get_root(next),yyjson_mut_strn(next,provider.data,provider.len),entry)) {
      yyjson_mut_doc_free(next); return PG_NOMEM;
    }
  }
  yyjson_mut_val *access = yyjson_mut_strn(next,tokens->access,tokens->access_len);
  yyjson_mut_val *refresh = yyjson_mut_strn(next,tokens->refresh,tokens->refresh_len);
  yyjson_mut_val *expires = yyjson_mut_uint(next,tokens->expires);
  int ok = entry && access && refresh && expires &&
      yyjson_mut_obj_put(entry,yyjson_mut_str(next,"access"),access) &&
      yyjson_mut_obj_put(entry,yyjson_mut_str(next,"refresh"),refresh) &&
      yyjson_mut_obj_put(entry,yyjson_mut_str(next,"expires"),expires);
  if (ok && provider.len==12 && !memcmp(provider.data,"openai-codex",12)) {
    pangu_slice account;
    yyjson_doc *claim=pg_codex_claim((pangu_slice){tokens->access,tokens->access_len},&account);
    if (!claim) { yyjson_mut_doc_free(next); return PG_INVALID; }
    yyjson_mut_val *id=yyjson_mut_strncpy(next,account.data,account.len);
    ok=id && yyjson_mut_obj_put(entry,yyjson_mut_str(next,"accountId"),id);
    yyjson_doc_free(claim);
  }
  if (ok && issued) {
    const char *field=provider.len==14 && !memcmp(provider.data,"github-copilot",14)
        ? "enterpriseUrl" : "clientId";
    ok=yyjson_mut_obj_add_str(next,entry,field,issued);
  }
  if (ok && models) {
    yyjson_mut_val *ids=yyjson_mut_val_mut_copy(next,yyjson_mut_doc_get_root(models));
    ok=ids && yyjson_mut_obj_put(entry,yyjson_mut_str(next,"availableModelIds"),ids);
  }
  if (ok && tokens->scopes_len) {
    yyjson_mut_val *scopes = yyjson_mut_arr(next);
    ok = scopes && yyjson_mut_obj_put(entry,yyjson_mut_str(next,"scopes"),scopes);
    for (size_t i = 0; ok && i < tokens->scopes_len;) {
      size_t end = i;
      while (end < tokens->scopes_len && tokens->scopes[end] != ' ' && tokens->scopes[end] != '\t') end++;
      if (end > i) ok = yyjson_mut_arr_add_strn(next,scopes,tokens->scopes+i,end-i);
      i = end+1;
    }
  }
  size_t len = 0;
  char *raw = ok ? yyjson_mut_write(next,0,&len) : NULL;
  yyjson_mut_doc_free(next);
  if (!raw) return PG_NOMEM;
  pg_status st = pg_store_write(path,raw,len);
  secret_free(raw,len);
  return st;
}
static pangu_status commit_login(void *ctx,const pg_device_login_request *q,
                                 const pg_oauth_result *tokens,yyjson_mut_doc *models,const char *issued) {
  resources *r=ctx;
  char *path=join(r->user,"auth.json"),*lock=NULL;
  if (!path) return PANGU_NOMEM;
  auth_wait wait={.login=q};
  pg_status st=store_lock_wait(path,&lock,200,&wait);
  yyjson_doc *doc=NULL;
  if (!st) {
    st=auth_read(r,&doc);
    if (st==PG_NOT_FOUND) st=PG_OK;
    if (!st && !interrupted(&wait)) st=save_rotation(path,doc,q->provider,tokens,models,1,issued);
  }
  yyjson_doc_free(doc);
  pg_store_unlock(lock);
  free(path);
  return wait.status ? wait.status : st==PG_NOMEM ? PANGU_NOMEM : st ? PANGU_MODEL_ERROR : PANGU_OK;
}
/* Pi auth/resolve.ts: check once optimistically, then reread while locked.
 * Never use a second credential source after a failed refresh. */
static pg_status oauth_key(resources *r, pangu_slice provider, yyjson_doc *doc,
                           const char *locked_path, char **out, size_t *length, auth_wait *wait) {
  yyjson_val *entry = yyjson_obj_getn(yyjson_doc_get_root(doc),provider.data,provider.len);
  if (!entry || !yyjson_equals_str(yyjson_obj_get(entry,"type"),"oauth")) return PG_FAILED;
  yyjson_val *access = yyjson_obj_get(entry,"access"), *refresh = yyjson_obj_get(entry,"refresh");
  yyjson_val *expires = yyjson_obj_get(entry,"expires");
  if (!usable(yyjson_get_str(access),yyjson_get_len(access)) || !yyjson_is_uint(expires) ||
      !yyjson_is_str(refresh)) return PG_INVALID;
  uv_timeval64_t now;
  if (uv_gettimeofday(&now)) return PG_FAILED;
  if ((uint64_t)now.tv_sec*1000 + now.tv_usec/1000 + 300000 < yyjson_get_uint(expires) ||
      (provider.len == 10 && !memcmp(provider.data,"openrouter",10))) {
    *out = copy(yyjson_get_str(access),yyjson_get_len(access));
    if (!*out) return PG_NOMEM;
    *length = yyjson_get_len(access);
    return PG_OK;
  }
  if (!usable(yyjson_get_str(refresh),yyjson_get_len(refresh))) return PG_INVALID;
  if (!locked_path) {
    char *path = join(r->user,"auth.json"), *lock = NULL;
    if (!path) return PG_NOMEM;
    pg_status st = pg_service_acquire(r->scope,PG_NAME(PG_OAUTH_SERVICE),1,&wait->lease);
    if (st == PG_NOT_FOUND) st = PG_ABI;
    if (!st) st = store_lock_wait(path,&lock,1700,wait);
    if (!st) {
      yyjson_doc *current = NULL;
      st = auth_read(r,&current);
      if (!st) st = oauth_key(r,provider,current,path,out,length,wait);
      yyjson_doc_free(current);
      pg_store_unlock(lock);
    }
    if (wait->lease) pg_lease_release(wait->lease);
    wait->lease = NULL;
    free(path);
    return st == PG_NOT_FOUND ? PG_FAILED : st;
  }
  if (pangu_core_is_cancelled(wait->owner)) {
    wait->status = PANGU_CANCELLED;
    return PG_FAILED;
  }
  pg_lease *lease = wait->lease;
  pg_status st;
  const pg_oauth_service *service = pg_lease_table(lease);
  pg_oauth_result result = {0};
  pangu_slice old = {yyjson_get_str(refresh),yyjson_get_len(refresh)};
  yyjson_val *issued = yyjson_obj_get(entry,"clientId");
  pangu_slice client = {yyjson_get_str(issued),yyjson_get_len(issued)};
  yyjson_mut_doc *models=NULL;
  if (provider.len==14 && !memcmp(provider.data,"github-copilot",14)) {
    pg_lease *extra=NULL;
    st=pg_service_acquire(r->scope,PG_NAME(PG_COPILOT_REFRESH),1,&extra);
    if (!st) {
      const pg_copilot_refresh *api=pg_lease_table(extra);
      yyjson_val *v=yyjson_obj_get(entry,"enterpriseUrl");
      pangu_slice domain={0};
      if (yyjson_is_str(v)) domain=(pangu_slice){yyjson_get_str(v),yyjson_get_len(v)};
      if (api->base!=service || pg_lease_context(extra)!=pg_lease_context(lease)) st=PG_ABI;
      else st=api->refresh(pg_lease_context(extra),old,domain,&result,&models);
      pg_lease_release(extra);
    }
  } else st = service->refresh(pg_lease_context(lease),provider,old,client,&result);
  if (!st && (!usable(result.access,result.access_len) || !usable(result.refresh,result.refresh_len) ||
              (!result.scopes && result.scopes_len) || !result.expires)) st = PG_INVALID;
  if (!st) st = save_rotation(locked_path,doc,provider,&result,models,0,NULL);
  yyjson_mut_doc_free(models);
  if (!st) {
    *out = result.access;
    *length = result.access_len;
  } else secret_free(result.access,result.access_len);
  secret_free(result.refresh,result.refresh_len);
  secret_free(result.scopes,result.scopes_len);
  return st == PG_NOT_FOUND ? PG_FAILED : st;
}
static pg_status bedrock_store(void *ctx,yyjson_doc **out) {
  yyjson_doc *d=NULL;
  *out=NULL;
  pg_status st=auth_read(ctx,&d);
  if (st) return st;
  yyjson_val *entry=yyjson_obj_get(yyjson_doc_get_root(d),"amazon-bedrock");
  yyjson_val *env=yyjson_obj_get(entry,"env");
  if (!yyjson_equals_str(yyjson_obj_get(entry,"type"),"api_key") || !env) {
    yyjson_doc_free(d);
    return PG_NOT_FOUND;
  }
  yyjson_mut_doc *copy=yyjson_mut_doc_new(NULL);
  yyjson_mut_val *obj=yyjson_mut_obj(copy);
  if (!obj) st=PG_NOMEM;
  else if (!yyjson_is_obj(env)) st=PG_INVALID;
  else yyjson_mut_doc_set_root(copy,obj);
  const char *names[]={"AWS_PROFILE","AWS_CONFIG_FILE","AWS_SHARED_CREDENTIALS_FILE",
                       "AWS_REGION","AWS_DEFAULT_REGION"};
  for (size_t i=0; !st && i<sizeof(names)/sizeof(*names); ++i) {
    yyjson_val *v=yyjson_obj_get(env,names[i]);
    if (!v) continue;
    const char *s=yyjson_get_str(v);
    if (!s || strlen(s)!=yyjson_get_len(v) || strpbrk(s,"\r\n")) st=PG_INVALID;
    else if (*s && !yyjson_mut_obj_add_str(copy,obj,names[i],s)) st=PG_NOMEM;
  }
  if (!st && !(*out=yyjson_mut_doc_imut_copy(copy,NULL))) st=PG_NOMEM;
  yyjson_mut_doc_free(copy);
  yyjson_doc_free(d);
  return st;
}
static pg_status read_key(void *ctx, pangu_slice provider, char **out,
                          size_t *length, auth_wait *wait) {
  if (!out || !length || !valid_name(provider))
    return PG_INVALID;
  *out = NULL;
  *length = 0;
  resources *r = ctx;
  yyjson_doc *d;
  pg_status st = auth_read(r, &d);
  if (st != PG_OK && st != PG_NOT_FOUND)
    return st;
  if (d) {
    yyjson_val *entry =
        yyjson_obj_getn(yyjson_doc_get_root(d), provider.data, provider.len);
    if (entry) {
      if (yyjson_equals_str(yyjson_obj_get(entry,"type"),"oauth")) {
        if (wait->probe) {
          *wait->probe=PG_AUTH_OAUTH;
          yyjson_doc_free(d);
          return PG_OK;
        }
        pg_status result = wait->classifier ? PG_CLOSED : oauth_key(r,provider,d,NULL,out,length,wait);
        yyjson_doc_free(d);
        return result;
      }
      const char *type = yyjson_get_str(yyjson_obj_get(entry, "type"));
      yyjson_val *key = yyjson_obj_get(entry, "key");
      if (type && !strcmp(type,"api_key") && !key && provider.len==14 &&
          !memcmp(provider.data,"amazon-bedrock",14)) {
        yyjson_doc_free(d);
        return environment_value(NULL,"AWS_BEARER_TOKEN_BEDROCK",out,length);
      }
      if (type && !strcmp(type,"api_key") && !key && provider.len==13 &&
          !memcmp(provider.data,"google-vertex",13)) {
        yyjson_doc_free(d);
        return environment_value(NULL,"GOOGLE_CLOUD_API_KEY",out,length);
      }
      if (!type || strcmp(type, "api_key") || !yyjson_is_str(key)) {
        yyjson_doc_free(d);
        return PG_ABI;
      }
      const char *value = yyjson_get_str(key);
      size_t n = yyjson_get_len(key);
      if (memchr(value, 0, n) || (n && value[0] == '!')) {
        yyjson_doc_free(d);
        return PG_INVALID;
      }
      pg_status result =
          resolve_key(value, n, yyjson_obj_get(entry, "env"), out, length);
      if (!result && *length && wait->probe) *wait->probe=PG_AUTH_STORED;
      yyjson_doc_free(d);
      return result;
    }
    yyjson_doc_free(d);
  }
  if (provider.len==9 && !memcmp(provider.data,"anthropic",9)) {
    /* The request adapter owns header-only auth. Never pass that bearer
     * through the API-key sink or let a lower priority key mask it. */
    const char *bearer=getenv("ANTHROPIC_AUTH_TOKEN");
    if (wait->owner && bearer && *bearer) return PG_NOT_FOUND;
    const char *oauth=getenv("ANTHROPIC_OAUTH_TOKEN");
    if (oauth && *oauth) return environment_value(NULL,"ANTHROPIC_OAUTH_TOKEN",out,length);
  }
  /* Use the same factory names as the catalog, including classifier-only
   * providers, without linking model transports into the resource plugin. */
#define ENV_KEY(id, name) \
  if (provider.len==sizeof(id)-1 && !memcmp(provider.data,id,sizeof(id)-1)) \
    return environment_value(NULL,name,out,length);
#include "builtin-credentials.inc"
#undef ENV_KEY
  if (provider.len > 128)
    return PG_INVALID;
  char env[144];
  for (size_t i = 0; i < provider.len; ++i) {
    unsigned char c = (unsigned char)provider.data[i];
    env[i] = isalnum(c) ? (char)toupper(c) : '_';
  }
  memcpy(env + provider.len, "_API_KEY", 9);
  size_t n = 1;
  char initial[1];
  int rc = uv_os_getenv(env, initial, &n);
  if (!rc) {
    *out = copy(initial, n);
    *length = n;
    return *out ? PG_OK : PG_NOMEM;
  }
  if (rc == UV_ENOENT)
    return PG_NOT_FOUND;
  if (rc != UV_ENOBUFS)
    return PG_FAILED;
  *out = malloc(n);
  if (!*out)
    return PG_NOMEM;
  rc = uv_os_getenv(env, *out, &n);
  if (rc) {
    free(*out);
    *out = NULL;
    return PG_FAILED;
  }
  *length = n;
  return PG_OK;
}
/* Pi cloudflare-auth.ts: merge each ID independently. Recheck the key
 * against the same file snapshot as the IDs, including $ENV expansion. */
static pg_status stored_id(yyjson_val *env, const char *name, char **out) {
  yyjson_val *v=yyjson_obj_get(env,name);
  if (v && (!yyjson_is_str(v) || !yyjson_get_len(v) ||
            memchr(yyjson_get_str(v),0,yyjson_get_len(v)))) return PG_INVALID;
  size_t len=0;
  return environment_value(env,name,out,&len);
}
static pg_status cloudflare_ids(void *ctx, pangu_slice provider, pangu_slice key,
                                char **account, char **gateway) {
  if (!account || !gateway || account==gateway) return PG_INVALID;
  *account=*gateway=NULL;
  if (provider.len!=21 || !provider.data || !key.len || !key.data) return PG_INVALID;
  int aig=!memcmp(provider.data,"cloudflare-ai-gateway",21);
  if (!aig && memcmp(provider.data,"cloudflare-workers-ai",21)) return PG_INVALID;
  yyjson_doc *doc=NULL;
  pg_status st=auth_read(ctx,&doc);
  if (st && st!=PG_NOT_FOUND) return st;
  yyjson_val *entry=yyjson_obj_getn(yyjson_doc_get_root(doc),provider.data,provider.len);
  yyjson_val *env=yyjson_obj_get(entry,"env");
  if (entry) {
    yyjson_val *v=yyjson_obj_get(entry,"key");
    if (!yyjson_equals_str(yyjson_obj_get(entry,"type"),"api_key") ||
        !yyjson_is_str(v) || !yyjson_get_len(v) || *yyjson_get_str(v)=='!' ||
        memchr(yyjson_get_str(v),0,yyjson_get_len(v)) || (env && !yyjson_is_obj(env))) {
      yyjson_doc_free(doc);
      return PG_INVALID;
    }
    char *secret=NULL;
    size_t n=0;
    st=resolve_key(yyjson_get_str(v),yyjson_get_len(v),env,&secret,&n);
    if (!st && (n!=key.len || memcmp(secret,key.data,n))) st=PG_INVALID;
    secret_free(secret,n);
    if (st) { yyjson_doc_free(doc); return st; }
  }
  st=stored_id(env,"CLOUDFLARE_ACCOUNT_ID",account);
  if (!st && aig) st=stored_id(env,"CLOUDFLARE_GATEWAY_ID",gateway);
  yyjson_doc_free(doc);
  if (st) {
    free(*account);
    free(*gateway);
    *account=*gateway=NULL;
  }
  return st;
}
/* User-only provider snapshots. Never persist authorization headers. */
static char *radius_path(resources *r,pangu_slice id) {
  if (!id.data || !id.len || id.len>96) return NULL;
  char name[128];
  for (size_t i=0;i<id.len;++i)
    if (!((id.data[i]>='a' && id.data[i]<='z') || (id.data[i]>='0' && id.data[i]<='9') || id.data[i]=='-'))
      return NULL;
  snprintf(name,sizeof(name),"models-%.*s.json",(int)id.len,id.data);
  return join(r->user,name);
}
static pg_status radius_read(void *ctx,pangu_slice id,yyjson_doc **out,int *legacy) {
  *legacy=0;
  *out=NULL;
  char *path=radius_path(ctx,id),*raw=NULL;
  if (!path) return PG_NOMEM;
  size_t len=0;
  pg_status st=pg_store_read(path,&raw,&len);
  free(path);
  if (!st) {
    *out=yyjson_read(raw,len,0);
    free(raw);
    return *out ? PG_OK : PG_INVALID;
  }
  if (st!=PG_NOT_FOUND) return st;
  yyjson_doc *doc=NULL;
  st=auth_read(ctx,&doc);
  if (st) return st;
  yyjson_val *entry=yyjson_obj_getn(yyjson_doc_get_root(doc),id.data,id.len);
  yyjson_val *config=yyjson_obj_get(entry,"gatewayConfig");
  st=PG_NOT_FOUND;
  if (yyjson_equals_str(yyjson_obj_get(entry,"type"),"oauth") &&
      yyjson_arr_size(yyjson_obj_get(config,"models"))) {
    raw=yyjson_val_write(config,0,&len);
    *out=raw ? yyjson_read(raw,len,0) : NULL;
    free(raw);
    *legacy=1;
    st=*out ? PG_OK : PG_NOMEM;
  }
  yyjson_doc_free(doc);
  return st;
}
static pg_status radius_write(void *ctx,pangu_slice id,pangu_slice data,uint64_t started) {
  char *path=radius_path(ctx,id),*lock=NULL;
  if (!path) return PG_NOMEM;
  pg_status st=pg_store_lock(path,&lock);
  /* Hosts serialize installation locally. A second process can still finish a
   * newer refresh during our HTTP request. Compare under the file lock. */
  if (!st) {
    char *raw=NULL;
    size_t len=0;
    pg_status read=pg_store_read(path,&raw,&len);
    if (!read) {
      yyjson_doc *doc=yyjson_read(raw,len,0);
      yyjson_val *stamp=yyjson_obj_get(yyjson_doc_get_root(doc),"startedAtUs");
      if (yyjson_get_uint(stamp)>started) st=PG_CLOSED;
      yyjson_doc_free(doc);
      free(raw);
    } else if (read!=PG_NOT_FOUND) st=read;
  }
  if (!st) st=pg_store_write(path,data.data,data.len);
  pg_store_unlock(lock);
  free(path);
  return st;
}
/* Return only routing metadata, never expose the credential store. */
static pg_status copilot_account(void *ctx,pangu_slice active,yyjson_doc **out) {
  *out=NULL;
  yyjson_doc *doc=NULL;
  pg_status st=auth_read(ctx,&doc);
  if (st) return st;
  yyjson_val *entry=yyjson_obj_get(yyjson_doc_get_root(doc),"github-copilot");
  if (!yyjson_equals_str(yyjson_obj_get(entry,"type"),"oauth")) {
    yyjson_doc_free(doc);
    return PG_NOT_FOUND;
  }
  if (active.len && !yyjson_equals_strn(yyjson_obj_get(entry,"access"),active.data,active.len)) {
    yyjson_doc_free(doc);
    return PG_INVALID;
  }
  yyjson_mut_doc *copy=yyjson_mut_doc_new(NULL);
  if (!copy) { yyjson_doc_free(doc); return PG_NOMEM; }
  yyjson_mut_val *data=yyjson_mut_obj(copy);
  if (data) yyjson_mut_doc_set_root(copy,data);
  const char *keys[]={"availableModelIds","enterpriseUrl"};
  int ok=data!=NULL;
  for (size_t i=0; ok && i<2; ++i) {
    yyjson_val *v=yyjson_obj_get(entry,keys[i]);
    if (v) ok=yyjson_mut_obj_add_val(copy,data,keys[i],yyjson_val_mut_copy(copy,v));
  }
  if (ok) *out=yyjson_mut_doc_imut_copy(copy,NULL);
  yyjson_mut_doc_free(copy);
  yyjson_doc_free(doc);
  return *out ? PG_OK : PG_NOMEM;
}
static pg_status vertex_adc(void *ctx,yyjson_doc **out,char **project,char **location) {
  resources *r=ctx;
  if (out) *out=NULL;
  yyjson_doc *auth=NULL;
  pg_status st=auth_read(r,&auth);
  if (st && st!=PG_NOT_FOUND) return st;
  yyjson_val *entry=yyjson_obj_get(yyjson_doc_get_root(auth),"google-vertex");
  yyjson_val *env=yyjson_obj_get(entry,"env");
  char *filename=NULL,*path=NULL,*raw=NULL;
  size_t len=0;
  st=stored_id(env,"GOOGLE_CLOUD_PROJECT",project);
  if (st==PG_NOT_FOUND) st=stored_id(NULL,"GCLOUD_PROJECT",project);
  if (st==PG_NOT_FOUND) st=PG_OK;
  if (!st) st=stored_id(env,"GOOGLE_CLOUD_LOCATION",location);
  if (st==PG_NOT_FOUND) st=PG_OK;
  if (!st) st=stored_id(env,"GOOGLE_APPLICATION_CREDENTIALS",&filename);
  if (st==PG_NOT_FOUND) st=stored_id(NULL,"google_application_credentials",&filename);
  if (st==PG_NOT_FOUND) {
#ifdef _WIN32
    const char *appdata=getenv("APPDATA");
    if (!appdata || !*appdata) { st=out ? PG_OK : PG_NOT_FOUND; goto done; }
    path=join(appdata,"gcloud/application_default_credentials.json");
#else
    path=resource_path(r->user,"~/.config/gcloud/application_default_credentials.json");
#endif
  } else if (!st) {
    path=resource_path(r->user,filename);
  } else goto done;
  if (!path) { st=PG_NOMEM; goto done; }
  if (!out) {
    st=regular_file(path) ? PG_OK : PG_NOT_FOUND;
    goto done;
  }
  /* A missing default ADC is the only case in which the caller can try
   * Compute. A missing explicit path, broken symlink or unreadable file
   * must not silently select a different identity. Probe never reads it. */
  uv_fs_t req;
  int rc=uv_fs_lstat(NULL,&req,path,NULL);
  uv_fs_req_cleanup(&req);
  if (rc==UV_ENOENT && !filename) { st=PG_OK; goto done; }
  if (rc) { st=PG_INVALID; goto done; }
  rc=uv_fs_stat(NULL,&req,path,NULL);
  int valid=!rc && (req.statbuf.st_mode&S_IFMT)==S_IFREG && req.statbuf.st_size<=1048576;
  uv_fs_req_cleanup(&req);
  if (!valid) { st=PG_INVALID; goto done; }
  st=pg_store_read(path,&raw,&len);
  if (!st) {
    *out=yyjson_read(raw,len,0);
    if (!*out) st=PG_INVALID;
  }
done:
  secret_free(raw,len);
  free(path); free(filename);
  yyjson_doc_free(auth);
  return st;
}
/* Pi Models.checkAuth: OAuth presence never enters oauth_key. ADC checks
 * only path metadata; access tokens and assertion files are never read. */
static pg_status probe_credentials(void *ctx,pangu_slice provider,pg_auth_source *source) {
  if (!source || !valid_name(provider)) return PG_INVALID;
  *source=PG_AUTH_NONE;
  auth_wait wait={.probe=source};
  char *key=NULL;
  size_t n=0;
  pg_status st=read_key(ctx,provider,&key,&n,&wait);
  if (!st && n && *source==PG_AUTH_NONE) *source=PG_AUTH_ENVIRONMENT;
  if (!st && n && provider.len==21 && (!memcmp(provider.data,"cloudflare-workers-ai",21) ||
                                        !memcmp(provider.data,"cloudflare-ai-gateway",21))) {
    char *account=NULL,*gateway=NULL;
    st=cloudflare_ids(ctx,provider,(pangu_slice){key,n},&account,&gateway);
    if (st==PG_NOT_FOUND) *source=PG_AUTH_NONE;
    free(account);
    free(gateway);
  }
  secret_free(key,n);
  if (st && st!=PG_NOT_FOUND) return st;
  if (*source==PG_AUTH_NONE && provider.len==13 && !memcmp(provider.data,"google-vertex",13)) {
    char *project=NULL,*location=NULL;
    st=vertex_adc(ctx,NULL,&project,&location);
    if (!st && project && location) *source=PG_AUTH_AMBIENT;
    free(project);
    free(location);
    if (st && st!=PG_NOT_FOUND) return st;
  }
  return PG_OK;
}
static pg_status classifier_openai(void *ctx,char **out,size_t *length) {
  if (out && length) {
    auth_wait wait={.classifier=1};
    return read_key(ctx,(pangu_slice){"openai",6},out,length,&wait);
  }
  yyjson_doc *doc=NULL;
  pg_status st=auth_read(ctx,&doc);
  if (st) return st;
  yyjson_val *entry=yyjson_obj_get(yyjson_doc_get_root(doc),"openai");
  int oauth=yyjson_equals_str(yyjson_obj_get(entry,"type"),"oauth");
  yyjson_doc_free(doc);
  return oauth ? PG_CLOSED : PG_OK;
}
static pg_status get_key(void *ctx, pangu_slice provider, char **out, size_t *len) {
  auth_wait wait = {0};
  return read_key(ctx,provider,out,len,&wait);
}
static pangu_status request_key(void *ctx, pangu_core *owner, pangu_slice provider,
                                pangu_api_key_sink sink, void *out) {
  if (!owner || !sink) return PANGU_INVALID;
  if (!provider.len) return PANGU_OK;
  if (pangu_core_is_cancelled(owner)) return PANGU_CANCELLED;
  auth_wait wait = {.owner=owner};
  char *secret = NULL;
  size_t len = 0;
  pg_status st = read_key(ctx,provider,&secret,&len,&wait);
  pangu_status result = wait.status;
  if (result == PANGU_OK && pangu_core_is_cancelled(owner)) result = PANGU_CANCELLED;
  if (result == PANGU_OK) {
    if (!st) result = sink(out,(pangu_slice){secret,len});
    else if (st != PG_NOT_FOUND) result = st == PG_NOMEM ? PANGU_NOMEM : PANGU_INVALID;
  }
  secret_free(secret,len);
  return result;
}
static pg_status put_key_unlocked(void *ctx, pangu_slice provider,
                                  pangu_slice key) {
  if (!valid_name(provider) || (!key.data && key.len) ||
      (key.len && memchr(key.data, 0, key.len)) ||
      (key.len && key.data[0] == '!'))
    return PG_INVALID;
  resources *r = ctx;
  char *path = join(r->user, "auth.json");
  if (!path)
    return PG_NOMEM;
  yyjson_doc *current;
  pg_status st = auth_read(r, &current);
  if (st != PG_OK && st != PG_NOT_FOUND) {
    free(path);
    return st;
  }
  yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
  if (!d) {
    free(path);
    yyjson_doc_free(current);
    return PG_NOMEM;
  }
  yyjson_mut_val *root =
      current ? yyjson_val_mut_copy(d, yyjson_doc_get_root(current))
              : yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, root);
  yyjson_doc_free(current);
  yyjson_mut_val *name = yyjson_mut_strncpy(d, provider.data, provider.len),
                 *entry = NULL;
  if (key.len) {
    entry = yyjson_mut_obj(d);
    if (!entry || !yyjson_mut_obj_add_str(d, entry, "type", "api_key") ||
        !yyjson_mut_obj_add_strncpy(d, entry, "key", key.data, key.len))
      st = PG_NOMEM;
  } else
    st = PG_OK;
  if (root && name && (st == PG_OK || st == PG_NOT_FOUND)) {
    st = yyjson_mut_obj_put(root, name, entry) ? PG_OK : PG_NOMEM;
  } else if (!root || !name)
    st = PG_NOMEM;
  size_t n = 0;
  char *data = st ? NULL : yyjson_mut_write(d, 0, &n);
  if (!st)
    st = data ? pg_store_write(path, data, n) : PG_NOMEM;
  free(data);
  free(path);
  yyjson_mut_doc_free(d);
  return st;
}

/* mkdir locks coordinate native writers across processes without changing the
 * process cwd. A live lock is never forcibly broken; timeout returns failure.
 */
static pg_status store_lock_wait(const char *path, char **out, unsigned attempts, auth_wait *wait) {
  *out = NULL;
  char *name = copy(path, strlen(path));
  if (!name)
    return PG_NOMEM;
  uv_fs_t req;
  for (char *p = name + 1; *p; ++p)
    if (*p == '/') {
      *p = 0;
      int rc = uv_fs_mkdir(NULL, &req, name, 0700, NULL);
      uv_fs_req_cleanup(&req);
      *p = '/';
      if (rc < 0 && rc != UV_EEXIST) {
        free(name);
        return PG_FAILED;
      }
    }
  free(name);
  name = malloc(strlen(path) + 6);
  if (!name)
    return PG_NOMEM;
  sprintf(name, "%s.lock", path);
  for (unsigned i = 0; i < attempts; ++i) {
    if (interrupted(wait)) break;
    int rc = uv_fs_mkdir(NULL, &req, name, 0700, NULL);
    uv_fs_req_cleanup(&req);
    if (!rc) {
      *out = name;
      return PG_OK;
    }
    if (rc != UV_EEXIST)
      break;
    uv_sleep(10);
  }
  free(name);
  return PG_FAILED;
}
pg_status pg_store_lock(const char *path, char **out) {
  return store_lock_wait(path,out,200,NULL);
}
void pg_store_unlock(char *path) {
  if (path) {
    uv_fs_t req;
    uv_fs_rmdir(NULL, &req, path, NULL);
    uv_fs_req_cleanup(&req);
    free(path);
  }
}
static pg_status patch(void *ctx, int project, pangu_slice input) {
  resources *r = ctx;
  if (project && !r->trusted)
    return PG_CLOSED;
  char *path = join(project ? r->project : r->user, "settings.json"),
       *lock = NULL;
  if (!path)
    return PG_NOMEM;
  pg_status st = pg_store_lock(path, &lock);
  free(path);
  if (st)
    return st;
  st = patch_unlocked(ctx, project, input);
  pg_store_unlock(lock);
  return st;
}
static pg_status remember(void *ctx, int trusted) {
  if (trusted < -1 || trusted > 1) return PG_INVALID;
  resources *r = ctx;
  char *path = join(r->user, "trust.json"), *lock = NULL;
  if (!path)
    return PG_NOMEM;
  pg_status st = pg_store_lock(path, &lock);
  free(path);
  if (st)
    return st;
  st = remember_unlocked(ctx, trusted);
  pg_store_unlock(lock);
  return st;
}
static pg_status put_key(void *ctx, pangu_slice provider, pangu_slice key) {
  resources *r = ctx;
  char *path = join(r->user, "auth.json"), *lock = NULL;
  if (!path)
    return PG_NOMEM;
  pg_status st = pg_store_lock(path, &lock);
  free(path);
  if (st)
    return st;
  st = put_key_unlocked(ctx, provider, key);
  pg_store_unlock(lock);
  return st;
}

static pg_status stored_trust(resources *r) {
  char *path = join(r->user, "trust.json");
  if (!path) return PG_NOMEM;
  yyjson_mut_doc *doc = NULL;
  pg_status st = read_trust(path, &doc);
  if (!st) st = trust_decision(r, yyjson_mut_doc_get_root(doc), &r->trusted);
  yyjson_mut_doc_free(doc);
  free(path);
  return st;
}

static void destroy(void *ctx) {
  resources *r = ctx;
  pg_resource_snapshot_release(r->current);
  free(r->user);
  free(r->cwd);
  free(r->project);
  free(r->overrides);
  free(r);
}
static pg_status install(pg_scope *scope, const void *cfg, size_t size) {
  if (!cfg || size != sizeof(pg_resources_config))
    return PG_INVALID;
  const pg_resources_config *c = cfg;
  if (c->project_trusted < -2 || c->project_trusted > 1 ||
      !c->cwd || !c->user_directory ||
      (!c->overrides_json.data && c->overrides_json.len) ||
      (c->overrides_json.len &&
       memchr(c->overrides_json.data, 0, c->overrides_json.len)))
    return PG_INVALID;
  if (!(c->cwd[0] == '/' || (strlen(c->cwd) > 2 && c->cwd[1] == ':')) ||
      !(c->user_directory[0] == '/' ||
        (strlen(c->user_directory) > 2 && c->user_directory[1] == ':')))
    return PG_INVALID;
  resources *r = calloc(1, sizeof(*r));
  if (!r)
    return PG_NOMEM;
  r->scope = scope;
  r->user = copy(c->user_directory, strlen(c->user_directory));
  r->cwd = copy(c->cwd, strlen(c->cwd));
  r->project = join(c->cwd, ".pangu");
  r->overrides = copy(c->overrides_json.len ? c->overrides_json.data : "{}",
                      c->overrides_json.len ? c->overrides_json.len : 2);
  r->trusted = c->project_trusted > 0;
  r->allow_default_trust = c->project_trusted == -2;
  if (!r->user || !r->cwd || !r->project || !r->overrides) {
    destroy(r);
    return PG_NOMEM;
  }
  /* Trust keys use canonical cwd, including aliases into the same project. */
  uv_fs_t canonical;
  if (uv_fs_realpath(NULL, &canonical, r->cwd, NULL) == 0) {
    char *cwd = copy(canonical.ptr, strlen(canonical.ptr));
    if (!cwd) {
      uv_fs_req_cleanup(&canonical);
      destroy(r);
      return PG_NOMEM;
    }
    free(r->cwd);
    r->cwd = cwd;
    free(r->project);
    r->project = join(r->cwd, ".pangu");
  }
  uv_fs_req_cleanup(&canonical);
  if (!r->project) {
    destroy(r);
    return PG_NOMEM;
  }
  pg_status st = c->project_trusted < 0 ? stored_trust(r) : PG_OK;
  if (!st)
    st = reload(r);
  if (st) {
    destroy(r);
    return st;
  }
  r->service = (pg_resources_service){snapshot, reload, patch, trust, remember};
  st = pg_scope_defer(scope, destroy, r);
  if (st) {
    destroy(r);
    return st;
  }
  st = pg_service_register(scope, PG_NAME(PG_RESOURCES_SERVICE), 1, &r->service,
                           r);
  if (st)
    return st;
  r->credentials = (pg_credentials_service){get_key, put_key};
  st = pg_service_register(scope, PG_NAME(PG_CREDENTIALS_SERVICE), 1,&r->credentials,r);
  if (st) return st;
  r->probe=(pg_credential_probe_service){&r->credentials,probe_credentials};
  st=pg_service_register(scope,PG_NAME(PG_CREDENTIAL_PROBE_SERVICE),1,&r->probe,r);
  if (st) return st;
  r->request = (pg_credential_request_service){&r->credentials,request_key};
  st=pg_service_register(scope,PG_NAME(PG_CREDENTIAL_REQUEST_SERVICE),1,&r->request,r);
  if (st) return st;
  r->bedrock=(pg_bedrock_store){&r->credentials,bedrock_store};
  st=pg_service_register(scope,PG_NAME(PG_BEDROCK_STORE),1,&r->bedrock,r);
  if (st) return st;
  r->cloudflare=(pg_cloudflare_ids_service){&r->credentials,cloudflare_ids};
  st=pg_service_register(scope,PG_NAME(PG_CLOUDFLARE_IDS_SERVICE),1,&r->cloudflare,r);
  if (st) return st;
  r->classifier=(pg_classifier_key){&r->credentials,classifier_openai};
  st=pg_service_register(scope,PG_NAME(PG_CLASSIFIER_KEY),1,&r->classifier,r);
  if (st) return st;
  r->copilot=(pg_copilot_account){&r->credentials,copilot_account};
  st=pg_service_register(scope,PG_NAME(PG_COPILOT_ACCOUNT),1,&r->copilot,r);
  if (st) return st;
  r->vertex=(pg_vertex_adc){&r->credentials,vertex_adc};
  st=pg_service_register(scope,PG_NAME(PG_VERTEX_ADC),1,&r->vertex,r);
  static const pg_radius_store radius={radius_read,radius_write};
  if (!st) st=pg_service_register(scope,PG_NAME(PG_RADIUS_STORE),1,&radius,r);
  r->login=(pg_login_store){&r->credentials,commit_login};
  return st ? st : pg_service_register(scope,PG_NAME(PG_LOGIN_STORE),2,&r->login,r);
}
const pg_plugin pg_resources_plugin = {
    1,
    sizeof(pg_plugin),
    {"pangu.resources", sizeof("pangu.resources") - 1},
    NULL,
    0,
    install};
/* Template expansion is a single pass over source, never over substituted data.
 */
pg_status pg_resource_expand(const pg_resource_snapshot *s, pangu_slice input,
                             char **output, size_t *length) {
  if (!s || !output || !length || (!input.data && input.len) ||
      (input.len && memchr(input.data, 0, input.len)))
    return PG_INVALID;
  *output = NULL;
  *length = 0;
  const pg_resource *t = NULL;
  size_t command = 1;
  if (input.len && input.data[0] == '/') {
    while (command < input.len && !isspace((unsigned char)input.data[command]))
      ++command;
    for (size_t i = 0; i < s->count; ++i)
      if (s->items[i].kind == PG_RESOURCE_PROMPT &&
          s->items[i].name.len == command - 1 &&
          !memcmp(s->items[i].name.data, input.data + 1, command - 1)) {
        t = &s->items[i];
        break;
      }
  }
  if (!t) {
    *output = copy(input.data, input.len);
    if (!*output)
      return PG_NOMEM;
    *length = input.len;
    return PG_OK;
  }
  char **args = NULL;
  size_t count = 0;
  buffer token = {0};
  int quote = 0, started = 0;
  pg_status st = PG_OK;
  for (size_t i = command; i <= input.len; ++i) {
    unsigned char c = i < input.len ? (unsigned char)input.data[i] : 0;
    if (quote && c) {
      if (c == quote)
        quote = 0;
      else if (!add(&token, (const char *)&input.data[i], 1)) {
        st = PG_NOMEM;
        break;
      }
    } else if (c == '\'' || c == '"') {
      quote = c;
      started = 1;
    } else if (!c || isspace(c)) {
      if (started) {
        char **next = realloc(args, (count + 1) * sizeof(*args));
        if (!next) {
          st = PG_NOMEM;
          break;
        }
        args = next;
        args[count] = copy(token.data ? token.data : "", token.len);
        if (!args[count]) {
          st = PG_NOMEM;
          break;
        }
        ++count;
        token.len = 0;
        if (token.data)
          token.data[0] = 0;
        started = 0;
      }
    } else {
      started = 1;
      if (!add(&token, input.data + i, 1)) {
        st = PG_NOMEM;
        break;
      }
    }
  }
  buffer result = {0};
  const char *body = t->body.data;
  size_t n = t->body.len;
  for (size_t i = 0; i < n && !st;) {
    if (body[i] != '$') {
      if (!add(&result, body + i++, 1))
        st = PG_NOMEM;
      continue;
    }
    size_t begin = i++, target = i;
    int brace = i < n && body[i] == '{';
    if (brace)
      target = ++i;
    int all = 0;
    size_t index = 0;
    if (i < n && body[i] == '@') {
      all = 1;
      ++i;
    } else if (n - i >= 9 && !memcmp(body + i, "ARGUMENTS", 9)) {
      all = 1;
      i += 9;
    } else {
      while (i < n && isdigit((unsigned char)body[i])) {
        if (index > SIZE_MAX / 10) {
          st = PG_INVALID;
          break;
        }
        index = index * 10 + (size_t)(body[i++] - '0');
      }
    }
    size_t from = all     ? 0
                  : index ? index - 1
                          : count,
           to = all            ? count
                : from < count ? from + 1
                               : count;
    const char *fallback = NULL;
    size_t fallback_len = 0;
    if (i == target) {
      i = begin + 1;
      if (!add(&result, "$", 1))
        st = PG_NOMEM;
      continue;
    }
    if (brace && i + 1 < n && body[i] == ':' && body[i + 1] == '-') {
      size_t start = i + 2;
      i = start;
      while (i < n && body[i] != '}')
        ++i;
      fallback = body + start;
      fallback_len = i - start;
    } else if (brace && all && i < n && body[i] == ':') {
      ++i;
      size_t pos = 0;
      while (i < n && isdigit((unsigned char)body[i])) {
        if (pos > SIZE_MAX / 10) {
          st = PG_INVALID;
          break;
        }
        pos = pos * 10 + (size_t)(body[i++] - '0');
      }
      from = pos ? pos - 1 : 0;
      to = count;
      if (i < n && body[i] == ':') {
        ++i;
        size_t amount = 0;
        while (i < n && isdigit((unsigned char)body[i])) {
          if (amount > SIZE_MAX / 10) {
            st = PG_INVALID;
            break;
          }
          amount = amount * 10 + (size_t)(body[i++] - '0');
        }
        to = amount > count          ? count
             : from > count - amount ? count
                                     : from + amount;
      }
    }
    if (brace) {
      if (i >= n || body[i] != '}') {
        i = begin + 1;
        if (!add(&result, "$", 1))
          st = PG_NOMEM;
        continue;
      }
      ++i;
    }
    buffer value = {0};
    for (size_t j = from; j < to && j < count; ++j) {
      if (j > from && !str(&value, " "))
        st = PG_NOMEM;
      if (!str(&value, args[j]))
        st = PG_NOMEM;
    }
    if (!st && !add(&result,
                    value.len  ? value.data
                    : fallback ? fallback
                               : "",
                    value.len ? value.len : fallback_len))
      st = PG_NOMEM;
    free(value.data);
  }
  for (size_t i = 0; i < count; ++i)
    free(args[i]);
  free(args);
  free(token.data);
  if (st) {
    free(result.data);
    return st;
  }
  if (!result.data)
    result.data = copy("", 0);
  if (!result.data)
    return PG_NOMEM;
  *output = result.data;
  *length = result.len;
  return PG_OK;
}
