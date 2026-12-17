#ifndef PANGU_SERVICES_MODEL_H
#define PANGU_SERVICES_MODEL_H
#include <pangu/core/loop.h>
#include <pangu/services/host.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_MODEL_SERVICE "pangu.model"
typedef struct {
  pangu_request_events_fn request_events;
} pg_model_service;
/* Immutable borrowed config must outlive plugin scope.
 * endpoint is full /chat/completions URL; empty selects DeepSeek HTTPS.
 * Also publishes the built-in catalog. Endpoint override is DeepSeek-only.
 * Active Core keys take precedence over built-in environment references.
 * Synchronous request_events drives curl on the run caller thread. Hold service lease through Core run return.
 * Plugin installation initializes process-global curl once; application-owned
 * global cleanup must happen only after all curl users have quiesced.
 * timeout_ms=0 selects 120s. Image input requires a catalog entry with images;
 * unsupported content fails explicitly. HTTP errors expose status only. */
typedef struct {
  pangu_slice endpoint;
  /* Legacy source/struct compatibility only; never read for request declarations.
   * Core active_tool_count/at is authoritative, including an empty set.
   * Supply executable tools to pangu_loop_config or its prepare transaction. */
  const pangu_tool *tools;
  size_t tool_count;
  long timeout_ms;
  /* Optional nonblocking same-thread UI dispatch. Non-OK aborts transfer. */
  pangu_status (*poll)(void *, pangu_core *);
  void *poll_ctx;
} pg_deepseek_config;
extern const pg_plugin pg_deepseek_plugin;

#define PG_MODEL_CATALOG_SERVICE "pangu.models"
#define PG_MODEL_SESSIONS_SERVICE "pangu.model.sessions"
/* Published by the model catalog. Hold the lease while calling. close is
 * synchronous and thread-safe, makes no callbacks and borrows session_id
 * bytes for this call only. Empty selects all sessions. Returns PG_INVALID
 * for a missing pointer with positive length. Idle connections close now,
 * in-flight requests retain their own connection until return. A new
 * request cannot reuse a retired socket or its cached transcript. */
typedef struct {
  pg_status (*close)(void *,pangu_slice session_id);
} pg_model_sessions_service;
/* NULL/0 or empty json selects the built-in catalog. Trusted user models.json
 * bytes are copied during install. Provider settings can override built-in
 * URLs, credentials and modelOverrides. A new provider has baseUrl, models[],
 * optional apiKey ($ENV reference or literal) and api "openai-completions",
 * "openai-responses", "anthropic-messages", "mistral-conversations",
 * "bedrock-converse-stream", "pi-messages", "google-generative-ai", "google-vertex", "openai-codex-responses" or "azure-openai-responses".
 * models[] defaults to type "chat". Type "classifier" accepts api
 * "typesafe-system-one", "cloudflare-workers-ai-system-one" or "openai-decisions".
 * Type "image" accepts "openrouter-images". These entries are queried via
 * PG_INFERENCE_SERVICE by kind, provider and id, without changing chat order.
 * Bedrock uses the supplied bearer key or AWS_BEARER_TOKEN_BEDROCK, then
 * access keys via libcurl SigV4. Trusted provider.env overrides matching
 * process variables for signing and region. The request region defaults to
 * AWS_REGION / AWS_DEFAULT_REGION or the built-in endpoint. Inference profile
 * ARNs override region. Custom baseUrl retains its own host and path.
 * Bedrock errors use provider-specific prefixes and optional
 * bedrock_response_failure diagnostics. A successful stream's HTTP 200
 * is not an error status. Modeled exception frames retain the request ID
 * only. Oversize IDs, raw bodies and echoed credentials are excluded.
 * pi-messages requires a Bearer key and POSTs to baseUrl/messages. Server
 * usage and cost are authoritative. debug=true appends ?debug=1 to the URL.
 * Vertex uses an API key or project/location and local ADC through the
 * resources plugin. A custom baseUrl must include any project/location path.
 * Bedrock and Codex accept trusted provider.env HTTP_PROXY, HTTPS_PROXY,
 * ALL_PROXY and NO_PROXY. Lowercase aliases take precedence within each
 * scope. Provider values precede process values. Only HTTP(S) proxies are
 * accepted. No proxy URL appears in public model metadata.
 * OpenAI Chat/Responses, Anthropic, Mistral, Vertex and Gemini (except
 * dedicated Copilot and Codex paths) merge headers from provider, definition,
 * modelOverrides and request_options_json in that order. Names compare
 * case-insensitively. JSON null removes a header. The ADC exchange receives
 * none of these headers. Do not store credentials in session options.
 * Codex requires an access token with a ChatGPT account claim. transport
 * auto (default) or websocket-cached permits connection-scoped continuation.
 * websocket sends full input, sse bypasses WebSocket. Without libcurl ws,
 * or on a transport failure before output starts, the request uses SSE.
 * cacheRetention none disables session reuse. websocketConnectTimeoutMs
 * defaults to 15000. timeoutMs bounds WS idle time or SSE header wait. maxRetries defaults to zero and covers
 * only pre-stream failures. Core cancellation interrupts reads and backoff.
 * OpenAI Chat/Responses, Azure, Google and Anthropic use maxRetries
 * (default zero) for transport failures and 408/409/429/5xx before a
 * successful stream. x-should-retry overrides status. maxRetryDelayMs
 * caps server delays (default 60000, zero disables). timeoutMs applies per
 * transfer. A logical request uses one payload and only its final HTTP
 * response reaches the Core response hook, including terminal errors.
 * Azure resolves its
 * endpoint per request via azureBaseUrl / AZURE_OPENAI_BASE_URL, then
 * azureResourceName / AZURE_OPENAI_RESOURCE_NAME, then catalog baseUrl.
 * azureDeploymentName overrides AZURE_OPENAI_DEPLOYMENT_NAME_MAP on the
 * wire only. Missing endpoints emit an assistant error before transport.
 * Mistral appends /v1/chat/completions, applies
 * timeout_ms to response headers only and polls cancellation during SSE.
 * Explicit constrained sampling true requires a strict-compatible tool schema.
 * Gemini baseUrl includes the API version, e.g. /v1beta. No shell expansion.
 * Core's active key takes precedence. For Cloudflare chat, path placeholders
 * {CLOUDFLARE_ACCOUNT_ID} and {CLOUDFLARE_GATEWAY_ID} are expanded per
 * request via PG_CLOUDFLARE_IDS_SERVICE or process environment. Only Gateway
 * requires a gateway ID. IDs must be nonempty ASCII path segments with
 * letters, digits, hyphens, underscores or dots, excluding "." and "..".
 * Copilot enumeration reflects stored OAuth availableModelIds at install
 * when the resources service is visible. Dispatch checks membership again
 * after refresh. Reinstall the catalog to enumerate newly available IDs.
 * poll and poll_ctx are borrowed until unload, invoked on the run thread.
 * Requests are synchronous and observe Core cancellation. timeout_ms 0 = 120s. */
typedef struct {
  pangu_slice json;
  long timeout_ms;
  pangu_status (*poll)(void *, pangu_core *);
  void *poll_ctx;
} pg_catalog_config;
typedef struct {
  pangu_model_config model;
  pangu_slice name;
  uint64_t context_window, max_tokens;
  int images, reasoning;
} pg_model_entry;
/* Immutable entries and all string slices (byte lengths excluding NUL) are
 * borrowed under the catalog lease. Queries are synchronous without callbacks.
 * at returns NULL past end. find returns NULL for unknown provider/model.
 * Hold the model lease through run, as for pg_deepseek_plugin. */
typedef struct {
  size_t (*count)(void *);
  const pg_model_entry *(*at)(void *, size_t);
  const pg_model_entry *(*find)(void *, pangu_slice provider, pangu_slice id);
} pg_model_catalog_service;
/* Anthropic workload identity exchange runs on the requesting thread.
 * Access tokens are cached in memory for the catalog lifetime only. */
extern const pg_plugin pg_model_catalog_plugin;

/* Install in place of the catalog, or as a newer scope. Publishes the same
 * immutable services. Default catalog installs restore cached Radius models
 * offline. This variant optionally fetches /v1/config from a HOST-TRUSTED
 * gateway with provider credentials. Never accept a project-supplied URL.
 * Empty gateway selects https://radius.pi.dev. Empty provider selects radius.
 * Custom IDs use radius- followed by lowercase ASCII letters, digits or '-'.
 * Strings are byte spans borrowed through install. catalog.poll lifetime
 * follows pg_catalog_config. cancel is optional, synchronous on the installing
 * thread, returns nonzero to abort before cache commit (PG_CLOSED). Missing
 * credentials skip HTTP. A superseded cache write returns PG_CLOSED. No host
 * reentry. Network failure returns PG_FAILED and leaves the previous scope
 * and cache intact. With resources installed, successful snapshots persist
 * under the user directory, including empty catalogs. */
typedef struct {
  pg_catalog_config catalog;
  pangu_slice provider,gateway;
  int allow_network;
  int (*cancel)(void *);
  void *ctx;
} pg_radius_config;
extern const pg_plugin pg_radius_catalog_plugin;
#ifdef __cplusplus
}
#endif
#endif
