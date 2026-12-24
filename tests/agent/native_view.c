/* No implementation library linked. All interaction crosses public tables. */
#include <pangu/agent/app.h>
#include <stdio.h>
static const pg_plugin_host_api *host;
static pg_view_config view;
static const pg_session_service *session;
static uint64_t subscription;
static int commits;
#ifdef TEST_CANCEL_VIEW
static int cancelling;
#endif
static void event(void *ctx, pangu_session *s, const pg_session_event *e) {
#ifdef TEST_CANCEL_VIEW
  if (cancelling && e->kind == PG_SESSION_LIVE) {
    cancelling = 0;
    session->cancel(s);
  }
#endif
  if (ctx == &view && s == view.session && e->kind == PG_SESSION_COMMITTED) ++commits;
}
static pg_status start(void *ctx) {
  commits = 0;
  subscription = 0;
  return session->subscribe(view.session, event, ctx, &subscription) == PG_SESSION_OK
           ? PG_OK : PG_FAILED;
}
static pg_status run(void *ctx) {
  if (ctx != &view) return PG_INVALID;
  pangu_content text={.kind=PANGU_TEXT,.data={"view prompt",11}};
  pangu_message m={.role=PANGU_USER,.content=&text,.content_count=1};
#ifdef TEST_CANCEL_VIEW
  cancelling = 1;
  if (view.actions->run(view.actions_ctx, &m, 1, view.config) != PG_SESSION_CANCELLED ||
      cancelling) return PG_FAILED;
  commits = 0;
  puts("native view cancelled");
#endif
  if (view.actions->run(view.actions_ctx, &m, 1, view.config) != PG_SESSION_OK ||
      !commits) return PG_FAILED;
  puts("native view committed");
  return PG_OK;
}
static void poll_view(void *ctx) { (void)ctx; }
static void stop(void *ctx) {
  (void)ctx;
  if (subscription) session->unsubscribe(view.session, subscription);
  puts("native view stopped");
}
static pg_status install(pg_scope *scope,const void *config,size_t size) {
  if (!config || size != sizeof(view)) return PG_INVALID;
  view=*(const pg_view_config *)config;
  if (!view.config || view.config_size != sizeof(pangu_loop_config)) return PG_INVALID;
  const pg_lease *lease = host->dependency(scope, 0);
  session = host->table(lease);
  if (!session || host->context(lease)!=view.session) return PG_ABI;
  static const pg_view_service api={sizeof(api),start,run,poll_view,stop};
  return host->register_service(scope,PG_NAME(PG_PRESENTATION_SERVICE),
                               PG_PRESENTATION_ABI,&api,&view);
}
static const pg_plugin *factory(const pg_plugin_host_api *api) {
  static const pg_dependency dep={{PG_SESSION_SERVICE,sizeof(PG_SESSION_SERVICE)-1},PG_SESSION_ABI};
  static const pg_plugin plugin={PANGU_SERVICES_ABI,sizeof(pg_plugin),
      {"test.view",9},&dep,1,install};
  host=api;
  return &plugin;
}
PG_PLUGIN_EXPORT const pg_dynamic_descriptor pangu_plugin_descriptor_v1={
    PG_DYNAMIC_ABI,sizeof(pg_dynamic_descriptor),factory};
