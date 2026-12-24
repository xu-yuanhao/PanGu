#ifndef PG_PRODUCT_MCP_H
#define PG_PRODUCT_MCP_H
#include "product.h"
#include "mcp_config.h"
typedef struct {
  pg_agent_app *app;
  const pg_product_options *options;
  pg_cli_mcp_config **parsed;
} mcp_start;
extern const pg_plugin pg_product_mcp_plugin;
#endif
