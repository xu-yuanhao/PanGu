#include <pangu/tui/completion.h>
#include <pangu/tui/plugin.h>
#include <pangu/agent/approval.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include <pangu/services/model.h>
#include <pangu/services/extensions.h>
#include <pangu/services/ui.h>
#include "overlay.h"
#include <pangu/services/tools.h>
#include <pangu/services/approval.h>
#include <pangu/services/resources.h>
#include <stdlib.h>
#include <uv.h>
/* Pi interactive-mode.ts getUserMessageText/renderInitialMessages,
 * d5b3de22 (MIT). Kept in presentation plugin to preserve the base TUI's
 * independent terminal/editor link closure. Raw provenance is a host contract. */
pangu_tui_status pg_tui_history_user_messages(const pangu_core *messages,
                                              pg_tui_history_sink sink,
                                              void *ctx) {
  if (!messages || !sink)
    return PANGU_TUI_INVALID;
  for (size_t i = 0; i < pangu_core_message_count(messages); ++i) {
    const pangu_message *m = pangu_core_message_at(messages, i);
    if (m->role != PANGU_USER)
      continue;
    size_t length = 0;
    for (size_t j = 0; j < m->content_count; ++j) {
      if (m->content[j].kind != PANGU_TEXT)
        continue;
      if (m->content[j].data.len > SIZE_MAX - length)
        return PANGU_TUI_NOMEM;
      length += m->content[j].data.len;
    }
    if (!length)
      continue;
    char *text = malloc(length);
    if (!text)
      return PANGU_TUI_NOMEM;
    size_t at = 0;
    for (size_t j = 0; j < m->content_count; ++j) {
      const pangu_content *c = &m->content[j];
      if (c->kind == PANGU_TEXT && c->data.len) {
        memcpy(text + at, c->data.data, c->data.len);
        at += c->data.len;
      }
    }
    pangu_tui_status st = sink(ctx, text, length);
    free(text);
    if (st)
      return st;
  }
  return PANGU_TUI_OK;
}
typedef struct {
  pangu_tui_chat *chat;
  pangu_tui_terminal *terminal;
  pangu_session *session;
  const pg_session_service *api;
  pangu_loop_config loop;
  pg_tui_actions actions;
  void *actions_ctx;
  uint64_t subscription, question, notification, notification_at;
  int running, tools_off, ctrl_follow;
  unsigned theme;
  char *tool_names;
  pg_scope *scope;
  int context_dirty;
  uint64_t approval_id;
  pg_approval_provider *answer_provider;
  int answering, stopped;
  /* Resource picker backing store: command strings indexed by picker value. */
  char **pick_cmds;
  size_t pick_count;
} presentation;
#define HAS(p, slot) ((p)->api->size >= offsetof(pg_session_service, slot) + sizeof((p)->api->slot) && (p)->api->slot)
static int approval_capable(const presentation *p) {
  return HAS(p, approval_pending) && HAS(p, approval_reply) && HAS(p, approval_events);
}
/* Harness user-approval question/first-decision UI. No policy or grants live
 * in presentation; all decisions are committed by the run owner. */
static pg_session_status approval_event(void *ctx, const pg_approval_event *e) {
  presentation *p = ctx;
  if (e->id != p->approval_id || e->decided) return PG_SESSION_OK;
  pangu_tui_chat_append(p->chat, "Approval requested", 18);
  pangu_tui_chat_append(p->chat, "Tool:", 5);
  pangu_tui_chat_append(p->chat, e->question.tool_name.data, e->question.tool_name.len);
  pangu_tui_chat_append(p->chat, "Call ID:", 8);
  pangu_tui_chat_append(p->chat, e->question.call_id.data, e->question.call_id.len);
  pangu_tui_chat_append(p->chat, "Reason:", 7);
  pangu_tui_chat_append(p->chat, e->question.reason.data, e->question.reason.len);
  pangu_tui_chat_append(p->chat,
      "Approval: y allow once | n reject | Esc/Ctrl+C cancel (Enter does not allow)",
      sizeof("Approval: y allow once | n reject | Esc/Ctrl+C cancel (Enter does not allow)")-1);
  return PG_SESSION_OK;
}
static void approval_sync(presentation *p) {
  if (p->stopped || !approval_capable(p)) return;
  uint64_t id = p->api->approval_pending(p->session);
  if (p->approval_id && p->approval_id != id) {
    pangu_tui_chat_approval_close(p->chat, p->approval_id);
    p->approval_id = 0;
  }
  if (!id || p->approval_id == id) return;
  if (pangu_tui_chat_approval_open(p->chat, id) != PANGU_TUI_OK) {
    p->api->cancel(p->session);
    return;
  }
  p->approval_id = id;
  if (p->api->approval_events(p->session, approval_event, p) != PG_SESSION_OK)
    p->api->cancel(p->session);
}
static void display_event(presentation *, const pangu_event *);
static void session_event(void *ctx, pangu_session *session,
                          const pg_session_event *e) {
  (void)session;
  presentation *p = ctx;
  if (e->kind == PG_SESSION_COMMITTED) approval_sync(p);
  if (e->kind == PG_SESSION_LIVE && e->live)
    display_event(p,e->live);
  if (e->kind == PG_SESSION_CONTEXT_CHANGED)
    p->context_dirty = 1;
  if (e->kind == PG_SESSION_CLOSED)
    pangu_tui_chat_request_quit(p->chat);
}
static void ui_poll(presentation *, int);
static void stop(void *ctx) {
  presentation *p = ctx;
  if (p->stopped) return;
  p->stopped = 1;
  if (p->chat) ui_poll(p,1);
  pg_approval_provider_revoke(p->answer_provider);
  /* Stop never grants a latched y. Settle the live request on this owner
   * before joining the reader and releasing its context. */
  uint64_t id = approval_capable(p) ? p->api->approval_pending(p->session) : 0;
  if (id) {
    p->api->cancel(p->session);
    (void)p->api->approval_reply(p->session, id, PG_APPROVAL_CANCELLED);
  }
  if (p->approval_id) {
    pangu_tui_chat_approval_close(p->chat, p->approval_id);
    p->approval_id = 0;
  }
  pangu_tui_chat_stop(p->chat);
}
static void cleanup(void *ctx) {
  presentation *p = ctx;
  stop(p);
  if (p->pick_cmds) {
    for (size_t i = 0; i < p->pick_count; i++)
      free(p->pick_cmds[i]);
    free(p->pick_cmds);
  }
  if (p->subscription)
    p->api->unsubscribe(p->session, p->subscription);
  free(p->tool_names);
  pangu_tui_chat_destroy(p->chat);
  pangu_tui_terminal_destroy(p->terminal);
  free(p);
}
static pangu_tui_chat *chat(void *ctx) { return ((presentation *)ctx)->chat; }
static void rebuild(presentation *p) {
  pangu_tui_chat_clear(p->chat);
  if (HAS(p, leaf)) {
    char b[96];
    int n = snprintf(b, sizeof b, "Current leaf: %llu", (unsigned long long)p->api->leaf(p->session));
    pangu_tui_chat_append(p->chat, b, (size_t)n);
  }
  const pangu_core *messages = p->api->messages(p->session);
  for (size_t i = 0; i < pangu_core_message_count(messages); i++)
    pg_tui_replay_message(p->chat, pangu_core_message_at(messages, i));
  p->context_dirty = 0;
}
static void load_prefs(presentation *);
static pangu_tui_status start(void *ctx) {
  presentation *p = ctx;
  /* Pi renderInitialMessages populates history once; ordinary transcript
   * rebuilds do not repopulate it. Session USER bodies alone cannot certify
   * original input after an app resource driver has persisted expansions. */
  pangu_tui_status st = PANGU_TUI_OK;
  if (p->actions.input_history) {
    st = pangu_tui_chat_import_history(p->chat, p->actions.input_history,
                                       p->actions_ctx);
    if (st != PANGU_TUI_OK && st != PANGU_TUI_UNSUPPORTED)
      return st;
  }
  load_prefs(p);
  pg_tui_chat_preferences(p->chat,p->theme,p->ctrl_follow);
  st = pangu_tui_chat_start(p->chat, p->terminal, NULL, NULL);
  if (st)
    return st;
  /* During replay the leaf and earlier messages must reach the terminal
   * before later history scrolls them out of the viewport. */
  int empty = !pangu_core_message_count(p->api->messages(p->session));
  if (empty)
    pg_tui_chat_batch(p->chat, 1);
  rebuild(p);
  pangu_tui_chat_append(p->chat, "/tree /switch ID /branch ID /reset /handoff TEXT /compact [keep tokens] /usage",
                        sizeof("/tree /switch ID /branch ID /reset /handoff TEXT /compact [keep tokens] /usage") - 1);
  if (p->actions.reload_resources)
    pangu_tui_chat_append(p->chat,
      "/reload refreshes settings, templates and skills; /NAME or /skill:NAME submits a resource",
      sizeof("/reload refreshes settings, templates and skills; /NAME or /skill:NAME submits a resource") - 1);
  if (empty)
    pg_tui_chat_batch(p->chat, 0);
  return PANGU_TUI_OK;
}
static void diagnostic(presentation *p, const char *prefix, int code) {
  char s[128];
  int n = snprintf(s, sizeof s, "%s (%d)", prefix, code);
  if (n > 0)
    pangu_tui_chat_append(p->chat, s, (size_t)n);
}
static void notice(presentation *p, const char *s) {
  pangu_tui_chat_append(p->chat, s, strlen(s));
}
static int number(const char *s, size_t n, uint64_t *out) {
  if (!n) return 0;
  uint64_t v = 0;
  for (size_t i = 0; i < n; i++) {
    if (s[i] < '0' || s[i] > '9' || v > (UINT64_MAX - (unsigned)(s[i]-'0')) / 10) return 0;
    v = v * 10 + (unsigned)(s[i]-'0');
  }
  *out = v;
  return 1;
}
static int equals(const char *arg, size_t len, const char *word) {
  return len == strlen(word) && !memcmp(arg, word, len);
}

#include "extension_ui.inc"
static pg_status show_extension(void *ctx, const pg_extension_info *item) {
  presentation *p = ctx;
  const char *state = item->availability != PG_OK ? "unavailable" :
      !item->installed ? "available" : item->enabled ? "enabled" : "disabled";
  char line[512];
  int n = snprintf(line, sizeof line, "%s  %.*s", state,
                   (int)(item->name.size > 480 ? 480 : item->name.size), item->name.data);
  if (n < 0 || (size_t)n >= sizeof line) return PG_FAILED;
  notice(p, line);
  return PG_OK;
}

static void extensions(presentation *p, const char *arg, size_t len) {
  static const struct { const char *verb; pg_extension_action action; } ops[] = {
    {"install", PG_EXTENSION_INSTALL}, {"enable", PG_EXTENSION_ENABLE},
    {"disable", PG_EXTENSION_DISABLE}, {"remove", PG_EXTENSION_REMOVE},
    {"reload", PG_EXTENSION_RELOAD}
  };
  size_t verb = 0, op = 0;
  while (verb < len && arg[verb] != ' ') verb++;
  size_t start = verb;
  while (start < len && arg[start] == ' ') start++;
  if (equals(arg,verb,"config")) {
    size_t end = start;
    while (end < len && arg[end] != ' ') end++;
    size_t json = end;
    while (json < len && arg[json] == ' ') json++;
    if (end == start || json == len) {
      notice(p,"Usage: /extensions config NAME JSON|default");
      return;
    }
    pg_lease *settings = NULL;
    pg_status z = pg_service_acquire(p->scope,PG_NAME(PG_EXTENSION_SETTINGS_SERVICE),1,&settings);
    if (!z) {
      const pg_extension_settings_service *api = pg_lease_table(settings);
      pg_name value = equals(arg+json,len-json,"default") ? (pg_name){0} :
                      (pg_name){arg+json,len-json};
      z = api && api->configure ? api->configure(pg_lease_context(settings),
          (pg_name){arg+start,end-start},value) : PG_ABI;
      pg_lease_release(settings);
    }
    if (z) diagnostic(p,"Extension configuration failed",z);
    else notice(p,"Extension configuration updated");
    return;
  }
  if (len) {
    while (op < sizeof ops / sizeof *ops && !equals(arg, verb, ops[op].verb)) op++;
    if (op == sizeof ops / sizeof *ops ||
        ((ops[op].action == PG_EXTENSION_RELOAD) != (start == len)) ||
        memchr(arg + start, ' ', len - start)) {
      notice(p, "Usage: /extensions [reload | install|enable|disable|remove NAME]");
      return;
    }
  }
  pg_lease *lease = NULL;
  if (pg_service_acquire(p->scope, PG_NAME(PG_EXTENSIONS_SERVICE), 1, &lease) != PG_OK) {
    notice(p, "Extension manager unavailable in this host");
    return;
  }
  const pg_extensions_service *api = pg_lease_table(lease);
  void *ctx = pg_lease_context(lease);
  pg_status st = PG_ABI;
  if (!len && api && api->list) {
    notice(p, "Trusted extensions:");
    st = api->list(ctx, show_extension, p);
  } else if (len && api && api->change) {
    pg_name name = start == len ? (pg_name){0} : (pg_name){arg + start, len - start};
    st = api->change(ctx, ops[op].action, name);
  }
  pg_lease_release(lease);
  if (st != PG_OK) diagnostic(p, "Extension operation failed", st);
  else if (len) notice(p, "Extension catalog updated");
}

#include "preferences.inc"

static pg_status command_output(void *ctx, pangu_slice line) {
  presentation *p = ctx;
  if (line.len && !line.data) return PG_INVALID;
  if (line.len) pangu_tui_chat_append(p->chat,line.data,line.len);
  return PG_OK;
}

/* Re-evaluate on every turn, including after switching branches. The app
 * copies branch values before polling, so no borrowed slice crosses a commit. */
static pangu_loop_config active_loop(presentation *p) {
  pangu_loop_config loop = p->loop;
  if (p->tools_off) {
    loop.tools = NULL;
    loop.tool_count = 0;
    loop.override_fields |= PANGU_RUN_OVERRIDE_TOOLS;
  }
  if (p->actions.run && HAS(p, model_state) && p->api->model_state(p->session).model_id.len)
    loop.model_config = (pangu_model_config){0};
  if (HAS(p, has_thinking_level) && HAS(p, thinking_level) &&
      p->api->has_thinking_level(p->session)) {
    loop.thinking_level = p->api->thinking_level(p->session);
    loop.override_fields |= PANGU_RUN_OVERRIDE_THINKING;
  }
  return loop;
}

static const char *entry_label(const pg_session_entry *entry) {
  switch (entry->kind) {
  case PG_ENTRY_MODEL: return "model";
  case PG_ENTRY_THINKING: return "thinking";
  case PG_ENTRY_ROUTE: return "route";
  case PG_ENTRY_RESET: return "reset";
  case PG_ENTRY_COMPACTION: return "compaction";
  case PG_ENTRY_OMISSION: return "omission";
  default: return entry->message && entry->message->role == PANGU_USER ? "user" : "message";
  }
}

#ifdef PANGU_TUI_RESOURCES
static char *resource_command(const pg_resource *r) {
  const char *prefix = r->kind == PG_RESOURCE_SKILL ? "/skill:" : "/";
  size_t n = strlen(prefix);
  if (r->name.len > SIZE_MAX - n - 1) return NULL;
  char *cmd = malloc(n + r->name.len + 1);
  if (!cmd) return NULL;
  memcpy(cmd, prefix, n);
  memcpy(cmd + n, r->name.data, r->name.len);
  cmd[n + r->name.len] = 0;
  return cmd;
}
#endif

/* Recognized commands never become model input, including malformed/busy ones.
 * Session mutations require idle; summary polling only drains cancellation. */
static int command(presentation *p, const pg_tui_input *cmd) {
  size_t n = 0;
  while (n < cmd->length && cmd->text[n] != ' ' && cmd->text[n] != '\t' && cmd->text[n] != '\n') n++;
  const char *arg = cmd->text + n;
  size_t len = cmd->length - n;
  while (len && (*arg == ' ' || *arg == '\t')) { arg++; len--; }
#define IS(s) (n == sizeof(s)-1 && !memcmp(cmd->text, s, n))
  if (IS("/new") || IS("/open") || IS("/reopen")) {
    if (p->running) { notice(p,"Session switch requires idle"); return 1; }
    if (!p->actions.switch_session) goto unavailable;
    if (IS("/reopen") ? len != 0 : !len || memchr(arg,0,len) || memchr(arg,'\n',len)) {
      notice(p,"Usage: /new PATH | /open PATH | /reopen");
      return 1;
    }
    pg_status z = p->actions.switch_session(p->actions_ctx,(pangu_slice){arg,len},IS("/new"));
    if (z == PG_OK) pangu_tui_chat_request_quit(p->chat);
    else diagnostic(p,"Session switch failed",z);
    return 1;
  }
  if (IS("/theme") || IS("/keys")) {
    if (p->running) notice(p,"Settings require idle");
    else preferences(p,IS("/theme"),arg,len);
    return 1;
  }
  if (IS("/reload")) {
    if (p->running) {
      notice(p, "Reload requires idle; cancel or wait, then retry");
    } else if (len) {
      notice(p, "Usage: /reload");
    } else if (!p->actions.reload_resources) {
      notice(p, "Resource reload is unavailable");
    } else {
      pg_status z = p->actions.reload_resources(p->actions_ctx);
      if (z == PG_OK) {
        load_prefs(p);
        pg_tui_chat_preferences(p->chat,p->theme,p->ctrl_follow);
      }
      if (z == PG_OK)
        notice(p, "Resources reloaded; next input uses refreshed settings, templates and skills");
      else if (z == PG_NOT_FOUND)
        notice(p, "Resource reload is unavailable");
      else
        diagnostic(p, "Resource reload failed; previous snapshot retained", z);
    }
    return 1;
  }
  if (IS("/resources")) {
#ifndef PANGU_TUI_RESOURCES
    notice(p, "Resource catalog is unavailable");
#else
    if (p->running) {
      notice(p, "Resource picker requires idle; cancel or wait, then retry");
    } else if (len) {
      notice(p, "Usage: /resources");
    } else {
      /* Snapshot pangu.resources and offer SKILL/PROMPT entries in the
       * modal picker; selection injects "/skill:name" or "/name". */
      pg_lease *lease = NULL;
      if (pg_service_acquire(p->scope, PG_NAME(PG_RESOURCES_SERVICE), 1,
                             &lease) != PG_OK) {
        notice(p, "Resource catalog is unavailable");
      } else {
        const pg_resources_service *res = pg_lease_table(lease);
        pg_resource_snapshot *snap = NULL;
        if (!res || !res->snapshot ||
            res->snapshot(pg_lease_context(lease), &snap) != PG_OK || !snap) {
          notice(p, "Resource catalog is unavailable");
        } else {
          size_t count = pg_resource_count(snap);
          pg_tui_picker_item *items = calloc(count ? count : 1,
                                             sizeof *items);
          char **cmds = calloc(count ? count : 1, sizeof *cmds);
          char **labels = calloc(count ? count : 1, sizeof *labels);
          size_t n = 0;
          for (size_t i = 0; items && cmds && labels && i < count; i++) {
            const pg_resource *r = pg_resource_at(snap, i);
            if (!r || (r->kind != PG_RESOURCE_SKILL &&
                       r->kind != PG_RESOURCE_PROMPT) || !r->name.len)
              continue;
            cmds[n] = resource_command(r);
            if (!cmds[n] || r->name.len > SIZE_MAX - 32 ||
                r->description.len > SIZE_MAX - 32 - r->name.len) {
              free(cmds[n]);
              cmds[n] = NULL;
              break;
            }
            labels[n] = malloc(r->name.len + r->description.len + 32);
            if (!labels[n]) {
              free(cmds[n]);
              cmds[n] = NULL;
              break;
            }
            char *w = labels[n];
            memcpy(w, r->name.data, r->name.len);
            w += r->name.len;
            *w++ = ' ';
            *w++ = '(';
            memcpy(w, r->kind == PG_RESOURCE_SKILL ? "skill" : "template",
                   r->kind == PG_RESOURCE_SKILL ? 5 : 8);
            w += r->kind == PG_RESOURCE_SKILL ? 5 : 8;
            *w++ = ')';
            if (r->description.len) {
              *w++ = ' ';
              memcpy(w, r->description.data, r->description.len);
              w += r->description.len;
            }
            *w = 0;
            items[n].value = n;
            items[n].text = labels[n];
            items[n].length = (size_t)(w - labels[n]);
            n++;
          }
          if (n && pangu_tui_chat_picker_open(p->chat, items, n) ==
                        PANGU_TUI_OK) {
            for (size_t i = 0; i < p->pick_count; i++)
              free(p->pick_cmds[i]);
            free(p->pick_cmds);
            p->pick_cmds = cmds;
            p->pick_count = n;
            cmds = NULL;
            notice(p, "Resource picker: Up/Down select, Enter submit, Esc cancel");
          } else {
            notice(p, n ? "Resource picker unavailable" : "No submittable resources");
          }
          for (size_t i = 0; i < count; i++) {
            free(cmds ? cmds[i] : NULL);
            free(labels ? labels[i] : NULL);
          }
          free(cmds);
          free(labels);
          free(items);
        }
        if (snap)
          pg_resource_snapshot_release(snap);
        pg_lease_release(lease);
      }
    }
#endif
    return 1;
  }
  int tree = IS("/tree"), sw = IS("/switch") || IS("/branch");
  int reset = IS("/reset") || IS("/handoff"), compact = IS("/compact"), usage = IS("/usage");
  int model = IS("/model"), thinking = IS("/thinking"), ext = IS("/extensions");
  int display = IS("/expand") || IS("/fold");
  int clear = IS("/clear-queue"), name = IS("/name");
  if (IS("/queues")) {
    if (!HAS(p, queue_count)) goto unavailable;
    if (len) { notice(p, "Usage: /queues"); return 1; }
    char line[96];
    snprintf(line, sizeof line, "Queued: steer=%zu follow-up=%zu",
             p->api->queue_count(p->session, PANGU_STEERING),
             p->api->queue_count(p->session, PANGU_FOLLOW_UP));
    notice(p, line);
    return 1;
  }
  if (!(tree || sw || reset || compact || usage || model || thinking || ext || clear || name || display || IS("/tools") || IS("/image"))) {
    int reserved = IS("/task") || IS("/tasks") || IS("/commands") || IS("/retry");
    if (!n || cmd->text[0] != '/') return 0;
    if (p->running || !p->actions.command) {
      if (!reserved) return 0;
      if (p->running) { notice(p,"Command requires idle"); return 1; }
      goto unavailable;
    }
    pangu_loop_config loop = active_loop(p);
    tool_run run = {0};
    if (IS("/retry") && !selection(p,p->tool_names,&loop,&run)) {
      tools_release(&run);
      notice(p,"Selected tools unavailable; use /tools default");
      return 1;
    }
    p->running = 1;
    pg_status z = p->actions.command(p->actions_ctx,(pangu_slice){cmd->text,cmd->length},
                                     &loop,command_output,p);
    p->running = 0;
    tools_release(&run);
    if (z == PG_NOT_FOUND && !reserved) return 0;
    if (z != PG_OK) diagnostic(p,"Runtime command unavailable or failed",z);
    if (p->context_dirty) rebuild(p);
    return 1;
  }
  if (p->running) {
    notice(p, "Session command requires idle; cancel or wait, then retry");
    return 1;
  }
  pg_session_status st = PG_SESSION_OK;
  uint64_t value = compact ? 20000 : 0;
  if (IS("/image")) {
    if (len) { notice(p, "Usage: /image"); return 1; }
    const pangu_core *messages = p->api->messages(p->session);
    for (size_t i = pangu_core_message_count(messages); i; i--) {
      const pangu_message *msg = pangu_core_message_at(messages, i - 1);
      for (size_t j = msg->content_count; j; j--) {
        const pangu_content *part = &msg->content[j - 1];
        if (part->kind != PANGU_IMAGE) continue;
        pangu_tui_status z = pg_tui_chat_preview(p->chat, part->data.data, part->data.len);
        if (z != PANGU_TUI_OK)
          notice(p, z == PANGU_TUI_INVALID ? "Invalid image data" :
                 "Image preview requires Kitty (PNG) or iTerm2 in alternate screen");
        return 1;
      }
    }
    notice(p, "No image in this branch");
    return 1;
  }
  if (IS("/tools")) { tools_command(p, arg, len); return 1; }
  if (display) {
    if (len) { notice(p, "Usage: /expand | /fold"); return 1; }
    pg_tui_chat_expand(p->chat, IS("/expand"));
    rebuild(p);
    notice(p, IS("/expand") ? "Details expanded" : "Details folded");
    return 1;
  }
  if (ext) {
    extensions(p, arg, len);
    return 1;
  } else if (model) {
    if (!HAS(p, model_state) || !HAS(p, set_model) || !p->actions.run) goto unavailable;
    if (len) {
      size_t split = 0;
      while (split < len && arg[split] != ' ') split++;
      size_t id = split;
      while (id < len && arg[id] == ' ') id++;
      if (!split || id == len || memchr(arg + id, ' ', len - id) ||
          memchr(arg, '\n', len) || memchr(arg, '\t', len)) {
        notice(p, "Usage: /model PROVIDER ID");
        return 1;
      }
      pg_session_model choice = {.provider = {arg, split}, .model_id = {arg + id, len - id}};
      st = p->api->set_model(p->session, &choice);
    }
    if (st == PG_SESSION_OK) {
      pg_session_model m = p->api->model_state(p->session);
      if (!m.model_id.len) notice(p, "Model: host default");
      else {
        notice(p, "Session model:");
        pangu_tui_chat_append(p->chat, m.provider.data, m.provider.len);
        pangu_tui_chat_append(p->chat, m.model_id.data, m.model_id.len);
      }
    }
  } else if (thinking) {
    static const char *levels[] = {"off", "minimal", "low", "medium", "high", "xhigh"};
    if (!HAS(p, set_thinking_level) || !HAS(p, thinking_level) ||
        !HAS(p, has_thinking_level)) goto unavailable;
    if (len) {
      unsigned i = 0;
      while (i < sizeof levels / sizeof *levels && !equals(arg, len, levels[i])) i++;
      if (i == sizeof levels / sizeof *levels) {
        notice(p, "Usage: /thinking off|minimal|low|medium|high|xhigh");
        return 1;
      }
      st = p->api->set_thinking_level(p->session, (pangu_thinking_level)i);
    }
    if (st == PG_SESSION_OK) {
      unsigned level = p->api->thinking_level(p->session);
      char line[64];
      snprintf(line, sizeof line, "Thinking: %s",
               p->api->has_thinking_level(p->session) && level < sizeof levels / sizeof *levels
                 ? levels[level] : "host default");
      notice(p, line);
    }
  } else if (clear) {
    if (!HAS(p, clear_queue)) goto unavailable;
    if (!equals(arg, len, "steer") && !equals(arg, len, "follow-up")) {
      notice(p, "Usage: /clear-queue steer|follow-up");
      return 1;
    }
    st = p->api->clear_queue(p->session, *arg == 's' ? PANGU_STEERING : PANGU_FOLLOW_UP);
    if (st == PG_SESSION_OK) notice(p, "Queue cleared");
  } else if (name) {
    if (!HAS(p, name) || !HAS(p, set_name)) goto unavailable;
    if (len) st = p->api->set_name(p->session, (pangu_slice){arg, len});
    if (st == PG_SESSION_OK) {
      pangu_slice title = p->api->name(p->session);
      notice(p, "Session name:");
      if (title.len) pangu_tui_chat_append(p->chat, title.data, title.len);
      else notice(p, "(untitled)");
    }
  } else if (tree) {
    if (!HAS(p, entry_count) || !HAS(p, entry_at) || !HAS(p, leaf)) goto unavailable;
    if (len) goto syntax;
    size_t count = p->api->entry_count(p->session);
    notice(p, "Session tree: /switch ID (0 = root); /branch ID then send to fork");
    /* Render the actual branch structure: depth comes from the parent
     * chain, entries keep service order. */
    pg_session_entry *entries = malloc(count * sizeof *entries);
    if (!entries) {
      diagnostic(p, "Session tree allocation failed", PG_SESSION_NOMEM);
      return 1;
    }
    size_t got = 0;
    for (size_t i = 0; i < count; i++) {
      if (p->api->entry_at(p->session, i, &entries[i]))
        break;
      got++;
    }
    for (size_t i = 0; i < got; i++) {
      /* Depth = number of ancestors still present in the entry set. */
      size_t depth = 0;
      for (uint64_t cur = entries[i].parent; cur;) {
        size_t j;
        for (j = 0; j < got; j++)
          if (entries[j].id == cur)
            break;
        if (j == got)
          break;
        depth++;
        cur = entries[j].parent;
        if (depth > 64)
          break;
      }
      char b[192];
      int k = snprintf(b, sizeof b, "%c%*s%llu %s", entries[i].id == p->api->leaf(p->session) ? '*' : ' ',
        (int)(depth * 2), "", (unsigned long long)entries[i].id,
        entry_label(&entries[i]));
      if (k > 0)
        pangu_tui_chat_append(p->chat, b, (size_t)k);
    }
    /* Interactive picker: select an entry to switch the leaf directly. */
    if (got && HAS(p, switch_to)) {
      pg_tui_picker_item *items = calloc(got, sizeof *items);
      char **labels = calloc(got, sizeof *labels);
      if (items && labels) {
        for (size_t i = 0; i < got; i++) {
          char tmp[96];
          int m = snprintf(tmp, sizeof tmp, "%c%*s%llu %s",
            entries[i].id == p->api->leaf(p->session) ? '*' : ' ',
            0, "", (unsigned long long)entries[i].id,
            entry_label(&entries[i]));
          /* Include depth indentation in the picker label. */
          size_t depth = 0;
          for (uint64_t cur = entries[i].parent; cur;) {
            size_t j;
            for (j = 0; j < got; j++)
              if (entries[j].id == cur)
                break;
            if (j == got)
              break;
            depth++;
            cur = entries[j].parent;
            if (depth > 64)
              break;
          }
          labels[i] = malloc((size_t)m + depth * 2 + 1);
          if (!labels[i])
            break;
          char *w = labels[i];
          for (size_t d = 0; d < depth * 2; d++)
            *w++ = ' ';
          memcpy(w, tmp, (size_t)m);
          labels[i][depth * 2 + (size_t)m] = 0;
          items[i].value = entries[i].id;
          items[i].text = labels[i];
          items[i].length = strlen(labels[i]);
        }
        pangu_tui_chat_picker_open(p->chat, items, got);
      }
      for (size_t i = 0; i < got; i++)
        free(labels ? labels[i] : NULL);
      free(labels);
      free(items);
    }
    free(entries);
  } else if (sw) {
    if (!HAS(p, switch_to)) goto unavailable;
    if (!number(arg, len, &value)) goto syntax;
    st = p->api->switch_to(p->session, value);
  } else if (reset) {
    if (!HAS(p, reset)) goto unavailable;
    st = p->api->reset(p->session, (pangu_slice){arg, len});
  } else if (usage) {
    if (!HAS(p, usage)) goto unavailable;
    if (len) goto syntax;
    pangu_usage u = p->api->usage(p->session);
    char b[180];
    int k = snprintf(b, sizeof b, "Archived usage: input=%llu output=%llu total=%llu",
      (unsigned long long)u.input, (unsigned long long)u.output, (unsigned long long)u.total);
    pangu_tui_chat_append(p->chat, b, (size_t)k);
  } else if (compact) {
    if (!p->actions.compact && !HAS(p, compact)) goto unavailable;
    /* Pi default retention budget; explicit zero is useful for small contexts. */
    if (len && (!number(arg, len, &value) || value > SIZE_MAX)) goto syntax;
    pangu_loop_config loop = active_loop(p);
    pg_lease *lease = NULL;
    if (!p->actions.compact && !loop.model && !loop.request && !loop.request_events) {
      pg_status z = pg_service_acquire(p->scope, PG_NAME(PG_MODEL_SERVICE), 1, &lease);
      if (z != PG_OK) {
        diagnostic(p, "Compaction requires an available pangu.model provider", z);
        return 1;
      }
      const pg_model_service *model = pg_lease_table(lease);
      if (!model || !model->request_events) {
        pg_lease_release(lease);
        notice(p, "Compaction model has no request_events capability");
        return 1;
      }
      loop.request_events = model->request_events;
      loop.has_request_ctx = 1;
      loop.request_ctx = pg_lease_context(lease);
    }
    p->running = 1;
    pangu_tui_chat_busy(p->chat, 1);
    pangu_tui_chat_settling(p->chat);
    notice(p, "Compacting context; Ctrl+C cancels, new input waits");
    st = p->actions.compact
      ? p->actions.compact(p->actions_ctx, (size_t)value, &loop)
      : p->api->compact(p->session, (size_t)value, &loop);
    p->running = 0;
    pangu_tui_chat_busy(p->chat, 0);
    if (lease) pg_lease_release(lease);
    notice(p, st == PG_SESSION_CANCELLED ? "Compaction cancelled; context unchanged" :
      st == PG_SESSION_OK ? "Compaction complete" : "Compaction failed; context unchanged");
  }
  if (p->context_dirty) rebuild(p);
  if (st != PG_SESSION_OK) {
    const char *why = st == PG_SESSION_INVALID ? "Invalid arguments or no compressible prefix" :
      st == PG_SESSION_READ_ONLY ? "Session is read-only" :
      st == PG_SESSION_BUSY ? "Session is busy or has an outstanding transaction" :
      st == PG_SESSION_NOT_FOUND ? "Session entry not found" :
      st == PG_SESSION_CANCELLED ? "Session operation cancelled" :
      st == PG_SESSION_IO ? "Session persistence failed" : "Session operation failed";
    diagnostic(p, why, st);
  }
  return 1;
unavailable:
  notice(p, "Session service does not provide this command capability");
  return 1;
syntax:
  notice(p, "Usage: /tree | /switch ID | /branch ID | /reset [handoff] | /handoff [text] | /compact [keep tokens] | /usage");
  return 1;
#undef IS
}
static void poll(void *ctx) {
  presentation *p = ctx;
  approval_sync(p);
  if (p->answering) return;
  if (p->approval_id) {
    uint64_t id = p->approval_id;
    int choice = pangu_tui_chat_approval_choice(p->chat, id);
    if (choice) {
      pg_approval_outcome outcome = choice == 1 ? PG_APPROVAL_ALLOWED_ONCE
                                 : choice == 2 ? PG_APPROVAL_REJECTED
                                               : PG_APPROVAL_CANCELLED;
      if (choice == 3) p->api->cancel(p->session);
      pg_session_status z = p->api->approval_reply(p->session, id, outcome);
      if (z != PG_SESSION_OK && z != PG_SESSION_NOT_FOUND) {
        p->api->cancel(p->session);
        diagnostic(p, "Approval reply failed", z);
      }
      approval_sync(p);
    }
    /* Do not transfer pre-approval commands to the waiting driver. */
    return;
  }
  ui_poll(p,0);
  if (p->question) return;
  /* Modal picker result: resource selection injects its command text;
   * session-tree selection switches the leaf. */
  uint64_t pick = 0;
  if (pangu_tui_chat_picker_take(p->chat, &pick)) {
    if (p->pick_cmds && pick < p->pick_count) {
      pangu_tui_chat_inject(p->chat, p->pick_cmds[pick],
                            strlen(p->pick_cmds[pick]));
      for (size_t i = 0; i < p->pick_count; i++)
        free(p->pick_cmds[i]);
      free(p->pick_cmds);
      p->pick_cmds = NULL;
      p->pick_count = 0;
    } else if (!p->running && HAS(p, switch_to)) {
      pg_session_status z = p->api->switch_to(p->session, pick);
      if (z != PG_SESSION_OK)
        diagnostic(p, "Session switch failed", z);
      if (p->context_dirty)
        rebuild(p);
    }
  }
  /* Picker cancelled (Esc) leaves pick_cmds stale; drop it so a later
   * tree-picker selection cannot be misrouted into a resource inject. */
  if (p->pick_cmds && !pangu_tui_chat_picker_active(p->chat)) {
    for (size_t i = 0; i < p->pick_count; i++)
      free(p->pick_cmds[i]);
    free(p->pick_cmds);
    p->pick_cmds = NULL;
    p->pick_count = 0;
  }
  /* chat retains post-cancel/end inputs until run returns and busy clears. */
  if (pangu_tui_chat_take_cancel(p->chat))
    p->api->cancel(p->session);
  pangu_tui_chat_poll(p->chat);
  if (p->context_dirty && !p->running) rebuild(p);
  pg_tui_input cmd;
  /* One idle run per poll prevents recursive follow-up runs. Nested provider
   * polls see running=1 and transfer queue commands to the session driver. */
  while (pangu_tui_chat_take_input(p->chat, &cmd)) {
    if (command(p, &cmd)) {
      pangu_tui_input_release(&cmd);
      if (!p->running) break;
      continue;
    }
    pangu_content text = {.kind = PANGU_TEXT, .data = {cmd.text, cmd.length}};
    pangu_message m = {
        .role = PANGU_USER, .content = &text, .content_count = 1};
    pg_session_status st;
    if (p->running) {
      pangu_queue_kind kind =
          cmd.kind == PG_TUI_FOLLOW_UP ? PANGU_FOLLOW_UP : PANGU_STEERING;
      st = p->actions.enqueue
        ? p->actions.enqueue(p->actions_ctx, kind, &m)
        : p->api->enqueue(p->session, kind, &m);
    } else {
      if (pangu_tui_chat_quitting(p->chat)) {
        pangu_tui_input_release(&cmd);
        break;
      }
      p->running = 1;
      pangu_tui_chat_busy(p->chat, 1);
      pangu_loop_config loop = active_loop(p);
      tool_run run = {0};
      if (!selection(p,p->tool_names,&loop,&run)) {
        notice(p,"Selected tools unavailable; use /tools default");
        st = PG_SESSION_INVALID;
      } else st = p->actions.run
        ? p->actions.run(p->actions_ctx, &m, 1, &loop)
        : p->api->run(p->session, &m, 1, &loop);
      tools_release(&run);
      p->running = 0;
      pangu_tui_chat_busy(p->chat, 0);
    }
    pangu_tui_input_release(&cmd);
    if (st != PG_SESSION_OK && st != PG_SESSION_CANCELLED)
      diagnostic(p, "Session operation failed", st);
    if (!p->running)
      break;
  }
}
static pangu_tui_status run(void *ctx) {
  presentation *p = ctx;
  while (!pangu_tui_chat_quitting(p->chat)) {
    poll(p);
    pg_tui_chat_wait(p->chat, 1);
  }
  return pangu_tui_terminal_result(p->terminal);
}
/* services callback owns no retained question/core/provider data. The durable
 * asked event opened the modal before dispatch; only this callback translates
 * its keyboard latch to the separate, ephemeral provider reply namespace. */
static pg_status answer_service(void *ctx, pg_approval_provider *provider,
    uint64_t id, pangu_core *core, const pg_service_approval_question *q,
    pg_service_approval_outcome *out) {
  presentation *p = ctx;
  (void)q; /* readonly fields already rendered from committed asked */
  *out = PG_SERVICE_UNAVAILABLE;
  if (p->stopped || p->answering || !p->approval_id) return PG_OK;
  uint64_t modal = p->approval_id;
  p->answering = 1;
  for (;;) {
    int choice = pangu_tui_chat_approval_choice(p->chat, modal);
    if (p->stopped || pangu_tui_chat_quitting(p->chat) ||
        (core && pangu_core_is_cancelled(core))) choice = 3;
    if (choice) {
      if (choice == 3) p->api->cancel(p->session);
      pg_service_approval_outcome decision = choice == 1 ? PG_SERVICE_ALLOWED_ONCE
        : choice == 2 ? PG_SERVICE_REJECTED : PG_SERVICE_CANCELLED;
      pg_status z = pg_approval_provider_reply(provider, id, decision);
      if (z == PG_OK) *out = decision;
      break;
    }
    uv_sleep(5);
  }
  /* Quiesce before the request lease can be released or scope disposed.
   * Closing consumes any latched key; a late key cannot answer another id. */
  pangu_tui_chat_approval_close(p->chat, modal);
  p->approval_id = 0;
  p->answering = 0;
  return PG_OK;
}
static const pg_tui_service service;
pg_session_status pg_tui_approval_answer(void *ctx, pangu_session *session,
                                        uint64_t id,
                                        const pg_approval_question *question,
                                        pg_approval_outcome *out) {
  (void)question;
  if (!ctx || !session || !id || !out) return PG_SESSION_INVALID;
  *out = PG_APPROVAL_UNAVAILABLE;
  pg_lease *lease = NULL;
  if (pg_service_acquire(ctx, PG_NAME(PG_TUI_SERVICE), PG_TUI_ABI, &lease) != PG_OK)
    return PG_SESSION_OK;
  const pg_tui_service *view = pg_lease_table(lease);
  void *owner = pg_lease_context(lease);
  /* This implementation owns that context; never route another session. */
  presentation *p = owner;
  if (view == &service && p->session == session && approval_capable(p)) {
    while (p->api->approval_pending(session) == id) {
      if (pangu_tui_chat_quitting(p->chat)) {
        p->api->cancel(session);
        (void)p->api->approval_reply(session, id, PG_APPROVAL_CANCELLED);
        break;
      }
      view->poll(owner);
      if (p->api->approval_pending(session) == id) uv_sleep(5);
    }
  }
  pg_lease_release(lease);
  return PG_SESSION_OK;
}
static const pg_tui_service service = {
    PG_TUI_ABI, sizeof(pg_tui_service), start, run, poll, stop, chat};
typedef struct {
  pg_tui_completion_entry *entries;
  size_t count;
  const char *token;
  size_t len;
} command_names;

/* Runtime /commands emits slash names followed by optional descriptions.
 * Copy names only. No registration or lease survives the completion poll. */
static pg_status command_name(void *ctx, pangu_slice line) {
  command_names *names = ctx;
  for (size_t i = 0; i < line.len && names->count < PANGU_TUI_COMPLETION_MAX;) {
    size_t start = i;
    while (i < line.len && !strchr(" \n\t\r",line.data[i])) i++;
    size_t n = i-start;
    const char *s = line.data + start;
    while (i < line.len && line.data[i] != '\n') i++;
    if (i < line.len) i++;
    if (n < names->len || memcmp(s,names->token,names->len)) continue;
    size_t j = 0;
    while (j < names->count && (names->entries[j].length != n ||
           memcmp(names->entries[j].text,s,n))) j++;
    if (j < names->count) continue;
    char *copy = ui_copy((pg_name){s,n});
    if (!copy) return PG_NOMEM;
    names->entries[names->count++] = (pg_tui_completion_entry){copy,n};
  }
  return PG_OK;
}

/* Command completion is presentation-owned. Resource bodies/settings are never
 * expanded here: host completion may replace this catalog, while the driver
 * remains the sole consumer of raw submitted text. */
static pg_tui_completion_result *complete(void *ctx, const char *token,
                                          size_t length) {
  presentation *p = ctx;
#define ENTRY(s) {s, sizeof(s) - 1}
  static const pg_tui_completion_entry commands[] = {
    ENTRY("/new"), ENTRY("/open"), ENTRY("/reopen"), ENTRY("/commands"),
    ENTRY("/tasks"), ENTRY("/task"), ENTRY("/retry"), ENTRY("/tree"), ENTRY("/switch"), ENTRY("/branch"), ENTRY("/reset"),
    ENTRY("/handoff"), ENTRY("/compact"), ENTRY("/usage"), ENTRY("/resources"),
    ENTRY("/theme"), ENTRY("/keys"), ENTRY("/image"), ENTRY("/tools"), ENTRY("/expand"), ENTRY("/fold"), ENTRY("/model"), ENTRY("/thinking"), ENTRY("/name"), ENTRY("/queues"),
    ENTRY("/clear-queue"), ENTRY("/extensions"), ENTRY("/copy"), ENTRY("/reload")};
#undef ENTRY
  pg_tui_completion_catalog catalog = {
    commands, sizeof(commands) / sizeof(commands[0]) - !p->actions.reload_resources,
    NULL};
  if (!length || token[0] != '/') return pg_tui_complete_items(&catalog,token,length);
  size_t base = catalog.count;
  command_names names = {calloc(PANGU_TUI_COMPLETION_MAX,sizeof *names.entries),base,token,length};
  if (!names.entries) return NULL;
  memcpy(names.entries,commands,base*sizeof *commands);
  if (!p->running && p->actions.command) {
    pangu_loop_config loop = active_loop(p);
    p->actions.command(p->actions_ctx,(pangu_slice){"/commands",9},&loop,command_name,&names);
  }
#ifdef PANGU_TUI_RESOURCES
  pg_lease *lease = NULL;
  if (pg_service_acquire(p->scope, PG_NAME(PG_RESOURCES_SERVICE), 1, &lease) == PG_OK) {
    const pg_resources_service *api = pg_lease_table(lease);
    pg_resource_snapshot *snap = NULL;
    if (api && api->snapshot && api->snapshot(pg_lease_context(lease), &snap) == PG_OK && snap) {
      size_t count = pg_resource_count(snap);
      for (size_t i = 0; i < count && names.count < PANGU_TUI_COMPLETION_MAX; i++) {
        const pg_resource *r = pg_resource_at(snap,i);
        if (!r || !r->name.len || (r->kind != PG_RESOURCE_PROMPT && r->kind != PG_RESOURCE_SKILL)) continue;
        char *cmd = resource_command(r);
        if (!cmd) break;
        size_t n = strlen(cmd);
        if (n < length || memcmp(cmd,token,length)) { free(cmd); continue; }
        names.entries[names.count++] = (pg_tui_completion_entry){cmd,n};
      }
    }
    if (snap) pg_resource_snapshot_release(snap);
    pg_lease_release(lease);
  }
#endif
  catalog.entries = names.entries;
  catalog.count = names.count;
  pg_tui_completion_result *result = pg_tui_complete_items(&catalog,token,length);
  for (size_t i = base; i < names.count; i++) free((void *)names.entries[i].text);
  free(names.entries);
  return result;
}
static pg_status apply(pg_scope *scope, const void *config, size_t size) {
  if (!config || (size != offsetof(pg_tui_config, actions) &&
                  size < sizeof(pg_tui_config)))
    return PG_INVALID;
  pg_tui_config copied = {0};
  memcpy(&copied, config, size < sizeof(copied) ? size : sizeof(copied));
  const pg_tui_config *cfg = &copied;
  pg_tui_actions actions = {0};
  if (cfg->actions) {
    size_t n = cfg->actions->size;
    if (n < offsetof(pg_tui_actions, enqueue) + sizeof(actions.enqueue))
      return PG_ABI;
    actions.run = cfg->actions->run;
    actions.enqueue = cfg->actions->enqueue;
    if (!!actions.run != !!actions.enqueue)
      return PG_INVALID;
    if (n >= offsetof(pg_tui_actions, reload_resources) + sizeof(actions.reload_resources))
      actions.reload_resources = cfg->actions->reload_resources;
    if (n >= offsetof(pg_tui_actions, compact) + sizeof(actions.compact))
      actions.compact = cfg->actions->compact;
    if (n >= offsetof(pg_tui_actions, input_history) + sizeof(actions.input_history))
      actions.input_history = cfg->actions->input_history;
    if (n >= offsetof(pg_tui_actions, command) + sizeof(actions.command))
      actions.command = cfg->actions->command;
    if (n >= offsetof(pg_tui_actions, switch_session) + sizeof(actions.switch_session))
      actions.switch_session = cfg->actions->switch_session;
  }
  const pg_lease *dependency = pg_scope_dependency(scope, 0);
  const pg_session_service *api = pg_lease_table(dependency);
  if (!api || api->abi != PG_SESSION_ABI || api->size < offsetof(pg_session_service, entry_count))
    return PG_ABI;
  presentation *p = calloc(1, sizeof *p);
  if (!p)
    return PG_NOMEM;
  p->scope = scope;
  p->session = pg_lease_context(dependency);
  p->api = api;
  p->loop = cfg->loop;
  p->actions = actions;
  p->actions_ctx = cfg->actions_ctx;
  p->chat = pangu_tui_chat_create();
  p->terminal = pangu_tui_terminal_create();
  if (!p->chat || !p->terminal) {
    pangu_tui_chat_destroy(p->chat);
    pangu_tui_terminal_destroy(p->terminal);
    free(p);
    return PG_NOMEM;
  }
  pg_session_status s =
      api->subscribe(p->session, session_event, p, &p->subscription);
  if (s) {
    cleanup(p);
    return s == PG_SESSION_NOMEM ? PG_NOMEM : PG_FAILED;
  }
  pangu_tui_chat_completion(p->chat,
                            cfg->complete ? cfg->complete : complete,
                            cfg->complete ? cfg->complete_ctx : p);
  pg_status status = pg_approval_provider_register(scope, answer_service, p,
                                                   &p->answer_provider);
  if (status) {
    cleanup(p);
    return status;
  }
  /* Deferred cleanup runs before the scope-owned provider is freed. */
  status = pg_scope_defer(scope, cleanup, p);
  if (status) {
    cleanup(p);
    return status;
  }
  return pg_service_register(scope, PG_NAME(PG_TUI_SERVICE), PG_TUI_ABI,
                             &service, p);
}
const pg_plugin *pg_tui_plugin(void) {
  static const pg_dependency dependencies[] = {
      {PG_NAME(PG_SESSION_SERVICE), PG_SESSION_ABI}};
  static const pg_plugin plugin = {PANGU_SERVICES_ABI,
                                   sizeof(pg_plugin),
                                   PG_NAME("pangu.tui.default"),
                                   dependencies,
                                   1,
                                   apply};
  return &plugin;
}
