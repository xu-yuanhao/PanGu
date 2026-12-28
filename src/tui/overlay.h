#ifndef PG_TUI_OVERLAY_H
#define PG_TUI_OVERLAY_H
#include <pangu/tui/chat.h>
/* Owner thread only. Wake on input or a bounded extension refresh. */
void pg_tui_chat_wait(pangu_tui_chat *c, int drain_commands);
void pg_tui_chat_batch(pangu_tui_chat *c, int begin);
/* Owner transfers a copied overlay to chat. Input thread only mutates
 * selection and the separate editor under the chat mutex. */
typedef struct {
  uint64_t id;
  int confirm, done;
  size_t count, selected;
  char **choices;
  char *label;
  pangu_tui_editor *editor;
} pg_overlay;
void pg_overlay_free(pg_overlay *);
int pg_overlay_open(pangu_tui_chat *, pg_overlay *);
pg_overlay *pg_overlay_take(pangu_tui_chat *, uint64_t current);
void pg_overlay_panel(pangu_tui_chat *, char *owned);
#endif
