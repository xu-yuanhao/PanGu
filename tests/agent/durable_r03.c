/* R03 acceptance tests: Durable persistent execution plugin.
 * Covers: Memory/JSONL/SQLite backends (+ pangu_session PG_STORE_MEMORY),
 * requestId dedup, inbox/abort, Generation/Tool phases, retry/backoff,
 * beforeTool/afterTool hooks, nested tool memoization, host plugin registration,
 * and REAL process termination (_exit) + reopen at all 4 R03 boundaries:
 * ADMISSION, MODEL_REQUEST, TOOL_INTENT (unsafe vs safe replay), OUTPUT_COMMIT. */
#include <assert.h>
#include <pangu/agent/durable.h>
#include <pangu/agent/session.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

#define SL(s) ((pangu_slice){(s), sizeof(s) - 1})

static int slice_eq(pangu_slice a, const char *b) {
  size_t n = strlen(b);
  return a.len == n && (!n || (a.data && !memcmp(a.data, b, n)));
}

static void rm_file(const char *p) {
  uv_fs_t r;
  uv_fs_unlink(NULL, &r, p, NULL);
  uv_fs_req_cleanup(&r);
}

typedef struct {
  uint64_t now;
} fake_clock;
static uint64_t read_clock(void *ctx) { return ((fake_clock *)ctx)->now; }

typedef struct {
  int model_calls;
  int fail_429_once;
  int emit_tool_call;
  const char *tool_name;
  const char *tool_args;
} script_model;

static pangu_status scripted_model(void *ctx, pangu_core *owner,
                                   const pangu_core *request,
                                   pangu_model_event_sink sink,
                                   void *sink_ctx) {
  (void)owner;
  script_model *sm = ctx;
  sm->model_calls++;
  pangu_assistant_event start = {.kind = PANGU_ASSISTANT_START};
  if (sm->fail_429_once && sm->model_calls == 1) {
    pangu_content c = {.kind = PANGU_TEXT, .data = SL("rate limited")};
    pangu_message m = {.role = PANGU_ASSISTANT,
                       .content = &c,
                       .content_count = 1,
                       .stop_reason = PANGU_ERROR,
                       .error = SL("HTTP 429 rate limit exceeded"),
                       .usage = {.input = 5, .output = 1, .total = 6}};
    assert(sink(sink_ctx, &m, &start) == PANGU_OK);
    pangu_assistant_event err = {.kind = PANGU_ASSISTANT_ERROR,
                                 .reason = PANGU_ERROR};
    return sink(sink_ctx, &m, &err);
  }
  /* Check if last message is already a TOOL_RESULT -> emit final text answer */
  size_t n = pangu_core_message_count(request);
  int after_tool =
      n > 0 && pangu_core_message_at(request, n - 1)->role == PANGU_TOOL_RESULT;
  if (sm->emit_tool_call && !after_tool) {
    pangu_content tc = {
        .kind = PANGU_TOOL_CALL,
        .id = SL("call_1"),
        .name = {sm->tool_name, strlen(sm->tool_name)},
        .data = {sm->tool_args, strlen(sm->tool_args)}};
    pangu_message m = {.role = PANGU_ASSISTANT,
                       .content = &tc,
                       .content_count = 1,
                       .stop_reason = PANGU_TOOL_USE,
                       .usage = {.input = 10, .output = 4, .total = 14, .total_cost = 0.01}};
    assert(sink(sink_ctx, &m, &start) == PANGU_OK);
    pangu_assistant_event done = {.kind = PANGU_ASSISTANT_DONE,
                                  .reason = PANGU_TOOL_USE};
    return sink(sink_ctx, &m, &done);
  }
  pangu_content c = {.kind = PANGU_TEXT, .data = SL("final-answer")};
  pangu_message m = {.role = PANGU_ASSISTANT,
                     .content = &c,
                     .content_count = 1,
                     .stop_reason = PANGU_STOP,
                     .usage = {.input = 15, .output = 5, .total = 20, .total_cost = 0.02}};
  assert(sink(sink_ctx, &m, &start) == PANGU_OK);
  pangu_assistant_event done = {.kind = PANGU_ASSISTANT_DONE,
                                .reason = PANGU_STOP};
  return sink(sink_ctx, &m, &done);
}

typedef struct {
  int executions;
  pg_durable *nested_owner;
} tool_counter;

static pangu_status counter_tool(void *ctx, pangu_core *core,
                                 const pangu_content *call,
                                 pangu_tool_sink sink, void *sink_ctx) {
  (void)core;
  (void)call;
  tool_counter *tc = ctx;
  tc->executions++;
  char buf[64];
  int n = snprintf(buf, sizeof(buf), "ran#%d", tc->executions);
  pangu_content c = {.kind = PANGU_TEXT, .data = {buf, (size_t)n}};
  pangu_message m = {.role = PANGU_TOOL_RESULT, .content = &c, .content_count = 1};
  return sink(sink_ctx, &m, 1);
}

static pangu_status rich_tool(void *ctx, pangu_core *core,
                              const pangu_content *call,
                              pangu_tool_sink sink, void *out) {
  (void)core;
  (void)call;
  ((tool_counter *)ctx)->executions++;
  char data[] = "AQID";
  pangu_content blocks[] = {
      {.kind = PANGU_IMAGE, .mime_type = SL("image/png"), .data = {data, 4}},
      {.kind = PANGU_TEXT, .data = SL("ran#1")},
      {.kind = PANGU_TEXT, .data = SL("tail")}};
  pangu_message m = {.role = PANGU_TOOL_RESULT, .content = blocks,
                     .content_count = 3, .structured_json = SL("[1,2]"),
                     .details_json = SL("{\"x\":1}"),
                     .nested_calls_json = SL("{\"c0\":{}}")};
  pangu_status z = sink(out, &m, 1);
  data[0] = 'X';
  return z;
}

static void check_rich(const pangu_message *m, const char *id, const char *text) {
  assert(m && m->role == PANGU_TOOL_RESULT && !m->is_error);
  assert(slice_eq(m->tool_call_id, id) && m->content_count == 3);
  assert(m->content[0].kind == PANGU_IMAGE);
  assert(slice_eq(m->content[0].mime_type, "image/png"));
  assert(slice_eq(m->content[0].data, "AQID"));
  assert(slice_eq(m->content[1].data, text));
  assert(slice_eq(m->content[2].data, "tail"));
  assert(slice_eq(m->structured_json, "[1,2]"));
  assert(slice_eq(m->details_json, "{\"x\":1}"));
  assert(slice_eq(m->nested_calls_json, "{\"c0\":{}}"));
}

static pg_durable_status rich_hook(void *ctx, uint64_t task,
                                    const pangu_content *call,
                                    const pangu_message *result,
                                    char **replacement, int *error) {
  (void)ctx;
  (void)task;
  if (slice_eq(call->id, "failure")) {
    assert(*error);
    return PG_DURABLE_OK;
  }
  assert(!*error);
  if (slice_eq(call->name, "outer_tool")) {
    check_rich(result, "call_1", "ran#1");
    *replacement = malloc(sizeof("patched"));
    assert(*replacement);
    memcpy(*replacement, "patched", sizeof("patched"));
  }
  return PG_DURABLE_OK;
}

typedef struct {
  pangu_tool_sink sink;
  void *ctx;
} pending_call;

typedef struct {
  pending_call calls[8];
  int starts, releases, pumps;
} async_case;

static pangu_status async_start(void *ctx, pangu_core *core,
                                const pangu_content *call, pangu_tool_sink sink,
                                void *out, void **handle) {
  async_case *a = ctx;
  assert(!core && call && a->starts < 8);
  pending_call *p = &a->calls[a->starts++];
  *p = (pending_call){sink, out};
  *handle = p;
  return slice_eq(call->id, "failure") ? PANGU_TOOL_ERROR : PANGU_OK;
}

static void async_release(void *ctx, void *handle) {
  pending_call *p = handle;
  assert(p->sink);
  p->sink = NULL;
  ((async_case *)ctx)->releases++;
}

static pangu_status async_pump(void *ctx, pangu_core *core) {
  async_case *a = ctx;
  assert(!core);
  if (++a->pumps == 1) return PANGU_OK; /* progress only */
  if (a->pumps == 3) return PANGU_CANCELLED;
  assert(a->starts == 3 && !a->releases);
  tool_counter counter = {0};
  /* Not FIFO or LIFO. All three callbacks run in one pump. */
  int order[] = {1, 2, 0};
  for (int i = 0; i < 3; ++i) {
    pending_call p = a->calls[order[i]];
    assert(!rich_tool(&counter, NULL, NULL, p.sink, p.ctx));
  }
  return PANGU_OK;
}

static void exercise_parallel(pg_durable *d, uint64_t id) {
  pangu_content call = {.kind = PANGU_TOOL_CALL, .name = SL("async"),
                        .id = SL("async-id"), .data = SL("{}")};
  pangu_slice key;
  const pangu_message *m;
  assert(!pg_durable_nested_start(d, id, SL("a"), &call));
  assert(pg_durable_nested_start(d, id, SL("a"), &call) == PG_DURABLE_BUSY);
  assert(!pg_durable_nested_start(d, id, SL("b"), &call));
  assert(!pg_durable_nested_start(d, id, SL("c"), &call));
  assert(pg_durable_nested_next(d, id, &key, &m) == PG_DURABLE_BUSY);
  const char *order[] = {"b", "c", "a"};
  for (int i = 0; i < 3; ++i) {
    assert(!pg_durable_nested_next(d, id, &key, &m));
    assert(slice_eq(key, order[i]));
    check_rich(m, "async-id", "ran#1");
  }
  assert(pg_durable_nested_next(d, id, &key, &m) == PG_DURABLE_NOT_FOUND);
  assert(!pg_durable_nested_start(d, id, SL("a"), &call));
  assert(!pg_durable_nested_next(d, id, &key, &m));
  assert(slice_eq(key, "a"));
  assert(!pg_durable_nested_start(d, id, SL("cancel"), &call));
  assert(!pg_durable_nested_cancel(d, id, SL("cancel")));
  assert(!pg_durable_nested_start(d, id, SL("stop1"), &call));
  assert(!pg_durable_nested_start(d, id, SL("stop2"), &call));
  assert(pg_durable_nested_next(d, id, &key, &m) == PG_DURABLE_CANCELLED);
  assert(!m && !key.len);
  assert(!pg_durable_nested_release(d, id));
  call.id = SL("failure");
  assert(!pg_durable_nested_start(d, id, SL("failed-start"), &call));
  assert(!pg_durable_nested_next(d, id, &key, &m) && m->is_error);
  call.id = SL("async-id");
  assert(!pg_durable_nested_start(d, id, SL("auto-release"), &call));
}

static pangu_status outer_nested_tool(void *ctx, pangu_core *core,
                                      const pangu_content *call,
                                      pangu_tool_sink sink, void *sink_ctx) {
  (void)core;
  (void)call;
  tool_counter *tc = ctx;
  tc->executions++;
  uint64_t tid = pg_durable_active_tool_task(tc->nested_owner);
  assert(tid != 0);
  pangu_content inner = {
      .kind = PANGU_TOOL_CALL,
      .id = SL("nested_1"),
      .name = SL("inner_tool"),
      .data = SL("{}")};
  const pangu_message *result = NULL;
  assert(pg_durable_execute_nested_tool_result(tc->nested_owner, tid, SL("step-a"),
                                               &inner, &result) == PG_DURABLE_OK);
  check_rich(result, "nested_1", "ran#1");
  exercise_parallel(tc->nested_owner, tid);
  return sink(sink_ctx, result, 1);
}

typedef enum { WRITE_OK, WRITE_ERROR, WRITE_CANCEL, WRITE_ABORT, WRITE_HOOK_ERROR } write_mode;
typedef struct {
  pg_durable *d;
  write_mode mode;
  int crash;
  uint64_t tid;
} store_case;

static void expect_store(pg_durable *d, uint64_t cid, const char *json) {
  pangu_slice state;
  assert(pg_durable_codemode_store(d, cid, &state) == PG_DURABLE_OK);
  assert(slice_eq(state, json));
}

static pangu_status write_private(void *ctx, pangu_core *owner,
                                  const pangu_content *call,
                                  pangu_tool_sink sink, void *out) {
  (void)owner;
  (void)call;
  store_case *s = ctx;
  s->tid = pg_durable_active_tool_task(s->d);
  assert(s->tid);
  assert(pg_durable_stage_codemode_store(s->d, s->tid, SL("[]")) == PG_DURABLE_INVALID);
  pangu_slice value = s->mode == WRITE_OK ? SL("{\"private\":\"42\"}")
                                          : SL("{\"private\":\"99\"}");
  assert(pg_durable_stage_codemode_store(s->d, s->tid, value) == PG_DURABLE_OK);
  expect_store(s->d, 1, s->mode == WRITE_OK ? "{}" : "{\"private\":\"42\"}");
#ifndef _WIN32
  if (s->crash == 1) {
    /* Force another snapshot while the write is still speculative. */
    uint64_t unrelated;
    assert(pg_durable_create_conversation(s->d, 0, &unrelated) == PG_DURABLE_OK);
    _exit(99);
  }
#endif
  if (s->mode == WRITE_ABORT) {
    /* This also persists a checkpoint while the rejected draft is live. */
    assert(pg_durable_cancel_task(s->d, s->tid, SL("stop")) == PG_DURABLE_OK);
    assert(pg_durable_stage_codemode_store(s->d, s->tid, value) == PG_DURABLE_CANCELLED);
  }
  pangu_content block = {.kind = PANGU_TEXT, .data = SL("public")};
  pangu_message m = {.role = PANGU_TOOL_RESULT, .content = &block,
                     .content_count = 1, .is_error = s->mode == WRITE_ERROR};
  pangu_status z = sink(out, &m, 1);
  return s->mode == WRITE_CANCEL ? PANGU_CANCELLED : z;
}

static pg_durable_status reject_write(void *ctx, uint64_t task,
                                       const pangu_content *call,
                                       const pangu_message *result,
                                       char **replacement, int *error) {
  (void)task;
  (void)call;
  (void)result;
  (void)replacement;
  if (((store_case *)ctx)->mode == WRITE_HOOK_ERROR) *error = 1;
  return PG_DURABLE_OK;
}

#ifndef _WIN32
static void stop_after_store(void *ctx, pg_durable_boundary boundary, uint64_t id) {
  store_case *s = ctx;
  if (boundary == PG_BOUNDARY_OUTPUT_COMMIT && s->tid && s->tid == id)
    _exit(99);
}
#endif

static void test_private_store(pg_durable_backend backend, const char *path,
                               int crash) {
  rm_file(path);
  pg_durable_options opt = {.path = {path, strlen(path)}, .backend = backend,
                            .create = 1};
  store_case s = {.crash = crash};
#ifndef _WIN32
  if (crash == 2) {
    opt.on_boundary = stop_after_store;
    opt.on_boundary_ctx = &s;
  }
#endif
  uint64_t other = 0;
  for (int mode = WRITE_OK; mode <= WRITE_HOOK_ERROR; ++mode) {
    s.mode = (write_mode)mode;
    assert(pg_durable_open(&opt, &s.d) == PG_DURABLE_OK);
    if (opt.create) {
      assert(pg_durable_create_conversation(s.d, 0, &other) == PG_DURABLE_OK);
      opt.create = 0;
    }
    expect_store(s.d, other, "{}");
    script_model sm = {.emit_tool_call = 1, .tool_name = "codemode", .tool_args = "{}"};
    pangu_loop_config loop = {.request_events = scripted_model,
                              .has_request_ctx = 1, .request_ctx = &sm};
    pg_durable_tool tool = {.tool = {.name = SL("codemode"), .ctx = &s,
                                     .execute = write_private}};
    pg_durable_tool_hooks hooks = {.ctx = &s, .after_tool = reject_write};
    assert(pg_durable_set_execution(s.d, &loop, &tool, 1, &hooks) == PG_DURABLE_OK);
    pangu_content block = {.kind = PANGU_TEXT, .data = SL("go")};
    pangu_message user = {.role = PANGU_USER, .content = &block, .content_count = 1};
    pg_durable_submission_draft draft = {.message = &user};
    uint64_t sid;
    assert(pg_durable_submit(s.d, 1, &draft, &sid) == PG_DURABLE_OK);
    assert(pg_durable_drain(s.d) == PG_DURABLE_OK);
    expect_store(s.d, 1, "{\"private\":\"42\"}");
    expect_store(s.d, other, "{}");
    assert(pg_durable_stage_codemode_store(s.d, s.tid, SL("{}")) == PG_DURABLE_BUSY);
    const pangu_core *messages = pg_durable_messages(s.d, 1);
    const pangu_message *result =
        pangu_core_message_at(messages, pangu_core_message_count(messages) - 2);
    assert(result->role == PANGU_TOOL_RESULT && result->is_error == (mode != WRITE_OK));
    assert(!result->details_json.len && !result->structured_json.len);
    assert(slice_eq(result->content[0].data, mode == WRITE_CANCEL || mode == WRITE_ABORT
                                                ? "tool cancelled" : "public"));
    pg_durable_destroy(s.d);
  }
  assert(pg_durable_open(&opt, &s.d) == PG_DURABLE_OK);
  expect_store(s.d, 1, "{\"private\":\"42\"}");
  pg_durable_destroy(s.d);
  rm_file(path);
}

#ifndef _WIN32
static void test_store_boundary(pg_durable_backend backend, const char *path) {
  for (int crash = 1; crash <= 2; ++crash) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
      test_private_store(backend, path, crash);
      _exit(1);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 99);
    pg_durable_options opt = {.backend = backend, .path = {path, strlen(path)}};
    pg_durable *d = NULL;
    assert(pg_durable_open(&opt, &d) == PG_DURABLE_OK);
    const pangu_core *messages = pg_durable_messages(d, 1);
    if (crash == 1) {
      expect_store(d, 1, "{}");
      assert(pangu_core_message_count(messages) == 2);
    } else {
      expect_store(d, 1, "{\"private\":\"42\"}");
      assert(pangu_core_message_count(messages) == 3);
      const pangu_message *m = pangu_core_message_at(messages, 2);
      assert(m->role == PANGU_TOOL_RESULT && slice_eq(m->content[0].data, "public"));
    }
    pg_durable_destroy(d);
    rm_file(path);
  }
}
#endif

static void test_session_memory_backend(void) {
  pg_session_options opt = {.backend = PG_STORE_MEMORY, .create = 1};
  pangu_session *s = NULL;
  assert(pg_session_open(&opt, &s, NULL) == PG_SESSION_OK);
  pangu_content c = {.kind = PANGU_TEXT, .data = SL("mem-msg")};
  pangu_message u = {.role = PANGU_USER, .content = &c, .content_count = 1};
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_append(s, &u) == PG_SESSION_OK);
  assert(pg_session_commit(s) == PG_SESSION_OK);
  assert(pangu_core_message_count(pg_session_messages(s)) == 1);
  pg_session_destroy(s);
}

#ifndef _WIN32
static void stop_at_nested_intent(void *ctx, pg_durable_boundary boundary,
                                  uint64_t id) {
  (void)id;
  if (boundary == PG_BOUNDARY_TOOL_INTENT && ++*(int *)ctx == 2)
    _exit(99);
}
#endif

static void test_dedup_inbox_retry_and_nested(pg_durable_backend backend,
                                               const char *path, int crash) {
  if (path) rm_file(path);
  fake_clock clk = {.now = 1000};
  pg_durable_options opt = {
      .backend = backend, .path = {path, path ? strlen(path) : 0},
      .create = 1,
      .max_model_retries = 2,
      .retry_base_delay_ms = 500,
      .clock = read_clock,
      .clock_ctx = &clk};
#ifndef _WIN32
  int intents = 0;
  if (crash) {
    opt.on_boundary = stop_at_nested_intent;
    opt.on_boundary_ctx = &intents;
  }
#else
  (void)crash;
#endif
  pg_durable *d = NULL;
  assert(pg_durable_open(&opt, &d) == PG_DURABLE_OK);

  script_model sm = {.fail_429_once = 1,
                     .emit_tool_call = 1,
                     .tool_name = "outer_tool",
                     .tool_args = "{}"};
  async_case batch = {0};
  tool_counter outer_cnt = {.nested_owner = d}, inner_cnt = {0};
  pg_durable_tool tools[] = {
      {.tool = {.name = SL("outer_tool"),
                .execute = outer_nested_tool,
                .ctx = &outer_cnt},
       .replay = PG_TOOL_REPLAY_SAFE},
      {.tool = {.name = SL("inner_tool"),
                .execute = rich_tool,
                .ctx = &inner_cnt},
       .replay = PG_TOOL_REPLAY_UNSAFE},
      {.tool = {.name = SL("async"), .start = async_start,
                .release = async_release, .ctx = &batch},
       .replay = PG_TOOL_REPLAY_SAFE}};
  pangu_loop_config lcfg = {.request_events = scripted_model,
                            .has_request_ctx = 1,
                            .request_ctx = &sm};
  lcfg.ctx = &batch;
  lcfg.pump = async_pump;
  pg_durable_tool_hooks hooks = {.after_tool = rich_hook};
  assert(pg_durable_set_execution(d, &lcfg, tools, 3, &hooks) == PG_DURABLE_OK);

  pangu_content u1c = {.kind = PANGU_TEXT, .data = SL("hi")};
  pangu_message u1 = {.role = PANGU_USER, .content = &u1c, .content_count = 1};
  pg_durable_submission_draft dr1 = {.request_id = SL("req-001"),
                                     .message = &u1};
  uint64_t sid1 = 0, sid1_dup = 0;
  assert(pg_durable_submit(d, 1, &dr1, &sid1) == PG_DURABLE_OK);
  /* Duplicate requestId must return exact same submission ID without double-write */
  assert(pg_durable_submit(d, 1, &dr1, &sid1_dup) == PG_DURABLE_OK);
  assert(sid1 == sid1_dup);
  assert(pangu_core_message_count(pg_durable_messages(d, 1)) == 1);

  /* Busy rejection + queued submission abort */
  pg_durable_submission_draft dr_rej = {
      .message = &u1, .when_busy = PG_DURABLE_WHEN_BUSY_REJECT};
  uint64_t unused = 0;
  assert(pg_durable_submit(d, 1, &dr_rej, &unused) == PG_DURABLE_BUSY);

  pangu_content u2c = {.kind = PANGU_TEXT, .data = SL("queued-to-abort")};
  pangu_message u2 = {.role = PANGU_USER, .content = &u2c, .content_count = 1};
  pg_durable_submission_draft dr_q = {
      .message = &u2, .when_busy = PG_DURABLE_WHEN_BUSY_FOLLOW_UP};
  uint64_t sid_q = 0;
  assert(pg_durable_submit(d, 1, &dr_q, &sid_q) == PG_DURABLE_OK);
  pg_durable_abort_result ares = PG_ABORT_NOT_FOUND;
  assert(pg_durable_submission_abort(d, sid_q, &ares) == PG_DURABLE_OK);
  assert(ares == PG_ABORT_ABORTED);
  pg_durable_submission_record srec = {0};
  assert(pg_durable_submission_get(d, sid_q, &srec) == PG_DURABLE_OK);
  assert(srec.status == PG_SUBMISSION_UNANSWERED &&
         slice_eq(srec.reason, "aborted"));

  /* Drain hits 429 retryable error -> sleeps until 1000 + 500 = 1500 */
  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  assert(pg_durable_next_wake_ms(d) == 1500);
  assert(sm.model_calls == 1);

  /* Advance clock -> wake -> completes tool + nested call + final answer! */
  clk.now = 1500;
  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  assert(pg_durable_next_wake_ms(d) == 0);
  assert(batch.starts == 8 && batch.releases == 8 && batch.pumps == 3);
  assert(outer_cnt.executions == 1 && inner_cnt.executions == 1);
  assert(pg_durable_submission_get(d, sid1, &srec) == PG_DURABLE_OK);
  assert(srec.status == PG_SUBMISSION_DONE);
  /* Verify nested call memoization: calling execute_nested_tool again with same
   * key returns cached "ran#1" without re-executing inner_tool! */
  uint64_t outer_tid = 0;
  for (size_t i = 0; i < pg_durable_task_count(d); i++) {
    pg_durable_task_info ti = {0};
    assert(pg_durable_task_at(d, i, &ti) == PG_DURABLE_OK);
    if (slice_eq(ti.kind, "pi.tool") && ti.owner_task_id == srec.generation_task_id)
      outer_tid = ti.id;
  }
  assert(outer_tid != 0);
  pangu_content inner = {.kind = PANGU_TOOL_CALL,
                         .id = SL("nested_1"),
                         .name = SL("inner_tool"),
                         .data = SL("{}")};
  if (path) {
    pg_durable_destroy(d);
    opt.create = 0;
    /* No tool registrations on reopen: the nested result must be durable. */
    assert(pg_durable_open(&opt, &d) == PG_DURABLE_OK);
  }
  const pangu_message *result = NULL;
  assert(pg_durable_execute_nested_tool_result(d, outer_tid, SL("step-a"),
                                               &inner, &result) == PG_DURABLE_OK);
  check_rich(result, "nested_1", "ran#1");
  pangu_content async_call = {.kind = PANGU_TOOL_CALL, .name = SL("async"),
                              .id = SL("async-id"), .data = SL("{}")};
  assert(!pg_durable_execute_nested_tool_result(d, outer_tid, SL("b"),
                                                &async_call, &result));
  check_rich(result, "async-id", "ran#1");
  const pangu_core *messages = pg_durable_messages(d, 1);
  check_rich(pangu_core_message_at(messages, pangu_core_message_count(messages) - 2),
             "call_1", "patched");
  char *cached = NULL;
  int cerr = 0;
  assert(pg_durable_execute_nested_tool(d, outer_tid, SL("step-a"), &inner,
                                        &cached, &cerr) == PG_DURABLE_OK);
  assert(!cerr && strcmp(cached, "ran#1") == 0);
  assert(inner_cnt.executions == 1); /* Still 1! */
  free(cached);
  inner.data = SL("{\"different\":true}");
  assert(pg_durable_execute_nested_tool_result(d, outer_tid, SL("step-a"),
                                               &inner, &result) == PG_DURABLE_INVALID);
  assert(!result && inner_cnt.executions == 1);
  pg_durable_destroy(d);
  if (path) rm_file(path);
}

#ifndef _WIN32
static void test_nested_intent_recovery(void) {
  const char *path = "r03-nested-intent.jsonl";
  pid_t pid = fork();
  assert(pid >= 0);
  if (!pid) {
    test_dedup_inbox_retry_and_nested(PG_DURABLE_STORE_JSONL, path, 1);
    _exit(1);
  }
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
         WEXITSTATUS(status) == 99);
  pg_durable_options opt = {.path = {path, strlen(path)},
                            .backend = PG_DURABLE_STORE_JSONL};
  pg_durable *d = NULL;
  assert(pg_durable_open(&opt, &d) == PG_DURABLE_OK);
  size_t count = pg_durable_task_count(d);
  pg_durable_task_info child = {0};
  assert(pg_durable_task_at(d, count - 1, &child) == PG_DURABLE_OK);
  assert(slice_eq(child.phase, "execute"));
  pangu_content call = {.kind = PANGU_TOOL_CALL, .id = SL("nested_1"),
                        .name = SL("inner_tool"), .data = SL("{}")};
  const pangu_message *result = NULL;
  assert(pg_durable_execute_nested_tool_result(d, child.owner_task_id,
      SL("step-a"), &call, &result) == PG_DURABLE_OK);
  assert(result && result->is_error && result->content_count == 1);
  assert(strstr(result->content[0].data.data, "interrupted"));
  assert(pg_durable_task_count(d) == count);
  pg_durable_destroy(d);
  rm_file(path);
}

typedef struct {
  pg_durable_boundary target;
} crash_ctx;

static void crash_at_boundary(void *ctx, pg_durable_boundary b, uint64_t id) {
  (void)id;
  crash_ctx *cc = ctx;
  if (b == cc->target)
    _exit(99);
}

/* Fork a REAL child process that terminates with _exit(99) at `target` boundary,
 * then reopen the durable SQLite/JSONL store in the parent and verify exact
 * crash recovery & replay policy! */
static void run_real_crash_recovery(pg_durable_backend backend,
                                    const char *path,
                                    pg_durable_boundary target,
                                    pg_tool_replay_policy stored_policy,
                                    pg_tool_replay_policy reopen_policy,
                                    int expect_tool_runs_after_reopen) {
  rm_file(path);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    crash_ctx cc = {.target = target};
    pg_durable_options opt = {.path = {path, strlen(path)},
                              .backend = backend,
                              .create = 1,
                              .on_boundary = crash_at_boundary,
                              .on_boundary_ctx = &cc};
    pg_durable *d = NULL;
    if (pg_durable_open(&opt, &d) != PG_DURABLE_OK)
      _exit(2);
    script_model sm = {.emit_tool_call = 1,
                       .tool_name = "side_effect",
                       .tool_args = "{\"x\":1}"};
    tool_counter tc = {0};
    pg_durable_tool tools[] = {
        {.tool = {.name = SL("side_effect"), .execute = counter_tool, .ctx = &tc},
         .replay = stored_policy}};
    pangu_loop_config lcfg = {.request_events = scripted_model,
                              .has_request_ctx = 1,
                              .request_ctx = &sm};
    pg_durable_set_execution(d, &lcfg, tools, 1, NULL);
    pangu_content uc = {.kind = PANGU_TEXT, .data = SL("run-tool")};
    pangu_message u = {.role = PANGU_USER, .content = &uc, .content_count = 1};
    pg_durable_submission_draft dr = {.request_id = SL("crash-req"),
                                      .message = &u};
    uint64_t sid = 0;
    pg_durable_submit(d, 1, &dr, &sid);
    pg_durable_drain(d);
    _exit(0);
  }
  int wstatus = 0;
  assert(waitpid(pid, &wstatus, 0) == pid);
  assert(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 99);

  /* Reopen in fresh state (parent process) and recover! */
  pg_durable_options ropt = {.path = {path, strlen(path)},
                             .backend = backend,
                             .create = 0};
  pg_durable *d = NULL;
  assert(pg_durable_open(&ropt, &d) == PG_DURABLE_OK);
  script_model sm = {.emit_tool_call = 1,
                     .tool_name = "side_effect",
                     .tool_args = "{\"x\":1}"};
  tool_counter tc = {0};
  pg_durable_tool tools[] = {
      {.tool = {.name = SL("side_effect"), .execute = counter_tool, .ctx = &tc},
       .replay = reopen_policy}};
  pangu_loop_config lcfg = {.request_events = scripted_model,
                            .has_request_ctx = 1,
                            .request_ctx = &sm};
  assert(pg_durable_set_execution(d, &lcfg, tools, 1, NULL) == PG_DURABLE_OK);
  assert(pg_durable_drain(d) == PG_DURABLE_OK);

  assert(tc.executions == expect_tool_runs_after_reopen);
  pg_durable_submission_record srec = {0};
  assert(pg_durable_submission_get(d, 1, &srec) == PG_DURABLE_OK);
  assert(srec.status == PG_SUBMISSION_DONE);

  const pangu_core *msgs = pg_durable_messages(d, 1);
  assert(pangu_core_message_count(msgs) == 4); /* user, asst(tool_call), tool_result, asst(final) */
  const pangu_message *tr = pangu_core_message_at(msgs, 2);
  assert(tr->role == PANGU_TOOL_RESULT);
  if (target == PG_BOUNDARY_TOOL_INTENT && !expect_tool_runs_after_reopen) {
    assert(tr->is_error == 1);
    assert(strstr(tr->content[0].data.data, "interrupted") != NULL);
  } else {
    assert(tr->is_error == 0);
    assert(slice_eq(tr->content[0].data, "ran#1"));
  }
  const pangu_message *fin = pangu_core_message_at(msgs, 3);
  assert(fin->role == PANGU_ASSISTANT && slice_eq(fin->content[0].data, "final-answer"));

  pg_durable_destroy(d);
  rm_file(path);
}
#endif

static void test_host_plugin(void) {
  pg_host *host = NULL;
  assert(pg_host_create(&host) == PG_OK);
  pg_durable_options opt = {.backend = PG_DURABLE_STORE_MEMORY, .create = 1};
  pg_scope *scope = NULL;
  assert(pg_plugin_install(pg_host_root(host), pg_agent_durable_plugin(), &opt,
                           sizeof(opt), &scope) == PG_OK);
  pg_lease *lease = NULL;
  assert(pg_service_acquire(scope, PG_NAME(PG_DURABLE_SERVICE), PG_DURABLE_ABI,
                            &lease) == PG_OK);
  const pg_durable_service *svc = pg_lease_table(lease);
  pg_durable *d = pg_lease_context(lease);
  assert(svc->size == sizeof(pg_durable_service));
  script_model sm = {0};
  pangu_loop_config lcfg = {.request_events = scripted_model,
                            .has_request_ctx = 1,
                            .request_ctx = &sm};
  assert(svc->set_execution(d, &lcfg, NULL, 0, NULL) == PG_DURABLE_OK);
  pangu_content uc = {.kind = PANGU_TEXT, .data = SL("via-plugin")};
  pangu_message u = {.role = PANGU_USER, .content = &uc, .content_count = 1};
  pg_durable_submission_draft dr = {.message = &u};
  uint64_t sid = 0;
  assert(svc->submit(d, 1, &dr, &sid) == PG_DURABLE_OK);
  assert(svc->drain(d) == PG_DURABLE_OK);
  pg_durable_submission_record rec = {0};
  assert(svc->submission_get(d, sid, &rec) == PG_DURABLE_OK);
  assert(rec.status == PG_SUBMISSION_DONE);
  pg_lease_release(lease);
  pg_host_destroy(host);
}

int main(void) {
  test_session_memory_backend();
  test_private_store(PG_DURABLE_STORE_JSONL, "r03-store.jsonl", 0);
  test_private_store(PG_DURABLE_STORE_SQLITE, "r03-store.db", 0);
  test_dedup_inbox_retry_and_nested(PG_DURABLE_STORE_MEMORY, NULL, 0);
  test_dedup_inbox_retry_and_nested(PG_DURABLE_STORE_JSONL, "r03-rich.jsonl", 0);
  test_dedup_inbox_retry_and_nested(PG_DURABLE_STORE_SQLITE, "r03-rich.db", 0);
  test_host_plugin();
#ifndef _WIN32
  test_store_boundary(PG_DURABLE_STORE_JSONL, "r03-store-cut.jsonl");
  test_store_boundary(PG_DURABLE_STORE_SQLITE, "r03-store-cut.db");
  test_nested_intent_recovery();
  /* Real _exit(99) crash & reopen at all 4 R03 boundaries on BOTH SQLite & JSONL */
  run_real_crash_recovery(PG_DURABLE_STORE_SQLITE, "r03-admit.db",
                          PG_BOUNDARY_ADMISSION, PG_TOOL_REPLAY_UNSAFE,
                          PG_TOOL_REPLAY_UNSAFE, 1);
  run_real_crash_recovery(PG_DURABLE_STORE_JSONL, "r03-model.jsonl",
                          PG_BOUNDARY_MODEL_REQUEST, PG_TOOL_REPLAY_UNSAFE,
                          PG_TOOL_REPLAY_UNSAFE, 1);
  run_real_crash_recovery(PG_DURABLE_STORE_SQLITE, "r03-tool-unsafe.db",
                          PG_BOUNDARY_TOOL_INTENT, PG_TOOL_REPLAY_UNSAFE,
                          PG_TOOL_REPLAY_UNSAFE, 0);
  run_real_crash_recovery(PG_DURABLE_STORE_JSONL, "r03-tool-safe.jsonl",
                          PG_BOUNDARY_TOOL_INTENT, PG_TOOL_REPLAY_SAFE,
                          PG_TOOL_REPLAY_SAFE, 1);
  run_real_crash_recovery(PG_DURABLE_STORE_SQLITE, "r03-tool-downgrade.db",
                          PG_BOUNDARY_TOOL_INTENT, PG_TOOL_REPLAY_SAFE,
                          PG_TOOL_REPLAY_UNSAFE, 0);
  run_real_crash_recovery(PG_DURABLE_STORE_SQLITE, "r03-commit.db",
                          PG_BOUNDARY_OUTPUT_COMMIT, PG_TOOL_REPLAY_UNSAFE,
                          PG_TOOL_REPLAY_UNSAFE, 0);
#endif
  puts("DURABLE_R03_OK");
  return 0;
}
