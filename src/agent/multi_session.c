/* Multi-session manager owning multiple open sessions on one owner thread. */
#include "internal.h"
#include <stdlib.h>
#include <string.h>
typedef struct {
  uint64_t id;
  pangu_session *session;
} pg_managed_session;
struct pg_session_manager {
  pg_managed_session *items;
  size_t count;
  uint64_t active_id, next_id;
};
pg_session_status pg_session_manager_create(pg_session_manager **out) {
  if (out)
    *out = NULL;
  if (!out)
    return PG_SESSION_INVALID;
  pg_session_manager *m = calloc(1, sizeof(*m));
  if (!m)
    return PG_SESSION_NOMEM;
  *out = m;
  return PG_SESSION_OK;
}
void pg_session_manager_destroy(pg_session_manager *m) {
  if (!m)
    return;
  for (size_t i = 0; i < m->count; i++)
    pg_session_destroy(m->items[i].session);
  free(m->items);
  free(m);
}
static pg_session_status manager_add(pg_session_manager *m, pangu_session *s,
                                     uint64_t *id) {
  if (m->count >= SIZE_MAX / sizeof(*m->items) || m->next_id == UINT64_MAX)
    return PG_SESSION_NOMEM;
  pg_managed_session *v = realloc(m->items, (m->count + 1) * sizeof(*v));
  if (!v)
    return PG_SESSION_NOMEM;
  m->items = v;
  uint64_t assigned = ++m->next_id;
  m->items[m->count++] = (pg_managed_session){assigned, s};
  m->active_id = assigned;
  if (id)
    *id = assigned;
  return PG_SESSION_OK;
}
pg_session_status pg_session_manager_open(pg_session_manager *m,
                                          const pg_session_options *opts,
                                          uint64_t *id,
                                          pg_session_diagnostic *diag) {
  return pg_session_manager_open_with_storage(
      m, opts, opts ? pg_storage_builtin(opts->backend) : NULL, NULL, id, diag);
}
pg_session_status pg_session_manager_open_with_storage(
    pg_session_manager *m,
    const pg_session_options *opts,
    const pg_storage_service *storage,
    void *context,
    uint64_t *id,
    pg_session_diagnostic *diag) {
  if (id)
    *id = 0;
  if (!m || !opts)
    return PG_SESSION_INVALID;
  pangu_session *s = NULL;
  pg_session_status z = pg_session_open_with_storage(opts, storage, context, &s, diag);
  if (z != PG_SESSION_OK)
    return z;
  z = manager_add(m, s, id);
  if (z != PG_SESSION_OK)
    pg_session_destroy(s);
  return z;
}
pg_session_status pg_session_manager_fork(pg_session_manager *m,
                                          uint64_t source_id,
                                          const pg_session_fork_options *opts,
                                          uint64_t *id,
                                          pg_session_diagnostic *diag) {
  pangu_session *src = !m ? NULL : source_id ? pg_session_manager_get(m, source_id)
                                             : pg_session_manager_active(m);
  if (src && src->custom_storage)
    return pg_session_manager_fork_with_storage(
        m, source_id, opts, src->storage, src->storage_context, id, diag);
  return pg_session_manager_fork_with_storage(
      m, source_id, opts, opts ? pg_storage_builtin(opts->target.backend) : NULL, NULL, id, diag);
}
pg_session_status pg_session_manager_fork_with_storage(
    pg_session_manager *m,
    uint64_t source_id,
    const pg_session_fork_options *opts,
    const pg_storage_service *storage,
    void *context,
    uint64_t *id,
    pg_session_diagnostic *diag) {
  if (id)
    *id = 0;
  if (!m || !opts)
    return PG_SESSION_INVALID;
  pangu_session *src = source_id ? pg_session_manager_get(m, source_id)
                                 : pg_session_manager_active(m);
  if (!src)
    return PG_SESSION_NOT_FOUND;
  pangu_session *forked = NULL;
  pg_session_status z = pg_session_fork_with_storage(src, opts, storage, context, &forked, diag);
  if (z != PG_SESSION_OK)
    return z;
  z = manager_add(m, forked, id);
  if (z != PG_SESSION_OK)
    pg_session_destroy(forked);
  return z;
}
pg_session_status pg_session_manager_switch(pg_session_manager *m,
                                            uint64_t id) {
  if (!m || !id)
    return PG_SESSION_INVALID;
  for (size_t i = 0; i < m->count; i++)
    if (m->items[i].id == id) {
      m->active_id = id;
      return PG_SESSION_OK;
    }
  return PG_SESSION_NOT_FOUND;
}
pg_session_status pg_session_manager_close_session(pg_session_manager *m,
                                                   uint64_t id) {
  if (!m || !id)
    return PG_SESSION_INVALID;
  for (size_t i = 0; i < m->count; i++) {
    if (m->items[i].id != id)
      continue;
    pg_session_status z = pg_session_close(m->items[i].session);
    if (z != PG_SESSION_OK)
      return z;
    pg_session_destroy(m->items[i].session);
    for (size_t j = i + 1; j < m->count; j++)
      m->items[j - 1] = m->items[j];
    m->count--;
    if (m->active_id == id)
      m->active_id = m->count ? m->items[m->count - 1].id : 0;
    return PG_SESSION_OK;
  }
  return PG_SESSION_NOT_FOUND;
}
pangu_session *pg_session_manager_get(pg_session_manager *m, uint64_t id) {
  if (!m || !id)
    return NULL;
  for (size_t i = 0; i < m->count; i++)
    if (m->items[i].id == id)
      return m->items[i].session;
  return NULL;
}
pangu_session *pg_session_manager_active(pg_session_manager *m) {
  return m ? pg_session_manager_get(m, m->active_id) : NULL;
}
size_t pg_session_manager_count(const pg_session_manager *m) {
  return m ? m->count : 0;
}
pg_session_status pg_session_manager_at(const pg_session_manager *m, size_t i,
                                        pg_session_info *out) {
  if (!m || !out)
    return PG_SESSION_INVALID;
  if (i >= m->count)
    return PG_SESSION_NOT_FOUND;
  const pangu_session *s = m->items[i].session;
  *out = (pg_session_info){
      .id = m->items[i].id,
      .path = s->path ? (pangu_slice){s->path, strlen(s->path)}
                      : (pangu_slice){0},
      .name = pg_session_name(s),
      .parent_path = pg_session_parent_path(s),
      .parent_entry = pg_session_parent_entry(s),
      .leaf = pg_session_leaf(s),
      .entry_count = pg_session_entry_count(s),
      .usage = pg_session_usage(s),
      .active = m->items[i].id == m->active_id};
  return PG_SESSION_OK;
}
