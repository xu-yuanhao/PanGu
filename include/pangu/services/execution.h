#ifndef PANGU_SERVICES_EXECUTION_H
#define PANGU_SERVICES_EXECUTION_H
#include <pangu/services/tools.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_EXECUTION_TOOLS_SERVICE "pangu.tools.execution"
/* On PANGU_TOOL_ERROR only, an adapter may set this exit_code to indicate
 * that the executable was not found and no command side effects occurred. */
#define PG_PROCESS_NOT_STARTED (-32768)
/* All callbacks run synchronously on the Core run thread. argv/env are borrowed
 * NUL-terminated UTF-8 arrays through return; env=NULL inherits, otherwise it is
 * the complete environment. emit borrows bytes only during the callback and
 * must be called in observed stdout/stderr order. Return only after callbacks
 * and child IO have quiesced. Cancellation must stop the process tree. Hosts
 * may inject a restricted backend on mobile; a NULL backend is rejected.
 * poll is for same-thread UI/cancellation dispatch; contexts outlive scope.
 * While a leased execution is active, scope withdrawal signals cancellation
 * via request.poll on the execution thread. Environments should call it
 * regularly and stop children when the owning Core reports cancellation.
 * Timeout is milliseconds, zero means unlimited. exit_code uses 128+signal.
 */
typedef pangu_status (*pg_process_output)(void *, pangu_slice);
typedef struct {
  const char *const *argv;
  const char *cwd;
  const char *const *env;
  uint64_t timeout_ms;
  void (*poll)(void *);
  void *poll_ctx;
} pg_process_request;
typedef struct {
  void *ctx;
  pangu_status (*run)(void *, pangu_core *, const pg_process_request *,
                      pg_process_output, void *, int *exit_code);
} pg_execution_environment;
typedef struct {
  pg_execution_environment environment;
  const char *cwd;
  const char *const *env;
  const char *shell; /* NULL selects PowerShell on Windows, bash elsewhere. */
  const char *temp_directory; /* NULL = libuv system temp dir. Spill files persist
                              * for read; host owns eventual deletion. */
  pangu_validate_fn validate;
  void *validator_ctx;
  void (*poll)(void *);
  void *poll_ctx;
  /* Preferred normalizing validator; pg_schema_validate selects the default
   * pg_schema_normalize path. Borrowed ctx and synchronous sink as tools.h. */
  pangu_validate_arguments_fn validate_arguments;
} pg_execution_tools_config;
/* Registers a shell plus grep/find/ls as a single optional tools capability, alongside
 * the file tools service (not replacing it). Consumer joins the two arrays.
 * A shell basename of pwsh or powershell (also .exe) publishes powershell.
 * Automatic Windows selection tries pwsh then powershell only on missing exe.
 * Explicit shell paths are used verbatim. Config strings live through disposal.
 * rg/fd are executed as argv without shell interpolation. Their absence is a
 * tool error. Output callbacks and result slices never escape run return. */
extern const pg_plugin pg_execution_tools_plugin;
/* POSIX libuv detached process group or Windows Job Object. Both drain
 * child output until EOF or 100 ms of inactivity after the parent exits. */
pg_execution_environment pg_local_execution_environment(void);
#ifdef __cplusplus
}
#endif
#endif
