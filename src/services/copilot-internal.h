#ifndef PG_COPILOT_INTERNAL_H
#define PG_COPILOT_INTERNAL_H
#include <pangu/services/oauth.h>
#include <pangu/services/resources.h>
#include <yyjson.h>

/* Synchronous private companions. Match both the base table and context;
 * inputs borrowed for the call. Only the caller owns returned JSON docs. */
#define PG_COPILOT_REFRESH "pangu.oauth.copilot"
#define PG_COPILOT_ACCOUNT "pangu.credentials.copilot"
typedef struct {
  const pg_oauth_service *base;
  pg_status (*refresh)(void *,pangu_slice,pangu_slice,pg_oauth_result *,yyjson_mut_doc **);
} pg_copilot_refresh;
typedef struct {
  const pg_credentials_service *base;
  pg_status (*read)(void *,pangu_slice,yyjson_doc **);
} pg_copilot_account;
pg_status pg_copilot_exchange(void *,pangu_slice,pangu_slice,pg_oauth_result *,yyjson_mut_doc **);
#endif
