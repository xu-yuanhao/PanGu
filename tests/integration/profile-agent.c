/* Agent app/storage consumer for the same cumulative-stream shape as Core. */
#include <pangu/agent/app.h>
#ifdef PG_PROFILE_DURABLE
#include <pangu/agent/durable.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { char *text; size_t chunks,bytes,events; } workload;
static int mark_first;
#ifdef PG_COUNT_SNAPSHOTS
/* Link-only instrumentation. Count actual encoder calls before reopen;
 * restore performs independent validation against the stored projection. */
#include "internal.h"
#include <sys/types.h>
static size_t encoded[3], prefix_reads, payload, revisions;
extern char *__real_yyjson_mut_write_opts(const yyjson_mut_doc *, yyjson_write_flag,
    const yyjson_alc *, size_t *, yyjson_write_err *);
char *__wrap_yyjson_mut_write_opts(const yyjson_mut_doc *doc, yyjson_write_flag flags,
    const yyjson_alc *alc, size_t *len, yyjson_write_err *err) {
    char *result=__real_yyjson_mut_write_opts(doc,flags,alc,len,err);
    static const char session[]="{\"format\":\"pangu.session\",";
    if (result && len && *len>=sizeof(session)-1 &&
        !memcmp(result,session,sizeof(session)-1)) {
        payload+=*len+1;
        ++revisions;
    }
    return result;
}
extern ssize_t __real_pread(int,void *,size_t,off_t);
ssize_t __wrap_pread(int fd,void *buffer,size_t size,off_t offset) {
    prefix_reads+=size;
    return __real_pread(fd,buffer,size,offset);
}
static int encoding;
extern pg_session_status __real_pg_input_attach(pangu_session *,const pangu_message *);
pg_session_status __wrap_pg_input_attach(pangu_session *s,const pangu_message *m) {
    encoding=2;
    pg_session_status result=__real_pg_input_attach(s,m);
    encoding=0;
    return result;
}
extern yyjson_mut_val *__real_pg_encode_message(yyjson_mut_doc *,const pangu_message *);
extern yyjson_mut_val *__real_pg_tree_encode(yyjson_mut_doc *,const pg_tree *);
yyjson_mut_val *__wrap_pg_encode_message(yyjson_mut_doc *d,const pangu_message *m) {
    ++encoded[encoding];
    return __real_pg_encode_message(d,m);
}
yyjson_mut_val *__wrap_pg_tree_encode(yyjson_mut_doc *d,const pg_tree *t) {
    encoding=1;
    yyjson_mut_val *result=__real_pg_tree_encode(d,t);
    encoding=0;
    return result;
}
#endif
static void event(void *ctx,pangu_core *owner,const pangu_event *e) {
    (void)owner; (void)e;
    if (!((workload *)ctx)->events++ && mark_first) { puts("{\"first\":true}"); fflush(stdout); }
}
static pangu_status model(void *ctx,pangu_core *owner,const pangu_core *view,pangu_model_sink sink,void *target) {
    (void)owner;(void)view;workload *w=ctx;
    pangu_content text={.kind=PANGU_TEXT};
    pangu_message reply={.role=PANGU_ASSISTANT,.content=&text,.content_count=1,.stop_reason=PANGU_PENDING};
    pangu_status status=sink(target,&reply,0);text.data.data=w->text;
    for(size_t i=1;status==PANGU_OK && i<=w->chunks;++i){
        text.data.len=i*w->bytes;if(i==w->chunks)reply.stop_reason=PANGU_STOP;
        status=sink(target,&reply,i==w->chunks);
    }
    return status;
}
static size_t number(const char *s) {
    char *end=NULL;unsigned long long n=strtoull(s,&end,10);
    return !s[0] || *end || n>10000000?0:(size_t)n;
}
#ifdef PG_PROFILE_DURABLE
typedef struct {
    pg_host *host;
    pg_lease *lease;
    const pg_durable_service *api;
    pg_durable *runtime;
} instance;
static void close_instance(instance *app) {
    if(app->lease) pg_lease_release(app->lease);
    if(app->host) pg_host_destroy(app->host);
    *app=(instance){0};
}
static int open_instance(instance *app,const pg_session_options *opts,const pangu_loop_config *cfg) {
    pg_durable_options options={.path=opts->path,.create=opts->create,
        .backend=opts->backend==PG_STORE_SQLITE?PG_DURABLE_STORE_SQLITE:PG_DURABLE_STORE_JSONL};
    pg_scope *scope=NULL;
    if(pg_host_create(&app->host)!=PG_OK)return 0;
    if(pg_plugin_install(pg_host_root(app->host),pg_agent_durable_plugin(),&options,sizeof(options),&scope)==PG_OK &&
       pg_service_acquire(scope,PG_NAME(PG_DURABLE_SERVICE),PG_DURABLE_ABI,&app->lease)==PG_OK){
        app->api=pg_lease_table(app->lease);
        app->runtime=pg_lease_context(app->lease);
        if(app->api->set_execution(app->runtime,cfg,NULL,0,NULL)==PG_DURABLE_OK)return 1;
    }
    close_instance(app);
    return 0;
}
static int run_instance(instance *app,const pangu_message *prompt,const pangu_loop_config *cfg) {
    (void)cfg;
    pg_durable_submission_draft draft={.message=prompt};
    pg_durable_submission_record record={0};
    uint64_t id=0;
    return app->api->submit(app->runtime,1,&draft,&id)==PG_DURABLE_OK &&
           app->api->drain(app->runtime)==PG_DURABLE_OK &&
           app->api->submission_get(app->runtime,id,&record)==PG_DURABLE_OK &&
           record.status==PG_SUBMISSION_DONE;
}
static const pangu_core *messages(instance *app) {
    return app->api->messages(app->runtime,1);
}
#else
typedef pg_agent_app *instance;
static void close_instance(instance *app) {
    pg_agent_app_close(*app);
    *app=NULL;
}
static int open_instance(instance *app,const pg_session_options *opts,const pangu_loop_config *cfg) {
    (void)cfg;
    return pg_agent_app_open(opts,NULL,0,app)==PG_OK;
}
static int run_instance(instance *app,const pangu_message *prompt,const pangu_loop_config *cfg) {
    return pg_agent_app_run(*app,prompt,1,cfg)==PG_SESSION_OK;
}
static const pangu_core *messages(instance *app) {
    return pg_session_messages(pg_agent_app_session(*app));
}
#endif
static int verify(instance *app,size_t turns,const workload *w) {
    const pangu_core *view=messages(app);
    if(pangu_core_message_count(view)!=turns*2)return 0;
    for(size_t i=0;i<turns*2;++i){
        const pangu_message *m=pangu_core_message_at(view,i);
        size_t bytes=i%2?w->chunks*w->bytes:7;
        if(m->role!=(i%2?PANGU_ASSISTANT:PANGU_USER) || m->content_count!=1 ||
            m->content[0].kind!=PANGU_TEXT || m->content[0].data.len!=bytes ||
            memcmp(m->content[0].data.data,i%2?w->text:"profile",bytes))return 0;
        if(i%2 && m->stop_reason!=PANGU_STOP)return 0;
    }
    return 1;
}
int main(int argc,char **argv) {
    mark_first = getenv("PANGU_PROFILE_FIRST") != NULL;
    if(argc!=7)return 1;
    pg_session_backend backend=!strcmp(argv[1],"sqlite")?PG_STORE_SQLITE:PG_STORE_JSONL;
    if(!strcmp(argv[1],"memory"))backend=PG_STORE_MEMORY;
#ifndef PG_PROFILE_DURABLE
#endif
    else if(strcmp(argv[1],"sqlite") && strcmp(argv[1],"jsonl"))return 2;
    size_t instances=number(argv[3]),turns=number(argv[4]),chunks=number(argv[5]),bytes=number(argv[6]);
    if(!instances || !turns || !chunks || !bytes || chunks>SIZE_MAX/bytes || instances>SIZE_MAX/sizeof(instance))return 2;
    workload w={.chunks=chunks,.bytes=bytes};w.text=malloc(chunks*bytes);
    instance *apps=calloc(instances,sizeof(*apps));
    pangu_loop_config config={.ctx=&w,.request=model,.event=event};
    size_t path_bytes=strlen(argv[2])+64;char *path=malloc(path_bytes);
    if(!w.text || !apps || !path){free(w.text);free(apps);free(path);return 3;}
    memset(w.text,'x',chunks*bytes);size_t made=0;int failed=0;
    for(;made<instances;++made){
        int n=snprintf(path,path_bytes,"%s/session-%zu",argv[2],made);
        if(n<0 || (size_t)n>=path_bytes){failed=1;break;}
        pg_session_options options={.path={path,(size_t)n},.backend=backend,.create=1};
        if(!open_instance(&apps[made],&options,&config)){failed=1;break;}
    }
    if(!failed){puts("{\"ready\":true}");fflush(stdout);if(getchar()!='\n')failed=1;}
    pangu_content text={.kind=PANGU_TEXT,.data={"profile",7}};
    pangu_message prompt={.role=PANGU_USER,.content=&text,.content_count=1};
    for(size_t turn=0;!failed && turn<turns;++turn)for(size_t i=0;!failed && i<instances;++i)
        failed=!run_instance(&apps[i],&prompt,&config);
#ifdef PG_COUNT_SNAPSHOTS
    fprintf(stderr,"%s messages=%zu nodes=%zu input_checks=%zu\n",argv[1],encoded[0],encoded[1],encoded[2]);
    fprintf(stderr,"prefix_read_bytes=%zu\n",prefix_reads);
    fprintf(stderr,"payload=%zu revisions=%zu\n",payload,revisions);
    if (revisions!=instances*turns*2) failed=1;
    if (encoded[0]!=0 || encoded[1]!=instances*turns*2) failed=1;
    if (backend==PG_STORE_JSONL && prefix_reads) failed=1;
#endif
    for(size_t i=0;!failed && i<made;++i)failed=!verify(&apps[i],turns,&w);
    if(!failed){
        printf("{\"messages\":%zu,\"bytes\":%zu,\"events\":%zu}\n",instances*turns*2,instances*turns*(7+chunks*bytes),w.events);
        fflush(stdout);if(getchar()!='\n')failed=1;
    }
    for(size_t i=0;i<made;++i)close_instance(&apps[i]);
    /* The ephemeral backend has no reopen contract. */
    if(backend==PG_STORE_MEMORY)made=0;
    /* Reopen every real store after the retained-state resource sample. */
    for(size_t i=0;!failed && i<made;++i){
        int n=snprintf(path,path_bytes,"%s/session-%zu",argv[2],i);
        pg_session_options options={.path={path,(size_t)n},.backend=backend};
        if(!open_instance(&apps[i],&options,&config))failed=1;
        else {failed=!verify(&apps[i],turns,&w);close_instance(&apps[i]);}
    }
    free(path);free(apps);free(w.text);return failed;
}
