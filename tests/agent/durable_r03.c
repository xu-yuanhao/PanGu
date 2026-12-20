/* R03 acceptance tests: Durable persistent execution plugin.
 * Covers: Memory/JSONL/SQLite backends (+ pangu_session PG_STORE_MEMORY),
 * requestId dedup, inbox/abort, Generation/Tool phases, retry/backoff,
 * beforeTool/afterTool hooks, nested tool memoization, host plugin registration,
 * and REAL process termination (_exit) + reopen at all 4 R03 boundaries:
 * ADMISSION, MODEL_REQUEST, TOOL_INTENT (unsafe vs safe replay), OUTPUT_COMMIT. */
#include "slices.h"
#include <assert.h>
#include <pangu/agent/durable.h>
#include <pangu/agent/session.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#ifdef _WIN32
#include <process.h>
#else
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
  const char *cwd;
  int stop_after_update;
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
  if (tc->stop_after_update) {
    assert(sink(sink_ctx, &m, 0) == PANGU_OK);
    c.data = SL("run 1");
    m.details_json = SL("{\"run\":1}");
    assert(sink(sink_ctx, &m, 0) == PANGU_OK);
    assert(!pg_durable_poll_progress(tc->nested_owner, 1));
    _exit(99);
  }
  if (tc->cwd)
    c.data = (pangu_slice){tc->cwd, strlen(tc->cwd)};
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
  if (!strcmp(text, "patched")) assert(!m->structured_json.len);
  else assert(slice_eq(m->structured_json, "[1,2]"));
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
  if (s->crash == 1) {
    /* Force another snapshot while the write is still speculative. */
    uint64_t unrelated;
    assert(pg_durable_create_conversation(s->d, 0, &unrelated) == PG_DURABLE_OK);
    _exit(99);
  }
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

static void stop_after_store(void *ctx, pg_durable_boundary boundary, uint64_t id) {
  store_case *s = ctx;
  if (boundary == PG_BOUNDARY_OUTPUT_COMMIT && s->tid && s->tid == id)
    _exit(99);
}

static void test_private_store(pg_durable_backend backend, const char *path,
                               int crash) {
  rm_file(path);
  pg_durable_options opt = {.path = {path, strlen(path)}, .backend = backend,
                            .create = 1};
  store_case s = {.crash = crash};
  if (crash == 2) {
    opt.on_boundary = stop_after_store;
    opt.on_boundary_ctx = &s;
  }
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

/* Windows re-enters the same fixed fixture list by name. Never use a
 * command-line argument as a storage path. POSIX also works under qemu-user
 * where exec of the target binary may not be available. */
#ifdef _WIN32
static const char *child_case;
static char executable[32768];
#endif
typedef enum { SKIP_CASE, CHILD_CASE, CHECK_RECOVERY } crash_action;

static crash_action launch_case(const char *path, int phase) {
#ifdef _WIN32
  char name[128];
  int n = snprintf(name, sizeof(name), "%s-%d", path, phase);
  assert(n > 0 && (size_t)n < sizeof(name));
  if (child_case)
    return strcmp(child_case, name) == 0 ? CHILD_CASE : SKIP_CASE;
  assert(_spawnl(_P_WAIT, executable, "r03", name, (char *)NULL) == 99);
#else
  (void)path;
  (void)phase;
  pid_t pid = fork();
  assert(pid >= 0);
  if (!pid)
    return CHILD_CASE;
  int status;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 99);
#endif
  return CHECK_RECOVERY;
}

typedef struct {
  pg_durable *d;
  fake_clock clock;
  int attempt;
  int early;
} stream_case;

static pangu_status stream_model(void *ctx, pangu_core *core,
                                 pangu_model_sink sink, void *sink_ctx) {
  stream_case *s = ctx;
  /* Resending uses the frozen request, excluding the aborted fragment. */
  assert(pangu_core_message_count(core) == 1);
  assert(pangu_core_message_at(core, 0)->role == PANGU_USER);
  pangu_content c = {.kind = PANGU_TEXT, .data = SL("completed")};
  pangu_message m = {.role = PANGU_ASSISTANT, .content = &c,
                     .content_count = 1, .stop_reason = PANGU_STOP};
  if (s->attempt == 3) return sink(sink_ctx, &m, 1);
  if (s->attempt == 2) _exit(99);
  uint64_t seq = pg_durable_sequence(s->d);
  char fragment[24];
  m.stop_reason = PANGU_PENDING;
  for (int i = 0; i < 20; ++i) {
    s->clock.now = (uint64_t)i * 10;
    int n = snprintf(fragment, sizeof(fragment), "fragment %d", i);
    c.data = (pangu_slice){fragment, (size_t)n};
    assert(sink(sink_ctx, &m, 0) == PANGU_OK);
    memset(fragment, '?', sizeof(fragment));
  }
  assert(pg_durable_sequence(s->d) == seq);
  if (s->early) _exit(99);
  s->clock.now = 200;
  assert(!pg_durable_poll_progress(s->d, 0));
  assert(pg_durable_sequence(s->d) == seq);
  s->clock.now = 250;
  assert(!pg_durable_poll_progress(s->d, 0));
  assert(pg_durable_sequence(s->d) == seq + 1);
  c.data = SL("not stored");
  assert(sink(sink_ctx, &m, 0) == PANGU_OK);
  _exit(99);
}

static void test_stream_crash(pg_durable_backend backend, const char *path,
                              int early) {
  for (int attempt = 1; attempt <= 3; attempt++) {
    if (attempt < 3) {
      crash_action action = launch_case(path, attempt);
      if (action != CHILD_CASE) continue;
    }
#ifdef _WIN32
    else if (child_case) return;
#endif
    if (attempt == 1) rm_file(path);
    stream_case s = {.attempt = attempt, .early = early};
    pg_durable_options opts = {.path = {path, strlen(path)}, .backend = backend,
                               .create = attempt == 1, .clock = read_clock,
                               .clock_ctx = &s.clock};
    assert(!pg_durable_open(&opts, &s.d));
    pg_durable_progress_policy policy = {100, 100, 150};
    assert(!pg_durable_set_progress_policy(s.d, &policy));
    pangu_loop_config cfg = {.model = stream_model, .ctx = &s};
    assert(!pg_durable_set_execution(s.d, &cfg, NULL, 0, NULL));
    if (attempt == 1) {
      pangu_content text = {.kind = PANGU_TEXT, .data = SL("go")};
      pangu_message input = {.role = PANGU_USER, .content = &text, .content_count = 1};
      pg_durable_submission_draft draft = {.message = &input};
      uint64_t id;
      assert(!pg_durable_submit(s.d, 1, &draft, &id));
    }
    assert(!pg_durable_drain(s.d));
    assert(attempt == 3);
    const pangu_core *history = pg_durable_messages(s.d, 1);
    size_t n = pangu_core_message_count(history);
    assert(n == (early ? 2u : 3u));
    if (!early) {
      const pangu_message *aborted = pangu_core_message_at(history, 1);
      assert(aborted->stop_reason == PANGU_ABORTED);
      assert(slice_eq(aborted->content[0].data, "fragment 19"));
    }
    assert(slice_eq(pangu_core_message_at(history, n - 1)->content[0].data, "completed"));
    pg_durable_destroy(s.d);
    rm_file(path);
  }
}

static void test_store_boundary(pg_durable_backend backend, const char *path) {
  for (int crash = 1; crash <= 2; ++crash) {
    crash_action action = launch_case(path, crash);
    if (action == SKIP_CASE)
      continue;
    if (action == CHILD_CASE) {
      test_private_store(backend, path, crash);
      _exit(1);
    }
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

static void stop_at_nested_intent(void *ctx, pg_durable_boundary boundary,
                                  uint64_t id) {
  (void)id;
  if (boundary == PG_BOUNDARY_TOOL_INTENT && ++*(int *)ctx == 2)
    _exit(99);
}

typedef struct {
  uint64_t root, outer, ids[128], last_seq, queued, queued_task;
  int starts, ends, metrics, settled, entries, duplicates, resumes;
  int children, reports, report_metrics, replay, changes, active, peak;
} trace_log;

static uint64_t trace_caller(void *ctx) {
  (void)ctx;
  return 73;
}

static void trace_metric(void *ctx, const pg_durable_record *e) {
  trace_log *l = ctx;
  assert(!e->span_id && !e->task_id && !e->conversation_id && !e->submission_id);
  if (e->kind == PG_TRACE_ACTIVE) {
    assert(e->task_name.len && (e->active_delta == 1 || e->active_delta == -1));
    l->active += e->active_delta;
    assert(l->active >= 0);
    if (l->active > l->peak) l->peak = l->active;
  } else if (e->kind == PG_TRACE_REPORT) ++l->report_metrics;
  else {
    assert(e->kind == PG_TRACE_PHASE_END && e->phase.len);
    ++l->metrics;
  }
}

static void trace_record(void *ctx, const pg_durable_record *e) {
  trace_log *l = ctx;
  assert(e->sequence >= l->last_seq);
  l->last_seq = e->sequence;
  switch (e->kind) {
  case PG_TRACE_SUBMIT_BEGIN:
    assert(!e->parent_id && e->link_id == 73 && e->span_id);
    if (!l->root) l->root = e->span_id;
    break;
  case PG_TRACE_SUBMIT_END:
    if (e->status && l->root == e->span_id) l->root = 0;
    if (!e->status && !e->duplicate && e->submission_status == PG_SUBMISSION_QUEUED)
      l->queued = e->span_id;
    l->duplicates += e->duplicate;
    break;
  case PG_TRACE_PHASE_BEGIN:
    assert(e->phase.len && e->task_id && e->span_id && l->starts < 128);
    if (!l->starts) assert(e->parent_id == l->root);
    if (e->parent_id == l->outer && l->outer) ++l->children;
    if (e->parent_id == l->queued && l->queued) l->queued_task = e->task_id;
    if (slice_eq(e->task_name, "pi.tool") && !l->children) l->outer = e->span_id;
    l->ids[l->starts++] = e->span_id;
    l->resumes += e->resumed;
    break;
  case PG_TRACE_PHASE_END: {
    int i = 0;
    while (i < l->starts && l->ids[i] != e->span_id) ++i;
    assert(i < l->starts && e->phase.len);
    l->ids[i] = 0;
    ++l->ends;
    break;
  }
  case PG_TRACE_ENTRY: assert(e->entry_id); ++l->entries; break;
  case PG_TRACE_SETTLEMENT: assert(e->submission_id); ++l->settled; break;
  case PG_TRACE_CHECKPOINT: assert(e->phase.len); ++l->changes; break;
  case PG_TRACE_REPLAY: ++l->replay; break;
  case PG_TRACE_REPORT: ++l->reports; break;
  case PG_TRACE_ACTIVE: assert(0); break;
  }
}

static void attach_trace(pg_durable *d, trace_log *log) {
  pg_durable_telemetry adapter = {.ctx = log, .record = trace_record,
      .metric = trace_metric, .caller = trace_caller};
  assert(!pg_durable_set_telemetry(d, &adapter));
}

static void test_queued_trace(void) {
  pg_durable_options opt = {.backend = PG_DURABLE_STORE_MEMORY, .create = 1};
  pg_durable *d = NULL;
  assert(!pg_durable_open(&opt, &d));
  trace_log log = {0};
  attach_trace(d, &log);
  pangu_content text = {.kind = PANGU_TEXT, .data = SL("private-input")};
  pangu_message input = {.role = PANGU_USER, .content = &text, .content_count = 1};
  pg_durable_submission_draft draft = {.message = &input,
      .when_busy = PG_DURABLE_WHEN_BUSY_FOLLOW_UP};
  uint64_t first, second;
  assert(!pg_durable_submit(d, 1, &draft, &first));
  assert(!pg_durable_submit(d, 1, &draft, &second));
  assert(log.active == 1 && log.queued && log.queued != log.root);
  char *snapshot = NULL;
  size_t len = 0;
  assert(!pg_durable_export_snapshot(d, &snapshot, &len));
  pg_durable_destroy(d);
  assert(!log.active);
  opt.create = 0;
  opt.memory_snapshot = (pangu_slice){snapshot, len};
  assert(!pg_durable_open(&opt, &d));
  free(snapshot);
  attach_trace(d, &log);
  assert(log.active == 1);
  script_model sm = {0};
  pangu_loop_config cfg = {.request_events = scripted_model, .has_request_ctx = 1,
                           .request_ctx = &sm};
  assert(!pg_durable_set_execution(d, &cfg, NULL, 0, NULL));
  assert(!pg_durable_drain(d));
  pg_durable_submission_record r;
  assert(!pg_durable_submission_get(d, second, &r));
  assert(r.status == PG_SUBMISSION_DONE && log.queued_task == r.generation_task_id);
  assert(log.resumes == 1 && log.entries == 4 && log.settled == 2);
  assert(!log.active && log.starts == log.ends && log.ends == log.metrics);
  assert(!pg_durable_set_telemetry(d, NULL));
  pg_durable_destroy(d);
}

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
  int intents = 0;
  if (crash) {
    opt.on_boundary = stop_at_nested_intent;
    opt.on_boundary_ctx = &intents;
  }
  pg_durable *d = NULL;
  assert(pg_durable_open(&opt, &d) == PG_DURABLE_OK);

  trace_log log = {0};
  attach_trace(d, &log);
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
       .replay = crash == 2 ? PG_TOOL_REPLAY_UNSAFE : PG_TOOL_REPLAY_SAFE},
      {.tool = {.name = SL("inner_tool"),
                .execute = rich_tool,
                .ctx = &inner_cnt},
       .replay = crash == 2 ? PG_TOOL_REPLAY_SAFE : PG_TOOL_REPLAY_UNSAFE},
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
  assert(log.starts == log.ends && log.metrics == log.ends && log.children >= 9);
  assert(!log.active && log.peak >= 3);
  assert(log.changes && log.duplicates == 1 && log.settled == 2 && !log.resumes);
  assert((size_t)log.entries == pangu_core_message_count(pg_durable_messages(d, 1)));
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
  attach_trace(d, &log);
  int replay_before = log.replay;
  const pangu_message *result = NULL;
  assert(pg_durable_execute_nested_tool_result(d, outer_tid, SL("step-a"),
                                               &inner, &result) == PG_DURABLE_OK);
  check_rich(result, "nested_1", "ran#1");
  pangu_content async_call = {.kind = PANGU_TOOL_CALL, .name = SL("async"),
                              .id = SL("async-id"), .data = SL("{}")};
  assert(!pg_durable_execute_nested_tool_result(d, outer_tid, SL("b"),
                                                &async_call, &result));
  check_rich(result, "async-id", "ran#1");
  assert(log.replay == replay_before + 2);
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

static void test_nested_intent_recovery(int abandon) {
  const char *path = abandon ? "r03-abandon.jsonl" : "r03-nested-intent.jsonl";
  crash_action action = launch_case(path, 1);
  if (action == SKIP_CASE)
    return;
  if (action == CHILD_CASE) {
    test_dedup_inbox_retry_and_nested(PG_DURABLE_STORE_JSONL, path, abandon ? 2 : 1);
    _exit(1);
  }
  pg_durable_options opt = {.path = {path, strlen(path)},
                            .backend = PG_DURABLE_STORE_JSONL};
  pg_durable *d = NULL;
  assert(pg_durable_open(&opt, &d) == PG_DURABLE_OK);
  size_t count = pg_durable_task_count(d);
  pg_durable_task_info child = {0};
  assert(pg_durable_task_at(d, count - 1, &child) == PG_DURABLE_OK);
  assert(slice_eq(child.phase, "execute"));
  tool_counter counter = {0};
  if (abandon) {
    pg_durable_tool inner = {.tool = {.name = SL("inner_tool"), .execute = rich_tool,
                                     .ctx = &counter}, .replay = PG_TOOL_REPLAY_SAFE};
    script_model sm = {0};
    pangu_loop_config cfg = {.request_events = scripted_model, .has_request_ctx = 1,
                             .request_ctx = &sm};
    assert(!pg_durable_set_execution(d, &cfg, &inner, 1, NULL));
    assert(!pg_durable_drain(d));
    assert(!pg_durable_task_get(d, child.id, &child));
    assert(child.status == PG_TASK_CANCELLED && slice_eq(child.abort_reason, "restart"));
    assert(counter.executions == 0);
  }
  pangu_content call = {.kind = PANGU_TOOL_CALL, .id = SL("nested_1"),
                        .name = SL("inner_tool"), .data = SL("{}")};
  const pangu_message *result = NULL;
  assert(pg_durable_execute_nested_tool_result(d, child.owner_task_id,
      SL("step-a"), &call, &result) == PG_DURABLE_OK);
  assert(result && result->is_error && result->content_count == 1);
  assert(slice_contains(result->content[0].data, "interrupted"));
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

/* Launch a child process that terminates with _exit(99) at `target` boundary,
 * then reopen the durable SQLite/JSONL store in the parent and verify exact
 * crash recovery & replay policy! */
typedef enum { AT_BOUNDARY, AFTER_UPDATE, DESELECT } crash_mode;
static void run_real_crash_recovery(pg_durable_backend backend,
                                    const char *path,
                                    pg_durable_boundary target,
                                    pg_tool_replay_policy stored_policy,
                                    pg_tool_replay_policy reopen_policy,
                                    int expect_tool_runs_after_reopen,
                                    crash_mode mode) {
  crash_action action = launch_case(path, target);
  if (action == SKIP_CASE)
    return;
  if (action == CHILD_CASE) {
    rm_file(path);
    crash_ctx cc = {.target = target};
    pg_durable_options opt = {.path = {path, strlen(path)},
                              .backend = backend,
                              .create = 1,
                              .on_boundary = mode == AT_BOUNDARY ? crash_at_boundary : NULL,
                              .on_boundary_ctx = &cc};
    pg_durable *d = NULL;
    if (pg_durable_open(&opt, &d) != PG_DURABLE_OK)
      _exit(2);
    script_model sm = {.emit_tool_call = 1,
                       .tool_name = "side_effect",
                       .tool_args = "{\"x\":1}"};
    tool_counter tc = {.nested_owner = d, .stop_after_update = mode != AT_BOUNDARY};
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

  /* Reopen in fresh state (parent process) and recover! */
  pg_durable_options ropt = {.path = {path, strlen(path)},
                             .backend = backend,
                             .create = 0};
  pg_durable *d = NULL;
  assert(pg_durable_open(&ropt, &d) == PG_DURABLE_OK);
  script_model sm = {.emit_tool_call = 1,
                     .tool_name = "side_effect",
                     .tool_args = "{\"x\":1}"};
  tool_counter tc = {.cwd = mode == AFTER_UPDATE ? "/two" : NULL};
  pg_durable_tool tools[] = {
      {.tool = {.name = SL("side_effect"), .execute = counter_tool, .ctx = &tc},
       .replay = reopen_policy}};
  pangu_loop_config lcfg = {.request_events = scripted_model,
                            .has_request_ctx = 1,
                            .request_ctx = &sm};
  assert(pg_durable_set_execution(d, &lcfg, tools, mode == DESELECT ? 0 : 1,
                                  NULL) == PG_DURABLE_OK);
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
    if (mode != AT_BOUNDARY) {
      assert(tr->content_count == 2 && slice_eq(tr->content[0].data, "run 1"));
      assert(slice_eq(tr->details_json, "{\"run\":1}"));
    }
    assert(slice_contains(tr->content[tr->content_count - 1].data, "interrupted"));
  } else {
    assert(tr->is_error == 0);
    assert(slice_eq(tr->content[0].data, tc.cwd ? tc.cwd : "ran#1"));
    assert(!tr->details_json.len);
  }
  const pangu_message *fin = pangu_core_message_at(msgs, 3);
  assert(fin->role == PANGU_ASSISTANT && slice_eq(fin->content[0].data, "final-answer"));

  pg_durable_destroy(d);
  rm_file(path);
}

typedef struct {
  fake_clock clock;
  pg_durable *d;
  int live;
  int lines;
} output_case;

static void observe_output(void *ctx, pg_durable *d, const pg_durable_event *e) {
  output_case *s = ctx;
  if (e->kind != PG_DURABLE_EVENT_LIVE || e->live->kind != PANGU_TOOL_UPDATE)
    return;
  assert(s->d == d && e->conversation_id == 1 && e->id);
  assert(slice_eq(e->live->tool_call->name, "stream"));
  assert(slice_eq(e->live->message->tool_call_id, "call_1"));
  s->live++;
}

static pangu_status output_tool(void *ctx, pangu_core *core,
                                const pangu_content *call,
                                pangu_tool_sink sink, void *sink_ctx) {
  (void)core;
  (void)call;
  output_case *s = ctx;
  uint64_t seq = pg_durable_sequence(s->d);
  pangu_content text = {.kind = PANGU_TEXT, .data = SL("initial")};
  pangu_message update = {.role = PANGU_TOOL_RESULT, .content = &text,
                          .content_count = 1, .details_json = SL("{\"run\":1}")};
  assert(!sink(sink_ctx, &update, 0));
  text.data = SL("newer");
  for (int i = 1; i < 100; i++) {
    s->clock.now = i;
    assert(!sink(sink_ctx, &update, 0));
  }
  assert(pg_durable_sequence(s->d) == seq);
  s->clock.now = 1000;
  assert(!pg_durable_poll_progress(s->d, 0));
  assert(pg_durable_sequence(s->d) == seq + 1);
  char *snapshot = NULL;
  size_t len;
  assert(!pg_durable_export_snapshot(s->d, &snapshot, &len));
  assert(len && strstr(snapshot, "newer") && !strstr(snapshot, "\"initial\""));
  free(snapshot);
  char *buf = malloc(51202);
  assert(buf);
  memset(buf, s->lines ? '\n' : 'x', 51199);
  memcpy(buf + 51199, "\xe4\xb8\xad", 3);
  pangu_content blocks[] = {
    {.kind = PANGU_TEXT, .data = {buf, 1000}},
    {.kind = PANGU_IMAGE, .data = SL("AA=="), .mime_type = SL("image/png")},
    {.kind = PANGU_TEXT, .data = {buf + 1000, 50202}}};
  pangu_message final = {.role = PANGU_TOOL_RESULT, .content = blocks, .content_count = 3};
  pangu_status z = sink(sink_ctx, &final, 1);
  free(buf);
  return z;
}

static void test_output_limits(int lines) {
  output_case s = {.lines = lines};
  pg_durable_options opts = {.backend = PG_DURABLE_STORE_MEMORY, .create = 1,
                             .clock = read_clock, .clock_ctx = &s.clock};
  assert(!pg_durable_open(&opts, &s.d));
  uint64_t sub;
  assert(!pg_durable_subscribe(s.d, observe_output, &s, &sub));
  script_model sm = {.emit_tool_call = 1, .tool_name = "stream", .tool_args = "{}"};
  pg_durable_tool tool = {.tool = {.name = SL("stream"), .execute = output_tool, .ctx = &s}};
  pangu_loop_config cfg = {.request_events = scripted_model, .has_request_ctx = 1,
                           .request_ctx = &sm};
  assert(!pg_durable_set_execution(s.d, &cfg, &tool, 1, NULL));
  pangu_content text = {.kind = PANGU_TEXT, .data = SL("go")};
  pangu_message input = {.role = PANGU_USER, .content = &text, .content_count = 1};
  pg_durable_submission_draft draft = {.message = &input};
  uint64_t id;
  assert(!pg_durable_submit(s.d, 1, &draft, &id));
  assert(!pg_durable_drain(s.d));
  assert(s.live == 100);
  const pangu_message *m = pangu_core_message_at(pg_durable_messages(s.d, 1), 2);
  assert(m && m->content_count == 3 && m->content[1].kind == PANGU_IMAGE);
  assert(m->content[0].data.len == (lines ? 2000u : 51199u));
  assert(slice_contains(m->content[2].data, lines ? "49200 lines, 49202 bytes" : "0 lines, 3 bytes"));
  assert(slice_eq(m->details_json, "{\"run\":1}"));
  pg_durable_destroy(s.d);
}

typedef struct {
  sqlite3 *db;
  pg_durable *d;
  int reports, events;
} reject_case;

static void reject_sql_commit(void *ctx, pg_durable_boundary boundary, uint64_t id) {
  (void)id;
  reject_case *s = ctx;
  if (boundary == PG_BOUNDARY_MODEL_REQUEST)
    assert(!sqlite3_exec(s->db, "CREATE TRIGGER reject_commit BEFORE INSERT ON "
                         "pangu_durable BEGIN SELECT RAISE(ABORT,'fixture'); END",
                         NULL, NULL, NULL));
}

static void count_report(void *ctx, pg_durable_report_kind kind, uint64_t id,
                         pangu_slice source, pangu_slice message) {
  (void)id; (void)source; (void)message;
  reject_case *s = ctx;
  assert(kind == PG_REPORT_HOST && ++s->reports == 1);
  assert(pg_durable_drain(s->d) == PG_DURABLE_IO);
}

static void check_admission(void *ctx, pg_durable *d, const pg_durable_event *e) {
  (void)d;
  if (e->kind == PG_DURABLE_EVENT_SUBMISSION) {
    assert(e->submission_status == PG_SUBMISSION_PLACED);
    ++((reject_case *)ctx)->events;
  }
}

static void test_reject_commit(int late) {
  reject_case s = {0};
  pg_durable_options opts = {.backend = PG_DURABLE_STORE_SQLITE, .create = 1,
      .path = SL("r03-reject.db"), .report = count_report, .report_ctx = &s,
      .on_boundary = reject_sql_commit, .on_boundary_ctx = &s};
  rm_file(opts.path.data);
  assert(!pg_durable_open(&opts, &s.d));
  trace_log log = {0};
  attach_trace(s.d, &log);
  assert(!sqlite3_open(opts.path.data, &s.db));
  uint64_t id = 1;
  assert(!pg_durable_subscribe(s.d, check_admission, &s, &id));
  script_model sm = {0};
  pangu_loop_config cfg = {.request_events = scripted_model, .has_request_ctx = 1,
                           .request_ctx = &sm};
  assert(!pg_durable_set_execution(s.d, &cfg, NULL, 0, NULL));
  pangu_content text = {.kind = PANGU_TEXT, .data = SL("go")};
  pangu_message input = {.role = 99, .content = &text, .content_count = 1};
  pg_durable_submission_draft draft = {.message = &input, .request_id = SL("retry")};
  assert(pg_durable_submit(s.d, 1, &draft, &id) == PG_DURABLE_INVALID && !id);
  assert(!pg_durable_task_count(s.d));
  input.role = PANGU_USER;
  if (late) {
    assert(!pg_durable_submit(s.d, 1, &draft, &id) && id);
    assert(pg_durable_drain(s.d) == PG_DURABLE_IO);
  } else {
    reject_sql_commit(&s, PG_BOUNDARY_MODEL_REQUEST, 0);
  }
  assert(pg_durable_submit(s.d, 1, &draft, &id) == PG_DURABLE_IO && !id);
  assert(s.reports == 1 && s.events == late);
  assert(log.reports == 1 && log.report_metrics == 1 && !log.settled);
  assert(log.entries == late && log.starts == log.ends);
  char *out = NULL;
  size_t len = 5;
  assert(pg_durable_export_snapshot(s.d, &out, &len) == PG_DURABLE_IO && !out && !len);
  assert(pg_durable_close(s.d) == PG_DURABLE_IO);
  pg_durable_destroy(s.d);
  assert(!log.active);
  assert(!sqlite3_exec(s.db, "DROP TRIGGER reject_commit", NULL, NULL, NULL));
  assert(!sqlite3_close(s.db));
  opts.create = 0; opts.on_boundary = NULL;
  assert(!pg_durable_open(&opts, &s.d));
  log = (trace_log){.root = late ? log.root : 0};
  attach_trace(s.d, &log);
  assert(pangu_core_message_count(pg_durable_messages(s.d, 1)) == (late ? 1u : 0u));
  assert(!pg_durable_set_execution(s.d, &cfg, NULL, 0, NULL));
  assert(!pg_durable_submit(s.d, 1, &draft, &id) && id);
  assert(!pg_durable_drain(s.d));
  assert(pangu_core_message_count(pg_durable_messages(s.d, 1)) == 2);
  assert(log.entries == 2 - late && log.settled == 1 && log.resumes == late);
  pg_durable_destroy(s.d);
  rm_file(opts.path.data);
}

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
  assert(!svc->set_progress_policy(d, NULL));
  assert(!svc->poll_progress(d, 0));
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

int main(int argc, char **argv) {
#ifdef _WIN32
  size_t size = sizeof(executable);
  assert(uv_exepath(executable, &size) == 0);
  if (argc == 2) {
    child_case = argv[1];
    goto crash_cases;
  }
#else
  (void)argc;
  (void)argv;
#endif
  test_session_memory_backend();
  test_private_store(PG_DURABLE_STORE_JSONL, "r03-store.jsonl", 0);
  test_private_store(PG_DURABLE_STORE_SQLITE, "r03-store.db", 0);
  test_dedup_inbox_retry_and_nested(PG_DURABLE_STORE_MEMORY, NULL, 0);
  test_dedup_inbox_retry_and_nested(PG_DURABLE_STORE_JSONL, "r03-rich.jsonl", 0);
  test_dedup_inbox_retry_and_nested(PG_DURABLE_STORE_SQLITE, "r03-rich.db", 0);
  test_output_limits(0);
  test_output_limits(1);
  test_queued_trace();
  test_reject_commit(0);
  test_reject_commit(1);
  test_host_plugin();
#ifdef _WIN32
crash_cases:
#endif
  test_stream_crash(PG_DURABLE_STORE_JSONL, "r03-stream.jsonl", 0);
  test_stream_crash(PG_DURABLE_STORE_SQLITE, "r03-early.db", 1);
  test_store_boundary(PG_DURABLE_STORE_JSONL, "r03-store-cut.jsonl");
  test_store_boundary(PG_DURABLE_STORE_SQLITE, "r03-store-cut.db");
  test_nested_intent_recovery(0);
  test_nested_intent_recovery(1);
  /* Real _exit(99) crash & reopen at all 4 R03 boundaries on BOTH SQLite & JSONL */
  run_real_crash_recovery(PG_DURABLE_STORE_SQLITE, "r03-admit.db",
                          PG_BOUNDARY_ADMISSION, PG_TOOL_REPLAY_UNSAFE,
                          PG_TOOL_REPLAY_UNSAFE, 1, AT_BOUNDARY);
  run_real_crash_recovery(PG_DURABLE_STORE_JSONL, "r03-model.jsonl",
                          PG_BOUNDARY_MODEL_REQUEST, PG_TOOL_REPLAY_UNSAFE,
                          PG_TOOL_REPLAY_UNSAFE, 1, AT_BOUNDARY);
  run_real_crash_recovery(PG_DURABLE_STORE_SQLITE, "r03-tool-unsafe.db",
                          PG_BOUNDARY_TOOL_INTENT, PG_TOOL_REPLAY_UNSAFE,
                          PG_TOOL_REPLAY_UNSAFE, 0, AT_BOUNDARY);
  run_real_crash_recovery(PG_DURABLE_STORE_JSONL, "r03-tool-safe.jsonl",
                          PG_BOUNDARY_TOOL_INTENT, PG_TOOL_REPLAY_SAFE,
                          PG_TOOL_REPLAY_SAFE, 1, AT_BOUNDARY);
  run_real_crash_recovery(PG_DURABLE_STORE_SQLITE, "r03-tool-downgrade.db",
                          PG_BOUNDARY_TOOL_INTENT, PG_TOOL_REPLAY_SAFE,
                          PG_TOOL_REPLAY_UNSAFE, 0, AT_BOUNDARY);
  run_real_crash_recovery(PG_DURABLE_STORE_SQLITE, "r03-commit.db",
                          PG_BOUNDARY_OUTPUT_COMMIT, PG_TOOL_REPLAY_UNSAFE,
                          PG_TOOL_REPLAY_UNSAFE, 0, AT_BOUNDARY);
  run_real_crash_recovery(PG_DURABLE_STORE_SQLITE, "r03-partial.db",
                          PG_BOUNDARY_TOOL_INTENT, PG_TOOL_REPLAY_UNSAFE,
                          PG_TOOL_REPLAY_SAFE, 0, AFTER_UPDATE);
  run_real_crash_recovery(PG_DURABLE_STORE_JSONL, "r03-rebind.jsonl",
                          PG_BOUNDARY_TOOL_INTENT, PG_TOOL_REPLAY_SAFE,
                          PG_TOOL_REPLAY_SAFE, 1, AFTER_UPDATE);
  run_real_crash_recovery(PG_DURABLE_STORE_JSONL, "r03-deselect.jsonl",
                          PG_BOUNDARY_TOOL_INTENT, PG_TOOL_REPLAY_SAFE,
                          PG_TOOL_REPLAY_SAFE, 0, DESELECT);
#ifdef _WIN32
  if (child_case)
    return 1;
#endif
  puts("DURABLE_R03_OK");
  return 0;
}
