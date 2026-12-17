#ifndef PG_ANTHROPIC_FEDERATION_H
#define PG_ANTHROPIC_FEDERATION_H
#include "chat-internal.h"
#include <uv.h>
typedef struct {
  uv_mutex_t mutex;
  uv_thread_t owner;
  int busy;
  buffer source,token;
  uint64_t expires,retry;
} pg_federation;
int pg_federation_configured(void);
pangu_status pg_federation_token(pg_federation *,const pg_deepseek_config *,pangu_core *,pangu_slice,buffer *);
void pg_federation_dispose(pg_federation *);
#endif
