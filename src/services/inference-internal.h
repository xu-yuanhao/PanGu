#ifndef PG_INFERENCE_INTERNAL_H
#define PG_INFERENCE_INTERNAL_H
#include "chat-internal.h"
#include <pangu/services/inference.h>
void pg_usage_cost(pangu_usage *,yyjson_val *,double);
pangu_status pg_inference_execute(const pg_inference_entry *,const pg_inference_request *,
                                  buffer *,pangu_slice,const pg_provider_headers *,long,pangu_slice *);
pangu_status pg_inference_post(const pg_inference_request *,const char *,pangu_slice,pangu_slice,
                               yyjson_val *,const pg_provider_headers *,long,int,int,yyjson_doc **,long *,long *);
#endif
