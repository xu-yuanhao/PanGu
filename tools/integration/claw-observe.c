/* Avoid accounting the Python controller's resident pages at fork. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long long now(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts)) _exit(125);
  return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* Feed one prompt after the preceding complete answer. BusyBox polling
 * would otherwise spawn hundreds of grep processes inside the guest. */
static int drive(int input, int output, int interactive) {
  char buffer[16384], expected[1025];
  size_t used = 0;
  for (int i = 0; i < 64; ++i) {
    if (interactive && dprintf(input, "History turn %03d\n", i) < 0) return 1;
    for (int j = 0; j < 16; j++) {
      int n = snprintf(expected + 64*j, 65, "r%03d-%02d-%056d", i, j, 0);
      if (n != 64) return 1;
      memset(expected + 64*j + 8, 'x', 56);
    }
    char *match;
    while (!(match = memmem(buffer, used, expected, 1024))) {
      if (used == sizeof buffer) {
        memmove(buffer, buffer + used - 1023, 1023);
        used = 1023;
      }
      ssize_t n = read(output, buffer + used, sizeof buffer - used);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return 1;
      used += (size_t)n;
    }
    size_t consumed = (size_t)(match - buffer) + 1024;
    memmove(buffer, buffer + consumed, used - consumed);
    used -= consumed;
  }
  close(input);
  ssize_t n;
  do {
    n = read(output, buffer, sizeof buffer);
  } while (n > 0 || (n < 0 && errno == EINTR));
  return n < 0;
}

int main(int argc, char **argv) {
  if (argc < 2) return 125;
  int interactive = !strcmp(argv[1], "--interactive-history");
  int history = interactive || !strcmp(argv[1], "--batch-history");
  int in[2], out[2];
  if (history) {
    if (argc < 3 || pipe(in) || pipe(out)) return 125;
    ++argv;
  }
  long long start = now();
  pid_t pid = fork();
  if (pid < 0) return 125;
  if (pid == 0) {
    if (history) {
      close(in[1]);
      close(out[0]);
      if (dup2(in[0], 0) < 0 || dup2(out[1], 1) < 0 || dup2(1, 2) < 0)
        _exit(125);
      close(in[0]);
      close(out[1]);
    }
    execv(argv[1], argv + 1);
    _exit(126);
  }
  if (history) {
    close(in[0]);
    close(out[1]);
    if (drive(in[1], out[0], interactive)) return 125;
    close(out[0]);
  }
  struct rusage usage;
  int status;
  while (wait4(pid, &status, 0, &usage) < 0)
    if (errno != EINTR) return 125;
  long long end = now();
  if (!WIFEXITED(status)) return 125;
#ifdef PANGU_GUEST_ACCOUNTING
  printf("\nCLAW_CPU %lld %lld %ld %ld\n",
         usage.ru_utime.tv_sec*1000000LL+usage.ru_utime.tv_usec,
         usage.ru_stime.tv_sec*1000000LL+usage.ru_stime.tv_usec,
         usage.ru_minflt,usage.ru_majflt);
#endif
  printf("\nCLAW_OBSERVER %lld %lld %ld\n", start, end, usage.ru_maxrss);
  return WEXITSTATUS(status);
}
