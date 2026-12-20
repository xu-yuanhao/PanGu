/* Pi durable d5b3de22 harness-structured-output.test.ts */
#include "slices.h"
#include <assert.h>
#include <pangu/agent/durable.h>
#include <pangu/services/schema.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define S(s) ((pangu_slice){s, sizeof(s) - 1})

typedef struct {
  pg_durable *d;
  pangu_slice schema, value;
  const char *expected, *violation;
  int calls, reports, mixed, error;
  uint64_t owner;
} fixture;

static int equal(pangu_slice a, const char *b) {
  return a.len == strlen(b) && (!a.len || !memcmp(a.data, b, a.len));
}

static pangu_status model(void *ctx, pangu_core *owner, pangu_model_sink sink, void *out) {
  (void)ctx;
  size_t n = pangu_core_message_count(owner);
  const pangu_message *last = pangu_core_message_at(owner, n - 1);
  int first = last->role == PANGU_USER;
  if (!first) assert(last->role == PANGU_TOOL_RESULT && !last->structured_json.len);
  pangu_content c = first
      ? (pangu_content){.kind = PANGU_TOOL_CALL, .name = S("probe"), .id = S("id"), .data = S("{}")}
      : (pangu_content){.kind = PANGU_TEXT, .data = S("done")};
  pangu_message m = {.role = PANGU_ASSISTANT, .content = &c, .content_count = 1,
                     .stop_reason = first ? PANGU_TOOL_USE : PANGU_STOP};
  return sink(out, &m, 1);
}

static void report(void *ctx, pg_durable_report_kind kind, uint64_t id,
                   pangu_slice source, pangu_slice message) {
  fixture *f = ctx;
  assert(kind == PG_REPORT_HOOK && id == f->owner && equal(source, "probe"));
  assert(f->violation && slice_contains(message, f->violation));
  f->reports++;
}

static pangu_status value_tool(void *ctx, pangu_core *core, const pangu_content *call,
                               pangu_tool_sink sink, void *out) {
  (void)core;
  (void)call;
  fixture *f = ctx;
  f->calls++;
  pangu_content blocks[] = {{.kind = PANGU_TEXT, .data = S("value")},
                             {.kind = PANGU_IMAGE, .data = S("AAAA"), .mime_type = S("image/png")}};
  pangu_message m = {.role = PANGU_TOOL_RESULT, .content = blocks,
                     .content_count = f->mixed ? 2 : 1, .structured_json = f->value,
                     .is_error = f->error};
  return sink(out, &m, 1);
}

static void check_nested(fixture *f) {
  pangu_content call = {.kind = PANGU_TOOL_CALL, .id = S("child"),
                        .name = S("value"), .data = S("{}")};
  const pangu_message *m = NULL;
  assert(!pg_durable_execute_nested_tool_result(f->d, f->owner, S("step"), &call, &m));
  assert(m && m->is_error == (f->error || f->violation));
  if (f->violation) assert(m->error.len && slice_contains(m->error, f->violation));
  if (f->expected) assert(equal(m->structured_json, f->expected));
  else assert(!m->structured_json.len);
}

static pangu_status probe(void *ctx, pangu_core *core, const pangu_content *call,
                          pangu_tool_sink sink, void *out) {
  fixture *f = ctx;
  f->owner = pg_durable_active_tool_task(f->d);
  check_nested(f);
  return value_tool(ctx, core, call, sink, out);
}

static void run(fixture f) {
  pg_durable_options o = {.backend = PG_DURABLE_STORE_MEMORY, .create = 1,
                          .report = report, .report_ctx = &f};
  assert(!pg_durable_open(&o, &f.d));
  pg_durable_tool tools[] = {
      {.tool = {.name = S("probe"), .execute = probe, .ctx = &f}},
      {.tool = {.name = S("value"), .execute = value_tool, .ctx = &f}}};
  pangu_loop_config cfg = {.model = model};
  assert(!pg_durable_set_execution(f.d, &cfg, tools, 2, NULL));
  pangu_slice schemas[] = {f.schema, f.schema};
  assert(pg_durable_set_output_schemas(f.d, schemas, 1, pg_schema_check) == PG_DURABLE_INVALID);
  assert(!pg_durable_set_output_schemas(f.d, schemas, 2, pg_schema_check));
  pangu_content c = {.kind = PANGU_TEXT, .data = S("go")};
  pangu_message u = {.role = PANGU_USER, .content = &c, .content_count = 1};
  pg_durable_submission_draft draft = {.message = &u};
  uint64_t id;
  assert(!pg_durable_submit(f.d, 1, &draft, &id));
  assert(!pg_durable_drain(f.d));
  assert(f.calls == 2 && f.reports == !!f.violation);
  char *snapshot = NULL;
  size_t len = 0;
  assert(!pg_durable_export_snapshot(f.d, &snapshot, &len));
  pg_durable_destroy(f.d);
  o.create = 0;
  o.memory_snapshot = (pangu_slice){snapshot, len};
  assert(!pg_durable_open(&o, &f.d));
  free(snapshot);
  check_nested(&f);
  assert(f.calls == 2);
  const pangu_message *stored = pangu_core_message_at(pg_durable_messages(f.d, 1), 2);
  assert(stored && !stored->structured_json.len && stored->is_error == f.error);
  assert(equal(stored->content[0].data, "value"));
  pg_durable_destroy(f.d);
}

int main(void) {
  pangu_slice integer = S("{\"type\":\"integer\"}");
  run((fixture){.expected = "\"value\""});
  run((fixture){.mixed = 1, .expected = "[{\"type\":\"text\",\"text\":\"value\"},"
                 "{\"type\":\"image\",\"data\":\"AAAA\",\"mimeType\":\"image/png\"}]"});
  run((fixture){.schema = integer, .value = S("3"), .expected = "3"});
  run((fixture){.schema = S("{\"type\":\"null\"}"), .value = S("null"), .expected = "null"});
  run((fixture){.schema = integer, .value = S("\"3\""), .violation = "does not match"});
  run((fixture){.schema = integer, .violation = "returned no structuredOutput"});
  run((fixture){.value = S("3"), .violation = "declares no", .expected = "\"value\""});
  run((fixture){.schema = integer, .error = 1});
  run((fixture){.error = 1, .expected = "\"value\""});
  puts("DURABLE_OUTPUT_OK");
}
