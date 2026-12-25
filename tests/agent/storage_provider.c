/* Public SDK only. The host owns a journal across session lifetimes. */
#include <pangu/agent/session.h>
#include <pangu/agent/tree.h>
#include <pangu/agent/approval.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
static pg_session_status replay_lines(pg_storage_receive receive, void *target,
                                      const char *bytes, size_t length) {
  size_t pos = 0;
  while (pos < length) {
    const char *end = memchr(bytes + pos, '\n', length - pos);
    if (!end) return PG_SESSION_CORRUPT;
    size_t n = (size_t)(end - (bytes + pos)) + 1;
    pg_session_status z = receive(target, (pangu_slice){bytes + pos, n});
    if (z != PG_SESSION_OK) return z;
    pos += n;
  }
  return pos ? PG_SESSION_OK : PG_SESSION_CORRUPT;
}
typedef struct journal {
  struct journal *branch;
  char *bytes;
  size_t length;
  int fail, closes;
  const char *path;
} journal;
static pg_session_status append_record(void *handle, pangu_slice bytes) {
  journal *s = handle;
  if (s->fail) return PG_SESSION_IO;
  assert(bytes.len && bytes.data[bytes.len-1]=='\n' && !memchr(bytes.data,'\n',bytes.len-1));
  size_t n=s->length+bytes.len;
  char *p=malloc(n+1);
  if (!p) return PG_SESSION_NOMEM;
  if (s->length) memcpy(p,s->bytes,s->length);
  memcpy(p+s->length,bytes.data,bytes.len);
  p[n]=0;
  if (s->path) {
    FILE *f = fopen(s->path, "wb");
    assert(f && fwrite(p,1,n,f) == n && !fclose(f));
  }
  free(s->bytes);
  s->bytes = p;
  s->length = n;
  return PG_SESSION_OK;
}
static pg_session_status load(void *ctx, const pg_session_options *o,
    pangu_slice initial, pg_storage_receive receive, void *target,
    void **out, pg_session_diagnostic *diag) {
  (void)diag;
  journal *s = ctx;
  if (o->path.len == 4 && !memcmp(o->path.data, "fork", 4)) {
    assert(s->branch);
    s = s->branch;
  }
  if (!o->create && s->path && !s->bytes) {
    FILE *f = fopen(s->path, "rb");
    assert(f && !fseek(f,0,SEEK_END));
    long n = ftell(f);
    assert(n > 0);
    rewind(f);
    s->bytes = malloc(s->length = (size_t)n);
    assert(s->bytes && fread(s->bytes,1,s->length,f) == s->length && !fclose(f));
  }
  if (o->create) {
    assert(!s->bytes);
    pg_session_status z = append_record(s, initial);
    if (z != PG_SESSION_OK) return z;
  }
  pg_session_status z = replay_lines(receive, target, s->bytes, s->length);
  if (z == PG_SESSION_OK) *out = s;
  else s->closes++; /* Open owns cleanup when replay rejects the journal. */
  return z;
}
static void close_journal(void *handle) { ((journal *)handle)->closes++; }
static const pg_storage_service external = {sizeof(external), load, append_record, close_journal};
#ifdef TEST_APP
#include <pangu/agent/app.h>
#include <pangu/agent/storage.h>
#include <pangu/agent/compaction.h>
static pg_status install(pg_scope *scope, const void *config, size_t size) {
  if (!config || size != sizeof(journal *)) return PG_INVALID;
  journal *record;
  memcpy(&record, config, size);
  return pg_service_register(scope, PG_NAME(PG_STORAGE_SERVICE), PG_STORAGE_ABI,
                             &external, record);
}
static pangu_status request(void *ctx, pangu_core *owner, const pangu_core *input,
                            pangu_model_sink sink, void *target) {
  (void)ctx;
  (void)owner;
  assert(pangu_core_message_count(input));
  pangu_content text = {.kind=PANGU_TEXT, .data={"reply",5}};
  pangu_message msg = {.role=PANGU_ASSISTANT, .content=&text, .content_count=1,
                       .stop_reason=PANGU_STOP};
  return sink(target,&msg,1);
}
static int generated, released, fail_summary;
static void release_window(void *ctx) { (void)ctx; ++released; }
static pg_session_status window(void *ctx, const pangu_session *session,
    const pangu_core *view, const uint64_t *ids, size_t keep,
    const pangu_loop_config *cfg, pg_compaction_result *out) {
  (void)ctx; (void)session; (void)keep; (void)cfg;
  assert(pangu_core_message_count(view) == 4);
  ++generated;
  out->first_kept = ids[2];
  out->summary = (pangu_slice){"custom summary",14};
  out->release = release_window;
  return fail_summary ? PG_SESSION_NOMEM : PG_SESSION_OK;
}
static pg_status strategy(pg_scope *scope, const void *config, size_t size) {
  (void)config; (void)size;
  static const pg_compaction_service service = {sizeof(service), window};
  return pg_service_register(scope, PG_NAME(PG_COMPACTION_SERVICE),
                             PG_COMPACTION_ABI, &service, NULL);
}
static void application(void) {
  const pg_plugin backend = {.abi=PANGU_SERVICES_ABI, .size=sizeof(backend),
                             .name=PG_NAME("test.journal"), .apply=install};
  journal branch = {0}, record = {.branch=&branch}, *ptr = &record;
  const pg_plugin compactor = {.abi=PANGU_SERVICES_ABI, .size=sizeof(compactor),
                               .name=PG_NAME("test.window"), .apply=strategy};
  pg_app_plugin choice[] = {{&backend, &ptr, sizeof(ptr)}, {&compactor, NULL, 0}};
  pg_session_options options = {{0}, PG_STORE_MEMORY, 1, 0};
  pg_agent_app *app = NULL;
  assert(pg_agent_app_open(&options, choice, 2, &app) == PG_OK);
  pangu_content text = {.kind=PANGU_TEXT, .data={"prompt",6}};
  pangu_message msg = {.role=PANGU_USER, .content=&text, .content_count=1};
  pangu_loop_config cfg = {.request=request};
  assert(pg_agent_app_run(app, &msg, 1, &cfg) == PG_SESSION_OK);
  pg_agent_app_close(app);
  assert(record.closes == 1 && record.length);
  options.create = 0;
  assert(pg_agent_app_open(&options, choice, 2, &app) == PG_OK);
  assert(pangu_core_message_count(pg_session_messages(pg_agent_app_session(app))) == 2);
  assert(pg_agent_app_run(app, &msg, 1, &cfg) == PG_SESSION_OK);
  pangu_session *s = pg_agent_app_session(app);
  uint64_t seq = pg_session_sequence(s), leaf = pg_session_leaf(s);
  pg_session_fork_options fork_opts = {.target={{"fork",4}, PG_STORE_MEMORY, 1, 0}};
  branch.fail = 1;
  assert(pg_agent_app_fork(app, &fork_opts, NULL) == PG_SESSION_IO);
  assert(!branch.bytes && !branch.closes && pg_session_sequence(s) == seq);
  branch.fail = 0;
  assert(pg_agent_app_fork(app, &fork_opts, NULL) == PG_SESSION_OK);
  assert(branch.bytes && branch.closes == 1 && pg_agent_app_session(app) == s);
  pg_agent_app *other = NULL;
  fork_opts.target.create = 0;
  assert(pg_agent_app_open(&fork_opts.target, choice, 2, &other) == PG_OK);
  assert(pangu_core_message_count(pg_session_messages(pg_agent_app_session(other))) == 4);
  pg_agent_app_close(other);
  assert(branch.closes == 2);
  free(branch.bytes);
  fail_summary = 1;
  assert(pg_session_compact(s, 1, &cfg) == PG_SESSION_NOMEM);
  fail_summary = 0;
  record.fail = 1;
  assert(pg_session_compact(s, 1, &cfg) == PG_SESSION_IO);
  assert(pg_session_sequence(s) == seq && pg_session_leaf(s) == leaf);
  assert(generated == 2 && released == 2);
  pg_agent_app_close(app);
  assert(record.closes == 2);
  record.fail = 0;
  assert(pg_agent_app_open(&options, choice, 2, &app) == PG_OK);
  s = pg_agent_app_session(app);
  assert(pg_session_sequence(s) == seq && pg_session_leaf(s) == leaf);
  assert(pg_session_compact(s, 1, &cfg) == PG_SESSION_OK);
  assert(pg_session_sequence(s) == seq+1 && generated == 3 && released == 3);
  pg_agent_app_close(app);
  assert(record.closes == 3);
  free(record.bytes);
}
#endif
static pangu_content prompt = {.kind=PANGU_TEXT, .data={"hello",5}};
static const pangu_message user = {.role=PANGU_USER, .content=&prompt, .content_count=1};
static int crash;
static pg_session_status answer(void *ctx, pangu_session *s, uint64_t id,
    const pg_approval_question *q, pg_approval_outcome *out) {
  (void)ctx; (void)q;
  assert(id && pg_session_approval_pending(s) == id);
  if (crash) _Exit(73);
  pg_session_cancel(s);
  *out = PG_APPROVAL_ALLOWED_ONCE;
  return PG_SESSION_OK;
}
static pangu_status ask(void *ctx, pangu_core *owner, const pangu_core *input,
    pangu_model_sink sink, void *target) {
  (void)owner; (void)input; (void)sink; (void)target;
  pg_approval_question q = {{"write",5},{"call",4},{"reason",6}};
  pg_approval_outcome decision;
  assert(pg_session_approval_request(ctx,&q,answer,NULL,&decision)==PG_SESSION_OK);
  assert(decision==PG_APPROVAL_CANCELLED);
  return PANGU_CANCELLED;
}
typedef struct { uint64_t id; int count; } audit_state;
static pg_session_status audit(void *ctx, const pg_approval_event *event) {
  audit_state *state = ctx;
  if (!state->count) state->id = event->id;
  assert(event->id && event->id == state->id && event->decided == state->count);
  if (event->decided) assert(event->outcome == PG_APPROVAL_CANCELLED);
  ++state->count;
  return PG_SESSION_OK;
}
/* A third-party journal receives one revision per successful transaction. */
static void exercise(const char *path, int resume, const pg_storage_service *service) {
  journal record = {.path=path}, copy = {0};
  pg_session_options opts = {{0}, PG_STORE_MEMORY, !resume, 0};
  pg_session_manager *m;
  uint64_t id, child;
  assert(pg_session_manager_create(&m)==PG_SESSION_OK);
  assert(pg_session_manager_open_with_storage(m,&opts,service,&record,&id,NULL)==PG_SESSION_OK);
  pangu_session *s = pg_session_manager_active(m);
  if (!resume) {
    crash = path != NULL;
    pangu_loop_config cfg = {.ctx=s,.request=ask};
    assert(pg_session_run(s,&user,1,&cfg)==PG_SESSION_CANCELLED);
    assert(!crash);
  }
  audit_state state = {0};
  assert(pg_session_approval_events(s,audit,&state)==PG_SESSION_OK && state.count==2);
  assert(pg_session_approval_reply(s,state.id,PG_APPROVAL_ALLOWED_ONCE)==PG_SESSION_NOT_FOUND);
  uint64_t leaf = pg_session_leaf(s), seq = pg_session_sequence(s);
  size_t original = pangu_core_message_count(pg_session_messages(s));
  assert(original == (resume ? 1u : 2u));
  assert(leaf && !pg_session_approval_pending(s));
  record.fail = 1;
  assert(pg_session_enqueue(s,PANGU_FOLLOW_UP,&user)==PG_SESSION_IO);
  assert(pg_session_queue_count(s,PANGU_FOLLOW_UP)==0);
  assert(pg_session_switch(s,0)==PG_SESSION_IO);
  assert(pg_session_sequence(s)==seq && pg_session_leaf(s)==leaf);
  record.fail = 0;
  assert(pg_session_enqueue(s,PANGU_FOLLOW_UP,&user)==PG_SESSION_OK);
  assert(pg_session_switch(s,0)==PG_SESSION_OK);
  assert(pg_session_begin(s)==PG_SESSION_OK && pg_session_append(s,&user)==PG_SESSION_OK);
  assert(pg_session_commit(s)==PG_SESSION_OK);
  uint64_t alternate = pg_session_leaf(s);
  assert(alternate > leaf);
  pg_session_fork_options fork_opts = {.target={{0},PG_STORE_MEMORY,1,0},
                                       .at_entry=leaf,.copy_queues=1};
  assert(pg_session_manager_fork_with_storage(m,id,&fork_opts,NULL,&copy,&child,NULL)==PG_SESSION_INVALID);
  assert(!child && pg_session_manager_active(m)==s);
  record.branch = &copy;
  fork_opts.target.path = (pangu_slice){"fork",4};
  copy.fail = 1;
  assert(pg_session_manager_fork(m,id,&fork_opts,&child,NULL)==PG_SESSION_IO);
  assert(!child && !copy.bytes && pg_session_manager_active(m)==s);
  copy.fail = 0;
  assert(pg_session_manager_fork(m,id,&fork_opts,&child,NULL)==PG_SESSION_OK);
  pg_session_manager_destroy(m);
  assert(record.closes==1 && copy.closes==1);
  opts.create = 0;
  assert(pg_session_open_with_storage(&opts,service,&copy,&s,NULL)==PG_SESSION_OK);
  state = (audit_state){0};
  assert(pg_session_approval_events(s,audit,&state)==PG_SESSION_OK && !state.count);
  assert(pg_session_queue_count(s,PANGU_FOLLOW_UP)==1);
  assert(pangu_core_message_count(pg_session_messages(s))==original);
  pg_session_destroy(s);
  assert(pg_session_open_with_storage(&opts,service,&record,&s,NULL)==PG_SESSION_OK);
  assert(pg_session_leaf(s)==alternate && pg_session_queue_count(s,PANGU_FOLLOW_UP)==1);
  assert(pg_session_switch(s,leaf)==PG_SESSION_OK);
  pg_session_destroy(s);
  {
    char *base=strstr(record.bytes,"\"seq\":1,\"base\":0");
    assert(base);
    base[strlen("\"seq\":1,\"base\":")]='1';
    pg_session_diagnostic diag={0};
    assert(pg_session_open_with_storage(&opts,service,&record,&s,&diag)==PG_SESSION_CORRUPT);
    assert(!s && diag.line==2);
  }
  free(record.bytes);
  free(copy.bytes);
}
int main(int argc, char **argv) {
  if (argc == 3) {
    exercise(argv[2],!strcmp(argv[1],"resume"),&external);
    return 0;
  }
  exercise(NULL,0,&external);
#ifdef TEST_APP
  application();
#endif
#ifdef EXPECT_SQLITE
  assert(pg_storage_builtin(PG_STORE_SQLITE));
#else
  assert(!pg_storage_builtin(PG_STORE_SQLITE));
#endif
  pg_session_options o = {{0}, PG_STORE_MEMORY, 1, 0};
  pangu_session *s = NULL;
  assert(pg_session_open(&o, &s, NULL) == PG_SESSION_OK);
  pg_session_destroy(s);
  o.create = 0;
  assert(pg_session_open(&o, &s, NULL) == PG_SESSION_NOT_FOUND && !s);
  journal record = {0};
  o.create = 1;
  assert(pg_session_open_with_storage(&o, &external, &record, &s, NULL) == PG_SESSION_OK);
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_set_documents(s, (pangu_slice){"{\"a\":1}", 7}) == PG_SESSION_OK);
  assert(pg_session_sequence(s) == 0);
  assert(pg_session_commit(s) == PG_SESSION_OK);
  assert(pg_session_sequence(s) == 1);
  record.fail = 1;
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_set_documents(s, (pangu_slice){"{}", 2}) == PG_SESSION_OK);
  assert(pg_session_commit(s) == PG_SESSION_IO);
  assert(pg_session_sequence(s) == 1 && pg_session_documents(s).len == 7);
  pg_session_destroy(s);
  o.create = 0;
  assert(pg_session_open_with_storage(&o, &external, &record, &s, NULL) == PG_SESSION_OK);
  assert(pg_session_sequence(s) == 1 && pg_session_documents(s).len == 7);
  pg_session_destroy(s);
  record.bytes[0] = '!';
  assert(pg_session_open_with_storage(&o, &external, &record, &s, NULL) == PG_SESSION_CORRUPT);
  assert(!s && record.closes == 3);
  free(record.bytes);
  return 0;
}
