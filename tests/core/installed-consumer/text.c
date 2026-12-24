#include <pangu/core/state.h>
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "text consumer line %d\n", __LINE__); return 1; } } while (0)
static pangu_status request(void *ctx, pangu_core *owner, const pangu_core *input,
                            pangu_model_sink sink, void *target) {
    (void)input;
    int *runs = ctx;
    if (++*runs == 1) {
        pangu_core_cancel(owner);
        return PANGU_CANCELLED;
    }
    pangu_content block = {.kind=PANGU_TEXT, .data={"yes",1}};
    pangu_message reply = {.role=PANGU_ASSISTANT, .content=&block,
                            .content_count=1, .stop_reason=PANGU_PENDING};
    pangu_status z = sink(target,&reply,0);
    if (z != PANGU_OK) return z;
    block.data.len=3;
    reply.stop_reason=PANGU_STOP;
    return sink(target,&reply,1);
}
int main(void) {
    int runs=0;
    pangu_core *c=NULL;
    pangu_content block={.kind=PANGU_TEXT, .data={"hello",5}};
    pangu_message prompt={.role=PANGU_USER,.content=&block,.content_count=1};
    pangu_loop_config cfg={.ctx=&runs,.request=request};
    CHECK(pangu_core_create(NULL,&c)==PANGU_OK);
#ifdef PANGU_CORE_TEXT_ONLY
    pangu_tool tool={.name={"unsupported",11}};
    CHECK(pangu_core_set_tools(c,&tool,1)==PANGU_INVALID);
    pangu_core *out=c;
    CHECK(pangu_core_prepare_payload(c,(pangu_slice){"{}",2},&out)==PANGU_INVALID && !out);
#endif
    CHECK(pangu_core_run(c,&prompt,1,&cfg)==PANGU_CANCELLED);
    CHECK(pangu_core_enqueue(c,PANGU_FOLLOW_UP,&prompt)==PANGU_OK);
    CHECK(pangu_core_run(c,&prompt,1,&cfg)==PANGU_OK);
    CHECK(runs==3 && !pangu_core_queue_count(c,PANGU_FOLLOW_UP));
    CHECK(pangu_core_reset(c)==PANGU_OK && !pangu_core_message_count(c));
    pangu_core_destroy(c);
    return 0;
}
