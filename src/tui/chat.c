/* Pi chat-simple / Editor integration, d5b3de22 (MIT), native command mailbox.
 */
#define _POSIX_C_SOURCE 200809L
#include <pangu/tui/chat.h>
#include <pangu/tui/image.h>
#include <pangu/tui/markdown.h>
#include "editor_internal.h"
#include "overlay.h"
#ifdef _WIN32
#include "clipboard_win32.h"
#endif
#include <pangu/tui/keys.h>
#include <stdio.h>
#include <stdlib.h>
#include "input_internal.h"
#include <string.h>
#include <utf8proc.h>
#include <uv.h>

/* Visual row of the wrapped transcript: byte range within tbuf. */
typedef struct {
  size_t off, len;
} vrow;

typedef struct command {
  pg_tui_input input;
  struct command *next;
} command;
typedef struct key_input {
  struct key_input *next;
  size_t length;
  int paste, busy;
  uint8_t data[];
} key_input;
struct pangu_tui_chat {
  uv_mutex_t mutex;
  uv_cond_t wake;
  int notified;
  pangu_tui_terminal *terminal;
  pangu_tui_editor *editor;
  pangu_tui_submit_fn submit;
  void *submit_ctx;
  pg_tui_complete_fn complete;
  void *complete_ctx;
  command *head, *tail;
  key_input *keys_head, *keys_tail;
  char *live;
  size_t live_length;
  int started, quit, busy, cancel, defer_input, completion;
  unsigned cursor_row, drawn_rows;
  uint64_t approval_id;
  int approval_choice;
  pg_tui_completion_result *menu;
  size_t menu_sel;
  unsigned menu_gen;
  int completion_explicit;
  unsigned spin;
  uint64_t spin_at;
  char *clip;
  size_t clip_len;
  /* Plain-text transcript of appended scrollback, one '\n'-joined line per
   * visual row source; feeds the alt-screen viewport. ANSI-free. */
  char *tbuf;
  size_t tlen, tcap;
  /* Protected by the chat mutex. Offsets survive tbuf growth. */
  vrow *wrapped;
  size_t wrapped_cap, complete_rows, complete_bytes;
  unsigned wrapped_cols;
  pg_overlay *overlay;
  char *panel;
  int expanded, preview, ctrl_follow, host_preferences;
  enum { THEME_DEFAULT, THEME_LIGHT, THEME_DARK, THEME_MONO } theme;
  unsigned preview_id;
  int alt;          /* alternate-screen viewport mode */
  size_t scroll;    /* transcript lines scrolled up from the bottom */
  /* Transcript search overlay (Pi tui.altScreen.search, ctrl+shift+f). */
  int tsearch;
  char *tq;
  size_t tq_len, tq_cap;
  size_t *tm;       /* byte offsets of matches in tbuf */
  size_t tm_count, tm_cap, tm_sel;
  /* Viewport diff state: transcript repaints only when dirty, scrolled,
   * resized, or when the bottom block height moves the boundary. */
  int t_dirty, batching;
  /* Coalesce small writes within one paint under the chat mutex. */
  int painting;
  uint8_t frame[2048];
  size_t frame_len;
  size_t scroll_drawn, brows_drawn;
  unsigned alt_cols, alt_rows;
  /* Mouse selection over the transcript viewport (visual row + cell). */
  int sel_on;
  size_t sel_r0, sel_c0, sel_r1, sel_c1; /* anchor/head, normalized later */
  size_t view_start;                    /* first visual row drawn */
  size_t view_end;                      /* one past last visual row drawn */
  uint64_t click_at;                    /* last press time for double-click */
  size_t click_r, click_c;
  /* Modal picker (session tree etc.): copied items, selection, latched
   * result. While picker_on, feed_locked consumes all keys. */
  int picker_on;
  pg_tui_picker_item *pitems;
  size_t pcount, psel;
  int presult_set;
  uint64_t presult;
};
static void render(pangu_tui_chat *c);
static void append(pangu_tui_chat *c, const char *s, size_t n);
static int queue(pangu_tui_chat *c, pg_tui_input_kind kind);
static int enqueue_locked(pangu_tui_chat *c, const char *s, size_t n,
                          pg_tui_input_kind kind);
static void copy_clipboard(pangu_tui_chat *c);
static int clipboard_write(pangu_tui_chat *c, const char *data, size_t len);
static void picker_close(pangu_tui_chat *c);
static void flush_frame(pangu_tui_chat *c) {
  if (c->frame_len)
    pangu_tui_terminal_write(c->terminal, c->frame, c->frame_len);
  c->frame_len = 0;
}
static void raw(pangu_tui_chat *c, const char *s, size_t n) {
  if (!c->terminal || !n)
    return;
  if (c->painting) {
    if (n > sizeof c->frame - c->frame_len)
      flush_frame(c);
    if (n <= sizeof c->frame) {
      memcpy(c->frame + c->frame_len, s, n);
      c->frame_len += n;
      return;
    }
  }
  pangu_tui_terminal_write(c->terminal, (const uint8_t *)s, n);
}
static void str(pangu_tui_chat *c, const char *s) { raw(c, s, strlen(s)); }
/* Pi terminal-image.ts (d5b3de22). Preview is explicitly opened in
 * the alternate screen. Never splice unvalidated provider data into APC/OSC. */
static void end_preview(pangu_tui_chat *c) {
  if (c->preview == 1) {
    char cmd[64];
    snprintf(cmd, sizeof cmd, "\x1b_Ga=d,d=I,i=%u,q=2\x1b\\", c->preview_id);
    str(c, cmd);
  }
  c->preview = 0;
  c->t_dirty = 1;
}

pangu_tui_status pg_tui_chat_preview(pangu_tui_chat *c, const char *data, size_t n) {
  if (!c || !data || !n || n % 4 || n > 32u * 1024 * 1024) return PANGU_TUI_INVALID;
  size_t padding = data[n-1] == '=' ? (data[n-2] == '=' ? 2 : 1) : 0;
  for (size_t i = 0; i < n - padding; i++) {
    unsigned char b = (unsigned char)data[i];
    if (!(b >= 'A' && b <= 'Z') && !(b >= 'a' && b <= 'z') &&
        !(b >= '0' && b <= '9') && b != '+' && b != '/') return PANGU_TUI_INVALID;
  }
  unsigned w, h;
  const char *fmt;
  if (!pg_tui_image_info((pangu_slice){data,n}, (pangu_slice){0}, &w, &h, &fmt) ||
      !w || !h) return PANGU_TUI_INVALID;
  const char *term = getenv("TERM"), *program = getenv("TERM_PROGRAM");
  if (!term) term = "";
  if (!program) program = "";
  if (getenv("TMUX") || !strncmp(term, "tmux", 4) || !strncmp(term, "screen", 6))
    return PANGU_TUI_UNSUPPORTED;
  int kitty = getenv("KITTY_WINDOW_ID") || getenv("WEZTERM_PANE") ||
              strstr(term, "kitty") || strstr(term, "ghostty") ||
              !strcmp(program, "kitty") || !strcmp(program, "ghostty") ||
              !strcmp(program, "WezTerm") || !strcmp(program, "wezterm");
  if (kitty ? strcmp(fmt, "png") != 0 :
      (!getenv("ITERM_SESSION_ID") && strcmp(program,"iTerm.app") && strcmp(program,"iterm.app")))
    return PANGU_TUI_UNSUPPORTED;
  uv_mutex_lock(&c->mutex);
  if (!c->started || !c->alt || c->busy || c->preview || c->approval_id || c->picker_on) {
    uv_mutex_unlock(&c->mutex);
    return PANGU_TUI_UNSUPPORTED;
  }
  unsigned cols = pangu_tui_terminal_columns(c->terminal);
  unsigned rows = pangu_tui_terminal_rows(c->terminal);
  if (rows < 3 || cols < 2) {
    uv_mutex_unlock(&c->mutex);
    return PANGU_TUI_UNSUPPORTED;
  }
  rows -= 2;
  /* Approximate a 1:2 terminal cell, keeping the image within the viewport. */
  uint64_t height = ((uint64_t)cols * h + 2ull*w - 1) / (2ull*w);
  if (height <= rows) rows = (unsigned)height;
  else cols = (unsigned)((2ull * rows * w + h - 1) / h);
  str(c, "\x1b[H\x1b[2JImage preview (Esc returns)\r\n");
  char cmd[128];
  if (kitty) {
    c->preview = 1;
    c->preview_id = (unsigned)uv_hrtime() | 1u;
    for (size_t i = 0; i < n; i += 4096) {
      size_t len = n - i > 4096 ? 4096 : n - i;
      int more = i + len < n;
      if (!i)
        snprintf(cmd, sizeof cmd, "\x1b_Ga=T,f=100,q=2,C=1,c=%u,r=%u,i=%u,m=%d;",
                 cols, rows, c->preview_id, more);
      else snprintf(cmd, sizeof cmd, "\x1b_Gm=%d;", more);
      str(c, cmd);
      raw(c, data + i, len);
      str(c, "\x1b\\");
    }
  } else {
    c->preview = 2;
    snprintf(cmd, sizeof cmd, "\x1b]1337;File=inline=1;size=%zu;width=%u;height=%u:",
             n / 4 * 3 - padding, cols, rows);
    str(c, cmd);
    raw(c, data, n);
    str(c, "\x07");
  }
  uv_mutex_unlock(&c->mutex);
  return PANGU_TUI_OK;
}

/* Growable transcript sink; same sanitization rules as append() but keeps
 * '\n' (not "\r\n") and stores no styling. */
static void trec(pangu_tui_chat *c, const char *s, size_t n);
static int tput(pangu_tui_chat *c, const char *s, size_t n) {
  if (c->tlen + n + 1 > c->tcap) {
    size_t cap = c->tcap ? c->tcap * 2 : 4096;
    while (cap < c->tlen + n + 1)
      cap *= 2;
    char *p = realloc(c->tbuf, cap);
    if (!p)
      return 0;
    c->tbuf = p;
    c->tcap = cap;
  }
  memcpy(c->tbuf + c->tlen, s, n);
  c->tlen += n;
  c->tbuf[c->tlen] = 0;
  return 1;
}
static void trec(pangu_tui_chat *c, const char *s, size_t n) {
  c->t_dirty = 1;
  for (size_t p = 0; p < n;) {
    utf8proc_int32_t cp;
    utf8proc_ssize_t k = utf8proc_iterate((const utf8proc_uint8_t *)s + p,
                                          (utf8proc_ssize_t)(n - p), &cp);
    if (k <= 0) {
      tput(c, "?", 1);
      p++;
      continue;
    }
    if (cp == '\n')
      tput(c, "\n", 1);
    else if (cp == '\t')
      tput(c, "    ", 4);
    else if (cp >= 32 && !(cp >= 127 && cp < 160))
      tput(c, s + p, (size_t)k);
    else if (cp != '\r')
      tput(c, "?", 1);
    p += (size_t)k;
  }
}
/* ANSI-aware transcript iteration: tbuf may contain TUI-generated SGR
 * sequences (ESC [ ... final-byte). These occupy zero cells and are skipped
 * by tnext; callers emit them verbatim when redrawing. */
static int t_ansi(const pangu_tui_chat *c, size_t pos) {
  return pos + 1 < c->tlen && c->tbuf[pos] == 0x1b &&
         c->tbuf[pos + 1] == '[';
}
static size_t t_csi_end(const pangu_tui_chat *c, size_t pos) {
  size_t p = pos + 2;
  while (p < c->tlen && !(c->tbuf[p] >= 0x40 && c->tbuf[p] <= 0x7e))
    p++;
  return p < c->tlen ? p + 1 : p;
}
static size_t tnext(const pangu_tui_chat *c, size_t pos) {
  return t_ansi(c, pos) ? t_csi_end(c, pos)
                        : pg_editor_next(c->tbuf, c->tlen, pos);
}
/* True when pos lies inside a CSI parameter/intermediate region (not on
 * its final byte). Used to keep transcript search out of SGR sequences. */
static int t_in_ansi(const pangu_tui_chat *c, size_t pos) {
  for (size_t j = pos; j-- > 0 && pos - j <= 32;) {
    if (c->tbuf[j] == '\n')
      return 0;
    if (c->tbuf[j] != 0x1b)
      continue;
    if (!(j + 1 < c->tlen && c->tbuf[j + 1] == '['))
      return 0;
    for (size_t k = j + 2; k < pos; k++)
      if (c->tbuf[k] >= 0x40 && c->tbuf[k] <= 0x7e)
        return 0; /* sequence already terminated before pos */
    return 1;
  }
  return 0;
}
static void ansi_move(pangu_tui_chat *c, unsigned n, char direction) {
  char b[40];
  if (n) {
    int k = snprintf(b, sizeof b, "\x1b[%u%c", n, direction);
    raw(c, b, (size_t)k);
  }
}
static void erase(pangu_tui_chat *c) {
  str(c, "\r");
  ansi_move(c, c->cursor_row, 'A');
  str(c, "\x1b[J");
  c->cursor_row = 0;
  c->drawn_rows = 0;
}
/* Single-line untrusted display text: whitespace controls become spaces,
 * other control/invalid bytes are dropped or replaced, never interpreted as
 * terminal instructions. */
static void span(pangu_tui_chat *c, const char *s, size_t n) {
  for (size_t p = 0; p < n;) {
    utf8proc_int32_t cp;
    utf8proc_ssize_t k = utf8proc_iterate((const utf8proc_uint8_t *)s + p,
                                          (utf8proc_ssize_t)(n - p), &cp);
    if (k <= 0) {
      str(c, "?");
      p++;
      continue;
    }
    if (cp == '\n' || cp == '\r' || cp == '\t')
      str(c, " ");
    else if (cp >= 32 && !(cp >= 127 && cp < 160))
      raw(c, s + p, (size_t)k);
    p += (size_t)k;
  }
}
/* Write at most max_cells display cells of s, never splitting a grapheme. */
static void clip(pangu_tui_chat *c, const char *s, size_t n,
                 unsigned max_cells) {
  unsigned used = 0;
  for (size_t p = 0; p < n;) {
    size_t next = pg_editor_next(s, n, p);
    unsigned w = pg_editor_width(s + p, next - p);
    if (used + w > max_cells)
      break;
    span(c, s + p, next - p);
    used += w;
    p = next;
  }
}
#define MENU_VISIBLE 5
/* Visible window into the completion items, Pi SelectList.getVisibleRange:
 * centered on the selection, clamped to the item count, plus a scroll
 * indicator row when the window does not cover everything. rows reserves at
 * least three rows for the input window and cursor on tiny terminals. */
typedef struct {
  size_t first, last;
  int scrolled;
} menu_view;
static menu_view menu_window(const pangu_tui_chat *c, unsigned rows) {
  menu_view v = {0, 0, 0};
  if (!c->menu || c->approval_id || !c->menu->count || rows < 4)
    return v;
  size_t cap = rows - 3;
  size_t want = c->menu->count < MENU_VISIBLE ? c->menu->count : MENU_VISIBLE;
  if (want > cap)
    want = cap;
  if (!want)
    return v;
  for (;;) {
    size_t first = c->menu_sel > want / 2 ? c->menu_sel - want / 2 : 0;
    if (first + want > c->menu->count)
      first = c->menu->count > want ? c->menu->count - want : 0;
    size_t last = first + want < c->menu->count ? first + want : c->menu->count;
    int scrolled = first > 0 || last < c->menu->count;
    /* The indicator row must fit inside the reserved cap. */
    if (scrolled && want + 1 > cap && want > 1) {
      want--;
      continue;
    }
    v.first = first;
    v.last = last;
    v.scrolled = scrolled;
    return v;
  }
}
static size_t menu_rows(const pangu_tui_chat *c, unsigned rows) {
  menu_view v = menu_window(c, rows);
  return v.last ? v.last - v.first + (v.scrolled ? 1 : 0) : 0;
}
static void menu_close(pangu_tui_chat *c) {
  pg_tui_completion_result_free(c->menu);
  c->menu = NULL;
  c->menu_sel = 0;
  c->menu_gen++;
}
/* Apply the selected item through the same token replacement as Tab
 * completion. submit!=0 queues the completed '/' command like Enter. */
static int menu_apply(pangu_tui_chat *c, int submit, int submission_busy) {
  if (!c->menu || !c->menu->count)
    return 0;
  pg_tui_completion_item *item = &c->menu->items[c->menu_sel];
  size_t vlen = item->value ? strlen(item->value) : 0;
  pangu_tui_status st = vlen ? pg_editor_complete(c->editor, item->value, vlen)
                             : PANGU_TUI_INVALID;
  int slash = item->value && item->value[0] == '/';
  menu_close(c);
  if (st) {
    append(c, "Completion rejected", 19);
    return 0;
  }
  if (submit && slash)
    return queue(c, submission_busy ? PG_TUI_STEER : PG_TUI_PROMPT);
  render(c);
  return 1;
}
static void draw_menu(pangu_tui_chat *c, unsigned cols, unsigned rows) {
  menu_view v = menu_window(c, rows);
  if (!v.last)
    return;
  size_t count = c->menu->count;
  /* Primary column: slash commands share Pi's 12..32 clamp over the widest
   * visible label, other tokens use the fixed 32-cell default. */
  size_t widest = 0;
  for (size_t i = v.first; i < v.last; i++) {
    const char *d = c->menu->items[i].label ? c->menu->items[i].label
                                           : c->menu->items[i].value;
    size_t n = d ? strlen(d) : 0;
    unsigned w = 0;
    for (size_t p = 0; p < n;) {
      size_t next = pg_editor_next(d, n, p);
      w += pg_editor_width(d + p, next - p);
      p = next;
    }
    if (w > widest)
      widest = w;
  }
  int slash_layout = c->menu->items[c->menu_sel].value &&
                     c->menu->items[c->menu_sel].value[0] == '/';
  unsigned column = slash_layout
                        ? (unsigned)(widest + 2 < 12 ? 12 : widest + 2 > 32 ? 32 : widest + 2)
                        : 32;
  str(c, "\r\n");
  for (size_t i = v.first; i < v.last; i++) {
    pg_tui_completion_item *it = &c->menu->items[i];
    int sel = i == c->menu_sel;
    if (sel)
      str(c, "\x1b[7m");
    str(c, sel ? "→ " : "  ");
    const char *d = it->label ? it->label : it->value;
    size_t dn = d ? strlen(d) : 0;
    if (cols > 40 && it->description && *it->description) {
      unsigned dw = 0;
      for (size_t p = 0; p < dn;) {
        size_t next = pg_editor_next(d, dn, p);
        dw += pg_editor_width(d + p, next - p);
        p = next;
      }
      unsigned maxp = column > 2 ? column - 2 : 1;
      if (dw > maxp) {
        /* clip display to the primary column */
        unsigned used = 0;
        size_t p = 0;
        while (p < dn) {
          size_t next = pg_editor_next(d, dn, p);
          unsigned w = pg_editor_width(d + p, next - p);
          if (used + w > maxp)
            break;
          span(c, d + p, next - p);
          used += w;
          p = next;
        }
      } else {
        span(c, d, dn);
        for (unsigned k = dw; k < column - 2; k++)
          str(c, " ");
      }
      str(c, "  ");
      /* Description gets the rest of the line minus two cells. */
      size_t dn2 = strlen(it->description);
      clip(c, it->description, dn2, cols > column + 4 ? cols - column - 4 : 1);
    } else {
      clip(c, d, dn, cols > 4 ? cols - 4 : 1);
    }
    if (sel)
      str(c, "\x1b[0m");
    if (i + 1 < v.last || v.scrolled)
      str(c, "\r\n");
  }
  if (v.scrolled) {
    char b[48];
    int k = snprintf(b, sizeof b, "  (%u/%u)", (unsigned)(c->menu_sel + 1),
                     (unsigned)count);
    str(c, "\x1b[2m");
    raw(c, b, (size_t)k);
    str(c, "\x1b[0m");
  }
}
typedef struct {
  size_t rows, cursor_row;
  unsigned cursor_col;
} layout;
static layout measure(const char *s, size_t n, size_t cursor, unsigned cols,
                      unsigned initial) {
  layout l = {1, 0, initial};
  size_t row = 0;
  unsigned col = initial;
  for (size_t p = 0; p < n;) {
    size_t next = pg_editor_next(s, n, p);
    unsigned w = pg_editor_width(s + p, next - p);
    if (s[p] != '\n' && col + w >= cols) {
      row++;
      col = 0;
    }
    if (p == cursor) {
      l.cursor_row = row;
      l.cursor_col = col;
    }
    if (s[p] == '\n') {
      row++;
      col = 0;
    } else
      col += w;
    p = next;
  }
  if (cursor == n) {
    l.cursor_row = row;
    l.cursor_col = col;
  }
  l.rows = row + 1;
  return l;
}
/* Draw a bounded visual-row window. Scanning keeps UTF-8/graphemes intact;
 * clipped rows produce no terminal writes, including huge paste/stream tails.
 */
static void window(pangu_tui_chat *c, const char *s, size_t n, unsigned cols,
                   unsigned initial, size_t first, size_t count, size_t lo,
                   size_t hi, const char *prefix) {
  size_t row = 0, shown = first;
  unsigned col = initial;
  if (first == 0 && prefix)
    str(c, prefix);
  for (size_t p = 0; p < n;) {
    size_t next = pg_editor_next(s, n, p);
    unsigned w = pg_editor_width(s + p, next - p);
    if (s[p] != '\n' && col + w >= cols) {
      row++;
      col = 0;
    }
    if (row >= first && row < first + count) {
      while (shown < row) {
        str(c, "\r\n");
        shown++;
      }
      if (s[p] != '\n') {
        if (p >= lo && p < hi)
          str(c, "\x1b[7m");
        raw(c, s + p, next - p);
        if (p >= lo && p < hi)
          str(c, "\x1b[0m");
      }
    }
    if (s[p] == '\n') {
      row++;
      col = 0;
    } else
      col += w;
    p = next;
  }
  while (shown + 1 < first + count) {
    str(c, "\r\n");
    shown++;
  }
}
/* Rows occupied by the bottom block (spinner/search/live/input/menu). */
#include "overlay.inc"
static size_t bottom_rows(pangu_tui_chat *c, const char *s, size_t n,
                        size_t cursor, unsigned cols, unsigned rows,
                        const char *query) {
  layout input = measure(s, n, cursor, cols, 2);
  size_t mrows = menu_rows(c, rows);
  size_t spin = !!c->busy + panel_rows(c,rows,cols,0), search = query ? 1 : 0;
  size_t tsearch = c->tsearch ? 1 : 0;
  size_t picker = c->picker_on && c->pcount
                      ? (c->pcount > 8 ? 8 : c->pcount)
                      : 0;
  size_t reserved = 2 + mrows + spin + tsearch + picker;
  size_t budget = rows > reserved ? rows - reserved : 1;
  if (budget > 12)
    budget = 12;
  size_t first = input.cursor_row >= budget ? input.cursor_row - budget + 1 : 0;
  size_t count = input.rows - first;
  if (count > budget)
    count = budget;
  size_t live_rows = 0;
  if (c->live_length) {
    layout live = measure(c->live, c->live_length, c->live_length, cols, 0);
    size_t need = 1 + count + search + mrows + spin + tsearch + picker;
    size_t avail = rows > need ? rows - need : 0;
    live_rows = avail > 6 ? 6 : avail;
    if (live_rows > live.rows)
      live_rows = live.rows;
  }
  return spin + search + tsearch + picker + live_rows + count + mrows;
}
/* Wrap every transcript line at cols display cells (same rule as window():
 * wrap before a grapheme that would reach the last column). */
static int add_row(pangu_tui_chat *c, size_t index, size_t off, size_t end) {
  if (index == c->wrapped_cap) {
    if (index > SIZE_MAX / sizeof(vrow) / 2)
      return 0;
    size_t cap = index ? index * 2 : 32;
    vrow *rows = realloc(c->wrapped, cap * sizeof *rows);
    if (!rows)
      return 0;
    c->wrapped = rows;
    c->wrapped_cap = cap;
  }
  c->wrapped[index] = (vrow){off, end - off};
  return 1;
}

/* Borrowed until the next wrap. Revisit the final logical line because
 * appended combining marks and escape sequences can change its layout. */
static const vrow *wrap_transcript(pangu_tui_chat *c, unsigned cols, size_t *count) {
  if (c->wrapped_cols != cols) {
    c->wrapped_cols = cols;
    c->complete_rows = c->complete_bytes = 0;
  }
  size_t n = c->complete_rows, pos = c->complete_bytes;
  while (pos <= c->tlen) {
    size_t e = pos;
    while (e < c->tlen && c->tbuf[e] != '\n')
      e++;
    /* Wrap [pos, e). ANSI atoms occupy zero cells but stay in the byte
     * range so draw_row can replay them. */
    size_t rs = pos;
    unsigned col = 0;
    for (size_t p = pos; p < e;) {
      size_t next = tnext(c, p);
      if (next > e)
        next = e;
      if (t_ansi(c, p)) {
        p = next;
        continue;
      }
      unsigned w = pg_editor_width(c->tbuf + p, next - p);
      if (col && col + w >= cols) {
        if (!add_row(c, n++, rs, p))
          return NULL;
        rs = p;
        col = 0;
      }
      col += w;
      p = next;
    }
    if (!add_row(c, n++, rs, e))
      return NULL;
    if (e >= c->tlen)
      break;
    pos = e + 1;
    c->complete_bytes = pos;
    c->complete_rows = n;
  }
  *count = n;
  return c->wrapped;
}
/* Normalized selection rectangle: rows sel_r0..sel_r1, start col sel_c0 on
 * the first row, end col sel_c1 on the last row. */
static void sel_norm(pangu_tui_chat *c) {
  if (c->sel_r1 < c->sel_r0 ||
      (c->sel_r1 == c->sel_r0 && c->sel_c1 < c->sel_c0)) {
    size_t tr = c->sel_r0, tc = c->sel_c0;
    c->sel_r0 = c->sel_r1;
    c->sel_c0 = c->sel_c1;
    c->sel_r1 = tr;
    c->sel_c1 = tc;
  }
}
static int sel_cell(const pangu_tui_chat *c, size_t row, size_t col,
                    size_t w) {
  if (!c->sel_on || (c->sel_r0 == c->sel_r1 && c->sel_c0 == c->sel_c1))
    return 0;
  /* Do not swap the drag anchor while repainting backwards. */
  int reverse = c->sel_r1 < c->sel_r0 ||
                (c->sel_r1 == c->sel_r0 && c->sel_c1 < c->sel_c0);
  size_t first = reverse ? c->sel_r1 : c->sel_r0;
  size_t last = reverse ? c->sel_r0 : c->sel_r1;
  if (row < first || row > last)
    return 0;
  size_t lo = row == first ? (reverse ? c->sel_c1 : c->sel_c0) : 0;
  size_t hi = row == last ? (reverse ? c->sel_c0 : c->sel_c1) : SIZE_MAX;
  return col + w > lo && col < hi;
}
/* Draw one transcript visual row, reverse-videoing the selected search
 * match or mouse selection when they overlap this row. */
static void draw_row(pangu_tui_chat *c, size_t vrow, size_t off, size_t len,
                     unsigned cols) {
  size_t mend = 0, mstart = 0;
  int has_sel = c->tsearch && c->tm_count && c->tq_len;
  if (has_sel) {
    mend = c->tm[c->tm_sel] + c->tq_len;
    mstart = c->tm[c->tm_sel];
    if (mend <= off || mstart >= off + len) {
      has_sel = 0; /* selected match not on this row */
    }
  }
  unsigned col = 0;
  int rev = 0;
  for (size_t p = off; p < off + len;) {
    size_t next = tnext(c, p);
    if (t_ansi(c, p)) {
      raw(c, c->tbuf + p, next - p); /* replay trusted SGR verbatim */
      p = next;
      continue;
    }
    unsigned w = pg_editor_width(c->tbuf + p, next - p);
    if (col + w > cols)
      break;
    int m = (has_sel && p < mend && next > mstart) ||
            sel_cell(c, vrow, col, w);
    if (m != rev) {
      str(c, m ? "\x1b[7m" : "\x1b[0m");
      rev = m;
    }
    span(c, c->tbuf + p, next - p);
    col += w;
    p = next;
  }
  if (rev)
    str(c, "\x1b[0m");
}
/* Draw the transcript viewport: the last trows visual rows ending scroll
 * rows above the bottom. */
static void draw_transcript(pangu_tui_chat *c, unsigned cols, unsigned trows) {
  if (!trows)
    return;
  size_t total = 0;
  const vrow *v = wrap_transcript(c, cols, &total);
  if (!v) {
    while (trows--)
      str(c, "\r\n");
    return;
  }
  size_t max_scroll = total > trows ? total - trows : 0;
  if (c->scroll > max_scroll)
    c->scroll = max_scroll;
  size_t end = total > c->scroll ? total - c->scroll : 0;
  size_t start = end > trows ? end - trows : 0;
  c->view_start = start;
  c->view_end = end;
  for (size_t i = start; i < end; i++) {
    if (c->scroll && i == start) {
      str(c, "\x1b[2m--- scrolled (End returns) ---\x1b[0m");
    } else {
      draw_row(c, i, v[i].off, v[i].len, cols);
    }
    str(c, "\r\n");
  }
  for (size_t i = end - start; i < trows; i++)
    str(c, "\r\n");
}
/* Extract the normalized selection into a malloc'd string and copy it via
 * OSC 52. Selection coordinates are visual rows + display cells. */
static void sel_copy(pangu_tui_chat *c) {
  sel_norm(c);
  unsigned cols = pangu_tui_terminal_columns(c->terminal);
  size_t total = 0;
  const vrow *v = wrap_transcript(c, cols, &total);
  if (!v)
    return;
  size_t cap = 256, n = 0;
  char *out = malloc(cap);
  if (!out) {
    return;
  }
  for (size_t r = c->sel_r0; r <= c->sel_r1 && r < total; r++) {
    if (n + cols + 2 > cap) {
      while (n + cols + 2 > cap)
        cap *= 2;
      char *g = realloc(out, cap);
      if (!g) {
        free(out);
        return;
      }
      out = g;
    }
    size_t lo = r == c->sel_r0 ? c->sel_c0 : 0;
    size_t hi = r == c->sel_r1 ? c->sel_c1 : cols;
    unsigned col = 0;
    for (size_t p = v[r].off; p < v[r].off + v[r].len;) {
      size_t next = tnext(c, p);
      if (t_ansi(c, p)) {
        p = next; /* styling never enters the clipboard */
        continue;
      }
      unsigned w = pg_editor_width(c->tbuf + p, next - p);
      if (col + w > lo && col < hi) {
        size_t bl = next - p;
        if (n + bl + 1 > cap) {
          while (n + bl + 1 > cap)
            cap *= 2;
          char *g = realloc(out, cap);
          if (!g) {
            free(out);
            return;
          }
          out = g;
        }
        memcpy(out + n, c->tbuf + p, bl);
        n += bl;
      }
      col += w;
      p = next;
    }
    if (r < c->sel_r1) {
      out[n++] = '\n';
      out[n] = 0;
    } else
      out[n] = 0;
  }
  if (n) {
    if (clipboard_write(c,out,n)) append(c,"Copied selection",16);
    else append(c,"Copy failed",11);
  }
  free(out);
}
/* Word characters for double-click selection: alnum plus Pi's joiner set. */
static int sel_wordch(unsigned char ch) {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
         (ch >= '0' && ch <= '9') || ch == '_' || ch == '/' || ch == '-' ||
         ch == '+' || ch == '\\' || ch == '~' || ch == '.';
}
/* Double-click: expand the selection to the word under (vr, vc). */
static void sel_word(pangu_tui_chat *c, size_t vr, size_t vc) {
  unsigned cols = pangu_tui_terminal_columns(c->terminal);
  size_t total = 0;
  const vrow *v = wrap_transcript(c, cols, &total);
  if (!v || vr >= total)
    return;
  /* Collect grapheme cell spans on this row, then expand around vc. */
  size_t cap = 64, ng = 0;
  size_t *goff = malloc(cap * sizeof *goff), *glen = malloc(cap * sizeof *glen);
  unsigned *gcol = malloc(cap * sizeof *gcol);
  if (!goff || !glen || !gcol) {
    free(goff);
    free(glen);
    free(gcol);
    return;
  }
  unsigned col = 0;
  for (size_t p = v[vr].off; p < v[vr].off + v[vr].len;) {
    size_t next = tnext(c, p);
    if (t_ansi(c, p)) {
      p = next;
      continue;
    }
    unsigned w = pg_editor_width(c->tbuf + p, next - p);
    if (col + w > cols)
      break;
    if (ng == cap) {
      cap *= 2;
      goff = realloc(goff, cap * sizeof *goff);
      glen = realloc(glen, cap * sizeof *glen);
      gcol = realloc(gcol, cap * sizeof *gcol);
      if (!goff || !glen || !gcol)
        break;
    }
    goff[ng] = p;
    glen[ng] = next - p;
    gcol[ng] = col;
    ng++;
    col += w;
    p = next;
  }
  /* Find grapheme index covering cell vc. */
  size_t hit = ng;
  for (size_t i = 0; i < ng; i++)
    if (vc >= gcol[i] && vc < gcol[i] + pg_editor_width(c->tbuf + goff[i], glen[i])) {
      hit = i;
      break;
    }
  if (hit < ng && goff[hit] < v[vr].off + v[vr].len &&
      !sel_wordch((unsigned char)c->tbuf[goff[hit]]))
    hit = ng; /* clicked non-word: no word selection */
  if (hit < ng) {
    size_t a = hit, b = hit;
    while (a && sel_wordch((unsigned char)c->tbuf[goff[a - 1]]))
      a--;
    while (b + 1 < ng && sel_wordch((unsigned char)c->tbuf[goff[b + 1]]))
      b++;
    c->sel_on = 1;
    c->sel_r0 = c->sel_r1 = vr;
    c->sel_c0 = gcol[a];
    c->sel_c1 = gcol[b] + pg_editor_width(c->tbuf + goff[b], glen[b]);
  }
  free(goff);
  free(glen);
  free(gcol);
}
/* ASCII case-insensitive substring search over tbuf. */
static int ts_match_at(const char *h, size_t hn, const char *n, size_t nn,
                       size_t i) {
  if (i + nn > hn)
    return 0;
  for (size_t j = 0; j < nn; j++) {
    unsigned char a = (unsigned char)h[i + j], b = (unsigned char)n[j];
    if (a >= 'A' && a <= 'Z')
      a += 32;
    if (b >= 'A' && b <= 'Z')
      b += 32;
    if (a != b)
      return 0;
  }
  return 1;
}
static void ts_recalc(pangu_tui_chat *c) {
  c->t_dirty = 1; /* match set changed: repaint highlights */
  c->tm_count = 0;
  c->tm_sel = 0;
  if (!c->tq_len)
    return;
  for (size_t i = 0; i + c->tq_len <= c->tlen; i++) {
    if (t_in_ansi(c, i) || !ts_match_at(c->tbuf, c->tlen, c->tq, c->tq_len, i))
      continue;
    if (c->tm_count == c->tm_cap) {
      size_t cap = c->tm_cap ? c->tm_cap * 2 : 32;
      size_t *g = realloc(c->tm, cap * sizeof *g);
      if (!g)
        return;
      c->tm = g;
      c->tm_cap = cap;
    }
    c->tm[c->tm_count++] = i;
    i += c->tq_len - 1;
  }
}
/* Scroll so the selected match's visual row is centered in the viewport. */
static void ts_jump(pangu_tui_chat *c) {
  if (!c->tm_count)
    return;
  size_t target = c->tm[c->tm_sel];
  unsigned cols = pangu_tui_terminal_columns(c->terminal),
           rows = pangu_tui_terminal_rows(c->terminal);
  size_t qn, en;
  const char *qs = pg_editor_search_query(c->editor, &qn, NULL);
  const char *es = pg_editor_text(c->editor, &en);
  size_t brows = bottom_rows(c, es, en, pg_editor_cursor(c->editor), cols,
                           rows, qs ? qs : "");
  unsigned trows = rows > brows ? (unsigned)(rows - brows) : 1;
  size_t total = 0;
  const vrow *v = wrap_transcript(c, cols, &total);
  if (!v)
    return;
  /* Find the visual row containing the match offset. */
  size_t row = 0;
  for (size_t i = 0; i < total; i++) {
    if (v[i].off <= target && target < v[i].off + v[i].len + 1) {
      row = i;
      break;
    }
    row = i;
  }
  size_t max_scroll = total > trows ? total - trows : 0;
  size_t want = total > row + trows / 2 ? total - row - trows / 2 : 0;
  c->scroll = want > max_scroll ? max_scroll : want;
}
/* Prompt boundaries: user messages are recorded with the view layer's
 * "You: " role prefix at the start of a transcript line. */
#define PROMPT_PREFIX "You: "
static int at_prompt(const pangu_tui_chat *c, size_t pos) {
  return pos == 0 || c->tbuf[pos - 1] == '\n';
}
/* Jump the viewport to the prompt before/after the current top line.
 * direction: -1 previous, +1 next. Returns 1 when the scroll moved. */
static int prompt_jump(pangu_tui_chat *c, int direction) {
  size_t plen = sizeof(PROMPT_PREFIX) - 1;
  /* Collect prompt offsets. */
  size_t cap = 16, n = 0;
  size_t *offs = malloc(cap * sizeof *offs);
  if (!offs)
    return 0;
  for (size_t i = 0; i + plen <= c->tlen; i++) {
    if (!at_prompt(c, i) || memcmp(c->tbuf + i, PROMPT_PREFIX, plen))
      continue;
    if (n == cap) {
      cap *= 2;
      size_t *g = realloc(offs, cap * sizeof *g);
      if (!g) {
        free(offs);
        return 0;
      }
      offs = g;
    }
    offs[n++] = i;
  }
  if (!n) {
    free(offs);
    return 0;
  }
  /* Current viewport top visual row -> byte offset. */
  unsigned cols = pangu_tui_terminal_columns(c->terminal),
           rows = pangu_tui_terminal_rows(c->terminal);
  size_t qn, en;
  const char *qs = pg_editor_search_query(c->editor, &qn, NULL);
  const char *es = pg_editor_text(c->editor, &en);
  size_t brows = bottom_rows(c, es, en, pg_editor_cursor(c->editor), cols,
                           rows, qs ? qs : "");
  unsigned trows = rows > brows ? (unsigned)(rows - brows) : 1;
  size_t total = 0;
  const vrow *v = wrap_transcript(c, cols, &total);
  if (!v) {
    free(offs);
    return 0;
  }
  size_t end = total > c->scroll ? total - c->scroll : 0;
  size_t top = end > trows ? end - trows : 0;
  size_t top_off = top < total ? v[top].off : c->tlen;
  /* Find the prompt nearest the viewport top in the requested direction. */
  size_t pick = (size_t)-1;
  if (direction < 0) {
    for (size_t i = 0; i < n; i++)
      if (offs[i] < top_off)
        pick = i;
      else
        break;
    if (pick == (size_t)-1 && n)
      pick = 0; /* already above the first prompt: stay */
  } else {
    for (size_t i = n; i-- > 0;)
      if (offs[i] > top_off) {
        pick = i;
        break;
      }
    if (pick == (size_t)-1)
      pick = n - 1;
  }
  size_t target = offs[pick];
  /* Scroll so the prompt's visual row sits one row below the top. */
  total = 0;
  v = wrap_transcript(c, cols, &total);
  if (!v) {
    free(offs);
    return 0;
  }
  size_t row = 0;
  for (size_t i = 0; i < total; i++) {
    if (v[i].off <= target && target < v[i].off + v[i].len + 1) {
      row = i;
      break;
    }
    row = i;
  }
  free(offs);
  size_t max_scroll = total > trows ? total - trows : 0;
  /* Want the prompt row at viewport row 1 (leave room for context above). */
  size_t want = total > row + 1 ? total - row - 1 : 0;
  size_t ns = want > max_scroll ? max_scroll : want;
  if (ns == c->scroll)
    return 0;
  c->scroll = ns;
  return 1;
}
/* Feed one key event while the transcript search overlay is open.
 * Returns 1 when consumed. */
static int ts_feed(pangu_tui_chat *c, const uint8_t *d, size_t n) {
  if (pangu_tui_matches_key(d, n, "escape")) {
    c->tsearch = 0;
    render(c);
    return 1;
  }
  if (pangu_tui_matches_key(d, n, "enter") ||
      pangu_tui_matches_key(d, n, "ctrl+g")) {
    if (c->tm_count) {
      c->tm_sel = (c->tm_sel + 1) % c->tm_count;
      c->t_dirty = 1;
      ts_jump(c);
    }
    render(c);
    return 1;
  }
  if (pangu_tui_matches_key(d, n, "shift+enter") ||
      pangu_tui_matches_key(d, n, "ctrl+shift+g")) {
    if (c->tm_count) {
      c->tm_sel = c->tm_sel ? c->tm_sel - 1 : c->tm_count - 1;
      c->t_dirty = 1;
      ts_jump(c);
    }
    render(c);
    return 1;
  }
  if (pangu_tui_matches_key(d, n, "ctrl+u")) {
    c->tq_len = 0;
    if (c->tq)
      c->tq[0] = 0;
    ts_recalc(c);
    render(c);
    return 1;
  }
  if (pangu_tui_matches_key(d, n, "backspace")) {
    if (c->tq_len) {
      /* Trim one UTF-8 sequence: back over continuation bytes. */
      size_t p = c->tq_len - 1;
      while (p && ((unsigned char)c->tq[p] & 0xC0) == 0x80)
        p--;
      c->tq_len = p;
      c->tq[c->tq_len] = 0;
      ts_recalc(c);
      render(c);
    }
    return 1;
  }
  /* Append printable UTF-8 to the query. */
  for (size_t p = 0; p < n;) {
    utf8proc_int32_t cp;
    utf8proc_ssize_t k = utf8proc_iterate((const utf8proc_uint8_t *)d + p,
                                          (utf8proc_ssize_t)(n - p), &cp);
    if (k <= 0) {
      p++;
      continue;
    }
    if (cp >= 32 && !(cp >= 127 && cp < 160) && cp != 0x7F) {
      if (c->tq_len + (size_t)k + 1 > c->tq_cap) {
        size_t cap = c->tq_cap ? c->tq_cap * 2 : 64;
        while (cap < c->tq_len + (size_t)k + 1)
          cap *= 2;
        char *g = realloc(c->tq, cap);
        if (!g)
          return 1;
        c->tq = g;
        c->tq_cap = cap;
      }
      memcpy(c->tq + c->tq_len, d + p, (size_t)k);
      c->tq_len += (size_t)k;
      c->tq[c->tq_len] = 0;
    }
    p += (size_t)k;
  }
  ts_recalc(c);
  render(c);
  return 1;
}
void pg_tui_chat_batch(pangu_tui_chat *c, int begin) {
  uv_mutex_lock(&c->mutex);
  /* Scrollback terminals emit lines directly. Only defer viewport paints. */
  c->batching = begin && c->alt;
  if (!begin && c->alt)
    render(c);
  uv_mutex_unlock(&c->mutex);
}

static void render(pangu_tui_chat *c) {
  if (!c->started || c->preview || c->batching)
    return;
  c->painting = 1;
  pangu_tui_editor *editor = c->overlay && !c->approval_id ? c->overlay->editor : c->editor;
  size_t n;
  const char *s = pg_editor_text(editor, &n);
  size_t cursor = pg_editor_cursor(editor);
  unsigned cols = pangu_tui_terminal_columns(c->terminal),
           rows = pangu_tui_terminal_rows(c->terminal);
  if (cols < 4)
    cols = 4;
  if (rows < 4)
    rows = 4;
  size_t query_length;
  int matched;
  const char *query = pg_editor_search_query(editor, &query_length, &matched);
  if (c->alt) {
    /* Viewport repaint only when the transcript, scroll offset, size, or
     * bottom-block boundary changed; otherwise jump straight to the bottom
     * block and redraw it (spinner ticks stay cheap). */
    size_t brows = bottom_rows(c, s, n, cursor, cols, rows, query);
    unsigned trows = rows > brows ? (unsigned)(rows - brows) : 0;
    int fresh = c->t_dirty || c->scroll != c->scroll_drawn ||
                brows != c->brows_drawn || cols != c->alt_cols ||
                rows != c->alt_rows || !c->alt_rows;
    if (fresh) {
      str(c, "\x1b[H\x1b[2J");
      draw_transcript(c, cols, trows);
    } else {
      char b[32];
      int k = snprintf(b, sizeof b, "\x1b[%u;1H", trows + 1);
      if (k > 0)
        raw(c, b, (size_t)k);
    }
    c->t_dirty = 0;
    c->scroll_drawn = c->scroll;
    c->brows_drawn = brows;
    c->alt_cols = cols;
    c->alt_rows = rows;
    c->cursor_row = 0;
    c->drawn_rows = 0;
  } else {
    erase(c);
  }
  /* Pi working indicator: braille spinner + hint while the agent runs. */
  size_t spin_rows = !!c->busy + panel_rows(c,rows,cols,1);
  if (c->busy) {
    static const char frames[] = "⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏";
    str(c, "\x1b[2m");
    raw(c, frames + 3 * (c->spin % 10), 3);
    str(c, " working (esc to interrupt)\x1b[0m");
    str(c, "\r\n");
  }
  size_t search_rows = query ? 1 : 0;
  if (query) {
    const char *prefix = matched || !query_length ? "Search: " : "No match: ";
    /* Keep multiline queries on one status line, as Codex display_query does.
     * Only display bytes change; matching uses the original newline. */
    char *display = query_length <= (SIZE_MAX - 1) / 3
                        ? malloc(query_length * 3 + 1) : NULL;
    size_t length = 0;
    if (display) {
      for (size_t i = 0; i < query_length; ++i) {
        if (query[i] == '\n') {
          memcpy(display + length, "↵", 3);
          length += 3;
        } else
          display[length++] = query[i];
      }
      display[length] = 0;
    }
    unsigned initial = (unsigned)strlen(prefix);
    layout q = measure(display ? display : "", length, length, cols, initial);
    window(c, display ? display : "", length, cols, initial, q.rows - 1, 1,
           0, 0, prefix);
    free(display);
    str(c, "\r\n");
  }
  if (c->tsearch) {
    char counter[64] = "";
    if (c->tm_count)
      snprintf(counter, sizeof counter, " (%zu/%zu)", c->tm_sel + 1, c->tm_count);
    static const char label[] = "Transcript search: ";
    size_t fixed = sizeof label - 1 + strlen(counter);
    str(c, "\x1b[2m");
    clip(c, label, sizeof label - 1, cols);
    if (cols > fixed) clip(c, c->tq, c->tq_len, (unsigned)(cols - fixed));
    if (cols >= fixed) str(c, counter);
    str(c, "\x1b[0m\r\n");
  }
  /* Modal picker list above the input window. */
  if (c->picker_on && c->pcount) {
    size_t first = c->psel >= 8 ? c->psel - 7 : 0;
    for (size_t i = first; i < c->pcount && i < first + 8; i++) {
      if (i == c->psel)
        str(c, "\x1b[7m");
      str(c, i == c->psel ? "> " : "  ");
      clip(c, c->pitems[i].text, c->pitems[i].length,
           cols > 2 ? cols - 2 : 1);
      if (i == c->psel)
        str(c, "\x1b[0m");
      str(c, "\r\n");
    }
  }
  layout input = measure(s, n, cursor, cols, 2);
  size_t mrows = menu_rows(c, rows);
  size_t tsearch_rows = c->tsearch ? 1 : 0;
  size_t picker_rows = c->picker_on && c->pcount
                           ? (c->pcount > 8 ? 8 : c->pcount)
                           : 0;
  size_t reserved = 2 + mrows + spin_rows + tsearch_rows + picker_rows;
  size_t budget = rows > reserved ? rows - reserved : 1;
  if (budget > 12)
    budget = 12;
  size_t first = input.cursor_row >= budget ? input.cursor_row - budget + 1 : 0;
  size_t count = input.rows - first;
  if (count > budget)
    count = budget;
  size_t live_rows = 0;
  if (c->live_length) {
    layout live = measure(c->live, c->live_length, c->live_length, cols, 0);
    size_t need = 1 + count + search_rows + mrows + spin_rows + tsearch_rows +
                  picker_rows;
    size_t avail = rows > need ? rows - need : 0;
    live_rows = avail;
    if (live_rows > 6)
      live_rows = 6;
    if (live_rows > live.rows)
      live_rows = live.rows;
    window(c, c->live, c->live_length, cols, 0, live.rows - live_rows,
           live_rows, 0, 0, NULL);
    if (live_rows)
      str(c, "\r\n");
  }
  size_t anchor = pg_editor_anchor(editor),
         lo = anchor < cursor ? anchor : cursor,
         hi = anchor > cursor ? anchor : cursor;
  const char *prompt = c->busy ? "+ " : "> ";
  if (c->theme == THEME_LIGHT)
    prompt = c->busy ? "\x1b[35m+ \x1b[0m" : "\x1b[34m> \x1b[0m";
  if (c->theme == THEME_DARK)
    prompt = c->busy ? "\x1b[93m+ \x1b[0m" : "\x1b[96m> \x1b[0m";
  window(c, s, n, cols, 2, first, count, lo, hi, prompt);
  draw_menu(c, cols, rows);
  size_t cr = spin_rows + search_rows + tsearch_rows + picker_rows +
                  live_rows + input.cursor_row - first,
         total = spin_rows + search_rows + tsearch_rows + picker_rows +
                 live_rows + count + mrows;
  ansi_move(c, (unsigned)(total - 1 - cr), 'A');
  str(c, "\r");
  ansi_move(c, input.cursor_col, 'C');
  c->cursor_row = (unsigned)cr;
  c->drawn_rows = (unsigned)total;
  flush_frame(c);
  c->painting = 0;
}
static void append(pangu_tui_chat *c, const char *s, size_t n) {
  if (!c->started)
    return;
  if (c->alt) {
    /* Viewport mode: transcript only; render() repaints the screen. */
    trec(c, s, n);
    trec(c, "\n", 1);
    render(c);
    return;
  }
  erase(c);
  trec(c, s, n);
  /* Never interpret model/tool output as terminal instructions. */
  for (size_t p = 0; p < n;) {
    utf8proc_int32_t cp;
    utf8proc_ssize_t k = utf8proc_iterate((const utf8proc_uint8_t *)s + p,
                                          (utf8proc_ssize_t)(n - p), &cp);
    if (k <= 0) {
      str(c, "?");
      p++;
      continue;
    }
    if (cp == '\n')
      str(c, "\r\n");
    else if (cp == '\t')
      str(c, "    ");
    else if (cp >= 32 && !(cp >= 127 && cp < 160))
      raw(c, s + p, (size_t)k);
    else if (cp != '\r')
      str(c, "?");
    p += (size_t)k;
  }

  str(c, "\r\n");
  trec(c, "\n", 1);
  render(c);
}
static int queue(pangu_tui_chat *c, pg_tui_input_kind kind) {
  size_t n;
  const char *s = pg_editor_text(c->editor, &n);
  if (!n)
    return 1;
  if (n == 5 && !memcmp(s, "/quit", 5)) {
    c->quit = c->cancel = 1;
    return 1;
  }
  if (n == 5 && !memcmp(s, "/copy", 5)) {
    copy_clipboard(c);
    pg_editor_set(c->editor, "", 0);
    render(c);
    return 1;
  }
  if (!c->host_preferences && ((n >= 6 && !memcmp(s, "/theme", 6) && (n == 6 || s[6] == ' ')) ||
      (n >= 5 && !memcmp(s, "/keys", 5) && (n == 5 || s[5] == ' ')))) {
    const char *msg;
    if (s[1] == 't') {
      static const char *names[] = {"default", "light", "dark", "mono"};
      unsigned i = 0;
      if (n == 6) i = c->theme;
      else while (i < 4 && (n - 7 != strlen(names[i]) ||
                             memcmp(s + 7, names[i], n - 7))) i++;
      if (i < 4) {
        c->theme = i;
        msg = names[i];
        append(c, "Terminal theme:", 15);
      } else msg = "Usage: /theme default|light|dark|mono";
    } else {
      int valid = 1;
      if (n == 10 && !memcmp(s + 6, "ctrl", 4)) c->ctrl_follow = 1;
      else if (n == 9 && !memcmp(s + 6, "alt", 3)) c->ctrl_follow = 0;
      else if (n != 5) valid = 0;
      msg = !valid ? "Usage: /keys alt|ctrl" :
            c->ctrl_follow ? "Follow-up: Ctrl+Enter" : "Follow-up: Alt+Enter";
    }
    pg_editor_set(c->editor, "", 0);
    append(c, msg, strlen(msg));
    return 1;
  }
  if (n == 5 && !memcmp(s, "/help", 5)) {
    static const char help[] =
        "Keys: Enter send/steer | Shift+Enter newline | "
        "Ctrl+C cancel/close | Ctrl+D quit | Ctrl+Z undo | Alt+Z redo | "
        "Ctrl+P/N history | Ctrl+R search history | Ctrl+Shift+F search "
        "transcript | Tab complete | PgUp/PgDn scroll | Shift+PgUp/PgDn "
        "half page | Home/End top/bottom | Ctrl+Home/End | Ctrl+Up/Down "
        "prompt jump | mouse wheel scroll, drag select (copies), double-click "
        "word | /copy clipboard\n"
        "Commands: /tree /switch ID /branch ID /reset /handoff TEXT "
        "/new PATH /open PATH /reopen /commands /retry /tasks /task status|cancel|retry|resume ID "
        "/theme default|light|dark|mono /keys alt|ctrl /image /tools [default|off|NAME ...] /expand /fold /name TITLE /model PROVIDER ID /thinking off|minimal|low|medium|high|xhigh "
        "/queues /clear-queue steer|follow-up "
        "/extensions [reload | install|enable|disable|remove NAME | config NAME JSON] "
        "/compact [keep] /usage /resources /reload /help /quit";
    append(c, help, sizeof(help) - 1);
    const char *follow = c->ctrl_follow ? "Follow-up: Ctrl+Enter" : "Follow-up: Alt+Enter";
    append(c, follow, strlen(follow));
    pg_editor_set(c->editor, "", 0);
    return 1;
  }
  if (!enqueue_locked(c, s, n, kind))
    return 0;
  pg_editor_set(c->editor, "", 0);
  return 1;
}
/* Shared tail of queue()/inject: copy text into the input FIFO, record
 * history and echo the submission to the transcript. */
static int enqueue_locked(pangu_tui_chat *c, const char *s, size_t n,
                          pg_tui_input_kind kind) {
  command *q = calloc(1, sizeof *q);
  if (!q)
    return 0;
  q->input.text = malloc(n + 1);
  if (!q->input.text) {
    free(q);
    return 0;
  }
  memcpy(q->input.text, s, n);
  q->input.text[n] = 0;
  q->input.length = n;
  q->input.kind = kind;
  if (pg_editor_history_add(c->editor, s, n) != PANGU_TUI_OK) {
    free(q->input.text);
    free(q);
    return 0;
  }
  if (c->tail)
    c->tail->next = q;
  else
    c->head = q;
  c->tail = q;
  append(c, s, n);
  return 1;
}
static void feed_locked(pangu_tui_chat *c, const uint8_t *d, size_t n,
                        int paste, int submission_busy, int more_text) {
  if (!n && !paste) {
    c->quit = c->cancel = 1;
    return;
  }
  if (c->preview) {
    if (!paste && (pangu_tui_matches_key(d,n,"escape") ||
                   pangu_tui_matches_key(d,n,"ctrl+c") ||
                   pangu_tui_matches_key(d,n,"enter"))) {
      end_preview(c);
      render(c);
    }
    return;
  }
  pg_edit_action action;
  if (!paste && n == 1 && d[0] >= 32 && d[0] < 127 &&
      !c->menu && !c->picker_on && !c->tsearch) {
    action = pg_editor_key(c->editor, d, n);
    if (more_text && c->alt && !c->busy && action == PG_EDIT_CHANGED &&
        !pg_editor_search_query(c->editor, NULL, NULL))
      return;
    erase(c);
    goto finish_edit;
  }
  erase(c);
  /* Completion menu keys, Pi editor autocomplete mode: Up/Down wrap the
   * selection, Tab applies, Enter applies and submits '/' commands,
   * Escape/Ctrl+C only close the menu. All other input edits normally and
   * re-requests suggestions on the next poll. */
  if (c->menu && !paste) {
    size_t mc = c->menu->count;
    if (pangu_tui_matches_key(d, n, "up")) {
      c->menu_sel = c->menu_sel ? c->menu_sel - 1 : mc - 1;
      render(c);
      return;
    }
    if (pangu_tui_matches_key(d, n, "down")) {
      c->menu_sel = c->menu_sel + 1 == mc ? 0 : c->menu_sel + 1;
      render(c);
      return;
    }
    if (pangu_tui_matches_key(d, n, "tab")) {
      menu_apply(c, 0, submission_busy);
      return;
    }
    if (pangu_tui_matches_key(d, n, "enter") ||
        pangu_tui_matches_key(d, n, "ctrl+m")) {
      menu_apply(c, 1, submission_busy);
      return;
    }
    if (pangu_tui_matches_key(d, n, "escape") ||
        pangu_tui_matches_key(d, n, "ctrl+c")) {
      menu_close(c);
      render(c);
      return;
    }
  }
  /* Modal picker: consumes every key while open. */
  if (c->picker_on && !paste) {
    if (pangu_tui_matches_key(d, n, "up") ||
        pangu_tui_matches_key(d, n, "k")) {
      c->psel = c->psel ? c->psel - 1 : c->pcount - 1;
      render(c);
      return;
    }
    if (pangu_tui_matches_key(d, n, "down") ||
        pangu_tui_matches_key(d, n, "j")) {
      c->psel = c->psel + 1 == c->pcount ? 0 : c->psel + 1;
      render(c);
      return;
    }
    if (pangu_tui_matches_key(d, n, "enter") ||
        pangu_tui_matches_key(d, n, "ctrl+m")) {
      if (c->pcount) {
        c->presult = c->pitems[c->psel].value;
        c->presult_set = 1;
      }
      picker_close(c);
      render(c);
      return;
    }
    if (pangu_tui_matches_key(d, n, "escape") ||
        pangu_tui_matches_key(d, n, "ctrl+c")) {
      picker_close(c);
      render(c);
      return;
    }
    return; /* all other keys consumed by the modal */
  }
  /* Transcript search overlay (Pi ctrl+shift+f): captures all keys while
   * open; ctrl+shift+f toggles it closed too. */
  if (c->alt && !paste && c->tsearch) {
    if (pangu_tui_matches_key(d, n, "ctrl+shift+f")) {
      c->tsearch = 0;
      render(c);
      return;
    }
    ts_feed(c, d, n);
    return;
  }
  if (c->alt && !paste && pangu_tui_matches_key(d, n, "ctrl+shift+f")) {
    c->tsearch = 1;
    c->tm_count = 0;
    c->tm_sel = 0;
    ts_recalc(c);
    render(c);
    return;
  }
  /* SGR mouse (alt-screen): wheel scrolls the transcript viewport. Other
   * button/motion events are consumed so they never reach the editor. */
  if (c->alt && !paste && n > 6 && d[0] == 0x1b && d[1] == '[' && d[2] == '<') {
    size_t p = 3, cb = 0, cx = 0, cy = 0;
    int field = 0;
    for (; p < n && d[p] != 'M' && d[p] != 'm'; p++) {
      unsigned char ch = d[p];
      if (ch >= '0' && ch <= '9') {
        unsigned v = ch - '0';
        if (field == 0) cb = cb * 10 + v;
        else if (field == 1) cx = cx * 10 + v;
        else cy = cy * 10 + v;
      } else if (ch == ';')
        field++;
      else
        break;
    }
    if (p < n && (d[p] == 'M' || d[p] == 'm') && field == 2) {
      int press = d[p] == 'M', release = d[p] == 'm';
      int btn = (int)(cb & 3), motion = (cb & 32) != 0;
      /* Wheel up/down are button codes 64/65; motion adds 32, SGR press
       * ends with 'M' and release with 'm'. */
      if ((cb & 0x43) == 64 || (cb & 0x43) == 65) {
        int down = (cb & 1);
        size_t step = pangu_tui_terminal_rows(c->terminal) / 3;
        if (!step)
          step = 1;
        if (down)
          c->scroll = c->scroll > step ? c->scroll - step : 0;
        else
          c->scroll += step;
        render(c);
        return;
      }
      /* Left-button drag selects transcript text (Pi alt-screen selection). */
      if (btn == 0) {
        unsigned cols = pangu_tui_terminal_columns(c->terminal);
        size_t qn, en;
        const char *qs = pg_editor_search_query(c->editor, &qn, NULL);
        const char *es = pg_editor_text(c->editor, &en);
        size_t brows = bottom_rows(c, es, en, pg_editor_cursor(c->editor),
                                 cols, pangu_tui_terminal_rows(c->terminal),
                                 qs ? qs : "");
        unsigned trows = pangu_tui_terminal_rows(c->terminal) > brows
                             ? (unsigned)(pangu_tui_terminal_rows(c->terminal) - brows)
                             : 0;
        /* cy is 1-based; transcript occupies screen rows 0..trows-1. */
        if (cy >= 1 && cy <= trows && cx >= 1 && cx <= cols &&
            cy - 1 < c->view_end - c->view_start) {
          size_t vr = c->view_start + (cy - 1);
          size_t vc = cx - 1;
          uint64_t now = uv_hrtime();
          int dbl = c->click_at && now - c->click_at < 500000000 &&
                    vr == c->click_r && vc == c->click_c;
          c->click_at = now;
          c->click_r = vr;
          c->click_c = vc;
          if (press && !motion && dbl) {
            sel_word(c, vr, vc);
          } else if (press && !motion) {
            c->sel_on = 1;
            c->sel_r0 = c->sel_r1 = vr;
            c->sel_c0 = c->sel_c1 = vc;
          } else if (motion && c->sel_on) {
            c->sel_r1 = vr;
            c->sel_c1 = vc;
          } else if (release && c->sel_on) {
            c->sel_r1 = vr;
            c->sel_c1 = vc;
            sel_copy(c);
            c->sel_on = 0;
          } else
            return;
          c->t_dirty = 1;
          render(c);
        } else if (release && c->sel_on) {
          c->sel_on = 0;
          c->t_dirty = 1;
          render(c);
        }
        return;
      }
      return;
    }
  }
  /* Alt-screen viewport scrolling: PgUp/PgDn page, Home/End jump. */
  if (c->alt && !paste) {
    unsigned rows = pangu_tui_terminal_rows(c->terminal);
    size_t page = rows > 4 ? rows - 4 : 1;
    int half = pangu_tui_matches_key(d, n, "shift+pageup") ||
               pangu_tui_matches_key(d, n, "shift+pagedown");
    size_t step = half ? (page + 1) / 2 : page;
    if (pangu_tui_matches_key(d, n, "pageup") ||
        pangu_tui_matches_key(d, n, "shift+pageup")) {
      c->scroll += step;
      render(c);
      return;
    }
    if (pangu_tui_matches_key(d, n, "pagedown") ||
        pangu_tui_matches_key(d, n, "shift+pagedown")) {
      c->scroll = c->scroll > step ? c->scroll - step : 0;
      render(c);
      return;
    }
    if (pangu_tui_matches_key(d, n, "home")) {
      c->scroll = (size_t)-1; /* clamped to max in draw_transcript */
      render(c);
      return;
    }
    if (pangu_tui_matches_key(d, n, "end") ||
        pangu_tui_matches_key(d, n, "ctrl+end")) {
      c->scroll = 0;
      render(c);
      return;
    }
    if (pangu_tui_matches_key(d, n, "ctrl+up") ||
        pangu_tui_matches_key(d, n, "ctrl+shift+up")) {
      if (prompt_jump(c, -1))
        render(c);
      return;
    }
    if (pangu_tui_matches_key(d, n, "ctrl+down") ||
        pangu_tui_matches_key(d, n, "ctrl+shift+down")) {
      if (prompt_jump(c, 1))
        render(c);
      return;
    }
    if (pangu_tui_matches_key(d, n, "ctrl+home")) {
      c->scroll = (size_t)-1;
      render(c);
      return;
    }
  }
  if (paste) {
    if (c->menu)
      menu_close(c);
    action = pg_editor_insert(c->editor, (const char *)d, n) == PANGU_TUI_OK
                 ? PG_EDIT_CHANGED
                 : PG_EDIT_ERROR;
  } else if (!pg_editor_search_query(c->editor, NULL, NULL) &&
           pangu_tui_matches_key(d, n, c->ctrl_follow ? "ctrl+enter" : "alt+enter")) {
    action = queue(c, PG_TUI_FOLLOW_UP) ? PG_EDIT_CHANGED : PG_EDIT_ERROR;
  } else {
    action = pg_editor_key(c->editor, d, n);
    if (action == PG_EDIT_SUBMIT) {
      if (!queue(c, submission_busy ? PG_TUI_STEER : PG_TUI_PROMPT))
        action = PG_EDIT_ERROR;
    } else if (action == PG_EDIT_CANCEL) {
      if (c->busy)
        c->cancel = c->defer_input = 1;
      else if (!pangu_tui_matches_key(d, n, "escape"))
        c->quit = 1;
    } else if (action == PG_EDIT_EOF)
      c->quit = c->cancel = 1;
    else if (action == PG_EDIT_COMPLETE) {
      c->completion = 1;
      c->completion_explicit = 1;
    }
  }
  /* Pi updateAutocomplete: an edited draft refreshes the open menu on the
   * next owner-thread poll. */
  if (c->menu && action == PG_EDIT_CHANGED) {
    c->completion = 1;
    c->completion_explicit = 0;
  }
finish_edit:
  if (action == PG_EDIT_ERROR)
    append(
        c, "Input rejected (invalid UTF-8/control or allocation failure)",
        sizeof("Input rejected (invalid UTF-8/control or allocation failure)") -
            1);
  render(c);
}
pangu_tui_status pangu_tui_chat_approval_open(pangu_tui_chat *c, uint64_t id) {
  if (!c || !id) return PANGU_TUI_INVALID;
  uv_mutex_lock(&c->mutex);
  pangu_tui_status st = c->approval_id && c->approval_id != id
                           ? PANGU_TUI_INVALID : PANGU_TUI_OK;
  if (!st && !c->approval_id) {
    c->approval_id = id;
    c->approval_choice = c->quit ? 3 : 0;
    if (c->menu)
      menu_close(c);
  }
  uv_mutex_unlock(&c->mutex);
  return st;
}
int pangu_tui_chat_approval_choice(pangu_tui_chat *c, uint64_t id) {
  if (!c) return 0;
  uv_mutex_lock(&c->mutex);
  int choice = c->approval_id == id ? c->approval_choice : 0;
  uv_mutex_unlock(&c->mutex);
  return choice;
}
void pangu_tui_chat_approval_close(pangu_tui_chat *c, uint64_t id) {
  if (!c) return;
  uv_mutex_lock(&c->mutex);
  if (c->approval_id == id) {
    c->approval_id = 0;
    c->approval_choice = 0;
  }
  uv_mutex_unlock(&c->mutex);
}
/* Picker items own their text copies; open replaces any active picker. */
static void picker_clear(pangu_tui_chat *c) {
  for (size_t i = 0; i < c->pcount; i++)
    free((char *)c->pitems[i].text); /* owned copy; API field is const */
  free(c->pitems);
  c->pitems = NULL;
  c->pcount = c->psel = 0;
  c->picker_on = 0;
  /* presult survives close so the owner can take() the confirmed value. */
}
static void picker_close(pangu_tui_chat *c) {
  picker_clear(c);
}
pangu_tui_status pangu_tui_chat_picker_open(pangu_tui_chat *c,
                                            const pg_tui_picker_item *items,
                                            size_t count) {
  if (!c || (!items && count))
    return PANGU_TUI_INVALID;
  uv_mutex_lock(&c->mutex);
  if (c->approval_id) {
    uv_mutex_unlock(&c->mutex);
    return PANGU_TUI_INVALID;
  }
  picker_clear(c);
  c->presult_set = 0;
  if (count) {
    c->pitems = calloc(count, sizeof *c->pitems);
    if (!c->pitems) {
      uv_mutex_unlock(&c->mutex);
      return PANGU_TUI_NOMEM;
    }
    for (size_t i = 0; i < count; i++) {
      c->pitems[i].value = items[i].value;
      c->pitems[i].length = items[i].length;
      char *t = malloc(items[i].length + 1);
      if (!t) {
        c->pcount = i;
        picker_clear(c);
        uv_mutex_unlock(&c->mutex);
        return PANGU_TUI_NOMEM;
      }
      memcpy(t, items[i].text, items[i].length);
      t[items[i].length] = 0;
      c->pitems[i].text = t;
      c->pitems[i].length = items[i].length;
    }
    c->pcount = count;
    c->psel = 0;
    c->picker_on = 1;
    if (c->menu)
      menu_close(c);
  }
  if (c->picker_on)
    render(c);
  uv_mutex_unlock(&c->mutex);
  return PANGU_TUI_OK;
}
int pangu_tui_chat_picker_active(const pangu_tui_chat *c) {
  return c && c->picker_on;
}
int pangu_tui_chat_picker_take(pangu_tui_chat *c, uint64_t *value) {
  if (!c || !value)
    return 0;
  uv_mutex_lock(&c->mutex);
  int ok = c->presult_set;
  if (ok) {
    *value = c->presult;
    c->presult_set = 0;
  }
  uv_mutex_unlock(&c->mutex);
  return ok;
}
void pangu_tui_chat_picker_close(pangu_tui_chat *c) {
  if (!c)
    return;
  uv_mutex_lock(&c->mutex);
  picker_clear(c);
  uv_mutex_unlock(&c->mutex);
}
typedef struct {
  pangu_tui_editor *editor;
  pangu_tui_status status;
} history_import;
static pangu_tui_status history_entry(void *ctx, const char *text, size_t n) {
  history_import *h = ctx;
  if (!h->status)
    h->status = pg_editor_history_add(h->editor, text, n);
  return h->status;
}
pangu_tui_status pangu_tui_chat_import_history(pangu_tui_chat *c,
                                               pg_tui_history_source source,
                                               void *ctx) {
  if (!c || !source)
    return PANGU_TUI_INVALID;
  uv_mutex_lock(&c->mutex);
  int started = c->started;
  uv_mutex_unlock(&c->mutex);
  if (started)
    return PANGU_TUI_INVALID;
  history_import h = {.editor = pg_editor_create()};
  if (!h.editor)
    return PANGU_TUI_NOMEM;
  pangu_tui_status st = source(ctx, history_entry, &h);
  if (h.status)
    st = h.status;
  if (!st) {
    uv_mutex_lock(&c->mutex);
    st = c->started ? PANGU_TUI_INVALID
                    : pg_editor_take_history(c->editor, h.editor);
    uv_mutex_unlock(&c->mutex);
  }
  pg_editor_destroy(h.editor);
  return st;
}
/* Latch input across the owner poll-to-wait gap. Mailboxes retain the
 * individual events, so multiple wakeups may safely coalesce. */
static void notify_owner(pangu_tui_chat *c) {
  if (!c->notified) {
    c->notified = 1;
    uv_cond_signal(&c->wake);
  }
}

void pg_tui_chat_wait(pangu_tui_chat *c, int drain_commands) {
  uv_mutex_lock(&c->mutex);
  int ready = (drain_commands || c->submit) && c->head && !c->busy && !c->overlay && !c->approval_id;
  if (!c->quit && !c->notified && !ready) {
    /* Hosts can publish extension state without sending a terminal key.
     * Retain the active cadence for provider progress and modal replies. */
    uint64_t ms = c->busy || c->approval_id || c->overlay ? 10 : 100;
    uv_cond_timedwait(&c->wake, &c->mutex, ms * 1000000);
  }
  c->notified = 0;
  uv_mutex_unlock(&c->mutex);
}

static void feed(pangu_tui_chat *c, const uint8_t *d, size_t n, int paste,
                 int more_text) {
  if (!c || (!d && n))
    return;
  uv_mutex_lock(&c->mutex);
  notify_owner(c);
  if (c->approval_id) {
    if (!paste && !n) {
      c->approval_choice = 3;
      c->quit = c->cancel = 1;
    } else if (!paste && !c->approval_choice) {
      if (pangu_tui_matches_key(d, n, "ctrl+c") ||
          pangu_tui_matches_key(d, n, "escape")) {
        c->approval_choice = 3;
        c->cancel = c->defer_input = 1;
      } else if (pangu_tui_matches_key(d, n, "y"))
        c->approval_choice = 1;
      else if (pangu_tui_matches_key(d, n, "n"))
        c->approval_choice = 2;
    }
    uv_mutex_unlock(&c->mutex);
    return;
  }
  if (c->overlay) {
    overlay_input(c,d,n,paste);
    uv_mutex_unlock(&c->mutex);
    return;
  }
  /* Keep editing after Tab behind its owner-thread callback. Cancellation
   * bypasses the barrier so a blocked provider can still be interrupted. */
  int urgent = !paste && (!n || pangu_tui_matches_key(d, n, "ctrl+c") ||
                          pangu_tui_matches_key(d, n, "escape"));
  if ((c->completion || c->keys_head) && !urgent) {
    key_input *key =
        n > SIZE_MAX - sizeof(*key) ? NULL : malloc(sizeof(*key) + n);
    if (key) {
      key->next = NULL;
      key->length = n;
      key->paste = paste;
      key->busy = c->busy;
      if (n)
        memcpy(key->data, d, n);
      if (c->keys_tail)
        c->keys_tail->next = key;
      else
        c->keys_head = key;
      c->keys_tail = key;
    } else {
      append(c, "Input mailbox allocation failed", 31);
      /* Never submit a truncated command after losing an editing key. */
      c->quit = c->cancel = 1;
    }
  } else
    feed_locked(c, d, n, paste, c->busy, more_text);
  uv_mutex_unlock(&c->mutex);
}
void pangu_tui_chat_feed(pangu_tui_chat *c, const uint8_t *d, size_t n,
                         int paste) {
  feed(c, d, n, paste, 0);
}
static void input(void *ctx, const uint8_t *d, size_t n) {
#ifdef _WIN32
  if (n && pangu_tui_matches_key(d,n,"ctrl+v")) {
    size_t length;
    char *text = pg_win_paste(&length);
    if (text) pangu_tui_chat_feed(ctx,(const uint8_t *)text,length,1);
    free(text);
    return;
  }
#endif
  if (n >= 12 && !memcmp(d, "\x1b[200~", 6) &&
      !memcmp(d + n - 6, "\x1b[201~", 6))
    pangu_tui_chat_feed(ctx, d + 6, n - 12, 1);
  else {
    int more_text = 0;
#ifndef _WIN32
    pangu_tui_chat *c = ctx;
    more_text = n == 1 && pg_terminal_more_text(c->terminal);
#endif
    feed(ctx, d, n, 0, more_text);
  }
}
static void resize(void *ctx) {
  pangu_tui_chat *c = ctx;
  uv_mutex_lock(&c->mutex);
  if (c->preview) end_preview(c);
  erase(c);
  render(c);
  uv_mutex_unlock(&c->mutex);
}
void pg_tui_completion_result_free(pg_tui_completion_result *r) {
  if (!r)
    return;
  for (size_t i = 0; i < r->count; i++) {
    free(r->items[i].value);
    free(r->items[i].label);
    free(r->items[i].description);
  }
  free(r->items);
  free(r);
}
pangu_tui_chat *pangu_tui_chat_create(void) {
  pangu_tui_chat *c = calloc(1, sizeof *c);
  if (!c)
    return NULL;
  if (uv_mutex_init(&c->mutex)) {
    free(c);
    return NULL;
  }
  if (uv_cond_init(&c->wake)) {
    uv_mutex_destroy(&c->mutex);
    free(c);
    return NULL;
  }
  c->editor = pg_editor_create();
  if (!c->editor) {
    uv_cond_destroy(&c->wake);
    uv_mutex_destroy(&c->mutex);
    free(c);
    return NULL;
  }
  return c;
}
void pangu_tui_input_release(pg_tui_input *i) {
  if (i) {
    free(i->text);
    memset(i, 0, sizeof *i);
  }
}
void pangu_tui_chat_destroy(pangu_tui_chat *c) {
  if (!c)
    return;
  pangu_tui_chat_stop(c);
  command *q = c->head;
  while (q) {
    command *next = q->next;
    pangu_tui_input_release(&q->input);
    free(q);
    q = next;
  }
  while (c->keys_head) {
    key_input *next = c->keys_head->next;
    free(c->keys_head);
    c->keys_head = next;
  }
  free(c->live);
  free(c->clip);
  free(c->wrapped);
  free(c->tbuf);
  free(c->tq);
  free(c->tm);
  free(c->panel);
  pg_overlay_free(c->overlay);
  picker_clear(c);
  pg_tui_completion_result_free(c->menu);
  pg_editor_destroy(c->editor);
  uv_cond_destroy(&c->wake);
  uv_mutex_destroy(&c->mutex);
  free(c);
}
pangu_tui_status pangu_tui_chat_start(pangu_tui_chat *c, pangu_tui_terminal *t,
                                      pangu_tui_submit_fn fn, void *ctx) {
  if (!c || !t || c->started)
    return PANGU_TUI_INVALID;
  c->terminal = t;
  c->submit = fn;
  c->submit_ctx = ctx;
  c->quit = 0;
  c->started = 1;
  pangu_tui_status st = pangu_tui_terminal_start(t, input, c, resize, c);
  if (st) {
    c->started = 0;
    c->terminal = NULL;
    return st;
  }
  /* Alternate-screen viewport is the default (Pi tui-alt-screen);
   * PANGU_TUI_ALT_SCREEN=0/false/no opts out to main-screen mode. */
  const char *alt = getenv("PANGU_TUI_ALT_SCREEN");
  c->alt = !(alt && (alt[0] == '0' || !strcmp(alt, "false") ||
                     !strcmp(alt, "no") || !strcmp(alt, "off")));
  if (c->alt)
    pangu_tui_terminal_set_alt_screen(t, 1);
  pangu_tui_chat_append(c, "PanGu | /help shortcuts | /quit exit",
                        sizeof("PanGu | /help shortcuts | /quit exit") - 1);
  return st;
}
void pangu_tui_chat_stop(pangu_tui_chat *c) {
  if (!c)
    return;
  uv_mutex_lock(&c->mutex);
  if (c->preview) end_preview(c);
  uv_mutex_unlock(&c->mutex);
  if (c->terminal)
    pangu_tui_terminal_stop(c->terminal);
  uv_mutex_lock(&c->mutex);
  c->started = 0;
  c->quit = 1;
  notify_owner(c);
  c->alt = 0;
  if (c->approval_id) c->approval_choice = 3;
  if (c->menu) menu_close(c);
  c->terminal = NULL;
  c->submit = NULL;
  c->complete = NULL;
  uv_mutex_unlock(&c->mutex);
}
void pangu_tui_chat_request_quit(pangu_tui_chat *c) {
  if (!c)
    return;
  uv_mutex_lock(&c->mutex);
  notify_owner(c);
  c->quit = c->cancel = 1;
  if (c->approval_id) c->approval_choice = 3;
  uv_mutex_unlock(&c->mutex);
}
int pangu_tui_chat_quitting(pangu_tui_chat *c) {
  if (!c)
    return 1;
  uv_mutex_lock(&c->mutex);
  int q = c->quit;
  uv_mutex_unlock(&c->mutex);
  return q;
}
void pangu_tui_chat_busy(pangu_tui_chat *c, int busy) {
  if (!c)
    return;
  uv_mutex_lock(&c->mutex);
  c->busy = busy;
  if (!busy)
    c->defer_input = 0;
  erase(c);
  render(c);
  uv_mutex_unlock(&c->mutex);
}
void pangu_tui_chat_settling(pangu_tui_chat *c) {
  if (!c)
    return;
  uv_mutex_lock(&c->mutex);
  c->defer_input = 1;
  uv_mutex_unlock(&c->mutex);
}
int pangu_tui_chat_take_cancel(pangu_tui_chat *c) {
  if (!c)
    return 0;
  uv_mutex_lock(&c->mutex);
  int v = c->cancel;
  c->cancel = 0;
  uv_mutex_unlock(&c->mutex);
  return v;
}
int pangu_tui_chat_take_input(pangu_tui_chat *c, pg_tui_input *out) {
  if (!c || !out)
    return 0;
  uv_mutex_lock(&c->mutex);
  command *q = c->overlay || c->approval_id || (c->busy && (c->cancel || c->defer_input))
                   ? NULL : c->head;
  if (q) {
    c->head = q->next;
    if (!c->head)
      c->tail = NULL;
    *out = q->input;
    free(q);
  }
  uv_mutex_unlock(&c->mutex);
  return q != NULL;
}
pangu_tui_status pangu_tui_chat_inject(pangu_tui_chat *c, const char *s,
                                       size_t n) {
  if (!c || (!s && n))
    return PANGU_TUI_INVALID;
  uv_mutex_lock(&c->mutex);
  notify_owner(c);
  if (!c->started || c->approval_id || c->picker_on) {
    uv_mutex_unlock(&c->mutex);
    return PANGU_TUI_INVALID;
  }
  pangu_tui_status st =
      enqueue_locked(c, s, n, PG_TUI_PROMPT) ? PANGU_TUI_OK : PANGU_TUI_NOMEM;
  uv_mutex_unlock(&c->mutex);
  return st;
}
void pangu_tui_chat_completion(pangu_tui_chat *c, pg_tui_complete_fn fn,
                               void *ctx) {
  if (!c)
    return;
  uv_mutex_lock(&c->mutex);
  c->complete = fn;
  c->complete_ctx = ctx;
  uv_mutex_unlock(&c->mutex);
}
void pangu_tui_chat_poll(pangu_tui_chat *c) {
  if (!c)
    return;
  uv_mutex_lock(&c->mutex);
  if (c->approval_id) {
    uv_mutex_unlock(&c->mutex);
    return;
  }
  /* An idle unlock/relock could discard a Tab arriving before the reset. */
  while (c->completion || c->keys_head) {
    int pending = c->completion, explicit_tab = c->completion_explicit;
    pg_tui_complete_fn fn = c->complete;
    void *ctx = c->complete_ctx;
    size_t n;
    const char *s = pg_editor_text(c->editor, &n);
    size_t cur = pg_editor_cursor(c->editor), a = cur;
    while (a && s[a - 1] != ' ' && s[a - 1] != '\n')
      a--;
    size_t tlen = cur - a;
    char *token = NULL, *before = NULL;
    unsigned gen = c->menu_gen;
    if (pending && fn && !pg_editor_search_query(c->editor, NULL, NULL)) {
      token = malloc(tlen + 1);
      before = malloc(n + 1);
      if (token && before) {
        memcpy(token, s + a, tlen);
        token[tlen] = 0;
        memcpy(before, s, n + 1);
      } else {
        free(token);
        free(before);
        token = before = NULL;
        append(c, "Completion allocation failed", 28);
        c->quit = c->cancel = 1;
      }
    }
    uv_mutex_unlock(&c->mutex);
    pg_tui_completion_result *result = NULL;
    if (token)
      result = fn(ctx, token, tlen);
    uv_mutex_lock(&c->mutex);
    size_t now;
    const char *text = pg_editor_text(c->editor, &now);
    int fresh = token && before && now == n &&
                pg_editor_cursor(c->editor) == cur &&
                !memcmp(before, text, n) && gen == c->menu_gen;
    int consumed = 0;
    if (result && fresh) {
      int slash = tlen && token[0] == '/';
      if (result->count == 1 && explicit_tab && !slash) {
        /* Pi force+explicitTab single item: apply without a menu. */
        pg_tui_completion_item *it = &result->items[0];
        size_t vlen = it->value ? strlen(it->value) : 0;
        if (vlen &&
            pg_editor_complete(c->editor, it->value, vlen) != PANGU_TUI_OK) {
          append(c, "Completion rejected", 19);
          c->quit = c->cancel = 1;
        }
      } else if (result->count) {
        /* Pi getBestAutocompleteMatchIndex: exact value match wins, else
         * first value with the typed prefix, else the first item. */
        size_t sel = 0;
        int found = 0;
        for (size_t i = 0; i < result->count; i++) {
          const char *v = result->items[i].value;
          size_t vn = v ? strlen(v) : 0;
          if (vn == tlen && !memcmp(v, token, tlen)) {
            sel = i;
            found = 1;
            break;
          }
          if (!found && vn >= tlen && !memcmp(v, token, tlen)) {
            sel = i;
            found = 1;
          }
        }
        menu_close(c);
        c->menu = result;
        result = NULL;
        consumed = 1;
        c->menu_sel = sel;
      }
    }
    pg_tui_completion_result_free(result);
    if (fresh && token && !consumed) {
      /* No suggestions: Pi cancels the open menu. */
      if (c->menu)
        menu_close(c);
      else if (explicit_tab && !c->menu)
        render(c);
    }
    uv_mutex_unlock(&c->mutex);
    free(token);
    free(before);
    uv_mutex_lock(&c->mutex);
    c->completion = 0;
    c->completion_explicit = 0;
    /* Replay only up to the next Tab; each callback observes exactly the
     * editor state at that key, even when an entire line arrived in one read.
     */
    while (!c->quit && !c->completion && c->keys_head) {
      key_input *key = c->keys_head;
      c->keys_head = key->next;
      if (!c->keys_head)
        c->keys_tail = NULL;
      feed_locked(c, key->data, key->length, key->paste, key->busy, 0);
      free(key);
    }
    if (!c->completion)
      break;
  }
  int can_submit = c->submit && !c->busy && !c->quit;
  /* Animate the working spinner while the agent runs; ~8fps is enough and
   * keeps redraws off the streaming hot path. */
  int tick = 0;
  if (c->busy && c->started) {
    uint64_t now = uv_hrtime();
    if (now - c->spin_at > 120000000) {
      c->spin_at = now;
      c->spin++;
      tick = 1;
    }
  }
  if (tick)
    render(c);
  uv_mutex_unlock(&c->mutex);
  if (can_submit) {
    pg_tui_input cmd;
    if (pangu_tui_chat_take_input(c, &cmd)) {
      c->submit(c->submit_ctx, cmd.text, cmd.length);
      pangu_tui_input_release(&cmd);
    }
  }
}
pangu_tui_status pangu_tui_chat_run(pangu_tui_chat *c) {
  if (!c || !c->started)
    return PANGU_TUI_INVALID;
  while (!pangu_tui_chat_quitting(c)) {
    pangu_tui_chat_poll(c);
    pg_tui_chat_wait(c, 0);
  }
  return pangu_tui_terminal_result(c->terminal);
}
/* Style runs from the markdown parser become trusted ANSI; text spans are
 * sanitized like append(). */
typedef struct {
  pangu_tui_chat *c;
  int styled;
} md_sink;
/* Trusted bytes appended verbatim to the transcript (only TUI-generated
 * SGR sequences; never model text). */
static void traw(pangu_tui_chat *c, const char *s, size_t n) {
  c->t_dirty = 1;
  tput(c, s, n);
}
static void md_span(void *ctx, const char *s, size_t n, unsigned style) {
  md_sink *k = ctx;
  pangu_tui_chat *c = k->c;
  /* Record the same SGR stream into the transcript so the alt-screen
   * viewport keeps markdown styling. */
  if (!k->styled) {
    if (!c->alt)
      str(c, "\x1b[0m");
    traw(c, "\x1b[0m", 4);
    k->styled = 1;
  }
  if (style) {
    char b[32];
    int len = 0;
    b[len++] = '\x1b';
    b[len++] = '[';
    if (style & PG_MD_BOLD)
      b[len++] = '1';
    if (style & PG_MD_DIM) {
      if (len > 2)
        b[len++] = ';';
      b[len++] = '2';
    }
    if (style & PG_MD_ITALIC) {
      if (len > 2)
        b[len++] = ';';
      b[len++] = '3';
    }
    if (style & PG_MD_STRIKE) {
      if (len > 2)
        b[len++] = ';';
      b[len++] = '9';
    }
    if (style & PG_MD_CODE) {
      if (len > 2)
        b[len++] = ';';
      if (c->theme == THEME_MONO) b[len++] = '4';
      else {
        b[len++] = c->theme == THEME_DARK ? '9' : '3';
        b[len++] = c->theme == THEME_LIGHT ? '4' : '6';
      }
      b[len++] = 'm';
      b[len] = 0;
      if (!c->alt)
        str(c, b);
      traw(c, b, (size_t)len);
      k->styled = 0;
      if (!c->alt)
        span(c, s, n);
      trec(c, s, n);
      if (!c->alt)
        str(c, "\x1b[0m");
      traw(c, "\x1b[0m", 4);
      k->styled = 1;
      return;
    }
    b[len++] = 'm';
    b[len] = 0;
    if (!c->alt)
      str(c, b);
    traw(c, b, (size_t)len);
    k->styled = 0;
  }
  if (!c->alt)
    span(c, s, n);
  trec(c, s, n);
}
pangu_tui_status pangu_tui_chat_append_markdown(pangu_tui_chat *c,
                                              const char *s, size_t n) {
  if (!c || (!s && n))
    return PANGU_TUI_INVALID;
  if (n == (size_t)-1)
    return PANGU_TUI_INVALID;
  uv_mutex_lock(&c->mutex);
  if (!c->started) {
    uv_mutex_unlock(&c->mutex);
    return PANGU_TUI_INVALID;
  }
  if (c->alt) {
    /* Viewport mode: transcript only; render() repaints the screen. */
    md_sink k = {c, 1};
    pg_tui_markdown(s, n, md_span, &k);
    traw(c, "\x1b[0m", 4); /* reset so styles never leak past the block */
    trec(c, "\n", 1);
    render(c);
    uv_mutex_unlock(&c->mutex);
    return PANGU_TUI_OK;
  }
  erase(c);
  str(c, "\x1b[0m");
  md_sink k = {c, 1};
  pg_tui_markdown(s, n, md_span, &k);
  str(c, "\x1b[0m");
  str(c, "\r\n");
  trec(c, "\n", 1);
  render(c);
  uv_mutex_unlock(&c->mutex);
  return PANGU_TUI_OK;
}
void pangu_tui_chat_set_clipboard(pangu_tui_chat *c, const char *s, size_t n) {
  if (!c)
    return;
  uv_mutex_lock(&c->mutex);
  char *p = malloc(n + 1);
  if (p) {
    memcpy(p, s, n);
    p[n] = 0;
    free(c->clip);
    c->clip = p;
    c->clip_len = n;
  }
  uv_mutex_unlock(&c->mutex);
}
/* OSC 52 clipboard write: only our own base64 payload is emitted, never
 * raw user bytes. */
static int clipboard_write(pangu_tui_chat *c, const char *data, size_t len) {
#ifdef _WIN32
  (void)c;
  return pg_win_copy(data,len);
#else
  static const char t[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  if (!len || len / 3 > (SIZE_MAX - 16) / 4)
    return 0;
  size_t cap = len / 3 * 4 + 16;
  char *seq = malloc(cap);
  if (!seq)
    return 0;
  size_t o = 0;
  memcpy(seq + o, "\x1b]52;c;", 7);
  o += 7;
  const unsigned char *d = (const unsigned char *)data;
  for (size_t i = 0; i < len; i += 3) {
    unsigned v = (unsigned)d[i] << 16 |
                 (i + 1 < len ? (unsigned)d[i + 1] << 8 : 0) |
                 (i + 2 < len ? d[i + 2] : 0);
    seq[o++] = t[(v >> 18) & 63];
    seq[o++] = t[(v >> 12) & 63];
    seq[o++] = i + 1 < len ? t[(v >> 6) & 63] : '=';
    seq[o++] = i + 2 < len ? t[v & 63] : '=';
  }
  seq[o++] = '\x07';
  pangu_tui_terminal_write(c->terminal, (const uint8_t *)seq, o);
  free(seq);
  return 1;
#endif
}
static void copy_clipboard(pangu_tui_chat *c) {
  if (!c->clip_len) {
    append(c, "Nothing to copy", 15);
    return;
  }
  if (clipboard_write(c,c->clip,c->clip_len)) append(c,"Copied to clipboard",19);
  else append(c,"Copy failed",11);
}
void pangu_tui_chat_append(pangu_tui_chat *c, const char *s, size_t n) {
  if (!c || (!s && n))
    return;
  uv_mutex_lock(&c->mutex);
  append(c, s, n);
  uv_mutex_unlock(&c->mutex);
}

pangu_tui_status pangu_tui_chat_live(pangu_tui_chat *c, const char *s,
                                     size_t n) {
  if (!c || (!s && n) || n == (size_t)-1)
    return PANGU_TUI_INVALID;
  char *p = malloc(n + 1);
  if (!p)
    return PANGU_TUI_NOMEM;
  size_t a = 0, b = 0;
  while (a < n) {
    utf8proc_int32_t cp;
    utf8proc_ssize_t k = utf8proc_iterate((const utf8proc_uint8_t *)s + a,
                                          (utf8proc_ssize_t)(n - a), &cp);
    if (k <= 0) {
      p[b++] = '?';
      a++;
      continue;
    }
    if (cp == '\n' || (cp >= 32 && !(cp >= 127 && cp < 160))) {
      memcpy(p + b, s + a, (size_t)k);
      b += (size_t)k;
    } else
      p[b++] = ' ';
    a += (size_t)k;
  }
  p[b] = 0;
  uv_mutex_lock(&c->mutex);
  erase(c);
  free(c->live);
  c->live = p;
  c->live_length = b;
  render(c);
  uv_mutex_unlock(&c->mutex);
  return PANGU_TUI_OK;
}

void pangu_tui_chat_clear(pangu_tui_chat *c) {
  if (!c)
    return;
  uv_mutex_lock(&c->mutex);
  erase(c);
  free(c->live);
  c->live = NULL;
  c->live_length = 0;
  free(c->clip);
  c->clip = NULL;
  c->clip_len = 0;
  c->scroll = c->view_start = c->view_end = 0;
  c->sel_on = c->tsearch = 0;
  c->click_at = 0;
  c->tm_count = c->tm_sel = c->tq_len = 0;
  if (c->tq) c->tq[0] = 0;
  free(c->wrapped);
  c->wrapped = NULL;
  c->wrapped_cap = c->complete_rows = c->complete_bytes = 0;
  c->tlen = 0;
  if (c->tbuf)
    c->tbuf[0] = 0;
  c->t_dirty = 1;
  str(c, "\x1b[3J\x1b[2J\x1b[H");
  render(c);
  uv_mutex_unlock(&c->mutex);
}

void pg_tui_chat_expand(pangu_tui_chat *c, int expanded) {
  uv_mutex_lock(&c->mutex);
  c->expanded = !!expanded;
  uv_mutex_unlock(&c->mutex);
}
int pg_tui_chat_expanded(pangu_tui_chat *c) {
  uv_mutex_lock(&c->mutex);
  int expanded = c->expanded;
  uv_mutex_unlock(&c->mutex);
  return expanded;
}

void pg_tui_chat_preferences(pangu_tui_chat *c, unsigned theme, int ctrl) {
  if (!c) return;
  uv_mutex_lock(&c->mutex);
  c->host_preferences = 1;
  c->theme = theme < 4 ? theme : 0;
  c->ctrl_follow = !!ctrl;
  uv_mutex_unlock(&c->mutex);
}
