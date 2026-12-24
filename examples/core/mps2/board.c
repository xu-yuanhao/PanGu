#include "board.h"
#include <pangu/core/clock.h>
#include <stddef.h>
#include <stdio.h>
#include <malloc.h>
extern unsigned _data[], _edata[], _load[], _bss[], _end[], _limit[], _top[];
void probe(void);
void reset(void);
__attribute__((section(".vectors"))) const uintptr_t vectors[] = {
    (uintptr_t)_top, (uintptr_t)reset
};
static uintptr_t brk, high;
void *_sbrk(ptrdiff_t n) {
    uintptr_t old = brk;
    if (old+n < (uintptr_t)_end || old+n > (uintptr_t)_limit) return (void*)-1;
    brk += n;
    if (brk > high) high = brk;
    return (void*)old;
}
unsigned board_free(void) {
    return (uintptr_t)_limit - brk + mallinfo().fordblks;
}
unsigned board_stack_unused(void) {
    volatile unsigned *p = _limit;
    while (p < _top && *p == 0xa55a5aa5) ++p;
    return (uintptr_t)p - (uintptr_t)_limit;
}
int board_integrity(void) { return board_stack_unused() > 0 && high <= (uintptr_t)_limit; }
int64_t board_us(void) { return pangu_core_monotonic_ns()/1000; }
static volatile unsigned *const uart = (void*)0x40004000;
void send_line(const char *s) {
    do {
        while (uart[1]&1) {}
        uart[0] = *s ? *s : '\n';
    } while (*s++);
}
void board_report(void) {
    char line[64];
    snprintf(line,sizeof line,"MEM heap_reserved=%u stack_unused=%u",
             (unsigned)(high-(uintptr_t)_end),board_stack_unused());
    send_line(line);
}
int receive_line(char *s,size_t cap,unsigned ms) {
    int64_t end = board_us()+1000LL*ms;
    while (cap>1) {
        while (!(uart[1]&2)) if (board_us() >= end) return 0;
        char c = uart[0];
        if (c=='\n') { *s=0; return 1; }
        if (c!='\r') { *s++=c; cap--; }
    }
    return 0;
}
static void run(void) {
    brk=high=(uintptr_t)_end;
    uart[4]=217;
    uart[2]=3;
    probe();
    for (;;) {}
}
void reset(void) {
    unsigned *src=_load;
    for (unsigned *p=_data;p<_edata;) *p++=*src++;
    for (unsigned *p=_bss;p<_end;) *p++=0;
    uintptr_t sp;
    __asm__ volatile("mov %0, sp":"=r"(sp));
    for (volatile unsigned *p=_limit;(uintptr_t)p<sp;) *p++=0xa55a5aa5;
    run();
}
