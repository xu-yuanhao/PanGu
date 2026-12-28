#ifndef PANGU_SERVICES_CURL_LAZY_H
#define PANGU_SERVICES_CURL_LAZY_H

#include <curl/curl.h>

#ifdef PG_LAZY_CURL
typedef unsigned long (*pg_crc32_fn)(unsigned long, const unsigned char *, size_t);
pg_crc32_fn pg_curl_crc32(void);
#ifndef PG_LAZY_CURL_IMPLEMENTATION
void pg_lazy_curl_easy_cleanup(CURL *curl);
char *pg_lazy_curl_easy_escape(CURL *handle, const char *string, int length);
CURLcode pg_lazy_curl_easy_getinfo(CURL *curl, CURLINFO info, ...);
CURLHcode pg_lazy_curl_easy_header(CURL *easy, const char *name, size_t index,
    unsigned int origin, int request, struct curl_header **hout);
CURL *pg_lazy_curl_easy_init(void);
CURLcode pg_lazy_curl_easy_perform(CURL *curl);
void pg_lazy_curl_easy_reset(CURL *curl);
CURLcode pg_lazy_curl_easy_setopt(CURL *curl, CURLoption option, ...);
char *pg_lazy_curl_easy_unescape(CURL *handle, const char *string, int length,
    int *outlength);
void pg_lazy_curl_free(void *p);
time_t pg_lazy_curl_getdate(const char *p, const time_t *unused);
CURLcode pg_lazy_curl_global_init(long flags);
void pg_lazy_curl_global_cleanup(void);
CURLMcode pg_lazy_curl_multi_add_handle(CURLM *multi_handle, CURL *curl_handle);
CURLMcode pg_lazy_curl_multi_cleanup(CURLM *multi_handle);
CURLMsg *pg_lazy_curl_multi_info_read(CURLM *multi_handle, int *msgs_in_queue);
CURLM *pg_lazy_curl_multi_init(void);
CURLMcode pg_lazy_curl_multi_perform(CURLM *multi_handle, int *running_handles);
CURLMcode pg_lazy_curl_multi_poll(CURLM *multi_handle,
    struct curl_waitfd extra_fds[], unsigned int extra_nfds, int timeout_ms,
    int *ret);
CURLMcode pg_lazy_curl_multi_remove_handle(CURLM *multi_handle,
    CURL *curl_handle);
struct curl_slist *pg_lazy_curl_slist_append(struct curl_slist *list,
    const char *string);
void pg_lazy_curl_slist_free_all(struct curl_slist *list);
int pg_lazy_curl_strequal(const char *s1, const char *s2);
int pg_lazy_curl_strnequal(const char *s1, const char *s2, size_t n);
CURLU *pg_lazy_curl_url(void);
void pg_lazy_curl_url_cleanup(CURLU *handle);
CURLUcode pg_lazy_curl_url_get(CURLU *handle, CURLUPart what, char **part,
    unsigned int flags);
CURLUcode pg_lazy_curl_url_set(CURLU *handle, CURLUPart what, const char *part,
    unsigned int flags);
curl_version_info_data *pg_lazy_curl_version_info(CURLversion version);
CURLcode pg_lazy_curl_ws_recv(CURL *curl, void *buffer, size_t buflen,
    size_t *recv, const struct curl_ws_frame **metap);
CURLcode pg_lazy_curl_ws_send(CURL *curl, const void *buffer, size_t buflen,
    size_t *sent, curl_off_t fragsize, unsigned int flags);

#undef curl_easy_getinfo
#undef curl_easy_setopt
#define curl_easy_cleanup pg_lazy_curl_easy_cleanup
#define curl_easy_escape pg_lazy_curl_easy_escape
#define curl_easy_getinfo pg_lazy_curl_easy_getinfo
#define curl_easy_header pg_lazy_curl_easy_header
#define curl_easy_init pg_lazy_curl_easy_init
#define curl_easy_perform pg_lazy_curl_easy_perform
#define curl_easy_reset pg_lazy_curl_easy_reset
#define curl_easy_setopt pg_lazy_curl_easy_setopt
#define curl_easy_unescape pg_lazy_curl_easy_unescape
#define curl_free pg_lazy_curl_free
#define curl_getdate pg_lazy_curl_getdate
#define curl_global_init pg_lazy_curl_global_init
#define curl_global_cleanup pg_lazy_curl_global_cleanup
#define curl_multi_add_handle pg_lazy_curl_multi_add_handle
#define curl_multi_cleanup pg_lazy_curl_multi_cleanup
#define curl_multi_info_read pg_lazy_curl_multi_info_read
#define curl_multi_init pg_lazy_curl_multi_init
#define curl_multi_perform pg_lazy_curl_multi_perform
#define curl_multi_poll pg_lazy_curl_multi_poll
#define curl_multi_remove_handle pg_lazy_curl_multi_remove_handle
#define curl_slist_append pg_lazy_curl_slist_append
#define curl_slist_free_all pg_lazy_curl_slist_free_all
#define curl_strequal pg_lazy_curl_strequal
#define curl_strnequal pg_lazy_curl_strnequal
#define curl_url pg_lazy_curl_url
#define curl_url_cleanup pg_lazy_curl_url_cleanup
#define curl_url_get pg_lazy_curl_url_get
#define curl_url_set pg_lazy_curl_url_set
#define curl_version_info pg_lazy_curl_version_info
#define curl_ws_recv pg_lazy_curl_ws_recv
#define curl_ws_send pg_lazy_curl_ws_send
#endif
#endif

#endif
