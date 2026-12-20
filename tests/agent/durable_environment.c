/* Pi d5b3de22 env-node{,-conformance,-spill} and harness-tools-recovery.
 * Use the actual services plugins and their leases, including the process
 * pump, rather than emulating the tools inside a scripted model. */
#include "slices.h"
#include <assert.h>
#include <pangu/agent/durable.h>
#include <pangu/services/execution.h>
#include <pangu/services/schema.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <yyjson.h>

#define S(x) ((pangu_slice){x, sizeof(x) - 1})
typedef enum { READ_RANGE, HIDDEN, SPILL, CANCEL, BAD, CROSS_CHUNK, LONG_LINE, PAST_END, MISSING } scenario;
typedef struct {
  scenario test;
  pg_durable *d;
  char *saved;
  size_t len;
  int model_calls, prepared, cancelled;
} fixture;

static void boundary(void *ctx, pg_durable_boundary b, uint64_t id) {
  fixture *f = ctx;
  (void)id;
  if (b == PG_BOUNDARY_TOOL_INTENT && f->test == READ_RANGE && !f->saved)
    assert(!pg_durable_export_snapshot(f->d, &f->saved, &f->len));
}

static void pump(void *ctx) {
  fixture *f = ctx;
  if (f->test != CANCEL || f->cancelled) return;
  uint64_t task = pg_durable_active_tool_task(f->d);
  assert(task && !pg_durable_cancel_task(f->d, task, S("host cancellation")));
  f->cancelled = 1;
}

static pg_durable_status before(void *ctx, uint64_t task, const pangu_content *call,
                                char **args, char **reason) {
  (void)task;
  (void)args;
  (void)reason;
  fixture *f = ctx;
  f->prepared++;
  if (f->test == READ_RANGE) {
    yyjson_doc *doc = yyjson_read(call->data.data, call->data.len, 0);
    assert(doc && yyjson_get_uint(yyjson_obj_get(yyjson_doc_get_root(doc), "offset")) == 2);
    yyjson_doc_free(doc);
  }
  return PG_DURABLE_OK;
}

static pangu_status model(void *ctx, pangu_core *owner, pangu_model_sink sink, void *out) {
  fixture *f = ctx;
  assert(pangu_core_active_tool_count(owner) == 2);
  const pangu_tool *read_tool = pangu_core_active_tool_at(owner, 0);
  assert(read_tool && read_tool->schema_json.len && !read_tool->execute);
  pangu_content c = {.kind = PANGU_TEXT, .data = S("done")};
  if (!f->model_calls++) {
    c.kind = PANGU_TOOL_CALL;
    c.id = S("call");
    c.name = S("read");
    c.data = S("{\"path\":\"input\",\"offset\":\"2\",\"limit\":1}");
    if (f->test == CROSS_CHUNK) {
      c.data = S("{\"path\":\"lines\",\"offset\":2,\"limit\":2}");
    } else if (f->test == LONG_LINE) {
      c.data = S("{\"path\":\"lines\",\"limit\":1}");
    } else if (f->test == PAST_END) {
      c.data = S("{\"path\":\"lines\",\"offset\":4}");
    } else if (f->test == MISSING) {
      c.data = S("{\"path\":\"absent\"}");
    } else if (f->test == HIDDEN) {
      c.name = S("write");
      c.data = S("{\"path\":\"forbidden\",\"content\":\"no\"}");
    } else if (f->test == BAD) {
      c.data = S("{\"path\":[]}");
    } else if (f->test == SPILL || f->test == CANCEL) {
      c.name = S("bash");
      c.data = f->test == SPILL
          ? S("{\"command\":\"printf '%s:' $PG_MARK; cat input; printf '%060000d' 1; exit 7\"}")
          : S("{\"command\":\"sleep 30\"}");
    }
  }
  pangu_message m = {.role = PANGU_ASSISTANT, .content = &c, .content_count = 1,
                     .stop_reason = c.kind == PANGU_TOOL_CALL ? PANGU_TOOL_USE : PANGU_STOP};
  return sink(out, &m, 1);
}

static void run(fixture *f, const char *dir) {
  int resume = f->saved != NULL;
  pg_durable_options opts = {.backend = PG_DURABLE_STORE_MEMORY, .create = !resume,
      .on_boundary = boundary, .on_boundary_ctx = f, .memory_snapshot = {f->saved, f->len}};
  assert(!pg_durable_open(&opts, &f->d));
  pg_host *host = NULL;
  pg_scope *scope = NULL;
  assert(!pg_host_create(&host));
  pg_file_tools_config files = {.environment = pg_local_file_environment(dir),
                                .validate = pg_schema_validate};
  const char *env[] = {"PG_MARK=fixture", "PATH=/usr/bin:/bin", NULL};
  pg_execution_tools_config exec = {.cwd = dir, .env = env, .temp_directory = dir,
      .environment = pg_local_execution_environment(), .validate = pg_schema_validate,
      .poll = pump, .poll_ctx = f};
  assert(!pg_plugin_install(pg_host_root(host), &pg_file_tools_plugin, &files, sizeof(files), &scope));
  assert(!pg_plugin_install(pg_host_root(host), &pg_execution_tools_plugin, &exec, sizeof(exec), &scope));
  pg_lease *fl = NULL, *el = NULL;
  assert(!pg_service_acquire(pg_host_root(host), PG_NAME(PG_TOOLS_SERVICE), 1, &fl));
  assert(!pg_service_acquire(pg_host_root(host), PG_NAME(PG_EXECUTION_TOOLS_SERVICE), 1, &el));
  const pg_tools_service *fs = pg_lease_table(fl), *sh = pg_lease_table(el);
  pangu_tool declared[] = {fs->tools[0], sh->tools[0]};
  pg_durable_tool tools[] = {{.tool = declared[0], .replay = PG_TOOL_REPLAY_SAFE},
                             {.tool = declared[1]}, {.tool = fs->tools[1]}};
  pangu_loop_config cfg = {.model = model, .ctx = f, .tools = declared, .tool_count = 2};
  pg_durable_tool_hooks hooks = {.before_tool = before, .ctx = f};
  assert(!pg_durable_set_execution(f->d, &cfg, tools, 3, &hooks));
  if (!resume) {
    pangu_content text = {.kind = PANGU_TEXT, .data = S("go")};
    pangu_message m = {.role = PANGU_USER, .content = &text, .content_count = 1};
    pg_durable_submission_draft draft = {.message = &m};
    uint64_t id;
    assert(!pg_durable_submit(f->d, 1, &draft, &id));
  }
  assert(!pg_durable_drain(f->d));
  const pangu_core *messages = pg_durable_messages(f->d, 1);
  const pangu_message *r = pangu_core_message_at(messages, 2);
  assert(r && r->role == PANGU_TOOL_RESULT && r->content_count);
  assert(f->prepared == (f->test == BAD || f->test == HIDDEN ? 0 : 1));
  if (f->test == READ_RANGE) {
    assert(!r->is_error && slice_contains(r->content[0].data, resume ? "second" : "first"));
    assert(!slice_contains(r->content[0].data, "excluded"));
  } else if (f->test == CROSS_CHUNK) {
    pangu_slice expected = S("A界\xef\xbb\xbf\r\nlast");
    assert(!r->is_error && r->content[0].data.len == expected.len);
    assert(!memcmp(r->content[0].data.data, expected.data, expected.len));
  } else if (f->test == LONG_LINE) {
    assert(!r->is_error && slice_contains(r->content[0].data, "Line 1 exceeds"));
    assert(!slice_contains(r->content[0].data, "xxxx"));
  } else {
    assert(r->is_error);
    if (f->test == CANCEL) assert(f->cancelled);
    if (f->test == SPILL) {
      yyjson_doc *doc = yyjson_read(r->details_json.data, r->details_json.len, 0);
      assert(doc);
      yyjson_val *root = yyjson_doc_get_root(doc);
      assert(yyjson_get_int(yyjson_obj_get(root, "exitCode")) == 7);
      const char *path = yyjson_get_str(yyjson_obj_get(root, "fullOutputPath"));
      assert(path && !strncmp(path, dir, strlen(dir)));
      FILE *spill = fopen(path, "rb");
      char prefix[32];
      assert(spill && fread(prefix, 1, 32, spill) == 32);
      assert(!memcmp(prefix, "fixture:excluded\nfirst\n", 23));
      assert(!fseek(spill, 0, SEEK_END) && ftell(spill) > 60000);
      assert(!fclose(spill) && !remove(path));
      yyjson_doc_free(doc);
    }
  }
  pg_durable_destroy(f->d);
  pg_lease_release(el);
  pg_lease_release(fl);
  pg_host_destroy(host);
}

int main(void) {
  char one[] = "/tmp/pangu-env-a-XXXXXX", two[] = "/tmp/pangu-env-b-XXXXXX";
  assert(mkdtemp(one) && mkdtemp(two));
  char path[128];
  for (int i = 0; i < 2; ++i) {
    snprintf(path, sizeof(path), "%s/input", i ? two : one);
    FILE *file = fopen(path, "wb");
    assert(file && fprintf(file, "excluded\n%s\nexcluded\n", i ? "second" : "first") > 0);
    assert(!fclose(file));
  }
  /* The first byte of 界 ends the second 64 KiB libuv read. The second
   * line contains an interior BOM and CR, the last line has no terminator. */
  snprintf(path, sizeof(path), "%s/lines", one);
  FILE *lines = fopen(path, "wb");
  assert(lines);
  for (int i = 0; i < 2 * 65536 - 3; ++i) assert(fputc('x', lines) == 'x');
  assert(fputs("\nA界\xef\xbb\xbf\r\nlast", lines) >= 0 && !fclose(lines));
  for (int test = READ_RANGE; test <= MISSING; ++test) {
    fixture f = {.test = test};
    run(&f, one);
    if (test == READ_RANGE) {
      assert(f.saved);
      f.model_calls = 1;
      run(&f, two);
      free(f.saved);
    }
  }
  assert(!remove(path));
  for (int i = 0; i < 2; ++i) {
    snprintf(path, sizeof(path), "%s/input", i ? two : one);
    assert(!remove(path) && !rmdir(i ? two : one));
  }
  puts("DURABLE_ENVIRONMENT_OK");
}
