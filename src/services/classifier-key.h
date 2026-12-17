#ifndef PG_CLASSIFIER_KEY_H
#define PG_CLASSIFIER_KEY_H
#include <pangu/services/resources.h>
/* Private companion. NULL outputs query subscription status without
 * refreshing or copying secrets. PG_CLOSED excludes subscription auth. */
#define PG_CLASSIFIER_KEY "pangu.credentials.classifier"
typedef struct {
  const pg_credentials_service *base;
  pg_status (*openai)(void *,char **,size_t *);
} pg_classifier_key;
#endif
