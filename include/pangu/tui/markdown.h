#ifndef PANGU_TUI_MARKDOWN_H
#define PANGU_TUI_MARKDOWN_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Markdown subset renderer for assistant transcript text, adapted from Pi
 * packages/tui/src/components/markdown.ts (snapshot d5b3de22). Pure and
 * synchronous: the emitter receives style runs; the caller maps styles to
 * terminal output. No business logic, no retention, no I/O.
 *
 * Block level: fenced code blocks (``` / ~~~, info string ignored), ATX
 * headings (#..###### -> bold), thematic breaks (runs of - _ * -> rule),
 * blockquotes (> -> dim). Lists, tables and raw HTML pass through as text.
 * Inline: `code`, **bold**, *italic* / _italic_, ~~strike~~, [text](url)
 * (emits text plus dim " (url)"), backslash escapes. Styles nest by OR-ing
 * flags; unmatched delimiters render literally. */
enum {
  PG_MD_PLAIN = 0,
  PG_MD_BOLD = 1,
  PG_MD_DIM = 2,
  PG_MD_ITALIC = 4,
  PG_MD_STRIKE = 8,
  PG_MD_CODE = 16
};
typedef void (*pg_tui_md_emit_fn)(void *ctx, const char *text, size_t length,
                                unsigned style);
/* text/length are borrowed through the call. newlines inside a span are
 * preserved for the caller to place. */
void pg_tui_markdown(const char *text, size_t length,
                     pg_tui_md_emit_fn emit, void *ctx);
#ifdef __cplusplus
}
#endif
#endif
