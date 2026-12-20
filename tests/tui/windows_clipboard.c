/* Never touch the user's clipboard. A private window station has its own
 * clipboard, and this process exits without opening the interactive one. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/tui/clipboard_win32.h"
int main(void) {
  HWINSTA station = CreateWindowStationW(NULL,0,WINSTA_ALL_ACCESS,NULL);
  if (!station || !SetProcessWindowStation(station)) return 1;
  HDESK desktop = CreateDesktopW(L"PanGuTest",NULL,NULL,0,GENERIC_ALL,NULL);
  if (!desktop || !SetThreadDesktop(desktop)) return 2;
  static const char source[] = "中文 é 🎵\r\nnext";
  static const char expected[] = "中文 é 🎵\nnext";
  if (!pg_win_copy(source,sizeof source-1)) return 3;
  size_t n;
  char *value = pg_win_paste(&n);
  int valid = value && n == sizeof expected-1 && !memcmp(value,expected,n);
  free(value);
  return valid ? 0 : 4;
}
