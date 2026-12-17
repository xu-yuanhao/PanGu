#ifndef PG_CLI_MCP_CONFIG_H
#define PG_CLI_MCP_CONFIG_H
#include <pangu/services/mcp.h>
#include <pangu/agent/app.h>
/* Caller owns the expanded value. Never executes shell commands. */
char *pg_cli_mcp_expand(const char *, pg_status *);
typedef struct pg_cli_mcp_config pg_cli_mcp_config;
/* Parse/validate complete explicit file before any process/network is started.
 * path/cwd are NUL-terminated, borrowed during read; out is cleared on error.
 * Returned configs and header strings belong to the result until free; plugin
 * installation copies them. at() exposes shared names for either transport;
 * http_at() returns NULL for stdio/out-of-range. No callbacks/threads here. */
pg_status pg_cli_mcp_read(const char *path, const char *cwd,
                          pg_cli_mcp_config **out);
size_t pg_cli_mcp_count(const pg_cli_mcp_config *);
const pg_mcp_http_config *pg_cli_mcp_http_at(const pg_cli_mcp_config *, size_t);
const pg_mcp_stdio_config *pg_cli_mcp_at(const pg_cli_mcp_config *, size_t);
pg_tool_exposure pg_cli_mcp_exposure(void *, pangu_slice);
void pg_cli_mcp_free(pg_cli_mcp_config *);
#ifdef PANGU_AGENT_MCP_OAUTH
#include <pangu/services/mcp-oauth.h>
#include <yyjson.h>
typedef struct pg_cli_oauth pg_cli_oauth;
pg_cli_oauth *pg_cli_oauth_parse(yyjson_val *, const char *endpoint, int enabled);
void pg_cli_oauth_free(pg_cli_oauth *);
pg_cli_oauth *pg_cli_oauth_at(pg_cli_mcp_config *, size_t);
pg_status pg_cli_oauth_install(pg_cli_oauth *, pg_scope *, const pg_mcp_http_config *,
                               const char *agent_dir, pangu_status (*poll)(void *));
#endif
#endif
