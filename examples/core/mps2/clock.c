#include <pangu/core/clock.h>
/* QEMU semihosting SYS_CLOCK (centiseconds) and SYS_TIME (Unix seconds).
 * Each test boots afresh, well within the 32-bit clock wrap interval. */
static unsigned host(unsigned op) {
    register unsigned r0 __asm__("r0") = op;
    register unsigned r1 __asm__("r1") = 0;
    __asm__ volatile("bkpt 0xab" : "+r"(r0), "+r"(r1) :: "memory");
    return r0;
}
uint64_t pangu_core_monotonic_ns(void) { return host(16)*UINT64_C(10000000); }
int64_t pangu_core_wallclock_ms(void) { return host(17)*INT64_C(1000); }
