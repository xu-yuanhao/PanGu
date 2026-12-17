#ifndef PG_EXTENSION_INTERNAL_H
#define PG_EXTENSION_INTERNAL_H
#include <pangu/services/dynamic.h>
pg_status pg_stage_create(pg_scope *owner, pg_scope *old, pg_scope **next);
void pg_export_child(pg_scope *child);
void pg_stage_publish(pg_scope *stage);
pg_status pg_load_named(pg_scope *, pg_name cwd, pg_name path, pg_name expected,
                        const void *, size_t, pg_scope **, pg_dynamic_diagnostic *);
pg_status pg_store_read(const char *, char **, size_t *);
pg_status pg_store_write(const char *, const char *, size_t);
pg_status pg_store_lock(const char *, char **);
void pg_store_unlock(char *);
#endif
