#ifndef PG_CHAT_INTERNAL_H
#define PG_CHAT_INTERNAL_H
#include <pangu/services/model.h>
#include <yyjson.h>
/* Validated JSON strings only. Pi openai-prompt-cache.ts counts scalars. */
size_t pg_prompt_key_len(const char *, size_t);
typedef struct {
  char *data;
  size_t len, capacity;
} buffer;
typedef struct {
  pangu_content value;
  buffer data, id, name, signature, tool_namespace, opaque;
  size_t tool_index;
  int closed, custom, input_done;
  size_t sent;
} block;
typedef struct {
  pangu_core *owner;
  const pg_deepseek_config *config;
  pangu_model_event_sink sink;
  void *sink_ctx;
  pangu_status status;
  pangu_message message;
  block *blocks;
  size_t count;
  pangu_content *view;
  buffer line, event, error_body;
  char bedrock_exception[201];
  char ws_diagnostic[448];
  int bedrock_modeled;
  yyjson_val *bedrock_env;
  buffer response_id, response_model, raw_stop_reason;
  double *multiplier;
  int codex, bedrock, bedrock_bad, grammar;
  struct pangu_proxy *pi;
  yyjson_val *pi_event; /* borrowed during synchronous proxy feed */
  int finished, done, after_cr, anthropic, mistral, gemini, responses, started;
  long http_status;
  uint64_t header_start, header_timeout;
  int defer_failure;
  double delay_seconds,limit_seconds;
  pangu_response_header *headers;
  size_t header_count;
} stream_state;
struct curl_slist;
int pg_copilot_headers(struct curl_slist **,const pangu_core *,int);
pg_status pg_copilot_snapshot(pg_scope *,pangu_slice,yyjson_doc **);
int pg_copilot_allowed(yyjson_doc *,pangu_slice);
pg_status pg_copilot_base(buffer *,yyjson_doc *,pangu_slice,pangu_slice);
pangu_status pg_vertex_url(buffer *,pangu_slice,const char *,int,const char *,const char *);
pangu_status pg_vertex_prepare(pg_scope *,pangu_core *,buffer *,pangu_slice,const char *,pangu_slice *,char **);
pangu_status pg_catalog_auth(const pg_lease *,pangu_core *,const pg_model_entry *);
/* Reserve n additional bytes plus the trailing NUL without changing len. */
int pg_chat_reserve(buffer *, size_t);
int pg_chat_append(buffer *, const char *, size_t);
block *pg_chat_new_block(stream_state *, pangu_content_kind, size_t);
void pg_chat_snapshot(stream_state *);
pangu_status pg_chat_forward_append(pangu_model_event_sink, void *, const pangu_message *,
                                    const pangu_assistant_event *);
/* Text/thinking DELTA requires the previous block plus precisely delta.
 * For authoritative replacements deliver a complete snapshot via the sink. */
pangu_status pg_chat_emit(stream_state *, pangu_assistant_kind, size_t, pangu_slice);
pangu_status pg_azure_endpoint(buffer *, pangu_slice, pangu_slice, int, pangu_slice *);
int pg_azure_fields(yyjson_mut_doc *, yyjson_mut_val *, pangu_core *, const pg_model_entry *, int);
int pg_chat_image(yyjson_mut_doc *, yyjson_mut_val *, const pangu_content *, int);
const pangu_tool *pg_grammar_custom_tool(pangu_core *,int,pangu_slice);
int pg_grammar_replay_input(yyjson_mut_doc *,yyjson_mut_val *,const pangu_tool *,pangu_slice);
int pg_grammar_format(yyjson_mut_doc *,yyjson_mut_val *,const pangu_tool *,yyjson_doc *,int);
pangu_status pg_grammar_custom_start(stream_state *,block *,pangu_slice,pangu_slice);
pangu_status pg_grammar_custom_delta(stream_state *,size_t,pangu_slice,int);
int pg_chat_capability(const pg_model_entry *,const char *,int);
int pg_sample_schema(yyjson_mut_doc *,yyjson_mut_val **,const pangu_tool *,int,int,int *);
int pg_mistral_payload(yyjson_mut_doc *, yyjson_mut_val *, pangu_core *,
                       const pangu_core *, const pg_model_entry *);
int pg_mistral_fallback_id(char [10], size_t);
uint64_t pg_mistral_cached(yyjson_val *, uint64_t);
void pg_pi_http_error(stream_state *,pangu_slice,const pangu_assistant_event *);
const char *pg_bedrock_env(yyjson_val *,const char *);
pangu_status pg_bedrock_url(buffer *,pangu_slice,pangu_slice,pangu_slice,yyjson_val *);
int pg_bedrock_region(char [64],pangu_slice,pangu_slice,pangu_slice,yyjson_val *);
pangu_status pg_bedrock_headers(struct curl_slist **,pangu_slice);
void pg_bedrock_failure(stream_state *,pangu_slice);
int pg_bedrock_payload(yyjson_mut_doc *,pangu_core *,const pangu_core *,const pg_model_entry *,yyjson_val *);
/* NULL output borrows the unchanged request. Destroy any non-NULL scratch
 * transcript after serialization, including on error. */
pangu_status pg_chat_history(const pangu_core *,const pangu_model_config *,int,pangu_core **);
int pg_bedrock_retryable(const stream_state *);
pangu_status pg_bedrock_feed(stream_state *,const char *,size_t);
int pg_pi_payload(yyjson_mut_doc *,pangu_core *,const pangu_core *);
pangu_status pg_pi_sink(void *,const pangu_message *,const pangu_assistant_event *);
pangu_status pg_pi_chunk(stream_state *,yyjson_val *);
int pg_gemini_payload(yyjson_mut_doc *, yyjson_mut_val *, pangu_core *,
                      const pangu_core *, const pg_model_entry *);
pangu_status pg_gemini_chunk(stream_state *, yyjson_val *);
int pg_anthropic_payload(yyjson_mut_doc *, yyjson_mut_val *, pangu_core *,
                         const pangu_core *, const pg_model_entry *);
pangu_status pg_anthropic_chunk(stream_state *, yyjson_val *);
int pg_responses_payload(yyjson_mut_doc *, yyjson_mut_val *, pangu_core *,
                         const pangu_core *, const pg_model_entry *, int);
pangu_status pg_responses_chunk(stream_state *, yyjson_val *);
pg_status pg_chat_init(void);
pg_status pg_virtual_registry_install(pg_scope *);
pg_status pg_catalog_install(pg_scope *, const pg_catalog_config *, const pg_deepseek_config *);
typedef struct pg_ws_pool pg_ws_pool;
typedef struct {
  yyjson_val *provider,*model,*override,*compat,*env;
  int bearer;
  pg_ws_pool *ws;
} pg_provider_headers;
pg_status pg_ws_create(pg_ws_pool **);
void pg_ws_destroy(pg_ws_pool *);
pg_status pg_ws_close(void *,pangu_slice);
pangu_status pg_codex_ws(stream_state *,const pg_provider_headers *,const char *,
                         const struct curl_slist *,const char *,size_t,int *);
int pg_responses_replay(stream_state *,yyjson_mut_doc *,yyjson_mut_val *,const pangu_message *,size_t);
pangu_status pg_proxy_url(const char *,yyjson_val *,buffer *);
int pg_header_auth(const pg_provider_headers *,pangu_slice);
pangu_status pg_chat_identity(struct curl_slist **,const pg_provider_headers *,yyjson_val *,
                              const pangu_client_identity *,const pangu_model_config *,const char *);
pangu_status pg_request_headers(struct curl_slist **,const pg_provider_headers *,yyjson_val *,
                                int,const char *,const char *,pangu_slice,const char *,int);
pangu_status pg_chat_completions(const pg_deepseek_config *, int, const pg_model_entry *, pangu_slice,
                                 pangu_core *, const pangu_core *,
                                 pangu_model_event_sink, void *, double *, int,const pg_provider_headers *);
#endif
