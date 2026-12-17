/* Pi utils/hash.ts shortHash operates on UTF-16 code units. */
#ifndef PG_CHAT_HASH_H
#define PG_CHAT_HASH_H
#include <utf8proc.h>
static void mix(uint32_t *a, uint32_t *b, uint32_t c) {
  *a = (*a ^ c) * 2654435761u;
  *b = (*b ^ c) * 1597334677u;
}
static size_t base36(char *out, uint32_t x) {
  size_t n = x >= 36 ? base36(out,x/36) : 0;
  out[n] = "0123456789abcdefghijklmnopqrstuvwxyz"[x%36];
  return n+1;
}
static int hash_units(uint32_t *first,uint32_t *second,pangu_slice raw) {
  uint32_t a=*first,b=*second;
  for (size_t i=0; i<raw.len;) {
    utf8proc_int32_t cp;
    utf8proc_ssize_t n = utf8proc_iterate((const unsigned char *)raw.data+i,
                                          raw.len-i>4 ? 4 : (utf8proc_ssize_t)(raw.len-i),&cp);
    if (n<1) return 0;
    i += (size_t)n;
    if (cp>=65536) {
      cp -= 65536;
      mix(&a,&b,0xd800u+((unsigned)cp>>10));
      cp = 0xdc00+(cp&1023);
    }
    mix(&a,&b,(unsigned)cp);
  }
  *first=a;
  *second=b;
  return 1;
}
static size_t finish_hash(char hash[16],uint32_t a,uint32_t b) {
  a = ((a^(a>>16))*2246822507u) ^ ((b^(b>>13))*3266489909u);
  b = ((b^(b>>16))*2246822507u) ^ ((a^(a>>13))*3266489909u);
  size_t n = base36(hash,b);
  n += base36(hash+n,a);
  return n;
}
#endif
