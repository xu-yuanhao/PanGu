/* PanGu ESP32 RTOS consumer. No Wi-Fi, filesystem or external RAM required. */
#include <pangu/core/state.h>
#include <pangu/core/clock.h>
#ifdef PANGU_MPS2
#include "board.h"
#else
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sys/time.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define S(x) ((pangu_slice){x,sizeof(x)-1})
#define CHECK(x) do { if (!(x)) { char err[64]; snprintf(err,sizeof err,"FAIL line=%d round=%d",__LINE__,round_no); send_line(err); return; } } while(0)
extern int receive_line(char *,size_t,unsigned);
extern void send_line(const char *);
#ifndef PANGU_MPS2
static unsigned board_free(void) { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT); }
static unsigned board_stack_unused(void) { return uxTaskGetStackHighWaterMark(NULL); }
static int board_integrity(void) { return heap_caps_check_integrity_all(true); }
static int64_t board_us(void) { return esp_timer_get_time(); }
uint64_t pangu_core_monotonic_ns(void) { return (uint64_t)esp_timer_get_time()*1000; }
int64_t pangu_core_wallclock_ms(void) {
    struct timeval t;
    gettimeofday(&t,NULL);
    return (int64_t)t.tv_sec*1000+t.tv_usec/1000;
}
#endif
static int round_no, fail_alloc, calls, effects;
static size_t live, peak;
static void *take(void *ctx,size_t n) {
    (void)ctx;
    if (fail_alloc || n>98304-live) return NULL;
    size_t *p=malloc(sizeof(max_align_t)+n);
    if (!p) return NULL;
    *p=n;
    live+=n;
    if (live>peak) peak=live;
    return (char*)p+sizeof(max_align_t);
}
static void drop(void *ctx,void *ptr) {
    (void)ctx;
    if (!ptr) return;
    size_t *p=(size_t*)((char*)ptr-sizeof(max_align_t));
    live-=*p;
    free(p);
}
static pangu_status validate(void *ctx,pangu_slice schema,pangu_slice args) {
    (void)ctx; (void)schema;
    return args.len==2 && !memcmp(args.data,"{}",2) ? PANGU_OK:PANGU_INVALID;
}
static pangu_status execute(void *ctx,pangu_core *owner,const pangu_content *call,
                            pangu_tool_sink sink,void *out) {
    (void)ctx; (void)owner; (void)call;
    effects++;
    if (round_no==-5) return PANGU_TOOL_ERROR;
    char bytes[20];
    int len=snprintf(bytes,sizeof bytes,"%u",(unsigned)board_free());
    pangu_content b={.kind=PANGU_TEXT,.data={bytes,(size_t)len}};
    pangu_message m={.role=PANGU_TOOL_RESULT,.content=&b,.content_count=1};
    return sink(out,&m,1);
}
static pangu_status model(void *ctx,pangu_core *owner,const pangu_core *in,
                          pangu_model_sink sink,void *out) {
    (void)ctx;
    if (ctx) {
        calls++;
        pangu_content b={.kind=PANGU_TEXT,.data=S("ok")};
        pangu_message m={.role=PANGU_ASSISTANT,.content=&b,.content_count=1,.stop_reason=PANGU_STOP};
        return sink(out,&m,1);
    }
    if (round_no==-2) { pangu_core_cancel(owner); return PANGU_CANCELLED; }
    char line[128],reply[96];
    if (!calls++) snprintf(line,sizeof line,"ASK %d",round_no);
    else {
        const pangu_message *last=pangu_core_message_at(in,pangu_core_message_count(in)-1);
        if (!last || last->role!=PANGU_TOOL_RESULT || !last->content_count) return PANGU_INVALID;
        pangu_slice b=last->content[0].data;
        if (last->is_error) strcpy(line,"RESULT error");
        else snprintf(line,sizeof line,"RESULT %.*s",(int)b.len,b.data);
    }
    send_line(line);
    if (!receive_line(reply,sizeof reply,round_no==-3?150:60000)) return PANGU_MODEL_ERROR;
    if (!strcmp(reply,"DISCONNECT")) return PANGU_MODEL_ERROR;
    pangu_content b={.kind=PANGU_TEXT,.data={reply,strlen(reply)}};
    pangu_message m={.role=PANGU_ASSISTANT,.content=&b,.content_count=1,.stop_reason=PANGU_STOP};
    if (!strcmp(reply,"CALL") && calls==1) {
        b=(pangu_content){.kind=PANGU_TOOL_CALL,.id=S("read"),.name=S("free_heap"),.data=S("{}")};
        m.stop_reason=PANGU_TOOL_USE;
    }
    return sink(out,&m,1);
}
void probe(void) {
    char line[128];
    const pangu_core_config cfg={.allocator={NULL,take,drop}};
    pangu_tool tool={.name=S("free_heap"),.schema_json=S("{\"type\":\"object\"}"),.validate=validate,.execute=execute};
    pangu_loop_config loop={.request=model,.tools=&tool,.tool_count=1};
    pangu_content b={.kind=PANGU_TEXT,.data=S("Read free heap bytes")};
    pangu_message m={.role=PANGU_USER,.content=&b,.content_count=1};
    for (;;) {
        send_line("READY");
        if (!receive_line(line,sizeof line,1000)) continue;
        int real=!strcmp(line,"REAL");
        if (!real && strcmp(line,"TEST")) continue;
        peak=0;
        unsigned baseline=0;
        int64_t start=0;
        for (round_no=real?0:-5;round_no<=(real?0:1000);round_no++) {
            if (!round_no && !real) continue;
            if (real || round_no==1) { baseline=board_free(); start=board_us(); }
            pangu_core *c=NULL;
            CHECK(pangu_core_create(&cfg,&c)==PANGU_OK);
            calls=effects=0;
            fail_alloc=round_no==-1;
            pangu_status z=pangu_core_run(c,&m,1,&loop);
            fail_alloc=0;
            if (round_no==-1) CHECK(z==PANGU_NOMEM);
            else if (round_no==-2) CHECK(z==PANGU_CANCELLED);
            else if (round_no==-3 || round_no==-4) CHECK(z==PANGU_MODEL_ERROR);
            else {
                CHECK(z==PANGU_OK && effects==1 && calls==2 && pangu_core_message_count(c)==5);
                CHECK(pangu_core_message_at(c,0)->role==PANGU_SYSTEM);
                CHECK(pangu_core_message_at(c,1)->role==PANGU_USER);
                CHECK(pangu_core_message_at(c,2)->role==PANGU_ASSISTANT);
                CHECK(pangu_core_message_at(c,3)->role==PANGU_TOOL_RESULT);
                const pangu_message *final=pangu_core_message_at(c,4);
                CHECK(final->role==PANGU_ASSISTANT && final->content_count==1);
                pangu_slice answer=final->content[0].data;
                snprintf(line,sizeof line,"FINAL %.*s",(int)answer.len,answer.data);
                send_line(line);
            }
#ifdef PANGU_MPS2
            if (round_no>0) CHECK(pangu_core_message_at(c,3)->timestamp_ms>0);
#endif
            CHECK(pangu_core_reset(c)==PANGU_OK);
            if (round_no==-1) CHECK(!pangu_core_message_count(c));
            else CHECK(pangu_core_message_count(c)==1 && pangu_core_message_at(c,0)->role==PANGU_SYSTEM);
            if (round_no<0) {
                pangu_loop_config retry={.request=model,.ctx=&calls};
                calls=0;
                CHECK(pangu_core_enqueue(c,PANGU_FOLLOW_UP,&m)==PANGU_OK);
                CHECK(pangu_core_run(c,&m,1,&retry)==PANGU_OK);
                CHECK(calls==2 && !pangu_core_queue_count(c,PANGU_FOLLOW_UP));
            }
            pangu_core_destroy(c);
            CHECK(!live);
            if (round_no<0) send_line("RECOVERED");
        }
        unsigned remaining=board_stack_unused();
        unsigned free_now=board_free();
        snprintf(line,sizeof line,"DONE peak=%u stack_unused=%u heap_start=%u heap_end=%u elapsed_ms=%u",
                 (unsigned)peak,remaining,baseline,free_now,(unsigned)((board_us()-start)/1000));
        CHECK(remaining>0 && board_integrity());
#ifdef PANGU_MPS2
        board_report();
#endif
        send_line(line);
    }
}
