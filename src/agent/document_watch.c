/* Pi durable d5b3de22 session-watches: a native host pumps one immutable
 * root replacement per watch. No callback runs inside storage adoption. */
#include "internal.h"
#include <stdlib.h>
#include <string.h>

struct pg_document_watch {
  pangu_session *session;
  pg_document_watch *next;
  char *key;
  size_t key_len;
  char *value, *pending;
  size_t len, pending_len;
  uint64_t sequence, pending_sequence;
  pg_document_listener listener;
  void *ctx;
  pg_session_status status;
  int delivering, retired, release;
};

static void detach(pg_document_watch *w, pg_session_status status) {
  if (!w->session) return;
  pg_document_watch **slot = &w->session->watches;
  while (*slot && *slot != w) slot = &(*slot)->next;
  if (*slot) *slot = w->next;
  w->session = NULL;
  w->next = NULL;
  w->listener = NULL;
  w->ctx = NULL;
  free(w->pending);
  w->pending = NULL;
  w->pending_sequence = 0;
  w->status = status;
}

void pg_document_watch_stop(pg_document_watch *w) {
  if (w) detach(w, PG_SESSION_CANCELLED);
}

void pg_document_watch_destroy(pg_document_watch *w) {
  if (!w) return;
  pg_document_watch_stop(w);
  if (w->delivering) {
    w->release = 1;
    return;
  }
  free(w->value);
  free(w->key);
  free(w);
}

void pg_document_watches_close(pangu_session *s) {
  while (s->watches) pg_document_watch_stop(s->watches);
}

pg_session_status pg_session_watch_document(pangu_session *s, pangu_slice key,
                                            pg_document_watch **out) {
  if (!out) return PG_SESSION_INVALID;
  *out = NULL;
  if (!s || s->closed || !key.data || !key.len || key.len == SIZE_MAX)
    return PG_SESSION_INVALID;
  pangu_slice json = pg_session_documents(s);
  yyjson_doc *doc = yyjson_read(json.data, json.len, 0);
  if (!doc) return PG_SESSION_NOMEM; /* already validated on adoption */
  yyjson_val *v = yyjson_obj_getn(yyjson_doc_get_root(doc), key.data, key.len);
  if (!v) {
    yyjson_doc_free(doc);
    return PG_SESSION_NOT_FOUND;
  }
  pg_document_watch *w = calloc(1, sizeof(*w));
  if (w) {
    w->key = malloc(key.len);
    w->value = yyjson_val_write(v, 0, &w->len);
  }
  yyjson_doc_free(doc);
  if (!w || !w->value || !w->key) {
    pg_document_watch_destroy(w);
    return PG_SESSION_NOMEM;
  }
  memcpy(w->key, key.data, key.len);
  w->key_len = key.len;
  w->session = s;
  w->sequence = s->seq;
  w->next = s->watches;
  s->watches = w;
  *out = w;
  return PG_SESSION_OK;
}

pangu_slice pg_document_watch_value(const pg_document_watch *w, uint64_t *seq) {
  if (seq) *seq = w ? w->sequence : 0;
  return w ? (pangu_slice){w->value, w->len} : (pangu_slice){0};
}

pg_session_status pg_document_watch_start(pg_document_watch *w,
                                           pg_document_listener fn, void *ctx) {
  if (!w || !fn || !w->session || w->listener) return PG_SESSION_INVALID;
  w->listener = fn;
  w->ctx = ctx;
  return PG_SESSION_OK;
}

void pg_document_watches_adopt(pangu_session *s, yyjson_val *root, int replay) {
  pg_document_watch *next;
  for (pg_document_watch *w = s->watches; w; w = next) {
    next = w->next;
    if (w->retired) continue;
    yyjson_val *v = yyjson_obj_getn(root, w->key, w->key_len);
    size_t len = 0;
    char *value = v ? yyjson_val_write(v, 0, &len) : NULL;
    if (v && !value) {
      detach(w, PG_SESSION_NOMEM);
      continue;
    }
    const char *old = w->pending ? w->pending : w->value;
    size_t old_len = w->pending ? w->pending_len : w->len;
    if (v && !replay && old_len == len && !memcmp(value, old, len)) {
      free(value);
      continue;
    }
    free(w->pending);
    w->pending = value;
    w->pending_len = len;
    w->pending_sequence = s->seq;
    w->retired = !v;
  }
}

pg_session_status pg_document_watch_poll(pg_document_watch *w, int *delivered) {
  if (delivered) *delivered = 0;
  if (!w) return PG_SESSION_INVALID;
  if (w->delivering) return PG_SESSION_BUSY;
  if (!w->session) return w->status;
  if (!w->listener) return PG_SESSION_INVALID;
  if (w->session->dispatch || w->session->operation || w->session->running_flag)
    return PG_SESSION_BUSY;
  if (!w->pending_sequence) return PG_SESSION_OK;
  free(w->value);
  w->value = w->pending;
  w->len = w->pending_len;
  w->sequence = w->pending_sequence;
  w->pending_sequence = 0;
  w->pending = NULL;
  int retired = w->retired;
  w->delivering = 1;
  if (delivered) *delivered = 1;
  pg_session_status z = w->listener(w->ctx, w->sequence, (pangu_slice){w->value, w->len});
  w->delivering = 0;
  if (z || retired) detach(w, z ? z : PG_SESSION_NOT_FOUND);
  if (w->release) pg_document_watch_destroy(w);
  return z;
}
