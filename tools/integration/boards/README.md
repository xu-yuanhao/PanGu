# PanGu 的 ARM Linux 虚拟开发板

目标 Linux 开发板不可用时，使用下方虚拟板流程。先核对架构、系统、内存和交付组合，再运行原定负载。无法模拟的外设或不匹配的目标单列为待测，比如 ARM Linux 结果不能推及 MCU 或 RTOS。

归档时保存虚拟板型号、镜像哈希、内存与交换配置、测试组合、逐次结果及未覆盖项，参见[当前 ABI 3 虚拟板记录](../../../docs/measurements/p1-qemu-linux-abi3-2026-12-25.json)和[历史记录](../../../docs/measurements/p1-qemu-linux.json)。实板可用后按相同条件复测，实板数据与虚拟板记录分别保存。

在 WSL2 的 Linux 文件系统中运行。宿主需要 QEMU system-arm 与 system-aarch64、常规 Buildroot 构建依赖、CMake、pkg-config、Python 3。已验证环境使用 Ubuntu 24.04、QEMU 8.2.2、Buildroot 2025.02.21。将对应 Buildroot 源码置于 `~/embedded/buildroot`，在 PanGu 根目录执行以下命令。

```bash
for arch in arm32 arm64; do
  bash tools/integration/boards/make.sh "$arch" &&
  bash tools/integration/boards/agent.sh "$arch" || break
done
python3 tools/integration/boards/run.py
```

首次构建使用同目录的内核配置和各架构 defconfig，已有输出目录会保留 Buildroot 配置。两套 Bootlin musl 工具链分别构建 ARMv7 hard-float 和 AArch64。第二步把精简 CLI 和 Agent 测量宿主放入各自的根文件系统。使用 BusyBox、libuv、utf8proc、SQLite 与仅供本地 HTTP 样本使用的 curl。镜像没有配置生产鉴权和 TLS。模型使用确定性回调，不要在镜像中存放凭据。

单次交互示例使用独立、持久化的可写磁盘。以 root 登录，输入 `reboot -f` 退出前先执行 `sync`。省略 `--disk` 时退出会丢弃改动。需要体验新版镜像时可使用新的磁盘文件。

```bash
python3 tools/integration/boards/run.py --arch arm32 --ram 32 --interactive --disk "$HOME/embedded/arm32-user.img"
# 在客机执行
pangu create /root/chat --demo hello
pangu open /root/chat --demo again
```

自动验收固定为单核 TCG、无交换，每个架构各跑 256、128、64、32 MiB。每档从原始镜像复制一个独立磁盘，三次冷启动之间沿用该副本。每次校验 180 秒内登录、内核报告的物理内存和架构、交换总量、访问宿主回环 HTTP 样本、CLI 会话历史、三轮 Agent 内容和事件计数、关闭重开与跨启动磁盘内容。串口日志位于 `build/p1delta/boots/`。真实板卡、完整服务组合、TUI 和真实模型分别验收。

宿主存储对照需要在 Linux Release 构建中启用测试、Agent、SQLite、性能宿主，并构建 `pangu_agent_profile` 和 `pangu_snapshot_probe`。执行 `python3 tools/integration/profile_journal.py build/p1session/pangu_agent_profile "$baseline_profile"`，第二个路径指向保留的 v1 基线性能宿主及同目录探针。工具单独统计序列化字节和前缀读取，正式计时使用未插桩的进程，按三次交替样本的中位数比较。

## 256 MiB 完整产品

先按上文生成基础镜像。需要 Python 3.11+、Git、Perl、e2fsprogs 和宿主 CA 包。完整镜像在 `build/p1full/<arch>/full.ext2`，与基础镜像相互独立。已有交叉依赖时可在架构后加 `--repack`。

```bash
bash tools/integration/boards/build_full.sh arm32
bash tools/integration/boards/build_full.sh arm64
python3 -B tools/integration/boards/full.py arm64 --interactive
```

交互模式使用临时副本，不注入密钥。以 root 登录，运行 `pangu create /root/session --tui`，用 `/quit` 退出。执行 `sync` 和 `reboot -f` 结束虚拟机。完整构建在独立 sysroot 中启用 OpenSSL、HTTPS/WebSocket curl、libgit2、libyaml、Expat 和 zstd。嵌入式 curl 使用 `tools/integration/boards/curl-linux-lazy-init.patch` 推迟 OpenSSL provider/config 初始化，并只保留 PanGu 可达的 HTTP(S)/WebSocket 协议；HTTP 认证、代理、HSTS、alt-svc、MIME、TLS 和 zstd 保留。`curl_tls_probe.py` 用本地测试 CA 验证受信成功和默认不受信拒绝。沿用默认 Agent 与 TUI 开关，可选 Durable、CodeMode 和图片服务关闭。磁盘 512 MiB，RAM 固定 256 MiB，无交换。ARMv7 使用模拟 SD 卡，AArch64 使用 virtio-blk。

真实模型需要 `.private/deepseek.env` 中的 `DEEPSEEK_API_KEY` 和客机到 DeepSeek 的 HTTPS 访问。调用可能计费。CLI 和 TUI 各自创建随机文件，仅发送合成测试数据。凭据通过关闭回显的串口传入临时进程，请勿录制串口。可用 `--cases tui cli stream-tui` 单跑本地 SSE 排障，该子集无法生成验收报告。

```bash
set -e
pids=()
for i in 1 2 3; do
  for arch in arm32 arm64; do
    python3 -B tools/integration/boards/full.py "$arch" --trials 1 --first "$i" >"build/p1full/audit$i$arch.jsonl" &
    pids+=("$!")
  done
  if [ "$i" != 3 ]; then sleep 30; fi
done
for pid in "${pids[@]}"; do wait "$pid"; done
python3 -B tools/integration/boards/full_report.py
```

每次冷启动用独立磁盘。检查内核内存、加载器和 HTTPS 后清客机页缓存。TUI 从 fork 计至 `Current leaf:`，随后读 RSS 并测 500 ms 进程 CPU，原预算 10 ms。暖启紧随首次测试。CLI 单列无提示词创建至退出总时长。本轮有宿主回归并行运行，存储、TCG 与并发负载有差异，不能把时差归因于指令集。

`memory` 用 2000 轮，`jsonl` 和 `sqlite` 各用 64 轮，每轮 16 × 64 B。完整 CLI 和 100×32 PTY 另跑两种存储各 64 轮，重开逐块核对全部回答。性能负载用本地确定性服务，真模型独立核验工具调用。峰值以客机 wait4 的 ru_maxrss 为准，重开单独统计。体积按实际文件去重，运行闭包含 strip 后的程序、加载器、递归共享库和 CA。SDK 含未剥离 CLI、安装库和头文件，共享库另加一次，不计 CA。基础系统、外部工具、测试宿主与测试盘不计入产品闭包。
