#ifndef PG_VERTEX_INTERNAL_H
#define PG_VERTEX_INTERNAL_H
#include <pangu/services/oauth.h>
#include <pangu/services/resources.h>
#include <yyjson.h>
#define PG_VERTEX_ADC "pangu.credentials.vertex"
#define PG_VERTEX_TOKEN "pangu.oauth.vertex"
/* Private synchronous companions. While leases are held, read returns an
 * owned document and optional malloc project/location. No key material
 * escapes to the catalog or request options. A successful read with
 * NULL doc means only that the default ADC is absent (Compute). */
typedef struct {
  const pg_credentials_service *base;
  pg_status (*read)(void *,yyjson_doc **,char **,char **);
} pg_vertex_adc;
typedef struct {
  const pg_oauth_service *base;
  pangu_status (*exchange)(void *,pangu_core *,yyjson_doc *,char **,size_t *);
} pg_vertex_token;
pangu_status pg_vertex_exchange(void *,pangu_core *,yyjson_doc *,char **,size_t *);
#endif
