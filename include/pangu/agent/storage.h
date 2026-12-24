#ifndef PANGU_AGENT_STORAGE_H
#define PANGU_AGENT_STORAGE_H
#include <pangu/agent/session.h>
#include <pangu/services/host.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Static descriptor. Installation synchronously consumes a pg_session_backend
 * on the host owner thread. Missing built-ins return PG_NOT_FOUND. The
 * session plugin leases PG_STORAGE_SERVICE through session destruction. */
const pg_plugin *pg_storage_plugin(void);
#ifdef __cplusplus
}
#endif
#endif
