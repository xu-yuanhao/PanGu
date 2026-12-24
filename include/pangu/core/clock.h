#ifndef PANGU_CORE_CLOCK_H
#define PANGU_CORE_CLOCK_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Supply both symbols via PANGU_CORE_CLOCK_SOURCE at build time.
 * Synchronous, no ownership transfer. Called on any invoking thread for the
 * SDK lifetime. Must be thread-safe, nonblocking and independent of cancellation.
 * Return Unix epoch milliseconds and monotonic nanoseconds respectively,
 * or zero when unavailable. loop.monotonic_ns overrides duration timing. */
int64_t pangu_core_wallclock_ms(void);
uint64_t pangu_core_monotonic_ns(void);
#ifdef __cplusplus
}
#endif
#endif
