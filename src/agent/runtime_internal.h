#ifndef PG_AGENT_RUNTIME_INTERNAL_H
#define PG_AGENT_RUNTIME_INTERNAL_H
#include <pangu/agent/runtime.h>

typedef struct pg_agent_runtime pg_agent_runtime;
typedef struct pg_agent_runtime_run pg_agent_runtime_run;

pg_status pg_agent_runtime_install(pg_scope *root, pg_agent_app *app,
                                   pg_agent_runtime **out);
void pg_agent_runtime_sync_durable(pg_agent_runtime *rt, pg_scope *root);

pg_status pg_agent_runtime_prepare_run(pg_agent_runtime *rt, pg_agent_app *app,
                                       pangu_loop_config *config,
                                       pg_agent_runtime_run **out);
void pg_agent_runtime_enter_run(pg_agent_runtime_run *run);
void pg_agent_runtime_release_run(pg_agent_runtime_run *run);

#endif
