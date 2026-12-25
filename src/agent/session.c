/* Pi d5b3de22: session transaction adoption and CodingAgent message_end save.
 * Native synchronous ownership adaptation; see examples/agent/README.md. */
#include "internal.h"
#include <stdlib.h>
#include <limits.h>
#include <string.h>
static char *copy(const char *p, size_t n) {
  if (n == SIZE_MAX)
    return NULL;
  char *v = malloc(n + 1);
  if (v) {
    if (n)
      memcpy(v, p, n);
    v[n] = 0;
  }
  return v;
}
static pg_session_status map(pangu_status s) {
  return s == PANGU_OK          ? PG_SESSION_OK
         : s == PANGU_NOMEM     ? PG_SESSION_NOMEM
         : s == PANGU_BUSY      ? PG_SESSION_BUSY
         : s == PANGU_CANCELLED ? PG_SESSION_CANCELLED
                                : PG_SESSION_CORE_ERROR;
}
static pg_session_status check(pangu_session *s) {
  return !s || s->closed                                  ? PG_SESSION_INVALID
         : s->dispatch || s->running_flag || s->operation ? PG_SESSION_BUSY
         : s->readonly                                    ? PG_SESSION_READ_ONLY
                                                          : PG_SESSION_OK;
}
static void deliver(pangu_session *s, const pg_session_event *event) {
  s->dispatch++;
  size_t count = s->listener_count;
  for (size_t i = 0; i < count; i++) {
    pg_listener listener = s->listeners[i];
    if (listener.fn)
      listener.fn(listener.ctx, s, event);
  }
  s->dispatch--;
}
static void drain(pangu_session *s) {
  if (s->dispatch || s->draining)
    return;
  s->draining = 1;
  while (s->notifications) {
    pg_notification *n = s->notifications;
    s->notifications = n->next;
    if (!s->notifications)
      s->notification_tail = NULL;
    deliver(s, &n->event);
    free(n);
  }
  s->draining = 0;
}
static void publish(pangu_session *s, pg_notification *head,
                    pg_notification *tail) {
  if (s->notification_tail)
    s->notification_tail->next = head;
  else
    s->notifications = head;
  s->notification_tail = tail;
  drain(s);
}
static void emit(pangu_session *s, pg_session_event event) {
  deliver(s, &event);
  drain(s);
}
void pg_doc_history_clear(pg_doc_snapshot **items, size_t *count) {
  for (size_t i = 0; i < *count; i++)
    free((*items)[i].documents);
  free(*items);
  *items = NULL;
  *count = 0;
}
pg_session_status pg_doc_history_record(pg_doc_snapshot **items, size_t *count,
                                        uint64_t entry_id, const char *docs) {
  char *dup = copy(docs, strlen(docs));
  if (!dup)
    return PG_SESSION_NOMEM;
  if (*count && (*items)[*count - 1].entry_id == entry_id) {
    free((*items)[*count - 1].documents);
    (*items)[*count - 1].documents = dup;
    return PG_SESSION_OK;
  }
  if (*count >= SIZE_MAX / sizeof(**items)) {
    free(dup);
    return PG_SESSION_NOMEM;
  }
  pg_doc_snapshot *v = realloc(*items, (*count + 1) * sizeof(*v));
  if (!v) {
    free(dup);
    return PG_SESSION_NOMEM;
  }
  *items = v;
  v[(*count)++] = (pg_doc_snapshot){entry_id, dup};
  return PG_SESSION_OK;
}
static int queues_default(const pangu_core *q) {
  for (int k = PANGU_STEERING; k <= PANGU_FOLLOW_UP; k++) {
    pangu_queue_mode mode = PANGU_QUEUE_ONE;
    pangu_core_get_queue_mode(q, (pangu_queue_kind)k, &mode);
    if (mode != PANGU_QUEUE_ONE || pangu_core_queue_count(q, (pangu_queue_kind)k))
      return 0;
  }
  return 1;
}
static int same_policy(pg_compaction_policy a, pg_compaction_policy b) {
  return a.enabled == b.enabled && a.context_tokens == b.context_tokens &&
         a.reserve_tokens == b.reserve_tokens &&
         a.keep_recent_tokens == b.keep_recent_tokens;
}
static pg_session_status pg_restore_lines(pangu_session *s, pangu_slice input,
                                 pg_session_diagnostic *diag) {
  size_t pos = 0, line = 0;
  uint64_t prev = s->seq;
  while (pos < input.len) {
    const char *end = memchr(input.data + pos, '\n', input.len - pos);
    line++;
    if (diag)
      diag->line = line;
    if (!end)
      return PG_SESSION_CORRUPT;
    size_t n = (size_t)(end - (input.data + pos));
    yyjson_doc *d = yyjson_read(input.data + pos, n, 0);
    if (!d)
      return PG_SESSION_CORRUPT;
    yyjson_val *r = yyjson_doc_get_root(d), *f = yyjson_obj_get(r, "format"),
               *v = yyjson_obj_get(r, "version");
    yyjson_val *seq = yyjson_obj_get(r, "seq"),
               *a = yyjson_obj_get(r, "messages"),
               *docs = yyjson_obj_get(r, "documents");
    if (a || yyjson_obj_get(r,"checkpoint") ||
        !yyjson_equals_str(f, "pangu.session") || !yyjson_is_uint(v) ||
        yyjson_get_uint(v)!=2 || !yyjson_is_uint(seq) ||
        !yyjson_is_obj(yyjson_obj_get(r,"tree")) ||
        !yyjson_is_uint(yyjson_obj_get(r,"base")) ||
        yyjson_get_uint(yyjson_obj_get(r,"base"))!=s->tree.count ||
        (!yyjson_is_obj(docs) && !(line>1 && yyjson_is_null(docs))) ||
        (line>1 && (!yyjson_obj_get(r,"approval_events") ||
          !yyjson_obj_get(r,"queues") || !yyjson_obj_get(r,"original_queues") ||
          !yyjson_obj_get(r,"compaction_policy"))) ||
        (line==1 && yyjson_get_uint(seq)!=0) ||
        (line > 1 &&
         (prev == UINT64_MAX || yyjson_get_uint(seq) != prev + 1))) {
      yyjson_doc_free(d);
      return PG_SESSION_CORRUPT;
    }
    pangu_core *c = NULL;
    pg_tree tree=s->tree;
    s->tree=(pg_tree){0};
    pg_session_status z=pg_tree_decode(yyjson_obj_get(r,"tree"),&tree);
    if (z==PG_SESSION_OK) {
      if (line==1 && tree.count) z=PG_SESSION_CORRUPT;
      else if (pos+n+1==input.len) z=pg_tree_project(&tree,&c,NULL);
    }
    pg_compaction_policy policy = {0};
    yyjson_val *p = yyjson_obj_get(r, "compaction_policy");
    if (line > 1 && yyjson_is_null(p))
      policy = s->policy;
    else if (z == PG_SESSION_OK && p) {
      yyjson_val *enabled = yyjson_obj_get(p, "enabled"),
                 *context = yyjson_obj_get(p, "context_tokens"),
                 *reserve = yyjson_obj_get(p, "reserve_tokens"),
                 *keep = yyjson_obj_get(p, "keep_recent_tokens");
      if (!yyjson_is_obj(p) || !yyjson_is_bool(enabled) ||
          !yyjson_is_uint(context) || !yyjson_is_uint(reserve) ||
          !yyjson_is_uint(keep) || yyjson_get_uint(context) > SIZE_MAX ||
          yyjson_get_uint(reserve) > SIZE_MAX ||
          yyjson_get_uint(keep) > SIZE_MAX)
        z = PG_SESSION_CORRUPT;
      else {
        policy = (pg_compaction_policy){
            yyjson_get_bool(enabled), (size_t)yyjson_get_uint(context),
            (size_t)yyjson_get_uint(reserve), (size_t)yyjson_get_uint(keep)};
        if (policy.enabled && (!policy.context_tokens ||
                               policy.reserve_tokens >= policy.context_tokens))
          z = PG_SESSION_CORRUPT;
      }
    }
    pangu_core *queues = NULL;
    yyjson_val *qv = yyjson_obj_get(r, "queues");
    int queues_inherited = line > 1 && yyjson_is_null(qv);
    if (queues_inherited) {
      queues = s->accepted;
      s->accepted = NULL;
    } else if (z == PG_SESSION_OK)
      z = pg_queues_decode(qv, &queues);
    pangu_core *raw_queues = NULL;
    yyjson_val *rqv = yyjson_obj_get(r, "original_queues");
    if (line > 1 && yyjson_is_null(rqv)) {
      raw_queues = s->raw_queues;
      s->raw_queues = NULL;
      if (z == PG_SESSION_OK) {
        for (int k = PANGU_STEERING; k <= PANGU_FOLLOW_UP; k++) {
          size_t count = pangu_core_queue_count(queues, k);
          if (pangu_core_queue_count(raw_queues, k) != count ||
              (!queues_inherited && count))
            z = PG_SESSION_CORRUPT;
        }
      }
    } else if (z == PG_SESSION_OK)
      z = pg_raw_queues_restore(rqv, queues, &raw_queues);
    /* Explicit null inherits the previous value. Missing fields are invalid. */
    char *text = NULL;
    if (yyjson_is_null(docs)) {
      text=s->documents;
      s->documents=NULL;
    } else if (z==PG_SESSION_OK) text=yyjson_val_write(docs,0,NULL);
    if (z == PG_SESSION_OK && !text)
      z = PG_SESSION_NOMEM;
    char *approval_events = NULL;
    yyjson_val *audit=yyjson_obj_get(r,"approval_events");
    if (line>1 && yyjson_is_null(audit)) {
      approval_events=s->approval_events;
      s->approval_events=NULL;
    } else if (z==PG_SESSION_OK) z=pg_approval_decode(audit,&approval_events);
    char *name = NULL, *parent_path = NULL;
    uint64_t parent_entry = 0;
    yyjson_val *nv = yyjson_obj_get(r, "name"),
               *pp = yyjson_obj_get(r, "parent_session"),
               *pe = yyjson_obj_get(r, "parent_entry"),
               *dh = yyjson_obj_get(r, "doc_history");
    if (z == PG_SESSION_OK && nv) {
      if (!yyjson_is_str(nv))
        z = PG_SESSION_CORRUPT;
      else if (yyjson_get_len(nv)) {
        name = copy(yyjson_get_str(nv), yyjson_get_len(nv));
        if (!name) z = PG_SESSION_NOMEM;
      }
    }
    if (z == PG_SESSION_OK && (pp || pe)) {
      if (!pp || !yyjson_is_str(pp) || !yyjson_get_len(pp) ||
          (pe && !yyjson_is_uint(pe)))
        z = PG_SESSION_CORRUPT;
      else {
        parent_path = copy(yyjson_get_str(pp), yyjson_get_len(pp));
        if (!parent_path) z = PG_SESSION_NOMEM;
        parent_entry = pe ? yyjson_get_uint(pe) : 0;
      }
    }
    pg_doc_snapshot *doc_history=s->doc_history;
    size_t doc_history_count=s->doc_history_count;
    s->doc_history=NULL;
    s->doc_history_count=0;
    if (z == PG_SESSION_OK && dh) {
      if (!yyjson_is_arr(dh))
        z = PG_SESSION_CORRUPT;
      else {
        size_t hi, hmax;
        yyjson_val *item;
        yyjson_arr_foreach(dh, hi, hmax, item) {
          yyjson_val *eid = yyjson_obj_get(item, "entry_id"),
                     *dd = yyjson_obj_get(item, "documents");
          if (!yyjson_is_obj(item) || !yyjson_is_uint(eid) ||
              yyjson_get_uint(eid) > tree.count || !yyjson_is_obj(dd)) {
            z = PG_SESSION_CORRUPT;
            break;
          }
          char *dtext = yyjson_val_write(dd, 0, NULL);
          if (!dtext) { z = PG_SESSION_NOMEM; break; }
          z = pg_doc_history_record(&doc_history, &doc_history_count,
                                    yyjson_get_uint(eid), dtext);
          free(dtext);
          if (z != PG_SESSION_OK) break;
        }
      }
    }
    if (z != PG_SESSION_OK) {
      pg_doc_history_clear(&doc_history, &doc_history_count);
      free(parent_path);
      free(name);
      free(approval_events);
      free(text);
      pangu_core_destroy(raw_queues);
      pangu_core_destroy(queues);
      pg_tree_clear(&tree);
      pangu_core_destroy(c);
      yyjson_doc_free(d);
      return z;
    }
    pg_tree_clear(&s->tree);
    s->tree = tree;
    s->policy = policy;
    pangu_core_destroy(s->accepted);
    s->accepted = queues;
    pangu_core_destroy(s->raw_queues);
    s->raw_queues = raw_queues;
    pangu_core_destroy(s->committed);
    free(s->documents);
    s->committed = c;
    s->documents = text;
    free(s->approval_events);
    s->approval_events = approval_events;
    free(s->name);
    s->name = name;
    free(s->parent_path);
    s->parent_path = parent_path;
    s->parent_entry = parent_entry;
    pg_doc_history_clear(&s->doc_history, &s->doc_history_count);
    s->doc_history = doc_history;
    s->doc_capacity = s->doc_history_count = doc_history_count;
    prev = s->seq = yyjson_get_uint(seq);
    yyjson_doc_free(d);
    pos += (n + 1);
  }
  if (diag)
    diag->line = 0;
  return PG_SESSION_OK;
}
pg_session_status pg_session_open(const pg_session_options *o,
                                  pangu_session **out,
                                  pg_session_diagnostic *diag) {
  return pg_session_open_with_storage(o, o ? pg_storage_builtin(o->backend) : NULL,
                                      NULL, out, diag);
}
/* A journal never needs a second session-owned copy. Replay synchronously
 * during the provider's borrowed slice lifetime. */
typedef struct {
  pangu_session *session;
  pg_session_diagnostic *diag;
  int received;
} journal_reader;
static pg_session_status receive_journal(void *ctx, pangu_slice bytes) {
  journal_reader *reader=ctx;
  if (reader->received || !bytes.data || !bytes.len || bytes.len==SIZE_MAX)
    return PG_SESSION_CORRUPT;
  reader->received=1;
  return pg_restore_lines(reader->session,bytes,reader->diag);
}
pg_session_status pg_session_open_with_storage(const pg_session_options *o,
    const pg_storage_service *storage, void *context, pangu_session **out,
    pg_session_diagnostic *diag) {
  if (out)
    *out = NULL;
  if (diag)
    *diag = (pg_session_diagnostic){0};
  if (!out || !o || o->path.len == SIZE_MAX || !storage || storage->size < sizeof(*storage) ||
      !storage->open || !storage->append || !storage->close ||
      (o->backend != PG_STORE_MEMORY &&
       (!o->path.data || !o->path.len ||
        memchr(o->path.data, 0, o->path.len))) ||
      (o->backend == PG_STORE_MEMORY && o->path.len &&
       (!o->path.data || memchr(o->path.data, 0, o->path.len))) ||
      (o->read_only && o->create))
    return PG_SESSION_INVALID;
  pangu_session *s = calloc(1, sizeof(*s));
  if (!s)
    return PG_SESSION_NOMEM;
  s->path = o->path.len ? copy(o->path.data, o->path.len)
                        : copy(":memory:", sizeof(":memory:") - 1);
  s->storage = storage;
  s->storage_context = context;
  s->custom_storage = storage != pg_storage_builtin(o->backend);
  s->readonly = o->read_only;
  if (!s->path) {
    free(s);
    return PG_SESSION_NOMEM;
  }
  static const char empty_log[]="{\"format\":\"pangu.session\",\"version\":2,"
      "\"seq\":0,\"base\":0,\"tree\":{\"leaf\":0,\"nodes\":[]},\"documents\":{}}\n";
  journal_reader reader={s,diag,0};
  void *handle = NULL;
  pg_session_status z = storage->open(context, o,
      (pangu_slice){empty_log,sizeof(empty_log)-1},
      receive_journal, &reader, &handle, diag);
  if (z == PG_SESSION_OK) {
    s->store_handle = handle;
    if (!handle || !reader.received) z = PG_SESSION_CORRUPT;
  }
  if (z == PG_SESSION_OK)
    z = map(pangu_core_fork_messages(s->committed, &s->running));
  if (z != PG_SESSION_OK) {
    pg_session_destroy(s);
    return z;
  }
  if (!s->readonly) {
    z = pg_approval_recover(s);
    if (z != PG_SESSION_OK) {pg_session_destroy(s); return z;}
  }
  *out = s;
  return PG_SESSION_OK;
}
uint64_t pg_session_sequence(const pangu_session *s) {
  return s && !s->closed ? s->seq : 0;
}
const pangu_core *pg_session_messages(const pangu_session *s) {
  return s && !s->closed ? s->committed : NULL;
}
pangu_slice pg_session_documents(const pangu_session *s) {
  return s && !s->closed && s->documents
             ? (pangu_slice){s->documents, strlen(s->documents)}
             : (pangu_slice){0};
}
pg_session_status pg_session_subscribe(pangu_session *s, pg_session_listener fn,
                                       void *ctx, uint64_t *id) {
  if (!s || s->closed || !fn || !id)
    return PG_SESSION_INVALID;
  if (s->listener_count == SIZE_MAX / sizeof(pg_listener) ||
      s->next_listener == UINT64_MAX)
    return PG_SESSION_NOMEM;
  pg_listener *v = realloc(s->listeners, (s->listener_count + 1) * sizeof(*v));
  if (!v)
    return PG_SESSION_NOMEM;
  s->listeners = v;
  *id = ++s->next_listener;
  s->listeners[s->listener_count++] = (pg_listener){*id, fn, ctx};
  return PG_SESSION_OK;
}
pg_session_status pg_session_unsubscribe(pangu_session *s, uint64_t id) {
  if (!s || s->closed)
    return PG_SESSION_INVALID;
  for (size_t i = 0; i < s->listener_count; i++)
    if (s->listeners[i].id == id && s->listeners[i].fn) {
      s->listeners[i].fn = NULL;
      return PG_SESSION_OK;
    }
  return PG_SESSION_NOT_FOUND;
}
pg_session_status pg_session_begin_internal(pangu_session *s) {
  if (s->draft)
    return PG_SESSION_BUSY;
  pg_session_status z = map(pangu_core_fork_messages(s->committed, &s->draft));
  if (z != PG_SESSION_OK)
    return z;
  /* Read-only until a setter supplies a replacement. The session owns
   * both views and permits at most one pending transaction. */
  s->draft_documents = s->documents;
  s->draft_approval_events = s->approval_events;
  s->draft_name = s->name;
  s->draft_doc_history = NULL;
  s->draft_doc_history_count = 0;
  s->borrowed_docs = s->doc_history_count;
  z = pg_tree_clone(&s->tree, &s->draft_tree);
  if (z != PG_SESSION_OK) {
    pg_session_rollback_internal(s);
    return z;
  }
  s->context_changed = 0;
  s->placed_queue = 0;
  s->placed_input = NULL;
  s->draft_policy = s->policy;
  z = pg_queues_clone(pg_queue_source(s), &s->draft_queues);
  if (z != PG_SESSION_OK) {
    pg_session_rollback_internal(s);
    return z;
  }
  z = pg_queues_clone(s->raw_queue_override ? s->raw_queue_override : s->raw_queues,
                       &s->draft_raw_queues);
  if (z != PG_SESSION_OK) {
    pg_session_rollback_internal(s);
    return z;
  }
  return PG_SESSION_OK;
}
pg_session_status pg_session_begin(pangu_session *s) {
  pg_session_status z = check(s);
  return z == PG_SESSION_OK ? pg_session_begin_internal(s) : z;
}
pg_session_status pg_session_append_draft_shared(pangu_session *s,
                                                 const pangu_message *m,
                                                 int shared) {
  uint64_t previous = s->draft_tree.leaf;
  pg_session_status z =
      shared ? pg_tree_append_retain(&s->draft_tree, PG_ENTRY_MESSAGE, m, 0)
             : pg_tree_append(&s->draft_tree, PG_ENTRY_MESSAGE, m, 0);
  if (z != PG_SESSION_OK)
    return z;
  z = pg_input_attach(s, m);
  pg_tree_node *node = &s->draft_tree.nodes[s->draft_tree.count - 1];
  if (z == PG_SESSION_OK)
    z = map(pangu_core_retain_shared(
        s->draft, pangu_core_message_at(node->value, 0)));
  if (z != PG_SESSION_OK) {
    node = &s->draft_tree.nodes[--s->draft_tree.count];
    pangu_core_destroy(node->input);
    pangu_core_destroy(node->value);
    s->draft_tree.leaf = previous;
  }
  return z;
}
pg_session_status pg_session_append_draft(pangu_session *s,
                                          const pangu_message *m) {
  return pg_session_append_draft_shared(s, m, 0);
}
pg_session_status pg_session_append(pangu_session *s, const pangu_message *m) {
  pg_session_status z = check(s);
  return z != PG_SESSION_OK ? z
         : !s->draft        ? PG_SESSION_INVALID
                            : pg_session_append_draft(s, m);
}
pg_session_status pg_session_set_documents(pangu_session *s, pangu_slice json) {
  pg_session_status z = check(s);
  if (z != PG_SESSION_OK)
    return z;
  if (!s->draft || !json.data)
    return PG_SESSION_INVALID;
  yyjson_doc *d = yyjson_read(json.data, json.len, 0);
  if (!d)
    return PG_SESSION_INVALID;
  if (!yyjson_is_obj(yyjson_doc_get_root(d))) {
    yyjson_doc_free(d);
    return PG_SESSION_INVALID;
  }
  char *p = yyjson_write(d, 0, NULL);
  yyjson_doc_free(d);
  if (!p)
    return PG_SESSION_NOMEM;
  return pg_stage_documents(s,p);
}

/* Takes ownership even on failure. Only a changed document needs its own
 * history index. Unchanged snapshots remain owned by the committed view. */
pg_session_status pg_stage_documents(pangu_session *s, char *p) {
  uint64_t id=s->draft_tree.leaf;
  /* Keep the committed index readable until publication. Only stage the
   * new suffix, even for a same-leaf replacement. Reserve index capacity
   * before publication so adoption cannot fail after the file is visible. */
  size_t prefix=s->borrowed_docs;
  if (!s->draft_doc_history_count && prefix &&
      s->doc_history[prefix-1].entry_id==id) --prefix;
  size_t limit=SIZE_MAX/sizeof(pg_doc_snapshot);
  if (prefix>=limit || s->draft_doc_history_count>=limit-prefix) {
    free(p);
    return PG_SESSION_NOMEM;
  }
  size_t need=prefix+s->draft_doc_history_count+1;
  if (need>s->doc_capacity) {
    size_t cap=need<=limit/2 ? need*2 : need;
    pg_doc_snapshot *items=realloc(s->doc_history,cap*sizeof(*items));
    if (!items) { free(p); return PG_SESSION_NOMEM; }
    s->doc_history=items;
    s->doc_capacity=cap;
  }
  pg_session_status z=pg_doc_history_record(&s->draft_doc_history,
                                            &s->draft_doc_history_count,id,p);
  if (z!=PG_SESSION_OK) { free(p); return z; }
  s->borrowed_docs=prefix;
  if (s->draft_documents!=s->documents) free(s->draft_documents);
  s->draft_documents=p;
  s->documents_set=1;
  return PG_SESSION_OK;
}
void pg_session_rollback_internal(pangu_session *s) {
  pangu_core_destroy(s->draft);
  s->draft = NULL;
  if (s->draft_documents != s->documents) free(s->draft_documents);
  s->draft_documents = NULL;
  if (s->draft_approval_events != s->approval_events) free(s->draft_approval_events);
  s->draft_approval_events = NULL;
  if (s->draft_name != s->name) free(s->draft_name);
  s->draft_name = NULL;
  pg_doc_history_clear(&s->draft_doc_history,&s->draft_doc_history_count);
  s->borrowed_docs=0;
  pg_tree_clear(&s->draft_tree);
  pangu_core_destroy(s->draft_queues);
  s->draft_queues = NULL;
  pangu_core_destroy(s->draft_raw_queues);
  s->draft_raw_queues = NULL;
  s->placed_queue = 0;
  s->placed_input = NULL;
  s->context_changed = 0;
  s->documents_set = 0;
}
pg_session_status pg_session_rollback(pangu_session *s) {
  pg_session_status z = check(s);
  if (z != PG_SESSION_OK)
    return z;
  pg_session_rollback_internal(s);
  return PG_SESSION_OK;
}
pg_session_status pg_session_commit_internal(pangu_session *s) {
  if (!s->draft || s->seq == UINT64_MAX)
    return PG_SESSION_INVALID;
  yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
  if (!d)
    return PG_SESSION_NOMEM;
  yyjson_mut_val *r = yyjson_mut_obj(d);
  int notify_docs=s->watches && (s->documents_set || s->draft_documents!=s->documents);
  yyjson_doc *docs=notify_docs ?
      yyjson_read(s->draft_documents, strlen(s->draft_documents), 0) : NULL;
  pg_session_status z = PG_SESSION_NOMEM;
  char *text = NULL;
  pg_notification *commit_event = calloc(1, sizeof(*commit_event)),
                  *context_event = NULL;
  if (s->context_changed)
    context_event = calloc(1, sizeof(*context_event));
  size_t len = 0;
  size_t doc_count=s->borrowed_docs+s->draft_doc_history_count;
  if (!r || (notify_docs && !docs) || !commit_event ||
      (s->context_changed && !context_event))
    goto done;
  if (s->storage == pg_storage_builtin(PG_STORE_MEMORY)) {
    z = PG_SESSION_OK;
    goto adopt;
  }
  yyjson_mut_doc_set_root(d, r);
  if (!yyjson_mut_obj_add_str(d, r, "format", "pangu.session") ||
      !yyjson_mut_obj_add_uint(d, r, "version", 2) ||
      !yyjson_mut_obj_add_uint(d, r, "seq", s->seq + 1))
    goto done;
  if (!yyjson_mut_obj_add_uint(d,r,"base",s->draft_tree.borrowed)) goto done;
  yyjson_mut_val *docs_value=s->draft_documents==s->documents
      ? yyjson_mut_null(d) : yyjson_mut_raw(d,s->draft_documents);
  if (!docs_value || !yyjson_mut_obj_add_val(d,r,"documents",docs_value))
    goto done;
  /* All document and approval strings are canonical output from yyjson,
   * including after restore. Borrow them until the outer write completes. */
  yyjson_mut_val *audit_value=s->draft_approval_events==s->approval_events
      ? yyjson_mut_null(d) : yyjson_mut_raw(d,s->draft_approval_events);
  if (!audit_value || !yyjson_mut_obj_add_val(d, r, "approval_events", audit_value)) goto done;
  yyjson_mut_val *tree=pg_tree_encode(d,&s->draft_tree);
  if (!tree || !yyjson_mut_obj_add_val(d, r, "tree", tree))
    goto done;
  int inherit_queues = queues_default(s->accepted) && queues_default(s->draft_queues);
  int inherit_raw_queues = queues_default(s->raw_queues) &&
                           queues_default(s->draft_raw_queues);
  yyjson_mut_val *queues = inherit_queues ? yyjson_mut_null(d)
                                          : pg_queues_encode(d, s->draft_queues);
  if (!queues || !yyjson_mut_obj_add_val(d, r, "queues", queues))
    goto done;
  yyjson_mut_val *raw_queues = inherit_raw_queues
      ? yyjson_mut_null(d) : pg_queues_encode(d, s->draft_raw_queues);
  if (!raw_queues || !yyjson_mut_obj_add_val(d, r, "original_queues", raw_queues))
    goto done;
  if (s->draft_name && s->draft_name[0] &&
      !yyjson_mut_obj_add_str(d, r, "name", s->draft_name))
    goto done;
  if (s->parent_path && s->parent_path[0]) {
    if (!yyjson_mut_obj_add_str(d, r, "parent_session", s->parent_path) ||
        !yyjson_mut_obj_add_uint(d, r, "parent_entry", s->parent_entry))
      goto done;
  }
  size_t first_doc=s->borrowed_docs;
  if (doc_count>first_doc) {
    yyjson_mut_val *dh = yyjson_mut_arr(d);
    if (!dh)
      goto done;
    for (size_t i = first_doc; i < doc_count; i++) {
      const pg_doc_snapshot *entry=&s->draft_doc_history[i-first_doc];
      yyjson_mut_val *item = yyjson_mut_obj(d),
                     *dv = yyjson_mut_raw(d,entry->documents);
      if (!item || !dv ||
          !yyjson_mut_obj_add_uint(d, item, "entry_id",
                                   entry->entry_id) ||
          !yyjson_mut_obj_add_val(d, item, "documents", dv) ||
          !yyjson_mut_arr_add_val(dh, item))
        goto done;
    }
    if (!dh || !yyjson_mut_obj_add_val(d,r,"doc_history",dh)) goto done;
  }
  yyjson_mut_val *policy = NULL;
  if (same_policy(s->policy, s->draft_policy)) {
    policy = yyjson_mut_null(d);
    if (!policy || !yyjson_mut_obj_add_val(d, r, "compaction_policy", policy))
      goto done;
  } else {
    policy = yyjson_mut_obj(d);
    if (!policy ||
        !yyjson_mut_obj_add_bool(d, policy, "enabled", s->draft_policy.enabled) ||
        !yyjson_mut_obj_add_uint(d, policy, "context_tokens",
                                 s->draft_policy.context_tokens) ||
        !yyjson_mut_obj_add_uint(d, policy, "reserve_tokens",
                                 s->draft_policy.reserve_tokens) ||
        !yyjson_mut_obj_add_uint(d, policy, "keep_recent_tokens",
                                 s->draft_policy.keep_recent_tokens) ||
        !yyjson_mut_obj_add_val(d, r, "compaction_policy", policy))
      goto done;
  }
  text = yyjson_mut_write(d, 0, &len);
  if (!text || len > SIZE_MAX - 2)
    goto done;
  text[len]='\n';
  z=s->storage->append(s->store_handle,(pangu_slice){text,len+1});
  if (z!=PG_SESSION_OK) goto done;
adopt: ;
  size_t first = pangu_core_message_count(s->committed),
         count = pangu_core_message_count(s->draft);
  pangu_core_destroy(s->committed);
  s->committed = s->draft;
  s->draft = NULL;
  int same_docs = notify_docs && !strcmp(s->documents, s->draft_documents);
  if (s->draft_documents != s->documents) free(s->documents);
  s->documents = s->draft_documents;
  s->draft_documents = NULL;
  if (s->draft_approval_events != s->approval_events) free(s->approval_events);
  s->approval_events = s->draft_approval_events;
  s->draft_approval_events = NULL;
  if (s->draft_name != s->name) free(s->name);
  s->name = s->draft_name;
  s->draft_name = NULL;
  for (size_t i=s->borrowed_docs;i<s->doc_history_count;i++)
    free(s->doc_history[i].documents);
  if (s->draft_doc_history_count)
    memcpy(s->doc_history+s->borrowed_docs,s->draft_doc_history,
           s->draft_doc_history_count*sizeof(*s->doc_history));
  s->doc_history_count=doc_count;
  free(s->draft_doc_history);
  s->draft_doc_history=NULL;
  s->draft_doc_history_count=s->borrowed_docs=0;
  pangu_core_destroy(s->accepted);
  s->accepted = s->draft_queues;
  s->draft_queues = NULL;
  pangu_core_destroy(s->raw_queues);
  s->raw_queues = s->draft_raw_queues;
  s->draft_raw_queues = NULL;
  s->placed_queue = 0;
  s->placed_input = NULL;
  s->policy = s->draft_policy;
  /* Transfer the immutable prefix only after storage accepted the commit. */
  if (s->draft_tree.edited_label)
    free(s->tree.nodes[s->draft_tree.edited_label-1].label);
  if (!s->draft_tree.shared_array) free(s->tree.nodes);
  s->draft_tree.borrowed = s->draft_tree.edited_label = 0;
  s->draft_tree.shared_array = 0;
  s->tree = s->draft_tree;
  s->draft_tree = (pg_tree){0};
  int changed = s->context_changed;
  s->context_changed = 0;
  s->seq++;
  if (notify_docs && (!same_docs || s->documents_set))
    pg_document_watches_adopt(s, yyjson_doc_get_root(docs), same_docs);
  s->documents_set = 0;
  commit_event->event =
      (pg_session_event){PG_SESSION_COMMITTED, s->seq, changed ? 0 : first,
                         changed ? count : count - first, NULL};
  if (changed) {
    context_event->event =
        (pg_session_event){PG_SESSION_CONTEXT_CHANGED, s->seq, 0, count, NULL};
    context_event->next = commit_event;
    publish(s, context_event, commit_event);
  } else
    publish(s, commit_event, commit_event);
  commit_event = NULL;
  context_event = NULL;
done:
  free(commit_event);
  free(context_event);
  free(text);
  yyjson_doc_free(docs);
  yyjson_mut_doc_free(d);
  return z;
}
pg_session_status pg_session_commit(pangu_session *s) {
  pg_session_status z = check(s);
  return z == PG_SESSION_OK ? pg_session_commit_internal(s) : z;
}
typedef struct {
  pangu_session *s;
  const pangu_loop_config *config;
  uint64_t *desired_output;
  uint64_t failed_id;
  int *matched;

} bridge;
static int same_slice(pangu_slice, pangu_slice);
pg_session_status pg_session_set_model_router(pangu_session *s,
                                               const pg_model_router *router,
                                               void *ctx) {
  if (!s || s->closed || (router && (router->size < sizeof(*router) || !router->resolve)))
    return PG_SESSION_INVALID;
  if (s->operation || s->running_flag || s->dispatch || s->draft)
    return PG_SESSION_BUSY;
  s->router = router;
  s->router_ctx = router ? ctx : NULL;
  return PG_SESSION_OK;
}
const pg_model_router *pg_session_model_router(const pangu_session *s, void **ctx) {
  if (ctx) *ctx = s && !s->closed ? s->router_ctx : NULL;
  return s && !s->closed ? s->router : NULL;
}

/* Core shares ctx with unrelated hooks. Stack the run binding for nested
 * sessions, leaving the caller's ctx and provider adapters intact. */
static _Thread_local bridge *routing;
pangu_session *pg_driver_session(pangu_core *draft) {
  return routing && routing->s->running == draft ? routing->s : NULL;
}
/* A recovered output is one atomic adoption, never a partially visible prefix
 * which would change the restart key after an interrupted write. */
pangu_status pg_driver_publish(pangu_session *s, const pangu_core *messages,
                               size_t first, pangu_queue_kind kind,
                               size_t offset, size_t queued, const size_t *positions, size_t count) {
  size_t n = pangu_core_message_count(messages);
  if (!routing || routing->s != s || first >= n) return PANGU_INVALID;
  pg_session_status z = pg_session_begin_internal(s);
  if (z != PG_SESSION_OK) { s->run_error = z; return PANGU_MODEL_ERROR; }
  size_t steering = kind == PANGU_STEERING ? queued : 0;
  if (queued) z = pg_queues_consume(s,kind,queued);
  if (z == PG_SESSION_OK && count) z = pg_queues_consume(s,PANGU_STEERING,count);
  size_t cursor = 0;
  for (size_t i = first; i < n && z == PG_SESSION_OK; ++i) {
    const pangu_message *m = pangu_core_message_at(messages, i);
    s->placed_queue = i-first >= offset && i-first-offset < queued;
    s->placed_input = s->placed_queue ?
        pangu_core_queue_at(s->raw_queues,kind,i-first-offset) : NULL;
    if (cursor < count && positions[cursor] == i) {
      s->placed_queue = 1;
      s->placed_input = pangu_core_queue_at(s->raw_queues,PANGU_STEERING,steering+cursor++);
    }
    if (z == PG_SESSION_OK) z = pg_session_append_draft(s, m);
  }
  if (z == PG_SESSION_OK) z = pg_session_commit_internal(s);
  if (z != PG_SESSION_OK) {
    pg_session_rollback_internal(s);
    s->run_error = z;
    return PANGU_MODEL_ERROR;
  }
  for (size_t i = first; i < n; ++i) {
    pangu_event e = {.kind=PANGU_MESSAGE_END,.message=pangu_core_message_at(messages,i)};
    const pangu_loop_config *cfg = routing->config;
    if (cfg->event) cfg->event(cfg->ctx, s->running, &e);
    emit(s, (pg_session_event){PG_SESSION_LIVE, s->seq, 0, 0, &e});
  }
  return PANGU_OK;
}
typedef struct {
  pangu_request_update_sink sink;
  void *out;
  int submitted;
  pangu_status status;
  char *provider, *id, *json;
  size_t provider_len, id_len, json_len;
} route_stage;

static pangu_status resolve_route(void *ctx, const pangu_request_update *prior) {
  route_stage *stage = ctx;
  if (stage->submitted++ || !prior)
    return stage->status = PANGU_INVALID;
  pangu_session *s = routing->s;
  const pangu_loop_config *cfg = routing->config;
  pangu_request_update u = *prior;
  pg_route_request q = {
      .owner = s->running,
      .messages = u.fields & PANGU_UPDATE_CONTEXT ? u.context : s->running,
      .selection = u.fields & PANGU_UPDATE_MODEL ? u.model : cfg->model_config,
      .thinking = u.fields & PANGU_UPDATE_THINKING ? u.thinking_level : cfg->thinking_level,
      .reason = PG_ROUTE_CONTINUATION};
  if (!q.messages && !s->compaction_core) return stage->status = PANGU_INVALID;
  if (s->compaction_core) {
    q.owner = s->compaction_core;
    q.messages = s->committed;
    q.reason = PG_ROUTE_DIRECT;
  } else if (routing->failed_id) {
    q.failed = pangu_core_message_at(s->tree.nodes[routing->failed_id - 1].value, 0);
    q.reason = PG_ROUTE_RETRY;
    routing->failed_id = 0;
  } else {
    for (size_t i = pangu_core_message_count(q.messages); i; --i) {
      pangu_role role = pangu_core_message_at(q.messages, i - 1)->role;
      if (role == PANGU_ASSISTANT) break;
      if (role == PANGU_USER) { q.reason = PG_ROUTE_USER; break; }
    }
  }
  pangu_slice provider = q.selection.provider, id = q.selection.id;
  if (pangu_core_is_cancelled(q.owner)) return stage->status = PANGU_CANCELLED;
  if (q.reason != PG_ROUTE_DIRECT)
    q.state_json = pg_session_route_state(s, provider, id);
  pg_route_result result = {.model = q.selection, .thinking = q.thinking};
  stage->status = s->router->resolve(s->router_ctx, &q, &result);
  if (stage->status != PANGU_OK) return stage->status;
  if (pangu_core_is_cancelled(q.owner)) return stage->status = PANGU_CANCELLED;
  u.fields |= PANGU_UPDATE_MODEL | PANGU_UPDATE_THINKING;
  u.model = result.model;
  u.thinking_level = result.thinking;
  stage->status = stage->sink(stage->out, &u);
  pangu_slice json = result.state_json;
  if (q.reason != PG_ROUTE_DIRECT && stage->status == PANGU_OK && json.len && !same_slice(q.state_json, json)) {
    if (!json.data || !provider.data || !id.data) return stage->status = PANGU_INVALID;
    stage->provider = copy(provider.data, stage->provider_len = provider.len);
    stage->id = copy(id.data, stage->id_len = id.len);
    stage->json = copy(json.data, stage->json_len = json.len);
    if (!stage->provider || !stage->id || !stage->json)
      return stage->status = PANGU_NOMEM;
  }
  return stage->status;
}
static pangu_status prepare_route(void *ctx, pangu_core *core,
                                  pangu_request_update_sink sink, void *out) {
  const pangu_loop_config *cfg = routing->config;
  route_stage stage = {.sink = sink, .out = out};
  pangu_status z = PANGU_OK;
  if (cfg->prepare_request_update)
    z = cfg->prepare_request_update(ctx, core, resolve_route, &stage);
  else if (cfg->prepare_request)
    z = cfg->prepare_request(ctx, core);
  if (z == PANGU_OK && !stage.submitted)
    z = resolve_route(&stage, &(pangu_request_update){0});
  if (z == PANGU_OK) z = stage.status;
  if (z == PANGU_OK && pangu_core_is_cancelled(core)) z = PANGU_CANCELLED;
  if (z == PANGU_OK && stage.json) {
    pangu_session *s = routing->s;
    s->run_error = pg_commit_route(s, (pangu_slice){stage.provider, stage.provider_len},
        (pangu_slice){stage.id, stage.id_len}, (pangu_slice){stage.json, stage.json_len});
    if (s->run_error != PG_SESSION_OK)
      z = s->run_error == PG_SESSION_NOMEM ? PANGU_NOMEM : PANGU_INVALID;
  }
  free(stage.provider);
  free(stage.id);
  free(stage.json);
  return z;
}
pangu_status pg_run_summary(pangu_session *s, pangu_core *core,
                            const pangu_message *question, pangu_loop_config *cfg) {
  if (!s->router) return pangu_core_run(core, question, 1, cfg);
  bridge *previous = routing;
  bridge b = {.s = s, .config = cfg};
  routing = &b;
  pangu_loop_config routed = *cfg;
  routed.prepare_request_update = prepare_route;
  pangu_status z = pangu_core_run(core, question, 1, &routed);
  routing = previous;
  return z;
}
static void core_event(void *ctx, pangu_core *core, const pangu_event *e) {
  bridge *b = ctx;
  pangu_session *s = b->s;
  if (s->run_error != PG_SESSION_OK)
    return;
  if (e->kind == PANGU_MESSAGE_START && e->message &&
      e->message->role == PANGU_USER)
    s->recovery_attempted = 0;
  if (e->kind == PANGU_MESSAGE_END && e->message &&
      e->message->role == PANGU_ASSISTANT) {
    if (e->message->stop_reason != PANGU_ERROR &&
        e->message->stop_reason != PANGU_LENGTH)
      s->recovery_attempted = 0;
    *b->desired_output = 0;
    const pangu_model_config *model = pangu_core_active_model(core);
    *b->matched = model && same_slice(model->id, e->message->model) &&
                  same_slice(model->provider, e->message->provider);
    if (model && model->metadata_json.data && model->metadata_json.len) {
      yyjson_read_err error;
      yyjson_doc *d =
          yyjson_read_opts((char *)model->metadata_json.data,
                           model->metadata_json.len, 0, NULL, &error);
      if (!d && error.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION) {
        s->run_error = PG_SESSION_NOMEM;
        pangu_core_cancel(core);
        return;
      }
      yyjson_val *v =
          d ? yyjson_obj_get(yyjson_doc_get_root(d), "maxTokens") : NULL;
      if (yyjson_is_uint(v))
        *b->desired_output = yyjson_get_uint(v);
      yyjson_doc_free(d);
    }
  }
  if (e->kind == PANGU_MESSAGE_END && e->message) {
    size_t running_count = pangu_core_message_count(core);
    int shared = running_count &&
                 pangu_core_message_at(core, running_count - 1) == e->message;
    pg_session_status z = pg_session_begin_internal(s);
    if (z == PG_SESSION_OK)
      z = pg_queues_place(s, e->message);
    if (z == PG_SESSION_OK)
      z = pg_session_append_draft_shared(s, e->message, shared);
    if (z == PG_SESSION_OK)
      z = pg_session_commit_internal(s);
    if (z != PG_SESSION_OK) {
      pg_session_rollback_internal(s);
      s->run_error = z;
      pangu_core_cancel(core);
      return;
    }
  }
  if (b->config->event)
    b->config->event(b->config->ctx, core, e);
  emit(s, (pg_session_event){PG_SESSION_LIVE, s->seq, 0, 0, e});
}
static pg_session_status run_once(pangu_session *s,
                                  const pangu_message *prompts, size_t count,
                                  const pangu_loop_config *cfg,
                                  uint64_t *desired_output, uint64_t failed_id, int *matched) {
  pg_session_status z;
  if (cfg->prepare_next_turn_update &&
      (pangu_core_queue_count(s->accepted, PANGU_STEERING) ||
       pangu_core_queue_count(s->accepted, PANGU_FOLLOW_UP)))
    return PG_SESSION_INVALID;
  pangu_core *next = NULL;
  z = map(pangu_core_fork_messages(s->committed, &next));
  if (z != PG_SESSION_OK)
    return z;
  for (int k = PANGU_STEERING; k <= PANGU_FOLLOW_UP; k++) {
    pangu_queue_mode mode;
    pangu_core_get_queue_mode(s->accepted, (pangu_queue_kind)k, &mode);
    pangu_core_queue_mode(next, (pangu_queue_kind)k, mode);
    for (size_t i = 0;
         i < pangu_core_queue_count(s->accepted, (pangu_queue_kind)k); i++) {
      z = map(pangu_core_enqueue(
          next, (pangu_queue_kind)k,
          pangu_core_queue_at(s->accepted, (pangu_queue_kind)k, i)));
      if (z != PG_SESSION_OK) {
        pangu_core_destroy(next);
        return z;
      }
    }
  }
  pangu_core_destroy(s->running);
  s->running = next;
  s->running_flag = 1;
  s->prepared_hook = cfg->prepare_next_turn_update != NULL;
  s->run_error = PG_SESSION_OK;
  *matched = 0;
  bridge b = {s, cfg, desired_output, failed_id, matched};
  uint64_t id;
  pangu_status c = pangu_core_subscribe(next, core_event, &b, &id);
  if (c == PANGU_OK) {
    pangu_loop_config config = *cfg;
    config.event = NULL;
    bridge *previous = routing;
    routing = &b;
    if (s->router) config.prepare_request_update = prepare_route;
    if (!config.prepare_next_turn_update && s->refresh_declarations)
      config.prepare_next_turn_update = s->refresh_declarations;
    s->driver_active = 1;
    c = s->driver.run
        ? s->driver.run(s->driver.context, next, prompts, count, &config)
        : pangu_core_run(next, prompts, count, &config);
    s->driver_active = 0;
    routing = previous;
    pangu_core_unsubscribe(next, id);
  }
  s->running_flag = 0;
  s->prepared_hook = 0;
  return s->run_error != PG_SESSION_OK ? s->run_error : map(c);
}
pg_session_status pg_session_set_context_classifier(
    pangu_session *s, const pg_context_classifier *classifier, void *ctx) {
  if (!s || s->closed ||
      (classifier && (classifier->size < sizeof(*classifier) ||
                      !classifier->is_context_overflow ||
                      !classifier->is_recoverable_length)))
    return PG_SESSION_INVALID;
  if (s->operation || s->running_flag || s->dispatch || s->draft)
    return PG_SESSION_BUSY;
  s->classifier = classifier;
  s->classifier_ctx = classifier ? ctx : NULL;
  return PG_SESSION_OK;
}
const pg_context_classifier *
pg_session_context_classifier(const pangu_session *s, void **ctx) {
  if (ctx)
    *ctx = s && !s->closed ? s->classifier_ctx : NULL;
  return s && !s->closed ? s->classifier : NULL;
}
static int same_slice(pangu_slice a, pangu_slice b) {
  return a.len == b.len &&
         (!a.len || (a.data && b.data && !memcmp(a.data, b.data, a.len)));
}
static pangu_status recovery_kind(pangu_session *s, const pangu_message *m,
                                  int matched, size_t capacity,
                                  uint64_t desired_output, int *kind) {
  *kind = 0;
  if (!m || m->role != PANGU_ASSISTANT || m->stop_reason == PANGU_ABORTED ||
      !matched)
    return PANGU_OK;
  /* Match source JS Number arithmetic; cache_write is not context input. */
  double input = (double)m->usage.input + (double)m->usage.cache_read;
  int overflow = 0;
  if (s->classifier) {
    pangu_status status = s->classifier->is_context_overflow(
        s->classifier_ctx, m, capacity, &overflow);
    if (status != PANGU_OK)
      return status;
  } else
    overflow = (m->stop_reason == PANGU_STOP && input > (double)capacity) ||
               (m->stop_reason == PANGU_LENGTH && !m->usage.output &&
                input >= (double)capacity * 0.99);
  int truncated = s->classifier
                      ? s->classifier->is_recoverable_length(s->classifier_ctx,
                                                             m, desired_output)
                      : (m->stop_reason == PANGU_LENGTH && desired_output &&
                         (double)m->usage.output < (double)desired_output);
  if (overflow && m->stop_reason == PANGU_STOP)
    *kind = 1; /* Completed reply must not be replayed. */
  else if ((overflow && (m->stop_reason == PANGU_ERROR ||
                         m->stop_reason == PANGU_LENGTH)) ||
           (truncated && m->stop_reason == PANGU_LENGTH))
    *kind = 2;
  return PANGU_OK;
}
/* The outer operation owns the recovery budget and cancellation across the
 * settled Core, omission commit, summarization, and fresh Core continuation. */
pg_session_status pg_session_run(pangu_session *s, const pangu_message *prompts,
                                 size_t count, const pangu_loop_config *cfg) {
  return pg_session_run_attempt(s, prompts, count, cfg, 0);
}
pg_session_status pg_session_run_attempt(pangu_session *s, const pangu_message *prompts,
                                         size_t count, const pangu_loop_config *cfg,
                                         uint64_t failed_id) {
  pg_session_status z = check(s);
  if (z != PG_SESSION_OK)
    return z;
  if (!cfg || s->draft)
    return PG_SESSION_INVALID;
  s->operation = 1;
  s->cancel_requested = s->recovery_attempted = 0;
  if (s->policy.enabled && pg_compaction_available(s) &&
      pg_session_context_tokens(s) >=
          s->policy.context_tokens - s->policy.reserve_tokens) {
    z = pg_session_compact_internal(s, s->policy.keep_recent_tokens, cfg);
    if (z != PG_SESSION_OK || s->cancel_requested)
      goto done;
  }
  uint64_t desired_output = 0;
  int matched;
  z = run_once(s, prompts, count, cfg, &desired_output, failed_id, &matched);
  while (s->policy.enabled && pg_compaction_available(s) && !s->cancel_requested &&
         (z == PG_SESSION_OK || z == PG_SESSION_CORE_ERROR)) {
    pangu_core *view = NULL;
    uint64_t *ids = NULL;
    pg_session_status projected = pg_tree_project(&s->tree, &view, &ids);
    if (projected != PG_SESSION_OK) {
      z = projected;
      break;
    }
    size_t total = pangu_core_message_count(view), assistant_index = total;
    /* Source tracks the last assistant independently of trailing tool results.
     * A finish hook may settle a truncated tool turn after results commit. */
    while (assistant_index &&
           pangu_core_message_at(view, assistant_index - 1)->role !=
               PANGU_ASSISTANT)
      assistant_index--;
    const pangu_message *last =
        assistant_index ? pangu_core_message_at(view, assistant_index - 1)
                        : NULL;
    int kind = 0;
    pangu_status classified = recovery_kind(
        s, last, matched, s->policy.context_tokens, desired_output, &kind);
    uint64_t target = assistant_index ? ids[assistant_index - 1] : 0;
    free(ids);
    pangu_core_destroy(view);
    if (s->cancel_requested) {
      z = PG_SESSION_CANCELLED;
      break;
    }
    if (classified != PANGU_OK) {
      z = classified == PANGU_NOMEM ? PG_SESSION_NOMEM : PG_SESSION_CORE_ERROR;
      break;
    }
    if (!kind || (kind == 2 && s->recovery_attempted))
      break;
    pg_session_status original = z;
    if (kind == 2) {
      s->recovery_attempted = 1;
      z = pg_session_omit_attempt(s, target);
      if (z != PG_SESSION_OK || s->cancel_requested)
        break;
    }
    uint64_t before = s->tree.leaf;
    z = pg_session_compact_internal(s, s->policy.keep_recent_tokens, cfg);
    if (z != PG_SESSION_OK || s->cancel_requested)
      break;
    if (kind == 1) {
      z = original;
      if (!pangu_core_queue_count(s->accepted, PANGU_STEERING) &&
          !pangu_core_queue_count(s->accepted, PANGU_FOLLOW_UP))
        break; /* Preserve completed reply; only accepted new input continues.
                */
    } else if (s->tree.leaf == before) {
      z = original;
      break; /* No usable cut: no uncompressed automatic retry. */
    }
    desired_output = 0;
    z = run_once(s, NULL, 0, cfg, &desired_output, kind == 2 ? target : 0, &matched);
  }
done:
  if (s->cancel_requested && z == PG_SESSION_OK)
    z = PG_SESSION_CANCELLED;
  s->operation = 0;
  return z;
}
int pg_session_is_cancelled(const pangu_session *s) {
  return s && !s->closed && ((s->operation && s->cancel_requested) ||
         (s->running_flag && pangu_core_is_cancelled(
             s->compaction_core ? s->compaction_core : s->running)));
}
void pg_session_attach_driver(pangu_session *s, pg_execution_driver driver) {
  s->driver = driver;
}
void pg_session_cancel(pangu_session *s) {
  if (!s || s->closed)
    return;
  if (s->operation)
    s->cancel_requested = 1;
  if (s->running_flag) {
    pangu_core_cancel(s->compaction_core ? s->compaction_core : s->running);
    if (s->driver_active && s->driver.cancel && !s->compaction_core) {
      s->driver_active = 0;
      s->driver.cancel(s->driver.context, s->running);
      s->driver_active = 1;
    }
  }
  else if (!s->dispatch)
    pg_session_rollback_internal(s);
}
pg_session_status pg_session_close(pangu_session *s) {
  if (!s)
    return PG_SESSION_INVALID;
  if (s->closed)
    return PG_SESSION_OK;
  if (s->dispatch || s->running_flag || s->operation)
    return PG_SESSION_BUSY;
  pg_session_rollback_internal(s);
  s->closed = 1;
  pg_document_watches_close(s);
  emit(s, (pg_session_event){PG_SESSION_CLOSED, s->seq, 0, 0, NULL});
  if (s->store_handle) {
    s->storage->close(s->store_handle);
    s->store_handle = NULL;
  }
  return PG_SESSION_OK;
}
void pg_session_destroy(pangu_session *s) {
  if (!s || s->dispatch || s->running_flag || s->operation)
    return;
  pg_session_close(s);
  pangu_core_destroy(s->committed);
  pangu_core_destroy(s->running);
  pangu_core_destroy(s->accepted);
  pangu_core_destroy(s->raw_queues);
  pg_tree_clear(&s->draft_tree);
  pg_tree_clear(&s->tree);
  free(s->path);
  free(s->documents);
  free(s->approval_events);
  free(s->name);
  free(s->parent_path);
  pg_doc_history_clear(&s->doc_history, &s->doc_history_count);
  free(s->listeners);
  free(s);
}
