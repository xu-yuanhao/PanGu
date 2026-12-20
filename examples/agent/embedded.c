#include "embedded.h"
#include <string.h>
#define S(x) ((pangu_slice){x, sizeof(x) - 1})
static pangu_message message(const char *text, pangu_content *c) {
  *c = (pangu_content){.kind = PANGU_TEXT, .data = {text, strlen(text)}};
  return (pangu_message){.role = PANGU_USER, .content = c, .content_count = 1};
}
static pangu_status model(void *ctx, pangu_core *core, pangu_model_sink sink,
                          void *data) {
  (void)ctx;
  if (!pangu_core_message_count(core)) return PANGU_TOOL_ERROR;
  pangu_content c = {.kind = PANGU_TEXT, .data = S("saved reply")};
  pangu_message m = {.role = PANGU_ASSISTANT,
                     .content = &c,
                     .content_count = 1,
                     .stop_reason = PANGU_STOP};
  return sink(data, &m, 1);
}
typedef struct {
  pangu_session *session;
  int calls, rejected_close, cancelled;
} host;

static pangu_status validate(void *ctx, pangu_slice schema, pangu_slice args) {
  (void)ctx;
  (void)schema;
  return args.len == 2 && !memcmp(args.data, "{}", 2) ? PANGU_OK
                                                      : PANGU_TOOL_ERROR;
}

static pangu_status execute(void *ctx, pangu_core *core,
                            const pangu_content *call, pangu_tool_sink sink,
                            void *data) {
  host *h = ctx;
  (void)call;
  (void)sink;
  (void)data;
  h->calls++;
  h->rejected_close = pg_session_close(h->session) == PG_SESSION_BUSY;
  pg_session_cancel(h->session);
  h->cancelled = pg_session_is_cancelled(h->session) && pangu_core_is_cancelled(core);
  return PANGU_CANCELLED;
}

static pangu_status request_tool(void *ctx, pangu_core *core,
                                 pangu_model_sink sink, void *data) {
  (void)ctx;
  if (pangu_core_is_cancelled(core))
    return PANGU_CANCELLED;
  size_t n = pangu_core_message_count(core);
  if (!n || pangu_core_message_at(core, n - 1)->role != PANGU_USER)
    return PANGU_TOOL_ERROR;
  pangu_content call = {.kind = PANGU_TOOL_CALL, .id = S("c1"),
                        .name = S("host"), .data = S("{}")};
  pangu_message m = {.role = PANGU_ASSISTANT, .content = &call,
                     .content_count = 1, .stop_reason = PANGU_TOOL_USE};
  return sink(data, &m, 1);
}

/* The embedding host chooses the storage location and supplies execution.
 * Reopening must neither repeat an interrupted effect nor carry cancellation
 * into a fresh turn. */
#define CHECK(test) do { if (!(test)) { failure = __LINE__; goto done; } } while (0)
int pg_example_embedded_check(pg_session_backend backend, pangu_slice path) {
  int failure = 0;
  pg_session_options o = {path, backend, 1, 0};
  host h = {0};
  CHECK(backend == PG_STORE_JSONL || backend == PG_STORE_SQLITE);
  CHECK(pg_session_open(&o, &h.session, NULL) == PG_SESSION_OK);
  pangu_tool tool = {.name = S("host"), .schema_json = S("{}"), .ctx = &h,
                     .validate = validate, .execute = execute};
  pangu_loop_config cfg = {.model = request_tool, .tools = &tool, .tool_count = 1};
  pangu_content c;
  pangu_message m = message("interrupt", &c);
  CHECK(pg_session_run(h.session, &m, 1, &cfg) == PG_SESSION_CANCELLED);
  CHECK(h.calls == 1 && h.rejected_close && h.cancelled);
  CHECK(!pg_session_is_cancelled(h.session));
  size_t count = pangu_core_message_count(pg_session_messages(h.session));
  uint64_t seq = pg_session_sequence(h.session);
  CHECK(count >= 2);
  pg_session_destroy(h.session);
  o.create = 0;
  CHECK(pg_session_open(&o, &h.session, NULL) == PG_SESSION_OK);
  CHECK(pg_session_sequence(h.session) == seq);
  CHECK(pangu_core_message_count(pg_session_messages(h.session)) == count);
  cfg.model = model;
  m = message("resume", &c);
  CHECK(pg_session_run(h.session, &m, 1, &cfg) == PG_SESSION_OK);
  pg_session_destroy(h.session);
  o.read_only = 1;
  CHECK(pg_session_open(&o, &h.session, NULL) == PG_SESSION_OK);
  const pangu_core *saved = pg_session_messages(h.session);
  CHECK(h.calls == 1 && pangu_core_message_count(saved) == count + 2);
  const pangu_message *last = pangu_core_message_at(saved, count + 1);
  CHECK(last && last->role == PANGU_ASSISTANT && last->content_count == 1);
  CHECK(last->content[0].data.len == 11 &&
         !memcmp(last->content[0].data.data, "saved reply", 11));
  CHECK(pg_session_begin(h.session) == PG_SESSION_READ_ONLY);
done:
  pg_session_destroy(h.session);
  return failure;
}
