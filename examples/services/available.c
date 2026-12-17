/* List configured models locally. Never print a key or login response. */
#include <pangu/services/availability.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static volatile sig_atomic_t stopped;
static void stop(int sig) { (void)sig; stopped=1; }
static pangu_status show(void *ctx,pg_available_kind kind,const pangu_model_config *m,
                         pg_auth_source source) {
  (void)ctx;
  static const char *const names[]={"chat","classifier","image"};
  static const char *const auth[]={"none","stored","oauth","environment","config","ambient"};
  if (stopped) return PANGU_CANCELLED;
  return printf("%s\t%.*s\t%.*s\t%s\n",names[kind],(int)m->provider.len,m->provider.data,
      (int)m->id.len,m->id.data,auth[source])<0 ? PANGU_MODEL_ERROR : PANGU_OK;
}
int main(int argc,char **argv) {
  if (argc<2 || argc>3) {
    fprintf(stderr,"Usage: %s absolute-agent-dir [provider]\n",argv[0]);
    return 2;
  }
  signal(SIGINT,stop);
  pg_host *host=NULL;
  pg_scope *scope=NULL;
  pg_lease *lease=NULL;
  pg_resources_config resources={.user_directory=argv[1],.cwd=argv[1]};
  if (pg_host_create(&host)) return 1;
  pg_scope *root=pg_host_root(host);
  int result=1;
  if (!pg_plugin_install(root,&pg_resources_plugin,&resources,sizeof(resources),&scope) &&
      !pg_plugin_install(root,&pg_model_catalog_plugin,NULL,0,&scope) &&
      !pg_service_acquire(root,PG_NAME(PG_AVAILABLE_MODELS_SERVICE),1,&lease)) {
    const pg_available_models_service *api=pg_lease_table(lease);
    pangu_slice filter=argc==3 ? (pangu_slice){argv[2],strlen(argv[2])} : (pangu_slice){0};
    pangu_status st=api->visit(pg_lease_context(lease),filter,NULL,show,NULL);
    result=st==PANGU_CANCELLED ? 130 : st ? 1 : 0;
    pg_lease_release(lease);
  }
  pg_host_destroy(host);
  return result;
}
