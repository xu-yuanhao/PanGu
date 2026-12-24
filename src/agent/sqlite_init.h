#ifndef PG_SQLITE_INIT_H
#define PG_SQLITE_INIT_H
#ifdef PG_SQLITE_LAZY
/* Use SQLite's typed API table, private to these storage translation units.
 * No loadable SQLite extension is enabled or installed. */
#define sqlite3_api pg_agent_sqlite_api
#include <sqlite3ext.h>
#if !defined(sqlite3_open_v2)
#error "Lazy SQLite requires the sqlite3ext.h dispatch macros"
#endif
extern const sqlite3_api_routines *pg_agent_sqlite_api;
#endif
/* SQLite can allocate the global initialization mutex in one opening thread
 * and release it in another. Keep that allocation on one budget owner.
 * Database opens, reads and transactions remain independently concurrent. */
int pg_sqlite_initialize(void);
#endif
