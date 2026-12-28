#include "../../examples/agent/embedded.h"
#include "slices.h"
#include <assert.h>
#include <pangu/agent/session.h>
#include <stdio.h>
#ifdef __linux__
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <stdlib.h>
#include <string.h>
#define S(x) ((pangu_slice){x, sizeof(x) - 1})
static pangu_message message(const char *text, pangu_content *c) {
  *c = (pangu_content){.kind = PANGU_TEXT, .data = {text, strlen(text)}};
  return (pangu_message){.role = PANGU_USER, .content = c, .content_count = 1};
}
static int commits, live, closed;
static void observe(void *ctx, pangu_session *s, const pg_session_event *e) {
  (void)ctx;
  if (e->kind == PG_SESSION_COMMITTED) {
    commits++;
    assert(pg_session_sequence(s) == e->sequence);
    assert(pg_session_begin(s) == PG_SESSION_BUSY);
  }
  if (e->kind == PG_SESSION_LIVE) {
    live++;
    if (e->live->kind == PANGU_MESSAGE_END)
      assert(pangu_core_message_count(pg_session_messages(s)) >= 1);
  }
  if (e->kind == PG_SESSION_CLOSED)
    closed++;
}
static pangu_status model(void *ctx, pangu_core *core, pangu_model_sink sink,
                          void *data) {
  (void)ctx;
  assert(pangu_core_message_count(core) > 0);
  pangu_content c = {.kind = PANGU_TEXT, .data = S("saved reply")};
  pangu_message m = {.role = PANGU_ASSISTANT,
                     .content = &c,
                     .content_count = 1,
                     .stop_reason = PANGU_STOP};
  return sink(data, &m, 1);
}
static void storage(pg_session_backend backend) {
  const char *path =
      backend == PG_STORE_JSONL ? "agent-test.jsonl" : "agent-test.sqlite";
  remove(path);
  pg_session_options o = {{path, strlen(path)}, backend, 0, 0};
  pg_session_diagnostic d;
  pangu_session *s = NULL;
  assert(pg_session_open(&o, &s, &d) == PG_SESSION_NOT_FOUND);
  assert(!s);
  FILE *f = fopen(path, "rb");
  assert(!f);
  o.create = 1;
  assert(pg_session_open(&o, &s, &d) == PG_SESSION_OK);
  uint64_t id;
  commits = live = closed = 0;
  assert(pg_session_subscribe(s, observe, NULL, &id) == PG_SESSION_OK);
  pangu_content c;
  pangu_message m = message("你好\n世界", &c);
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_append(s, &m) == PG_SESSION_OK);
  assert(pg_session_set_documents(
             s, S("{\"title\":\"会话\",\"nested\":[1,true]}")) ==
         PG_SESSION_OK);
  assert(pangu_core_message_count(pg_session_messages(s)) == 0);
  assert(commits == 0);
  assert(pg_session_commit(s) == PG_SESSION_OK);
  assert(commits == 1);
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_append(s, &m) == PG_SESSION_OK);
  pg_session_cancel(s);
  assert(pg_session_commit(s) == PG_SESSION_INVALID);
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_append(s, &m) == PG_SESSION_OK);
  assert(pg_session_close(s) == PG_SESSION_OK);
  assert(closed == 1);
  pg_session_destroy(s);
  o.create = 0;
  o.read_only = 1;
  assert(pg_session_open(&o, &s, &d) == PG_SESSION_OK);
  assert(pg_session_sequence(s) == 1);
  assert(pangu_core_message_count(pg_session_messages(s)) == 1);
  const pangu_message *r = pangu_core_message_at(pg_session_messages(s), 0);
  assert(r->content[0].data.len == c.data.len);
  assert(!memcmp(r->content[0].data.data, c.data.data, c.data.len));
  assert(slice_contains(pg_session_documents(s), "title"));
  assert(pg_session_begin(s) == PG_SESSION_READ_ONLY);
  pg_session_destroy(s);
  o.read_only = 0;
  assert(pg_session_open(&o, &s, &d) == PG_SESSION_OK);
  assert(pg_session_subscribe(s, observe, NULL, &id) == PG_SESSION_OK);
  pangu_loop_config cfg = {.model = model};
  assert(pg_session_run(s, &m, 1, &cfg) == PG_SESSION_OK);
  assert(pangu_core_message_count(pg_session_messages(s)) == 3);
  assert(live > 0);
  pg_session_destroy(s);
  assert(pg_session_open(&o, &s, &d) == PG_SESSION_OK);
  assert(pangu_core_message_count(pg_session_messages(s)) == 3);
  assert(pg_session_sequence(s) == 3);
  pg_session_destroy(s);
  if (backend == PG_STORE_JSONL) {
    char side[1024];
    snprintf(side,sizeof(side),"%s.journal",path);
    f = fopen(side, "ab");
    assert(f);
    fputs("{truncated", f);
    fclose(f);
    assert(pg_session_open(&o, &s, &d) == PG_SESSION_OK);
    assert(pg_session_sequence(s) == 3);
    pg_session_destroy(s);
    f = fopen(side, "r+b");
    assert(f && !fseek(f,40,SEEK_SET) && fputc('!',f)!=EOF && !fclose(f));
    memset(&d,0,sizeof(d));
    assert(pg_session_open(&o, &s, &d) == PG_SESSION_CORRUPT);
    assert(!s && d.line == 1);
  }
  remove(path);
  if (backend == PG_STORE_JSONL) {
    char side[1024];
    snprintf(side,sizeof(side),"%s.journal",path);
    remove(side);
  }
}
static void embedded(pg_session_backend backend) {
  const char *file = backend == PG_STORE_JSONL ? "host.jsonl" : "host.sqlite";
  pangu_slice path = {file, strlen(file)};
  int failure = pg_example_embedded_check(backend, path);
  if (failure) fprintf(stderr, "embedded.c line %d failed\n", failure);
  assert(!failure);
  assert(pg_example_embedded_check(backend, path) != 0);
  pg_session_options o = {path, backend, 0, 1};
  pangu_session *saved = NULL;
  assert(!pg_session_open(&o, &saved, NULL));
  assert(pangu_core_message_count(pg_session_messages(saved)) >= 4);
  pg_session_destroy(saved);
  assert(!remove(file));
}
typedef struct {
  pangu_session *session;
  pg_document_watch *watch;
  int calls;
} watch_fixture;

static void write_docs(pangu_session *s, pangu_slice value) {
  assert(pg_session_begin(s) == PG_SESSION_OK);
  assert(pg_session_set_documents(s, value) == PG_SESSION_OK);
  assert(pg_session_commit(s) == PG_SESSION_OK);
}

static pg_session_status on_document(void *ctx, uint64_t seq, pangu_slice value) {
  watch_fixture *f = ctx;
  assert(pg_document_watch_poll(f->watch, NULL) == PG_SESSION_BUSY);
  if (++f->calls == 1) {
    assert(seq == 3 && value.len == 1 && value.data[0] == '2');
    write_docs(f->session, S("{\"x\":3}"));
    write_docs(f->session, S("{\"x\":null}"));
    assert(value.data[0] == '2');
  } else if (f->calls == 2) {
    assert(seq == 5 && value.len == 4 && !memcmp(value.data, "null", 4));
    write_docs(f->session, S("{}"));
    write_docs(f->session, S("{\"x\":4}"));
  } else {
    assert(f->calls == 3 && seq == 6 && !value.data && !value.len);
  }
  return PG_SESSION_OK;
}

static pg_session_status failed_watch(void *ctx, uint64_t seq, pangu_slice value) {
  (void)ctx;
  (void)seq;
  assert(value.len);
  return PG_SESSION_IO;
}

static pg_session_status release_watch(void *ctx, uint64_t seq, pangu_slice value) {
  (void)seq;
  pg_document_watch_destroy(ctx);
  assert(value.len == 1 && value.data[0] == '4');
  return PG_SESSION_OK;
}

static void watch_documents(pg_session_backend backend) {
  const char *path = backend == PG_STORE_JSONL ? "watch.jsonl" : "watch.db";
  if (backend != PG_STORE_MEMORY) remove(path);
  pg_session_options o = {.backend = backend, .create = 1};
  if (backend != PG_STORE_MEMORY) o.path = (pangu_slice){path, strlen(path)};
  pangu_session *s = NULL;
  assert(!pg_session_open(&o, &s, NULL));
  watch_fixture f = {.session = s};
  assert(pg_session_watch_document(s, S("x"), &f.watch) == PG_SESSION_NOT_FOUND);
  assert(!f.watch && !pg_session_sequence(s));
  write_docs(s, S("{\"x\":0}"));
  assert(!pg_session_watch_document(s, S("x"), &f.watch));
  pg_document_watch *broken = NULL;
  assert(!pg_session_watch_document(s, S("x"), &broken));
  assert(!pg_document_watch_start(broken, failed_watch, NULL));
  write_docs(s, S("{\"x\":1}"));
  write_docs(s, S("{\"x\":2}"));
  uint64_t seq;
  pangu_slice initial = pg_document_watch_value(f.watch, &seq);
  assert(seq == 1 && initial.len == 1 && initial.data[0] == '0');
  assert(!pg_document_watch_start(f.watch, on_document, &f));
  assert(pg_document_watch_start(f.watch, on_document, &f) == PG_SESSION_INVALID);
  assert(!f.calls && pg_document_watch_poll(broken, NULL) == PG_SESSION_IO);
  pg_document_watch_destroy(broken);
  int delivered = 0;
  for (int i = 1; i <= 3; i++) {
    assert(!pg_document_watch_poll(f.watch, &delivered));
    assert(delivered && f.calls == i);
  }
  assert(pg_document_watch_poll(f.watch, &delivered) == PG_SESSION_NOT_FOUND && !delivered);
  pg_document_watch_destroy(f.watch);
  assert(!pg_session_watch_document(s, S("x"), &f.watch));
  assert(!pg_document_watch_start(f.watch, release_watch, f.watch));
  assert(!pg_session_begin(s));
  assert(!pg_session_set_documents(s, S("{}")));
  assert(!pg_session_rollback(s));
  assert(!pg_document_watch_poll(f.watch, &delivered) && !delivered);
  write_docs(s, S("{\"x\":4}"));
  assert(!pg_document_watch_poll(f.watch, &delivered) && delivered);
  assert(!pg_session_watch_document(s, S("x"), &f.watch));
  write_docs(s, S("{}"));
  pg_session_destroy(s);
  assert(pg_document_watch_poll(f.watch, NULL) == PG_SESSION_CANCELLED);
  pg_document_watch_stop(f.watch);
  pg_document_watch_destroy(f.watch);
  if (backend != PG_STORE_MEMORY) assert(!remove(path));
}

static void document_draft(pg_session_backend backend) {
  const char *path="document-draft.test";
  remove(path);
  pg_session_options o={.backend=backend,.create=1,.path={path,strlen(path)}};
  pangu_session *s=NULL;
  assert(pg_session_open(&o,&s,NULL)==PG_SESSION_OK);
  pangu_content part;
  pangu_message m=message("tail",&part);
  write_docs(s,S("{\"key\":\"initial\"}"));
  for (int commit=0;commit<2;++commit) {
    assert(pg_session_begin(s)==PG_SESSION_OK);
    assert(pg_session_set_documents(s,S("{\"key\":1}"))==PG_SESSION_OK);
    assert(pg_session_append(s,&m)==PG_SESSION_OK);
    assert(pg_session_set_documents(s,S("{\"key\":2}"))==PG_SESSION_OK);
    assert(pg_session_set_documents(s,S("{\"key\":3}"))==PG_SESSION_OK);
    assert(slice_contains(pg_session_documents(s),"initial"));
    if (!commit) {
      assert(pg_session_rollback(s)==PG_SESSION_OK);
      assert(pg_session_sequence(s)==1 && !pangu_core_message_count(pg_session_messages(s)));
    } else assert(pg_session_commit(s)==PG_SESSION_OK);
  }
  assert(pg_session_begin(s)==PG_SESSION_OK);
  assert(pg_session_append(s,&m)==PG_SESSION_OK);
  assert(pg_session_commit(s)==PG_SESSION_OK);
  pg_session_destroy(s);
  o.create=0;
  assert(pg_session_open(&o,&s,NULL)==PG_SESSION_OK);
  assert(pg_session_sequence(s)==3 && pangu_core_message_count(pg_session_messages(s))==2);
  assert(slice_contains(pg_session_documents(s),"\"key\":3"));
  pg_session_destroy(s);
  assert(!remove(path));
}

static void journal_sidecar(char *out, size_t capacity, const char *path) {
  size_t n = strlen(path);
  assert(n + 9 < capacity);
  memcpy(out, path, n);
  memcpy(out + n, ".journal", 9);
}
static void remove_journal_pair(const char *path) {
  char side[1024];
  remove(path);
  journal_sidecar(side, sizeof(side), path);
  remove(side);
}
static void assert_same_file(const char *a, const char *b) {
  FILE *fa=fopen(a,"rb"), *fb=fopen(b,"rb");
  assert(fa && fb);
  int ch;
  do {
    ch=fgetc(fa);
    assert(ch==fgetc(fb));
  } while (ch!=EOF);
  assert(feof(fa) && feof(fb));
  fclose(fa);
  fclose(fb);
}
/* Compare the public provider with a copied table across failures and reopen. */
static void journal_bytes(size_t size) {
  static char large[131074];
  assert(size<sizeof large);
  memset(large,'x',size);
  large[size]=0;
  pg_storage_service reference = *pg_storage_builtin(PG_STORE_JSONL);
  const char *paths[] = {"journal-direct.jsonl", "journal-copied.jsonl"};
  for (int k=0;k<2;k++) {
    remove_journal_pair(paths[k]);
    pg_session_options o = {{paths[k],strlen(paths[k])},PG_STORE_JSONL,1,0};
    pangu_session *s = NULL;
    for (int j=0;j<2;j++) {
      assert(pg_session_open_with_storage(&o,k ? &reference : pg_storage_builtin(PG_STORE_JSONL),
                                          NULL,&s,NULL)==PG_SESSION_OK);
      assert(pg_session_sequence(s)==(uint64_t)(j*12));
      for (int i=0;i<12;i++) {
        pangu_content c;
        pangu_message m=message((i==1 || (size==4096 && i%2==0)) ? large : i%2 ? "line\n\"nodes\":[]" : "会话",&c);
        assert(pg_session_begin(s)==PG_SESSION_OK);
        assert(pg_session_append(s,&m)==PG_SESSION_OK);
        assert(pg_session_set_documents(s,i%3 ? S("{}") : S("{\"nodes\":[1]}"))==PG_SESSION_OK);
        int moved=0;
#ifdef __linux__
        if (!k && (i==0 || i==7)) {
          /* The fixed manifest descriptor is independent of its directory
           * name during a commit; no replacement rename is needed. */
          assert(!rename(paths[0],"journal-held.jsonl"));
          assert(!mkdir(paths[0],0700));
          moved=1;
        }
#endif
        assert(pg_session_commit(s)==PG_SESSION_OK);
#ifdef __linux__
        if (moved) {
          assert(!rmdir(paths[0]));
          assert(!rename("journal-held.jsonl",paths[0]));
        }
#else
        (void)moved;
#endif
      }
      pg_session_destroy(s);
      o.create=0;
    }
    assert(pg_session_open(&o,&s,NULL)==PG_SESSION_OK);
    assert(pg_session_sequence(s)==24);
#ifdef __linux__
    FILE *held=fopen(paths[k],"rb");
    assert(held && !fseek(held,0,SEEK_END));
    long held_size=ftell(held);
    assert(held_size==256);
    char side[1024];
    journal_sidecar(side,sizeof(side),paths[k]);
    FILE *held_data=fopen(side,"rb");
    assert(held_data && !fseek(held_data,0,SEEK_END));
    long committed_end=ftell(held_data);
    assert(committed_end>0 && !(committed_end%512));
    unsigned long long committed=(unsigned long long)committed_end;
    char *prefix=malloc((size_t)committed), *again=malloc((size_t)committed);
    assert(prefix && again);
    assert(!fseek(held_data,0,SEEK_SET));
    assert(fread(prefix,1,(size_t)committed,held_data)==(size_t)committed);
#endif
    /* Alternate same-leaf replacement and reuse without any message changes. */
    for (int n=0;n<4;n++) {
      assert(pg_session_begin(s)==PG_SESSION_OK);
      if (!(n%2)) {
        assert(pg_session_set_documents(s,S("{\"staged\":true}"))==PG_SESSION_OK);
        assert(pg_session_set_documents(s,n ? S("{}") : S("{\"a\":2}"))==PG_SESSION_OK);
      }
      assert(pg_session_commit(s)==PG_SESSION_OK);
    }
#ifdef __linux__
    assert(!fseek(held,0,SEEK_END) && ftell(held)==held_size);
    assert(!fseek(held_data,0,SEEK_SET));
    assert(fread(again,1,(size_t)committed,held_data)==(size_t)committed);
    assert(!memcmp(prefix,again,(size_t)committed));
    free(prefix);
    free(again);
    assert(!fclose(held));
    assert(!fclose(held_data));
#endif
    pg_session_destroy(s);
    assert(pg_session_open(&o,&s,NULL)==PG_SESSION_OK);
    assert(pg_session_sequence(s)==28);
    pg_session_destroy(s);
  }
  assert_same_file(paths[0],paths[1]);
  char side0[1024],side1[1024];
  journal_sidecar(side0,sizeof(side0),paths[0]);
  journal_sidecar(side1,sizeof(side1),paths[1]);
  assert_same_file(side0,side1);
  /* Replay through the normal read-only consumer. A torn uncommitted tail is
   * outside the manifest commit boundary and must be ignored; corruption inside
   * a committed frame is detected by its length/checksum/commit marker. */
  pg_session_options opts={{paths[0],strlen(paths[0])},PG_STORE_JSONL,0,1};
  pangu_session *reopened=NULL;
  pg_session_diagnostic diag={0};
  assert(pg_session_open(&opts,&reopened,&diag)==PG_SESSION_OK);
  assert(pg_session_sequence(reopened)==28);
  pg_session_destroy(reopened);
  FILE *torn=fopen(side0,"ab");
  assert(torn && fputs("{",torn)>=0 && !fclose(torn));
  assert(pg_session_open(&opts,&reopened,&diag)==PG_SESSION_OK);
  assert(pg_session_sequence(reopened)==28);
  pg_session_destroy(reopened);
  FILE *damaged=fopen(side0,"r+b");
  assert(damaged && !fseek(damaged,40,SEEK_SET));
  int original=fgetc(damaged);
  assert(original!=EOF && !fseek(damaged,40,SEEK_SET));
  assert(fputc(original^1,damaged)!=EOF && !fclose(damaged));
  memset(&diag,0,sizeof(diag));
  assert(pg_session_open(&opts,&reopened,&diag)==PG_SESSION_CORRUPT);
  assert(!reopened && diag.line==1);
  damaged=fopen(side0,"r+b");
  assert(damaged && !fseek(damaged,40,SEEK_SET));
  assert(fputc(original,damaged)!=EOF && !fclose(damaged));
  memset(&diag,0,sizeof(diag));
  assert(pg_session_open(&opts,&reopened,&diag)==PG_SESSION_OK);
  pg_session_destroy(reopened);
  remove_journal_pair(paths[0]);
  remove_journal_pair(paths[1]);
}
static void large_journal_recovery(void) {
  static char payload[530001];
  memset(payload,'x',sizeof(payload)-1);
  const char *path="large-log.jsonl";
  remove_journal_pair(path);
  pg_session_options o={S("large-log.jsonl"),PG_STORE_JSONL,1,0};
  pangu_session *s=NULL;
  assert(pg_session_open(&o,&s,NULL)==PG_SESSION_OK);
  o.create=0;
  for (int i=0;i<6;i++) {
    pangu_content c;
    pangu_message m=message(i==0 || i==2 || i==3 ? payload : "tail",&c);
    assert(pg_session_begin(s)==PG_SESSION_OK);
    assert(pg_session_append(s,&m)==PG_SESSION_OK);
    if (!i) assert(pg_session_set_documents(s,S("{\"kept\":true}"))==PG_SESSION_OK);
    int moved=0;
#ifdef __linux__
    if (i==1) {
      assert(!rename(path,"large-held.jsonl") && !mkdir(path,0700));
      moved=1;
    }
#endif
    assert(pg_session_commit(s)==PG_SESSION_OK);
#ifdef __linux__
    if (moved) assert(!rmdir(path) && !rename("large-held.jsonl",path));
#else
    (void)moved;
#endif
    pg_session_destroy(s);
    char side[1024];
    journal_sidecar(side,sizeof(side),path);
    FILE *file=fopen(side,"rb");
    assert(file);
    int ch, lines=0;
    while ((ch=fgetc(file))!=EOF) if (ch=='\n') lines++;
    assert(!ferror(file) && !fclose(file) && lines==3*(i+2));
    assert(pg_session_open(&o,&s,NULL)==PG_SESSION_OK);
    assert(pg_session_sequence(s)==(uint64_t)i+1);
    assert(pangu_core_message_count(pg_session_messages(s))==(size_t)i+1);
    assert(slice_contains(pg_session_documents(s),"kept"));
    assert(pangu_core_message_at(pg_session_messages(s),0)->content[0].data.len==sizeof(payload)-1);
  }
  pg_session_destroy(s);
  char side[1024];
  journal_sidecar(side,sizeof(side),path);
  FILE *f=fopen(side,"ab");
  assert(f && fputs("{torn",f)>=0 && !fclose(f));
  pg_session_diagnostic diag={0};
  assert(pg_session_open(&o,&s,&diag)==PG_SESSION_OK && s);
  assert(pg_session_sequence(s)==6);
  pg_session_destroy(s);
  /* A leading space parses to the same length but violates the wire format. */
  f=fopen(side,"r+b");
  assert(f && !fseek(f,6,SEEK_SET) && fgetc(f)=='0');
  assert(!fseek(f,6,SEEK_SET) && fputc(' ',f)!=EOF && !fclose(f));
  assert(pg_session_open(&o,&s,&diag)==PG_SESSION_CORRUPT && !s && diag.line==1);
  f=fopen(side,"r+b");
  assert(f && !fseek(f,6,SEEK_SET) && fputc('0',f)!=EOF && !fclose(f));
  f=fopen(side,"r+b");
  assert(f && !fseek(f,40,SEEK_SET));
  assert(fputc('!',f)!=EOF && !fclose(f));
  memset(&diag,0,sizeof(diag));
  assert(pg_session_open(&o,&s,&diag)==PG_SESSION_CORRUPT && !s && diag.line==1);
  remove_journal_pair(path);
}

static void manifest_slots(long damaged_byte) {
  const char *path="slots.jsonl";
  remove_journal_pair(path);
  pg_session_options o={S("slots.jsonl"),PG_STORE_JSONL,1,0};
  pangu_session *s=NULL;
  assert(pg_session_open(&o,&s,NULL)==PG_SESSION_OK);
  o.create=0;
  for (int i=0;i<2;i++) {
    pangu_content c;
    pangu_message m=message(i?"second":"first",&c);
    assert(pg_session_begin(s)==PG_SESSION_OK);
    assert(pg_session_append(s,&m)==PG_SESSION_OK);
    assert(pg_session_commit(s)==PG_SESSION_OK);
  }
  pg_session_destroy(s);

  char saved[256];
  FILE *f=fopen(path,"rb");
  assert(f && fread(saved,1,sizeof saved,f)==sizeof saved && !fclose(f));
  /* Sequence three lives in the odd slot. A torn or corrupted newest slot
   * falls back to sequence two, leaving its complete but unadopted frame
   * outside the commit boundary. */
  f=fopen(path,"r+b");
  assert(f && !fseek(f,128,SEEK_SET) && fputc('!',f)!=EOF && !fclose(f));
  o.read_only=1;
  assert(pg_session_open(&o,&s,NULL)==PG_SESSION_OK);
  assert(pg_session_sequence(s)==1);
  pg_session_destroy(s);
  f=fopen(path,"r+b");
  assert(f && !fseek(f,0,SEEK_SET) && fputc('!',f)!=EOF && !fclose(f));
  assert(pg_session_open(&o,&s,NULL)==PG_SESSION_CORRUPT && !s);
  f=fopen(path,"wb");
  assert(f && fwrite(saved,1,sizeof saved,f)==sizeof saved && !fclose(f));
  /* A replacement must repair the whole invalid slot, including padding
   * outside the ordinary 40-byte publication write. */
  f=fopen(path,"r+b");
  assert(f && !fseek(f,damaged_byte,SEEK_SET) && fputc('!',f)!=EOF && !fclose(f));
  o.read_only=0;
  assert(pg_session_open(&o,&s,NULL)==PG_SESSION_OK);
  assert(pg_session_sequence(s)==1);
  pg_session_destroy(s);
  assert(pg_session_open(&o,&s,NULL)==PG_SESSION_OK);
  assert(pg_session_sequence(s)==1);
  pangu_content c;
  pangu_message m=message("replacement",&c);
  assert(pg_session_begin(s)==PG_SESSION_OK);
  assert(pg_session_append(s,&m)==PG_SESSION_OK);
  assert(pg_session_commit(s)==PG_SESSION_OK);
  pg_session_destroy(s);
  o.read_only=1;
  assert(pg_session_open(&o,&s,NULL)==PG_SESSION_OK);
  assert(pg_session_sequence(s)==2);
  pg_session_destroy(s);
  remove_journal_pair(path);
}

int main(void) {
  manifest_slots(128);
  manifest_slots(255);
  large_journal_recovery();
  journal_bytes(4096);
  /* Non-page-aligned records spanning both sides of the writeback split. */
  journal_bytes(131073);
  document_draft(PG_STORE_JSONL);
  if (pg_storage_builtin(PG_STORE_SQLITE)) document_draft(PG_STORE_SQLITE);
  watch_documents(PG_STORE_MEMORY);
  watch_documents(PG_STORE_JSONL);
  if (pg_storage_builtin(PG_STORE_SQLITE)) watch_documents(PG_STORE_SQLITE);
  embedded(PG_STORE_JSONL);
  if (pg_storage_builtin(PG_STORE_SQLITE)) embedded(PG_STORE_SQLITE);
  storage(PG_STORE_JSONL);
  if (pg_storage_builtin(PG_STORE_SQLITE)) storage(PG_STORE_SQLITE);
  puts("agent storage/core: incremental journal; "
       "save/reopen/readonly/rollback/corruption/live/tool cancellation/recovery passed");
  return 0;
}
