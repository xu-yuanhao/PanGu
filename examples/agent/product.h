#ifndef PANGU_PRODUCT_H
#define PANGU_PRODUCT_H
#include <pangu/agent/app.h>
#include <signal.h>
enum { CLI_MODEL = PG_APP_DEFAULT_COUNT_V2, CLI_TOOLS, CLI_RESOURCES, CLI_SLOT_COUNT };
typedef struct {
  const char *cwd, *agent_dir, *extensions_dir, *tasks_db, *mcp_file, *code_plugin;
  const char *const *providers;
  int real, tui, no_tools, exec_tools, trust_project, disable_compaction, disable_classifier, durable;
  unsigned code_flags;
  size_t native_count;
  const char *(*path)(void *, size_t);
  void *path_context;
} pg_product_options;
typedef struct {
  pg_agent_app *app;
  pangu_loop_config loop;
  int real, has_catalog;
  const char *env_model;
} pg_product;
/* Owner thread. Keep product at a fixed address until close. All native paths
 * come from explicit command-line selection. Failed startup closes all scopes. */
int pg_product_open(pg_product *, const pg_session_options *, const pg_product_options *);
pangu_loop_config pg_product_loop(const pg_product *, pangu_session *);
extern volatile sig_atomic_t pg_product_interrupted;
#endif
