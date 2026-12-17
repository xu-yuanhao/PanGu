#ifndef PG_AGENT_MODEL_INTERNAL_H
#define PG_AGENT_MODEL_INTERNAL_H
#include <pangu/agent/tree.h>

/* The app owns the lookup context through session close. A lookup may only
 * choose between tree-owned values, never return borrowed catalog strings. */
typedef struct {
  void *ctx;
  pangu_slice virtual_api;
  pg_session_model (*resolve)(void *, pg_session_model selected, pg_session_model response);
} pg_branch_catalog;
void pg_session_bind_catalog(pangu_session *, pg_branch_catalog);
#endif
