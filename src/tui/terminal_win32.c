/* Win32 console adapter. Shared key/editor/chat logic remains C17.
 * Uses console records (no POSIX signals/termios), UTF-16→UTF-8 via Windows,
 * VT output, bounded waits for stop and window-size notifications. */
#include <pangu/tui/keys.h>
#include <pangu/tui/buffer.h>
#define PASTE_ON "\x1b[?2004h"
#define PASTE_OFF "\x1b[?2004l"
#include <pangu/tui/terminal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <windows.h>
struct pangu_tui_terminal {
  HANDLE input, output;
  pangu_tui_buffer *buffer;
  DWORD input_mode, output_mode;
  UINT input_cp, output_cp;
  CONSOLE_CURSOR_INFO cursor;
  uv_thread_t thread;
  atomic_int running;
  atomic_int result;
  atomic_uint columns, rows;
  int saved, reader_started, alt_active;
  pangu_tui_input_fn on_input;
  void *input_ctx;
  pangu_tui_resize_fn on_resize;
  void *resize_ctx;
};
static volatile LONG interrupted;
static pangu_tui_terminal *active_terminal;
static BOOL WINAPI control(DWORD event) {
  if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT ||
      event == CTRL_CLOSE_EVENT || event == CTRL_LOGOFF_EVENT ||
      event == CTRL_SHUTDOWN_EVENT) {
    InterlockedExchange(&interrupted, 1);
    return TRUE;
  }
  return FALSE;
}
static void dimensions(pangu_tui_terminal *t) {
  CONSOLE_SCREEN_BUFFER_INFO info;
  if (GetConsoleScreenBufferInfo(t->output, &info)) {
    t->columns = (unsigned)(info.srWindow.Right - info.srWindow.Left + 1);
    t->rows = (unsigned)(info.srWindow.Bottom - info.srWindow.Top + 1);
  }
}
static void emit(pangu_tui_terminal *t, const char *s, size_t n) {
  if (t->on_input)
    t->on_input(t->input_ctx, (const uint8_t *)s, n);
}
static void sequence(void *ctx, const uint8_t *data, size_t n) {
  emit(ctx, (const char *)data, n);
}
static void paste(void *ctx, const uint8_t *data, size_t n) {
  pangu_tui_terminal *t = ctx;
  char *event = n <= SIZE_MAX - 12 ? malloc(n + 12) : NULL;
  if (!event) {
    t->result = PANGU_TUI_NOMEM;
    t->running = 0;
    return;
  }
  memcpy(event, "\x1b[200~", 6);
  size_t pos = 6;
  for (size_t i = 0; i < n; i++) {
    if (data[i] == '\r') {
      if (i + 1 < n && data[i+1] == '\n') i++;
      event[pos++] = '\n';
    } else event[pos++] = (char)data[i];
  }
  memcpy(event + pos, "\x1b[201~", 6);
  emit(t, event, pos + 6);
  free(event);
}

/* Native console records use buffer coordinates. The chat consumes SGR
 * coordinates relative to the visible window, starting at (1,1). */
static void mouse(pangu_tui_terminal *t, MOUSE_EVENT_RECORD m, int *left) {
  unsigned button;
  char final = 'M';
  int down = !!(m.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED);
  if (m.dwEventFlags == MOUSE_WHEELED)
    button = (SHORT)HIWORD(m.dwButtonState) > 0 ? 64 : 65;
  else if (m.dwEventFlags == MOUSE_MOVED && down)
    button = 32;
  else if (m.dwEventFlags == DOUBLE_CLICK || (!m.dwEventFlags && down != *left)) {
    button = 0;
    *left = down;
    if (!down) final = 'm';
  } else return;
  CONSOLE_SCREEN_BUFFER_INFO info;
  if (!GetConsoleScreenBufferInfo(t->output, &info)) return;
  int x = m.dwMousePosition.X - info.srWindow.Left + 1;
  int y = m.dwMousePosition.Y - info.srWindow.Top + 1;
  if (x < 1 || y < 1) return;
  char bytes[64];
  int n = snprintf(bytes, sizeof bytes, "\x1b[<%u;%d;%d%c", button, x, y, final);
  if (n > 0 && (size_t)n < sizeof bytes)
    pangu_tui_buffer_receive(t->buffer, (const uint8_t *)bytes, (size_t)n, uv_hrtime() / 1000000);
}
static void reader(void *ctx) {
  pangu_tui_terminal *t = ctx;
  WCHAR high = 0;
  int left = 0;
  while (t->running && !InterlockedCompareExchange(&interrupted, 0, 0)) {
    DWORD ready = WaitForSingleObject(t->input, 10);
    if (ready == WAIT_TIMEOUT)
      pangu_tui_buffer_tick(t->buffer, uv_hrtime() / 1000000);
    if (pangu_tui_buffer_failed(t->buffer)) { t->result = PANGU_TUI_NOMEM; break; }
    if (ready == WAIT_TIMEOUT)
      continue;
    if (ready != WAIT_OBJECT_0) { t->result = PANGU_TUI_IO; break; }
    INPUT_RECORD record;
    DWORD count;
    if (!ReadConsoleInputW(t->input, &record, 1, &count) || !count) { t->result = PANGU_TUI_IO; break; }
    if (record.EventType == WINDOW_BUFFER_SIZE_EVENT) {
      dimensions(t);
      if (t->on_resize)
        t->on_resize(t->resize_ctx);
      continue;
    }
    if (record.EventType == MOUSE_EVENT) {
      mouse(t, record.Event.MouseEvent, &left);
      continue;
    }
    if (record.EventType != KEY_EVENT || !record.Event.KeyEvent.bKeyDown)
      continue;
    KEY_EVENT_RECORD k = record.Event.KeyEvent;
    unsigned mods = 0;
    if (k.dwControlKeyState & SHIFT_PRESSED)
      mods |= PANGU_KMOD_SHIFT;
    if (k.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED))
      mods |= PANGU_KMOD_CTRL;
    if (k.dwControlKeyState & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED))
      mods |= PANGU_KMOD_ALT;
    unsigned cp = 0;
    char final = 0;
    switch (k.wVirtualKeyCode) {
    case VK_LEFT:
      final = 'D';
      break;
    case VK_RIGHT:
      final = 'C';
      break;
    case VK_UP:
      final = 'A';
      break;
    case VK_DOWN:
      final = 'B';
      break;
    case VK_HOME:
      final = 'H';
      break;
    case VK_END:
      final = 'F';
      break;
    case VK_DELETE:
      cp = 57426;
      break;
    case VK_INSERT:
      cp = 57425;
      break;
    case VK_PRIOR:
      cp = 57421;
      break;
    case VK_NEXT:
      cp = 57422;
      break;
    case VK_RETURN:
      cp = 13;
      break;
    case VK_BACK:
      cp = 127;
      break;
    case VK_TAB:
      cp = 9;
      break;
    case VK_ESCAPE:
      cp = 27;
      break;
    default:
      break;
    }
    char bytes[64];
    int n = 0;
    /* The console may encode a VT prefix as Ctrl+[. Its Unicode ESC
     * must reach the framer before applying physical key modifiers. */
    if (k.uChar.UnicodeChar == 27) {
      bytes[0] = 27;
      n = 1;
    } else if (!mods && (cp == 13 || cp == 9 || cp == 27)) {
      bytes[0] = (char)cp;
      n = 1;
    } else if (final)
      n = snprintf(bytes, sizeof bytes, "\x1b[1;%u%c", mods + 1, final);
    else if (cp)
      n = snprintf(bytes, sizeof bytes, "\x1b[%u;%uu", cp, mods + 1);
    else {
      WCHAR ch = k.uChar.UnicodeChar;
      if (!ch)
        continue;
      if (ch >= 0xD800 && ch <= 0xDBFF) {
        high = ch;
        continue;
      }
      WCHAR text[2];
      int chars = 1;
      text[0] = ch;
      if (ch >= 0xDC00 && ch <= 0xDFFF && high) {
        text[0] = high;
        text[1] = ch;
        chars = 2;
      }
      high = 0;
      /* AltGr produces text, not a Ctrl+Alt shortcut. */
      if (ch < 32 && (mods & PANGU_KMOD_CTRL)) {
        cp = (ch >= 1 && ch <= 26) ? ch + 96 : ch == 0 ? 32 : ch + 64;
        n = snprintf(bytes, sizeof bytes, "\x1b[%u;%uu", cp, mods + 1);
      } else if ((mods & PANGU_KMOD_ALT) && !(mods & PANGU_KMOD_CTRL)) {
        bytes[0] = 27;
        n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, chars,
                                bytes + 1, (int)sizeof bytes - 1, NULL, NULL);
        if (n)
          n++;
      } else
        n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, chars,
                                bytes, (int)sizeof bytes, NULL, NULL);
    }
    if (n > 0 && (size_t)n < sizeof bytes)
      for (unsigned i = 0; i < (k.wRepeatCount ? k.wRepeatCount : 1u); i++)
        pangu_tui_buffer_receive(t->buffer, (const uint8_t *)bytes, (size_t)n, uv_hrtime() / 1000000);
  }
  t->running = 0;
  emit(t, NULL, 0);
}
pangu_tui_terminal *pangu_tui_terminal_create(void) {
  pangu_tui_terminal *t = calloc(1, sizeof *t);
  if (t) {
    t->buffer = pangu_tui_buffer_create();
    if (!t->buffer) { free(t); return NULL; }
    pangu_tui_buffer_configure(t->buffer, 250, pangu_tui_terminal_escape_timeout_ms());
    pangu_tui_buffer_set_callbacks(t->buffer, sequence, paste, NULL, t);
    t->columns = 80;
    t->rows = 24;
  }
  return t;
}
void pangu_tui_terminal_destroy(pangu_tui_terminal *t) {
  if (t) {
    pangu_tui_terminal_stop(t);
    pangu_tui_buffer_destroy(t->buffer);
    free(t);
  }
}
pangu_tui_status pangu_tui_terminal_start(pangu_tui_terminal *t,
                                          pangu_tui_input_fn input, void *ictx,
                                          pangu_tui_resize_fn resize,
                                          void *rctx) {
  if (!t || !input || t->saved || active_terminal)
    return PANGU_TUI_INVALID;
  t->input = GetStdHandle(STD_INPUT_HANDLE);
  t->output = GetStdHandle(STD_OUTPUT_HANDLE);
  if (!GetConsoleMode(t->input, &t->input_mode) ||
      !GetConsoleMode(t->output, &t->output_mode))
    return PANGU_TUI_UNSUPPORTED;
  t->input_cp = GetConsoleCP();
  t->output_cp = GetConsoleOutputCP();
  if (!t->input_cp || !t->output_cp || !GetConsoleCursorInfo(t->output, &t->cursor))
    return PANGU_TUI_UNSUPPORTED;
  t->result = PANGU_TUI_OK;
  t->saved = 1;
  DWORD mode = (t->input_mode | ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS |
                ENABLE_MOUSE_INPUT | ENABLE_VIRTUAL_TERMINAL_INPUT) &
               ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT |
                 ENABLE_PROCESSED_INPUT | ENABLE_QUICK_EDIT_MODE);
  if (!SetConsoleMode(t->input, mode) ||
      !SetConsoleMode(t->output,
                      t->output_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
    pangu_tui_terminal_stop(t);
    return PANGU_TUI_UNSUPPORTED;
  }
  if (!SetConsoleCP(CP_UTF8) || !SetConsoleOutputCP(CP_UTF8)) {
    pangu_tui_terminal_stop(t);
    return PANGU_TUI_UNSUPPORTED;
  }
  pangu_tui_buffer_clear(t->buffer);
  pangu_tui_terminal_write(t, (const uint8_t *)PASTE_ON, sizeof PASTE_ON - 1);
  if (t->result != PANGU_TUI_OK) {
    pangu_tui_terminal_stop(t);
    return PANGU_TUI_IO;
  }
  t->on_input = input;
  t->input_ctx = ictx;
  t->on_resize = resize;
  t->resize_ctx = rctx;
  dimensions(t);
  InterlockedExchange(&interrupted, 0);
  if (!SetConsoleCtrlHandler(control, TRUE)) {
    pangu_tui_terminal_stop(t);
    return PANGU_TUI_IO;
  }
  active_terminal = t;
  t->running = 1;
  if (uv_thread_create(&t->thread, reader, t)) {
    t->running = 0;
    pangu_tui_terminal_stop(t);
    return PANGU_TUI_UNSUPPORTED;
  }
  t->reader_started = 1;
  return PANGU_TUI_OK;
}
#define ALT_ON "\x1b[?1049h\x1b[?7l"
#define ALT_OFF "\x1b[?7h\x1b[?1049l"
#define MOUSE_ON "\x1b[?1000h\x1b[?1002h\x1b[?1004h\x1b[?1006h"
#define MOUSE_OFF "\x1b[?1006l\x1b[?1004l\x1b[?1003l\x1b[?1002l\x1b[?1000l"
void pangu_tui_terminal_set_alt_screen(pangu_tui_terminal *t, int on) {
  if (!t || !t->saved || t->alt_active == !!on)
    return;
  const char *sequence = on ? ALT_ON MOUSE_ON : MOUSE_OFF ALT_OFF;
  pangu_tui_terminal_write(t, (const uint8_t *)sequence, strlen(sequence));
  t->alt_active = !!on;
}
int pangu_tui_terminal_alt_screen_active(const pangu_tui_terminal *t) {
  return t && t->alt_active;
}
void pangu_tui_terminal_stop(pangu_tui_terminal *t) {
  if (!t)
    return;
  t->running = 0;
  if (t->reader_started) {
    uv_thread_join(&t->thread);
    t->reader_started = 0;
  }
  if (t->saved) {
    pangu_tui_terminal_set_alt_screen(t, 0);
    pangu_tui_terminal_write(t, (const uint8_t *)PASTE_OFF, sizeof PASTE_OFF - 1);
    SetConsoleCursorInfo(t->output, &t->cursor);
    SetConsoleMode(t->input, t->input_mode);
    SetConsoleMode(t->output, t->output_mode);
    SetConsoleCP(t->input_cp);
    SetConsoleOutputCP(t->output_cp);
    t->saved = 0;
  }
  if (active_terminal == t) {
    SetConsoleCtrlHandler(control, FALSE);
    active_terminal = NULL;
  }
  pangu_tui_keys_set_kitty(0);
  t->on_input = NULL;
  t->on_resize = NULL;
}
size_t pangu_tui_terminal_exit_sequence(const pangu_tui_terminal *t, char *out,
                                        size_t n) {
  if (!t || !t->saved) return 0;
  const char *reset = t->alt_active ? MOUSE_OFF ALT_OFF PASTE_OFF : PASTE_OFF;
  size_t len = strlen(reset);
  if (out && n >= len) memcpy(out, reset, len);
  return len;
}
uint32_t pangu_tui_terminal_escape_timeout_ms(void) { return 100; }
int pangu_tui_terminal_kitty_active(const pangu_tui_terminal *t) {
  (void)t;
  return 0;
}
unsigned pangu_tui_terminal_columns(const pangu_tui_terminal *t) {
  return t ? t->columns : 80;
}
unsigned pangu_tui_terminal_rows(const pangu_tui_terminal *t) {
  return t ? t->rows : 24;
}
void pangu_tui_terminal_write(pangu_tui_terminal *t, const uint8_t *s,
                              size_t n) {
  if (!t || !t->saved || (!s && n))
    return;
  while (n) {
    DWORD written = 0;
    DWORD take = n > 32768 ? 32768 : (DWORD)n;
    if (!WriteFile(t->output, s, take, &written, NULL) || !written) { t->result = PANGU_TUI_IO; break; }
    s += written;
    n -= written;
  }
}
void pangu_tui_terminal_set_title(pangu_tui_terminal *t, const char *title) {
  if (!t || !title)
    return;
  int n =
      MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, title, -1, NULL, 0);
  if (!n)
    return;
  WCHAR *w = malloc((size_t)n * sizeof *w);
  if (!w)
    return;
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, title, -1, w, n);
  SetConsoleTitleW(w);
  free(w);
}

pangu_tui_status pangu_tui_terminal_result(const pangu_tui_terminal *t) {
  return t ? (pangu_tui_status)atomic_load(&t->result) : PANGU_TUI_INVALID;
}

#include "clipboard_win32.h"
#include <limits.h>
int pg_win_copy(const char *s, size_t length) {
  if (!s || !length || length > INT_MAX || memchr(s,0,length)) return 0;
  int n = MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s,(int)length,NULL,0);
  if (!n || (size_t)n >= SIZE_MAX / sizeof(WCHAR)) return 0;
  HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE,((size_t)n+1)*sizeof(WCHAR));
  if (!memory) return 0;
  WCHAR *dst = GlobalLock(memory);
  if (dst) {
    int written = MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s,(int)length,dst,n);
    dst[n] = 0;
    GlobalUnlock(memory);
    /* EmptyClipboard requires a window owner for SetClipboardData. */
    if (written == n) {
      HWND owner = CreateWindowExW(0,L"STATIC",NULL,0,0,0,0,0,HWND_MESSAGE,NULL,NULL,NULL);
      if (owner) {
        int ok = 0;
        if (OpenClipboard(owner)) {
          ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT,memory) != NULL;
          CloseClipboard();
        }
        DestroyWindow(owner);
        if (ok) return 1;
      }
    }
  }
  GlobalFree(memory);
  return 0;
}

char *pg_win_paste(size_t *length) {
  *length = 0;
  if (!OpenClipboard(NULL)) return NULL;
  HGLOBAL memory = GetClipboardData(CF_UNICODETEXT);
  const WCHAR *text = memory ? GlobalLock(memory) : NULL;
  char *out = NULL;
  if (text) {
    size_t cap = GlobalSize(memory)/sizeof(WCHAR), n = 0;
    while (n < cap && text[n]) n++;
    if (n && n < cap && n <= INT_MAX) {
      int k = WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,text,(int)n,NULL,0,NULL,NULL);
      if (k && (out = malloc((size_t)k+1))) {
        if (WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,text,(int)n,out,k,NULL,NULL) == k) {
          size_t used = 0;
          for (int i = 0; i < k; i++) {
            if (out[i]=='\r' && i+1 < k && out[i+1]=='\n') continue;
            out[used++] = out[i]=='\r' ? '\n' : out[i];
          }
          out[used] = 0;
          *length = used;
        } else { free(out); out = NULL; }
      }
    }
    GlobalUnlock(memory);
  }
  CloseClipboard();
  return out;
}
