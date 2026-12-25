#ifndef PG_VERTEX_IDENTITY_H
#define PG_VERTEX_IDENTITY_H
#include "chat-internal.h"
#include "vertex-internal.h"
#include "curl-lazy.h"
#define TOKEN_URL "https://oauth2.googleapis.com/token"
void pg_vertex_wipe(char *,size_t);
const char *pg_vertex_field(yyjson_val *,const char *);
int pg_vertex_form(CURL *,buffer *,const char *,const char *);
pangu_status pg_vertex_legacy_form(CURL *,buffer *,yyjson_val *);
#endif
