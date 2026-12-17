/* Standalone consumer. Pass trusted models.json and a context file, never a
 * key on the command line. Provider credentials default to the environment. */
#include <pangu/services/inference.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

static volatile sig_atomic_t interrupted;
static void interrupt(int sig) { (void)sig; interrupted=1; }
static pangu_status poll_request(void *ctx) {
  (void)ctx;
  return interrupted ? PANGU_CANCELLED : PANGU_OK;
}
static pangu_slice arg(const char *v) { return (pangu_slice){v,strlen(v)}; }
static pangu_slice read_file(const char *path) {
  FILE *f=fopen(path,"rb");
  if (!f) return (pangu_slice){0};
  long n=fseek(f,0,SEEK_END) ? -1 : ftell(f);
  char *data=n>0 && !fseek(f,0,SEEK_SET) ? malloc((size_t)n) : NULL;
  if (data && fread(data,1,(size_t)n,f)!=(size_t)n) { free(data); data=NULL; }
  fclose(f);
  return (pangu_slice){data,data ? (size_t)n : 0};
}
int main(int argc,char **argv) {
  if (argc!=2 && argc!=6 && argc!=7) {
    fprintf(stderr,"Usage: %s models.json [classifier|image provider id context.json [options.json]]\n",argv[0]);
    return 2;
  }
  signal(SIGINT,interrupt);
#ifdef SIGBREAK
  signal(SIGBREAK,interrupt);
#endif
  pg_host *host=NULL;
  pg_scope *scope=NULL;
  pg_lease *lease=NULL;
  pg_catalog_config cfg={0};
  int result=2;
  if (strcmp(argv[1],"-") && !(cfg.json=read_file(argv[1])).data) return 2;
  if (pg_host_create(&host) || pg_plugin_install(pg_host_root(host),&pg_model_catalog_plugin,&cfg,sizeof(cfg),&scope) ||
      pg_service_acquire(scope,PG_NAME(PG_INFERENCE_SERVICE),1,&lease)) goto done;
  const pg_inference_service *service=pg_lease_table(lease);
  void *ctx=pg_lease_context(lease);
  if (argc==2) {
    for (size_t i=0; i<service->count(ctx); ++i) {
      const pg_inference_entry *e=service->at(ctx,i);
      printf("%s\t%.*s\t%.*s\n",e->kind==PG_CLASSIFIER ? "classifier" : "image",
             (int)e->model.provider.len,e->model.provider.data,(int)e->model.id.len,e->model.id.data);
    }
    result=0;
  } else if (!strcmp(argv[2],"classifier") || !strcmp(argv[2],"image")) {
    pg_inference_request q={.kind=!strcmp(argv[2],"classifier") ? PG_CLASSIFIER : PG_IMAGE_GENERATION,
        .provider=arg(argv[3]),.id=arg(argv[4]),.context_json=read_file(argv[5]),.poll=poll_request};
    if (argc==7) q.options_json=read_file(argv[6]);
    if (q.context_json.len && (argc!=7 || q.options_json.len)) {
      pangu_slice out={0};
      pangu_status status=service->run(ctx,&q,&out);
      if (out.data) {
        fwrite(out.data,1,out.len,stdout);
        fputc('\n',stdout);
        service->release(out);
      }
      result=status==PANGU_CANCELLED ? 130 : status ? 1 : 0;
    }
    free((void *)q.options_json.data);
    free((void *)q.context_json.data);
  }
done:
  if (lease) pg_lease_release(lease);
  if (host) pg_host_destroy(host);
  free((void *)cfg.json.data);
  return result;
}
