#include <pangu/agent/app.h>
#include <pangu/agent/storage.h>
#include <stdio.h>
#include <string.h>
#define S(str) ((pangu_slice){str, sizeof(str)-1})
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"driver line %d\n",__LINE__); return 1; } } while(0)
static struct {
    int creates, releases, runs, cancelled, fail, fallback, wrong_abi, stop;
    pg_agent_app *app;
} state;

static pangu_status fallback(void *ctx, pangu_core *c, const pangu_core *in,
                             pangu_model_sink sink, void *target) {
    (void)ctx; (void)c; (void)in; (void)sink; (void)target;
    ++state.fallback;
    return PANGU_MODEL_ERROR;
}
static pangu_status answer(void *ctx, pangu_core *c, const pangu_core *in,
                           pangu_model_sink sink, void *target) {
    (void)ctx; (void)c; (void)in;
    if (state.stop) {
        pg_session_cancel(pg_agent_app_session(state.app));
        return PANGU_CANCELLED;
    }
    pangu_content block = {.kind=PANGU_TEXT,.data=S("driver reply")};
    pangu_message m = {.role=PANGU_ASSISTANT,.content=&block,.content_count=1,
                       .stop_reason=PANGU_STOP};
    return sink(target,&m,1);
}
static pangu_status run(void *ctx, pangu_core *draft, const pangu_message *m,
                        size_t count, const pangu_loop_config *cfg) {
    if (ctx != &state) return PANGU_INVALID;
    ++state.runs;
    pangu_loop_config selected = *cfg;
    selected.request = answer;
    return pangu_core_run(draft,m,count,&selected);
}
static void cancel(void *ctx, pangu_core *draft) {
    if (ctx == &state && pangu_core_is_cancelled(draft)) ++state.cancelled;
}
static void release(void *ctx) { if (ctx == &state) ++state.releases; }
static pg_status create(void *ctx, pg_scope *scope, const pg_session_options *opts,
                        pg_execution_driver *out) {
    if (ctx != &state || !opts) return PG_INVALID;
    ++state.creates;
    pg_status rc = pg_scope_defer(scope,release,ctx);
    if (rc != PG_OK) return rc;
    if (state.fail) return PG_FAILED;
    *out = (pg_execution_driver){ctx,run,cancel};
    return PG_OK;
}
static pg_status install(pg_scope *scope, const void *config, size_t len) {
    (void)config; (void)len;
    static const pg_driver_factory factory={sizeof(factory),create};
    return pg_service_register(scope,PG_NAME(PG_DRIVER_SERVICE),
        PG_DRIVER_ABI + state.wrong_abi,&factory,&state);
}
int main(void) {
    const pg_plugin plugin={.abi=PANGU_SERVICES_ABI,.size=sizeof(pg_plugin),
                            .name=PG_NAME("third.driver"),.apply=install};
    pg_session_options opts={S("driver.jsonl"),PG_STORE_JSONL,1,0};
    pg_component components[]={
        {.plugin=pg_storage_plugin(),.config=&opts.backend,.config_size=sizeof(opts.backend)},
        {.plugin=&plugin}};
    remove("driver.jsonl");
    remove("other.jsonl");
    CHECK(pg_agent_app_open_composed(&opts,components,1,NULL,&state.app)==PG_NOT_FOUND && !state.app);
    state.wrong_abi=1;
    CHECK(pg_agent_app_open_composed(&opts,components,2,NULL,&state.app)==PG_ABI && !state.app);
    state.wrong_abi=0;
    state.fail=1;
    CHECK(pg_agent_app_open_composed(&opts,components,2,NULL,&state.app)==PG_FAILED && !state.app);
    CHECK(state.creates==1 && state.releases==1);
    state.fail=0;
    CHECK(pg_agent_app_open_composed(&opts,components,2,NULL,&state.app)==PG_OK);
    pangu_content block={.kind=PANGU_TEXT,.data=S("prompt")};
    pangu_message prompt={.role=PANGU_USER,.content=&block,.content_count=1};
    pangu_loop_config cfg={.request=fallback};
    CHECK(pg_agent_app_run(state.app,&prompt,1,&cfg)==PG_SESSION_OK && state.runs==1);
    CHECK(pg_agent_app_retry(state.app,&cfg)==PG_SESSION_OK && state.runs==2);
    pangu_session *old=pg_agent_app_session(state.app);
    state.fail=1;
    CHECK(pg_agent_app_switch(state.app,S("other.jsonl"),1)==PG_FAILED);
    CHECK(pg_agent_app_session(state.app)==old);
    state.fail=0;
    CHECK(pg_agent_app_switch(state.app,(pangu_slice){0},0)==PG_OK);
    const pangu_core *messages=pg_session_messages(pg_agent_app_session(state.app));
    CHECK(pangu_core_message_count(messages)==2);
    const pangu_message *reply=pangu_core_message_at(messages,1);
    CHECK(reply->content_count && reply->content[0].data.len==12 &&
          !memcmp(reply->content[0].data.data,"driver reply",12));
    CHECK(pg_agent_app_switch(state.app,S("other.jsonl"),1)==PG_OK);
    state.stop=1;
    CHECK(pg_agent_app_run(state.app,&prompt,1,&cfg)==PG_SESSION_CANCELLED);
    CHECK(state.cancelled==1 && state.runs==3);
    pg_agent_app_close(state.app);
    CHECK(state.creates==5 && state.releases==5 && !state.fallback);
    remove("driver.jsonl");
    remove("other.jsonl");
    return 0;
}
