#ifndef PG_EXAMPLE_WORKFLOW_H
#define PG_EXAMPLE_WORKFLOW_H
#include <pangu/agent/runtime.h>
/* Host-owned optional bridge. No executable symbols or duplicate Agent runtime
 * are linked into the shared object. Register once at the application root. */
#define EXAMPLE_RUNTIME "example.runtime"
typedef struct {
  pg_status (*section)(pg_scope *, const pg_prompt_section *);
  pg_status (*command)(pg_scope *, const pg_user_command *);
  pg_status (*hook)(pg_scope *, const pg_runtime_tool_hook *);
  pg_status (*task)(pg_scope *, const pg_durable_task_def *);
  pg_durable_status (*complete)(pg_durable_runtime *, pangu_slice);
} example_runtime;
#endif
