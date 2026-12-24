/* Test-only contract. The owner keeps the probe alive until scope disposal. */
#include <pangu/services/dynamic.h>
#include <pangu/services/mcp.h>
#include <pangu/services/execution.h>
typedef struct {
  const pg_plugin *provider;
  pg_scope *root;
  pg_name name;
  void (*poll)(void *);
  void *poll_ctx;
  unsigned polls, events, shutdowns, withdrawals, cleanups;
  void (*signal)(void *);
  void *barrier;
  int fail;
} live_probe;
typedef struct {
  live_probe *probe;
  void *config;
  size_t size;
  void (**poll)(void *);
  void **poll_ctx;
} live_config;
