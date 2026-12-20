/* Private native console, never send control events to the parent console. */
#include <windows.h>
#include <pangu/tui/terminal.h>
#include <pangu/tui/keys.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(logfile, "line %d: %s (%lu)\n", __LINE__, #x, GetLastError()); return 1; } } while (0)
static HANDLE closed, resized, key, pasted, dragged;
static unsigned moves;
static const char *mouse_events[] = {"\x1b[<0;1;1M", "\x1b[<32;5;1M", "\x1b[<0;5;1m"};
static void input(void *ctx, const uint8_t *data, size_t len) {
  (void)ctx;
  if (!len) SetEvent(closed);
  else if (len == sizeof("\x1b[200~a\nb\x1b[201~") - 1 &&
           !memcmp(data,"\x1b[200~a\nb\x1b[201~",len)) SetEvent(pasted);
  else if (moves < 3 && len == strlen(mouse_events[moves]) &&
           !memcmp(data,mouse_events[moves],len)) {
    if (++moves == 3) SetEvent(dragged);
  }
  else if (pangu_tui_matches_key(data,len,"ctrl+c")) SetEvent(key);
}
static void resize(void *ctx) { (void)ctx; SetEvent(resized); }
int main(void) {
  FILE *logfile = stderr;
  FreeConsole();
  CHECK(AllocConsole());
  HANDLE in = CreateFileW(L"CONIN$", GENERIC_READ|GENERIC_WRITE, FILE_SHARE_READ|FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
  HANDLE out = CreateFileW(L"CONOUT$", GENERIC_READ|GENERIC_WRITE, FILE_SHARE_READ|FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
  CHECK(SetStdHandle(STD_INPUT_HANDLE, in) && SetStdHandle(STD_OUTPUT_HANDLE, out));
  CHECK(SetConsoleCtrlHandler(NULL, FALSE));
  DWORD im, om, current, count;
  UINT cp = GetConsoleCP(), ocp = GetConsoleOutputCP();
  CONSOLE_CURSOR_INFO cur, after;
  CHECK(GetConsoleMode(in,&im) && GetConsoleMode(out,&om));
  CHECK(GetConsoleCursorInfo(out,&cur));
  closed = CreateEventW(NULL, FALSE, FALSE, NULL);
  resized = CreateEventW(NULL, FALSE, FALSE, NULL);
  key = CreateEventW(NULL, FALSE, FALSE, NULL);
  pasted = CreateEventW(NULL,FALSE,FALSE,NULL);
  dragged = CreateEventW(NULL,FALSE,FALSE,NULL);
  CHECK(closed && resized && key && pasted && dragged);
  pangu_tui_terminal *t = pangu_tui_terminal_create();
  CHECK(t);
  for (int i = 0; i < 4; i++) {
    ResetEvent(closed);
    ResetEvent(resized);
    CHECK(pangu_tui_terminal_start(t,input,NULL,resize,NULL) == PANGU_TUI_OK);
    CHECK(GetConsoleMode(in,&current) && !(current & (ENABLE_LINE_INPUT|ENABLE_ECHO_INPUT)));
    pangu_tui_terminal_set_alt_screen(t,1);
    CHECK(pangu_tui_terminal_alt_screen_active(t));
    INPUT_RECORD r = {.EventType=WINDOW_BUFFER_SIZE_EVENT};
    CHECK(WriteConsoleInputW(in,&r,1,&count) && WaitForSingleObject(resized,2500)==WAIT_OBJECT_0);
    if (i == 0) {
      CHECK((current & ENABLE_MOUSE_INPUT) && (current & ENABLE_VIRTUAL_TERMINAL_INPUT));
      char reset[128] = {0};
      CHECK(pangu_tui_terminal_exit_sequence(t,reset,sizeof reset) < sizeof reset);
      CHECK(strstr(reset,"\x1b[?2004l"));
      const WCHAR paste[] = L"\x1b[200~a\r\nb\x1b[201~";
      for (size_t j = 0; paste[j]; j++) {
        r.EventType = KEY_EVENT;
        r.Event.KeyEvent = (KEY_EVENT_RECORD){TRUE,1,0,0,{paste[j]},0};
        if (paste[j] == 27) {
          r.Event.KeyEvent.wVirtualKeyCode = VK_OEM_4;
          r.Event.KeyEvent.dwControlKeyState = LEFT_CTRL_PRESSED;
        }
        CHECK(WriteConsoleInputW(in,&r,1,&count));
        if (paste[j] == 27) Sleep(45);
      }
      CHECK(WaitForSingleObject(pasted,2500)==WAIT_OBJECT_0);
      CONSOLE_SCREEN_BUFFER_INFO info;
      CHECK(GetConsoleScreenBufferInfo(out,&info));
      for (int j = 0; j < 3; j++) {
        r.EventType = MOUSE_EVENT;
        r.Event.MouseEvent = (MOUSE_EVENT_RECORD){
          {(SHORT)(info.srWindow.Left + (j ? 4 : 0)),info.srWindow.Top},
          j == 2 ? 0 : FROM_LEFT_1ST_BUTTON_PRESSED,0,j == 1 ? MOUSE_MOVED : 0};
        CHECK(WriteConsoleInputW(in,&r,1,&count));
      }
      CHECK(WaitForSingleObject(dragged,2500)==WAIT_OBJECT_0);
    } else if (i == 1) {
      r.EventType = KEY_EVENT;
      r.Event.KeyEvent = (KEY_EVENT_RECORD){TRUE,1,'C',0,{3},LEFT_CTRL_PRESSED};
      CHECK(WriteConsoleInputW(in,&r,1,&count) && WaitForSingleObject(key,2500)==WAIT_OBJECT_0);
    } else if (i >= 2) {
      CHECK(GenerateConsoleCtrlEvent(i == 2 ? CTRL_C_EVENT : CTRL_BREAK_EVENT,0));
      CHECK(WaitForSingleObject(closed,2500)==WAIT_OBJECT_0);
    }
    pangu_tui_terminal_stop(t);
    pangu_tui_terminal_stop(t);
    CHECK(!pangu_tui_terminal_alt_screen_active(t));
    CHECK(GetConsoleMode(in,&current) && current == im);
    CHECK(GetConsoleMode(out,&current) && current == om);
    CHECK(GetConsoleCP() == cp && GetConsoleOutputCP() == ocp);
    CHECK(GetConsoleCursorInfo(out,&after) && cur.bVisible == after.bVisible && cur.dwSize == after.dwSize);
  }
  for (int i = 0; i < 2; i++) {
    DWORD stream = i ? STD_INPUT_HANDLE : STD_OUTPUT_HANDLE;
    CHECK(SetStdHandle(stream,INVALID_HANDLE_VALUE));
    CHECK(pangu_tui_terminal_start(t,input,NULL,resize,NULL)==PANGU_TUI_UNSUPPORTED);
    CHECK(SetStdHandle(stream,i ? in : out));
  }
  pangu_tui_terminal_destroy(t);
  CloseHandle(pasted); CloseHandle(dragged);
  CloseHandle(key); CloseHandle(closed); CloseHandle(resized);
  CloseHandle(in); CloseHandle(out);
  FreeConsole();
  return 0;
}
