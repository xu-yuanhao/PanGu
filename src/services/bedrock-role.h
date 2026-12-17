#ifndef PG_BEDROCK_ROLE_H
#define PG_BEDROCK_ROLE_H
#include "chat-internal.h"
#include <curl/curl.h>

/* Private to a single synchronous Bedrock request. No directory/global cache.
 * Keep the input proof until failure diagnostics have been filtered. */
typedef struct {
  buffer access,secret,token,proof;
} pg_bedrock_role;

int pg_bedrock_role_configured(yyjson_val *env);
pangu_status pg_bedrock_role_resolve(pg_bedrock_role *,stream_state *,const char *region,
                                     const char *model_url,CURLcode (*perform)(CURL *,stream_state *));
void pg_bedrock_role_clear(pg_bedrock_role *);
void pg_bedrock_role_failure(stream_state *,pangu_slice,const pg_bedrock_role *);
#endif
