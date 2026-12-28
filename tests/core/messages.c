#include <pangu/core/core.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) abort(); } while (0)
typedef struct { size_t calls, fail, live; } memory;
static void *alloc(void *ctx, size_t n) {
    memory *m = ctx;
    if (++m->calls == m->fail) return NULL;
    void *p = malloc(n); if (p) ++m->live; return p;
}
static void dealloc(void *ctx, void *p) { if (p) { --((memory *)ctx)->live; free(p); } }
static pangu_status check_view(void *ctx, const pangu_core *view) {
    const pangu_message *system = pangu_core_message_at(view, 0);
    CHECK(pangu_core_message_count(view) == 2 && system->role == PANGU_SYSTEM);
    CHECK(system->content_count == 1 && system->content[0].kind == PANGU_TEXT);
    CHECK(system->content[0].data.len == 3);
    CHECK(!memcmp(system->content[0].data.data, "x\0y", 3));
    CHECK(pangu_core_message_at(view, 1) == ctx);
    return PANGU_CANCELLED;
}

static void prompt_view(void) {
    memory mem = {0};
    pangu_core_config cfg = {.allocator = {&mem, alloc, dealloc}};
    pangu_core *source = NULL;
    CHECK(pangu_core_create(&cfg, &source) == PANGU_OK);
    pangu_message system = {.role=PANGU_SYSTEM}, user = {.role=PANGU_USER};
    CHECK(pangu_core_append(source, &system) == PANGU_OK);
    CHECK(pangu_core_append(source, &user) == PANGU_OK);
    CHECK(pangu_core_append(source, &system) == PANGU_OK);
    const pangu_message *saved = pangu_core_message_at(source, 1);
    size_t live = mem.live;
    pangu_slice prompt = {"x\0y", 3};
    mem.fail = mem.calls + 1;
    CHECK(pangu_core_with_system_prompt(source, prompt, check_view, NULL) == PANGU_NOMEM);
    CHECK(pangu_core_with_system_prompt(source, (pangu_slice){NULL,1}, check_view, NULL) == PANGU_INVALID);
    CHECK(pangu_core_with_system_prompt(source, prompt, check_view, (void *)saved) == PANGU_CANCELLED);
    CHECK(mem.live == live && pangu_core_message_count(source) == 3);
    CHECK(saved == pangu_core_message_at(source, 1));
    pangu_core_destroy(source);
    CHECK(!mem.live);
}

int main(void) {
    prompt_view();
    for (size_t fail = 1; fail <= 5; ++fail) {
        memory mem = {.fail = fail};
        pangu_core_config cfg = {.allocator = {&mem, alloc, dealloc}};
        pangu_core *c = NULL;
        pangu_status s = pangu_core_create(&cfg, &c);
        if (s == PANGU_OK) {
            char bytes[] = {'a', 0, 'b'};
            pangu_content block = {.kind = PANGU_TEXT, .data = {bytes, sizeof(bytes)}};
            pangu_message msg = {.role = PANGU_ASSISTANT, .content = &block, .content_count = 1,
                .response_model={bytes,sizeof(bytes)},.response_id={bytes,sizeof(bytes)},
                .raw_stop_reason={bytes,sizeof(bytes)},.diagnostics_json={bytes,sizeof(bytes)},
                .deferred_json={bytes,sizeof(bytes)},.nested_calls_json={bytes,sizeof(bytes)},.has_end_turn=1};
            s = pangu_core_append(c, &msg);
            if (s == PANGU_OK) {
                bytes[0] = 'z';
                const pangu_message *saved = pangu_core_message_at(c, 0);
                CHECK(saved->content[0].data.len == 3);
                CHECK(memcmp(saved->content[0].data.data, "a\0b", 3) == 0);
                CHECK(saved->response_model.len==3 && !memcmp(saved->response_model.data,"a\0b",3));
                CHECK(saved->response_id.len==3 && !memcmp(saved->response_id.data,"a\0b",3));
                CHECK(saved->raw_stop_reason.len==3 && !memcmp(saved->raw_stop_reason.data,"a\0b",3));
                CHECK(saved->diagnostics_json.len==3 && !memcmp(saved->diagnostics_json.data,"a\0b",3));
                CHECK(saved->deferred_json.len==3 && !memcmp(saved->deferred_json.data,"a\0b",3));
                CHECK(saved->nested_calls_json.len==3 && !memcmp(saved->nested_calls_json.data,"a\0b",3));
                CHECK(saved->has_end_turn && !saved->end_turn);
                for (int i = 0; i < 100; ++i) {
                    size_t old = pangu_core_message_count(c);
                    s = pangu_core_append(c, &msg);
                    CHECK(s == PANGU_OK || s == PANGU_NOMEM);
                    CHECK(pangu_core_message_count(c) == old + (s == PANGU_OK));
                }
                CHECK(saved == pangu_core_message_at(c, 0));
            } else CHECK(pangu_core_message_count(c) == 0);
            CHECK(pangu_core_reset(c) == PANGU_OK);
            CHECK(!pangu_core_message_at(c, 0));
            msg.content_count = SIZE_MAX;
            CHECK(pangu_core_append(c, &msg) == PANGU_INVALID);
        } else CHECK(s == PANGU_NOMEM && !c);
        pangu_core_destroy(c);
        CHECK(mem.live == 0);
    }
    pangu_core *core=NULL; CHECK(pangu_core_create(NULL,&core)==PANGU_OK);
    for (int field=0;field<6;++field) {
        pangu_message invalid={.role=PANGU_ASSISTANT};
        if (field==0) invalid.response_model=(pangu_slice){NULL,1};
        if (field==1) invalid.response_id=(pangu_slice){NULL,1};
        if (field==2) invalid.raw_stop_reason=(pangu_slice){NULL,1};
        if (field==3) invalid.diagnostics_json=(pangu_slice){NULL,1};
        if (field==4) invalid.deferred_json=(pangu_slice){NULL,1};
        if (field==5) invalid.nested_calls_json=(pangu_slice){NULL,1};
        CHECK(pangu_core_append(core,&invalid)==PANGU_INVALID);
        CHECK(pangu_core_message_count(core)==0);
    }
    pangu_content body = {.kind=PANGU_TEXT, .data={"snapshot",8}};
    pangu_message user = {.role=PANGU_USER, .content=&body, .content_count=1};
    CHECK(pangu_core_append(core,&user)==PANGU_OK);
    pangu_core *left=NULL,*right=NULL;
    CHECK(pangu_core_fork_messages(core,&left)==PANGU_OK);
    CHECK(pangu_core_fork_messages(left,&right)==PANGU_OK);
    CHECK(pangu_core_message_at(core,0)!=pangu_core_message_at(left,0));
    CHECK(pangu_core_message_at(left,0)==pangu_core_message_at(right,0));
    CHECK(pangu_core_append(right,&user)==PANGU_OK);
    CHECK(pangu_core_message_count(left)==1);
    pangu_message alt={.role=PANGU_ASSISTANT};
    CHECK(pangu_core_append(left,&alt)==PANGU_OK);
    CHECK(pangu_core_message_at(left,1)->role==PANGU_ASSISTANT);
    CHECK(pangu_core_message_at(right,1)->role==PANGU_USER);
    CHECK(pangu_core_clear(left)==PANGU_OK);
    pangu_core_destroy(left);
    pangu_core_destroy(core);
    CHECK(!memcmp(pangu_core_message_at(right,0)->content[0].data.data,"snapshot",8));
    for (int i=0;i<130;++i) CHECK(pangu_core_append(right,&user)==PANGU_OK);
    pangu_core *branch=NULL;
    CHECK(pangu_core_fork_messages(right,&left)==PANGU_OK);
    CHECK(pangu_core_fork_messages(left,&branch)==PANGU_OK);
    pangu_core_destroy(left);
    pangu_core_destroy(right);
    CHECK(!memcmp(pangu_core_message_at(branch,127)->content[0].data.data,"snapshot",8));
    CHECK(pangu_core_clear(branch)==PANGU_OK);
    CHECK(pangu_core_append(branch,&user)==PANGU_OK);
    pangu_core_destroy(branch);
    return 0;
}
