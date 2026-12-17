#ifndef PANGU_SERVICES_INFERENCE_H
#define PANGU_SERVICES_INFERENCE_H
#include <pangu/services/model.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_INFERENCE_SERVICE "pangu.model.inference"
typedef enum { PG_CLASSIFIER, PG_IMAGE_GENERATION } pg_inference_kind;
typedef struct {
  pg_inference_kind kind;
  pangu_model_config model; /* metadata_json contains public model capabilities only */
} pg_inference_entry;
/* Synchronous, caller-thread callbacks. All input slices are borrowed byte
 * spans without trailing NUL. Keep request, callback context and lease alive
 * until run returns. poll is called before transport, during transfer and
 * backoff. Return PANGU_CANCELLED to abort. payload may provide a replacement
 * JSON object borrowed until run returns. response receives the successful
 * HTTP status and raw header lines, borrowed for the callback only.
 * context_json: classifier {state,questions,images?} or images {input}.
 * options_json: optional {timeoutMs,maxRetries,maxRetryDelayMs,headers,identity}.
 * identity.userAgent is "short", "detailed" or {custom:string}. Optional
 * identity.version and attribution {name,url,categories?:string[]} are
 * borrowed JSON values. Attribution is off by default. Header names are
 * case insensitive. Later layers win (provider, model, override, request),
 * with JSON null suppressing a header.
 * api_key overrides the credential service and trusted catalog settings. */
typedef struct {
  pg_inference_kind kind;
  pangu_slice provider,id,context_json,options_json,api_key;
  void *ctx;
  pangu_status (*poll)(void *);
  pangu_status (*payload)(void *,pangu_slice,pangu_slice *);
  pangu_status (*response)(void *,long,pangu_slice);
} pg_inference_request;
/* Published by pg_model_catalog_plugin. at returns NULL beyond count. Entries
 * are immutable and borrowed under the lease. Stored OpenAI OAuth hides
 * OpenAI classifiers at install. The default credential service rechecks
 * on run and rejects subscription tokens even under an older lease. run returns INVALID for bad
 * arguments or unknown models. On OK, MODEL_ERROR or CANCELLED inspect
 * result_json when present, including billed usage on invalid answers.
 * Release a nonempty output once via release, before releasing the lease. */
typedef struct {
  size_t (*count)(void *);
  const pg_inference_entry *(*at)(void *,size_t);
  pangu_status (*run)(void *,const pg_inference_request *,pangu_slice *result_json);
  void (*release)(pangu_slice);
} pg_inference_service;
#ifdef __cplusplus
}
#endif
#endif
