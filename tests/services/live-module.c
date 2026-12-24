/* Third-party decorator. Only host-injected functions and public descriptors
 * are used. The poll callback runs from the shared library during real I/O. */
#include "live-module.h"
static const pg_plugin_host_api *host;

static void poll_transport(void *ctx) {
  live_probe *p = ctx;
  ++p->polls;
  p->poll(p->poll_ctx);
}
static void notified(void *ctx, pg_name topic, const void *data, size_t size) {
  (void)topic; (void)data; (void)size;
  ++((live_probe *)ctx)->events;
}
static void closing(void *ctx) {
  live_probe *p = ctx;
  ++p->shutdowns;
  pg_lease *lease = NULL;
  if (host->acquire(p->root, p->name, 1, &lease) == PG_NOT_FOUND)
    ++p->withdrawals;
  if (lease) host->release(lease);
  if (p->signal) p->signal(p->barrier);
}
static void cleanup(void *ctx) {
  ++((live_probe *)ctx)->cleanups;
}
static pg_status apply(pg_scope *scope, const void *config, size_t size) {
  if (!config || size != sizeof(live_config)) return PG_INVALID;
  const live_config *cfg = config;
  live_probe *p = cfg->probe;
  pg_status z = host->defer(scope, cleanup, p);
  if (z == PG_OK) z = host->on_close(scope, closing, p);
  if (z == PG_OK) z = host->event_on(scope, PG_NAME("live.probe"), notified, p);
  if (z != PG_OK || p->fail) return PG_FAILED;
  p->poll = *cfg->poll;
  p->poll_ctx = *cfg->poll_ctx;
  *cfg->poll = poll_transport;
  *cfg->poll_ctx = p;
  z = p->provider->apply(scope, cfg->config, cfg->size);
  *cfg->poll = p->poll;
  *cfg->poll_ctx = p->poll_ctx;
  return z;
}
static const pg_plugin *factory(const pg_plugin_host_api *api) {
  static const pg_plugin plugin = {PANGU_SERVICES_ABI, sizeof(pg_plugin),
      {"live.transport", 14}, NULL, 0, apply};
  if (api->size < sizeof(*api) || !api->on_close) return NULL;
  host = api;
  return &plugin;
}
PG_PLUGIN_EXPORT const pg_dynamic_descriptor pangu_plugin_descriptor_v1 = {
    PG_DYNAMIC_ABI, sizeof(pg_dynamic_descriptor), factory};
