#ifndef PANGU_AGENT_COMPACTION_H
#define PANGU_AGENT_COMPACTION_H
#include <pangu/agent/plugin.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_COMPACTION_SERVICE "pangu.compaction"
#define PG_COMPACTION_ABI 1u

/* All callbacks run synchronously on the session owner thread. The view,
 * parallel entry IDs (one per message), session and loop config are borrowed
 * until generate returns. Do not mutate the session. Poll pg_session_is_cancelled.
 * Return OK with zero first_kept for no change. Otherwise provide a retained
 * user/assistant ID and nonempty summary (byte lengths, no terminator needed).
 * The session validates the boundary and owns the commit. Output slices must
 * survive through release, which runs once even on error when set. Without
 * release use static or plugin-owned bytes valid until the next call. */
typedef struct {
  uint64_t first_kept;
  pangu_slice summary, details_json;
  pangu_usage usage;
  void (*release)(void *);
  void *owner;
} pg_compaction_result;
typedef struct pg_compaction_service {
  size_t size;
  pg_session_status (*generate)(void *, const pangu_session *,
      const pangu_core *, const uint64_t *, size_t keep_recent_tokens,
      const pangu_loop_config *, pg_compaction_result *);
} pg_compaction_service;
/* Pass one plugin to app_open before session creation. NULL generate explicitly
 * disables all triggers. Session scope holds the provider lease through close. */
const pg_plugin *pg_compaction_off_plugin(void);
/* Both plugins take NULL/0 config. Explicit Pi selection fails with
 * PG_NOT_FOUND when compiled out. Direct sessions use the compiled default. */
const pg_plugin *pg_compaction_pi_plugin(void);
#ifdef __cplusplus
}
#endif
#endif
