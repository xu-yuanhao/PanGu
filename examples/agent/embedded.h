#ifndef PANGU_EXAMPLE_EMBEDDED_H
#define PANGU_EXAMPLE_EMBEDDED_H
#include <pangu/agent/session.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Synchronous host acceptance check. Pass an unused UTF-8 file path (byte
 * length, no NUL) in a writable private directory, JSONL or SQLite. Caller
 * retains the path and removes the created file after inspection. Existing
 * files are never replaced. All callbacks, cancellation and cleanup happen
 * on the calling thread. Zero indicates success, otherwise a failing line
 * in embedded.c. No process exit, network, subprocess or working-dir change. */
int pg_example_embedded_check(pg_session_backend backend, pangu_slice path);
#ifdef __cplusplus
}
#endif
#endif
