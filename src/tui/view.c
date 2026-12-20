#include <pangu/tui/view.h>
#include <pangu/tui/image.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct {
  char *data;
  size_t length;
} text;
static int add(text *b, const char *p, size_t n) {
  if (!n)
    return 1;
  if (!p || n > SIZE_MAX - b->length - 1)
    return 0;
  char *s = realloc(b->data, b->length + n + 1);
  if (!s)
    return 0;
  memcpy(s + b->length, p, n);
  b->data = s;
  b->length += n;
  s[b->length] = 0;
  return 1;
}
static int str(text *b, const char *s) { return add(b, s, strlen(s)); }
static int message(text *b, const pangu_message *m, int expanded) {
  const char *role = m->role == PANGU_USER          ? "You: "
                     : m->role == PANGU_ASSISTANT   ? "Assistant: "
                     : m->role == PANGU_TOOL_RESULT ? "Tool result: "
                     : m->role == PANGU_SYSTEM      ? "System: "
                                                    : "Message: ";
  if (!str(b, role))
    return 0;
  for (size_t i = 0; i < m->content_count; i++) {
    const pangu_content *c = m->content + i;
    if (i && !str(b, "\n"))
      return 0;
    if (c->kind == PANGU_THINKING && !str(b, "[thinking] "))
      return 0;
    if (c->kind == PANGU_TOOL_CALL) {
      if (!str(b, "[tool ") || !add(b, c->name.data, c->name.len) ||
          !str(b, "] "))
        return 0;
    }
    if (c->kind == PANGU_THINKING && c->has_redacted && c->redacted) {
      if (!str(b, "[redacted]"))
        return 0;
    } else if (c->kind == PANGU_THINKING && !expanded && c->data.len > 2000) {
      /* Fold long thinking like Pi's collapsed reasoning block: head plus a
       * size note. The full text stays in the transcript. */
      size_t kept = 2000;
      const unsigned char *td = (const unsigned char *)c->data.data;
      while (kept && (td[kept] & 0xC0) == 0x80)
        kept--;
      if (!add(b, c->data.data, kept))
        return 0;
      char tail[64];
      int tn = snprintf(tail, sizeof tail, "\n... (%zu more bytes)",
                        c->data.len - kept);
      if (tn > 0 && !add(b, tail, (size_t)tn))
        return 0;
    } else if (c->kind == PANGU_IMAGE) {
      unsigned w = 0, h = 0;
      const char *fmt = NULL;
      if (pg_tui_image_info(c->data, c->mime_type, &w, &h, &fmt)) {
        if (!str(b, "[image ") || !add(b, fmt, strlen(fmt)))
          return 0;
        if (w && h) {
          char d[48];
          int dn = snprintf(d, sizeof d, " %ux%u", w, h);
          if (dn > 0 && !add(b, d, (size_t)dn))
            return 0;
        }
        if (!str(b, "]"))
          return 0;
      } else if (!str(b, "[image]"))
        return 0;
    } else {
      /* Fold long tool results: keep the head, report the hidden line count.
       * Full output stays in the session transcript. */
      if (!expanded && m->role == PANGU_TOOL_RESULT) {
        const char *d = c->data.data;
        size_t dn = c->data.len, kept = dn, lines = 1, hidden = 0;
        for (size_t i = 0; i < dn; i++)
          if (d[i] == '\n')
            lines++;
        if (lines > 60) {
          size_t pos = 0, seen = 0;
          while (pos < dn && seen < 60) {
            if (d[pos] == '\n')
              seen++;
            pos++;
          }
          kept = pos;
          hidden = lines - 60;
        }
        if (!add(b, d, kept))
          return 0;
        if (hidden) {
          char tail[64];
          int tn = snprintf(tail, sizeof tail, "\n... (%zu more lines)", hidden);
          if (tn > 0 && !add(b, tail, (size_t)tn))
            return 0;
        }
      } else if (!add(b, c->data.data, c->data.len))
        return 0;
    }
  }
  if (m->is_error || m->stop_reason == PANGU_ERROR) {
    if (!str(b, "\nError: ") || !add(b, m->error.data, m->error.len))
      return 0;
  }
  if (m->stop_reason == PANGU_ABORTED && !str(b, "\n[cancelled]"))
    return 0;
  return 1;
}
static void failed(pangu_tui_chat *c) {
  static const char s[] = "Display allocation failed";
  pangu_tui_chat_append(c, s, sizeof s - 1);
}
void pg_tui_replay_message(pangu_tui_chat *c, const pangu_message *m) {
  if (!c || !m)
    return;
  /* Keep the latest assistant prose available for /copy (OSC 52). */
  if (m->role == PANGU_ASSISTANT) {
    text t = {0};
    int first = 1;
    for (size_t i = 0; i < m->content_count; i++) {
      const pangu_content *k = m->content + i;
      if (k->kind != PANGU_TEXT)
        continue;
      if (!first && !add(&t, "\n", 1))
        break;
      first = 0;
      if (!add(&t, k->data.data, k->data.len))
        break;
    }
    if (t.data)
      pangu_tui_chat_set_clipboard(c, t.data, t.length);
    free(t.data);
  }
  text b = {0};
  if (message(&b, m, pg_tui_chat_expanded(c))) {
    /* Assistant text is model-authored Markdown; other roles stay plain. */
    if (m->role == PANGU_ASSISTANT)
      pangu_tui_chat_append_markdown(c, b.data, b.length);
    else
      pangu_tui_chat_append(c, b.data, b.length);
  } else
    failed(c);
  free(b.data);
}
void pg_tui_core_event(void *ctx, pangu_core *core, const pangu_event *e) {
  (void)core;
  pangu_tui_chat *chat = ctx;
  if (!chat || !e)
    return;
  text b = {0};
  int ok = 1;
  switch (e->kind) {
  case PANGU_AGENT_START:
    pangu_tui_chat_busy(chat, 1);
    return;
  case PANGU_AGENT_END:
    pangu_tui_chat_settling(chat);
    pangu_tui_chat_live(chat, "", 0);
    return;
  case PANGU_MESSAGE_START:
  case PANGU_MESSAGE_UPDATE:
    if (e->message && e->message->role == PANGU_ASSISTANT) {
      ok = message(&b, e->message, pg_tui_chat_expanded(chat));
      if (ok)
        ok = pangu_tui_chat_live(chat, b.data, b.length) == PANGU_TUI_OK;
    }
    break;
  case PANGU_MESSAGE_END:
    if (e->message) {
      if (e->message->role == PANGU_ASSISTANT)
        pangu_tui_chat_live(chat, "", 0);
      /* User submissions are shown by chat; replay is explicit on reopen. */
      if (e->message->role != PANGU_USER)
        pg_tui_replay_message(chat, e->message);
      if (e->message->role == PANGU_ASSISTANT) {
        char s[160];
        int n =
            snprintf(s, sizeof s, "Tokens: input=%llu output=%llu total=%llu",
                     (unsigned long long)e->message->usage.input,
                     (unsigned long long)e->message->usage.output,
                     (unsigned long long)e->message->usage.total);
        if (n > 0)
          pangu_tui_chat_append(chat, s, (size_t)n);
      }
    }
    break;
  case PANGU_TOOL_START:
  case PANGU_TOOL_UPDATE:
  case PANGU_TOOL_END:
    if (e->kind == PANGU_TOOL_START) {
      /* Transient live line: tool name plus a single-line args preview. The
       * finished call commits one compact line at TOOL_END, so scrollback
       * keeps a single entry per tool call. */
      if (e->tool_call) {
        ok = add(&b, "\xE2\x9A\x93 ", 4); /* ▶ */
        if (ok)
          ok = add(&b, e->tool_call->name.data, e->tool_call->name.len);
        if (ok && e->tool_call->data.len) {
          size_t n = e->tool_call->data.len > 48 ? 48 : e->tool_call->data.len;
          const unsigned char *a = (const unsigned char *)e->tool_call->data.data;
          while (n && n < e->tool_call->data.len && (a[n] & 0xC0) == 0x80)
            n--; /* do not split a UTF-8 sequence at the preview cut */
          ok = str(&b, " ") && add(&b, e->tool_call->data.data, n);
          if (ok && e->tool_call->data.len > 48)
            ok = str(&b, "...");
        }
        if (ok)
          ok = pangu_tui_chat_live(chat, b.data, b.length) == PANGU_TUI_OK;
      }
      break;
    }
    ok = str(&b, e->kind == PANGU_TOOL_END ? "Tool finished: "
                                           : "Tool update: ");
    if (ok && e->tool_call)
      ok = add(&b, e->tool_call->name.data, e->tool_call->name.len);
    if (e->kind == PANGU_TOOL_END && e->has_duration) {
      char d[48];
      int dn = snprintf(d, sizeof d, " (%llums)",
                        (unsigned long long)e->duration_ms);
      if (ok && dn > 0)
        ok = add(&b, d, (size_t)dn);
    }
    if (e->kind == PANGU_TOOL_UPDATE && e->message) {
      if (ok)
        ok = str(&b, "\n") && message(&b, e->message, pg_tui_chat_expanded(chat));
      if (ok)
        ok = pangu_tui_chat_live(chat, b.data, b.length) == PANGU_TUI_OK;
    } else {
      if (e->kind == PANGU_TOOL_END)
        pangu_tui_chat_live(chat, "", 0);
      if (ok)
        pangu_tui_chat_append(chat, b.data, b.length);
    }
    break;
  default:
    break;
  }
  if (!ok) {
    failed(chat);
  }
  free(b.data);
}
