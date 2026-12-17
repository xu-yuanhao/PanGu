#ifndef PG_RADIUS_INTERNAL_H
#define PG_RADIUS_INTERNAL_H
#include <pangu/services/model.h>
#include <yyjson.h>
#define PG_RADIUS_STORE "pangu.models.radius"
typedef struct {
  pg_status (*read)(void *,pangu_slice,yyjson_doc **,int *);
  pg_status (*write)(void *,pangu_slice,pangu_slice,uint64_t);
} pg_radius_store;
pg_status pg_radius_fetch(pg_scope *,const pg_radius_config *,pangu_slice,const char *,yyjson_doc **);
#endif
