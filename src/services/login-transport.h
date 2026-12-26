#ifndef PG_LOGIN_TRANSPORT_H
#define PG_LOGIN_TRANSPORT_H
#include "login-internal.h"
#include "curl-lazy.h"
typedef struct {
  const pg_device_login_request *request;
  pangu_status status;
  pangu_slice enterprise;
  int enable_policy;
} pg_login_wait;
pg_status pg_copilot_domain(pangu_slice,char [254]);
int pg_copilot_builtin(pangu_slice);
int pg_login_progress(void *,curl_off_t,curl_off_t,curl_off_t,curl_off_t);
pg_status pg_copilot_login(const pg_oauth_config *,pangu_slice,pangu_slice,
                           pg_oauth_result *,yyjson_mut_doc **,pg_login_wait *);
pg_status pg_device_finish(pg_login_wait *,const pg_oauth_config *,pangu_slice,yyjson_val *,pg_oauth_result *,yyjson_mut_doc **);
const char *pg_oauth_client(pangu_slice);
typedef struct { pg_scope *scope; char origin[40]; } pg_login_host;
typedef struct { const char *key,*value; } pg_login_field;
pangu_status pg_login_post(const pg_device_login_request *,const char *,const char *,int,
                           const pg_login_field *,yyjson_doc **,const char *);
pangu_status pg_browser_login(void *,const pg_browser_login_request *);
#endif
