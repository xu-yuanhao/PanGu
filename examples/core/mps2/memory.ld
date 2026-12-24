ENTRY(reset)
MEMORY {
 ROM (rx) : ORIGIN = 0, LENGTH = 1M
 RAM (rwx) : ORIGIN = 0x20000000, LENGTH = 256K
}
SECTIONS {
 .text : { KEEP(*(.vectors)) *(.text*) *(.rodata*) } >ROM
 .ARM.exidx : { *(.ARM.exidx*) } >ROM
 .data : { _data = .; *(.data*) . = ALIGN(8); _edata = .; } >RAM AT>ROM
 _load = LOADADDR(.data);
 .bss (NOLOAD) : { _bss = .; *(.bss*) *(COMMON) . = ALIGN(8); _end = .; } >RAM
 _top = ORIGIN(RAM) + LENGTH(RAM);
 _limit = _top - 24K;
 ASSERT(_end < _limit, "RAM exhausted")
}
