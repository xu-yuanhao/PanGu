#include "product.h"
#include <uv.h>
#ifdef PANGU_AGENT_TUI
#include <pangu/tui/plugin.h>
#endif
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
volatile sig_atomic_t pg_product_interrupted;
static void interrupt_handler(int number) {
  (void)number;
  pg_product_interrupted = 1;
}
static pangu_slice string(const char *s) {
  return (pangu_slice){s, s ? strlen(s) : 0};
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
static void print_usage(FILE *out) {
  fputs("usage: pangu_agent_cli create|open FILE [--approval ask|never] [--sqlite] [--demo TEXT ... | "
        "--prompt TEXT ... | --deepseek TEXT ... | --tui-demo | --tui] [--cwd DIR] [--agent-dir "
        "DIR] [--trust-project] [--no-tools] [--exec-tools] [--plugin LOCAL_PATH ...]\n"
#ifdef PANGU_AGENT_CODEMODE
        "--codemode-plugin PATH selects an external Code Mode provider.\n"
        "--codemode enables JavaScript tools. --tool-search defers MCP tools until discovery.\n"
#endif
        "--classifier-plugin PATH or --no-classifier\n"
        "--driver-plugin PATH --storage-plugin PATH --compaction-plugin PATH or --no-compaction\n"
        "--model-plugin PATH --tools-plugin PATH --resources-plugin PATH --view-plugin PATH (with --tui or --tui-demo)\n"
        "These selectors load trusted native code before opening the session.\n"
        "--plugin explicitly executes trusted native code, in path order; "
        "relative paths use --cwd. View plugins receive pg_view_config with pangu_loop_config.\n"
        "--mcp-config FILE explicitly executes trusted stdio server commands; "
        "relative config/cwd paths use --cwd.\n"
#ifdef PANGU_AGENT_RESOURCES
        "--extensions-dir TRUSTED_ABSOLUTE_DIR (executes native packages)\n"
#endif
#ifdef PANGU_CLI_DURABLE
        "--tasks-db SQLITE_FILE [--durable-driver]\n"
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
        out);
}
static int usage(void) {
  print_usage(stderr);
  return 2;
}
static const char *native_path(void *ctx, size_t i) {
  return ((const action *)ctx)[-1-(ptrdiff_t)i].text;
}
int main(int argc, char **argv) {
  if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
    print_usage(stdout);
    return 0;
  }
  if (argc < 3 || (strcmp(argv[1], "create") && strcmp(argv[1], "open")))
    return usage();
  int real = 0, tui = 0, no_tools = 0, exec_tools = 0, mode = 0;
  const char *extensions_dir = NULL, *tasks_db = NULL;
  int durable = 0;
  const char *cwd_arg = NULL, *agent_dir = getenv("PANGU_AGENT_DIR");
  const char *mcp_file = NULL, *view = NULL;
  int trust_project = 0;
  const char *providers[CLI_SLOT_COUNT] = {0};
  int disable_compaction = 0, disable_classifier = 0;
  pg_session_backend backend = PG_STORE_JSONL;
  pg_app_approval_policy approval = PG_APP_APPROVAL_DISABLED;
  unsigned code_flags = 0;
  const char *code_plugin = NULL;
  action *prompts = calloc((size_t)argc, sizeof(*prompts));
  int needs_model = 0;
  if (!prompts)
    return 1;
  size_t count = 0, native_count = 0;
  for (int i = 3; i < argc; i++) {
    if (!strcmp(argv[i], "--view-plugin") && !view && i + 1 < argc && argv[i+1][0]) {
      view = argv[++i];
      continue;
    }
    if (!strcmp(argv[i], "--no-classifier")) {
      if (providers[PG_APP_CLASSIFIER]) { free(prompts); return usage(); }
      disable_classifier = 1;
      continue;
    }
    if (!strcmp(argv[i], "--classifier-plugin") || !strcmp(argv[i], "--driver-plugin") || !strcmp(argv[i], "--storage-plugin") ||
        !strcmp(argv[i], "--compaction-plugin") || !strcmp(argv[i], "--model-plugin") ||
        !strcmp(argv[i], "--resources-plugin") || !strcmp(argv[i], "--tools-plugin")) {
      int slot = !strcmp(argv[i], "--classifier-plugin") ? PG_APP_CLASSIFIER :
                 !strcmp(argv[i], "--driver-plugin") ? PG_APP_DRIVER :
                 !strcmp(argv[i], "--storage-plugin") ? PG_APP_STORAGE :
                 !strcmp(argv[i], "--model-plugin") ? CLI_MODEL :
                 !strcmp(argv[i], "--resources-plugin") ? CLI_RESOURCES :
                 !strcmp(argv[i], "--tools-plugin") ? CLI_TOOLS : PG_APP_COMPACTION;
      if (providers[slot] || i + 1 == argc || !argv[i+1][0] ||
          (slot == PG_APP_CLASSIFIER && disable_classifier) ||
          (slot == PG_APP_COMPACTION && disable_compaction)) {
        free(prompts);
        return usage();
      }
      providers[slot] = argv[++i];
    } else if (!strcmp(argv[i], "--no-compaction")) {
      if (providers[PG_APP_COMPACTION]) { free(prompts); return usage(); }
      disable_compaction = 1;
    } else if (!strcmp(argv[i], "--sqlite"))
      backend = PG_STORE_SQLITE;
    else if (!strcmp(argv[i], "--approval") && i + 1 < argc) {
      const char *policy = argv[++i];
      if (!strcmp(policy, "ask")) approval = PG_APP_APPROVAL_ASK;
      else if (!strcmp(policy, "never")) approval = PG_APP_APPROVAL_NEVER;
      else { free(prompts); return usage(); }
    }
#ifdef PANGU_AGENT_CODEMODE
    else if (!strcmp(argv[i], "--codemode-plugin") && !code_plugin &&
             i + 1 < argc && argv[i+1][0]) {
      code_plugin = argv[++i];
      code_flags |= PG_APP_CODEMODE;
    }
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
    else if (!strcmp(argv[i], "--durable-driver")) durable = 1;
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
  #ifndef PANGU_DEFAULT_CODEMODE
  if (code_flags && !code_plugin) {
    fputs("Code Mode requires --codemode-plugin in this build\n", stderr);
    free(prompts);
    return 1;
  }
#endif
  if ((providers[CLI_RESOURCES] && trust_project) || (code_plugin && no_tools) || (view && !tui) || (durable && (!tasks_db || providers[PG_APP_DRIVER])) ||
      (providers[CLI_TOOLS] && (no_tools || exec_tools)) ||
      (providers[CLI_MODEL] && mode && !real)) {
    free(prompts);
    return usage();
  }
  if (!mode && needs_model)
    real = 1;
#ifndef PANGU_AGENT_MCP
  if (mcp_file) {
    fputs("MCP transport with mature Schema support was not built\n", stderr);
    free(prompts);
    return 1;
  }
#endif
#ifndef PANGU_AGENT_REAL
  if (real && !providers[CLI_MODEL]) {
    fputs("Model service was not built\n", stderr);
    free(prompts);
    return 1;
  }
#endif
#ifndef PANGU_CLI_DYNAMIC
  if (view || code_plugin || native_count || extensions_dir) {
    fputs("Dynamic plugins were not built\n", stderr);
    free(prompts);
    return 1;
  }
  for (size_t i = 0; i < CLI_SLOT_COUNT; ++i)
    if (providers[i]) {
      fputs("Dynamic plugins were not built\n", stderr);
      free(prompts);
      return 1;
    }
#endif
#ifndef PANGU_AGENT_TUI
  if (tui && !view) {
    fputs("TUI was not built\n", stderr);
    free(prompts);
    return 1;
  }
#endif
#ifndef PANGU_AGENT_RESOURCES
  int wants_resources = trust_project
#ifndef PANGU_AGENT_SNAPSHOT
                        || providers[CLI_RESOURCES]
#endif
#ifndef PANGU_AGENT_REAL
                        || agent_dir != NULL
#endif
      ;
  for (size_t i = 0; i < count; i++)
    if (prompts[i].kind == RELOAD && !providers[CLI_RESOURCES])
      wants_resources = 1;
  if (wants_resources) {
    fputs("Resource service was not built\n", stderr);
    free(prompts);
    return 1;
  }
#endif
#ifndef PANGU_AGENT_SCHEMA
  if (real && !no_tools && !providers[CLI_TOOLS]) {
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
  pg_session_options options = {string(argv[2]), backend,
                                !strcmp(argv[1], "create"), 0};
  pg_product product;
  pg_product_options selection = {
      .cwd=cwd, .agent_dir=agent_dir, .extensions_dir=extensions_dir,
      .tasks_db=tasks_db, .durable=durable, .mcp_file=mcp_file, .providers=providers,
      .real=real, .tui=tui, .no_tools=no_tools, .exec_tools=exec_tools,
      .trust_project=trust_project, .disable_compaction=disable_compaction,
      .disable_classifier=disable_classifier,
      .code_flags=code_flags, .code_plugin=code_plugin, .native_count=native_count,
      .path=native_path, .path_context=prompts+argc};
  signal(SIGINT, interrupt_handler);
  int rc = pg_product_open(&product, &options, &selection);
  pg_agent_app *app = product.app;
  if (rc) goto done;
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
  if (view) {
    pangu_loop_config loop = pg_product_loop(&product, session);
    pg_status status = pg_agent_app_present_native(app, (pg_name){cwd, strlen(cwd)},
        (pg_name){view, strlen(view)}, &loop, sizeof(loop), NULL);
    if (status != PG_OK) {
      fprintf(stderr, "View plugin failed (%d)\n", (int)status);
      rc = 1;
    }
  }
#ifdef PANGU_AGENT_TUI
  else if (tui) {
    pg_tui_config config = {
        .loop = pg_product_loop(&product, session)};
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
      pg_product_interrupted = 0;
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
            pg_product_loop(&product, session);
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
            pg_product_loop(&product, session);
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
            pg_product_loop(&product, session);
        status = pg_agent_app_retry(app, &run_loop);
      } else if (command.kind == FORK) {
        pg_session_fork_options fo = {
            .target = {string(command.text), backend, 1, 0},
            .default_doc_policy = PG_FORK_DOC_CURRENT,
            .copy_queues = 1};
        status = pg_agent_app_fork(app, &fo, NULL);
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
          pg_product_loop(&product, session);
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
  free(cwd);
  free(user_dir);
  free(prompts);
  return rc;
}
