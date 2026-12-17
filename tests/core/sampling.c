#include <pangu/core/state.h>
#include <pangu/core/transcript.h>
#include <pangu/core/proxy_request.h>
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define S(s) ((pangu_slice){s,sizeof(s)-1})
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"%d: %s\n",__LINE__,#x); abort(); } } while (0)

static const char lark_rule[] = "start: \"世界\"\n";
static const char regex_rule[] = "^(x|y)\\\\d+$";

static int eq(pangu_slice a,pangu_slice b) {
    return a.len==b.len && (!a.len || !memcmp(a.data,b.data,a.len));
}

static pangu_status prepare(void *ctx,pangu_core *c,pangu_request_update_sink sink,void *target) {
    (void)ctx; (void)c;
    char lark[sizeof(lark_rule)-1], regex[sizeof(regex_rule)-1];
    memcpy(lark,lark_rule,sizeof(lark)); memcpy(regex,regex_rule,sizeof(regex));
    pangu_tool t={.name=S("lookup"),.schema_json=S("{\"type\":\"object\"}"),
        .sampling={.kind=PANGU_SAMPLING_GRAMMAR,
            .openai_lark={lark,sizeof(lark)},.openai_regex={regex,sizeof(regex)}}};
    pangu_request_update u={.fields=PANGU_UPDATE_TOOLS,.tools=&t,.tool_count=1};
    pangu_status st=sink(target,&u);
    memset(lark,1,sizeof(lark)); memset(regex,2,sizeof(regex));
    return st;
}

static pangu_status request(void *ctx,pangu_core *c,const pangu_core *view,
        pangu_model_sink sink,void *target) {
    (void)view;
    if (ctx) {
        CHECK(pangu_core_active_tool_count(c)==1);
        const pangu_sampling_config *s=&pangu_core_active_tool_at(c,0)->sampling;
        CHECK(s->kind==PANGU_SAMPLING_GRAMMAR);
        CHECK(eq(s->openai_lark,S(lark_rule)) && eq(s->openai_regex,S(regex_rule)));
        CHECK(eq(pangu_core_active_tool_at(c,0)->schema_json,S("{\"type\":\"object\"}")));
    }
    return sink(target,&(pangu_message){.role=PANGU_ASSISTANT,.stop_reason=PANGU_STOP},1);
}

static void wire(pangu_core *c,pangu_sampling_config s) {
    pangu_core *snapshot=NULL, *encoded=NULL;
    CHECK(pangu_core_system_snapshot(c,&snapshot)==PANGU_OK);
    const pangu_message *m=pangu_core_message_at(snapshot,0);
    CHECK(m && m->tools_added_count==1 && m->tools_added[0].sampling.kind==s.kind);
    CHECK(eq(m->tools_added[0].sampling.openai_lark,s.openai_lark));
    CHECK(eq(m->tools_added[0].sampling.openai_regex,s.openai_regex));
    CHECK(pangu_proxy_request_json(c,snapshot,pangu_core_model(c),(pangu_slice){0},&encoded)==PANGU_OK);
    pangu_core_destroy(snapshot);
    pangu_slice b=pangu_core_message_at(encoded,0)->content[0].data;
    yyjson_doc *doc=yyjson_read(b.data,b.len,0); CHECK(doc);
    yyjson_val *context=yyjson_obj_get(yyjson_doc_get_root(doc),"context");
    yyjson_val *message=yyjson_arr_get(yyjson_obj_get(context,"messages"),0);
    yyjson_val *t=yyjson_arr_get(yyjson_obj_get(message,"toolsAdded"),0);
    CHECK(yyjson_equals_str(yyjson_obj_get(yyjson_obj_get(t,"parameters"),"type"),"object"));
    yyjson_val *v=yyjson_obj_get(t,"constrainedSampling");
    CHECK(yyjson_is_obj(v));
    if (s.kind==PANGU_SAMPLING_GRAMMAR) {
        CHECK(yyjson_equals_str(yyjson_obj_get(v,"type"),"grammar"));
        yyjson_val *variants=yyjson_obj_get(v,"variants");
        yyjson_val *l=yyjson_obj_get(variants,"openai_lark"), *r=yyjson_obj_get(variants,"openai_regex");
        CHECK(s.openai_lark.len ? yyjson_equals_strn(l,s.openai_lark.data,s.openai_lark.len) : !l);
        CHECK(s.openai_regex.len ? yyjson_equals_strn(r,s.openai_regex.data,s.openai_regex.len) : !r);
    } else {
        CHECK(yyjson_equals_str(yyjson_obj_get(v,"type"),"json_schema"));
        CHECK(yyjson_equals_str(yyjson_obj_get(v,"strict"),
            s.kind==PANGU_SAMPLING_JSON_SCHEMA_REQUIRE?"require":"prefer"));
    }
    yyjson_doc_free(doc); pangu_core_destroy(encoded);
}

int main(void) {
    pangu_core *c=NULL; CHECK(pangu_core_create(NULL,&c)==PANGU_OK);
    pangu_tool tool={.name=S("lookup"),.schema_json=S("{\"type\":\"object\"}"),
        .has_constrained_sampling=1}; /* typed config overrides legacy false */
    pangu_message prompt={.role=PANGU_USER};
    pangu_loop_config config={.request=request,.tools=&tool,.tool_count=1};
    const pangu_sampling_config variants[]={
        {.kind=PANGU_SAMPLING_JSON_SCHEMA_PREFER},
        {.kind=PANGU_SAMPLING_JSON_SCHEMA_REQUIRE},
        {.kind=PANGU_SAMPLING_GRAMMAR,.openai_lark=S(lark_rule)},
        {.kind=PANGU_SAMPLING_GRAMMAR,.openai_regex=S(regex_rule)},
        {.kind=PANGU_SAMPLING_GRAMMAR,.openai_lark=S(lark_rule),.openai_regex=S(regex_rule)},
        {.kind=PANGU_SAMPLING_GRAMMAR,.openai_lark=S(lark_rule),.openai_regex=S("z+")},
    };
    for (size_t i=0;i<sizeof(variants)/sizeof(variants[0]);++i) {
        tool.sampling=variants[i];
        size_t n=pangu_core_message_count(c);
        CHECK(pangu_core_run(c,&prompt,1,&config)==PANGU_OK);
        const pangu_message *delta=pangu_core_message_at(c,n);
        CHECK(delta && delta->role==PANGU_SYSTEM && delta->tools_added_count==1);
        CHECK(delta->tools_removed_count==(i!=0));
        wire(c,variants[i]);
        n=pangu_core_message_count(c);
        CHECK(pangu_core_run(c,&prompt,1,&config)==PANGU_OK);
        CHECK(pangu_core_message_count(c)==n+2);
    }
    tool.sampling=(pangu_sampling_config){.kind=PANGU_SAMPLING_GRAMMAR};
    const size_t count=pangu_core_message_count(c);
    CHECK(pangu_core_set_tools(c,&tool,1)==PANGU_INVALID);
    CHECK(pangu_core_run(c,&prompt,1,&config)==PANGU_INVALID);
    CHECK(pangu_core_message_count(c)==count);
    char regex[sizeof(regex_rule)-1];
    memcpy(regex,regex_rule,sizeof(regex));
    tool.sampling=variants[4]; tool.sampling.openai_regex=(pangu_slice){regex,sizeof(regex)};
    CHECK(pangu_core_set_tools(c,&tool,1)==PANGU_OK);
    memset(regex,'?',sizeof(regex));
    CHECK(eq(pangu_core_tool_at(c,0)->sampling.openai_regex,S(regex_rule)));
    config=(pangu_loop_config){.request=request,.ctx=&config,.prepare_request_update=prepare};
    CHECK(pangu_core_run(c,&prompt,1,&config)==PANGU_OK);
    pangu_core_destroy(c);
    return 0;
}
