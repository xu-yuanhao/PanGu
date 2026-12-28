/* Draft-7 validation of serialized tool schemas. All state (including compiled
 * patterns and the in-document reference index) belongs to one synchronous
 * call. */
#include <pangu/services/schema.h>
#include <yyjson.h>
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef yyjson_val json;
typedef struct pattern {
  struct pattern *next;
  json *key;
  pcre2_code *code;
} pattern;
typedef struct schema_link {
  struct schema_link *next;
  json *source, *target;
  char *uri;
} schema_link;
typedef struct {
  json *root;
  json **checked;
  size_t count, allocated;
  json *local[16];
  schema_link *ids, *refs;
  pattern *patterns;
  pcre2_match_data *match;
  pangu_status status;
  size_t steps;
  bool report;
  char *message;
  size_t used, capacity;
} validator;

static json *get(json *obj, const char *name) {
  return yyjson_obj_get(obj, name);
}
static json *member(json *obj, json *key) {
  return yyjson_obj_getn(obj, yyjson_get_str(key), yyjson_get_len(key));
}
static bool is(json *v, const char *text) { return yyjson_equals_str(v, text); }
static bool fail(validator *c, pangu_status status) {
  c->status = status;
  return false;
}
static bool integral(json *v) {
  if (!yyjson_is_num(v))
    return false;
  double n = yyjson_get_num(v);
  return yyjson_is_int(v) || n >= 0x1p63 || n <= -0x1p63 ||
         n == (double)(int64_t)n;
}
static bool type(json *name, json *v) {
  if (is(name, "object"))
    return !v || yyjson_is_obj(v);
  if (is(name, "array"))
    return !v || yyjson_is_arr(v);
  if (is(name, "string"))
    return !v || yyjson_is_str(v);
  if (is(name, "integer"))
    return !v || integral(v);
  if (is(name, "number"))
    return !v || yyjson_is_num(v);
  if (is(name, "boolean"))
    return !v || yyjson_is_bool(v);
  if (is(name, "null"))
    return !v || yyjson_is_null(v);
  return false;
}

/* Compare canonical decimal digits, keeping the whole uint64_t domain.
 * In particular 0.3 / 0.1 need not be an integral binary64 quotient. */
typedef struct {
  uint64_t digits;
  int power;
  bool negative;
} decimal;
static decimal number(json *v) {
  char text[64];
  char *end = yyjson_write_number(v, text);
  decimal n = {0};
  char *p = text;
  if (*p == '-') {
    n.negative = true;
    p++;
  }
  bool fractional = false;
  int zeros = 0;
  for (; p < end && *p != 'e' && *p != 'E'; p++) {
    if (*p == '.') {
      fractional = true;
      continue;
    }
    if (fractional)
      n.power--;
    if (*p == '0') {
      if (n.digits)
        zeros++;
      continue;
    }
    for (; zeros; zeros--)
      n.digits *= 10;
    n.digits = n.digits * 10 + (unsigned)(*p - '0');
  }
  if (p < end)
    n.power += atoi(p + 1);
  n.power += zeros;
  if (!n.digits)
    n = (decimal){0};
  return n;
}
static int compare(json *a, json *b) {
  if (yyjson_is_uint(a) && yyjson_is_uint(b)) {
    uint64_t x = yyjson_get_uint(a), y = yyjson_get_uint(b);
    return (x > y) - (x < y);
  }
  double x = yyjson_get_num(a), y = yyjson_get_num(b);
  if (x != y)
    return x > y ? 1 : -1;
  if (yyjson_is_real(a) && yyjson_is_real(b))
    return 0;
  decimal l = number(a), r = number(b);
  int sign = l.negative ? -1 : 1;
  while (l.power < r.power) {
    if (r.digits > UINT64_MAX / 10)
      return -sign;
    r.digits *= 10;
    r.power--;
  }
  while (r.power < l.power) {
    if (l.digits > UINT64_MAX / 10)
      return sign;
    l.digits *= 10;
    l.power--;
  }
  return sign * ((l.digits > r.digits) - (l.digits < r.digits));
}
static bool multiple(json *a, json *b) {
  decimal x = number(a), y = number(b);
  if (!x.digits)
    return true;
  if (x.power < y.power)
    return false;
  uint64_t rem = x.digits % y.digits;
  /* Cancel denominator factors instead of multiplying a large numerator. */
  for (int i = y.power; rem && i < x.power; i++) {
    if (!(y.digits % 2))
      y.digits /= 2;
    if (!(y.digits % 5))
      y.digits /= 5;
    rem = x.digits % y.digits;
  }
  return !rem;
}
static bool same(validator *c, json *a, json *b, unsigned depth) {
  if (depth > 256 || ++c->steps > 1000000)
    return fail(c, PANGU_TOOL_ERROR);
  if (!b)
    return false;
  if (yyjson_is_num(a) && yyjson_is_num(b))
    return compare(a, b) == 0;
  if (yyjson_get_type(a) != yyjson_get_type(b) ||
      yyjson_get_len(a) != yyjson_get_len(b))
    return false;
  size_t i, n;
  json *k, *v;
  if (yyjson_is_obj(a)) {
    yyjson_obj_foreach (a, i, n, k, v)
      if (!same(c, v, member(b, k), depth + 1))
        return false;
    return true;
  }
  if (yyjson_is_arr(a)) {
    yyjson_arr_iter it = yyjson_arr_iter_with(b);
    yyjson_arr_foreach (a, i, n, v)
      if (!same(c, v, yyjson_arr_iter_next(&it), depth + 1))
        return false;
    return true;
  }
  return yyjson_equals(a, b);
}

/* UTF mode gives the dot and quantifiers Unicode scalar semantics. Keep
 * ASCII \d and \w; UCP would widen both. Expand ECMAScript whitespace and
 * long property aliases unsupported by PCRE2 10.42, respecting escapes. */
static char *translate_pattern(validator *c, const char *src, size_t *len) {
  static const char space[] =
      "\\x09-\\x0d "
      "\\u00a0\\u1680\\u2000-\\u200a\\u2028\\u2029\\u202f\\u205f\\u3000\\ufeff";
  char *out = NULL;
  size_t used = 0, cap = 0, start = 0;
  bool in_class = false;
  for (size_t i = 0; i < *len; i++) {
    if (src[i] == '[')
      in_class = true;
    if (src[i] == ']')
      in_class = false;
    if (src[i] != '\\' || i + 1 == *len)
      continue;
    size_t pos = i++;
    char code = src[i];
    const char *replace = NULL;
    char chars[sizeof(space) + 3];
    if (code == 's' || (code == 'S' && !in_class)) {
      if (in_class)
        replace = space;
      else {
        snprintf(chars, sizeof(chars), "[%s%s]", code == 'S' ? "^" : "", space);
        replace = chars;
      }
    } else if (code == 'p' || code == 'P') {
      if (!strncmp(src + i + 1, "{Letter}", 8)) {
        replace = code == 'p' ? "\\p{L}" : "\\P{L}";
        i += 8;
      } else if (!strncmp(src + i + 1, "{digit}", 7)) {
        replace = code == 'p' ? "\\p{Nd}" : "\\P{Nd}";
        i += 7;
      }
    }
    if (!replace)
      continue;
    size_t n = strlen(replace);
    if (used > SIZE_MAX / 2 - n - 1 || *len > SIZE_MAX / 2 - used - n - 1)
      goto error;
    size_t need = used + *len - start + n + 1;
    if (cap < need) {
      cap = 2 * need;
      char *tmp = realloc(out, cap);
      if (!tmp)
        goto error;
      out = tmp;
    }
    memcpy(out + used, src + start, pos - start);
    used += pos - start;
    memcpy(out + used, replace, n);
    used += n;
    start = i + 1;
  }
  if (out) {
    memcpy(out + used, src + start, *len - start + 1);
    *len = used + *len - start;
  }
  return out;
error:
  free(out);
  fail(c, PANGU_NOMEM);
  return NULL;
}

static bool compile_pattern(validator *c, json *s) {
  if (!yyjson_is_str(s))
    return false;
  if (!c->match)
    c->match = pcre2_match_data_create(1, NULL);
  if (!c->match)
    return fail(c, PANGU_NOMEM);
  pattern *p = malloc(sizeof(*p));
  if (!p)
    return fail(c, PANGU_NOMEM);
  int error;
  PCRE2_SIZE offset;
  size_t len = yyjson_get_len(s);
  const char *text = yyjson_get_str(s);
  char *translated = translate_pattern(c, text, &len);
  if (c->status != PANGU_OK) {
    free(p);
    return false;
  }
  p->code =
      pcre2_compile((PCRE2_SPTR)(translated ? translated : text), len,
                    PCRE2_UTF | PCRE2_ALT_BSUX | PCRE2_DOLLAR_ENDONLY |
                        PCRE2_MATCH_UNSET_BACKREF | PCRE2_NEVER_BACKSLASH_C,
                    &error, &offset, NULL);
  free(translated);
  if (!p->code) {
    free(p);
    return fail(c,
                error == PCRE2_ERROR_HEAP_FAILED ? PANGU_NOMEM : PANGU_INVALID);
  }
  p->key = s;
  p->next = c->patterns;
  c->patterns = p;
  return true;
}
static bool matches(validator *c, json *pat, json *v) {
  for (pattern *p = c->patterns; p; p = p->next)
    if (p->key == pat) {
      int rc = pcre2_match(p->code, (PCRE2_SPTR)yyjson_get_str(v),
                           yyjson_get_len(v), 0, 0, c->match, NULL);
      if (rc >= 0)
        return true;
      if (rc == PCRE2_ERROR_NOMATCH)
        return false;
      return fail(c,
                  rc == PCRE2_ERROR_NOMEMORY ? PANGU_NOMEM : PANGU_TOOL_ERROR);
    }
  return fail(c, PANGU_INVALID);
}

/* Identifiers only select embedded resources. Never open a file or URL. */
static char *resolve_uri(validator *c, const char *base, json *name) {
  const char *s = yyjson_get_str(name);
  if (!s || strlen(s) != yyjson_get_len(name))
    return NULL;
  size_t prefix = strcspn(base, "#");
  if (s[strcspn(s, "/#?:")] == ':')
    prefix = 0;
  else if (*s == '/') {
    const char *scheme = strstr(base, "://");
    prefix =
        scheme ? (size_t)(scheme + 3 - base) + strcspn(scheme + 3, "/#?") : 0;
  } else if (*s && *s != '#') {
    while (prefix && base[prefix - 1] != '/')
      prefix--;
  }
  size_t n = yyjson_get_len(name);
  if (n >= SIZE_MAX - prefix) {
    fail(c, PANGU_NOMEM);
    return NULL;
  }
  char *uri = malloc(prefix + n + 1);
  if (!uri) {
    fail(c, PANGU_NOMEM);
    return NULL;
  }
  memcpy(uri, base, prefix);
  memcpy(uri + prefix, s, n + 1);
  if (n && uri[prefix + n - 1] == '#' && strchr(s, '#') == s + n - 1)
    uri[prefix + n - 1] = 0;
  return uri;
}
static schema_link *index_uri(validator *c, schema_link **head, json *s,
                              const char *base, json *name) {
  char *uri = resolve_uri(c, base, name);
  if (!uri)
    return NULL;
  schema_link *item = malloc(sizeof(*item));
  if (!item) {
    free(uri);
    fail(c, PANGU_NOMEM);
    return NULL;
  }
  *item = (schema_link){*head, s, NULL, uri};
  *head = item;
  return item;
}
static int hex(char ch) {
  if (ch >= '0' && ch <= '9')
    return ch - '0';
  if (ch >= 'a' && ch <= 'f')
    return ch - 'a' + 10;
  if (ch >= 'A' && ch <= 'F')
    return ch - 'A' + 10;
  return -1;
}
static json *lookup(validator *c, char *uri) {
  for (schema_link *id = c->ids; id; id = id->next)
    if (!strcmp(id->uri, uri))
      return id->source;
  char *fragment = strchr(uri, '#');
  if (fragment)
    *fragment++ = 0;
  json *target = *uri ? NULL : c->root;
  for (schema_link *id = c->ids; id; id = id->next)
    if (!strcmp(id->uri, uri)) {
      target = id->source;
      break;
    }
  if (!target || !fragment || !*fragment)
    return target;
  char *out = fragment;
  for (char *in = fragment; *in; in++) {
    if (*in == '%') {
      int a = hex(in[1]);
      if (a < 0)
        return NULL;
      int b = hex(in[2]);
      if (b < 0)
        return NULL;
      *out++ = (char)(a * 16 + b);
      in += 2;
    } else
      *out++ = *in;
  }
  return yyjson_ptr_getn(target, fragment, (size_t)(out - fragment));
}

static bool strings(json *array) {
  if (!yyjson_is_arr(array))
    return false;
  size_t i, n;
  json *v;
  yyjson_arr_foreach (array, i, n, v)
    if (!yyjson_is_str(v))
      return false;
  return true;
}
/* Compile every applicable subschema even if a property is absent or an
 * earlier alternative matches. Invalid schemas must not become false probes. */
static bool prepare(validator *c, json *s, const char *base, unsigned depth) {
  if (depth > 256)
    return fail(c, PANGU_TOOL_ERROR);
  if (yyjson_is_bool(s))
    return true;
  if (!yyjson_is_obj(s))
    return false;
  if (c->count == c->allocated) {
    if (c->allocated > SIZE_MAX / 2 / sizeof(json *))
      return fail(c, PANGU_NOMEM);
    json **larger = malloc(2 * c->allocated * sizeof(json *));
    if (!larger)
      return fail(c, PANGU_NOMEM);
    memcpy(larger, c->checked, c->count * sizeof(json *));
    if (c->checked != c->local)
      free(c->checked);
    c->checked = larger;
    c->allocated *= 2;
  }
  c->checked[c->count++] = s;
  json *ref = get(s, "$ref"), *id = get(s, "$id");
  if (ref)
    return index_uri(c, &c->refs, s, base, ref) != NULL;
  if (id) {
    schema_link *entry = index_uri(c, &c->ids, s, base, id);
    if (!entry)
      return false;
    base = entry->uri;
  }
  size_t i, n, j, m;
  json *k, *v, *name, *sub;
  yyjson_obj_foreach (s, i, n, k, v) {
    if (is(k, "type")) {
      if (yyjson_is_arr(v)) {
        if (!yyjson_arr_size(v))
          return false;
        yyjson_arr_foreach (v, j, m, sub)
          if (!type(sub, NULL))
            return false;
      } else if (!type(v, NULL))
        return false;
    } else if (is(k, "required")) {
      if (!strings(v))
        return false;
    } else if (is(k, "enum")) {
      /* Preserve the former validator’s empty-list behavior for generated
       * enum, combinator and tuple schemas. */
      if (!yyjson_is_arr(v))
        return false;
    } else if (is(k, "pattern")) {
      if (!compile_pattern(c, v))
        return false;
    } else if (is(k, "format") || is(k, "title") || is(k, "description")) {
      if (!yyjson_is_str(v))
        return false;
    } else if (is(k, "multipleOf")) {
      if (!yyjson_is_num(v) || yyjson_get_num(v) <= 0)
        return false;
    } else if (is(k, "minimum") || is(k, "maximum") ||
               is(k, "exclusiveMinimum") || is(k, "exclusiveMaximum")) {
      if (!yyjson_is_num(v))
        return false;
    } else if (is(k, "minItems") || is(k, "maxItems") || is(k, "minLength") ||
               is(k, "maxLength") || is(k, "minProperties") ||
               is(k, "maxProperties")) {
      if (!integral(v) || yyjson_get_num(v) < 0)
        return false;
    } else if (is(k, "uniqueItems")) {
      if (!yyjson_is_bool(v))
        return false;
    } else if (is(k, "properties") || is(k, "patternProperties") ||
               is(k, "definitions") || is(k, "$defs") ||
               is(k, "dependencies")) {
      if (!yyjson_is_obj(v))
        return false;
      yyjson_obj_foreach (v, j, m, name, sub) {
        if (is(k, "patternProperties") && !compile_pattern(c, name))
          return false;
        if (is(k, "dependencies") && yyjson_is_arr(sub)) {
          if (!strings(sub))
            return false;
        } else if (!prepare(c, sub, base, depth + 1))
          return false;
      }
    } else if (is(k, "allOf") || is(k, "anyOf") || is(k, "oneOf") ||
               (is(k, "items") && yyjson_is_arr(v))) {
      if (!yyjson_is_arr(v))
        return false;
      yyjson_arr_foreach (v, j, m, sub)
        if (!prepare(c, sub, base, depth + 1))
          return false;
    } else if (is(k, "items") || is(k, "contains") ||
               is(k, "additionalItems") || is(k, "additionalProperties") ||
               is(k, "propertyNames") || is(k, "if") || is(k, "then") ||
               is(k, "else") || is(k, "not")) {
      if (!prepare(c, v, base, depth + 1))
        return false;
    }
  }
  return true;
}

/* Preserve date, time, date-time and ipv4 assertions. Other formats are
 * annotations. */
static bool digit(char ch) { return ch >= '0' && ch <= '9'; }
static int pair(const char *p) {
  return digit(p[0]) && digit(p[1]) ? (p[0] - '0') * 10 + p[1] - '0' : -1;
}
static bool format(validator *c, json *fmt, json *v) {
  bool date = is(fmt, "date"), both = is(fmt, "date-time"),
       ip = is(fmt, "ipv4");
  if (!date && !both && !ip && !is(fmt, "time"))
    return true;
  const char *s = yyjson_get_str(v), *end = s + yyjson_get_len(v);
  if (ip) {
    for (int i = 0; i < 4; i++) {
      if (!digit(*s))
        return false;
      int octet = 0;
      const char *start = s;
      while (digit(*s)) {
        if (s - start == 3)
          return false;
        octet = octet * 10 + *s++ - '0';
      }
      if (octet > 255 || (i != 3 && *s++ != '.'))
        return false;
    }
    return s == end;
  }
  if (date || both) {
    if (!digit(*s))
      return false;
    int year = 0;
    while (digit(*s)) {
      int d = *s++ - '0';
      if (year > (INT32_MAX - d) / 10)
        return fail(c, PANGU_INVALID);
      year = year * 10 + d;
    }
    if (end - s < 6 || s[0] != '-' || s[3] != '-')
      return false;
    int month = pair(s + 1), day = pair(s + 4);
    static const int days[] = {0,  31, 28, 31, 30, 31, 30,
                               31, 31, 30, 31, 30, 31};
    bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    if (month < 1 || month > 12 || day < 1 ||
        day > days[month] + (month == 2 && leap))
      return false;
    s += 6;
    if (date)
      return s == end;
    if (*s != 'T' && *s != 't')
      return false;
    s++;
  }
  if (end - s < 9 || s[2] != ':' || s[5] != ':')
    return false;
  int h = pair(s), m = pair(s + 3), sec = pair(s + 6), offset = 0;
  if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 60)
    return false;
  s += 8;
  if (*s == '.') {
    s++;
    if (!digit(*s))
      return false;
    while (digit(*s))
      s++;
  }
  if (*s == 'Z' || *s == 'z')
    s++;
  else {
    if (end - s != 6 || (*s != '+' && *s != '-') || s[3] != ':')
      return false;
    int oh = pair(s + 1), om = pair(s + 4);
    if (oh < 0 || oh > 23 || om < 0 || om > 59)
      return false;
    offset = (*s == '-' ? -1 : 1) * (oh * 60 + om);
    s += 6;
  }
  return s == end && (sec != 60 || (h * 60 + m - offset + 1440) % 1440 == 1439);
}

typedef struct path {
  const struct path *parent;
  const char *name;
  size_t len;
} path;
static bool append(validator *c, const char *s, size_t n) {
  if (n >= SIZE_MAX - c->used)
    return fail(c, PANGU_NOMEM);
  size_t needed = c->used + n + 1;
  if (needed > c->capacity) {
    size_t cap = needed > SIZE_MAX / 2 ? needed : needed * 2;
    if (cap < 128)
      cap = 128;
    char *p = realloc(c->message, cap);
    if (!p)
      return fail(c, PANGU_NOMEM);
    c->message = p;
    c->capacity = cap;
  }
  memcpy(c->message + c->used, s, n);
  c->used += n;
  c->message[c->used] = 0;
  return true;
}
static bool location(validator *c, const path *at) {
  if (!at)
    return append(c, "root", 4);
  if (at->parent && (!location(c, at->parent) || !append(c, ".", 1)))
    return false;
  return append(c, at->name, at->len);
}
static bool reject(validator *c, const path *at, const char *why) {
  if (!c->report || c->status != PANGU_OK)
    return false;
  if (c->used && !append(c, "\n", 1))
    return false;
  if (append(c, "  - ", 4) && location(c, at) && append(c, ": ", 2))
    append(c, why, strlen(why));
  return false;
}
static bool required(validator *c, json *names, json *v, const path *at) {
  size_t i, n;
  json *key;
  bool valid = true;
  yyjson_arr_foreach (names, i, n, key)
    if (!member(v, key)) {
      path here = {at, yyjson_get_str(key), yyjson_get_len(key)};
      reject(c, &here, "Missing required property '");
      if (c->report && c->status == PANGU_OK && append(c, here.name, here.len))
        append(c, "'.", 2);
      valid = false;
    }
  return valid;
}
static bool evaluate(validator *, json *, json *, const path *, unsigned);
static bool probe(validator *c, json *s, json *v, unsigned depth) {
  bool saved = c->report;
  c->report = false;
  bool ok = evaluate(c, s, v, NULL, depth);
  c->report = saved;
  return ok;
}
static bool object(validator *c, json *s, json *v, const path *at,
                   unsigned depth) {
  size_t i, n, j, m;
  json *key, *value, *k, *sub;
  bool valid = required(c, get(s, "required"), v, at);
  json *props = get(s, "properties"), *patterns = get(s, "patternProperties"),
       *names = get(s, "propertyNames"),
       *extra = get(s, "additionalProperties");
  yyjson_obj_foreach (v, i, n, key, value) {
    if (c->status != PANGU_OK)
      return false;
    path here = {at, yyjson_get_str(key), yyjson_get_len(key)};
    if (names && !evaluate(c, names, key, &here, depth))
      valid = false;
    json *child = member(props, key);
    bool covered = child != NULL;
    if (child && !evaluate(c, child, value, &here, depth))
      valid = false;
    if (patterns)
      yyjson_obj_foreach (patterns, j, m, k, sub) {
        if (matches(c, k, key)) {
          covered = true;
          if (!evaluate(c, sub, value, &here, depth))
            valid = false;
        }
      }
    if (!covered && extra && !evaluate(c, extra, value, &here, depth))
      valid = false;
  }
  json *deps = get(s, "dependencies");
  if (deps)
    yyjson_obj_foreach (deps, i, n, key, sub)
      if (member(v, key)) {
        if (yyjson_is_arr(sub)) {
          if (!required(c, sub, v, at))
            valid = false;
        } else if (!evaluate(c, sub, v, at, depth))
          valid = false;
      }
  return valid;
}
/* Bucket candidate duplicates, then compare structurally. Object order is
 * irrelevant, and equivalent integer and real spellings share a bucket. */
static uint64_t fingerprint(validator *c, json *v, unsigned depth) {
  if (depth > 256) {
    fail(c, PANGU_TOOL_ERROR);
    return 0;
  }
  uint64_t h = yyjson_get_type(v);
  size_t i, n;
  json *k, *item;
  if (yyjson_is_num(v)) {
    double d = yyjson_get_num(v);
    if (d == 0)
      return 0;
    uint64_t bits = 0;
    memcpy(&bits, &d, sizeof(d) < sizeof(bits) ? sizeof(d) : sizeof(bits));
    return bits ^ (bits >> 32);
  }
  if (yyjson_is_str(v)) {
    const unsigned char *p = (const unsigned char *)yyjson_get_str(v);
    for (i = 0; i < yyjson_get_len(v); i++)
      h = h * 16777619u + p[i];
  } else if (yyjson_is_arr(v)) {
    yyjson_arr_foreach (v, i, n, item) {
      h = h * 16777619u + fingerprint(c, item, depth + 1);
    }
  } else if (yyjson_is_obj(v)) {
    yyjson_obj_foreach (v, i, n, k, item) {
      h += fingerprint(c, k, depth + 1) * 16777619u +
           fingerprint(c, item, depth + 1);
    }
  }
  return h;
}
static bool distinct(validator *c, json *array, const path *at) {
  size_t count = yyjson_arr_size(array);
  if (count < 2)
    return true;
  if (count > SIZE_MAX / 2 / sizeof(json *))
    return fail(c, PANGU_NOMEM);
  size_t slots = count * 2 + 1;
  json **seen = calloc(slots, sizeof(*seen));
  if (!seen)
    return fail(c, PANGU_NOMEM);
  size_t i, n;
  json *item;
  bool ok = true;
  yyjson_arr_foreach (array, i, n, item) {
    uint64_t hash = fingerprint(c, item, 0);
    size_t pos = (hash * UINT64_C(11400714819323198485)) % slots;
    while (seen[pos] && c->status == PANGU_OK) {
      if (same(c, item, seen[pos], 0)) {
        ok = reject(c, at, "Array items must be unique.");
        break;
      }
      pos = (pos + 1) % slots;
    }
    if (!ok || c->status != PANGU_OK)
      break;
    seen[pos] = item;
  }
  free(seen);
  return ok && c->status == PANGU_OK;
}

static bool array(validator *c, json *s, json *v, const path *at,
                  unsigned depth) {
  json *items = get(s, "items"), *contains = get(s, "contains"),
       *extra = get(s, "additionalItems");
  bool valid = true;
  if (yyjson_is_true(get(s, "uniqueItems")) && !distinct(c, v, at))
    return false;
  bool tuple = yyjson_is_arr(items);
  yyjson_arr_iter schemas = yyjson_arr_iter_with(items);
  size_t i, n;
  json *value;
  yyjson_arr_foreach (v, i, n, value) {
    if (c->status != PANGU_OK)
      return false;
    json *sub = tuple ? yyjson_arr_iter_next(&schemas) : items;
    if (!sub && tuple)
      sub = extra;
    if (sub) {
      char index[32];
      int len = snprintf(index, sizeof(index), "%zu", i);
      path here = {at, index, (size_t)len};
      if (!evaluate(c, sub, value, &here, depth))
        valid = false;
    }
    if (contains && probe(c, contains, value, depth))
      contains = NULL;
  }
  if (contains)
    return reject(c, at, "Array must contain an item matching 'contains'.");
  return valid;
}
static bool bounds(validator *c, json *s, const path *at, size_t size,
                   const char *min, const char *max) {
  json *lo = get(s, min), *hi = get(s, max);
  if (lo && size < yyjson_get_num(lo))
    return reject(c, at, min);
  if (hi && size > yyjson_get_num(hi))
    return reject(c, at, max);
  return true;
}
static bool evaluate(validator *c, json *s, json *v, const path *at,
                     unsigned depth) {
  if (c->status != PANGU_OK)
    return false;
  if (depth > 256 || ++c->steps > 1000000)
    return fail(c, PANGU_TOOL_ERROR);
  if (yyjson_is_bool(s))
    return yyjson_is_true(s) ||
           reject(c, at, "Value rejected by false schema.");
  if (get(s, "$ref")) {
    for (schema_link *r = c->refs; r; r = r->next)
      if (r->source == s)
        return evaluate(c, r->target, v, at, depth + 1);
    return fail(c, PANGU_INVALID);
  }
  bool valid = true;
  size_t i, n;
  json *sub, *t = get(s, "type");
  if (t) {
    bool ok = type(t, v);
    yyjson_arr_foreach (t, i, n, sub)
      if (type(sub, v)) {
        ok = true;
        break;
      }
    if (!ok)
      return reject(c, at, "Value type not permitted by 'type' constraint.");
  }
  json *constant = get(s, "const");
  if (constant && !same(c, constant, v, 0))
    return reject(c, at, "Target value and comparison value are not equal");
  json *choices = get(s, "enum");
  if (choices) {
    bool found = false;
    yyjson_arr_foreach (choices, i, n, sub)
      if (same(c, sub, v, 0)) {
        found = true;
        break;
      }
    if (!found)
      return reject(c, at, "Value not permitted by 'enum' constraint.");
  }
  if (yyjson_is_num(v)) {
    json *min = get(s, "minimum"), *max = get(s, "maximum"),
         *lo = get(s, "exclusiveMinimum"), *hi = get(s, "exclusiveMaximum"),
         *div = get(s, "multipleOf");
    if ((min && compare(v, min) < 0) || (lo && compare(v, lo) <= 0))
      valid = reject(c, at, "Value below allowed minimum.");
    if ((max && compare(v, max) > 0) || (hi && compare(v, hi) >= 0))
      valid = reject(c, at, "Value above allowed maximum.");
    if (div && !multiple(v, div))
      valid = reject(c, at, "Value violates 'multipleOf'.");
  } else if (yyjson_is_str(v)) {
    if (get(s, "minLength") || get(s, "maxLength")) {
      size_t count = 0;
      const unsigned char *text = (const unsigned char *)yyjson_get_str(v);
      for (i = 0; i < yyjson_get_len(v); i++)
        if ((text[i] & 0xc0) != 0x80)
          count++;
      if (!bounds(c, s, at, count, "minLength", "maxLength"))
        valid = false;
    }
    json *pat = get(s, "pattern");
    if (pat && !matches(c, pat, v))
      valid = reject(
          c, at, "Failed to match regex specified by 'pattern' constraint.");
    if (!format(c, get(s, "format"), v))
      valid = reject(c, at, "Invalid string format.");
  } else if (yyjson_is_obj(v)) {
    if (!bounds(c, s, at, yyjson_obj_size(v), "minProperties", "maxProperties"))
      valid = false;
    if (!object(c, s, v, at, depth + 1))
      valid = false;
  } else if (yyjson_is_arr(v)) {
    if (!bounds(c, s, at, yyjson_arr_size(v), "minItems", "maxItems"))
      valid = false;
    if (!array(c, s, v, at, depth + 1))
      valid = false;
  }
  yyjson_arr_foreach (get(s, "allOf"), i, n, sub)
    if (!evaluate(c, sub, v, at, depth + 1))
      valid = false;
  json *any = get(s, "anyOf"), *one = get(s, "oneOf"), *neg = get(s, "not"),
       *cond = get(s, "if");
  if (any) {
    bool found = false;
    yyjson_arr_foreach (any, i, n, sub)
      if (probe(c, sub, v, depth + 1)) {
        found = true;
        break;
      }
    if (!found)
      valid = reject(c, at, "Failed to validate against any child schema.");
  }
  if (one) {
    size_t count = 0;
    yyjson_arr_foreach (one, i, n, sub)
      if (probe(c, sub, v, depth + 1) && ++count > 1)
        break;
    if (count != 1)
      valid =
          reject(c, at, "Failed to validate against exactly one child schema.");
  }
  if (neg && probe(c, neg, v, depth + 1))
    valid = reject(c, at, "Value matches disallowed schema.");
  if (cond) {
    json *branch = get(s, probe(c, cond, v, depth + 1) ? "then" : "else");
    if (branch && !evaluate(c, branch, v, at, depth + 1))
      valid = false;
  }
  return valid && c->status == PANGU_OK;
}

static bool compile(validator *c) {
  c->checked = c->local;
  c->allocated = sizeof(c->local) / sizeof(*c->local);
  if (!prepare(c, c->root, "", 0))
    return false;
  /* A pointer can also target a schema under an extension keyword. Compile
   * that node before using it. Never follow a reference during evaluation
   * unless its target has been checked. */
  schema_link *end = NULL;
  while (c->refs != end) {
    schema_link *head = c->refs;
    for (schema_link *r = head; r != end; r = r->next) {
      r->target = lookup(c, r->uri);
      if (!r->target)
        return false;
      size_t i = 0;
      while (i < c->count && c->checked[i] != r->target)
        i++;
      if (i == c->count && !prepare(c, r->target, "", 0))
        return false;
    }
    end = head;
  }
  return true;
}
static void free_links(schema_link *head) {
  while (head) {
    schema_link *next = head->next;
    free(head->uri);
    free(head);
    head = next;
  }
}
pangu_status pg_schema_check(pangu_slice schema, pangu_slice args,
                             pangu_arguments_sink diagnostic, void *ctx) {
  if ((!schema.data && schema.len) || (!args.data && args.len))
    return PANGU_INVALID;
  yyjson_read_err error = {0};
  yyjson_doc *sd =
      yyjson_read_opts((char *)schema.data, schema.len, 0, NULL, &error);
  yyjson_doc *ad =
      sd ? yyjson_read_opts((char *)args.data, args.len, 0, NULL, &error)
         : NULL;
  validator c = {.root = yyjson_doc_get_root(sd), .report = diagnostic != NULL};
  const char *reason = NULL;
  if (error.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION)
    c.status = PANGU_NOMEM;
  else if (!sd) {
    c.status = PANGU_INVALID;
    reason = "  - root: Invalid JSON Schema";
  } else if (!ad) {
    c.status = PANGU_TOOL_ERROR;
    reason = "  - root: Invalid arguments JSON";
  } else if (!compile(&c)) {
    if (c.status == PANGU_OK)
      c.status = PANGU_INVALID;
    reason = "  - root: Invalid JSON Schema (unresolvable reference or invalid "
             "keyword)";
  } else if (!evaluate(&c, c.root, yyjson_doc_get_root(ad), NULL, 0) &&
             c.status == PANGU_OK)
    c.status = PANGU_TOOL_ERROR;
  if (diagnostic &&
      (c.status == PANGU_INVALID || c.status == PANGU_TOOL_ERROR)) {
    if (!reason)
      reason = "  - root: Schema evaluation limit exceeded";
    pangu_status st =
        diagnostic(ctx, c.used ? (pangu_slice){c.message, c.used}
                               : (pangu_slice){reason, strlen(reason)});
    if (st != PANGU_OK)
      c.status = st;
  }
  free(c.message);
  if (c.checked != c.local)
    free(c.checked);
  free_links(c.refs);
  free_links(c.ids);
  while (c.patterns) {
    pattern *p = c.patterns;
    c.patterns = p->next;
    pcre2_code_free(p->code);
    free(p);
  }
  pcre2_match_data_free(c.match);
  yyjson_doc_free(ad);
  yyjson_doc_free(sd);
  return c.status;
}

pangu_status pg_schema_validate(void *ctx, pangu_slice schema,
                                pangu_slice args) {
  (void)ctx;
  if ((!schema.data && schema.len) || (!args.data && args.len))
    return PANGU_INVALID;
  pangu_status status = pg_schema_check(schema, args, NULL, NULL);
  return status == PANGU_INVALID ? PANGU_TOOL_ERROR : status;
}
