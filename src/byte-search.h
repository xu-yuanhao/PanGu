#ifndef PANGU_BYTE_SEARCH_H
#define PANGU_BYTE_SEARCH_H
#include <string.h>

/* Length-delimited data may contain NUL. Even an empty match returns
 * an offset so callers need not subtract pointers to empty slices. */
static inline size_t pg_find_bytes(const void *data, size_t n,
                                   const void *pattern, size_t len) {
  if (!len) return 0;
  if (len > n) return (size_t)-1;
  const unsigned char *s = data, *key = pattern;
  if (len == n) return !memcmp(s, key, len) ? 0 : (size_t)-1;
  const unsigned char *first = memchr(s, key[0], n - len + 1);
  if (!first) return (size_t)-1;
#ifdef PG_HAVE_MEMMEM
  const unsigned char *match = memmem(first, n - (size_t)(first - s), key, len);
  return match ? (size_t)(match - s) : (size_t)-1;
#else
  if (len == 1) return (size_t)(first - s);
  size_t last = n - len;
  do {
    size_t i = (size_t)(first - s);
    if (first[1] == key[1] && first[len - 1] == key[len - 1] &&
        !memcmp(first, key, len)) return i;
    if (i == last) break;
    /* Consecutive candidates already have their first byte in hand. */
    first = first[1] == key[0] ? first + 1 : memchr(first + 2, key[0], last - i - 1);
  } while (first);
  return (size_t)-1;
#endif
}
#endif
