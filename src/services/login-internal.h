#ifndef PG_LOGIN_INTERNAL_H
#define PG_LOGIN_INTERNAL_H
#include <pangu/services/oauth.h>
#include <pangu/services/resources.h>
#include <yyjson.h>
#define PG_LOGIN_STORE "pangu.credentials.login"
typedef struct {
  const pg_credentials_service *base;
  pangu_status (*commit)(void *,const pg_device_login_request *,const pg_oauth_result *,yyjson_mut_doc *,const char *);
} pg_login_store;
#endif
