#ifndef PG_TOOL_PATH_H
#define PG_TOOL_PATH_H
#include <pangu/core/core.h>
/* Caller frees the absolute UTF-8 path. Only read may try alternate spellings. */
pangu_status pg_tool_path(const char *, pangu_slice, int, char **);
#endif
