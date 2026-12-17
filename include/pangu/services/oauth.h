#ifndef PANGU_SERVICES_OAUTH_H
#define PANGU_SERVICES_OAUTH_H
#include <pangu/core/core.h>
#include <pangu/services/host.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_OAUTH_SERVICE "pangu.oauth.refresh"
/* Synchronous caller-thread refresh under the auth store lock. Borrow inputs
 * for the call only, lengths in bytes excluding NUL. No reentry into storage.
 * A successful call returns two separate malloc buffers and absolute Unix
 * expiry in milliseconds. Optional scopes is a malloc-owned, space-separated
 * UTF-8 string. The store wipes and frees all outputs. client_id is optional
 * except for OpenAI direct grants. A failed call
 * leaves the zeroed result untouched. Once exchange begins, caller cancellation
 * must not discard rotated tokens. Network timeout including retries is 15s. */
typedef struct {
  char *access, *refresh;
  size_t access_len, refresh_len;
  uint64_t expires;
  char *scopes;
  size_t scopes_len;
} pg_oauth_result;
typedef struct {
  /* Optional cooperative poll on the caller thread before taking the lock.
   * Borrows owner. No refresh or storage reentry is allowed. */
  pangu_status (*poll)(void *, pangu_core *owner);
  pg_status (*refresh)(void *, pangu_slice provider, pangu_slice refresh,
                       pangu_slice client_id, pg_oauth_result *);
} pg_oauth_service;
/* Installed by the catalog. An embedding host can install a later instance
 * overriding the exchange URL for one provider, e.g. its trusted OAuth proxy.
 * HTTPS or loopback HTTP only. Never take this URL from a project or model.
 * For google-vertex the override receives the ADC token POST. Service account
 * signing requires OpenSSL Crypto. Core cancellation interrupts the exchange.
 * For github-copilot the override receives the token GET and its /models
 * subpath receives the account catalog GET. Both share the 15s budget.
 * Config and its strings are borrowed until disposal. NULL/0 uses defaults. */
typedef struct {
  pangu_slice provider, endpoint; /* both empty to keep default endpoints */
  pangu_status (*poll)(void *, pangu_core *);
  void *poll_ctx;
} pg_oauth_config;
extern const pg_plugin pg_oauth_plugin;

#define PG_DEVICE_LOGIN_SERVICE "pangu.oauth.device"
/* Install the resources plugin and catalog before acquiring this service.
 * All callbacks run synchronously on the calling thread. Input slices are
 * borrowed byte spans without NUL. notify receives the verification URL and
 * user code for display only, valid during the callback. Never log them.
 * Return PANGU_CANCELLED from either callback to stop. No callback may
 * dispose services or reenter the credential store. The login does not hold
 * the auth lock while waiting for authorization. Only a completed grant is
 * committed. Cancellation after the atomic commit does not undo it. */
typedef struct {
  pangu_slice provider; /* openai-codex, kimi-coding, github-copilot, meta, xai */
  void *ctx;
  pangu_status (*notify)(void *,pangu_slice verification_url,pangu_slice user_code,
                         uint64_t interval_ms,uint64_t expires_ms);
  pangu_status (*poll)(void *);
} pg_device_login_request;
typedef struct {
  /* Hold the lease and request through return. OK means stored. INVALID for
   * unsupported provider/config, MODEL_ERROR for denial/expiry or I/O failure.
   * Reinstall the model catalog to refresh Copilot enumeration. */
  pangu_status (*login)(void *,const pg_device_login_request *);
} pg_device_login_service;
#define PG_COPILOT_DEVICE_SERVICE "pangu.oauth.device.copilot"
/* ABI 1. Same lease, synchronous caller-thread callbacks, cancellation and
 * status as device login. provider must be github-copilot. Borrowed trusted
 * enterprise URL/domain in UTF-8 bytes (empty for github.com). Only its host
 * is used, always over HTTPS. enable_policy permits best-effort remote policy
 * changes for known unconfigured models. Cancellation cannot undo changes
 * already accepted by GitHub. Ordinary device login never changes policy. */
typedef struct {
  pangu_status (*login)(void *,const pg_device_login_request *,pangu_slice enterprise,
                        int enable_policy);
} pg_copilot_device_service;
/* The catalog installs the default implementation. A trusted host may
 * install a replacement using a loopback HTTP origin for offline fixtures.
 * Origin bytes are copied at install. Never pass project-controlled URLs. */
extern const pg_plugin pg_device_login_plugin;

#define PG_BROWSER_LOGIN_SERVICE "pangu.oauth.browser"
/* ABI 1, installed with device login when OpenSSL Crypto is available.
 * Same synchronous lifetime, cancellation and store semantics as device login.
 * notify receives a private URL valid only during the call. Never log it.
 * Optional input is nonblocking. Set *len to bytes copied into the supplied
 * buffer (no NUL), zero while pending. Accepts pasted code or redirect URL.
 * poll may interrupt waiting, exchange and lock acquisition. Five minute
 * callback deadline. copy_code selects Anthropic manual-only login. */
typedef struct {
  pangu_slice provider; /* openai-codex, anthropic, openai or openrouter */
  void *ctx;
  pangu_status (*notify)(void *,pangu_slice url);
  pangu_status (*input)(void *,char *buffer,size_t capacity,size_t *len);
  pangu_status (*poll)(void *);
  int copy_code;
  pangu_slice device_id; /* openai requires the host's stable 36-byte installation UUID */
} pg_browser_login_request;
typedef struct {
  pangu_status (*login)(void *,const pg_browser_login_request *);
} pg_browser_login_service;
#ifdef __cplusplus
}
#endif
#endif
