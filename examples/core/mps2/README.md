# Cortex-M4 裸机 SDK 消费者

在 Linux 安装 arm-none-eabi GCC、newlib、CMake、QEMU system-arm、Python 3 和 pyserial。真模型另需 requests。仓库根目录运行

```sh
bash examples/core/mps2/build.sh
python3 -B examples/core/mps2/run.py
python3 -B examples/agent/with-private.py .private/deepseek.env -- python3 -B examples/core/mps2/run.py --real
```

构建只使用 Core 目标，板级时钟在构建 SDK 时由 PANGU_CORE_CLOCK_SOURCE 选择。固件使用安装后头文件和归档。build/p2m/mcu 下保留 firmware.map、firmware.bin 和 firmware.elf。只对本地编译的可信固件开启半主机调用。时钟使用 QEMU SYS_TIME 与 SYS_CLOCK，串口使用 CMSDK UART0。实板须替换时钟与启动适配。

链接脚本限制程序区 1 MiB、RAM 256 KiB，栈预留 24 KiB。QEMU 的实际映射更大，未模拟 Flash 擦写或硬件越界保护。堆由 _sbrk 限制到栈底，heap_reserved 是分配器向系统申请的最高水位，peak 是 Core 同时存活的请求字节数，上限 96 KiB。stack_unused 是填充扫描结果，不能保证覆盖未写入的栈空间。静态 RAM 取 data 与 bss 之和，程序镜像按原始二进制字节计。

三次独立启动各执行 1000 次建库、请求、读堆工具、回传、核对最终回复和销毁。每批另测工具失败、协议断连、超时、取消、分配失败及同实例队列恢复。每轮 Core 分配归零，每批可用堆首尾一致。真模型单独执行一次，凭据仅由宿主代理读取。各次数据见[设备记录](../../../docs/measurements/p2-boards.json)。