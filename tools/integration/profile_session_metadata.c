/* Linux installed static SDK probe. Compile with -I<prefix>/include and
 * -L<prefix>/lib -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc
 * -lpangu_agent -lpangu_core -luv -lutf8proc -lsqlite3 -lm.
 * Counts requested bytes during pg_session_begin only, not peak live memory.
 * Realloc contributes its full requested size. No injected failures. */
#include <pangu/agent/tree.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)
static size_t calls, bytes;
static int measuring;
extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);

static void record(size_t n) {
    if (measuring) {
        ++calls;
        bytes += n;
    }
}
void *__wrap_malloc(size_t n) { record(n); return __real_malloc(n); }
void *__wrap_calloc(size_t n, size_t k) { record(n*k); return __real_calloc(n,k); }
void *__wrap_realloc(void *p, size_t n) { record(n); return __real_realloc(p,n); }

int main(int argc, char **argv) {
    int with_documents=argc==2 && !strcmp(argv[1],"--documents");
    CHECK(argc==1 || with_documents);
    enum { entries=4096, stride=64 };
    pg_session_options options={.backend=PG_STORE_MEMORY,.create=1};
    pangu_session *s=NULL;
    CHECK(pg_session_open(&options,&s,NULL)==PG_SESSION_OK);
    static const char body[1024]="immutable";
    pangu_content part={.kind=PANGU_TEXT,.data={body,sizeof body}};
    pangu_message msg={.role=PANGU_USER,.content=&part,.content_count=1};
    CHECK(pg_session_begin(s)==PG_SESSION_OK);
    char documents[4097];
    memset(documents,'x',sizeof documents);
    memcpy(documents,"{\"d\":\"",6);
    memcpy(documents+sizeof documents-3,"\"}",3);
    for (int i=0;i<entries;++i) {
        CHECK(pg_session_append(s,&msg)==PG_SESSION_OK);
        if (with_documents && (i+1)%stride==0) {
            documents[6]=(char)('a'+(i/stride)%26);
            CHECK(pg_session_set_documents(s,(pangu_slice){documents,sizeof documents-1})==PG_SESSION_OK);
        }
    }
    CHECK(pg_session_commit(s)==PG_SESSION_OK);
    /* Publish one subsequent draft before both cases. Otherwise the first
     * begin after bulk import also builds the first retained groups. */
    CHECK(pg_session_set_label(s,1,(pangu_slice){"x",1})==PG_SESSION_OK);
    CHECK(pg_session_set_label(s,1,(pangu_slice){0})==PG_SESSION_OK);
    char label[4096];
    memset(label,'x',sizeof label);
    for (int labelled=0;labelled<=1;++labelled) {
        if (labelled) {
            for (int i=stride;i<=entries;i+=stride) {
                label[0]=(char)('!'+i/stride-1);
                CHECK(pg_session_set_label(s,i,(pangu_slice){label,sizeof label})==PG_SESSION_OK);
            }
        }
        uint64_t seq=pg_session_sequence(s);
        for (int trial=0;trial<3;++trial) {
            calls=bytes=0;
            measuring=1;
            pg_session_status z=pg_session_begin(s);
            measuring=0;
            CHECK(z==PG_SESSION_OK);
            CHECK(pg_session_rollback(s)==PG_SESSION_OK);
            CHECK(pg_session_sequence(s)==seq && pg_session_entry_count(s)==entries);
            CHECK(pangu_core_message_count(pg_session_messages(s))==entries);
            if (with_documents) {
                pangu_slice current=pg_session_documents(s);
                CHECK(current.len==sizeof documents-1 && !memcmp(current.data,documents,current.len));
            }
            for (int i=stride;i<=entries;i+=stride) {
                pangu_slice value=pg_session_label(s,i);
                label[0]=(char)('!'+i/stride-1);
                CHECK(value.len==(labelled ? sizeof label : 0));
                if (labelled) CHECK(!memcmp(value.data,label,sizeof label));
            }
            printf("%d %zu %zu\n",labelled,calls,bytes);
        }
    }
    pg_session_destroy(s);
    return 0;
}
