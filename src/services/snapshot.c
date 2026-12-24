#include "snapshot-internal.h"
#include <ctype.h>
#include <stdio.h>
void pg_resource_snapshot_release(pg_resource_snapshot *s) {
  if (!s || atomic_fetch_sub(&s->refs, 1) != 1)
    return;
  for (size_t i = 0; i < s->count; ++i) {
    pg_resource *r = &s->items[i];
    free((void *)r->name.data);
    free((void *)r->description.data);
    free((void *)r->path.data);
    free((void *)r->body.data);
  }
  for (size_t i = 0; i < s->visited_count; ++i)
    free(s->visited[i]);
  free(s->visited);
  free(s->items);
  free(s->diagnostics.data);
  free(s->settings);
  free(s->system);
  free(s->custom);
  free(s->append);
  free(s->cwd);
  free(s);
}
static pg_status snapshot_text(pangu_slice input, pangu_slice *out) {
  if (input.len > SIZE_MAX / 8 ||
      (input.len && (!input.data || memchr(input.data, 0, input.len))))
    return PG_INVALID;
  if (input.len) {
    /* Use the same UTF-8 validator as settings JSON, even for raw prompts. */
    yyjson_mut_val val = {0};
    yyjson_mut_set_strn(&val, input.data, input.len);
    yyjson_write_err error = {0};
    char *encoded = yyjson_mut_val_write_opts(&val, 0, NULL, NULL, &error);
    if (!encoded)
      return error.code == YYJSON_WRITE_ERROR_MEMORY_ALLOCATION ? PG_NOMEM : PG_INVALID;
    free(encoded);
  }
  *out = (pangu_slice){copy(input.data, input.len), input.len};
  return out->data ? PG_OK : PG_NOMEM;
}

pg_status pg_resource_snapshot_create(pangu_slice settings, pangu_slice prompt,
                                      const pg_resource *items, size_t count,
                                      pg_resource_snapshot **out) {
  if (!out) return PG_INVALID;
  *out = NULL;
  if ((count && !items) || count > SIZE_MAX / sizeof(*items) ||
      settings.len > SIZE_MAX / 8 || (settings.len && !settings.data))
    return PG_INVALID;
  if (!settings.len) settings = (pangu_slice){"{}", 2};
  yyjson_read_err error = {0};
  yyjson_doc *doc = yyjson_read_opts((char *)settings.data, settings.len, 0, NULL, &error);
  if (!doc)
    return error.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION ? PG_NOMEM : PG_INVALID;
  int object = yyjson_is_obj(yyjson_doc_get_root(doc));
  yyjson_doc_free(doc);
  if (!object) return PG_INVALID;
  pg_resource_snapshot *s = calloc(1, sizeof(*s));
  if (!s) return PG_NOMEM;
  atomic_init(&s->refs, 1);
  s->settings = copy(settings.data, settings.len);
  s->settings_len = settings.len;
  s->final_prompt = 1;
  if (count) s->items = calloc(count, sizeof(*items));
  pg_status st = PG_NOMEM;
  if (!s->settings || (count && !s->items) || !str(&s->diagnostics, "[]"))
    goto fail;
  pangu_slice text;
  st = snapshot_text(prompt, &text);
  if (st) goto fail;
  s->system = (char *)text.data;
  s->system_len = text.len;
  for (size_t i = 0; i < count; ++i) {
    const pg_resource *src = items + i;
    if ((unsigned)src->kind > PG_RESOURCE_PROMPT || !src->name.len) {
      st = PG_INVALID;
      goto fail;
    }
    pg_resource *dst = &s->items[s->count++];
    dst->kind = src->kind;
    dst->project = src->project;
    dst->disable_model_invocation = src->disable_model_invocation;
    st = snapshot_text(src->name, &dst->name);
    if (!st) st = snapshot_text(src->description, &dst->description);
    if (!st) st = snapshot_text(src->path, &dst->path);
    if (!st) st = snapshot_text(src->body, &dst->body);
    if (st) goto fail;
  }
  *out = s;
  return PG_OK;
fail:
  pg_resource_snapshot_release(s);
  return st;
}

pangu_slice pg_resource_settings(const pg_resource_snapshot *s) {
  return s ? (pangu_slice){s->settings, s->settings_len} : (pangu_slice){0};
}
pangu_slice pg_resource_system_prompt(const pg_resource_snapshot *s) {
  return s ? (pangu_slice){s->system, s->system_len} : (pangu_slice){0};
}
pangu_slice pg_resource_diagnostics(const pg_resource_snapshot *s) {
  return s ? (pangu_slice){s->diagnostics.data, s->diagnostics.len}
           : (pangu_slice){0};
}
size_t pg_resource_count(const pg_resource_snapshot *s) {
  return s ? s->count : 0;
}
const pg_resource *pg_resource_at(const pg_resource_snapshot *s, size_t i) {
  return s && i < s->count ? &s->items[i] : NULL;
}
static int xml(buffer *b, pangu_slice text) {
  for (size_t i = 0; i < text.len; ++i) {
    const char *entity = text.data[i] == '&'    ? "&amp;"
                         : text.data[i] == '<'  ? "&lt;"
                         : text.data[i] == '>'  ? "&gt;"
                         : text.data[i] == '\"' ? "&quot;"
                         : text.data[i] == '\'' ? "&apos;"
                                                : NULL;
    if (entity) {
      if (!str(b, entity))
        return 0;
    } else if (!add(b, text.data + i, 1))
      return 0;
  }
  return 1;
}
static int section(buffer *b, const char *tag, const char *text, size_t len) {
  return str(b, "\n\n<") && str(b, tag) && str(b, ">\n") && add(b, text, len) &&
         str(b, "\n</") && str(b, tag) && str(b, ">");
}
/* Pi system-prompt.ts and built-in tool contributions. Do not advertise
 * upstream-only SDK files or shell environment variables. */
enum { READ, BASH, EDIT, WRITE, POWERSHELL, GREP, FIND, LS, BUILTINS };
static const struct {
  const char *name, *snippet, *rules;
} contributions[BUILTINS] = {
  {"read", "Read file contents", "- Use read to examine files instead of cat or sed.\n"},
  {"bash", "Execute bash commands (ls, grep, find, etc.)", NULL},
  {"edit", "Make precise file edits with exact text replacement, including multiple disjoint edits in one call",
   "- Use edit for precise changes (edits[].oldText must match exactly)\n"
   "- When changing multiple separate locations in one file, use one edit call with multiple entries in edits[] instead of multiple edit calls\n"
   "- Each edits[].oldText is matched against the original file, not after earlier edits are applied. Do not emit overlapping or nested edits. Merge nearby changes into one edit.\n"
   "- Keep edits[].oldText as small as possible while still being unique in the file. Do not pad with large unchanged regions.\n"},
  {"write", "Create or overwrite files", "- Use write only for new files or complete rewrites.\n"},
  {"powershell", "Execute PowerShell commands", NULL},
  {"grep", "Search file contents for patterns (respects .gitignore)", NULL},
  {"find", "Find files by glob pattern (respects .gitignore)", NULL},
  {"ls", "List directory contents", NULL}
};
typedef struct {
  int enabled[BUILTINS];
  size_t order[BUILTINS], count;
} prompt_tools;
static pg_status prompt_selection(const pg_resource_snapshot *s, prompt_tools *tools) {
  yyjson_doc *doc = yyjson_read(s->settings, s->settings_len, 0);
  if (!doc) return PG_NOMEM;
  yyjson_val *array = yyjson_obj_get(yyjson_doc_get_root(doc), "defaultTools");
  if (!yyjson_is_arr(array)) {
    for (size_t i = 0; i < 4; ++i) {
      size_t builtin = i;
#ifdef _WIN32
      if (builtin == BASH) builtin = POWERSHELL;
#endif
      tools->enabled[builtin] = 1;
      tools->order[tools->count++] = builtin;
    }
  } else {
    size_t i, n;
    yyjson_val *value;
    yyjson_arr_foreach(array, i, n, value) {
      for (size_t j = 0; j < BUILTINS; ++j)
        if (!tools->enabled[j] && yyjson_equals_str(value, contributions[j].name)) {
          tools->enabled[j] = 1;
          tools->order[tools->count++] = j;
        }
    }
  }
  yyjson_doc_free(doc);
  return PG_OK;
}
static pg_status default_prompt(buffer *prompt, const prompt_tools *tools) {
  buffer list = {0}, rules = {0};
  const int *on = tools->enabled;
  int ok = str(prompt, "You are an expert assistant operating inside PanGu, an agent harness. "
               "You help users by reading files, executing commands, editing code, and writing new files.");
  if ((on[BASH] || on[POWERSHELL]) && !on[GREP] && !on[FIND] && !on[LS])
    ok = ok && str(&rules, !on[POWERSHELL] ? "- Use bash for file operations like ls, rg, find\n" :
         on[BASH] ? "- Use bash or PowerShell for file operations like listing, searching, and finding files\n" :
                    "- Use PowerShell for file operations like listing, searching, and finding files\n");
  for (size_t i = 0; ok && i < tools->count; ++i) {
    size_t j = tools->order[i];
    ok = str(&list, i ? "\n- " : "- ") && str(&list, contributions[j].name) &&
         str(&list, ": ") && str(&list, contributions[j].snippet);
    if (contributions[j].rules) ok = ok && str(&rules, contributions[j].rules);
  }
  if (!tools->count) ok = ok && str(&list, "(none)");
  static const char docs[] =
      "PanGu documentation (read only when the user asks about PanGu itself, its SDK, extensions, skills, or TUI):\n"
      "- Main documentation: README.md in the PanGu source tree\n"
      "- Examples: examples/core/, examples/agent/, examples/services/ and examples/tui/ in the PanGu source tree\n"
      "- Follow related documentation links before implementing changes to PanGu.";
  ok = ok && str(&list, "\n\nIn addition to the tools above, you may have access to other custom tools depending on the project.") &&
       str(&rules, "- Be concise in your responses\n- Show file paths clearly when working with files") &&
       section(prompt, "tools", list.data, list.len) && section(prompt, "rules", rules.data, rules.len) &&
       section(prompt, "docs", docs, sizeof(docs)-1);
  free(list.data);
  free(rules.data);
  return ok ? PG_OK : PG_NOMEM;
}

static pg_status render_prompt(const pg_resource_snapshot *s, const prompt_tools *tools,
                               pangu_slice *out) {
  buffer prompt = {0};
  pg_status st = PG_OK;
  if (!s->custom_len) st = default_prompt(&prompt, tools);
  else if (!add(&prompt, s->custom, s->custom_len)) st = PG_NOMEM;
  if (!st && s->append_len && !section(&prompt, "addendum", s->append, s->append_len))
    st = PG_NOMEM;
  buffer contexts = {0};
  for (size_t i = 0; i < s->count && !st; ++i) {
    pg_resource *v = &s->items[i];
    if (v->kind != PG_RESOURCE_CONTEXT) continue;
    if ((!contexts.len && !str(&contexts, "Project-specific instructions and guidelines:")) ||
        !str(&contexts, "\n\n<project_instructions path=\"") || !xml(&contexts, v->path) ||
        !str(&contexts, "\">\n") || !add(&contexts, v->body.data, v->body.len) ||
        !str(&contexts, "\n</project_instructions>")) st = PG_NOMEM;
  }
  if (!st && contexts.len && !section(&prompt, "project_context", contexts.data, contexts.len))
    st = PG_NOMEM;
  free(contexts.data);
  buffer skills = {0};
  int read_tool = tools->enabled[READ], bash_tool = tools->enabled[BASH];
  size_t visible_skills = 0;
  for (size_t i = 0; i < s->count; ++i)
    if ((read_tool || bash_tool) && s->items[i].kind == PG_RESOURCE_SKILL &&
        !s->items[i].disable_model_invocation)
      ++visible_skills;
  if (visible_skills &&
      (!str(&skills, "The following skills provide specialized instructions for specific tasks.\n") ||
       !str(&skills, read_tool ? "Use the read tool to load a skill's file when the task matches its description.\n"
                               : "Use bash to load a skill's file when the task matches its description.\n") ||
       !str(&skills, "When a skill file references a relative "
           "path, resolve it against the skill directory (parent of SKILL.md / "
           "dirname of the path) and use that absolute path in tool "
           "commands.\n\n<available_skills>")))
    st = PG_NOMEM;
  for (size_t i = 0; i < s->count && !st; ++i) {
    pg_resource *v = &s->items[i];
    if ((read_tool || bash_tool) && v->kind == PG_RESOURCE_SKILL &&
        !v->disable_model_invocation) {
      if (!str(&skills, "\n  <skill>\n    <name>") || !xml(&skills, v->name) ||
          !str(&skills, "</name>\n    <description>") ||
          !xml(&skills, v->description) ||
          !str(&skills, "</description>\n    <location>") ||
          !xml(&skills, v->path) || !str(&skills, "</location>\n  </skill>"))
        st = PG_NOMEM;
    }
  }
  if (visible_skills && (!str(&skills, "\n</available_skills>") ||
                         !section(&prompt, "skills", skills.data, skills.len)))
    st = PG_NOMEM;
  free(skills.data);
  if (!st && !section(&prompt, "cwd", s->cwd, strlen(s->cwd)))
    st = PG_NOMEM;
  if (st) free(prompt.data);
  else *out = (pangu_slice){prompt.data, prompt.len};
  return st;
}

pg_status pg_resource_bind_tools(const pg_resource_snapshot *s, const pangu_tool *available,
                                 size_t count, int use_defaults, pg_resource_binding *out) {
  if (!out) return PG_INVALID;
  *out = (pg_resource_binding){0};
  if (!s || (count && !available) || count > SIZE_MAX / sizeof(*available)) return PG_INVALID;
  prompt_tools allowed = {0}, active = {0};
  pg_status st = use_defaults ? prompt_selection(s, &allowed) : PG_OK;
  if (st) return st;
  pangu_tool *tools = count ? malloc(count * sizeof(*tools)) : NULL;
  if (count && !tools) return PG_NOMEM;
  size_t used = 0;
  for (size_t i = 0; i < count; ++i) {
    pangu_slice name = available[i].name;
    if (!name.data || !name.len || memchr(name.data, 0, name.len)) {
      free(tools);
      return PG_INVALID;
    }
    size_t j = 0;
    while (j < BUILTINS && (strlen(contributions[j].name) != name.len ||
           memcmp(contributions[j].name, name.data, name.len))) ++j;
    if (j < BUILTINS) {
      if (use_defaults && !allowed.enabled[j]) continue;
      if (!active.enabled[j]) {
        active.enabled[j] = 1;
        active.order[active.count++] = j;
      }
    }
    tools[used++] = available[i];
  }
  if (s->final_prompt) {
    char *prompt = copy(s->system, s->system_len);
    if (!prompt) st = PG_NOMEM;
    else out->prompt = (pangu_slice){prompt, s->system_len};
  } else st = render_prompt(s, &active, &out->prompt);
  if (st) { free(tools); return st; }
  out->tools = tools;
  out->count = used;
  return PG_OK;
}
void pg_resource_binding_release(pg_resource_binding *binding) {
  if (!binding) return;
  free((void *)binding->tools);
  free((void *)binding->prompt.data);
  *binding = (pg_resource_binding){0};
}


pg_status pg_snapshot_default_prompt(const pg_resource_snapshot *s, pangu_slice *out) {
  prompt_tools tools = {0};
  pg_status st = prompt_selection(s, &tools);
  return st ? st : render_prompt(s, &tools, out);
}
/* Template expansion is a single pass over source, never over substituted data.
 */
pg_status pg_resource_expand(const pg_resource_snapshot *s, pangu_slice input,
                             char **output, size_t *length) {
  if (!s || !output || !length || (!input.data && input.len) ||
      (input.len && memchr(input.data, 0, input.len)))
    return PG_INVALID;
  *output = NULL;
  *length = 0;
  const pg_resource *t = NULL;
  size_t command = 1;
  if (input.len && input.data[0] == '/') {
    while (command < input.len && !isspace((unsigned char)input.data[command]))
      ++command;
    for (size_t i = 0; i < s->count; ++i)
      if (s->items[i].kind == PG_RESOURCE_PROMPT &&
          s->items[i].name.len == command - 1 &&
          !memcmp(s->items[i].name.data, input.data + 1, command - 1)) {
        t = &s->items[i];
        break;
      }
  }
  if (!t) {
    *output = copy(input.data, input.len);
    if (!*output)
      return PG_NOMEM;
    *length = input.len;
    return PG_OK;
  }
  char **args = NULL;
  size_t count = 0;
  buffer token = {0};
  int quote = 0, started = 0;
  pg_status st = PG_OK;
  for (size_t i = command; i <= input.len; ++i) {
    unsigned char c = i < input.len ? (unsigned char)input.data[i] : 0;
    if (quote && c) {
      if (c == quote)
        quote = 0;
      else if (!add(&token, (const char *)&input.data[i], 1)) {
        st = PG_NOMEM;
        break;
      }
    } else if (c == '\'' || c == '"') {
      quote = c;
      started = 1;
    } else if (!c || isspace(c)) {
      if (started) {
        char **next = realloc(args, (count + 1) * sizeof(*args));
        if (!next) {
          st = PG_NOMEM;
          break;
        }
        args = next;
        args[count] = copy(token.data ? token.data : "", token.len);
        if (!args[count]) {
          st = PG_NOMEM;
          break;
        }
        ++count;
        token.len = 0;
        if (token.data)
          token.data[0] = 0;
        started = 0;
      }
    } else {
      started = 1;
      if (!add(&token, input.data + i, 1)) {
        st = PG_NOMEM;
        break;
      }
    }
  }
  buffer result = {0};
  const char *body = t->body.data;
  size_t n = t->body.len;
  for (size_t i = 0; i < n && !st;) {
    if (body[i] != '$') {
      if (!add(&result, body + i++, 1))
        st = PG_NOMEM;
      continue;
    }
    size_t begin = i++, target = i;
    int brace = i < n && body[i] == '{';
    if (brace)
      target = ++i;
    int all = 0;
    size_t index = 0;
    if (i < n && body[i] == '@') {
      all = 1;
      ++i;
    } else if (n - i >= 9 && !memcmp(body + i, "ARGUMENTS", 9)) {
      all = 1;
      i += 9;
    } else {
      while (i < n && isdigit((unsigned char)body[i])) {
        if (index > SIZE_MAX / 10) {
          st = PG_INVALID;
          break;
        }
        index = index * 10 + (size_t)(body[i++] - '0');
      }
    }
    size_t from = all     ? 0
                  : index ? index - 1
                          : count,
           to = all            ? count
                : from < count ? from + 1
                               : count;
    const char *fallback = NULL;
    size_t fallback_len = 0;
    if (i == target) {
      i = begin + 1;
      if (!add(&result, "$", 1))
        st = PG_NOMEM;
      continue;
    }
    if (brace && i + 1 < n && body[i] == ':' && body[i + 1] == '-') {
      size_t start = i + 2;
      i = start;
      while (i < n && body[i] != '}')
        ++i;
      fallback = body + start;
      fallback_len = i - start;
    } else if (brace && all && i < n && body[i] == ':') {
      ++i;
      size_t pos = 0;
      while (i < n && isdigit((unsigned char)body[i])) {
        if (pos > SIZE_MAX / 10) {
          st = PG_INVALID;
          break;
        }
        pos = pos * 10 + (size_t)(body[i++] - '0');
      }
      from = pos ? pos - 1 : 0;
      to = count;
      if (i < n && body[i] == ':') {
        ++i;
        size_t amount = 0;
        while (i < n && isdigit((unsigned char)body[i])) {
          if (amount > SIZE_MAX / 10) {
            st = PG_INVALID;
            break;
          }
          amount = amount * 10 + (size_t)(body[i++] - '0');
        }
        to = amount > count          ? count
             : from > count - amount ? count
                                     : from + amount;
      }
    }
    if (brace) {
      if (i >= n || body[i] != '}') {
        i = begin + 1;
        if (!add(&result, "$", 1))
          st = PG_NOMEM;
        continue;
      }
      ++i;
    }
    buffer value = {0};
    for (size_t j = from; j < to && j < count; ++j) {
      if (j > from && !str(&value, " "))
        st = PG_NOMEM;
      if (!str(&value, args[j]))
        st = PG_NOMEM;
    }
    if (!st && !add(&result,
                    value.len  ? value.data
                    : fallback ? fallback
                               : "",
                    value.len ? value.len : fallback_len))
      st = PG_NOMEM;
    free(value.data);
  }
  for (size_t i = 0; i < count; ++i)
    free(args[i]);
  free(args);
  free(token.data);
  if (st) {
    free(result.data);
    return st;
  }
  if (!result.data)
    result.data = copy("", 0);
  if (!result.data)
    return PG_NOMEM;
  *output = result.data;
  *length = result.len;
  return PG_OK;
}
