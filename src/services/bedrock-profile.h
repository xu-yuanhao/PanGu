#ifndef PG_BEDROCK_PROFILE_H
#define PG_BEDROCK_PROFILE_H
#include <pangu/services/availability.h>
#include <yyjson.h>
#define PG_BEDROCK_STORE "pangu.credentials.bedrock-profile"
/* Private resource companion. Copy only profile selection and file/region
 * overrides, never access keys or unrelated auth.json entries. */
typedef struct {
  const pg_credentials_service *base;
  pg_status (*read)(void *,yyjson_doc **);
} pg_bedrock_store;
/* Returns a request-local env. Release after synchronous transport; passing
 * NULL owner selects read-only discovery and never resolves a role. */
pangu_status pg_bedrock_profile(pg_scope *,yyjson_val *,pangu_slice,int,pangu_core *,
                                yyjson_doc **,pg_auth_source *);
#endif
