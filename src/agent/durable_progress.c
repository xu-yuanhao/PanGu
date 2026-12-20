/* Pi d5b3de22: chord/output.ts, durable/harness/{generation,tool}.ts.
 * The synchronous host pumps deadlines instead of scheduling JS timers. */
#include "durable_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t deadline(uint64_t now, uint64_t delay) {
  return delay > UINT64_MAX - now ? UINT64_MAX : now + delay;
}

pg_durable_status pg_durable_set_progress_policy(
    pg_durable *d, const pg_durable_progress_policy *policy) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed) return PG_DURABLE_INVALID;
  if (d->stepping || d->dispatching) return PG_DURABLE_BUSY;
  d->progress = policy ? *policy : (pg_durable_progress_policy){100, 100, 1000};
  return PG_DURABLE_OK;
}

void pg_d_clear_progress(pg_d_task *t) {
  pangu_core_destroy(t->partial);
  pangu_core_destroy(t->pending);
  t->partial = t->pending = NULL;
  t->paced = 0;
}

/* Bound joined text, leaving images and other non-text blocks in order.
 * A single overlong first line ends at a UTF-8 codepoint boundary. */
pangu_status pg_d_copy_bounded(pangu_core *out, const pangu_message *m, int *truncated) {
  *truncated = 0;
  enum { LIMIT = 50 * 1024, LINES = 2000 };
  if (!m || (m->content_count && !m->content) ||
      m->content_count >= SIZE_MAX / sizeof(pangu_content))
    return PANGU_INVALID;
  size_t total = 0, newlines = 0, first = SIZE_MAX;
  char last = 0;
  for (size_t i = 0; i < m->content_count; i++) {
    if (m->content[i].kind != PANGU_TEXT) continue;
    pangu_slice s = m->content[i].data;
    if ((!s.data && s.len) || s.len > SIZE_MAX - total) return PANGU_INVALID;
    if (first == SIZE_MAX) first = i;
    total += s.len;
    if (s.len) last = s.data[s.len - 1];
    for (size_t j = 0; j < s.len; j++) newlines += s.data[j] == '\n';
  }
  size_t lines = newlines + (total && last != '\n');
  if (total <= LIMIT && lines <= LINES) return pangu_core_append(out, m);
  *truncated = 1;
  char *head = malloc(LIMIT + 1);
  pangu_content *blocks = calloc(m->content_count + 1, sizeof(*blocks));
  if (!head || !blocks) {
    free(head);
    free(blocks);
    return PANGU_NOMEM;
  }
  size_t used = 0, count = 0, pos = 0;
  for (size_t i = 0; i < m->content_count; i++) {
    const pangu_content *c = &m->content[i];
    if (c->kind != PANGU_TEXT) {
      blocks[count++] = *c;
      continue;
    }
    if (i == first) {
      pos = count;
      blocks[count++] = *c;
    }
    size_t n = c->data.len < LIMIT + 1 - used ? c->data.len : LIMIT + 1 - used;
    if (n) memcpy(head + used, c->data.data, n);
    used += n;
  }
  size_t end = 0, kept_lines = 0;
  for (size_t i = 0; i < used && i < LIMIT; i++) {
    if (head[i] == '\n') {
      end = i + 1;
      if (++kept_lines == LINES) break;
    }
  }
  if (!end) {
    end = LIMIT;
    while (end && ((unsigned char)head[end] & 0xc0) == 0x80) end--;
    kept_lines = end != 0;
  }
  blocks[pos].data = (pangu_slice){head, end};
  char note[160];
  int n = snprintf(note, sizeof(note),
      "\n|<harness>\n[warn] Output truncated to its beginning: %zu lines, %zu bytes dropped\n</harness>",
      lines - kept_lines, total - end);
  blocks[count++] = (pangu_content){.kind = PANGU_TEXT, .data = {note, (size_t)n}};
  pangu_message bounded = *m;
  bounded.content = blocks;
  bounded.content_count = count;
  pangu_status z = pangu_core_append(out, &bounded);
  free(blocks);
  free(head);
  return z;
}

/* Count changed bytes, not the already published prefix of a cumulative
 * tool snapshot. Cap the arithmetic before converting bytes to milliseconds. */
static uint64_t tool_delay(const pg_d_task *t, uint64_t interval) {
  const pangu_message *m = pangu_core_message_at(t->pending, 0);
  const pangu_message *old = t->partial ? pangu_core_message_at(t->partial, 0) : NULL;
  uint64_t bytes = 0;
  for (size_t i = 0; i <= m->content_count; i++) {
    pangu_slice s = i == m->content_count ? m->details_json : m->content[i].data;
    pangu_slice prev = {0};
    if (old) {
      if (i == m->content_count) prev = old->details_json;
      else if (i < old->content_count) prev = old->content[i].data;
    }
    size_t shared = 0;
    while (shared < s.len && shared < prev.len && s.data[shared] == prev.data[shared])
      shared++;
    bytes = deadline(bytes, s.len - shared);
  }
  /* ceil(bytes * 1000 / (100 * 1024)) */
  uint64_t ms = bytes / 512 * 5 + (bytes % 512 * 5 + 511) / 512;
  return ms > interval ? ms : interval;
}

static void publish(pg_durable *d, pg_d_task *t, uint64_t now, int force) {
  if (!t->pending || (!force && now < t->publish_at)) return;
  if (pangu_core_message_at(t->pending, 0)->role == PANGU_TOOL_RESULT) {
    t->publish_at = deadline(now, tool_delay(t, d->progress.output_interval_ms));
  } else {
    t->paced = 0; /* start the next trailing interval on the next update */
  }
  pangu_core_destroy(t->partial);
  t->partial = t->pending;
  t->partial_truncated = t->pending_truncated;
  t->pending = NULL;
  if (!d->dirty_progress) {
    d->persist_at = deadline(now, d->progress.persist_within_ms);
    d->dirty_progress = 1;
  }
}

static pg_durable_status persist_due(pg_durable *d, uint64_t now, int force) {
  if (d->dirty_progress && (force || now >= d->persist_at))
    return pg_d_store_persist(d);
  return PG_DURABLE_OK;
}

pg_durable_status pg_durable_poll_progress(pg_durable *d, int force) {
  if (d && d->failure) return d->failure;
  if (!d || d->closed) return PG_DURABLE_INVALID;
  if (d->readonly) return PG_DURABLE_READ_ONLY;
  uint64_t now = pg_d_now(d);
  for (size_t i = 0; i < d->task_count; i++)
    publish(d, &d->tasks[i], now, force);
  return persist_due(d, now, force);
}

pg_durable_status pg_d_progress(pg_durable *d, uint64_t id,
                                 const pangu_message *m) {
  pg_d_task *t = pg_d_find_task(d, id);
  if (!t || pg_d_task_is_terminal(t->status)) return PG_DURABLE_NOT_FOUND;
  uint64_t now = pg_d_now(d);
  publish(d, t, now, 0);
  pg_durable_status z = persist_due(d, now, 0);
  if (z) return z;
  pangu_core *copy = NULL;
  if (pangu_core_create(NULL, &copy) != PANGU_OK) return PG_DURABLE_NOMEM;
  int model = m->role == PANGU_ASSISTANT;
  int truncated = 0;
  pangu_status rc = model ? pangu_core_append(copy, m) : pg_d_copy_bounded(copy, m, &truncated);
  if (rc) {
    pangu_core_destroy(copy);
    return rc == PANGU_NOMEM ? PG_DURABLE_NOMEM : PG_DURABLE_INVALID;
  }
  pangu_core_destroy(t->pending);
  t->pending = copy;
  t->pending_truncated = truncated;
  if (!t->paced) {
    t->publish_at = deadline(now, model ? d->progress.partial_interval_ms : 0);
    t->paced = 1;
  }
  publish(d, t, now, 0);
  return persist_due(d, now, 0);
}

/* The original request cutoff remains unchanged. Commit the aborted entry
 * and removal of the interrupted snapshot together before resending. */
pg_durable_status pg_d_convert_partial(pg_durable *d, pg_d_task *t) {
  if (!t || !t->partial) return PG_DURABLE_OK;
  pangu_message m = *pangu_core_message_at(t->partial, 0);
  if (m.role != PANGU_ASSISTANT) return PG_DURABLE_OK;
  pg_d_conv *conv = pg_d_find_conv(d, t->conversation_id);
  if (!conv) return PG_DURABLE_CORRUPT;
  m.stop_reason = PANGU_ABORTED;
  pangu_core *next = NULL;
  if (pangu_core_create(NULL, &next) != PANGU_OK) return PG_DURABLE_NOMEM;
  for (size_t i = 0; i < pangu_core_message_count(conv->messages); i++) {
    if (pangu_core_append(next, pangu_core_message_at(conv->messages, i))) {
      pangu_core_destroy(next);
      return PG_DURABLE_NOMEM;
    }
  }
  if (pangu_core_append(next, &m)) {
    pangu_core_destroy(next);
    return PG_DURABLE_NOMEM;
  }
  pangu_core *old = conv->messages, *partial = t->partial;
  conv->messages = next;
  t->partial = NULL;
  pg_durable_status z = pg_d_store_persist(d);
  if (z) {
    conv->messages = old;
    t->partial = partial;
    pangu_core_destroy(next);
  } else {
    pangu_core_destroy(old);
    pangu_core_destroy(partial);
  }
  return z;
}
