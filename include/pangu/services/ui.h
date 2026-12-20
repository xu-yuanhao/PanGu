#ifndef PANGU_SERVICES_UI_H
#define PANGU_SERVICES_UI_H
#include <pangu/services/host.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PG_UI_SERVICE "pangu.ui"
typedef enum { PG_UI_NOTIFY, PG_UI_SELECT, PG_UI_CONFIRM, PG_UI_INPUT,
               PG_UI_STATUS, PG_UI_PANEL, PG_UI_TOOL } pg_ui_kind;
typedef struct {
  uint64_t id;
  pg_ui_kind kind;
  pg_name owner, key, text;
  const pg_name *choices;
  size_t count;
} pg_ui_item;
typedef pg_status (*pg_ui_visit)(void *, const pg_ui_item *);
typedef void (*pg_ui_reply)(void *, uint64_t id, int cancelled, pg_name answer);
/* Synchronous owner-thread only, outside reload. Producer declares UI as a
 * plugin dependency and binds once per scope. post copies UTF-8 slices (no
 * NUL), ignores input id/owner. Requests require a callback. Select returns
 * choice text, confirm "yes"/"no", input arbitrary text. list visits borrowed
 * active items in order, stop on error, no mutation during visit. Render
 * status/panel/tool by owner+key (tool name), empty text clears. Acknowledge
 * notifications via answer. Rebuild views on each poll to remove stale IDs.
 * answer consumes ID before callback (may post), answer borrowed until return.
 * Scope cleanup removes all items and cancels outstanding callbacks while
 * module loaded. Register callback context cleanup BEFORE bind. */
typedef struct {
  pg_status (*bind)(void *, pg_scope *, pg_name owner, void **channel);
  pg_status (*post)(void *channel, const pg_ui_item *, pg_ui_reply, void *, uint64_t *id);
  pg_status (*list)(void *, pg_ui_visit, void *);
  pg_status (*answer)(void *, uint64_t id, int cancelled, pg_name answer);
} pg_ui_service;
extern const pg_plugin pg_ui_plugin;
#ifdef __cplusplus
}
#endif
#endif
