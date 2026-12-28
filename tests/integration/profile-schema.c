/* Linux microbenchmark. Compile unchanged against each installed SDK. */
#define _POSIX_C_SOURCE 200809L
#include <pangu/services/schema.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define S(text) ((pangu_slice){text, sizeof(text) - 1})
#define FILE_SCHEMA "{\"type\":\"object\",\"required\":[\"path\"]," \
  "\"properties\":{\"path\":{\"type\":\"string\",\"minLength\":1}," \
  "\"limit\":{\"type\":\"integer\",\"minimum\":1}},\"additionalProperties\":false}"

static double ms(clockid_t id) {
  struct timespec t;
  if (clock_gettime(id, &t)) exit(2);
  return 1000.0 * t.tv_sec + t.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
  if (argc != 2) return 2;
  const struct {
    const char *name;
    pangu_slice schema, args;
    pangu_status expected;
  } cases[] = {
    {"valid", S(FILE_SCHEMA), S("{\"path\":\"README.md\",\"limit\":32}"), PANGU_OK},
    {"invalid", S(FILE_SCHEMA), S("{\"limit\":-1}"), PANGU_TOOL_ERROR},
    {"pattern", S("{\"pattern\":\"^[a-z]+[0-9]{2}$\"}"), S("\"pangu42\""), PANGU_OK},
    {"recursive", S("{\"type\":\"object\",\"properties\":{\"next\":{\"$ref\":\"#\"}}}"),
      S("{\"next\":{\"next\":{\"next\":{}}}}"), PANGU_OK}
  };
  for (size_t i = 0; i < sizeof(cases)/sizeof(*cases); ++i) {
    if (strcmp(argv[1], cases[i].name)) continue;
    double start = ms(CLOCK_MONOTONIC), cpu = ms(CLOCK_PROCESS_CPUTIME_ID);
    for (unsigned j = 0; j < 10000; ++j) {
      if (pg_schema_check(cases[i].schema, cases[i].args, NULL, NULL) != cases[i].expected)
        return 1;
    }
    cpu = ms(CLOCK_PROCESS_CPUTIME_ID) - cpu;
    double wall = ms(CLOCK_MONOTONIC) - start;
    FILE *f = fopen("/proc/self/status","r");
    if (!f) return 2;
    char line[256];
    unsigned long peak = 0;
    while (fgets(line,sizeof(line),f) && sscanf(line,"VmHWM: %lu",&peak)!=1) {}
    fclose(f);
    if (!peak) return 2;
    printf("{\"wall_ms\":%.6f,\"cpu_ms\":%.6f,\"peak_rss_kib\":%lu}\n", wall,cpu,peak);
    return 0;
  }
  return 2;
}
