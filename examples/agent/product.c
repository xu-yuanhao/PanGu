#include "product.h"
#include <pangu/agent/recovery.h>
#ifdef PANGU_AGENT_RESOURCES
#include <pangu/services/extensions.h>
#include <pangu/services/ui.h>
#endif
#ifdef PANGU_CLI_DURABLE
#include <pangu/agent/durable.h>
#endif
#include <pangu/agent/app.h>
#include <pangu/agent/compaction.h>
#include <pangu/services/model.h>
#include <pangu/services/tools.h>
#include <uv.h>
#ifdef PANGU_AGENT_CODEMODE
#include <pangu/services/codemode.h>
#endif
#ifdef PANGU_AGENT_MCP
#include "product_mcp.h"
#include <yyjson.h>
#endif
#ifdef PANGU_AGENT_SNAPSHOT
#include <pangu/services/resources.h>
#endif
#ifdef PANGU_AGENT_SCHEMA
#include <pangu/services/execution.h>
#endif
#ifdef PANGU_AGENT_REAL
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
#ifdef PANGU_AGENT_REAL
static pangu_status poll(void *ctx, pangu_core *owner) {
  pg_agent_app_poll(*(pg_agent_app **)ctx, owner);
  if (pg_product_interrupted)
    pangu_core_cancel(owner);
  return pangu_core_is_cancelled(owner) ? PANGU_CANCELLED : PANGU_OK;
}
#endif
#ifdef PANGU_AGENT_SCHEMA
static void exec_poll(void *ctx) {
  pg_agent_app *app = *(pg_agent_app **)ctx;
  pg_agent_app_poll(app, NULL);
  if (pg_product_interrupted)
    pg_session_cancel(pg_agent_app_session(app));
}
#endif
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
pangu_loop_config pg_product_loop(const pg_product *p, pangu_session *session) {
  pangu_loop_config base = p->loop;
  int real = p->real, has_catalog = p->has_catalog;
  const char *env_model = p->env_model;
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

int pg_product_open(pg_product *product, const pg_session_options *session,
                    const pg_product_options *o) {
  *product = (pg_product){.real=o->real};
  const char *const *providers=o->providers;
  const char *cwd=o->cwd, *agent_dir=o->agent_dir;
  int real=o->real, no_tools=o->no_tools, exec_tools=o->exec_tools;
  pg_session_options options=*session;
  (void)agent_dir;
  int rc = 0, has_catalog = providers[CLI_MODEL] != NULL;
  const char *env_model = NULL;
  pangu_loop_config loop = {.request = real ? NULL : demo};
  pg_component components[CLI_SLOT_COUNT + 7] = {0};
  size_t used = PG_APP_DEFAULT_COUNT_V2, failed = SIZE_MAX;
  pg_agent_app_defaults_v2(&options, components);
  if (o->disable_classifier) components[PG_APP_CLASSIFIER].plugin = pg_context_classifier_off_plugin();
  if (o->disable_compaction) components[PG_APP_COMPACTION].plugin = pg_compaction_off_plugin();
  pg_native_provider native[CLI_SLOT_COUNT] = {
#ifdef PANGU_AGENT_SNAPSHOT
      [CLI_RESOURCES] = {.required={PG_NAME(PG_RESOURCES_SERVICE), 1}},
#endif
      [CLI_MODEL] = {.required={PG_NAME(PG_MODEL_SERVICE), 1}},
      [CLI_TOOLS] = {.required={PG_NAME(PG_TOOLS_SERVICE), 1}},
      [PG_APP_CLASSIFIER] = {.required={PG_NAME(PG_CONTEXT_CLASSIFIER_SERVICE), PG_CONTEXT_CLASSIFIER_ABI}},
      [PG_APP_DRIVER] = {.required={PG_NAME(PG_DRIVER_SERVICE), PG_DRIVER_ABI}},
      [PG_APP_STORAGE] = {.required={PG_NAME(PG_STORAGE_SERVICE), PG_STORAGE_ABI}},
      [PG_APP_COMPACTION] = {.required={PG_NAME(PG_COMPACTION_SERVICE), PG_COMPACTION_ABI}}};
  for (size_t i = 0; i < CLI_SLOT_COUNT; ++i) {
    if (!providers[i]) continue;
    native[i].cwd = (pg_name){cwd, strlen(cwd)};
    native[i].path = (pg_name){providers[i], strlen(providers[i])};
    size_t slot = i < PG_APP_DEFAULT_COUNT_V2 ? i : used++;
    components[slot] = (pg_component){.plugin=pg_native_provider_plugin(),
        .config=&native[i], .config_size=sizeof(native[i]), .id=native[i].required.name};
  }
#ifdef PANGU_AGENT_RESOURCES
  pg_resources_config resources = {.user_directory = agent_dir,
                                   .cwd = cwd,
                                   .project_trusted = o->trust_project};
  if (!providers[CLI_RESOURCES])
    components[used++] = (pg_component){.plugin=&pg_resources_plugin,
      .config=&resources, .config_size=sizeof(resources)};
  pg_extensions_config manager = {0};
  if (o->tui || o->extensions_dir)
    components[used++] = (pg_component){.plugin=&pg_ui_plugin};
  if (o->extensions_dir) {
    manager.directory = (pg_name){o->extensions_dir, strlen(o->extensions_dir)};
    components[used++] = (pg_component){.plugin=&pg_extensions_plugin,
        .config=&manager, .config_size=sizeof(manager)};
  }

#endif
#ifdef PANGU_CLI_DURABLE
  pg_name tasks = PG_NAME("pangu.agent.durable");
  pg_durable_options db = {.path=string(o->tasks_db),.backend=PG_DURABLE_STORE_SQLITE,
                           .create=o->durable && options.create};
  if (o->durable)
    components[PG_APP_DRIVER] = (pg_component){.plugin=pg_agent_durable_driver_plugin(),
        .requires_ids=&tasks, .requires_count=1};
  if (o->tasks_db)
    components[used++] = (pg_component){.plugin=pg_agent_durable_plugin(),
        .config=&db, .config_size=sizeof(db)};
#endif
#ifdef PANGU_AGENT_REAL
  char *models_json = NULL;
  pg_catalog_config catalog = {.poll=poll,.poll_ctx=&product->app};
  pg_deepseek_config provider = {.poll=poll,.poll_ctx=&product->app};
#endif
#ifdef PANGU_AGENT_SCHEMA
  pg_file_tools_config files = {0};
  pg_execution_tools_config exec = {0};
  if (real && !no_tools && !providers[CLI_TOOLS]) {
    files.environment = pg_local_file_environment(cwd);
    files.validate = pg_schema_validate;
    components[used++] = (pg_component){.plugin=&pg_file_tools_plugin,
        .config=&files,.config_size=sizeof(files)};
    if (exec_tools) {
      exec = (pg_execution_tools_config){.environment=pg_local_execution_environment(),
          .cwd=cwd,.validate=pg_schema_validate,.poll=exec_poll,.poll_ctx=&product->app};
      components[used++] = (pg_component){.plugin=&pg_execution_tools_plugin,
          .config=&exec,.config_size=sizeof(exec)};
    }
  }
#else
  (void)exec_tools;
#endif
#ifdef PANGU_AGENT_REAL
  if (real && !providers[CLI_MODEL]) {
    env_model = getenv("PANGU_MODEL");
#ifndef PANGU_AGENT_RESOURCES
    loop.get_api_key = environment_key;
#endif
    size_t models_len = 0;
    has_catalog = read_models_json(agent_dir, &models_json, &models_len);
    if (has_catalog < 0) {
      fputs("models.json read failed\n", stderr);
      rc = 1;
      goto done;
    }
    if (has_catalog) {
      catalog.json = (pangu_slice){models_json, models_len};
      components[used++] = (pg_component){.plugin=&pg_model_catalog_plugin,
          .config=&catalog,.config_size=sizeof(catalog)};
    } else {
      provider.endpoint = string(getenv("PANGU_DEEPSEEK_ENDPOINT"));
      components[used++] = (pg_component){.plugin=&pg_deepseek_plugin,
          .config=&provider,.config_size=sizeof(provider)};
    }
  }
#else

  (void)no_tools;
  (void)exec_tools;
#endif
  pg_status opened = pg_agent_app_open_composed(&options, components, used, &failed, &product->app);
#ifdef PANGU_AGENT_REAL
  free(models_json);
#endif
  if (opened != PG_OK) {
    if (failed < used) {
#ifdef PANGU_AGENT_REAL
      if (components[failed].plugin == &pg_model_catalog_plugin)
        fputs("model catalog plugin installation failed\n", stderr);
#endif
      pg_name name = components[failed].id.size ? components[failed].id : components[failed].plugin->name;
      fprintf(stderr, "plugin %.*s failed (status=%d)\n", (int)name.size, name.data, (int)opened);
    } else fprintf(stderr, "session open failed (status=%d)\n", (int)opened);
    rc = 1;
    goto done;
  }
#ifdef PANGU_AGENT_SCHEMA
  if (real && !no_tools && exec_tools) {
    pg_dependency sources[2] = {{PG_NAME(PG_TOOLS_SERVICE), 1},
                                {PG_NAME(PG_EXECUTION_TOOLS_SERVICE), 1}};
    pg_scope *scope = NULL;
    if (pg_tools_aggregate_install(pg_agent_app_scope(product->app), PG_NAME(PG_TOOLS_SERVICE),
                                   sources, 2, &scope) != PG_OK) {
      rc = 1;
      goto done;
    }
  }
#endif
  for (size_t i = 0; i < o->native_count; i++) {
    const char *path = o->path(o->path_context, i);
    pg_dynamic_diagnostic diagnostic;
    pg_status loaded = pg_agent_app_load_plugin(
        product->app, (pg_name){cwd, strlen(cwd)}, (pg_name){path, strlen(path)},
        NULL, 0, &diagnostic);
    if (loaded != PG_OK) {
      fprintf(stderr, "native plugin load failed (status=%d stage=%d): %s\n",
              (int)loaded, (int)diagnostic.stage, diagnostic.message);
      rc = 1;
      goto done;
    }
  }
#ifdef PANGU_AGENT_MCP
  pg_cli_mcp_config *parsed = NULL;
  mcp_start mcp = {product->app, o, &parsed};
  pg_scope *mcp_scope = NULL;
  if (o->mcp_file && !no_tools &&
      pg_plugin_install(pg_agent_app_scope(product->app), &pg_product_mcp_plugin,
                        &mcp, sizeof(mcp), &mcp_scope) != PG_OK) {
    fputs("MCP configuration or server installation failed\n", stderr);
    rc = 1;
    goto done;
  }
#endif
  if (no_tools) loop.override_fields |= PANGU_RUN_OVERRIDE_TOOLS;
#ifdef PANGU_AGENT_CODEMODE
  const pg_plugin *builtin = NULL;
#ifdef PANGU_DEFAULT_CODEMODE
  if (!o->code_plugin) builtin = &pg_codemode_plugin;
#endif
  if (!no_tools && (builtin || o->code_plugin)) {
    pg_app_codemode code = {.plugin = builtin, .flags = o->code_flags};
#ifdef PANGU_AGENT_REAL
    code.poll = poll;
    code.poll_ctx = &product->app;
#endif
#ifdef PANGU_AGENT_MCP
    code.exposure = pg_cli_mcp_exposure;
    code.exposure_ctx = parsed;
#endif
    pg_status configured = builtin
        ? pg_agent_app_set_codemode(product->app, &code)
        : pg_agent_app_set_native_codemode(product->app, &code,
              (pg_name){cwd, strlen(cwd)}, (pg_name){o->code_plugin, strlen(o->code_plugin)});
    if (configured != PG_OK) {
      fputs("Code Mode configuration failed\n", stderr);
      rc = 1;
      goto done;
    }
  }
#endif
  product->loop = loop;
  product->has_catalog = has_catalog;
  product->env_model = env_model;
  return 0;
done:
  pg_agent_app_close(product->app);
  product->app = NULL;
  return rc;
}
