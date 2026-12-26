/* Real kernel write-failure injection for framed JSONL journals. */
#ifndef PANGU_TEST_JOURNAL_FAULT_H
#define PANGU_TEST_JOURNAL_FAULT_H

#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__)
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#endif

typedef struct {
#if defined(__linux__)
  struct rlimit saved;
#endif
  int active;
} journal_fault;

static void journal_fault_sidecar(char *out, size_t capacity, const char *path) {
  size_t n = strlen(path);
  assert(n + 9 < capacity);
  memcpy(out, path, n);
  memcpy(out + n, ".journal", 9);
}

static void journal_fault_enable(const char *path, journal_fault *fault) {
#if defined(__linux__)
  char side[1024];
  journal_fault_sidecar(side, sizeof(side), path);
  struct stat st;
  assert(!stat(side, &st) && st.st_size > 0);
  assert(!getrlimit(RLIMIT_FSIZE, &fault->saved));
  struct rlimit limit = fault->saved;
  limit.rlim_cur = (rlim_t)st.st_size;
  assert(signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
  assert(!setrlimit(RLIMIT_FSIZE, &limit));
  fault->active = 1;
#else
  (void)path;
  (void)fault;
  assert(!"journal fault injection requires Linux");
#endif
}

static void journal_fault_disable(journal_fault *fault) {
#if defined(__linux__)
  if (fault->active) assert(!setrlimit(RLIMIT_FSIZE, &fault->saved));
#endif
  fault->active = 0;
}

#endif
