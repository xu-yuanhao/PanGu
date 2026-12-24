#!/bin/bash
set -eu
cd "$(dirname "$0")/../../.."
b=build/p2m/mcu
src=$PWD/examples/core/mps2
flags="-mcpu=cortex-m4 -mthumb -Os -ffunction-sections -fdata-sections -fno-builtin"
cmake -S . -B "$b" -DCMAKE_SYSTEM_NAME=Generic -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
  -DCMAKE_C_COMPILER=arm-none-eabi-gcc -DCMAKE_C_FLAGS="$flags" -DBUILD_TESTING=OFF \
  -DPANGU_CORE_CLOCK_SOURCE="$src/clock.c"
cmake --build "$b" --target pangu_core -j4
cmake --install "$b" --component Core --prefix "$PWD/$b/sdk"
arm-none-eabi-gcc $flags -std=c17 -DPANGU_MPS2 -I"$b/sdk/include" -I"$src" \
  "$src/board.c" examples/core/esp32/probe.c "$b/sdk/lib/libpangu_core.a" \
  -nostartfiles --specs=nano.specs --specs=nosys.specs -T"$src/memory.ld" \
  -Wl,--gc-sections,-Map="$b/firmware.map" -lm -o "$b/firmware.elf"
arm-none-eabi-size "$b/firmware.elf"
arm-none-eabi-objcopy -O binary "$b/firmware.elf" "$b/firmware.bin"
wc -c "$b/firmware.bin"
