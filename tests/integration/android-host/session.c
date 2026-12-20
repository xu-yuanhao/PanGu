#include <jni.h>
#include <string.h>
#include "embedded.h"

static int verify_saved(pg_session_backend backend, pangu_slice path) {
    pangu_session *session = NULL;
    pg_session_options opts = {.path=path, .backend=backend, .read_only=1};
    if (pg_session_open(&opts, &session, NULL) != PG_SESSION_OK) return __LINE__;
    const pangu_core *view = pg_session_messages(session);
    size_t n = pangu_core_message_count(view);
    const pangu_message *last = n >= 4 ? pangu_core_message_at(view, n-1) : NULL;
    int ok = last && last->role == PANGU_ASSISTANT && last->stop_reason == PANGU_STOP &&
             last->content_count == 1 && last->content[0].kind == PANGU_TEXT &&
             last->content[0].data.len == 11 && !memcmp(last->content[0].data.data, "saved reply", 11) &&
             pg_session_begin(session) == PG_SESSION_READ_ONLY;
    pg_session_destroy(session);
    return ok ? 0 : __LINE__;
}

JNIEXPORT jint JNICALL Java_org_pangu_coreacceptance_SessionCheck_check(
    JNIEnv *env, jclass type, jstring filename, jboolean sqlite, jboolean reopen) {
    (void)type;
    const char *bytes = (*env)->GetStringUTFChars(env, filename, NULL);
    if (!bytes) return __LINE__;
    pangu_slice path = {bytes, strlen(bytes)};
    pg_session_backend backend = sqlite ? PG_STORE_SQLITE : PG_STORE_JSONL;
    int result = reopen ? verify_saved(backend, path) : pg_example_embedded_check(backend, path);
    (*env)->ReleaseStringUTFChars(env, filename, bytes);
    return result;
}
