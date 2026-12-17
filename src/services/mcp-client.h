#ifndef PANGU_MCP_CLIENT_H
#define PANGU_MCP_CLIENT_H
#include <pangu/services/mcp.h>
#include <yyjson.h>
typedef struct client client;
typedef struct {
  client *client;
  char *remote;
  pangu_slice definition;
} tool_context;
typedef struct {
  pg_tools_service service;
  pangu_tool *tools;
  tool_context *contexts;
} tool_catalog;
struct client {
  pg_mcp_stdio_config cfg; /* shared validation/poll/deadline settings */
  tool_catalog initial;
  pg_name prefix;
  const char *last_error;
  uint64_t progress_id, progress_ms;
  yyjson_doc *roots;
  pangu_slice info;
  int published;
  pangu_status (*request)(client *, const char *, yyjson_val *, pangu_core *,
                          yyjson_doc **);
  pangu_status (*send)(client *, const char *, yyjson_val *, uint64_t);
  pangu_status (*set_version)(client *, pangu_slice);
};
int pg_mcp_progress_start(client *, const char *, uint64_t, yyjson_mut_doc *, yyjson_mut_val *);
int pg_mcp_notification(client *, yyjson_val *, uint64_t);
pg_status pg_mcp_client_publish(client *, pg_scope *, pg_name, pg_name);
void pg_mcp_client_closed(client *);
void pg_mcp_client_clear(client *);
yyjson_mut_doc *pg_mcp_client_server_response(client *, yyjson_val *);
#endif
