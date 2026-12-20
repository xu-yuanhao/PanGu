/* R04 acceptance tests: Durable task graph & recovery controls.
 * Covers: parent/child ownership, child conversations, wait join policies,
 * cancel_wait vs cancel_task (propagation + background survival), COMPLETING
 * drain, sleep/wake, crash count + restart_limit parking + task_retry,
 * missing definition blocking, version migration (v1->v2 & failing migration
 * error reporting), queue continuation after individual failure, and usage. */
#include <assert.h>
#include <pangu/agent/durable.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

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
} clk_t;
static uint64_t get_now(void *ctx) { return ((clk_t *)ctx)->now; }

typedef struct {
  int reports;
  pg_durable_report_kind last_kind;
} report_spy;
static void on_report(void *ctx, pg_durable_report_kind kind, uint64_t tid,
                      pangu_slice src, pangu_slice msg) {
  (void)tid;
  (void)src;
  (void)msg;
  report_spy *r = ctx;
  r->reports++;
  r->last_kind = kind;
}

/* Custom sleeper task: sleeps until clock+100 on phase "run", then completes */
typedef struct {
  int abort_called;
  int completed_count;
} sleeper_ctx;

static pg_durable_status sleeper_run(void *ctx,
                                     const pg_durable_task_info *task,
                                     pg_durable_runtime *rt) {
  sleeper_ctx *sc = ctx;
  if (slice_eq(task->phase, "run")) {
    uint64_t until = pg_durable_runtime_now_ms(rt) + 100;
    return pg_durable_runtime_sleep(rt, SL("done"), SL("{\"phase\":\"done\"}"),
                                    until);
  }
  sc->completed_count++;
  pangu_usage u = {.input = 3, .output = 2, .total = 5, .total_cost = 0.005};
  pg_durable_runtime_add_usage(rt, &u);
  return pg_durable_runtime_complete(rt, SL("{\"ok\":true}"));
}

static pg_durable_status sleeper_abort(void *ctx,
                                       const pg_durable_task_info *task,
                                       pg_durable_runtime *rt) {
  (void)task;
  sleeper_ctx *sc = ctx;
  sc->abort_called++;
  return pg_durable_runtime_cancel(rt, SL("aborted-cleanly"));
}

/* Parent task that spawns child conversation + ordinary child + background child
 * and waits on ordinary child. */
typedef struct {
  uint64_t child_conv;
  uint64_t child_tid;
  uint64_t bg_tid;
  int woke_after_wait;
} parent_ctx;

static pg_durable_status parent_run(void *ctx, const pg_durable_task_info *task,
                                    pg_durable_runtime *rt) {
  parent_ctx *pc = ctx;
  pg_durable *d = pg_durable_runtime_owner(rt);
  if (slice_eq(task->phase, "start")) {
    assert(pg_durable_create_conversation(d, task->id, &pc->child_conv) ==
           PG_DURABLE_OK);
    pg_durable_task_create_options co = {.kind = SL("test.sleeper"),
                                         .conversation_id = pc->child_conv,
                                         .owner_task_id = task->id,
                                         .background = 0};
    assert(pg_durable_task_create(d, &co, &pc->child_tid) == PG_DURABLE_OK);
    pg_durable_task_create_options bo = {.kind = SL("test.sleeper"),
                                         .conversation_id = 1,
                                         .owner_task_id = task->id,
                                         .background = 1};
    assert(pg_durable_task_create(d, &bo, &pc->bg_tid) == PG_DURABLE_OK);
    return pg_durable_runtime_wait(rt, SL("after_wait"),
                                   SL("{\"phase\":\"after_wait\"}"),
                                   &pc->child_tid, 1, PG_JOIN_ALL_SETTLED);
  }
  pc->woke_after_wait++;
  return pg_durable_runtime_complete(rt, SL("{\"parent\":\"done\"}"));
}

static void test_cancel_wait_vs_cancel_task_and_graph(const char *seed) {
  clk_t clk = {.now = 100};
  pg_durable_options opt = {.backend = PG_DURABLE_STORE_MEMORY,
                            .create = 1,
                            .clock = get_now,
                            .clock_ctx = &clk};
  if (seed) {
    opt.backend = PG_DURABLE_STORE_SQLITE;
    opt.path = (pangu_slice){seed, strlen(seed)};
  }
  pg_durable *d = NULL;
  assert(pg_durable_open(&opt, &d) == PG_DURABLE_OK);
  sleeper_ctx sc = {0};
  parent_ctx pc = {0};
  pg_durable_task_def sdef = {.name = SL("test.sleeper"),
                              .version = 1,
                              .initial_checkpoint_json = SL("{\"phase\":\"run\"}"),
                              .run_phase = sleeper_run,
                              .abort_phase = sleeper_abort,
                              .ctx = &sc};
  pg_durable_task_def pdef = {.name = SL("test.parent"),
                              .version = 1,
                              .initial_checkpoint_json = SL("{\"phase\":\"start\"}"),
                              .run_phase = parent_run,
                              .ctx = &pc};
  assert(pg_durable_register_task(d, &sdef) == PG_DURABLE_OK);
  assert(pg_durable_register_task(d, &pdef) == PG_DURABLE_OK);

  /* Case A: cancel_wait wakes parent WITHOUT cancelling child! */
  pg_durable_task_create_options po = {.kind = SL("test.parent"),
                                       .conversation_id = 1};
  uint64_t ptid = 0;
  assert(pg_durable_task_create(d, &po, &ptid) == PG_DURABLE_OK);
  assert(pg_durable_drain(d) == PG_DURABLE_OK);

  /* Inspect task graph: parent WAITING on child, owns child_conv */
  pg_durable_task_info pinfo = {0}, cinfo = {0};
  assert(pg_durable_task_get(d, ptid, &pinfo) == PG_DURABLE_OK);
  assert(pinfo.status == PG_TASK_WAITING && pinfo.waiting_on_count == 1 &&
         pinfo.waiting_on[0] == pc.child_tid);
  assert(pinfo.owned_conversation_count == 1 &&
         pinfo.owned_conversations[0] == pc.child_conv);
  assert(pg_durable_task_get(d, pc.child_tid, &cinfo) == PG_DURABLE_OK);
  assert(cinfo.status == PG_TASK_SLEEPING && cinfo.owner_task_id == ptid);
  if (seed) {
    printf("parent=%llu child=%llu\n", (unsigned long long)ptid,
           (unsigned long long)pc.child_tid);
    pg_durable_destroy(d);
    return;
  }

  /* cancel_wait wakes parent -> parent completes into COMPLETING while ordinary
   * child is still sleeping! Child is NOT aborted! */
  assert(pg_durable_cancel_wait(d, ptid) == PG_DURABLE_OK);
  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  assert(pc.woke_after_wait == 1);
  assert(pg_durable_task_get(d, ptid, &pinfo) == PG_DURABLE_OK);
  assert(pinfo.status == PG_TASK_COMPLETING);
  assert(pg_durable_task_get(d, pc.child_tid, &cinfo) == PG_DURABLE_OK);
  assert(cinfo.abort_requested == 0 && cinfo.status == PG_TASK_SLEEPING);

  /* Advance clock -> child completes -> parent finalizes from COMPLETING -> COMPLETED */
  clk.now = 250;
  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  assert(pg_durable_task_get(d, pc.child_tid, &cinfo) == PG_DURABLE_OK);
  assert(cinfo.status == PG_TASK_COMPLETED);
  assert(pg_durable_task_get(d, ptid, &pinfo) == PG_DURABLE_OK);
  assert(pinfo.status == PG_TASK_COMPLETED);
  assert(pg_durable_total_usage(d).total == 10); /* child + bg child */

  /* Case B: cancel_task propagates abort to ordinary child, NOT background child */
  pc = (parent_ctx){0};
  uint64_t ptid2 = 0;
  assert(pg_durable_task_create(d, &po, &ptid2) == PG_DURABLE_OK);
  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  assert(pg_durable_cancel_task(d, ptid2, SL("user-stop")) == PG_DURABLE_OK);
  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  assert(pg_durable_task_get(d, ptid2, &pinfo) == PG_DURABLE_OK);
  assert(pinfo.status == PG_TASK_CANCELLED);
  assert(pg_durable_task_get(d, pc.child_tid, &cinfo) == PG_DURABLE_OK);
  assert(cinfo.status == PG_TASK_CANCELLED);
  assert(sc.abort_called == 1);
  /* Background child was NOT aborted! */
  pg_durable_task_info binfo = {0};
  assert(pg_durable_task_get(d, pc.bg_tid, &binfo) == PG_DURABLE_OK);
  assert(binfo.abort_requested == 0 && binfo.status == PG_TASK_SLEEPING);
  pg_durable_destroy(d);
}

/* Crash count, restart_limit parking, task_retry, missing def, version migration */
static pg_durable_status mig_v2_migrate(void *ctx, uint32_t from_ver,
                                        pangu_slice in_j, pangu_slice cp_j,
                                        char **out_in, char **out_cp) {
  (void)ctx;
  (void)from_ver;
  (void)in_j;
  (void)cp_j;
  *out_in = strdup("{\"migrated\":true}");
  *out_cp = strdup("{\"phase\":\"v2_run\"}");
  return PG_DURABLE_OK;
}
static pg_durable_status mig_v2_run(void *ctx, const pg_durable_task_info *task,
                                    pg_durable_runtime *rt) {
  (void)ctx;
  assert(task->version == 2);
  assert(slice_eq(task->phase, "v2_run"));
  return pg_durable_runtime_complete(rt, SL("{\"upgraded\":2}"));
}
static pg_durable_status fail_migrate(void *ctx, uint32_t from_ver,
                                      pangu_slice in_j, pangu_slice cp_j,
                                      char **out_in, char **out_cp) {
  (void)ctx;
  (void)from_ver;
  (void)in_j;
  (void)cp_j;
  (void)out_in;
  (void)out_cp;
  return PG_DURABLE_FAILED;
}

static void test_parking_missing_def_and_migration(void) {
  /* 1. Missing definition -> PG_BLOCKED_MISSING_TASK -> re-register -> runs */
  report_spy spy = {0};
  pg_durable_options opt = {.backend = PG_DURABLE_STORE_MEMORY,
                            .create = 1,
                            .restart_limit = 2,
                            .report = on_report,
                            .report_ctx = &spy};
  pg_durable *d = NULL;
  assert(pg_durable_open(&opt, &d) == PG_DURABLE_OK);
  pg_durable_task_create_options to = {.kind = SL("custom.mig"),
                                       .conversation_id = 1};
  uint64_t tid = 0;
  assert(pg_durable_task_create(d, &to, &tid) == PG_DURABLE_OK);
  pg_durable_task_info ti = {0};
  assert(pg_durable_task_get(d, tid, &ti) == PG_DURABLE_OK);
  assert(ti.blocked == PG_BLOCKED_MISSING_TASK);
  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  assert(pg_durable_task_get(d, tid, &ti) == PG_DURABLE_OK);
  assert(ti.status == PG_TASK_PENDING);

  /* Register v2 with failing migrate -> reports PG_REPORT_MIGRATION, stays pending */
  pg_durable_task_def bad_v2 = {.name = SL("custom.mig"),
                                .version = 2,
                                .migrate = fail_migrate,
                                .run_phase = mig_v2_run};
  assert(pg_durable_register_task(d, &bad_v2) == PG_DURABLE_OK);
  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  assert(spy.reports >= 1 && spy.last_kind == PG_REPORT_MIGRATION);
  assert(pg_durable_task_get(d, tid, &ti) == PG_DURABLE_OK);
  assert(ti.status == PG_TASK_PENDING);

  /* Replace with working v2 migrate -> migrates v1->v2 and completes! */
  pg_durable_task_def good_v2 = {.name = SL("custom.mig"),
                                 .version = 2,
                                 .migrate = mig_v2_migrate,
                                 .run_phase = mig_v2_run};
  assert(pg_durable_register_task(d, &good_v2) == PG_DURABLE_OK);
  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  assert(pg_durable_task_get(d, tid, &ti) == PG_DURABLE_OK);
  assert(ti.status == PG_TASK_COMPLETED && ti.version == 2);

  /* 2. Crash-count parking (restart_limit=2) & task_retry via snapshot reopen */
  const char *parked_snap =
      "{\"format\":\"pangu.durable\",\"version\":1,\"seq\":5,\"next_conv_id\":1,"
      "\"next_sub_id\":0,\"next_task_id\":1,\"conversations\":[{\"id\":1,"
      "\"owner_task_id\":0,\"active_generation_id\":0,\"messages\":[],\"inbox\":[],"
      "\"usage\":{}}],\"submissions\":[],\"tasks\":[{\"id\":1,\"kind\":\"custom.mig\","
      "\"version\":2,\"conversation_id\":1,\"owner_task_id\":0,\"background\":false,"
      "\"abort_requested\":false,\"restarts\":1,\"in_flight\":true,\"status\":1,"
      "\"pending_outcome\":5,\"phase\":\"v2_run\",\"sleep_until_ms\":0,"
      "\"join_policy\":0,\"waiting_on\":[],\"input_json\":\"{}\","
      "\"checkpoint_json\":\"{\\\"phase\\\":\\\"v2_run\\\"}\",\"usage\":{}}],"
      "\"nested_calls\":[]}";
  pg_durable_destroy(d);

  pg_durable_options ropt = {.backend = PG_DURABLE_STORE_MEMORY,
                             .restart_limit = 2,
                             .memory_snapshot = {parked_snap, strlen(parked_snap)}};
  assert(pg_durable_open(&ropt, &d) == PG_DURABLE_OK);
  assert(pg_durable_register_task(d, &good_v2) == PG_DURABLE_OK);
  /* Reopen saw in_flight=true -> restarts incremented from 1 to 2 == restart_limit! */
  assert(pg_durable_task_get(d, 1, &ti) == PG_DURABLE_OK);
  assert(ti.restarts == 2 && ti.blocked == PG_BLOCKED_RESTART_LIMIT);
  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  assert(pg_durable_task_get(d, 1, &ti) == PG_DURABLE_OK);
  assert(ti.status == PG_TASK_RUNNING); /* Parked! Did not run! */

  /* Retry parked task -> resets restarts=0 -> runs to COMPLETED! */
  assert(pg_durable_task_retry(d, 1) == PG_DURABLE_OK);
  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  assert(pg_durable_task_get(d, 1, &ti) == PG_DURABLE_OK);
  assert(ti.status == PG_TASK_COMPLETED);
  pg_durable_destroy(d);
}

/* Queue continuation after individual task failure */
typedef struct {
  int calls;
} fail_first_model;
static pangu_status fail_first_req(void *ctx, pangu_core *owner,
                                   const pangu_core *request,
                                   pangu_model_event_sink sink,
                                   void *sink_ctx) {
  (void)owner;
  (void)request;
  fail_first_model *f = ctx;
  f->calls++;
  pangu_assistant_event start = {.kind = PANGU_ASSISTANT_START};
  if (f->calls == 1) {
    /* Non-retryable 400 error */
    pangu_content c = {.kind = PANGU_TEXT, .data = SL("bad request")};
    pangu_message m = {.role = PANGU_ASSISTANT,
                       .content = &c,
                       .content_count = 1,
                       .stop_reason = PANGU_ERROR,
                       .error = SL("HTTP 400 invalid input")};
    assert(sink(sink_ctx, &m, &start) == PANGU_OK);
    pangu_assistant_event err = {.kind = PANGU_ASSISTANT_ERROR,
                                 .reason = PANGU_ERROR};
    return sink(sink_ctx, &m, &err);
  }
  pangu_content c = {.kind = PANGU_TEXT, .data = SL("second-succeeded")};
  pangu_message m = {.role = PANGU_ASSISTANT,
                     .content = &c,
                     .content_count = 1,
                     .stop_reason = PANGU_STOP};
  assert(sink(sink_ctx, &m, &start) == PANGU_OK);
  pangu_assistant_event done = {.kind = PANGU_ASSISTANT_DONE,
                                .reason = PANGU_STOP};
  return sink(sink_ctx, &m, &done);
}

static void test_queue_continues_after_task_failure(const char *path) {
  rm_file(path);
  pg_durable_options opt = {
      .path = {path, strlen(path)}, .backend = PG_DURABLE_STORE_SQLITE, .create = 1};
  pg_durable *d = NULL;
  assert(pg_durable_open(&opt, &d) == PG_DURABLE_OK);
  fail_first_model fm = {0};
  pangu_loop_config lcfg = {.request_events = fail_first_req,
                            .has_request_ctx = 1,
                            .request_ctx = &fm};
  assert(pg_durable_set_execution(d, &lcfg, NULL, 0, NULL) == PG_DURABLE_OK);

  pangu_content c1 = {.kind = PANGU_TEXT, .data = SL("first-will-fail")};
  pangu_message m1 = {.role = PANGU_USER, .content = &c1, .content_count = 1};
  pangu_content c2 = {.kind = PANGU_TEXT, .data = SL("second-must-run")};
  pangu_message m2 = {.role = PANGU_USER, .content = &c2, .content_count = 1};
  pg_durable_submission_draft d1 = {.message = &m1};
  pg_durable_submission_draft d2 = {.message = &m2,
                                    .when_busy = PG_DURABLE_WHEN_BUSY_FOLLOW_UP};
  uint64_t s1 = 0, s2 = 0;
  assert(pg_durable_submit(d, 1, &d1, &s1) == PG_DURABLE_OK);
  assert(pg_durable_submit(d, 1, &d2, &s2) == PG_DURABLE_OK);

  assert(pg_durable_drain(d) == PG_DURABLE_OK);
  pg_durable_submission_record r1 = {0}, r2 = {0};
  assert(pg_durable_submission_get(d, s1, &r1) == PG_DURABLE_OK);
  assert(pg_durable_submission_get(d, s2, &r2) == PG_DURABLE_OK);
  assert(r1.status == PG_SUBMISSION_UNANSWERED && slice_eq(r1.reason, "failed"));
  assert(r2.status == PG_SUBMISSION_DONE);
  assert(fm.calls == 2);

  /* Reopen SQLite and verify durability of settled queue items */
  pg_durable_destroy(d);
  opt.create = 0;
  assert(pg_durable_open(&opt, &d) == PG_DURABLE_OK);
  assert(pg_durable_submission_get(d, s1, &r1) == PG_DURABLE_OK);
  assert(pg_durable_submission_get(d, s2, &r2) == PG_DURABLE_OK);
  assert(r1.status == PG_SUBMISSION_UNANSWERED && r2.status == PG_SUBMISSION_DONE);
  pg_durable_destroy(d);
  rm_file(path);
}

/* harness-blocked and cancellation-barrier: mark before any handler,
 * retain the mark across another restart, then clean up or explicitly orphan. */
static void test_abandon(int cancel) {
  const char *path = "r04-abandon.db";
  rm_file(path);
  pg_durable_options opt = {.backend = PG_DURABLE_STORE_SQLITE, .create = 1,
                            .path = {path, strlen(path)}};
  pg_durable *d;
  assert(!pg_durable_open(&opt, &d));
  pg_durable_task_create_options task = {.kind = SL("cleanup")};
  uint64_t owner, child;
  assert(!pg_durable_task_create_with_policy(d, &task, PG_RESTART_ABANDON, &owner));
  task.owner_task_id = owner;
  assert(!pg_durable_task_create(d, &task, &child));
  pg_durable_task_info info;
  assert(!pg_durable_drain(d));
  assert(!pg_durable_task_get(d, owner, &info) && !info.abort_requested);
  pg_durable_destroy(d);
  opt.create = 0;
  assert(!pg_durable_open(&opt, &d));
  int progressed;
  assert(!pg_durable_step(d, &progressed) && progressed);
  assert(!pg_durable_task_get(d, child, &info) && info.abort_requested);
  assert(slice_eq(info.abort_reason, "restart"));
  pg_durable_destroy(d);
  assert(!pg_durable_open(&opt, &d));
  assert(!pg_durable_drain(d));
  assert(!pg_durable_task_get(d, owner, &info) && info.abort_requested);
  assert(info.blocked == PG_BLOCKED_MISSING_TASK && slice_eq(info.abort_reason, "restart"));
  sleeper_ctx sc = {0};
  pg_durable_task_def def = {.name = SL("cleanup"), .version = 1,
      .initial_checkpoint_json = SL("{\"phase\":\"run\"}"),
      .run_phase = sleeper_run, .abort_phase = sleeper_abort, .ctx = &sc};
  if (cancel) {
    assert(!pg_durable_cancel_task(d, owner, SL("user")));
  } else {
    assert(!pg_durable_register_task(d, &def));
  }
  assert(!pg_durable_drain(d));
  pg_task_status expected = cancel ? PG_TASK_ORPHANED : PG_TASK_CANCELLED;
  assert(!pg_durable_task_get(d, owner, &info) && info.status == expected);
  assert(!pg_durable_task_get(d, child, &info) && info.status == expected);
  assert(sc.abort_called == (cancel ? 0 : 2) && !sc.completed_count);
  pg_durable_destroy(d);
  rm_file(path);
}

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "--seed-tasks")) {
    test_cancel_wait_vs_cancel_task_and_graph(argv[2]);
    return 0;
  }
  if (argc != 1) return 2;
  test_abandon(0);
  test_abandon(1);
  test_cancel_wait_vs_cancel_task_and_graph(NULL);
  test_parking_missing_def_and_migration();
  test_queue_continues_after_task_failure("r04-queue-fail.db");
  puts("DURABLE_R04_OK");
  return 0;
}
