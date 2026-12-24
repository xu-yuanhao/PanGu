#ifndef PG_TOOL_SCHEMA_H
#define PG_TOOL_SCHEMA_H
#include <pangu/services/schema.h>
/* The caller must supply validate or validate_arguments in every build.
 * Only the built-in validator opts in to the Pi normalization adapter. */
#ifdef PG_BUILTIN_SCHEMA
#define PG_TOOL_NORMALIZER(c) ((!(c)->validate_arguments && (c)->validate == pg_schema_validate) ? pg_schema_normalize_tool : NULL)
#define PG_TOOL_ARGUMENTS(c) ((c)->validate_arguments || (c)->validate == pg_schema_validate)
#define pg_tool_normalize(...) pg_schema_normalize(NULL, __VA_ARGS__)
#else
#define PG_TOOL_NORMALIZER(c) NULL
#define PG_TOOL_ARGUMENTS(c) ((c)->validate_arguments)
#define pg_tool_normalize(...) PANGU_INVALID
#endif
#endif
