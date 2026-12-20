/* Native adaptation of Pi d5b3de22 package-manager.ts local sources and
 * Durable harness/registry.ts ordered publish-after-validation. */
#include "extension-internal.h"
#include <pangu/services/extensions.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <uv.h>
#include <yyjson.h>

typedef struct {
  pg_scope *owner, *active;
  const pg_plugin *const *builtins;
  size_t count;
  char *catalog, *packages;
  yyjson_mut_doc *current;
  int busy;
} manager;

static pg_name text(const char *s) { return (pg_name){s, strlen(s)}; }
static int same(pg_name a, pg_name b) {
  return a.size == b.size && !memcmp(a.data, b.data, a.size);
}
static int identifier(pg_name name) {
  if (!name.data || !name.size || name.size > 255 || name.data[0] == '.' ||
      name.data[name.size-1] == '.') return 0;
  for (size_t i = 0; i < name.size; ++i) {
    unsigned char c = (unsigned char)name.data[i];
    if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
        !(c >= '0' && c <= '9') && c != '-' && c != '_' && c != '.') return 0;
  }
  return 1;
}
static char *join(pg_name base, pg_name leaf) {
  if (leaf.size > SIZE_MAX-2 || base.size > SIZE_MAX-2-leaf.size) return NULL;
  char *p = malloc(base.size + leaf.size + 2);
  if (p) {
    memcpy(p, base.data, base.size);
    p[base.size] = '/';
    memcpy(p+base.size+1, leaf.data, leaf.size);
    p[base.size+1+leaf.size] = 0;
  }
  return p;
}
static pg_status check_path(const char *path, int directory) {
  uv_fs_t req;
  int rc = uv_fs_lstat(NULL, &req, path, NULL);
  int ok = !rc && (directory ? S_ISDIR(req.statbuf.st_mode) : S_ISREG(req.statbuf.st_mode));
  uv_fs_req_cleanup(&req);
  if (rc) return rc == UV_ENOENT ? PG_NOT_FOUND : PG_FAILED;
  return ok ? PG_OK : PG_INVALID;
}
static const pg_plugin *builtin(manager *m, pg_name name) {
  for (size_t i = 0; i < m->count; ++i)
    if (same(name, m->builtins[i]->name)) return m->builtins[i];
  return NULL;
}
static pg_name item_name(yyjson_mut_val *item) {
  yyjson_mut_val *name = yyjson_mut_obj_get(item, "name");
  return (pg_name){yyjson_mut_get_str(name), yyjson_mut_get_len(name)};
}
static yyjson_mut_val *find(yyjson_mut_val *array, pg_name name, size_t *index) {
  size_t i, n;
  yyjson_mut_val *item;
  yyjson_mut_arr_foreach(array, i, n, item) {
    if (same(item_name(item), name)) {
      if (index) *index = i;
      return item;
    }
  }
  return NULL;
}
static pg_status read_catalog(manager *m, yyjson_mut_doc **out) {
  *out = NULL;
  pg_status st = check_path(m->catalog, 0);
  if (st == PG_NOT_FOUND) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *a = d ? yyjson_mut_arr(d) : NULL;
    if (!a) { yyjson_mut_doc_free(d); return PG_NOMEM; }
    yyjson_mut_doc_set_root(d, a);
    *out = d;
    return PG_OK;
  }
  if (st) return st;
  char *bytes;
  size_t len;
  st = pg_store_read(m->catalog, &bytes, &len);
  if (st) return st;
  yyjson_doc *doc = yyjson_read(bytes, len, 0);
  free(bytes);
  if (!yyjson_is_arr(yyjson_doc_get_root(doc))) {
    yyjson_doc_free(doc);
    return PG_INVALID;
  }
  yyjson_mut_doc *next = yyjson_doc_mut_copy(doc, NULL);
  yyjson_doc_free(doc);
  if (!next) return PG_NOMEM;
  yyjson_mut_val *array = yyjson_mut_doc_get_root(next), *item;
  size_t i, n;
  yyjson_mut_arr_foreach(array, i, n, item) {
    pg_name name = item_name(item);
    if (!identifier(name) || !yyjson_mut_is_bool(yyjson_mut_obj_get(item, "enabled")) ||
        !yyjson_mut_is_bool(yyjson_mut_obj_get(item, "builtin")) ||
        find(array, name, NULL) != item) {
      yyjson_mut_doc_free(next);
      return PG_INVALID;
    }
  }
  *out = next;
  return PG_OK;
}

/* Discovery never opens native code. Only direct regular-file entries under
 * a trusted packages directory qualify, including the manifest itself. */
static pg_status external(manager *m, pg_name name, pg_scope *stage, yyjson_mut_val *override) {
  pg_status st = check_path(m->packages, 1);
  if (st) return st;
  char *dir = join(text(m->packages), name);
  char *manifest = dir ? join(text(dir), PG_NAME("pangu.json")) : NULL;
  char *library = NULL, *bytes = NULL, *config = NULL;
  yyjson_doc *doc = NULL;
  size_t len = 0;
  if (!manifest) { st = PG_NOMEM; goto done; }
  if ((st = check_path(dir, 1)) || (st = check_path(manifest, 0)) ||
      (st = pg_store_read(manifest, &bytes, &len))) goto done;
  doc = yyjson_read(bytes, len, 0);
  yyjson_val *root = yyjson_doc_get_root(doc);
  yyjson_val *entry = yyjson_obj_get(root, "entry");
  pg_name file = {yyjson_get_str(entry), yyjson_get_len(entry)};
  if (!yyjson_equals_strn(yyjson_obj_get(root, "name"), name.data, name.size) ||
      !identifier(file) || !yyjson_is_str(yyjson_obj_get(root, "version")) ||
      !yyjson_get_len(yyjson_obj_get(root, "version"))) { st = PG_INVALID; goto done; }
  if (!yyjson_equals_str(yyjson_obj_get(root, "platform"), PG_TARGET_PLATFORM) ||
      !yyjson_equals_str(yyjson_obj_get(root, "arch"), PG_TARGET_ARCH) ||
      yyjson_get_uint(yyjson_obj_get(root, "abi")) != PG_DYNAMIC_ABI) {
    st = PG_ABI; goto done;
  }
  library = join(text(dir), file);
  if (!library) { st = PG_NOMEM; goto done; }
  st = check_path(library, 0);
  if (st || !stage) goto done;
  yyjson_val *settings = yyjson_obj_get(root, "config");
  size_t size = 0;
  if (override || settings) {
    config = override ? yyjson_mut_val_write(override, 0, &size) : yyjson_val_write(settings, 0, &size);
    if (!config) { st = PG_NOMEM; goto done; }
  }
  pg_scope *instance;
  st = pg_load_named(stage, text(dir), text(library), name, config, size, &instance, NULL);
done:
  yyjson_doc_free(doc);
  free(config); free(bytes); free(library); free(manifest); free(dir);
  return st;
}
static pg_status apply_set(manager *m, yyjson_mut_doc *next, int persist) {
  pg_scope *stage = NULL;
  pg_status st = pg_stage_create(m->owner, m->active, &stage);
  if (st) return st;
  yyjson_mut_val *array = yyjson_mut_doc_get_root(next), *item;
  size_t i, n;
  yyjson_mut_arr_foreach(array, i, n, item) {
    if (!yyjson_mut_get_bool(yyjson_mut_obj_get(item, "enabled"))) continue;
    pg_name name = item_name(item);
    const pg_plugin *plugin = builtin(m, name);
    if (!!plugin != yyjson_mut_get_bool(yyjson_mut_obj_get(item, "builtin"))) {
      st = PG_INVALID;
      break;
    }
    pg_scope *scope = NULL;
    yyjson_mut_val *settings = yyjson_mut_obj_get(item, "config");
    if (settings && !yyjson_mut_is_obj(settings)) { st = PG_INVALID; break; }
    if (plugin) {
      size_t size = 0;
      char *json = settings ? yyjson_mut_val_write(settings, 0, &size) : NULL;
      st = settings && !json ? PG_NOMEM : pg_plugin_install(stage, plugin, json, size, &scope);
      free(json);
    } else st = external(m, name, stage, settings);
    if (st) break;
  }
  if (!st && persist) {
    size_t size;
    char *json = yyjson_mut_write(next, YYJSON_WRITE_PRETTY_TWO_SPACES, &size);
    st = json ? pg_store_write(m->catalog, json, size) : PG_NOMEM;
    free(json);
  }
  if (st) {
    pg_scope_dispose(stage);
    return st;
  }
  pg_scope *old = m->active;
  pg_stage_publish(stage);
  m->active = stage;
  yyjson_mut_doc_free(m->current);
  m->current = next;
  if (old) pg_scope_dispose(old);
  return PG_OK;
}
static pg_status update(void *ctx, pg_extension_action action, pg_name name, const pg_name *json) {
  manager *m = ctx;
  if (!m || action < PG_EXTENSION_INSTALL || action > PG_EXTENSION_RELOAD ||
      (action == PG_EXTENSION_RELOAD ? name.size != 0 : !identifier(name))) return PG_INVALID;
  if (m->busy) return PG_FAILED;
  int notify = m->current != NULL;
  m->busy = 1;
  char *lock = NULL;
  yyjson_mut_doc *next = NULL;
  pg_status st = action == PG_EXTENSION_RELOAD ? PG_OK : pg_store_lock(m->catalog, &lock);
  if (!st) st = read_catalog(m, &next);
  if (st) goto done;
  if (action != PG_EXTENSION_RELOAD) {
    yyjson_mut_val *array = yyjson_mut_doc_get_root(next);
    size_t index = 0;
    yyjson_mut_val *item = find(array, name, &index);
    if (!item && action != PG_EXTENSION_INSTALL) { st = PG_NOT_FOUND; goto done; }
    if (json) {
      yyjson_mut_obj_remove_key(item, "config");
      if (json->size) {
        yyjson_doc *doc = yyjson_read(json->data, json->size, 0);
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (!yyjson_is_obj(root)) st = PG_INVALID;
        else if (!yyjson_mut_obj_add_val(next, item, "config", yyjson_val_mut_copy(next, root))) st = PG_NOMEM;
        yyjson_doc_free(doc);
        if (st) goto done;
      }
    } else if (action == PG_EXTENSION_REMOVE) {
      yyjson_mut_arr_remove(array, index);
    } else if (!item) {
      item = yyjson_mut_arr_add_obj(next, array);
      if (!item || !yyjson_mut_obj_add_strncpy(next, item, "name", name.data, name.size) ||
          !yyjson_mut_obj_add_bool(next, item, "builtin", builtin(m, name) != NULL) ||
          !yyjson_mut_obj_add_bool(next, item, "enabled", 1)) { st = PG_NOMEM; goto done; }
    } else {
      yyjson_mut_set_bool(yyjson_mut_obj_get(item, "enabled"), action != PG_EXTENSION_DISABLE);
    }
  }
  st = apply_set(m, next, action != PG_EXTENSION_RELOAD);
done:
  if (st) yyjson_mut_doc_free(next);
  pg_store_unlock(lock);
  if (!st && notify) pg_event_emit(m->owner, PG_NAME(PG_EXTENSIONS_CHANGED), NULL, 0);
  m->busy = 0;
  return st;
}
static pg_status change(void *ctx, pg_extension_action action, pg_name name) {
  return update(ctx, action, name, NULL);
}
static pg_status configure(void *ctx, pg_name name, pg_name json) {
  if (!json.data && json.size) return PG_INVALID;
  return update(ctx, PG_EXTENSION_ENABLE, name, &json);
}
static pg_status report(manager *m, pg_extension_visit visit, void *ctx,
                        pg_name name, yyjson_mut_val *item) {
  int local = item ? yyjson_mut_get_bool(yyjson_mut_obj_get(item, "builtin")) :
                     builtin(m, name) != NULL;
  pg_extension_info info = {name, !!item, item && yyjson_mut_get_bool(yyjson_mut_obj_get(item, "enabled")),
                            local, PG_OK};
  if (local != !!builtin(m, name)) info.availability = PG_INVALID;
  else if (!local) info.availability = external(m, name, NULL, NULL);
  return visit(ctx, &info);
}
static pg_status list(void *ctx, pg_extension_visit visit, void *opaque) {
  manager *m = ctx;
  if (!m || !visit) return PG_INVALID;
  if (m->busy) return PG_FAILED;
  m->busy = 1;
  pg_status st = PG_OK;
  yyjson_mut_val *array = yyjson_mut_doc_get_root(m->current), *item;
  size_t i, n;
  yyjson_mut_arr_foreach(array, i, n, item) {
    st = report(m, visit, opaque, item_name(item), item);
    if (st) goto done;
  }
  for (i = 0; i < m->count; ++i) {
    pg_name name = m->builtins[i]->name;
    if (!find(array, name, NULL)) st = report(m, visit, opaque, name, NULL);
    if (st) goto done;
  }
  st = check_path(m->packages, 1);
  if (st == PG_NOT_FOUND) { st = PG_OK; goto done; }
  if (st) goto done;
  uv_fs_t req;
  int rc = uv_fs_scandir(NULL, &req, m->packages, 0, NULL);
  uv_dirent_t entry;
  if (rc >= 0) {
    while ((rc = uv_fs_scandir_next(&req, &entry)) == 0) {
      pg_name name = text(entry.name);
      if (entry.type != UV_DIRENT_DIR || !identifier(name) || find(array, name, NULL) ||
          builtin(m, name)) continue;
      st = report(m, visit, opaque, name, NULL);
      if (st) break;
    }
    if (rc != UV_EOF && rc) st = PG_FAILED;
  } else st = PG_FAILED;
  uv_fs_req_cleanup(&req);
done:
  m->busy = 0;
  return st;
}
static void destroy(void *ctx) {
  manager *m = ctx;
  yyjson_mut_doc_free(m->current);
  free(m->catalog); free(m->packages); free(m);
}
static pg_status install(pg_scope *scope, const void *cfg, size_t size) {
  if (!cfg || size != sizeof(pg_extensions_config)) return PG_INVALID;
  const pg_extensions_config *c = cfg;
  pg_name dir = c->directory;
  if (!dir.data || !dir.size || memchr(dir.data, 0, dir.size) ||
      (!c->builtins && c->builtin_count)) return PG_INVALID;
#ifdef _WIN32
  if (dir.size < 3 || dir.data[1] != ':' || (dir.data[2] != '/' && dir.data[2] != '\\')) return PG_INVALID;
#else
  if (dir.data[0] != '/') return PG_INVALID;
#endif
  for (size_t i = 0; i < c->builtin_count; ++i) {
    if (!c->builtins[i] || !identifier(c->builtins[i]->name)) return PG_INVALID;
    for (size_t j = 0; j < i; ++j)
      if (same(c->builtins[i]->name, c->builtins[j]->name)) return PG_INVALID;
  }
  manager *m = calloc(1, sizeof(*m));
  if (!m) return PG_NOMEM;
  m->owner = scope;
  m->builtins = c->builtins;
  m->count = c->builtin_count;
  m->catalog = join(dir, PG_NAME("extensions.json"));
  m->packages = join(dir, PG_NAME("packages"));
  if (!m->catalog || !m->packages) { destroy(m); return PG_NOMEM; }
  pg_status st = pg_scope_defer(scope, destroy, m);
  if (st) { destroy(m); return st; }
  static const pg_extensions_service service = {list, change,
    {PG_TARGET_PLATFORM, sizeof(PG_TARGET_PLATFORM)-1}, {PG_TARGET_ARCH, sizeof(PG_TARGET_ARCH)-1}};
  st = change(m, PG_EXTENSION_RELOAD, (pg_name){0});
  if (st) return st;
  static const pg_extension_settings_service settings = {configure};
  st = pg_service_register(scope, PG_NAME(PG_EXTENSION_SETTINGS_SERVICE), 1, &settings, m);
  if (st) return st;
  return pg_service_register(scope, PG_NAME(PG_EXTENSIONS_SERVICE), 1, &service, m);
}
const pg_plugin pg_extensions_plugin = {
  PANGU_SERVICES_ABI, sizeof(pg_plugin), {"pangu.extensions", 16}, NULL, 0, install};
