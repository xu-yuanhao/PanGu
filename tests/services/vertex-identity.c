/* Explicit URL and cancellation contracts independent of any cloud network. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "chat-internal.h"
#include "vertex-internal.h"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static pangu_status stop(void *ctx,pangu_core *owner) {
  (void)owner;
  ++*(int *)ctx;
  return PANGU_CANCELLED;
}
static pangu_status marker(void *ctx,pangu_core *owner) {
  FILE *f=fopen(ctx,"rb");
  (void)owner;
  if (f) { fclose(f); return PANGU_CANCELLED; }
  return PANGU_OK;
}
int main(int argc,char **argv) {
  if (argc==4) {
    /* Poll a marker created by the local peer after the GET has arrived. */
    assert(pg_chat_init()==PG_OK);
    pg_oauth_config cfg={{"google-vertex",13},{argv[1],strlen(argv[1])},marker,argv[2]};
    pangu_core *core=NULL;
    assert(!pangu_core_create(NULL,&core));
    yyjson_doc *doc=yyjson_read(argv[3],strlen(argv[3]),0);
    assert(doc);
    char *token=NULL;
    size_t size=0;
    assert(pg_vertex_exchange(&cfg,core,doc,&token,&size)==PANGU_CANCELLED);
    assert(!token && !size);
    yyjson_doc_free(doc);
    pangu_core_destroy(core);
    return 0;
  }
  buffer url={0};
  assert(!pg_vertex_url(&url,(pangu_slice){0},"gemini-2.5-flash",1,"my-project","us-central1"));
  assert(!strcmp(url.data,"https://us-central1-aiplatform.googleapis.com/v1/projects/my-project/"
                 "locations/us-central1/publishers/google/models/gemini-2.5-flash:streamGenerateContent?alt=sse"));
  free(url.data);
  url=(buffer){0};
  assert(!pg_vertex_url(&url,(pangu_slice){0},"projects/other/locations/eu/models/model",1,"demo","eu"));
  assert(!strcmp(url.data,"https://aiplatform.eu.rep.googleapis.com/v1/projects/other/locations/eu/"
                 "models/model:streamGenerateContent?alt=sse"));
  free(url.data);
  url=(buffer){0};
  assert(pg_vertex_url(&url,(pangu_slice){0},"model",1,"../bad","global")==PANGU_MODEL_ERROR);
  assert(pg_vertex_url(&url,(pangu_slice){0},"model",1,"project","bad/path")==PANGU_MODEL_ERROR);
  int polls=0;
  pg_oauth_config config={.poll=stop,.poll_ctx=&polls};
  pangu_core *owner=NULL;
  assert(!pangu_core_create(NULL,&owner));
  char *out=NULL;
  size_t len=0;
  const char raw[]="{\"type\":\"external_account\"}";
  yyjson_doc *adc=yyjson_read(raw,sizeof(raw)-1,0);
  assert(adc);
  assert(pg_vertex_exchange(&config,owner,adc,&out,&len)==PANGU_CANCELLED);
  assert(pg_vertex_exchange(&config,owner,NULL,&out,&len)==PANGU_CANCELLED);
  assert(polls==2 && !out && !len);
  yyjson_doc_free(adc);
  pangu_core_destroy(owner);
  return 0;
}
