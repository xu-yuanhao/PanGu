#include <assert.h>
#include <pangu/tui/markdown.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  char *data;
  size_t length;
} buf;
static void emit(void *ctx, const char *s, size_t n, unsigned style) {
  buf *b = ctx;
  char tag[8];
  int t = snprintf(tag, sizeof tag, "<%u>", style);
  char *p = realloc(b->data, b->length + (size_t)t + n + 1);
  assert(p);
  b->data = p;
  memcpy(b->data + b->length, tag, (size_t)t);
  memcpy(b->data + b->length + (size_t)t, s, n);
  b->length += (size_t)t + n;
  b->data[b->length] = 0;
}
/* Strip <style> tags, return plain rendered text. */
static char *plain(const char *tagged) {
  size_t n = strlen(tagged), w = 0;
  char *out = malloc(n + 1);
  assert(out);
  for (size_t i = 0; i < n;) {
    if (tagged[i] == '<') {
      while (i < n && tagged[i] != '>')
        i++;
      if (i < n)
        i++;
    } else
      out[w++] = tagged[i++];
  }
  out[w] = 0;
  return out;
}
static void render(const char *src, const char *want_text,
                   const char *want_tag) {
  buf b = {0};
  pg_tui_markdown(src, strlen(src), emit, &b);
  char *p = plain(b.data ? b.data : "");
  if (strcmp(p, want_text))
    fprintf(stderr, "text got  %s\nwant %s\n", p, want_text);
  assert(!strcmp(p, want_text));
  if (want_tag) {
    if (!b.data || !strstr(b.data, want_tag))
      fprintf(stderr, "missing style %s in %s\n", want_tag,
              b.data ? b.data : "(null)");
    assert(b.data && strstr(b.data, want_tag));
  }
  free(p);
  free(b.data);
}
int main(void) {
  render("PANGU_TUI_FILE_OK and _some_text_\n", "PANGU_TUI_FILE_OK and some_text\n", NULL);
  render("hello **bold** and `code`\n", "hello bold and code\n", "<1>bold");
  render("# Title\nbody\n", "Title\nbody\n", "<1>Title");
  render("```\nint x;\n```\n", "```\nint x;\n```\n", "<2>```");
  render("> quoted\n", "quoted\n", "<2>quoted");
  render("[site](https://x.test)\n", "site (https://x.test)\n", "<1>site");
  render("a ** b\n", "a ** b\n", NULL);
  render("a | b\nno sep\n", "a | b\nno sep\n", NULL);
  /* Table: cols padded to widest cell (a/ccc -> 3, bb/d -> 2). */
  render("| a | bb |\n|---|---|\n| ccc | d |\n",
         "a    bb\n───  ──\nccc  d \n", "<1>a");
  /* Lists: unordered markers become •, ordered keep their number. */
  render("- one\n* two\n+ three\n", "• one\n• two\n• three\n", NULL);
  render("1. first\n2) second\n", "1. first\n2) second\n", NULL);
  render("- **bold** item\n", "• bold item\n", "<1>bold");
  return 0;
}
