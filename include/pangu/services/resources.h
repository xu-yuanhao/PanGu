#ifndef PANGU_SERVICES_RESOURCES_H
#define PANGU_SERVICES_RESOURCES_H
#include <pangu/core/loop.h>
#include <pangu/services/host.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_RESOURCES_SERVICE "pangu.resources"
#define PG_CREDENTIALS_SERVICE "pangu.credentials"
typedef struct pg_resource_snapshot pg_resource_snapshot;
typedef enum {
  PG_RESOURCE_CONTEXT,
  PG_RESOURCE_SKILL,
  PG_RESOURCE_PROMPT
} pg_resource_kind;
typedef struct {
  pg_resource_kind kind;
  pangu_slice name, description, path, body;
  int project, disable_model_invocation;
} pg_resource;
typedef struct {
  const char *user_directory; /* e.g. $HOME/.pangu/agent; absolute UTF-8 */
  const char *cwd;            /* absolute UTF-8 */
  pangu_slice overrides_json; /* object; last precedence */
  int project_trusted;        /* 0/1 explicit host decision; -1 loads trust.json
                               * nearest ancestor (no remembered decision denies).
                               * -2 also permits user defaultProjectTrust "always"
                               * when there is no decision. ask/never deny here. */
} pg_resources_config;
/* Administration, reload and updates are serialized by the caller, outside a
 * running Core request. Returned snapshots own immutable storage and survive
 * reload and plugin unload; caller releases each snapshot. All input slices
 * are length-delimited UTF-8, NUL forbidden in names/paths. Plugin copies
 * config. Failed reload preserves prior snapshot. No command substitution or
 * resource execution is performed. read-only snapshot access may occur on any
 * thread. settings merges nested objects; arrays replace. patch reads latest
 * disk state, merges object keys, writes same-directory temp+fsync+rename, then
 * reloads. A post-commit reload error reports failure but disk patch remains
 * committed. Local prompts/skills resolve from the originating settings
 * directory. Explicit entries precede auto discovery, trusted project before
 * user within each group. ! glob, + exact, - exact rules apply in that order.
 * No implicit trust UI: runtime owns approval and passes explicit
 * decision.
 */
typedef struct {
  pg_status (*snapshot)(void *, pg_resource_snapshot **);
  pg_status (*reload)(void *);
  pg_status (*patch_settings)(void *, int project, pangu_slice object_json);
  pg_status (*set_project_trusted)(void *, int trusted);
  /* 0/1 persists a decision. -1 removes it and resolves inheritance again.
   * Invalid trust stores are rejected without overwriting their contents. */
  pg_status (*remember_project_trust)(void *, int trusted);
} pg_resources_service;
/* Credentials are a separate service on the same scope. Secrets never appear
 * in snapshots/diagnostics. get_api_key re-reads auth.json each request, then
 * provider environment keys. Anthropic prefers ANTHROPIC_OAUTH_TOKEN
 * over ANTHROPIC_API_KEY. ANTHROPIC_AUTH_TOKEN is a request header only.
 * Built-ins use factory names such as GEMINI_API_KEY or AI_GATEWAY_API_KEY.
 * Custom providers default to PROVIDER_API_KEY. Built-in examples include CLOUDFLARE_API_KEY for Workers AI and AI Gateway,
 * COPILOT_GITHUB_TOKEN for GitHub Copilot. Copilot OAuth refresh commits
 * the account model list and access token in the same atomic replacement.
 * Caller owns malloc output (free after request). api_key and
 * environment literals are supported. Stored OAuth is refreshed via
 * PG_OAUTH_SERVICE under the user auth lock within five minutes of expiry.
 * Calls are synchronous on the requesting thread. Refresh has no caller
 * cancellation once started, so a rotated token can be persisted safely.
 * Refresh failure returns an error without falling back to environment keys.
 * Key strings beginning ! are rejected (no implicit shell command execution).
 * put_api_key(provider, empty slice) removes stored credentials. */
typedef struct {
  pg_status (*get_api_key)(void *, pangu_slice provider, char **, size_t *);
  pg_status (*put_api_key)(void *, pangu_slice provider, pangu_slice key);
} pg_credentials_service;
/* Optional ABI 1 companion. Use only with matching credentials table and
 * lease context. Invoke get_api_key as a Core callback with this lease context
 * and the running owner. All inputs are borrowed, sink is synchronous and
 * called at most once. Missing credentials return OK without invoking sink.
 * Lock waits poll the model on the run thread. Cancellation returns CANCELLED.
 * Keep both leases until return. No callbacks survive return. */
#define PG_CREDENTIAL_REQUEST_SERVICE "pangu.credentials.request"
typedef struct {
  const pg_credentials_service *base;
  pangu_api_key_fn get_api_key;
} pg_credential_request_service;
/* Optional ABI 1 companion for Cloudflare API-key entries. Call on the
 * request thread with matching credentials table/context leases. Arguments
 * are borrowed for the synchronous call. On success the caller owns the two
 * malloc strings (gateway is NULL for Workers AI). IDs merge stored env with
 * process env. A changed stored key fails before dispatch. No callbacks or
 * pending operations survive return. Outputs are NULL on failure. */
#define PG_CLOUDFLARE_IDS_SERVICE "pangu.credentials.cloudflare.ids"
typedef struct {
  const pg_credentials_service *base;
  pg_status (*resolve)(void *ctx, pangu_slice provider, pangu_slice key,
                       char **account, char **gateway);
} pg_cloudflare_ids_service;
extern const pg_plugin pg_resources_plugin;
/* Independent provider constructor. Synchronous, no callbacks, IO or
 * cancellation. Copies UTF-8 slices (no NUL); empty settings mean {}, else
 * supply a JSON object. Items retain input order, names must be nonempty.
 * system_prompt is final, including when binding tools. defaultTools still
 * filters the tool list. Caller releases the snapshot; failure clears out.
 * No provider code or provider-owned allocation is retained. */
pg_status pg_resource_snapshot_create(pangu_slice settings_json, pangu_slice system_prompt,
                                      const pg_resource *items, size_t count,
                                      pg_resource_snapshot **out);
void pg_resource_snapshot_release(pg_resource_snapshot *);
pangu_slice pg_resource_settings(const pg_resource_snapshot *);
pangu_slice pg_resource_system_prompt(const pg_resource_snapshot *);
/* Bind one immutable snapshot to the tools available for a Core request.
 * When use_defaults is nonzero, apply defaultTools to built-ins, retaining
 * custom tools. With zero, the caller has already selected the tool set.
 * NULL/0 means no tools. Descriptors are shallow copies in registration order.
 * Keep the providers and their leases alive until the run finishes. The
 * result owns its array and UTF-8 prompt bytes, independent of the snapshot.
 * Pure synchronous caller-thread operation, no IO, callbacks or cancellation.
 * Release a successful result after Core returns. Failure clears out. */
typedef struct {
  const pangu_tool *tools;
  size_t count;
  pangu_slice prompt;
} pg_resource_binding;
pg_status pg_resource_bind_tools(const pg_resource_snapshot *, const pangu_tool *,
                                 size_t count, int use_defaults, pg_resource_binding *out);
void pg_resource_binding_release(pg_resource_binding *);
/* JSON array of diagnostic objects {path,message}; excludes secret data. */
pangu_slice pg_resource_diagnostics(const pg_resource_snapshot *);
size_t pg_resource_count(const pg_resource_snapshot *);
const pg_resource *pg_resource_at(const pg_resource_snapshot *, size_t);
/* Expand /template with quoted args, positional/default/all/slice placeholders.
 * Unknown command is copied verbatim. malloc output, release with free(). */
pg_status pg_resource_expand(const pg_resource_snapshot *, pangu_slice input,
                             char **output, size_t *length);
#ifdef __cplusplus
}
#endif
#endif
