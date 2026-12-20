#include <pangu/tui/markdown.h>
#include <pangu/tui/editor.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const char *s;
  size_t n, pos;
  pg_tui_md_emit_fn emit;
  void *ctx;
} md;

static void out(md *m, const char *s, size_t n, unsigned style) {
  if (n)
    m->emit(m->ctx, s, n, style);
}
static int delim(md *m, size_t at, const char *d, size_t dn) {
  return at + dn <= m->n && !memcmp(m->s + at, d, dn);
}
static size_t find_close(md *m, size_t from, const char *d, size_t dn) {
  for (size_t i = from; i + dn <= m->n; i++)
    if (delim(m, i, d, dn))
      return i;
  return (size_t)-1;
}
/* Inline parse: emits styled runs. Recursion only through emphasis so
 * code spans inside bold/italic still render. */
static void inline_md(md *m, size_t a, size_t b, unsigned style);

/* An underscore between word characters belongs to the identifier. */
static int word_byte(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c >= 128;
}
static void emphasis(md *m, size_t *pp, size_t end, unsigned style) {
  size_t p = *pp;
  /* code span: single backticks, Pi allows multi-backtick; v1 single. */
  if (delim(m, p, "`", 1)) {
    size_t c = find_close(m, p + 1, "`", 1);
    if (c != (size_t)-1 && c < end) {
      out(m, m->s + p + 1, c - p - 1, style | PG_MD_CODE);
      *pp = c + 1;
      return;
    }
  }
  static const struct {
    const char *open, *close;
    size_t on, cn;
    unsigned flag;
  } marks[] = {
      {"**", "**", 2, 2, PG_MD_BOLD},
      {"~~", "~~", 2, 2, PG_MD_STRIKE},
      {"*", "*", 1, 1, PG_MD_ITALIC},
      {"_", "_", 1, 1, PG_MD_ITALIC},
  };
  for (size_t k = 0; k < sizeof marks / sizeof marks[0]; k++) {
    if (delim(m, p, marks[k].open, marks[k].on)) {
      if (m->s[p] == '_' && p && word_byte(m->s[p-1])) continue;
      size_t c = find_close(m, p + marks[k].on, marks[k].close, marks[k].cn);
      while (m->s[p] == '_' && c < end && c + 1 < end && word_byte(m->s[c+1]))
        c = find_close(m, c + 1, "_", 1);
      if (c < end && marks[k].cn <= end - c && c > p + marks[k].on) {
        inline_md(m, p + marks[k].on, c, style | marks[k].flag);
        *pp = c + marks[k].cn;
        return;
      }
    }
  }
  /* link: [text](url) */
  if (delim(m, p, "[", 1)) {
    size_t cb = find_close(m, p + 1, "](", 2);
    if (cb != (size_t)-1) {
      size_t ue = cb + 2;
      while (ue < end && m->s[ue] != ')')
        ue++;
      if (ue < end && m->s[ue] == ')') {
        inline_md(m, p + 1, cb, style | PG_MD_BOLD);
        out(m, " (", 2, style | PG_MD_DIM);
        out(m, m->s + cb + 2, ue - (cb + 2), style | PG_MD_DIM);
        out(m, ")", 1, style | PG_MD_DIM);
        *pp = ue + 1;
        return;
      }
    }
  }
  /* plain run up to next special char */
  size_t q = p + 1;
  while (q < end && !strchr("\\`*_[]~", m->s[q]))
    q++;
  /* '~' only special as '~~' */
  if (q < end && m->s[q] == '~' && !(q + 1 < end && m->s[q + 1] == '~'))
    q++;
  out(m, m->s + p, q - p, style);
  *pp = q;
}
static void inline_md(md *m, size_t a, size_t b, unsigned style) {
  size_t p = a;
  while (p < b) {
    if (m->s[p] == '\\' && p + 1 < b &&
        strchr("\\`*_{}[]()#+-.!~>", m->s[p + 1])) {
      out(m, m->s + p + 1, 1, style);
      p += 2;
      continue;
    }
    size_t before = p;
    emphasis(m, &p, b, style);
    if (p == before)
      p++;
  }
}
static int blank(const char *s, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (s[i] != ' ' && s[i] != '\t' && s[i] != '\r')
      return 0;
  return 1;
}
static int fence(const char *s, size_t n, char *mark) {
  size_t i = 0;
  while (i < n && (s[i] == ' ' || s[i] == '\t'))
    i++;
  if (i + 2 >= n || (s[i] != '`' && s[i] != '~') || s[i] != s[i + 1] ||
      s[i] != s[i + 2])
    return 0;
  *mark = s[i];
  return 1;
}
static size_t trim_right(const char *s, size_t n) {
  while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r'))
    n--;
  return n;
}
/* GFM table: a line containing '|' followed by a separator line of dashes
 * cells. Cells are split on unescaped '|', trimmed, and padded to the widest
 * cell per column. */
static int table_sep(const char *s, size_t n) {
  int pipes = 0, dash = 0;
  for (size_t i = 0; i < n; i++) {
    if (s[i] == '|')
      pipes++;
    else if (s[i] == '-')
      dash = 1;
    else if (s[i] != ':' && s[i] != ' ' && s[i] != '\t')
      return 0;
  }
  return pipes >= 1 && dash;
}
static size_t cell_width(const char *s, size_t n) {
  unsigned w = 0;
  for (size_t p = 0; p < n;) {
    size_t next = pg_editor_next(s, n, p);
    w += pg_editor_width(s + p, next - p);
    p = next;
  }
  return w;
}
/* Split one row into trimmed cell spans; returns cell count (<=max). */
static size_t split_row(const char *s, size_t n, size_t *off, size_t *len,
                        size_t max) {
  size_t count = 0, start = 0;
  if (n && s[0] == '|')
    start = 1;
  size_t cell_start = start;
  for (size_t i = start; i <= n && count < max; i++) {
    if (i == n || s[i] == '|') {
      size_t a = cell_start, b = i;
      while (a < b && (s[a] == ' ' || s[a] == '\t'))
        a++;
      while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t'))
        b--;
      off[count] = a;
      len[count] = b - a;
      count++;
      cell_start = i + 1;
    }
  }
  /* A trailing '|' produces no extra empty cell. */
  if (count && !len[count - 1] && off[count - 1] >= n)
    count--;
  return count;
}
#define MD_TABLE_MAX_COLS 32
#define MD_TABLE_MAX_ROWS 512
/* Render a GFM table starting at the header line. Returns the offset just
 * past the last table row, or 0 when the block is not a table. */
static size_t render_table(md *m, size_t start) {
  const char *base = m->s;
  size_t end = m->n;
  /* Gather contiguous non-blank lines containing '|'. */
  const char *row_ptr[MD_TABLE_MAX_ROWS];
  size_t row_len[MD_TABLE_MAX_ROWS];
  size_t nrows = 0, pos = start;
  while (pos <= end && nrows < MD_TABLE_MAX_ROWS) {
    size_t eol = pos;
    while (eol < end && base[eol] != '\n')
      eol++;
    size_t len = trim_right(base + pos, eol - pos);
    if (!len || !memchr(base + pos, '|', len))
      break;
    row_ptr[nrows] = base + pos;
    row_len[nrows] = len;
    nrows++;
    pos = eol < end ? eol + 1 : eol;
    if (eol >= end)
      break;
  }
  if (nrows < 2 || !table_sep(row_ptr[1], row_len[1]))
    return 0;
  /* Column count from the separator row (index 1). */
  size_t so[MD_TABLE_MAX_COLS], sl[MD_TABLE_MAX_COLS];
  size_t cols = split_row(row_ptr[1], row_len[1], so, sl, MD_TABLE_MAX_COLS);
  if (!cols || cols > MD_TABLE_MAX_COLS)
    return 0;
  /* Widest cell per column across header and body rows. */
  size_t width[MD_TABLE_MAX_COLS] = {0};
  size_t ro[MD_TABLE_MAX_COLS], rl[MD_TABLE_MAX_COLS];
  for (size_t r = 0; r < nrows; r++) {
    if (r == 1)
      continue;
    size_t cnt = split_row(row_ptr[r], row_len[r], ro, rl, MD_TABLE_MAX_COLS);
    for (size_t c = 0; c < cnt && c < cols; c++) {
      size_t w = cell_width(row_ptr[r] + ro[c], rl[c]);
      if (w > width[c])
        width[c] = w;
    }
  }
  /* Emit rows: header bold, separator dim rule, body plain. Cells are
   * joined by two spaces; each cell is padded to its column width. */
  for (size_t r = 0; r < nrows; r++) {
    if (r == 1) {
      for (size_t c = 0; c < cols; c++) {
        if (c)
          out(m, "  ", 2, PG_MD_PLAIN);
        for (size_t k = 0; k < width[c]; k++)
          out(m, "─", 3, PG_MD_DIM);
      }
      out(m, "\n", 1, PG_MD_PLAIN);
      continue;
    }
    size_t cnt = split_row(row_ptr[r], row_len[r], ro, rl, MD_TABLE_MAX_COLS);
    unsigned base_style = r == 0 ? PG_MD_BOLD : PG_MD_PLAIN;
    for (size_t c = 0; c < cols; c++) {
      if (c)
        out(m, "  ", 2, PG_MD_PLAIN);
      if (c < cnt)
        inline_md(m, (size_t)(row_ptr[r] - base) + ro[c],
                  (size_t)(row_ptr[r] - base) + ro[c] + rl[c], base_style);
      size_t w = c < cnt ? cell_width(row_ptr[r] + ro[c], rl[c]) : 0;
      while (w++ < width[c])
        out(m, " ", 1, PG_MD_PLAIN);
    }
    out(m, "\n", 1, PG_MD_PLAIN);
  }
  return pos;
}
void pg_tui_markdown(const char *text, size_t length,
                     pg_tui_md_emit_fn emit, void *ctx) {
  md m = {text, length, 0, emit, ctx};
  int in_fence = 0;
  char fence_mark = 0;
  size_t line_start = 0;
  while (line_start < length) {
    size_t eol = line_start;
    while (eol < length && text[eol] != '\n')
      eol++;
    size_t lend = eol < length ? eol + 1 : eol;
    size_t len = trim_right(text + line_start, eol - line_start);
    const char *ln = text + line_start;
    char fm;
    if (fence(ln, len, &fm)) {
      if (!in_fence) {
        in_fence = 1;
        fence_mark = fm;
        /* Dim fence markers give the block visual boundaries; content stays
         * plain monospace text. */
        out(&m, ln, len, PG_MD_DIM);
        out(&m, "\n", 1, PG_MD_PLAIN);
      } else if (fm == fence_mark) {
        in_fence = 0;
        out(&m, ln, len, PG_MD_DIM);
        out(&m, "\n", 1, PG_MD_PLAIN);
      } else {
        out(&m, ln, len, PG_MD_PLAIN);
        out(&m, "\n", 1, PG_MD_PLAIN);
      }
      line_start = lend;
      continue;
    }
    if (in_fence) {
      out(&m, ln, len, PG_MD_PLAIN);
      out(&m, "\n", 1, PG_MD_PLAIN);
      line_start = lend;
      continue;
    }
    if (blank(ln, len)) {
      out(&m, "\n", 1, PG_MD_PLAIN);
      line_start = lend;
      continue;
    }
    /* heading */
    size_t h = 0;
    while (h < len && ln[h] == '#')
      h++;
    if (h >= 1 && h <= 6 && h < len && ln[h] == ' ') {
      inline_md(&m, line_start + h + 1, line_start + len, PG_MD_BOLD);
      out(&m, "\n", 1, PG_MD_PLAIN);
      line_start = lend;
      continue;
    }
    /* thematic break: 3+ of - _ * with optional spaces */
    {
      char c = 0;
      size_t cnt = 0, i = 0;
      while (i < len && (ln[i] == ' ' || ln[i] == '\t'))
        i++;
      if (i < len && (ln[i] == '-' || ln[i] == '_' || ln[i] == '*')) {
        c = ln[i];
        for (; i < len; i++)
          if (ln[i] == c)
            cnt++;
          else if (ln[i] != ' ' && ln[i] != '\t')
            break;
        if (cnt >= 3 && i >= len) {
          out(&m, "────────────────────────────────────────", 40, PG_MD_DIM);
          out(&m, "\n", 1, PG_MD_PLAIN);
          line_start = lend;
          continue;
        }
      }
    }
    /* blockquote */
    {
      size_t i = 0;
      while (i < len && (ln[i] == ' ' || ln[i] == '\t'))
        i++;
      if (i < len && ln[i] == '>') {
        size_t body = i + 1;
        if (body < len && ln[body] == ' ')
          body++;
        inline_md(&m, line_start + body, line_start + len, PG_MD_DIM);
        out(&m, "\n", 1, PG_MD_PLAIN);
        line_start = lend;
        continue;
      }
    }
    /* list item: up to 3 leading spaces then -, *, + or "N." / "N)". */
    {
      size_t i = 0;
      while (i < len && i < 3 && ln[i] == ' ')
        i++;
      if (i < len && (ln[i] == '-' || ln[i] == '*' || ln[i] == '+') &&
          i + 1 < len && ln[i + 1] == ' ') {
        out(&m, "\xE2\x80\xA2 ", 4, PG_MD_PLAIN); /* •  */
        inline_md(&m, line_start + i + 2, line_start + len, PG_MD_PLAIN);
        out(&m, "\n", 1, PG_MD_PLAIN);
        line_start = lend;
        continue;
      }
      size_t d = i;
      while (d < len && ln[d] >= '0' && ln[d] <= '9')
        d++;
      if (d > i && d + 1 < len && (ln[d] == '.' || ln[d] == ')') &&
          ln[d + 1] == ' ') {
        inline_md(&m, line_start + i, line_start + d + 2, PG_MD_PLAIN);
        inline_md(&m, line_start + d + 2, line_start + len, PG_MD_PLAIN);
        out(&m, "\n", 1, PG_MD_PLAIN);
        line_start = lend;
        continue;
      }
    }
    /* GFM table: current line has '|' and the next line is a separator. */
    if (memchr(ln, '|', len) && lend < length) {
      size_t eol2 = lend;
      while (eol2 < length && text[eol2] != '\n')
        eol2++;
      size_t len2 = trim_right(text + lend, eol2 - lend);
      if (table_sep(text + lend, len2)) {
        size_t next = render_table(&m, line_start);
        if (next) {
          line_start = next;
          continue;
        }
      }
    }
    inline_md(&m, line_start, line_start + len, PG_MD_PLAIN);
    out(&m, "\n", 1, PG_MD_PLAIN);
    if (eol >= length)
      break;
    line_start = lend;
  }
}
