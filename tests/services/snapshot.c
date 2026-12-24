#include <pangu/services/resources.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define S(x) ((pangu_slice){x, sizeof(x)-1})
static int same(pangu_slice a, pangu_slice b) {
  return a.len == b.len && !memcmp(a.data, b.data, a.len);
}
int main(void) {
  pg_resource_snapshot *s;
  char settings[] = "{\"defaultTools\":[]}", prompt[] = "custom", name[] = "run", body[] = "do $1";
  pg_resource r = {.kind=PG_RESOURCE_PROMPT, .name=S(name), .body=S(body), .path=S("virtual")};
  CHECK(pg_resource_snapshot_create(S(settings), S(prompt), &r, 1, &s) == PG_OK);
  settings[0] = prompt[0] = name[0] = body[0] = '!';
  CHECK(same(pg_resource_settings(s), S("{\"defaultTools\":[]}")));
  CHECK(same(pg_resource_diagnostics(s), S("[]")));
  CHECK(same(pg_resource_system_prompt(s), S("custom")));
  CHECK(pg_resource_count(s) == 1 && !pg_resource_at(s, 1));
  CHECK(same(pg_resource_at(s, 0)->path, S("virtual")));
  char *output;
  size_t n;
  CHECK(pg_resource_expand(s, S("/run task"), &output, &n) == PG_OK);
  CHECK(same(((pangu_slice){output, n}), S("do task")));
  free(output);
  pangu_tool tools[] = {{.name=S("bash")}, {.name=S("external")}};
  pg_resource_binding binding;
  CHECK(pg_resource_bind_tools(s, tools, 2, 1, &binding) == PG_OK);
  pg_resource_snapshot_release(s);
  CHECK(binding.count == 1 && same(binding.tools[0].name, S("external")));
  CHECK(same(binding.prompt, S("custom")));
  pg_resource_binding_release(&binding);
  CHECK(pg_resource_snapshot_create(S(""), S(""), NULL, 0, &s) == PG_OK);
  CHECK(same(pg_resource_settings(s), S("{}")));
  pg_resource_snapshot_release(s);
  CHECK(pg_resource_snapshot_create(S("[]"), S(""), NULL, 0, &s) == PG_INVALID && !s);
  CHECK(pg_resource_snapshot_create(S("{}"), S("\xff"), NULL, 0, &s) == PG_INVALID && !s);
  CHECK(pg_resource_snapshot_create(S("{}"), S(""), NULL, 1, &s) == PG_INVALID && !s);
  r.body = S("a\0b");
  CHECK(pg_resource_snapshot_create(S("{}"), S(""), &r, 1, &s) == PG_INVALID && !s);
  return 0;
}
