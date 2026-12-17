#ifndef PANGU_SERVICES_MCP_OAUTH_H
#define PANGU_SERVICES_MCP_OAUTH_H
#include <pangu/services/mcp.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Optional in-process coordination for independent serialized connections
 * restored from the same saved_json bytes. Create once per account and
 * server. Each connection may run on its own thread. Only the winning
 * exchange calls save. Do not reenter the group from host callbacks.
 * Destroy after all installations and their scopes have finished. */
typedef struct pg_mcp_grant pg_mcp_grant;
pg_status pg_mcp_grant_create(pg_mcp_grant **out);
void pg_mcp_grant_destroy(pg_mcp_grant *group);
/* OAuth client plugin for Streamable HTTP. Link services_mcp_oauth
 * when OpenSSL Crypto is available. Publishes the same services as http.
 * Use a trusted server URL. HTTPS or loopback HTTP only. Configure a client
 * id or allow dynamic registration by leaving it empty.
 * server, metadata and redirect URLs are UTF-8 byte spans without NUL.
 * The plugin copies all inputs during install. Callbacks and ctx must remain
 * valid through scope disposal. All run synchronously on the caller thread,
 * must not reenter and return CANCELLED to abort. The browser callback must
 * accept only the configured redirect origin and path. Return decoded code,
 * state and optional iss borrowed until the next host callback. Never log
 * URLs, callback parameters or credential records. poll is optional.
 * saved_json is an optional private record from save for this exact URL.
 * save must atomically copy the borrowed record into private storage before
 * returning OK. Without save this session is memory-only. Use one serialized
 * connection per credential set. HTTP token/unauthorized must be NULL. */
typedef struct {
  pg_mcp_http_config http;
  pangu_slice redirect_uri, client_id, metadata_url, scope, saved_json;
  void *ctx;
  pangu_status (*browser)(void *,pangu_slice url,pangu_slice *code,
                          pangu_slice *state,pangu_slice *issuer);
  pangu_status (*save)(void *,pangu_slice record);
  pangu_status (*poll)(void *);
  /* Optional trusted host settings copied at install. client_secret requires
   * client_id. It is sent only to the same-origin token endpoint or one from
   * a trusted metadata_url, using Basic or POST per server metadata. Never
   * persist it in saved_json. client_name overrides the DCR name.
   * client_document_url is an alternative to client_id and registration.
   * Supply an HTTPS document with a non-root path. The server must advertise
   * public CIMD support. Use a server-specific document and redirect path
   * if the server cannot echo iss. */
  pangu_slice client_secret, client_name, client_document_url;
  pg_mcp_grant *group; /* borrowed, requires a saved credential record */
} pg_mcp_oauth_config;
extern const pg_plugin pg_mcp_oauth_plugin;
#ifdef __cplusplus
}
#endif
#endif
