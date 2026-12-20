/* Private native console, never send control events to the parent console. */
#include <windows.h>
#include <pangu/tui/terminal.h>
#include <pangu/tui/keys.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(x) do { if (!(x)) { fprintf(logfile, "line %d: %s (%lu)\n", __LINE__, #x, GetLastError()); return 1; } } while (0)
static HANDLE closed, resized, key;
static void input(void *ctx, const uint8_t *data, size_t len) {
  (void)ctx;
  if (!len) SetEvent(closed);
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
  CHECK(closed && resized && key);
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
    if (i == 1) {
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
  CloseHandle(key); CloseHandle(closed); CloseHandle(resized);
  CloseHandle(in); CloseHandle(out);
  FreeConsole();
  return 0;
}
