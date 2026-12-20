#include "../../examples/agent/embedded.h"
#include "slices.h"
#include <assert.h>
#include <pangu/agent/session.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define S(x) ((pangu_slice){x, sizeof(x) - 1})
static pangu_message message(const char *text, pangu_content *c) {
  *c = (pangu_content){.kind = PANGU_TEXT, .data = {text, strlen(text)}};
  return (pangu_message){.role = PANGU_USER, .content = c, .content_count = 1};
}
static int commits, live, closed;
static void observe(void *ctx, pangu_session *s, const pg_session_event *e) {
  (void)ctx;
  if (e->kind == PG_SESSION_COMMITTED) {
    commits++;
    assert(pg_session_sequence(s) == e->sequence);
    assert(pg_session_begin(s) == PG_SESSION_BUSY);
  }
  if (e->kind == PG_SESSION_LIVE) {
    live++;
    if (e->live->kind == PANGU_MESSAGE_END)
      assert(pangu_core_message_count(pg_session_messages(s)) >= 1);
  }
  if (e->kind == PG_SESSION_CLOSED)
    closed++;
}
static pangu_status model(void *ctx, pangu_core *core, pangu_model_sink sink,
                          void *data) {
  (void)ctx;
  assert(pangu_core_message_count(core) > 0);
  pangu_content c = {.kind = PANGU_TEXT, .data = S("saved reply")};
  pangu_message m = {.role = PANGU_ASSISTANT,
                     .content = &c,
                     .content_count = 1,
                     .stop_reason = PANGU_STOP};
  return sink(data, &m, 1);
}
static void storage(pg_session_backend backend) {
  const char *path =
      backend == PG_STORE_JSONL ? "agent-test.jsonl" : "agent-test.sqlite";
  remove(path);
  pg_session_options o = {{path, strlen(path)}, backend, 0, 0};
  pg_session_diagnostic d;
  pangu_session *s = NULL;
  assert(pg_session_open(&o, &s, &d) == PG_SESSION_NOT_FOUND);
  assert(!s);
  FILE *f = fopen(path, "rb");
  assert(!f);
  o.create = 1;
  assert(pg_session_open(&o, &s, &d) == PG_SESSION_OK);
  uint64_t id;
  commits = live = closed = 0;
  assert(pg_session_subscribe(s, observe, NULL, &id) == PG_SESSION_OK);
  pangu_content c;
  pangu_message m = message("你好\n世界", &c);
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_append(s, &m) == PG_SESSION_OK);
  assert(pg_session_set_documents(
             s, S("{\"title\":\"会话\",\"nested\":[1,true]}")) ==
         PG_SESSION_OK);
  assert(pangu_core_message_count(pg_session_messages(s)) == 0);
  assert(commits == 0);
  assert(pg_session_commit(s) == PG_SESSION_OK);
  assert(commits == 1);
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_append(s, &m) == PG_SESSION_OK);
  pg_session_cancel(s);
  assert(pg_session_commit(s) == PG_SESSION_INVALID);
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_append(s, &m) == PG_SESSION_OK);
  assert(pg_session_close(s) == PG_SESSION_OK);
  assert(closed == 1);
  pg_session_destroy(s);
  o.create = 0;
  o.read_only = 1;
  assert(pg_session_open(&o, &s, &d) == PG_SESSION_OK);
  assert(pg_session_sequence(s) == 1);
  assert(pangu_core_message_count(pg_session_messages(s)) == 1);
  const pangu_message *r = pangu_core_message_at(pg_session_messages(s), 0);
  assert(r->content[0].data.len == c.data.len);
  assert(!memcmp(r->content[0].data.data, c.data.data, c.data.len));
  assert(slice_contains(pg_session_documents(s), "title"));
  assert(pg_session_begin(s) == PG_SESSION_READ_ONLY);
  pg_session_destroy(s);
  o.read_only = 0;
  assert(pg_session_open(&o, &s, &d) == PG_SESSION_OK);
  assert(pg_session_subscribe(s, observe, NULL, &id) == PG_SESSION_OK);
  pangu_loop_config cfg = {.model = model};
  assert(pg_session_run(s, &m, 1, &cfg) == PG_SESSION_OK);
  assert(pangu_core_message_count(pg_session_messages(s)) == 3);
  assert(live > 0);
  pg_session_destroy(s);
  assert(pg_session_open(&o, &s, &d) == PG_SESSION_OK);
  assert(pangu_core_message_count(pg_session_messages(s)) == 3);
  assert(pg_session_sequence(s) == 3);
  pg_session_destroy(s);
  if (backend == PG_STORE_JSONL) {
    f = fopen(path, "ab");
    assert(f);
    fputs("{truncated", f);
    fclose(f);
    assert(pg_session_open(&o, &s, &d) == PG_SESSION_CORRUPT);
    assert(!s && d.line == 5);
  }
  remove(path);
}
static void embedded(pg_session_backend backend) {
  const char *file = backend == PG_STORE_JSONL ? "host.jsonl" : "host.sqlite";
  pangu_slice path = {file, strlen(file)};
  int failure = pg_example_embedded_check(backend, path);
  if (failure) fprintf(stderr, "embedded.c line %d failed\n", failure);
  assert(!failure);
  assert(pg_example_embedded_check(backend, path) != 0);
  pg_session_options o = {path, backend, 0, 1};
  pangu_session *saved = NULL;
  assert(!pg_session_open(&o, &saved, NULL));
  assert(pangu_core_message_count(pg_session_messages(saved)) >= 4);
  pg_session_destroy(saved);
  assert(!remove(file));
}
typedef struct {
  pangu_session *session;
  pg_document_watch *watch;
  int calls;
} watch_fixture;

static void write_docs(pangu_session *s, pangu_slice value) {
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_set_documents(s, value) == PG_SESSION_OK);
  assert(pg_session_commit(s) == PG_SESSION_OK);
}

static pg_session_status on_document(void *ctx, uint64_t seq, pangu_slice value) {
  watch_fixture *f = ctx;
  assert(pg_document_watch_poll(f->watch, NULL) == PG_SESSION_BUSY);
  if (++f->calls == 1) {
    assert(seq == 3 && value.len == 1 && value.data[0] == '2');
    write_docs(f->session, S("{\"x\":3}"));
    write_docs(f->session, S("{\"x\":null}"));
    assert(value.data[0] == '2');
  } else if (f->calls == 2) {
    assert(seq == 5 && value.len == 4 && !memcmp(value.data, "null", 4));
    write_docs(f->session, S("{}"));
    write_docs(f->session, S("{\"x\":4}"));
  } else {
    assert(f->calls == 3 && seq == 6 && !value.data && !value.len);
  }
  return PG_SESSION_OK;
}

static pg_session_status failed_watch(void *ctx, uint64_t seq, pangu_slice value) {
  (void)ctx;
  (void)seq;
  assert(value.len);
  return PG_SESSION_IO;
}

static pg_session_status release_watch(void *ctx, uint64_t seq, pangu_slice value) {
  (void)seq;
  pg_document_watch_destroy(ctx);
  assert(value.len == 1 && value.data[0] == '4');
  return PG_SESSION_OK;
}

static void watch_documents(pg_session_backend backend) {
  const char *path = backend == PG_STORE_JSONL ? "watch.jsonl" : "watch.db";
  if (backend != PG_STORE_MEMORY) remove(path);
  pg_session_options o = {.backend = backend, .create = 1};
  if (backend != PG_STORE_MEMORY) o.path = (pangu_slice){path, strlen(path)};
  pangu_session *s = NULL;
  assert(!pg_session_open(&o, &s, NULL));
  watch_fixture f = {.session = s};
  assert(pg_session_watch_document(s, S("x"), &f.watch) == PG_SESSION_NOT_FOUND);
  assert(!f.watch && !pg_session_sequence(s));
  write_docs(s, S("{\"x\":0}"));
  assert(!pg_session_watch_document(s, S("x"), &f.watch));
  pg_document_watch *broken = NULL;
  assert(!pg_session_watch_document(s, S("x"), &broken));
  assert(!pg_document_watch_start(broken, failed_watch, NULL));
  write_docs(s, S("{\"x\":1}"));
  write_docs(s, S("{\"x\":2}"));
  uint64_t seq;
  pangu_slice initial = pg_document_watch_value(f.watch, &seq);
  assert(seq == 1 && initial.len == 1 && initial.data[0] == '0');
  assert(!pg_document_watch_start(f.watch, on_document, &f));
  assert(pg_document_watch_start(f.watch, on_document, &f) == PG_SESSION_INVALID);
  assert(!f.calls && pg_document_watch_poll(broken, NULL) == PG_SESSION_IO);
  pg_document_watch_destroy(broken);
  int delivered = 0;
  for (int i = 1; i <= 3; i++) {
    assert(!pg_document_watch_poll(f.watch, &delivered));
    assert(delivered && f.calls == i);
  }
  assert(pg_document_watch_poll(f.watch, &delivered) == PG_SESSION_NOT_FOUND && !delivered);
  pg_document_watch_destroy(f.watch);
  assert(!pg_session_watch_document(s, S("x"), &f.watch));
  assert(!pg_document_watch_start(f.watch, release_watch, f.watch));
  assert(!pg_session_begin(s));
  assert(!pg_session_set_documents(s, S("{}")));
  assert(!pg_session_rollback(s));
  assert(!pg_document_watch_poll(f.watch, &delivered) && !delivered);
  write_docs(s, S("{\"x\":4}"));
  assert(!pg_document_watch_poll(f.watch, &delivered) && delivered);
  assert(!pg_session_watch_document(s, S("x"), &f.watch));
  write_docs(s, S("{}"));
  pg_session_destroy(s);
  assert(pg_document_watch_poll(f.watch, NULL) == PG_SESSION_CANCELLED);
  pg_document_watch_stop(f.watch);
  pg_document_watch_destroy(f.watch);
  if (backend != PG_STORE_MEMORY) assert(!remove(path));
}

int main(void) {
  watch_documents(PG_STORE_MEMORY);
  watch_documents(PG_STORE_JSONL);
  watch_documents(PG_STORE_SQLITE);
  embedded(PG_STORE_JSONL);
  embedded(PG_STORE_SQLITE);
  storage(PG_STORE_JSONL);
  storage(PG_STORE_SQLITE);
  puts("agent storage/core: 2 backends; "
       "save/reopen/readonly/rollback/corruption/live/tool cancellation/recovery passed");
  return 0;
}
