#ifndef PG_AGENT_CODEMODE_INTERNAL_H
#define PG_AGENT_CODEMODE_INTERNAL_H
#include <pangu/agent/app.h>
typedef struct pg_code_session pg_code_session;
pg_status pg_code_create(pg_agent_app *, const pg_app_codemode *, pg_name, pg_name, pg_code_session **);
void pg_code_reset(pg_code_session *);
void pg_code_destroy(pg_code_session *);
pg_status pg_code_begin(pg_code_session *, unsigned, const pangu_loop_config *,
                        pangu_loop_config *plugin_tools);
pg_status pg_code_bind(pg_code_session *, pangu_loop_config *, const pangu_loop_config *,
                       pangu_prepare_update_fn);
pangu_status pg_code_refresh(pg_code_session *, pangu_request_update *);
void pg_code_end(pg_code_session *);
#endif
