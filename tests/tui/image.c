#include <pangu/tui/image.h>
#include <stdio.h>
#include <string.h>
static int fails;
#define CHECK(cond) do { if (!(cond)) { fails++; \
  fprintf(stderr, "FAIL %d: %s\n", __LINE__, #cond); } } while (0)
/* Minimal base64 of a 1x1 payload built byte-by-byte for header probes. */
static void b64(const unsigned char *d, size_t n, char *out) {
  static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t o = 0;
  for (size_t i = 0; i < n; i += 3) {
    unsigned v = d[i] << 16 | (i + 1 < n ? d[i + 1] << 8 : 0) |
                 (i + 2 < n ? d[i + 2] : 0);
    out[o++] = t[(v >> 18) & 63];
    out[o++] = t[(v >> 12) & 63];
    out[o++] = i + 1 < n ? t[(v >> 6) & 63] : '=';
    out[o++] = i + 2 < n ? t[v & 63] : '=';
  }
  out[o] = 0;
}
static void png1x1(char *out) {
  /* signature + IHDR len/type + width=2 height=3 + rest padding */
  unsigned char d[64] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A,
                         0, 0, 0, 13, 'I', 'H', 'D', 'R',
                         0, 0, 0, 2, 0, 0, 0, 3};
  memset(d + 24, 8, sizeof d - 24);
  b64(d, sizeof d, out);
}
int main(void) {
  char enc[128];
  unsigned w, h;
  const char *fmt;
  png1x1(enc);
  CHECK(pg_tui_image_info((pangu_slice){enc, strlen(enc)},
                          (pangu_slice){"image/png", 9}, &w, &h, &fmt));
  CHECK(w == 2 && h == 3 && !strcmp(fmt, "png"));
  /* GIF89a 4x5 */
  unsigned char g[10] = {'G', 'I', 'F', '8', '9', 'a', 4, 0, 5, 0};
  b64(g, sizeof g, enc);
  CHECK(pg_tui_image_info((pangu_slice){enc, strlen(enc)},
                          (pangu_slice){"image/gif", 9}, &w, &h, &fmt));
  CHECK(w == 4 && h == 5 && !strcmp(fmt, "gif"));
  /* garbage payload: no info */
  CHECK(!pg_tui_image_info((pangu_slice){"aGVsbG8=", 8},
                           (pangu_slice){"image/png", 9}, &w, &h, &fmt));
  /* mime fallback still names an unknown-but-image type only via fmt when
   * dims parse; undecodable data yields nothing */
  CHECK(!pg_tui_image_info((pangu_slice){NULL, 0},
                           (pangu_slice){"image/png", 9}, &w, &h, &fmt));
  if (!fails)
    puts("image ok");
  return fails ? 1 : 0;
}
