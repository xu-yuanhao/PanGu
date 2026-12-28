/* Avoid accounting the Python controller's resident pages at fork. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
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

#ifdef PANGU_GUEST_RSS_STATUS
enum rss_group {
  RSS_ANON, RSS_HEAP, RSS_STACK, RSS_EXECUTABLE, RSS_LIBC, RSS_CURL,
  RSS_CRYPTO, RSS_SSL, RSS_ZSTD, RSS_SQLITE, RSS_GIT2, RSS_OTHER_FILE,
  RSS_SHMEM, RSS_GROUPS
};
static struct {
  long total, group[RSS_GROUPS];
  unsigned exe_offset;
} rss_peak;
static struct {
  long rss, pss;
} tree_peak;
static pid_t read_ppid(pid_t pid) {
  char proc[64], line[256];
  snprintf(proc, sizeof proc, "/proc/%d/status", pid);
  FILE *f = fopen(proc, "r");
  if (!f) return 0;
  pid_t parent = 0;
  while (fgets(line, sizeof line, f)) {
    if (!strncmp(line, "PPid:", 5)) {
      parent = atol(line + 5);
      break;
    }
  }
  fclose(f);
  return parent;
}
static int in_process_tree(pid_t root, pid_t pid) {
  for (int depth = 0; depth < 32; ++depth) {
    if (pid == root) return 1;
    if (pid <= 1) return 0;
    pid = read_ppid(pid);
  }
  return 0;
}
static void sample_tree(pid_t root) {
  static unsigned tick;
  if ((tick++ & 15) != 0) return;
  DIR *dir = opendir("/proc");
  if (!dir) return;
  long rss = 0, pss = 0, count = 0;
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    char *end;
    long number = strtol(entry->d_name, &end, 10);
    if (end == entry->d_name || *end || number <= 0 || number > 0x7fffffff) continue;
    if (!in_process_tree(root, (pid_t)number)) continue;
    char proc[64], line[256];
    snprintf(proc, sizeof proc, "/proc/%ld/smaps_rollup", number);
    FILE *f = fopen(proc, "r");
    if (!f) continue;
    long one_rss = 0, one_pss = 0;
    while (fgets(line, sizeof line, f)) {
      if (!strncmp(line, "Rss:", 4)) one_rss = atol(line + 4);
      else if (!strncmp(line, "Pss:", 4)) one_pss = atol(line + 4);
    }
    fclose(f);
    rss += one_rss;
    pss += one_pss;
    ++count;
  }
  closedir(dir);
  if (count && rss > tree_peak.rss) {
    tree_peak.rss = rss;
    tree_peak.pss = pss;
  }
}
static int rss_header(const char *line, char *path, size_t size) {
  char *end;
  (void)strtoul(line, &end, 16);
  if (end == line || *end != '-') return 0;
  int count = sscanf(line, "%*s %*s %*s %*s %*s %255[^\n]", path);
  if (count != 1) {
    if (size) *path = 0;
    return 1;
  }
  return 2;
}
static enum rss_group rss_classify(const char *path) {
  if (!*path) return RSS_ANON;
  if (!strcmp(path, "[heap]")) return RSS_HEAP;
  if (!strcmp(path, "[stack]")) return RSS_STACK;
  if (strstr(path, "/usr/bin/")) return RSS_EXECUTABLE;
  if (strstr(path, "/dev/shm/") || strstr(path, "memfd:")) return RSS_SHMEM;
  if (strstr(path, "libcurl")) return RSS_CURL;
  if (strstr(path, "libcrypto")) return RSS_CRYPTO;
  if (strstr(path, "libssl")) return RSS_SSL;
  if (strstr(path, "libzstd")) return RSS_ZSTD;
  if (strstr(path, "libsqlite")) return RSS_SQLITE;
  if (strstr(path, "libgit2")) return RSS_GIT2;
  if (strstr(path, "libc.so") || strstr(path, "libc.musl")) return RSS_LIBC;
  return RSS_OTHER_FILE;
}
static void sample_rss(pid_t pid) {
  char proc[64], line[512], path[256];
  long group[RSS_GROUPS] = {0}, total = 0;
  enum rss_group current = RSS_ANON;
  unsigned exe_offset = 0;
  int have_exe = 0;
  snprintf(proc, sizeof proc, "/proc/%d/smaps", pid);
  FILE *f = fopen(proc, "r");
  if (!f) return;
  while (fgets(line, sizeof line, f)) {
    int header = rss_header(line, path, sizeof path);
    if (header) {
      current = rss_classify(header == 2 ? path : "");
      /* Only the offset in the guest kernel's 64 KiB fault-around window. */
      if (current == RSS_EXECUTABLE && !have_exe) {
        exe_offset = (unsigned)(strtoul(line, NULL, 16) & 65535UL);
        have_exe = 1;
      }
      continue;
    }
    if (!strncmp(line, "Rss:", 4)) {
      long size = atol(line + 4);
      group[current] += size;
      total += size;
    }
  }
  fclose(f);
  if (total > rss_peak.total) {
    rss_peak.total = total;
    rss_peak.exe_offset = exe_offset;
    memcpy(rss_peak.group, group, sizeof group);
  }
  sample_tree(pid);
}
#else
static void sample_rss(pid_t pid) { (void)pid; }
#endif

/* Feed one prompt after the preceding complete answer. BusyBox polling
 * would otherwise spawn hundreds of grep processes inside the guest. */
static int drive(int input, int output, int interactive, pid_t pid) {
  char buffer[16384], expected[1025];
  size_t used = 0;
  for (int i = 0; i < 64; ++i) {
    if (interactive && dprintf(input, "History turn %03d\n", i) < 0) return 1;
    sample_rss(pid);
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
      sample_rss(pid);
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
    if (drive(in[1], out[0], interactive, pid)) return 125;
    close(out[0]);
  }
  struct rusage usage;
  int status;
#ifdef PANGU_GUEST_RSS_STATUS
  for (;;) {
    pid_t done;
    sample_rss(pid);
    done = wait4(pid, &status, WNOHANG, &usage);
    if (done == pid) break;
    if (done < 0 && errno != EINTR) return 125;
    usleep(1000);
  }
#else
  while (wait4(pid, &status, 0, &usage) < 0)
    if (errno != EINTR) return 125;
#endif
  long long end = now();
  if (!WIFEXITED(status)) return 125;
#ifdef PANGU_GUEST_ACCOUNTING
  printf("\nCLAW_CPU %lld %lld %ld %ld\n",
         usage.ru_utime.tv_sec*1000000LL+usage.ru_utime.tv_usec,
         usage.ru_stime.tv_sec*1000000LL+usage.ru_stime.tv_usec,
         usage.ru_minflt,usage.ru_majflt);
#endif
#ifdef PANGU_GUEST_RSS_STATUS
  long file = 0;
  for (int i = RSS_EXECUTABLE; i < RSS_SHMEM; ++i) file += rss_peak.group[i];
  printf("\nCLAW_RSS_STATUS %ld %ld %ld %ld %ld %ld",
         rss_peak.total, rss_peak.group[RSS_ANON] + rss_peak.group[RSS_HEAP] +
         rss_peak.group[RSS_STACK], file, rss_peak.group[RSS_SHMEM],
         tree_peak.rss, tree_peak.pss);
  for (int i = 0; i < RSS_GROUPS; ++i) printf(" %ld", rss_peak.group[i]);
  printf(" %u", rss_peak.exe_offset);
  printf("\n");
#endif
  printf("\nCLAW_OBSERVER %lld %lld %ld\n", start, end, usage.ru_maxrss);
  return WEXITSTATUS(status);
}
