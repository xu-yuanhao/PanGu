#include <pangu/tui/image.h>
#include <stdlib.h>
#include <string.h>
/* Presentation-only probe: recover pixel dimensions from a base64 image
 * payload without decoding pixels. Supports PNG, GIF, JPEG and WebP, the
 * formats the image pipeline emits; anything else reports no info. */
static int b64val(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}
static unsigned char *b64dec(pangu_slice in, size_t *out_len) {
  size_t cap = in.len / 4 * 3 + 3, n = 0;
  unsigned char *o = malloc(cap);
  if (!o)
    return NULL;
  unsigned acc = 0;
  int bits = 0;
  for (size_t i = 0; i < in.len; i++) {
    unsigned char c = (unsigned char)in.data[i];
    if (c == '=')
      break;
    int v = b64val(c);
    if (v < 0)
      continue; /* tolerate whitespace */
    acc = (acc << 6) | (unsigned)v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      o[n++] = (unsigned char)(acc >> bits);
    }
  }
  *out_len = n;
  return o;
}
static unsigned be32(const unsigned char *p) {
  return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) |
         ((unsigned)p[2] << 8) | p[3];
}
static unsigned le16(const unsigned char *p) {
  return (unsigned)p[0] | ((unsigned)p[1] << 8);
}
static int png(const unsigned char *d, size_t n, unsigned *w, unsigned *h) {
  /* 8-byte signature, then IHDR length/type/width/height. */
  if (n < 24 || memcmp(d, "\x89PNG\r\n\x1a\n", 8))
    return 0;
  if (memcmp(d + 12, "IHDR", 4))
    return 0;
  *w = be32(d + 16);
  *h = be32(d + 20);
  return *w && *h;
}
static int gif(const unsigned char *d, size_t n, unsigned *w, unsigned *h) {
  if (n < 10 || memcmp(d, "GIF8", 4))
    return 0;
  *w = le16(d + 6);
  *h = le16(d + 8);
  return *w && *h;
}
static int jpeg(const unsigned char *d, size_t n, unsigned *w, unsigned *h) {
  if (n < 4 || d[0] != 0xFF || d[1] != 0xD8)
    return 0;
  size_t p = 2;
  while (p + 9 < n) {
    if (d[p] != 0xFF) {
      p++;
      continue;
    }
    unsigned char m = d[p + 1];
    if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
      *h = ((unsigned)d[p + 5] << 8) | d[p + 6];
      *w = ((unsigned)d[p + 7] << 8) | d[p + 8];
      return *w && *h;
    }
    if (m == 0xD8 || m == 0xD9 || (m >= 0xD0 && m <= 0xD7)) {
      p += 2;
      continue;
    }
    unsigned seg = ((unsigned)d[p + 2] << 8) | d[p + 3];
    if (seg < 2)
      return 0;
    p += 2 + seg;
  }
  return 0;
}
static int webp(const unsigned char *d, size_t n, unsigned *w, unsigned *h) {
  if (n < 30 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WEBP", 4))
    return 0;
  if (!memcmp(d + 12, "VP8X", 4)) {
    *w = 1 + (unsigned)d[24] + ((unsigned)d[25] << 8) +
         ((unsigned)d[26] << 16);
    *h = 1 + (unsigned)d[27] + ((unsigned)d[28] << 8) +
         ((unsigned)d[29] << 16);
    return 1;
  }
  if (!memcmp(d + 12, "VP8 ", 4)) {
    /* Lossy: frame tag then 0x9d012a then 14-bit dims. */
    if (n < 30 || d[23] != 0x9D || d[24] != 0x01 || d[25] != 0x2A)
      return 0;
    *w = ((unsigned)d[26] | ((unsigned)d[27] << 8)) & 0x3FFF;
    *h = ((unsigned)d[28] | ((unsigned)d[29] << 8)) & 0x3FFF;
    return *w && *h;
  }
  if (!memcmp(d + 12, "VP8L", 4) && n >= 25) {
    unsigned bits = d[21] | ((unsigned)d[22] << 8) | ((unsigned)d[23] << 16) |
                    ((unsigned)d[24] << 24);
    *w = (bits & 0x3FFF) + 1;
    *h = ((bits >> 14) & 0x3FFF) + 1;
    return 1;
  }
  return 0;
}
int pg_tui_image_info(pangu_slice base64, pangu_slice mime_type,
                      unsigned *width, unsigned *height,
                      const char **format) {
  if (!base64.data || !base64.len || !width || !height || !format)
    return 0;
  *width = *height = 0;
  *format = NULL;
  size_t n = 0;
  unsigned char *d = b64dec(base64, &n);
  if (!d)
    return 0;
  int ok = png(d, n, width, height);
  if (ok)
    *format = "png";
  else if ((ok = gif(d, n, width, height)))
    *format = "gif";
  else if ((ok = jpeg(d, n, width, height)))
    *format = "jpeg";
  else if ((ok = webp(d, n, width, height)))
    *format = "webp";
  (void)mime_type; /* container sniffing decides; mime is only a hint */
  free(d);
  return ok;
}
