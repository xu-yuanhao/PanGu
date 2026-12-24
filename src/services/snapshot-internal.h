#ifndef PG_SNAPSHOT_INTERNAL_H
#define PG_SNAPSHOT_INTERNAL_H
#include <pangu/services/resources.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>
typedef struct {
  char *data;
  size_t len, cap;
} buffer;
static int add(buffer *b, const char *s, size_t n) {
  if (n > SIZE_MAX - b->len - 1)
    return 0;
  size_t need = b->len + n + 1;
  if (need > b->cap) {
    size_t cap = need > SIZE_MAX / 2 ? need : need * 2;
    char *p = realloc(b->data, cap);
    if (!p)
      return 0;
    b->data = p;
    b->cap = cap;
  }
  if (n)
    memcpy(b->data + b->len, s, n);
  b->len += n;
  b->data[b->len] = 0;
  return 1;
}
static int str(buffer *b, const char *s) { return add(b, s, strlen(s)); }
static char *copy(const char *s, size_t n) {
  char *p = malloc(n + 1);
  if (p) {
    if (n)
      memcpy(p, s, n);
    p[n] = 0;
  }
  return p;
}
typedef struct {
  const char *base;
  yyjson_val *entries;
  int automatic, agents;
} resource_selection;
struct pg_resource_snapshot {
  /* Borrowed only during discovery. Cleared before snapshot publication. */
  resource_selection selection;
  atomic_size_t refs;
  int final_prompt;
  char *settings, *system, *custom, *append, *cwd;
  size_t custom_len, append_len;
  buffer diagnostics;
  size_t settings_len, system_len;
  char **visited;
  size_t visited_count;
  pg_resource *items;
  size_t count;
};

pg_status pg_snapshot_default_prompt(const pg_resource_snapshot *, pangu_slice *);
#endif
