#ifndef PG_CLIPBOARD_WIN32_H
#define PG_CLIPBOARD_WIN32_H
#include <stddef.h>
/* UTF-8 length excludes NUL, synchronous copy. The caller owns pasted text. */
int pg_win_copy(const char *s, size_t length);
char *pg_win_paste(size_t *length);
#endif
