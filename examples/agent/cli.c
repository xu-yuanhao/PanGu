#ifdef PANGU_AGENT_RESOURCES
#include <pangu/services/extensions.h>
#include <pangu/services/ui.h>
#endif
#ifdef PANGU_CLI_DURABLE
#include <pangu/agent/durable.h>
#endif
#include <pangu/agent/app.h>
#include <uv.h>
#ifdef PANGU_AGENT_CODEMODE
#include <pangu/services/codemode.h>
#endif
#ifdef PANGU_AGENT_MCP
#include "mcp_config.h"
#include <yyjson.h>
#endif
#ifdef PANGU_AGENT_RESOURCES
#include <pangu/services/resources.h>
#endif
#ifdef PANGU_AGENT_TUI
#include <pangu/tui/plugin.h>
#endif
#ifdef PANGU_AGENT_REAL
#include <pangu/services/execution.h>
#include <pangu/services/model.h>
#include <pangu/services/tools.h>
#include <sys/stat.h>
#endif
#if defined(PANGU_AGENT_SCHEMA) || defined(PANGU_AGENT_MCP)
#include <pangu/services/schema.h>
#endif
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define SL(s) ((pangu_slice){s, sizeof(s) - 1})
static volatile sig_atomic_t interrupted;
static void interrupt_handler(int number) {
  (void)number;
  interrupted = 1;
}
static pangu_slice string(const char *s) {
  return (pangu_slice){s, s ? strlen(s) : 0};
}
static pangu_status demo(void *ctx, pangu_core *c, const pangu_core *request,
                         pangu_model_sink sink, void *data) {
  (void)ctx;
  (void)request;
  if (pangu_core_is_cancelled(c))
    return PANGU_CANCELLED;
  pangu_content text = {.kind = PANGU_TEXT,
                        .data = SL("PanGu deterministic demo response")};
  pangu_message m = {.role = PANGU_ASSISTANT,
                     .content = &text,
                     .content_count = 1,
                     .stop_reason = PANGU_STOP};
  return sink(data, &m, 1);
}
static void print_message(const pangu_message *m) {
  if (m->role == PANGU_SYSTEM && !m->content_count)
    return;
  printf("%s: ", m->role == PANGU_USER          ? "user"
                 : m->role == PANGU_ASSISTANT   ? "assistant"
                 : m->role == PANGU_TOOL_RESULT ? "tool"
                                                : "context");
  for (size_t i = 0; i < m->content_count; i++) {
    if (m->content[i].kind == PANGU_TEXT)
      fwrite(m->content[i].data.data, 1, m->content[i].data.len, stdout);
    else if (m->content[i].kind == PANGU_TOOL_CALL)
      printf("[tool %.*s]", (int)m->content[i].name.len,
             m->content[i].name.data);
  }
  if (m->role == PANGU_ASSISTANT &&
      (m->stop_reason == PANGU_ERROR || m->stop_reason == PANGU_ABORTED))
    fputs(m->stop_reason == PANGU_ABORTED ? "[cancelled]" : "[model failed]",
          stdout);
  putchar('\n');
  fflush(stdout);
}
static void event(void *ctx, pangu_session *s, const pg_session_event *e) {
  (void)ctx;
  (void)s;
  if (e->kind == PG_SESSION_LIVE && e->live->kind == PANGU_MESSAGE_END)
    print_message(e->live->message);
}
#ifdef PANGU_AGENT_REAL
static pangu_status poll(void *ctx, pangu_core *owner) {
  pg_agent_app_poll(ctx, owner);
  if (interrupted)
    pangu_core_cancel(owner);
  return pangu_core_is_cancelled(owner) ? PANGU_CANCELLED : PANGU_OK;
}
static void exec_poll(void *ctx) {
  pg_agent_app *app = ctx;
  pg_agent_app_poll(app, NULL);
  if (interrupted)
    pg_session_cancel(pg_agent_app_session(app));
}
#endif
typedef enum {
  ACTION_INPUT,
  TREE,
  SWITCH,
  RESET,
  COMPACT,
  SUMMARY,
  USAGE,
  ENQUEUE,
  RESUME,
  QUEUES,
  CLEAR_QUEUE,
  RELOAD,
  SET_NAME,
  SET_LABEL,
  SET_MODEL,
  SET_THINKING,
  RETRY,
  FORK
} action_kind;
typedef struct {
  action_kind kind;
  const char *text;
  const char *extra;
  uint64_t number;
} action;
static int number(const char *text, uint64_t *out) {
  if (!text || !*text || *text == '-')
    return 0;
  char *end;
  errno = 0;
  unsigned long long n = strtoull(text, &end, 10);
  if (errno || *end)
    return 0;
  *out = (uint64_t)n;
  return 1;
}
static void show_tree(pangu_session *s) {
  pangu_slice sname = pg_session_name(s);
  if (sname.len)
    printf("Session: %.*s\n", (int)sname.len, sname.data);
  for (size_t i = 0; i < pg_session_entry_count(s); i++) {
    pg_session_entry e;
    if (pg_session_entry_at(s, i, &e) != PG_SESSION_OK)
      break;
    printf("%c entry=%llu parent=%llu kind=%s",
           e.id == pg_session_leaf(s) ? '*' : ' ', (unsigned long long)e.id,
           (unsigned long long)e.parent,
           e.kind == PG_ENTRY_MESSAGE    ? "message"
           : e.kind == PG_ENTRY_RESET    ? "reset"
           : e.kind == PG_ENTRY_OMISSION ? "omission"
           : e.kind == PG_ENTRY_MODEL    ? "model"
           : e.kind == PG_ENTRY_THINKING ? "thinking"
                                         : "compaction");
    if (e.first_kept)
      printf(" kept=%llu", (unsigned long long)e.first_kept);
    pangu_slice lbl = pg_session_label(s, e.id);
    if (lbl.len)
      printf(" label=%.*s", (int)lbl.len, lbl.data);
    putchar('\n');
  }
}
static int usage(void) {
  fputs("usage: pangu_agent_cli create|open FILE [--approval ask|never] [--sqlite] [--demo TEXT ... | "
        "--prompt TEXT ... | --deepseek TEXT ... | --tui-demo | --tui] [--cwd DIR] [--agent-dir "
        "DIR] [--trust-project] [--no-tools] [--exec-tools] [--plugin LOCAL_PATH ...]\n"
#ifdef PANGU_AGENT_CODEMODE
        "--codemode enables JavaScript tools. --tool-search defers MCP tools until discovery.\n"
#endif
        "--plugin explicitly executes trusted native code, in path order; "
        "relative paths use --cwd. Plugins accept NULL/0 config.\n"
        "--mcp-config FILE explicitly executes trusted stdio server commands; "
        "relative config/cwd paths use --cwd.\n"
#ifdef PANGU_AGENT_RESOURCES
        "--extensions-dir TRUSTED_ABSOLUTE_DIR (executes native packages)\n"
#endif
#ifdef PANGU_CLI_DURABLE
        "--tasks-db EXISTING_SQLITE_FILE\n"
#endif
        "Models: loads <agent-dir>/models.json via model catalog when present; "
        "otherwise falls back to DeepSeek (auth.json, DEEPSEEK_API_KEY, "
        "PANGU_MODEL, PANGU_DEEPSEEK_ENDPOINT).\n"
        "Resources: user ~/.pangu/agent (or PANGU_AGENT_DIR/--agent-dir); "
        "project .pangu requires --trust-project; --reload between inputs.\n"
        "Commands in order: --tree --switch ID --reset --handoff TEXT "
        "--compact KEEP_TOKENS --compact-summary FIRST_KEPT TEXT --usage "
        "--name TEXT --label ID TEXT --model PROVIDER MODEL_ID "
        "--thinking off|minimal|low|medium|high|xhigh --retry --fork FILE\n"
        "Mailbox: --steer TEXT --follow-up TEXT --queues --resume "
        "--resume-demo --clear-queue steering|follow-up\n",
        stderr);
  return 2;
}
#ifdef PANGU_AGENT_REAL
static int read_models_json(const char *agent_dir, char **out, size_t *out_len) {
  *out = NULL;
  *out_len = 0;
  if (!agent_dir || !*agent_dir)
    return 0;
  size_t n = strlen(agent_dir);
  static const char suffix[] = "/models.json";
  if (n > SIZE_MAX - sizeof(suffix))
    return -1;
  char *path = malloc(n + sizeof(suffix));
  if (!path)
    return -1;
  memcpy(path, agent_dir, n);
  memcpy(path + n, suffix, sizeof(suffix));
  uv_fs_t req;
  int fd = uv_fs_open(NULL, &req, path, UV_FS_O_RDONLY, 0, NULL);
  uv_fs_req_cleanup(&req);
  free(path);
  if (fd < 0)
    return (fd == UV_ENOENT || fd == UV_ENOTDIR) ? 0 : -1;
  int st = uv_fs_fstat(NULL, &req, fd, NULL);
  uint64_t size = st == 0 ? req.statbuf.st_size : 0;
  uint64_t mode = st == 0 ? req.statbuf.st_mode : 0;
  uv_fs_req_cleanup(&req);
  if (st != 0 || (mode & S_IFMT) != S_IFREG || size > 16u * 1024u * 1024u) {
    uv_fs_close(NULL, &req, fd, NULL);
    uv_fs_req_cleanup(&req);
    return -1;
  }
  char *buf = malloc((size_t)size + 1);
  if (!buf) {
    uv_fs_close(NULL, &req, fd, NULL);
    uv_fs_req_cleanup(&req);
    return -1;
  }
  size_t total = 0;
  while (total < (size_t)size) {
    size_t chunk = (size_t)size - total;
    if (chunk > (size_t)UINT_MAX)
      chunk = (size_t)UINT_MAX;
    uv_buf_t b = uv_buf_init(buf + total, (unsigned int)chunk);
    ssize_t got = uv_fs_read(NULL, &req, fd, &b, 1, (int64_t)total, NULL);
    uv_fs_req_cleanup(&req);
    if (got < 0) {
      free(buf);
      uv_fs_close(NULL, &req, fd, NULL);
      uv_fs_req_cleanup(&req);
      return -1;
    }
    if (got == 0)
      break;
    total += (size_t)got;
  }
  uv_fs_close(NULL, &req, fd, NULL);
  uv_fs_req_cleanup(&req);
  buf[total] = '\0';
  *out = buf;
  *out_len = total;
  return 1;
}
#endif
static pangu_loop_config effective_loop(pangu_loop_config base,
                                        pangu_session *session, int real,
                                        int has_catalog,
                                        const char *env_model) {
  if (!real)
    return base;
  pg_session_model sm = pg_session_model_state(session);
  if (sm.provider.len || sm.model_id.len) {
    base.model_config = (pangu_model_config){0};
    return base;
  }
  base.model_config = (pangu_model_config){0};
  if (env_model && *env_model)
    base.model_config.id = string(env_model);
  if (!has_catalog) {
    base.model_config.provider = SL("deepseek");
    base.model_config.api = SL("openai-completions");
#ifndef PANGU_AGENT_RESOURCES
    if (!base.model_config.id.len)
      base.model_config.id = SL("deepseek-chat");
#endif
  }
  return base;
}
#if defined(PANGU_AGENT_REAL) && !defined(PANGU_AGENT_RESOURCES)
static pangu_status environment_key(void *ctx, pangu_core *owner,
                                     pangu_slice provider,
                                     pangu_api_key_sink sink, void *out) {
  (void)ctx;
  (void)owner;
  if (provider.len != 8 || memcmp(provider.data, "deepseek", 8))
    return PANGU_OK;
  const char *key = getenv("DEEPSEEK_API_KEY");
  return key && *key ? sink(out, string(key)) : PANGU_OK;
}
#endif
#ifdef PANGU_AGENT_MCP
static void mcp_poll(void *ctx) {
  pg_agent_app *app = ctx;
  pg_agent_app_poll(app, NULL);
  if (interrupted)
    pg_session_cancel(pg_agent_app_session(app));
}
#ifdef PANGU_AGENT_MCP_OAUTH
static pangu_status oauth_poll(void *ctx) {
  mcp_poll(ctx);
  if (interrupted || pg_session_is_cancelled(pg_agent_app_session(ctx)))
    return PANGU_CANCELLED;
  return PANGU_OK;
}
#endif
typedef struct {
  int dirty;
  pg_scope *catalog;
} mcp_server;

typedef struct retired_mcp {
  struct retired_mcp *next;
  pg_scope *aggregate, *catalog;
} retired_mcp;

typedef struct {
  pg_cli_mcp_config *parsed;
  pg_scope *root, *aggregate;
  pg_dependency *sources;
  mcp_server *servers;
  size_t count, base;
  retired_mcp *retired;
} mcp_runtime;

static void mcp_notification(void *ctx, pangu_slice frame) {
  mcp_server *server = ctx;
  yyjson_doc *doc = yyjson_read(frame.data, frame.len, 0);
  yyjson_val *method = yyjson_obj_get(yyjson_doc_get_root(doc), "method");
  if (yyjson_equals_str(method, "notifications/tools/list_changed"))
    server->dirty = 1;
  yyjson_doc_free(doc);
}

static void mcp_drained(void *ctx) {
  mcp_runtime *m = ctx;
  while (m->retired) {
    retired_mcp *old = m->retired;
    m->retired = old->next;
    pg_scope_dispose(old->aggregate);
    if (old->catalog) pg_scope_dispose(old->catalog);
    free(old);
  }
}

static pg_status publish_mcp(mcp_runtime *m, pg_scope **out) {
  return pg_tools_aggregate_install(m->root, PG_NAME(PG_TOOLS_SERVICE),
                                    m->sources, m->base + m->count, out);
}

static int refresh_mcp(void *ctx, pangu_core *core) {
  mcp_runtime *m = ctx;
  int changed = 0;
  for (size_t i = 0; i < m->count && !pangu_core_is_cancelled(core); ++i) {
    mcp_server *server = &m->servers[i];
    if (!server->dirty) continue;
    retired_mcp *old = malloc(sizeof(*old));
    if (!old) break;
    /* Coalesce notifications, but keep any arriving during this listing. */
    server->dirty = 0;
    pg_scope *catalog = NULL, *aggregate = NULL;
    pg_name name = m->sources[m->base + i].name;
    if (pg_mcp_tools_refresh(m->root, name, core, &catalog) != PG_OK ||
        publish_mcp(m, &aggregate) != PG_OK) {
      if (catalog) pg_scope_dispose(catalog);
      free(old);
      if (!pangu_core_is_cancelled(core))
        fputs("MCP tools refresh failed, keeping previous tools\n", stderr);
      continue;
    }
    *old = (retired_mcp){m->retired, m->aggregate, server->catalog};
    m->retired = old;
    m->aggregate = aggregate;
    server->catalog = catalog;
    changed = 1;
  }
  return changed;
}

static int install_mcp(pg_agent_app *app, const char *file, const char *cwd,
                       const char *agent_dir, mcp_runtime *m) {
  (void)agent_dir;
  if (pg_cli_mcp_read(file, cwd, &m->parsed) != PG_OK) return 0;
  pg_cli_mcp_config *parsed = m->parsed;
  size_t count = m->count = pg_cli_mcp_count(parsed);
  if (count >= SIZE_MAX / sizeof(pg_dependency)) return 0;
  m->sources = calloc(count + 1, sizeof(*m->sources));
  m->servers = calloc(count, sizeof(*m->servers));
  if (!m->sources || (count && !m->servers)) return 0;
  pg_scope *root = m->root = pg_agent_app_scope(app), *scope = NULL;
  /* Preserve a stable local-only dependency. Using pangu.tools again would
   * pull the previous aggregate and its removed tools into the new one. */
  pg_dependency local = {PG_NAME(PG_TOOLS_SERVICE), 1};
  pg_name base = PG_NAME("pangu.agent.mcp.local");
  pg_status status = pg_tools_aggregate_install(root, base, &local, 1, &scope);
  if (status == PG_OK)
    m->sources[m->base++] = (pg_dependency){base, 1};
  else if (status == PG_NOT_FOUND)
    status = PG_OK;
  for (size_t i = 0; status == PG_OK && i < count; i++) {
    const pg_mcp_http_config *http = pg_cli_mcp_http_at(parsed, i);
    if (http) {
#ifdef PANGU_AGENT_MCP_HTTP
      pg_mcp_http_config config = *http;
      config.validate = pg_schema_validate;
      config.poll = mcp_poll;
      config.poll_ctx = app;
      config.events = (pg_mcp_events){.ctx = &m->servers[i],
                                       .notification = mcp_notification};
#ifdef PANGU_AGENT_MCP_OAUTH
      pg_cli_oauth *auth = pg_cli_oauth_at(parsed, i);
      if (auth)
        status = pg_cli_oauth_install(auth, root, &config, agent_dir, oauth_poll);
      else
#endif
        status = pg_plugin_install(root, &pg_mcp_http_plugin, &config,
                                 sizeof(config), &scope);
#else
      status = PG_NOT_FOUND;
#endif
    } else {
      pg_mcp_stdio_config config = *pg_cli_mcp_at(parsed, i);
      config.validate = pg_schema_validate;
      config.poll = mcp_poll;
      config.poll_ctx = app;
      config.events = (pg_mcp_events){.ctx = &m->servers[i],
                                       .notification = mcp_notification};
      status = pg_plugin_install(root, &pg_mcp_stdio_plugin, &config,
                                 sizeof(config), &scope);
    }
    if (status == PG_OK)
      m->sources[m->base + i] = (pg_dependency){pg_cli_mcp_at(parsed, i)->service_name, 1};
  }
  return status == PG_OK && publish_mcp(m, &m->aggregate) == PG_OK &&
         pg_agent_app_set_tool_refresh(app, m, refresh_mcp, mcp_drained) == PG_OK;
}
#endif
int main(int argc, char **argv) {
  if (argc < 3 || (strcmp(argv[1], "create") && strcmp(argv[1], "open")))
    return usage();
  int real = 0, tui = 0, no_tools = 0, exec_tools = 0, mode = 0;
#ifdef PANGU_AGENT_RESOURCES
  const char *extensions_dir = NULL;
#endif
#ifdef PANGU_CLI_DURABLE
  const char *tasks_db = NULL;
#endif
  const char *cwd_arg = NULL, *agent_dir = getenv("PANGU_AGENT_DIR");
  const char *mcp_file = NULL;
  int trust_project = 0;
  pg_session_backend backend = PG_STORE_JSONL;
  pg_app_approval_policy approval = PG_APP_APPROVAL_DISABLED;
#ifdef PANGU_AGENT_MCP
  mcp_runtime mcp = {0};
#endif
#ifdef PANGU_AGENT_CODEMODE
  unsigned code_flags = 0;
#endif
  action *prompts = calloc((size_t)argc, sizeof(*prompts));
  int needs_model = 0;
  if (!prompts)
    return 1;
  size_t count = 0, native_count = 0;
  for (int i = 3; i < argc; i++) {
    if (!strcmp(argv[i], "--sqlite"))
      backend = PG_STORE_SQLITE;
    else if (!strcmp(argv[i], "--approval") && i + 1 < argc) {
      const char *policy = argv[++i];
      if (!strcmp(policy, "ask")) approval = PG_APP_APPROVAL_ASK;
      else if (!strcmp(policy, "never")) approval = PG_APP_APPROVAL_NEVER;
      else { free(prompts); return usage(); }
    }
#ifdef PANGU_AGENT_CODEMODE
    else if (!strcmp(argv[i], "--codemode"))
      code_flags |= PG_APP_CODEMODE;
    else if (!strcmp(argv[i], "--tool-search"))
      code_flags |= PG_APP_TOOL_SEARCH;
#endif
    else if (!strcmp(argv[i], "--no-tools"))
      no_tools = 1;
    else if (!strcmp(argv[i], "--exec-tools"))
      exec_tools = 1;
    else if (!strcmp(argv[i], "--trust-project"))
      trust_project = 1;
#ifdef PANGU_AGENT_RESOURCES
    else if (!strcmp(argv[i], "--extensions-dir") && i + 1 < argc)
      extensions_dir = argv[++i];
#endif
#ifdef PANGU_CLI_DURABLE
    else if (!strcmp(argv[i], "--tasks-db") && i + 1 < argc)
      tasks_db = argv[++i];
#endif
    else if (!strcmp(argv[i], "--agent-dir") && i + 1 < argc)
      agent_dir = argv[++i];
    else if (!strcmp(argv[i], "--mcp-config") && i + 1 < argc &&
             argv[i + 1][0] && !mcp_file)
      mcp_file = argv[++i];
    else if (!strcmp(argv[i], "--plugin") && i + 1 < argc && argv[i + 1][0])
      prompts[(size_t)argc - 1 - native_count++] =
          (action){ACTION_INPUT, argv[++i], NULL, 0}; /* Paths occupy the unused tail. */
    else if (!strcmp(argv[i], "--reload") && !tui)
      prompts[count++] = (action){RELOAD, NULL, NULL, 0};
    else if (!strcmp(argv[i], "--name") && i + 1 < argc && !tui)
      prompts[count++] = (action){SET_NAME, argv[++i], NULL, 0};
    else if (!strcmp(argv[i], "--label") && i + 2 < argc && !tui) {
      uint64_t id;
      if (!number(argv[++i], &id)) {
        free(prompts);
        return usage();
      }
      prompts[count++] = (action){SET_LABEL, argv[++i], NULL, id};
    } else if (!strcmp(argv[i], "--model") && i + 2 < argc && !tui) {
      const char *prov = argv[++i], *mid = argv[++i];
      prompts[count++] = (action){SET_MODEL, prov, mid, 0};
    } else if (!strcmp(argv[i], "--thinking") && i + 1 < argc && !tui) {
      const char *lv = argv[++i];
      pangu_thinking_level tl;
      if (!strcmp(lv, "off")) tl = PANGU_THINKING_OFF;
      else if (!strcmp(lv, "minimal")) tl = PANGU_THINKING_MINIMAL;
      else if (!strcmp(lv, "low")) tl = PANGU_THINKING_LOW;
      else if (!strcmp(lv, "medium")) tl = PANGU_THINKING_MEDIUM;
      else if (!strcmp(lv, "high")) tl = PANGU_THINKING_HIGH;
      else if (!strcmp(lv, "xhigh")) tl = PANGU_THINKING_XHIGH;
      else { free(prompts); return usage(); }
      prompts[count++] = (action){SET_THINKING, NULL, NULL, (uint64_t)tl};
    } else if (!strcmp(argv[i], "--retry") && !tui) {
      needs_model = 1;
      prompts[count++] = (action){RETRY, NULL, NULL, 0};
    } else if (!strcmp(argv[i], "--fork") && i + 1 < argc && !tui)
      prompts[count++] = (action){FORK, argv[++i], NULL, 0};
    else if (!strcmp(argv[i], "--cwd") && i + 1 < argc)
      cwd_arg = argv[++i];
    else if (!strcmp(argv[i], "--demo") || !strcmp(argv[i], "--deepseek") ||
             !strcmp(argv[i], "--prompt")) {
      int next = !strcmp(argv[i], "--demo") ? 1 : 2;
      if (tui || (mode && mode != next) || i + 1 >= argc) {
        free(prompts);
        return usage();
      }
      mode = next;
      real = next == 2;
      prompts[count++] = (action){ACTION_INPUT, argv[++i], NULL, 0};
    } else if (!strcmp(argv[i], "--tui-demo") || !strcmp(argv[i], "--tui")) {
      if (mode || count) {
        free(prompts);
        return usage();
      }
      mode = 3;
      tui = 1;
      real = !strcmp(argv[i], "--tui");
    } else if ((!strcmp(argv[i], "--steer") ||
                !strcmp(argv[i], "--follow-up")) &&
               i + 1 < argc && !tui) {
      pangu_queue_kind kind =
          !strcmp(argv[i], "--steer") ? PANGU_STEERING : PANGU_FOLLOW_UP;
      prompts[count++] = (action){ENQUEUE, argv[++i], NULL, kind};
    } else if ((!strcmp(argv[i], "--resume") ||
                !strcmp(argv[i], "--resume-demo")) &&
               !tui) {
      if (!strcmp(argv[i], "--resume-demo")) {
        if (mode && mode != 1) {
          free(prompts);
          return usage();
        }
        mode = 1;
        real = 0;
      } else
        needs_model = 1;
      prompts[count++] = (action){RESUME, NULL, NULL, 0};
    } else if (!strcmp(argv[i], "--queues") && !tui) {
      prompts[count++] = (action){QUEUES, NULL, NULL, 0};
    } else if (!strcmp(argv[i], "--clear-queue") && i + 1 < argc && !tui) {
      const char *name = argv[++i];
      if (strcmp(name, "steering") && strcmp(name, "follow-up")) {
        free(prompts);
        return usage();
      }
      prompts[count++] = (action){CLEAR_QUEUE, NULL, NULL,
                                  !strcmp(name, "steering") ? PANGU_STEERING
                                                            : PANGU_FOLLOW_UP};
    } else if (!strcmp(argv[i], "--tree") || !strcmp(argv[i], "--usage") ||
               !strcmp(argv[i], "--reset")) {
      if (tui) {
        free(prompts);
        return usage();
      }
      prompts[count++] = (action){!strcmp(argv[i], "--tree")    ? TREE
                                  : !strcmp(argv[i], "--usage") ? USAGE
                                                                : RESET,
                                  NULL, NULL, 0};
    } else if (!strcmp(argv[i], "--handoff") && i + 1 < argc && !tui) {
      prompts[count++] = (action){RESET, argv[++i], NULL, 0};
    } else if ((!strcmp(argv[i], "--switch") || !strcmp(argv[i], "--compact") ||
                !strcmp(argv[i], "--compact-summary")) &&
               i + 1 < argc && !tui) {
      action_kind kind = !strcmp(argv[i], "--switch")    ? SWITCH
                         : !strcmp(argv[i], "--compact") ? COMPACT
                                                         : SUMMARY;
      uint64_t n;
      if (!number(argv[++i], &n) || (kind == COMPACT && n > SIZE_MAX)) {
        free(prompts);
        return usage();
      }
      const char *text = NULL;
      if (kind == SUMMARY) {
        if (i + 1 >= argc) {
          free(prompts);
          return usage();
        }
        text = argv[++i];
      }
      if (kind == COMPACT)
        needs_model = 1;
      prompts[count++] = (action){kind, text, NULL, n};
    } else {
      free(prompts);
      return usage();
    }
  }
  if (!mode && needs_model)
    real = 1;
#ifndef PANGU_AGENT_MCP
  if (mcp_file) {
    fputs("MCP stdio with mature Schema support was not built\n", stderr);
    free(prompts);
    return 1;
  }
#endif
#ifndef PANGU_AGENT_REAL
  if (real) {
    fputs("Model service was not built\n", stderr);
    free(prompts);
    return 1;
  }
#endif
#ifndef PANGU_AGENT_TUI
  if (tui) {
    fputs("TUI was not built\n", stderr);
    free(prompts);
    return 1;
  }
#endif
#ifndef PANGU_AGENT_RESOURCES
  int wants_resources = trust_project
#ifndef PANGU_AGENT_REAL
                        || agent_dir != NULL
#endif
      ;
  for (size_t i = 0; i < count; i++)
    if (prompts[i].kind == RELOAD)
      wants_resources = 1;
  if (wants_resources) {
    fputs("Resource service was not built\n", stderr);
    free(prompts);
    return 1;
  }
#endif
#ifndef PANGU_AGENT_SCHEMA
  if (real && !no_tools) {
    fputs("Mature Schema adapter was not built; install it or explicitly "
          "select --no-tools\n",
          stderr);
    free(prompts);
    return 1;
  }
#endif
  int have_policy = 0;
  pg_compaction_policy automatic_policy = {0};
  const char *capacity = getenv("PANGU_CONTEXT_TOKENS");
  if (capacity && (real || tui)) {
    uint64_t context = 0, reserve = 16384, keep = 20000;
    const char *r = getenv("PANGU_RESERVE_TOKENS"),
               *k = getenv("PANGU_KEEP_RECENT_TOKENS");
    if (!number(capacity, &context) || (r && !number(r, &reserve)) ||
        (k && !number(k, &keep)) || context > SIZE_MAX || reserve > SIZE_MAX ||
        keep > SIZE_MAX || !context || reserve >= context) {
      fputs("Invalid compaction capacity/reserve/keep configuration\n", stderr);
      free(prompts);
      return 2;
    }
    automatic_policy = (pg_compaction_policy){1, (size_t)context,
                                              (size_t)reserve, (size_t)keep};
    have_policy = 1;
  }
  size_t cwd_size = 4096;
  char *cwd = malloc(cwd_size), *user_dir = NULL;
  if (!cwd) {
    free(prompts);
    return 1;
  }
  int cwd_code;
  while ((cwd_code = uv_cwd(cwd, &cwd_size)) == UV_ENOBUFS) {
    char *next = realloc(cwd, cwd_size);
    if (!next) {
      free(cwd);
      free(prompts);
      return 1;
    }
    cwd = next;
  }
  if (!cwd_code && cwd_arg) {
    uv_fs_t request;
    cwd_code = uv_fs_realpath(NULL, &request, cwd_arg, NULL);
    if (!cwd_code) {
      size_t n = strlen(request.ptr);
      char *next = malloc(n + 1);
      if (next)
        memcpy(next, request.ptr, n + 1);
      if (!next)
        cwd_code = UV_ENOMEM;
      else {
        free(cwd);
        cwd = next;
      }
    }
    uv_fs_req_cleanup(&request);
  }
  if (cwd_code) {
    free(cwd);
    free(prompts);
    return 1;
  }
#if defined(PANGU_AGENT_RESOURCES) || defined(PANGU_AGENT_REAL) || defined(PANGU_AGENT_MCP_OAUTH)
  if (!agent_dir) {
    size_t home_size = 4096;
    char *home = malloc(home_size);
    if (!home) {
      free(cwd);
      free(prompts);
      return 1;
    }
    int code;
    while ((code = uv_os_homedir(home, &home_size)) == UV_ENOBUFS) {
      char *next = realloc(home, home_size);
      if (!next) {
        free(home);
        free(cwd);
        free(prompts);
        return 1;
      }
      home = next;
    }
    if (code) {
      free(home);
      free(cwd);
      free(prompts);
      return 1;
    }
    size_t n = strlen(home);
    user_dir = malloc(n + sizeof("/.pangu/agent"));
    if (user_dir) {
      memcpy(user_dir, home, n);
      memcpy(user_dir + n, "/.pangu/agent", sizeof("/.pangu/agent"));
    }
    free(home);
    if (!user_dir) {
      free(cwd);
      free(prompts);
      return 1;
    }
    agent_dir = user_dir;
  } else if (*agent_dir != '/' &&
             !(strlen(agent_dir) > 2 && agent_dir[1] == ':')) {
    size_t n = strlen(cwd), m = strlen(agent_dir);
    if (m > SIZE_MAX - n - 2) {
      free(cwd);
      free(prompts);
      return 1;
    }
    user_dir = malloc(n + m + 2);
    if (!user_dir) {
      free(cwd);
      free(prompts);
      return 1;
    }
    memcpy(user_dir, cwd, n);
    user_dir[n] = '/';
    memcpy(user_dir + n + 1, agent_dir, m + 1);
    agent_dir = user_dir;
  }
#else
  (void)agent_dir;
#endif
#ifdef PANGU_AGENT_RESOURCES
  pg_resources_config resources = {.user_directory = agent_dir,
                                   .cwd = cwd,
                                   .project_trusted = trust_project};
  pg_app_plugin plugins[] = {
      {&pg_resources_plugin, &resources, sizeof(resources)}};
#else
  (void)trust_project;
#endif
  pg_session_options options = {string(argv[2]), backend,
                                !strcmp(argv[1], "create"), 0};
  pg_agent_app *app = NULL;
  if (pg_agent_app_open(&options,
#ifdef PANGU_AGENT_RESOURCES
                        plugins, 1,
#else
                        NULL, 0,
#endif
                        &app) != PG_OK) {
    fputs("session open failed\n", stderr);
    free(cwd);
    free(user_dir);
    free(prompts);
    return 1;
  }
  int rc = 0, has_catalog = 0;
  pg_scope *installed_scope = NULL;
  (void)installed_scope;
#ifdef PANGU_CLI_DURABLE
  if (tasks_db) {
    pg_durable_options db = {.path = string(tasks_db), .backend = PG_DURABLE_STORE_SQLITE};
    if (pg_plugin_install(pg_agent_app_scope(app), pg_agent_durable_plugin(),
                          &db, sizeof(db), &installed_scope) != PG_OK) {
      fputs("Cannot open durable task database\n", stderr);
      rc = 1;
      goto done;
    }
  }
#endif
#ifdef PANGU_AGENT_RESOURCES
  if (tui || extensions_dir) {
    pg_extensions_config manager = {0};
    if (extensions_dir)
      manager.directory = (pg_name){extensions_dir, strlen(extensions_dir)};
    if (pg_plugin_install(pg_agent_app_scope(app), &pg_ui_plugin,
                          NULL, 0, &installed_scope) != PG_OK ||
        (extensions_dir && pg_plugin_install(pg_agent_app_scope(app),
             &pg_extensions_plugin, &manager, sizeof(manager), &installed_scope) != PG_OK)) {
      fputs("Cannot initialize UI or trusted extensions directory\n", stderr);
      rc = 1;
      goto done;
    }
  }
#endif
  const char *env_model = NULL;
  pangu_loop_config loop = {.request = real ? NULL : demo};
#ifdef PANGU_AGENT_REAL
  pg_deepseek_config provider = {.poll = poll, .poll_ctx = app};
  if (real) {
    const char *endpoint = getenv("PANGU_DEEPSEEK_ENDPOINT");
    env_model = getenv("PANGU_MODEL");
#ifndef PANGU_AGENT_RESOURCES
    loop.get_api_key = environment_key;
#endif
    provider.endpoint = string(endpoint);
#ifdef PANGU_AGENT_SCHEMA
    if (!no_tools) {
      pg_file_tools_config files = {.environment =
                                        pg_local_file_environment(cwd),
                                    .validate = pg_schema_validate};
      pg_scope *scope = NULL;
      if (pg_plugin_install(pg_agent_app_scope(app), &pg_file_tools_plugin,
                            &files, sizeof(files), &scope) != PG_OK) {
        rc = 1;
        goto done;
      }
      if (exec_tools) {
        pg_execution_tools_config exec = {
            .environment = pg_local_execution_environment(),
            .cwd = cwd,
            .validate = pg_schema_validate,
            .poll = exec_poll,
            .poll_ctx = app};
        pg_dependency sources[2] = {{PG_NAME(PG_TOOLS_SERVICE), 1},
                                    {PG_NAME(PG_EXECUTION_TOOLS_SERVICE), 1}};
        if (pg_plugin_install(pg_agent_app_scope(app),
                              &pg_execution_tools_plugin, &exec, sizeof(exec),
                              &scope) != PG_OK ||
            pg_tools_aggregate_install(pg_agent_app_scope(app),
                                       PG_NAME(PG_TOOLS_SERVICE), sources, 2,
                                       &scope) != PG_OK) {
          rc = 1;
          goto done;
        }
      }
    }
#else
    (void)exec_tools;
#endif
    char *models_json = NULL;
    size_t models_len = 0;
    int models_loaded = read_models_json(agent_dir, &models_json, &models_len);
    if (models_loaded < 0) {
      fputs("models.json read failed\n", stderr);
      rc = 1;
      goto done;
    }
    pg_scope *scope = NULL;
    if (models_loaded == 1) {
      pg_catalog_config catalog = {
          .json = {models_json, models_len}, .poll = poll, .poll_ctx = app};
      pg_status installed = pg_plugin_install(
          pg_agent_app_scope(app), &pg_model_catalog_plugin, &catalog,
          sizeof(catalog), &scope);
      free(models_json);
      if (installed != PG_OK) {
        fputs("model catalog plugin installation failed\n", stderr);
        rc = 1;
        goto done;
      }
      has_catalog = 1;
    } else if (pg_plugin_install(pg_agent_app_scope(app), &pg_deepseek_plugin,
                                 &provider, sizeof(provider),
                                 &scope) != PG_OK) {
      fputs("model plugin installation failed\n", stderr);
      rc = 1;
      goto done;
    }
  }
#else
  (void)cwd_arg;
  (void)no_tools;
  (void)exec_tools;
#endif
  for (size_t i = 0; i < native_count; i++) {
    const char *path = prompts[(size_t)argc - 1 - i].text;
    pg_dynamic_diagnostic diagnostic;
    pg_status loaded = pg_agent_app_load_plugin(
        app, (pg_name){cwd, strlen(cwd)}, (pg_name){path, strlen(path)},
        NULL, 0, &diagnostic);
    if (loaded != PG_OK) {
      fprintf(stderr, "native plugin load failed (status=%d stage=%d): %s\n",
              (int)loaded, (int)diagnostic.stage, diagnostic.message);
      rc = 1;
      goto done;
    }
  }
  signal(SIGINT, interrupt_handler);
#ifdef PANGU_AGENT_MCP
  if (mcp_file && !no_tools && !install_mcp(app, mcp_file, cwd, agent_dir, &mcp)) {
    fputs("MCP configuration or server installation failed\n", stderr);
    rc = 1;
    goto done;
  }
#endif
  if (no_tools) loop.override_fields |= PANGU_RUN_OVERRIDE_TOOLS;
#ifdef PANGU_AGENT_CODEMODE
  if (!no_tools) {
    pg_app_codemode code = {.plugin = &pg_codemode_plugin, .flags = code_flags};
#ifdef PANGU_AGENT_REAL
    code.poll = poll;
    code.poll_ctx = app;
#endif
#ifdef PANGU_AGENT_MCP
    code.exposure = pg_cli_mcp_exposure;
    code.exposure_ctx = mcp.parsed;
#endif
    if (pg_agent_app_set_codemode(app, &code) != PG_OK) {
      fputs("Code Mode configuration failed\n", stderr);
      rc = 1;
      goto done;
    }
  }
#endif
  if (have_policy &&
      pg_session_set_compaction_policy(pg_agent_app_session(app),
                                       &automatic_policy) != PG_SESSION_OK) {
    rc = 1;
    goto done;
  }
  if (pg_agent_app_set_approval(app, approval) != PG_OK) {
    rc = 1;
    goto done;
  }
  pangu_session *session = pg_agent_app_session(app);
  if (!tui) {
    const pangu_core *history = pg_session_messages(session);
    for (size_t i = 0; i < pangu_core_message_count(history); i++)
      print_message(pangu_core_message_at(history, i));
  }
#ifdef PANGU_AGENT_TUI
  if (tui) {
    pg_tui_config config = {
        .loop = effective_loop(loop, session, real, has_catalog, env_model)};
    rc = pg_agent_app_present(app, pg_tui_plugin(), &config, sizeof(config)) !=
         PG_OK;
  }
#endif
  if (!tui) {
    uint64_t subscription = 0;
    if (pg_session_subscribe(session, event, NULL, &subscription) !=
        PG_SESSION_OK) {
      rc = 1;
      goto done;
    }
    for (size_t i = 0; i < count; i++) {
      interrupted = 0;
      action command = prompts[i];
      pg_session_status status = PG_SESSION_OK;
      if (command.kind == TREE) {
        show_tree(session);
        continue;
      }
      if (command.kind == USAGE) {
        pangu_usage u = pg_session_usage(session);
        printf("Usage: tokens=%llu cost=%.9g\n", (unsigned long long)u.total,
               u.total_cost);
        continue;
      }
      if (command.kind == QUEUES) {
        printf("Queues: steering=%zu follow-up=%zu\n",
               pg_session_queue_count(session, PANGU_STEERING),
               pg_session_queue_count(session, PANGU_FOLLOW_UP));
        continue;
      }
      if (command.kind == RELOAD) {
        if (pg_agent_app_reload_resources(app) != PG_OK) {
          rc = 1;
          break;
        }
        continue;
      }
      if (command.kind == ENQUEUE) {
        pangu_content c = {.kind = PANGU_TEXT, .data = string(command.text)};
        pangu_message m = {
            .role = PANGU_USER, .content = &c, .content_count = 1};
        status =
            pg_agent_app_enqueue(app, (pangu_queue_kind)command.number, &m);
      } else if (command.kind == RESUME) {
        pangu_loop_config run_loop =
            effective_loop(loop, session, real, has_catalog, env_model);
        status = pg_agent_app_run(app, NULL, 0, &run_loop);
      } else if (command.kind == CLEAR_QUEUE)
        status =
            pg_session_clear_queue(session, (pangu_queue_kind)command.number);
      else if (command.kind == SWITCH)
        status = pg_session_switch(session, command.number);
      else if (command.kind == RESET)
        status = pg_session_reset(session, string(command.text));
      else if (command.kind == SUMMARY)
        status = pg_session_compact_summary(session, command.number,
                                            string(command.text), NULL);
      else if (command.kind == COMPACT) {
        pangu_loop_config run_loop =
            effective_loop(loop, session, real, has_catalog, env_model);
        status = pg_agent_app_compact(app, (size_t)command.number, &run_loop);
      } else if (command.kind == SET_NAME)
        status = pg_session_set_name(session, string(command.text));
      else if (command.kind == SET_LABEL)
        status = pg_session_set_label(session, command.number, string(command.text));
      else if (command.kind == SET_MODEL) {
        pg_session_model m = {.provider = string(command.text),
                              .model_id = string(command.extra)};
        status = pg_session_set_model(session, &m);
      } else if (command.kind == SET_THINKING)
        status = pg_session_set_thinking_level(
            session, (pangu_thinking_level)command.number);
      else if (command.kind == RETRY) {
        pangu_loop_config run_loop =
            effective_loop(loop, session, real, has_catalog, env_model);
        status = pg_agent_app_retry(app, &run_loop);
      } else if (command.kind == FORK) {
        pg_session_fork_options fo = {
            .target = {string(command.text), backend, 1, 0},
            .default_doc_policy = PG_FORK_DOC_CURRENT,
            .copy_queues = 1};
        pangu_session *forked = NULL;
        status = pg_session_fork(session, &fo, &forked, NULL);
        if (forked)
          pg_session_destroy(forked);
      }
      if (command.kind != ACTION_INPUT) {
        if (status != PG_SESSION_OK) {
          fprintf(stderr, "Session command failed (%d)\n", status);
          rc = 1;
          break;
        }
        continue;
      }
      pangu_content content = {.kind = PANGU_TEXT,
                               .data = string(command.text)};
      pangu_message message = {
          .role = PANGU_USER, .content = &content, .content_count = 1};
      pangu_loop_config run_loop =
          effective_loop(loop, session, real, has_catalog, env_model);
      status = pg_agent_app_run(app, &message, 1, &run_loop);
      if (status != PG_SESSION_OK && status != PG_SESSION_CANCELLED) {
        rc = 1;
        break;
      }
      const pangu_core *history = pg_session_messages(session);
      size_t n = pangu_core_message_count(history);
      const pangu_message *tail =
          n ? pangu_core_message_at(history, n - 1) : NULL;
      if (tail && tail->role == PANGU_ASSISTANT &&
          (tail->stop_reason == PANGU_ERROR ||
           tail->stop_reason == PANGU_ABORTED)) {
        rc = 1;
        break;
      }
    }
    pg_session_unsubscribe(session, subscription);
  }
done:
  pg_agent_app_close(app);
#ifdef PANGU_AGENT_MCP
  free(mcp.sources);
  free(mcp.servers);
  pg_cli_mcp_free(mcp.parsed);
#endif
  free(cwd);
  free(user_dir);
  free(prompts);
  return rc;
}
