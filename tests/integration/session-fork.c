/* Linux static profile SDK. Link with --wrap=malloc,calloc,realloc. */
#define _POSIX_C_SOURCE 200809L
#include <pangu/agent/tree.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); abort(); } } while (0)
extern uint64_t pangu_profile_payload_bytes(void);
extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);
static size_t attempt, fail;
static int reject(void) { return fail && ++attempt == fail; }
void *__wrap_malloc(size_t n) { return reject() ? NULL : __real_malloc(n); }
void *__wrap_calloc(size_t n, size_t bytes) { return reject() ? NULL : __real_calloc(n, bytes); }
void *__wrap_realloc(void *p, size_t n) { return reject() ? NULL : __real_realloc(p, n); }

static uint64_t now(void) {
    struct timespec ts;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void notified(void *ctx, pangu_session *s, const pg_session_event *e) {
    if (e->kind == PG_SESSION_COMMITTED) {
        CHECK(pg_session_entry_count(s) == 161);
        ++*(size_t *)ctx;
    }
}

static void exercise(int queued, int inject) {
    pg_session_options options = {.backend=PG_STORE_MEMORY, .create=1};
    pangu_session *s = NULL;
    CHECK(pg_session_open(&options, &s, NULL) == PG_SESSION_OK);
    static const char data[1024] = "immutable";
    pangu_content block = {.kind=PANGU_TEXT, .data={data,sizeof(data)}};
    pangu_message msg = {.role=PANGU_USER, .content=&block, .content_count=1};
    for (int pass=0; pass<2; ++pass) {
        if (pass) CHECK(pg_session_switch(s,64) == PG_SESSION_OK);
        CHECK(pg_session_begin(s) == PG_SESSION_OK);
        for (int i=0; i<(pass ? 32 : 128); ++i)
            CHECK(pg_session_append(s,&msg) == PG_SESSION_OK);
        CHECK(pg_session_commit(s) == PG_SESSION_OK);
    }
    if (queued) {
        CHECK(pg_session_enqueue(s,PANGU_STEERING,&msg) == PG_SESSION_OK);
        CHECK(pg_session_enqueue(s,PANGU_FOLLOW_UP,&msg) == PG_SESSION_OK);
    }
    const uint64_t seq = pg_session_sequence(s);
    size_t notifications=0;
    uint64_t id=0;
    CHECK(pg_session_subscribe(s,notified,&notifications,&id) == PG_SESSION_OK);
    for (size_t n=1; ; ++n) {
        CHECK(n<2048);
        attempt=0;
        fail=inject ? n : 0;
        uint64_t start=now(), payload=pangu_profile_payload_bytes();
        pg_session_status z=pg_session_begin(s);
        uint64_t copied=pangu_profile_payload_bytes()-payload;
        int draft=z==PG_SESSION_OK;
        if (draft) z=pg_session_append(s,&msg);
        uint64_t commit=now();
        if (z==PG_SESSION_OK) z=pg_session_commit(s);
        uint64_t end=now();
        fail=0;
        if (z==PG_SESSION_OK) {
            CHECK(notifications==1 && pg_session_sequence(s)==seq+1);
            printf("%d %zu %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
                   queued,n-1,copied,commit-start,end-commit);
            if (inject) CHECK(copied <= (queued ? 4096u : 0u));
            break;
        }
        CHECK(inject && z==PG_SESSION_NOMEM);
        CHECK(!notifications && pg_session_sequence(s)==seq);
        CHECK(pg_session_entry_count(s)==160 && pg_session_leaf(s)==160);
        CHECK(pangu_core_message_count(pg_session_messages(s))==96);
        CHECK(pg_session_queue_count(s,PANGU_STEERING)==(size_t)queued);
        CHECK(pg_session_queue_count(s,PANGU_FOLLOW_UP)==(size_t)queued);
        if (draft) CHECK(pg_session_rollback(s)==PG_SESSION_OK);
    }
    CHECK(pg_session_switch(s,128)==PG_SESSION_OK);
    CHECK(pangu_core_message_count(pg_session_messages(s))==128);
    pg_session_destroy(s);
}

int main(int argc, char **argv) {
    (void)argv;
    exercise(0,argc>1);
    exercise(1,argc>1);
    return 0;
}
