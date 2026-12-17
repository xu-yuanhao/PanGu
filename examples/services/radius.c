/* Explicit network refresh. No network on ordinary catalog installation. */
#include <pangu/services/model.h>
#include <pangu/services/resources.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static volatile sig_atomic_t interrupted;
static void stop(int sig) { (void)sig; interrupted=1; }
static int cancel(void *ctx) { (void)ctx; return interrupted!=0; }
int main(int argc,char **argv) {
  if (argc<2 || argc>3) {
    fprintf(stderr,"Usage: %s AGENT_DIR [TRUSTED_GATEWAY]\n",argv[0]);
    return 2;
  }
  signal(SIGINT,stop);
  pg_host *host=NULL;
  pg_scope *scope=NULL;
  pg_lease *lease=NULL;
  pg_resources_config resources={.user_directory=argv[1],.cwd=argv[1]};
  pg_radius_config cfg={.allow_network=1,.cancel=cancel};
  if (argc==3) cfg.gateway=(pangu_slice){argv[2],strlen(argv[2])};
  pg_status st=pg_host_create(&host);
  if (!st) st=pg_plugin_install(pg_host_root(host),&pg_resources_plugin,&resources,sizeof(resources),&scope);
  if (!st) st=pg_plugin_install(pg_host_root(host),&pg_radius_catalog_plugin,&cfg,sizeof(cfg),&scope);
  if (!st) st=pg_service_acquire(pg_host_root(host),PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&lease);
  if (!st) {
    const pg_model_catalog_service *api=pg_lease_table(lease);
    void *ctx=pg_lease_context(lease);
    size_t count=0;
    for (size_t i=0;i<api->count(ctx);++i) {
      pangu_slice provider=api->at(ctx,i)->model.provider;
      if (provider.len==6 && !memcmp(provider.data,"radius",6)) ++count;
    }
    printf("Radius models: %zu\n",count);
    pg_lease_release(lease);
  } else fputs("Radius refresh failed.\n",stderr);
  if (host) pg_host_destroy(host);
  return interrupted ? 130 : st ? 1 : 0;
}
