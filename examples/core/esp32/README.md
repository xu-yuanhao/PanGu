# ESP32 上的 PanGu Core

本例面向 ESP32-D0WD-V3、4 MB Flash、ESP-IDF 5.4、FreeRTOS 和 USB 串口。无需 SD 卡、PSRAM 或 Wi-Fi。板端编译仓库 Core、yyjson、板载时钟适配与测试宿主。电脑通过 115200 串口扮演模型适配器，真实请求的凭据只在电脑端使用。

从仓库根目录运行，需要 Python、PlatformIO、pyserial 和 requests。首次使用请选择空的独立构建目录，串口按实际设备替换。上传会覆盖板上固件。

```sh
python examples/core/esp32/stage.py build/esp32
python -m platformio run -d build/esp32
python -m platformio run -d build/esp32 -t upload --upload-port COM3
python examples/core/esp32/host.py COM3
python examples/agent/with-private.py .private/deepseek.env -- python examples/core/esp32/host.py COM3 --real
```

修改源码后重新执行 stage.py。分区表保留两个 1280 KiB 应用槽，以及原有的 NVS、OTA 数据、SPIFFS 和崩溃转储区。映射文件位于构建目录的 .pio/build/esp32dev/firmware.map。断言失败会停止探针任务，按 EN 复位后可重试。

ESP-IDF 配置阶段会探测交叉工具链自带的 C++ 编译器。PlatformIO 的空白语言探测组件不参与固件编译或链接。应用和引导程序使用 C 和汇编，QEMU 测试会检查两份链接映射，拒绝 C++ 对象和运行库。

Linux 安装 Espressif 版 QEMU 后，可用同一串口测试程序检查固件。把 `qemu-system-xtensa` 加入 PATH，然后运行以下命令。虚拟板使用临时 4 MiB Flash，复用 PlatformIO 产物和 UART0 协议。虚拟串口耗时只适合比较同环境下的固件，不代表实板速度。

```sh
python3 examples/core/esp32/qemu.py build/esp32/.pio/build/esp32dev
```

TEST 先注入工具错误、协议断连、150 ms 超时、取消、分配失败。每次复位同一实例并检查 follow-up 入队、执行和排空。随后运行 1000 次独立的创建、输入、工具调用、读取内部堆、回复、复位与销毁。REAL 单独执行一次真实模型往返，要求模型选择 free_heap 并准确返回工具读数。

固件上限 1310720 字节，Core 分配器请求的同时存活字节上限 98304，每次销毁后必须归零。任务栈 24576 字节，stack_unused 是历史最小剩余字节。heap_start 和 heap_end 取自内部 8 位可寻址堆，elapsed_ms 包含串口或网络等待。协议断连只模拟上游报错。测试未覆盖拔线断电、持续增长的单会话、裸机或完整 Agent 产品。
