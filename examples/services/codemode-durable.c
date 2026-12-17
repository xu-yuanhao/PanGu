/* Run with a fresh database and a local side-effect log. The crash mode
 * exits after the nested result commits but before JS receives that result. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pangu/agent/durable.h>
#include <pangu/services/codemode.h>
#include <pangu/services/schema.h>
#define SL(s) ((pangu_slice){s,sizeof(s)-1})
typedef struct { pangu_tool_sink sink; void *out; } pending;
typedef struct { int parallel,started,released; pending ops[2]; pg_durable *d; const char *log; char output[4096]; int second,delivered,crash,answered,rich,readback,rollback,deleted,replay; } example;

static pangu_slice write_output(void *ctx,pangu_slice name,pangu_slice bytes) {
  example *ex=ctx;
  int n=snprintf(ex->output,sizeof(ex->output),"%s.%.*s",ex->log,(int)name.len,name.data);
  if (n<0 || (size_t)n>=sizeof(ex->output)) return (pangu_slice){0};
  FILE *file=fopen(ex->output,"wb");
  if (!file) return (pangu_slice){0};
  size_t count=fwrite(bytes.data,1,bytes.len,file);
  if (fclose(file) || count!=bytes.len) return (pangu_slice){0};
  return (pangu_slice){ex->output,(size_t)n};
}
static pangu_status store_status(pg_durable_status status) {
  if (status==PG_DURABLE_OK) return PANGU_OK;
  if (status==PG_DURABLE_CANCELLED) return PANGU_CANCELLED;
  return status==PG_DURABLE_NOMEM ? PANGU_NOMEM : PANGU_TOOL_ERROR;
}
static pangu_status read_replay(void *ctx,pangu_slice *out) {
  pg_durable *d=((example *)ctx)->d;
  return store_status(pg_durable_read_tool_replay(d,pg_durable_active_tool_task(d),out));
}
static pangu_status write_replay(void *ctx,pangu_slice json) {
  pg_durable *d=((example *)ctx)->d;
  return store_status(pg_durable_write_tool_replay(d,pg_durable_active_tool_task(d),json));
}
static pangu_status read_store(void *ctx,pangu_slice *snapshot) {
  pg_durable *d=((example *)ctx)->d;
  pg_durable_task_info task;
  pg_durable_status z=pg_durable_task_get(d,pg_durable_active_tool_task(d),&task);
  if (z!=PG_DURABLE_OK) return store_status(z);
  if (task.abort_requested) return PANGU_CANCELLED;
  return store_status(pg_durable_codemode_store(d,task.conversation_id,snapshot));
}
static pangu_status stage_store(void *ctx,pangu_slice snapshot) {
  pg_durable *d=((example *)ctx)->d;
  return store_status(pg_durable_stage_codemode_store(d,pg_durable_active_tool_task(d),snapshot));
}

static pangu_status nested(void *ctx,pangu_core *core,pangu_slice key,const pangu_content *call,
                           pangu_tool_sink sink,void *out) {
  (void)core;
  example *ex=ctx;
  uint64_t tid=pg_durable_active_tool_task(ex->d);
  const pangu_message *result=NULL;
  pg_durable_status rc=pg_durable_execute_nested_tool_result(ex->d,tid,key,call,&result);
  if (ex->replay && rc==PG_DURABLE_INVALID)
    fprintf(stderr,"Durable rejected changed nested arguments on replay\n");
  if (rc!=PG_DURABLE_OK) return rc==PG_DURABLE_NOMEM ? PANGU_NOMEM : PANGU_TOOL_ERROR;
  if ((ex->crash && (!ex->parallel || ++ex->delivered==3)) || (ex->second && ++ex->delivered==2)) _Exit(99);
  return sink(out,result,1);
}
static pangu_status launch(void *ctx,pangu_slice key,const pangu_content *call) {
  example *ex=ctx;
  return store_status(pg_durable_nested_start(ex->d,pg_durable_active_tool_task(ex->d),key,call));
}
static pangu_status next_result(void *ctx,pangu_slice *key,const pangu_message **result) {
  example *ex=ctx;
  pg_durable_status rc=pg_durable_nested_next(ex->d,pg_durable_active_tool_task(ex->d),key,result);
  if (rc==PG_DURABLE_BUSY) return PANGU_BUSY;
  if (!rc && ex->crash && ++ex->delivered==3) {
    assert(ex->started==2 && ex->released==2);
    _Exit(99);
  }
  return store_status(rc);
}
static pangu_status finish(void *ctx) {
  example *ex=ctx;
  return store_status(pg_durable_nested_release(ex->d,pg_durable_active_tool_task(ex->d)));
}
static pangu_status record(void *ctx,pangu_core *core,const pangu_content *call,pangu_tool_sink sink,void *out) {
  (void)core;(void)call;
  example *ex=ctx;
  FILE *log=fopen(ex->log,"ab");
  if (!log) return PANGU_TOOL_ERROR;
  fputs("saved\n",log);
  if (fclose(log)) return PANGU_TOOL_ERROR;
  pangu_content block={.kind=PANGU_TEXT,.data=SL("plain fallback")};
  pangu_message msg={.role=PANGU_TOOL_RESULT,.content=&block,.content_count=1,
                     .structured_json=SL("{\"id\":\"receipt\"}")};
  return sink(out,&msg,1);
}
/* Pi codemode.test.ts: the second operation completes first. The synchronous
 * fallback makes an adapter without async support fail without hanging. */
static pangu_status start_slow(void *ctx,pangu_core *core,const pangu_content *call,
                               pangu_tool_sink sink,void *out,void **op) {
  (void)core;(void)call;
  example *ex=ctx;
  if (ex->started>=2) return PANGU_INVALID;
  pending *p=&ex->ops[ex->started++];
  *p=(pending){sink,out};
  *op=p;
  return PANGU_OK;
}
static void release_slow(void *ctx,void *op) {
  ((pending *)op)->sink=NULL;
  ++((example *)ctx)->released;
}
static pangu_status sync_slow(void *ctx,pangu_core *core,const pangu_content *call,
                              pangu_tool_sink sink,void *out) {
  (void)ctx;(void)core;(void)call;
  pangu_content block={.kind=PANGU_TEXT,.data=SL("ok")};
  pangu_message msg={.role=PANGU_TOOL_RESULT,.content=&block,.content_count=1};
  return sink(out,&msg,1);
}
static pangu_status pump(void *ctx,pangu_core *core) {
  example *ex=ctx;
  for (int i=1;i>=0;i--) if (ex->ops[i].sink) {
    pending p=ex->ops[i];
    ex->ops[i].sink=NULL;
    return sync_slow(ctx,core,NULL,p.sink,p.out);
  }
  return PANGU_INVALID;
}
static pangu_status model(void *ctx,pangu_core *owner,const pangu_core *request,
                          pangu_model_event_sink sink,void *out) {
  (void)owner;
  example *ex=ctx;
  size_t n=pangu_core_message_count(request);
  assert(n);
  const pangu_message *last=pangu_core_message_at(request,n-1);
  int done=last->role==PANGU_TOOL_RESULT;
  if (done) {
    if ((ex->parallel || ex->replay) && last->is_error) return PANGU_MODEL_ERROR;
    assert(!!last->is_error==ex->rollback && last->content_count);
    pangu_slice text=last->content[0].data;
    for (size_t i=0;i+12<=text.len;++i)
      if (!memcmp(text.data+i,"done:receipt",12)) ex->answered=1;
    if (ex->rollback) {
      ex->answered=1;
    } else if (ex->readback) {
      fprintf(stderr,"store restored=%d\n",ex->answered);
      if (!ex->deleted) {
        pangu_slice d=last->details_json;
        size_t i=0;
        while (i+14<=d.len && memcmp(d.data+i,"fullOutputPath",14)) ++i;
        assert(i+14<=d.len);
      }
    } else assert(ex->answered);
    if (ex->parallel) {
      assert(ex->started==1 && ex->released==1);
      pangu_slice d=last->details_json;
      const char *expected[]={"{\"id\":1,\"name\":\"slow\"", "{\"id\":2,\"name\":\"slow\"",
        "{\"id\":3,\"name\":\"record\"", "{\"id\":4,\"name\":\"slow\"",
        "\"status\":\"cancelled\""};
      size_t offset=0;
      for (size_t i=0;i<sizeof(expected)/sizeof(*expected);i++) {
        size_t n=strlen(expected[i]);
        while (offset+n<=d.len && memcmp(d.data+offset,expected[i],n)) ++offset;
        assert(offset+n<=d.len);
        offset+=n;
      }
    }
    int image=0;
    for (size_t i=0;i<last->content_count;i++) image |= last->content[i].kind==PANGU_IMAGE;
    ex->rich=image && last->details_json.len && last->nested_calls_json.len;
    fprintf(stderr,"image=%d details=%zu nested=%zu\n",image,last->details_json.len,last->nested_calls_json.len);
  }
  pangu_content block=done ? (pangu_content){.kind=PANGU_TEXT,.data=SL("complete")} :
      (pangu_content){.kind=PANGU_TOOL_CALL,.name=SL("codemode"),.id=SL("outer"),
        .data=SL("{\"code\":\"const value=(await tools.record({})).id; store('receipt',value); text('done:'+value); image('data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=')\"}")};
  if (!done && ex->replay && !ex->readback) {
    block.data=SL("{\"code\":\"const start=Date.now(); for(let i=0;i<10000;i++) Math.random(); if(start!==new Date().getTime() || Date()!==new Date(start).toString() || typeof WeakRef!=='undefined') throw Error('clock'); const r=await tools.record({at:+new Date(),nonce:Math.random()}); await tools.record({at:Date.now(),nonce:Math.random(),first:r.id}); store('receipt',r.id); text('done:'+r.id)\"}");
  }
  if (!done && ex->parallel) {
    block.data=SL("{\"code\":\"const order=[]; await Promise.all([1,2].map(id=>tools.slow({id}).then(()=>order.push(id)))); if(order.join()!=='2,1') throw Error('arrival order'); const r=await tools.record({order}); tools.slow({id:9}); text('done:'+r.id)\"}");
  }
  if (!done && ex->readback) {
    block.id=SL("readback");
    block.data=SL("{\"code\":\"text('done:'+load('receipt')); text('x'.repeat(60000)); store('receipt',undefined)\"}");
  }
  if (!done && ex->rollback) {
    block.id=SL("rollback");
    block.data=SL("{\"code\":\"store('receipt','bad'); throw Error('rollback')\"}");
  }
  if (!done && ex->deleted) {
    block.id=SL("deleted");
    block.data=SL("{\"code\":\"if(load('receipt')!==undefined) throw Error('stale'); text('done:receipt')\"}");
  }
  pangu_message msg={.role=PANGU_ASSISTANT,.content=&block,.content_count=1,
                      .stop_reason=done ? PANGU_STOP : PANGU_TOOL_USE};
  pangu_assistant_event event={.kind=PANGU_ASSISTANT_START};
  pangu_status st=sink(out,&msg,&event);
  event.kind=PANGU_ASSISTANT_DONE;
  event.reason=msg.stop_reason;
  return st ? st : sink(out,&msg,&event);
}
int main(int argc,char **argv) {
  if (argc!=5 && !(argc==6 && (!strcmp(argv[5],"--parallel") || !strcmp(argv[5],"--rich") || !strcmp(argv[5],"--replay")))) return 2;
  example ex={.log=argv[3],.crash=!strcmp(argv[4],"crash"),.readback=!strcmp(argv[4],"readback")};
  ex.parallel=argc==6 && !strcmp(argv[5],"--parallel");
  ex.second=!strcmp(argv[4],"second");
  ex.replay=argc==6 && !strcmp(argv[5],"--replay");
  ex.rollback=!strcmp(argv[4],"rollback");
  ex.deleted=!strcmp(argv[4],"deleted");
  ex.readback |= ex.rollback || ex.deleted;
  pg_durable_options opts={.backend=!strcmp(argv[1],"sqlite") ? PG_DURABLE_STORE_SQLITE : PG_DURABLE_STORE_JSONL,
      .path={argv[2],strlen(argv[2])},.create=ex.crash};
  assert(pg_durable_open(&opts,&ex.d)==PG_DURABLE_OK);
  pg_host *host=NULL;
  pg_scope *scope=NULL;
  pg_lease *lease=NULL;
  assert(!pg_host_create(&host));
  pangu_tool inner={.name=SL("record"),.description=SL("Save one receipt"),.schema_json=SL("{\"type\":\"object\"}"),
                    .execute=record,.validate=pg_schema_validate,.ctx=&ex};
  pangu_tool source[]={inner,{.name=SL("slow"),.description=SL("Finish second first"),
      .schema_json=SL("{\"type\":\"object\"}"),.validate=pg_schema_validate,.ctx=&ex,
      .execute=sync_slow,.start=start_slow,.release=release_slow}};
  pangu_loop_config calls={.tools=source,.tool_count=ex.parallel ? 2 : 1,.ctx=&ex,.pump=pump};
  pg_codemode_config cfg={.loop=&calls,.ctx=&ex,.nested=nested,
                          .read_replay=read_replay,.write_replay=write_replay,
                          .write_output=write_output,.read_store=read_store,.stage_store=stage_store};
  if (ex.parallel) {
    cfg.nested=NULL;
    cfg.nested_start=launch;
    cfg.nested_next=next_result;
    cfg.nested_release=finish;
  }
  assert(!pg_plugin_install(pg_host_root(host),&pg_codemode_plugin,&cfg,sizeof(cfg),&scope));
  assert(!pg_service_acquire(pg_host_root(host),PG_NAME(PG_CODEMODE_TOOLS),1,&lease));
  const pg_tools_service *tools=pg_lease_table(lease);
  pg_durable_tool defs[]={{.tool=tools->tools[0],.replay=PG_TOOL_REPLAY_SAFE},
                          {.tool=inner,.replay=PG_TOOL_REPLAY_UNSAFE},
                          {.tool=source[1],.replay=PG_TOOL_REPLAY_SAFE}};
  pangu_loop_config loop={.ctx=&ex,.pump=pump,.request_events=model,.request_ctx=&ex,.has_request_ctx=1};
  assert(!pg_durable_set_execution(ex.d,&loop,defs,ex.parallel ? 3 : 2,NULL));
  if (opts.create || ex.readback) {
    pangu_content text={.kind=PANGU_TEXT,.data=SL("go")};
    pangu_message user={.role=PANGU_USER,.content=&text,.content_count=1};
    pg_durable_submission_draft draft={.message=&user};
    uint64_t id=0;
    assert(!pg_durable_submit(ex.d,1,&draft,&id));
  }
  pg_durable_status drained=pg_durable_drain(ex.d);
  if (ex.parallel)
    fprintf(stderr,"async starts=%d releases=%d answered=%d\n",ex.started,ex.released,ex.answered);
  if (!ex.parallel && !ex.replay) assert(!drained && ex.answered);
  pg_durable_destroy(ex.d);
  pg_lease_release(lease);
  pg_host_destroy(host);
  return drained || !ex.answered || (!ex.parallel && !ex.readback && !ex.replay && !ex.rich);
}
