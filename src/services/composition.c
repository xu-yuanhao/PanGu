#include <pangu/services/composition.h>
#include "extension-internal.h"
#include <stdlib.h>
#include <string.h>

struct pg_composition {
  size_t count;
  pg_scope *scopes[];
};

void pg_composition_dispose(pg_composition *c) {
  if (!c) return;
  while (c->count)
    pg_scope_dispose(c->scopes[--c->count]);
  free(c);
}

static pg_name id(const pg_component *item) {
  return item->id.size || !item->plugin ? item->id : item->plugin->name;
}

static size_t find(const pg_component *items, size_t n, pg_name key) {
  for (size_t i = 0; i < n; ++i) {
    pg_name name = id(&items[i]);
    if (key.size == name.size && !memcmp(key.data, name.data, name.size))
      return i;
  }
  return n;
}

/* Distinguish missing optional dependencies from errors inside apply. */
static pg_status dependencies(pg_scope *root, const pg_plugin *p) {
  for (size_t j = 0; j < p->dependency_count; ++j) {
    pg_lease *lease = NULL;
    pg_dependency d = p->dependencies[j];
    pg_status rc = pg_service_acquire(root, d.name, d.abi, &lease);
    if (rc != PG_OK) return rc;
    pg_lease_release(lease);
  }
  return PG_OK;
}

pg_status pg_composition_install(pg_scope *root, const pg_component *items,
                                 size_t n, size_t *failed, pg_composition **out) {
  if (failed) *failed = SIZE_MAX;
  if (out) *out = NULL;
  if (!out || !root || (n && !items) ||
      n > (SIZE_MAX - sizeof(pg_composition)) / sizeof(pg_scope *))
    return PG_INVALID;
  pg_composition *c = calloc(1, sizeof(*c) + n * sizeof(pg_scope *));
  enum { WAIT, ACTIVE, ABSENT };
  unsigned char *state = calloc(n ? n : 1, 1);
  if (!c || !state) {
    free(state);
    free(c);
    return PG_NOMEM;
  }
  pg_status rc = PG_INVALID;
  size_t i;
  for (i = 0; i < n; ++i) {
    const pg_component *item = &items[i];
    const pg_plugin *p = item->plugin;
    if (p && (p->abi != PANGU_SERVICES_ABI || p->size < sizeof(*p))) {
      rc = PG_ABI;
      goto fail;
    }
    if (p && (!p->apply || !p->name.size || !p->name.data ||
              (p->dependency_count && !p->dependencies))) goto fail;
    if (!p && !item->optional) {
      rc = PG_NOT_FOUND;
      goto fail;
    }
    pg_name key = id(item);
    if (!key.size || !key.data || find(items, i, key) != i ||
        (item->config_size && !item->config) ||
        (item->requires_count && !item->requires_ids)) goto fail;
    for (size_t j = 0; j < item->requires_count; ++j)
      if (!item->requires_ids[j].data || !item->requires_ids[j].size) goto fail;
  }
  size_t remaining = n;
  while (remaining) {
    size_t before = remaining;
    for (i = 0; i < n; ++i) {
      if (state[i] != WAIT) continue;
      const pg_component *item = &items[i];
      int blocked = 0, missing = !item->plugin;
      for (size_t j = 0; j < item->requires_count; ++j) {
        size_t k = find(items, n, item->requires_ids[j]);
        if (k == n || state[k] == ABSENT) missing = 1;
        else if (state[k] == WAIT) blocked = 1;
      }
      if (blocked) continue;
      rc = missing ? PG_NOT_FOUND : dependencies(root, item->plugin);
      if (rc == PG_NOT_FOUND && item->optional) {
        state[i] = ABSENT;
      } else {
        if (rc != PG_OK) goto fail;
        rc = pg_plugin_install(root, item->plugin, item->config,
                               item->config_size, &c->scopes[c->count]);
        if (rc != PG_OK) goto fail;
        ++c->count;
        state[i] = ACTIVE;
      }
      --remaining;
    }
    if (remaining == before) {
      for (i = 0; state[i] != WAIT; ++i) {}
      rc = PG_INVALID;
      goto fail;
    }
  }
  free(state);
  *out = c;
  return PG_OK;
fail:
  if (failed) *failed = i;
  free(state);
  pg_composition_dispose(c);
  return rc;
}

static pg_status load_provider(pg_scope *scope, const void *config, size_t size) {
  if (!config || size != sizeof(pg_native_provider)) return PG_INVALID;
  const pg_native_provider *provider = config;
  pg_dependency slot = provider->required;
  pg_lease *lease = NULL;
  pg_status rc = pg_service_acquire(scope, slot.name, slot.abi, &lease);
  if (rc == PG_OK) {
    pg_lease_release(lease);
    return PG_INVALID;
  }
  if (rc != PG_NOT_FOUND) return rc;
  pg_scope *child = NULL;
  rc = pg_dynamic_plugin_load(scope, provider->cwd, provider->path,
                              NULL, 0, &child, NULL);
  if (rc != PG_OK) return rc;
  rc = pg_service_acquire(scope, slot.name, slot.abi, &lease);
  if (rc != PG_OK) return rc;
  pg_lease_release(lease);
  pg_export_child(child);
  return PG_OK;
}

const pg_plugin *pg_native_provider_plugin(void) {
  static const pg_plugin plugin = {PANGU_SERVICES_ABI, sizeof(pg_plugin),
      {"pangu.native.provider", sizeof("pangu.native.provider")-1},
      NULL, 0, load_provider};
  return &plugin;
}
