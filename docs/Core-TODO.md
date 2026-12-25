# Core｜产品定位验收

以 `95ae222` 为审查基线。按 [开发规则](../AGENTS.md) 逐组交付，来源版本见 [参考快照](../README.md#参考快照)。每项须满足下列全部条件和公共验收底线。

**盘古的取舍**　沿用 Pi 的事件、队列和取消语义。用宿主分配器、只读视图或其他原生方案控制长历史成本，验证回调数据的有效期。板上宿主可提供时钟和模型传输，不能因此引入产品层。

## C07 独立安装与最小依赖

- [x] 提供明确的纯 Core 构建和安装入口，解决根构建默认探测 TUI 的问题。区分最小文本、工具及可选协议能力。

**验收**　在只有 C17 工具链和构建工具的干净环境配置，禁用产品依赖发现。仓库外消费者仅用安装包运行文本、流式工具往返、排队、取消与复用。检查导出目标、头文件、静态链接映射和动态依赖，无 Agent、服务、TUI、SQLite、libuv、curl 或 C++ 运行库。解释 `loop → transcript/provider → yyjson` 的实际成本，文本组合裁掉未用 JSON、代理和协议代码，工具组合保留参数校验。完整 Core 行为回归通过。

## C08 长历史与内存预算

- [x] 定位 `request_model` 默认转换及消息快照的复制成本，消除不必要的全历史深拷贝，支持宿主限制分配。

**验收**　用 `examples/core/profile.c` 和 `tools/integration/profile_core.py` 在同机 Release 对照基线，单实例 1、1000、2000 轮，每轮 16×64 B，无压缩。记录耗时分布、分配次数、复制字节和峰值活跃堆。原单次 0.67/2.97 秒仅作线索。用计数证明默认转换不再逐轮复制全部历史正文，禁止靠丢历史达标。自定义转换、过滤、回调借用、取消、分配失败与销毁无泄漏、越界或半提交。

## C09 受限设备上的 Core

- [ ] 允许宿主提供时钟和内存，在无 POSIX 时钟、文件、网络、线程和动态加载的最小组合运行。

**验收**　分别在裸机板（256 KiB RAM、1 MiB Flash 级）和 RTOS 板（512 KiB～8 MiB RAM 级）实测，事先指定板型、可用预算和栈上限。板上执行输入、外部模型请求、板载工具、回传、最终回复及释放。真模型闭环另附脱敏证据。固定负载连续 1000 次，注入内存不足、取消、超时、断连、工具失败，恢复后可复用。记录固件映射、静态 RAM、堆栈峰值和泄漏检查。两类不得互代。

## C10 交付组合与第三方集成

- [ ] 集中接入 R08–R12、S09–S12、T08–T10，提供独立 SDK、无界面 Agent、默认产品与可选 Durable 的构建安装矩阵。

**验收**　每个组合在干净前缀安装，由 `tests/integration/` 外部消费者仅用公开头和库运行。逐项移除 SQLite、网络/TLS、Git、MCP、Durable、动态加载与 TUI，检查配置、链接映射、安装包及传递依赖，排除残留并说明共享依赖。替换驱动、存储、压缩、模型、工具与呈现，走同一启动、审批、取消、重开和退出路径。默认组合走真实模型工具闭环，完整 `check.py all` 无缺项。

## C11 产品资源与平台验收

- [ ] 用 `tools/integration/profile_{core,agent,product,install}.*` 建立分组合 Release 基线，验证轻快与跨设备声明。

**验收**　同机同输入对照原版本与固定 Pi 快照，记录编译参数、完整安装体积、冷暖启动、首事件、空闲 CPU/RSS、峰值、流式吞吐、长会话和并发，报告重复测量分布及预设阈值。32～128 MiB Linux 实板跑精简 Agent、网络工具和存储恢复，256 MiB 以上边缘板跑完整组合。目标实板不可用时，按相同架构、内存档位、产品组合、负载和阈值在虚拟板上执行可复现的测试，记录镜像、配置和结果。按虚拟板范围判定通过或失败，硬件特有项目留待实板补测。现有 256 MiB 精简 Agent 结果不覆盖完整组合。Linux x86-64、Windows x86-64、macOS ARM64 各验安装、插件、进程取消和真实终端，Android/iOS ARM64 各验宿主生命周期、受限权限、取消、重启恢复。分别交付 C09 和各平台证据，缺项不宣称普遍支持。

## 当前交接
- P1 扩展冻结。沿用上一轮 7827 MiB WSL2 Release 全部特性、两竞品提交及 9 次单轮门槛。只用默认完整 CLI，另测一次预热、3 次轮换，每次独立 HOME，单次随机文件读取并回送，单进程 64 轮每轮 16×64 B 且逐轮验证历史，4 个独立进程并发各执行一次真实文件工具闭环。统计各次耗时及 wait4 峰值，四进程单列最重进程，不代替同进程预算。ARMv7/AArch64 沿用 C11 单核 256 MiB 无交换和 180 秒登录，各三次独立冷启。保留原始失败及不可比项。相同场景全部可比性能指标中位数均严格优于两者且全量回归通过才达标。功能边界不变。
- C11 竞品与重开冻结。WSL2 Linux x86-64 7.6 GiB，PanGu 默认 Release、NullClaw 5f1cade0 ReleaseSmall、ZeroClaw 405c81fa 默认 Release。去符号后主程序、ELF 闭包、帮助命令与标准单轮分列。独立干净 HOME，同一本地 deepseek-chat 输入，校验唯一请求与随机回答。一次预热，九次轮换，记录中位数、原始峰值和耗时。以默认完整产品作为主验收对象，禁止通过删功能、更换存储、减少工具、降低协议或恢复要求来赢得对照。裁剪版仅作独立部署实验。目标是每个可比指标均严格优于两个对手，帮助命令不等同产品启动。保留 Pi 与 C11 原门槛。另用默认 JSONL 64 轮 16×64 B，旧版与修改版 CLI 各三次交替重开，输出和文件逐字节相同，峰值中位数降低至少 20%，耗时不超过原版 120%。
- C11 [当前单一日志](measurements/p1-journal-only.json)相对上版默认增量，CLI 减少 12288 B，64 轮写入量相同，两组耗时与峰值中位数上升。P1 未通过。以下为历史数据。[默认增量实测](measurements/p1-default-journal.json)、[v1 基线](measurements/p1-v1-disk.json)、[复现](../tools/integration/claw.md)。Linux Release 113/113。桌面基础 3/8、桌面扩展和 ARM64 各 3/6 严格领先两者，工具、并发、长会话用时领先，峰值未过 NullClaw。ARM32 三场均领先 ZeroClaw，缺 NullClaw 原版不得算全胜。256 MiB 虚拟板长会话中位数 ARM32 7.66 s / 8084 KiB，ARM64 3.31 s / 9908 KiB。分组专项绝对时间明显波动，未归因完毕。Pi 同任务四组完成，Jcode、Codex、Claude 两实现仅源码分析。未新增真模型或实板成绩。下一批定位持续读者延迟、检查点成本和冷启动映射，保持完整门槛。
- C11 完整板本批冻结。沿用现有 QEMU 8.2.2、Buildroot 2025.02.21、Linux 6.12.27，ARMv7 vexpress-a9 与 AArch64 virt 各单核 256 MiB 无交换。默认 Release 插件与宿主构建对齐，客机本地执行 CLI、TUI、模型协议与文件工具。两端真实模型必须调用 read、回送随机文件内容并可重开。每架构独立冷启三次，180 秒内登录，记录首次启动、100×32 PTY、500 ms 空闲 CPU、完整依赖闭包及原定长会话（内存 2000 轮、JSONL 和 SQLite 64 轮，16×64 B）的原始峰值和中位数，另测默认完整产品长会话。保留原 C11 的 Pi 对照与预算，无法同机复现的指标不判通过。
- C11 256 MiB 完整虚拟板 ABI 3 复测。[汇总](measurements/p1-full-qemu-abi3-2026-12-25.json)、[ARM32 原始样本](measurements/p1-full-qemu-arm32-abi3-2026-12-25.jsonl)、[ARM64 原始样本](measurements/p1-full-qemu-arm64-abi3-2026-12-25.jsonl)与[复现方式](../tools/integration/boards/README.md)。ARMv7 / AArch64 两端各三次独立冷启，登录中位 5.694 / 2.545 秒、最慢 6.099 / 3.773 秒，均无交换。完整 Release 使用 GCC 13.3 -Os、函数/数据段裁剪、静态 libstdc++ 成员、ARM64 DT_RELR，并开启按需 curl、OpenSSL、SQLite、libgit2；完整闭包仍计入这些按需库。两端三轮均完成 TUI/CLI 启动、确定性流式、2000 轮内存宿主、64 轮 JSONL/SQLite 宿主，以及两种持久存储各 64 轮完整 CLI/TUI。`.private/deepseek.env` 缺失，真实模型用例未执行，不补造结果；原真实模型验收保留未通过。
- 同序三轮中位数。完整运行闭包含共享库和 CA 共 11.61 / 13.13 MiB。TUI 清客机缓存后首次启动 4907 / 208 ms，暖启 186 / 144 ms；`startup-cli` 82 / 63 ms、峰值 2412 / 3568 KiB。memory 2000 轮 1998 / 1507 ms、峰值 7448 / 10888 KiB。JSONL 64 轮 668 / 663 ms、峰值 1328 / 1520 KiB；SQLite 64 轮 2143 / 840 ms、峰值 2608 / 2660 KiB。完整 JSONL CLI 长会话 2946 / 2001 ms、峰值 7676 / 9644 KiB、重开 2788 / 3860 KiB；完整 SQLite TUI 长会话 9705 / 6312 ms、峰值 9192 / 11108 KiB、重开 3948 / 4896 KiB、空闲 RSS 7656 / 9928 KiB。相对 [上一完整板构建](measurements/p1-full-qemu-linux.json)，完整 CLI 长会话峰值下降 75.4%/72.0%、重开下降 94.2%/92.4%、耗时下降 97.1%/94.2%。500 ms 空闲 CPU 受 100 Hz tick 粒度限制；ARM64 各 TUI 中位数均为 10 ms，ARM32 warm-tui/stream-tui 各 20 ms，其余 10 ms。ARMv7 使用模拟 SD 卡，AArch64 使用 virtio-blk；这是 QEMU TCG 虚拟板结果，不代表实板。原版和 Pi 同板对照缺失，不能用桌面成绩替代；C11 仍未通过。
- 本批冻结。Ubuntu 24.04 WSL2 x86-64、QEMU 8.2.2 TCG、Buildroot 2025.02.21、Linux 6.12.27、Bootlin musl 2024.05-1，单核 ARM64 virt Cortex-A53 和 ARMv7 vexpress-a9，各 256/128/64/32 MiB，无交换。每档独立冷启 3 次，各 180 秒内进入系统，确认架构、内核 RAM 与无交换，虚拟网络访问宿主隔离 HTTP 样本、写盘重启读取、精简 Agent 运行及会话重开。镜像启动、应用、完整产品与实板分列，不以虚拟机通过代替完整产品或实板。P1 在同机 GCC 13.3 Release 保持旧门槛。另以 v1 对照增量存储，64 轮 16×64 B，三次交替，JSONL/SQLite 各要求提交载荷下降至少 90%、进程写入量下降至少 50%、工作耗时与峰值不超过 120%，JSONL 正常追加路径无历史前缀读。校验重开、失败重试、篡改和版本隔离。

- C11 虚拟板和持久化结果。[虚拟板记录](measurements/p1-qemu-linux.json)和[复现入口](../tools/integration/boards/README.md)。两种架构四档各 3 次共 24/24 次冷启，最慢 55.325 秒。32 MiB 时 ARMv7/AArch64 的 MemTotal 为 26424/23188 KiB，均无交换。每次实际校验 HTTP、磁盘、CLI 重开历史以及三轮 Agent 的 6 条消息、3093 B、69 个事件和重开。使用单核 TCG 和精简 CLI，包含并行编译和多台虚拟机并行时段。不能由启动时间推估实板速度。精简组合的这些数据不覆盖完整产品、外部模型和实板。
- [Linux 增量存储对照](measurements/p1-journal-linux.json)由 `tools/integration/profile_journal.py` 运行，每组 128 次提交。单独插桩统计含 LF、未填充的序列化字节 20959019→216396，JSONL 前缀 pread 866260956→0 B。三对交替实测的中位数，JSONL/SQLite 的 wchar 降低 98.96%/84.20%，write_bytes 降低 97.74%/79.15%，工作耗时降低 46.17%/19.04%，重开前 VmHWM 降低 84.79%/32.57%。该结果限于新格式、当前组合和冻结输入，旧格式行为及此前未通过的验收项不变。

- 本批回归。Linux Release 首轮 111/112，安装 TUI 并行超时，原构建按原 40 秒限制复测用时 18.60 秒通过。ASan 与 UBSan 的 session、storage_provider、tree、approval 全部通过，树和审批在高负载时有超时，按原 60 秒限制复测分别为 51.66 和 29.96 秒。关闭 SQLite 的 session、storage_provider 和 storage_recovery 通过。未将主机时延波动解释为设备性能。

- P1 续批冻结。沿用下列 C11、P1 全部门槛及上轮基线。另以 build/p1carry/base（SHA256 前缀 49e64486）和 profile-install-all-final 为直接对照，WSL 7827 MiB GCC 13.3 默认 Release，三次交替。2000 轮内存、64 轮 JSONL/SQLite 各 16×64 B，工作耗时和峰值各不超过直接对照 120%，写量不增加。4096 条已分组历史的草稿分配至少减少 80%，64 轮纯追加时每种持久后端消息与树节点各只编码 128 条。跨平台增测 Android ARM64 真机 API 37、NDK 28.2 API 26 Release 静态 SDK，同一四线程三轮及 16/64 MiB、256 MiB 上限，拒绝提交后可复用且重开一致。按用户指示暂跳过实板，保留未验收。

- P1 追加预算（冻结）：WSL Linux x86-64、7827 MiB，GCC 13.3 Release 默认所有插件，以上次 R12 工作树的 build/p1next/base、build/p1session 安装包为基线。原 C11 预算与负载不变。三次交替取中位数，memory 2000 轮、JSONL 和 SQLite 各 64 轮，16×64 B。内存长历史耗时降至少 20%，持久写入按 /proc/self/io wchar 比，分别要求降 20%，持久耗时与峰值不超过基线 120%。SDK 加动态闭包下降至少 25%，不关闭 STS 或其他能力。4 个宿主线程同进程各独立会话，内存每个 1000 轮、持久各 64 轮，三次。每会话 Core、树、Agent 事务受控分配上限 16 MiB（内存）/64 MiB（持久），单进程 RSS 上限 256 MiB。失败不发布、无泄漏、可复用。缺证据保留未验收。
- ABI 3 与 JSONL v3 Linux 原生复测见 [会话成本](measurements/p1-v3-session-cost-2026-12-25.json)、[文件系统矩阵](measurements/p1-v3-jsonl-fs-2026-12-25.json)、[分支日志](measurements/p1-v3-branches-2026-12-25.json)和[重开续写](measurements/p1-v3-resume-linux-2026-12-25.json)。memory 2000 轮 96.925→30.468 ms、峰值 16792→12056 KiB；SQLite wchar/write_bytes 2428461/3407872→335405/860160 B、耗时 105.700→43.264 ms；JSONL wchar/write_bytes 430848/950272→147501/655360 B、耗时 75.401→54.209 ms、峰值 3864→3388 KiB、最终文件对 216496→131840 B。ext4/ext2/XFS reflink/XFS no-reflink 的 JSONL wchar/write_bytes/stored_bytes 均为 147501/655360/131840 B。重开后两次名称提交 write_bytes 94208→16384 B。write_bytes 是进程归因统计，不是闪存介质写入；ARM32/ARM64 256 MiB 确定性完整板已复测，真实模型凭据、其他内存档位和实板项目仍未验收，Linux 竞品结果见下。
- ABI 3 专用性能发布构建已用当前源码重建：保留 lazy curl/crypto/SQLite、默认服务、TUI 和 SDK，静态链接小型系统库 libuv/utf8proc/yaml/expat、使用到的静态 C++ 运行库部分和 libgcc，保留按节回收与 RELR，并用 C 链接驱动避免无符号引用的 libm/libgcc_s 启动依赖。schema-normalize 和 vendored Valijson 对有限 binary64 整数及大数 multipleOf 使用精确位运算，不再为类型判断引入 libm；`services_schema` 直测 `"42.0"`、`1e21`、大数 multipleOf，`services_schema_source` 继续与固定 Pi/TypeBox 源差分。该构建不删除网络、Schema、TUI、SQLite 或 SDK 能力；yaml/expat/uv/utf8proc 静态进入产品后不再随发行版共享库自动获得运行时安全更新，发布必须用固定依赖版本重建。通用发行配置仍保持动态系统库。
- C11 追加 PTY 负载，先固定 100×32 空白终端、read 一次、64 块每块 64 B，间隔 20 ms，三次轮换。保留每块不同序号和结尾标记，核对重开全文，报告输入回显、首块、完成延迟与终端输出字节。延用启动、峰值与空闲预算。
- C11 本批冻结 Linux WSL x86-64 7827 MiB，GCC Release 默认产品，C08 后当前工作树和修改版、Pi d5b3de22、Node 24.11.1。每场景各三次，报告中位数与原始分布。沿用 profile_core、profile_agent、profile_product 的全部默认场景，增加 Core 1/1000/2000 轮 16×64 B，Agent 持久 JSONL/SQLite 64 轮 16×64 B，内存 1000 轮 16×64 B。会话历史与重开逐字节一致，内存长历史工作中位数下降至少 10%，两种持久长历史工作耗时、峰值 RSS 不超过原版 120%。Core 与 Pi、默认产品与 Pi 分别比较固定注入流和本地 SSE read + 重开（无界面和 PTY），启动和峰值 RSS 中位数不高于 Pi，空闲 500 ms CPU 不超过 10 ms。完整安装闭包按文件去重，体积不超过 Pi 同口径。另记录首次事件、吞吐、冷暖进程与 4 路并发，未能固定缓存状态或缺证据的项保留未验收。

- C11 数据见 [本轮 Linux 与 Android 样本](measurements/p1-carry-linux.json)。运行 `python3 tools/integration/check_profile.py docs/measurements/p1-carry-linux.json`。前轮归档见 [初始对照](measurements/c11-linux.json) 和 [R12 优化](measurements/p1-session-linux.json)。WSL GCC 13.3 -O3 -DNDEBUG，C++ 旧有 picojson 警告保留，-Wno-error=maybe-uninitialized。Pi d5b3de22、Node 24.11.1。wait4 峰值可能包含启动器的高水位。
- 原始基线 session_cost。2000 轮 634.50→194.52 ms。64 轮 JSONL/SQLite 的 wchar 分别 907853599→41592643、64249277→15374453 B，工作中位数 4717.14→1474.62、2659.72→1807.98 ms，峰值 45540→25020、8016→7380 KiB。wchar 包含结果握手，不代表物理闪存写入。SQLite 文件 651264→696320 B，JSONL 最终仍为 20959095 B。
- 直接对照 direct_cost。上轮优化版与本轮各 3 次交替。内存 654.44→294.06 ms、峰值 17144→16868 KiB，JSONL 1561.61→1467.76 ms、24952→24988 KiB，SQLite 2072.28→2040.76 ms、7824→7440 KiB。两种存储的写入字节均与上轮相同。原始采样器对这组额外对照也套用了原始基线再降 20% 的检查，故保留两个 wchar 未达标记录。按本轮事先冻结的直接对照另验不增加，复现可加 `--previous-release`，原始基线仍须独立复核。两组耗时波动明显，不跨组相除。
- 当前 ABI 3 安装闭包见 [static 闭包](measurements/p1-install-static-2026-12-25.json)：CLI 3844400 B；启动 ELF 闭包 6206344 B，只含 libc 和 loader；完整运行闭包明确计入 lazy libcurl/SQLite 及传递依赖后为 19625824 B，较通用 stripped 闭包 30846448 B 降低 36.4%，较前一 ABI 3 lazy 构建 19911520 B 降低 150696 B。安装文件 10199997 B，较 lazy 构建 9421234 B 增加 778763 B，因为小型系统库静态进入主程序；完整依赖闭包才是本项体积口径。完整闭包仍含 libm，因为 lazy SQLite/curl 的传递依赖会使用它；它不再是启动依赖。LD_DEBUG 与 `agent_lazy_network_startup` 验证帮助路径不加载 curl/crypto，静态系统构建也无 libuv/utf8proc/yaml/expat/libgcc_s/libm 启动共享对象。
- 固定竞品同负载最终复测见 [static CLI 对照](measurements/p1-claw-static-2026-12-25.json)与 [static 扩展对照](measurements/p1-claw-extended-static-2026-12-25.json)，原始扩展行保存在同名 `.jsonl`。PanGu 主程序 3844400 B，低于 NullClaw 5508552 B 和 ZeroClaw 55658224 B；启动 ELF 6206344 B，低于两者。完整网络运行闭包 19625824 B，低于计入 NullClaw 外部 curl 后的公平闭包 25850032 B 和 ZeroClaw 59155808 B。单轮 request/elapsed/peak 中位数 6.982812/8.347445 ms、10624 KiB，均严格低于两者；help 峰值 2944 KiB 也严格低于两者。read/parallel/history 扩展六项均严格获胜：read 9.532561 ms/10752 KiB，parallel 18.441168 ms/11008 KiB，history 119.232283 ms/11520 KiB；NullClaw history 为 193372.636998 ms/11776 KiB，ZeroClaw 为 371.453644 ms/40896 KiB。help elapsed 仍以 0.957259 ms 输 NullClaw 0.845502 ms；原始 `elf_bytes` 门槛也未胜 NullClaw，因为 PanGu 公平计入 lazy 网络闭包而 NullClaw 的外部 curl 只计入 `elf_plus_curl_bytes`。`all_metrics_pass=false`，不得宣称全胜。
- 与 Pi 对照的中位数。无界面首次请求 35.57/535.61 ms，四进程首次请求 54.69/587.26 ms，PTY 启动 14.72/409.82 ms，长 PTY 启动 16.85/395.01 ms。Core 2000 轮 170.07/1449.81 ms，峰值 6848/91968 KiB。WSL 工况有明显波动。这组模拟负载不能外推至真实模型。ABI 3 static 最终构建的 [PTY 启动复测](measurements/p1-product-startup-static-2026-12-25.json)相对通用 stripped CLI 三次中位数：启动到命令横幅 7.598→2.883 ms，空闲 RSS 11876→3596 KiB，峰值 12088→3816 KiB，单轮 6.458→8.898 ms；单轮增加包含首次网络使用时按需加载提供者的成本，不能用启动收益掩盖。两种二进制都完成确定性回合、重开逐字校验和终端恢复。
- 本轮最终 Linux Release `python3 tools/integration/check.py all --build-dir build/linux-base` 为 115/115；当前 ABI 3 static 专用构建在同一命令下为 118/118，含固定 Pi/TypeBox 的 `services_schema_source`、按需 SQLite/网络及静态启动闭包检查。ABI 3/JSONL v3 后 ASan/UBSan 焦点 `integration_snapshot_encoding`、`agent_session`、`agent_storage_provider`、`agent_storage_recovery`、`agent_sqlite_journal`、`agent_failure`、`agent_tree`、`agent_queues`、`agent_approval`、`agent_presence`、`agent_compaction_plugin` 11/11 通过且无 sanitizer 诊断；最终 Schema 数值修正后的 `services_schema` sanitizer 直测 1/1 通过。上轮 113/113 与早前 109/109 相差的四项是条件缺失而非删除：`core_pi_loop_diff`、`core_pi_streaming_json_diff`、`integration_schema_diff`、`services_schema_source` 已在恢复固定 Pi、Node 与 TypeBox 后实际通过；当前另有 `agent_sqlite_journal` 和 `integration_jsonl_publish`。完整插桩运行仍有既有资源口径限制，不能等同 Release 功能回归失败。高负载时延波动较大。
- 预算和同进程测试见 R12。Android ARM64 API 37 真机 adb shell 用 NDK 28.2 API 26，静态 SQLite、动态 libuv，12 轮独立进程各 4 线程，最高 153696 KiB。手机有 15523124 KiB 内存，仅验证该平台的宿主预算与并发，不能推断实板或应用沙箱行为。
- 前轮三组新 Node 编译缓存首次/第二次启动中位数 PanGu 35.75/34.43 ms、Pi 1391.43/1041.57 ms，波动大，未清操作系统页缓存，不认定物理冷启动。真实模型、原生终端和本轮 Windows、macOS、移动及边缘板未实测，C11 与 T10 不勾选。
- C08。固定 WSL Linux x86-64、7827 MiB、GCC 13.3 Release 默认 Core，当前 C07 工作树与同计数器的优化版交替各 3 次，负载见 C08。1000/2000 轮各要求耗时中位数下降至少 50%，正文复制和分配次数均减少至少 80%，峰值活跃请求堆低于基线且 2000 轮不超过 6 MiB，销毁归零。单轮只核对行为与记录分布。
- C08 沿用 Pi `d5b3de22` 的 `agent-loop.ts` 转换顺序。默认转换在 `src/core/loop.c` 借用只读正文，单独保存过滤后的指针表，避免 sink 扩容影响视图。仍逐轮扫描历史，单次 O(n)；自定义转换与流式快照保持原有所有权。`tests/core/loop.c` 覆盖隐藏消息、回调期间视图、分配失败与销毁。
- `python3 tools/integration/profile_core.py --native build/c08/pangu_core_profile --history-baseline build/c08/base --output build/c08/history.json`。1/1000/2000 轮工作耗时中位数毫秒分别 0.444→0.269、716.827→11.713、2931.914→38.476。2000 轮 4000 条、2062000 B、46000 事件；分配 4057979→42023 次，消息正文写入 2082515000→21532000 B（含快照，不含元数据），峰值 9248031→4658911 B（分配器请求，不含计数头和宿主）。`PANGU_PROFILE_HEAP_LIMIT` 4194304 失败、6291456 通过，均释放归零。计数仅用于测量构建。
- C08 Linux Release Core 13/13，文本 2/2，ASan+UBSan+泄漏检测 13/13（安装消费者同用 LDFLAGS=-no-pie）。该变更未在 Windows、macOS、移动设备重跑，模拟模型数据不作产品性能结论。
- C07 与 C10 的 P0 子集。交付独立 SDK、纯文本 SDK、精简宿主和产品的安装后验证。
- 来源为 Pi `d5b3de22` 的 `agent-loop.ts`、`ai/utils/transcript.ts`。原生裁剪需求来自只消费文本的 C 宿主。保留公共重置、队列、取消、系统快照和回调。工具构建的 `loop → transcript/provider → yyjson` 用于构建工具声明和校验参数，纯文本构建移除相关实现。
- 实现见根 CMake、`tests/core/installed-consumer`、`tests/core/closure.cmake`、`tests/integration/agent-consumer`。Linux 安装测试检查链接映射、归档符号和动态依赖。GCC Release 同一文本消费者的 size 三段合计为默认 307163 B、纯文本 33294 B，只描述该可执行文件，不作为资源预算验收。
- Linux x86-64。用 `bash tools/integration/clean-sdk.sh` 在 Ubuntu 24.04 容器中只安装 GCC、libc 开发包、CMake 和 Make，禁用 PkgConfig、SQLite3、CURL 发现。默认 Core 13/13，文本组合 2/2。增加 libuv、utf8proc 开发包与 pkg-config，确认 SQLite 头和库均不存在后，静态精简 Agent 23/23。精简动态宿主另验 24/24。
- `check.py all --build-dir build/product` 109/109，Durable 与 QuickJS 组合的完整回归 112/112，含安装版 Agent 消费者 29/29。安装消费者 `native-combination.cmake` 用同一 CLI 选择外部驱动、存储、压缩、呈现，取消后复用，重开后替换模型和工具，验证审批拒绝、允许、历史与清理。真实模型通过默认 CLI 读取临时文件，回复匹配随机内容，重开历史匹配。未记录密钥、请求或回复。
- `tools/integration/check_modules.py` 在 Linux 上通过 15 组安装验证，分离网络、模型、工具、Schema、动态加载、文件资源、快照、两种 MCP 传输、SQLite、Pi 压缩与静态组合。每次在新前缀安装，检查归档、链接映射、直接和传递依赖，再编译安装消费者。外部快照插件仅链接快照 API 和宿主契约。关闭模型网络后 libgit2 仍可间接引入 TLS；关闭 Schema 后系统 libxml2 仍可经 ICU 引入 C++ 运行库，分别记录。`offline` 和 `schema-no-xml` 分别验证移除相关间接依赖。另用 `USE_HTTPS=OFF`、`USE_SSH=OFF`、`USE_SHA256=Builtin` 的 libgit2 重跑 `network`，保留资源发现，安装消费者 19/19，动态依赖不含 TLS。
- Windows x64 用 MinGW 交叉编译，系统 UTC 时间改用 FILETIME。Windows 实跑 12 个 Core 测试及示例、两个安装消费者通过。Android API 26 ARM64 用 QEMU 用户态实跑 Core 13/13，精简静态 Agent 安装版 CLI 使用确定性模型创建、重开并继续对话。未覆盖 Android 应用生命周期。
- 跨模块恢复。安装消费者 `checkpoint.py` 比较 JSONL、SQLite 与外部存储下 Core 和 Durable 的双队列顺序，注入四个写入阶段的异常退出，恢复后核对外部工具实际副作用一次。Linux `storage-vm.sh` 在 QEMU + ext4 上模拟四次掉电并分别重启，旧历史、队列状态和复用均通过。Windows x64 精简动态宿主实跑四阶段进程中断与模型流动态卸载 12 轮，通过。Windows x64 另用 MinGW 和 SQLite 3.45 构建 Durable，实跑 `crash/resume`、`queue-crash/queue-resume`、第三方存储 CLI 和同一 `checkpoint.py` 通过。Linux ASan、UBSan 与泄漏检测专项 11/11，含真实动态模块调用子进程和 MCP 两种传输。
- P2 / C09。无实板时使用 QEMU MPS2 AN386 Cortex-M4 裸机，固定 1 MiB 程序区、256 KiB RAM、24 KiB 栈、96 KiB Core 分配，三批各 1000 次独立会话，五种故障各恢复一次，逐轮归零、批次可用堆不下降、工具结果原值回传。沿用 ESP32 消费者和 Pi 循环，板级时钟为 PanGu C ABI 适配。通过 `PANGU_CORE_CLOCK_SOURCE` 在构建时提供 `pangu/core/clock.h` 的两个函数，系统默认实现不进入该板。安装后 SDK 消费者与[复现步骤](../examples/core/mps2/README.md)、[测量记录](measurements/p2-boards.json)。Linux Release Core 13/13、文本 2/2。裸机虚拟板三批通过，镜像 121400 B、静态 RAM 600 B、堆保留峰值 6720 B、栈水位 6680 B，外部真模型单次通过。水位仅适用该负载。ESP32 复用既有日志，本轮未重刷。
- P2 / C11。复核原镜像哈希，ARMv7 与 ARM64 四档无交换虚拟 Linux 精简组合 24/24 冷启动通过，最慢进入系统 10.191 秒，HTTP 样本、磁盘、CLI 与 Agent 重开通过。Android ARM64 APK 本轮重新构建，WSA x86-64 运行，首次创建与强停后冷启动只读重开各收到 PASS JSONL SQLite。未在本轮重跑 Windows 原生、macOS 或移动实机。iOS 缺 Xcode 与设备，尚需跨进程重开验证。虚拟板未覆盖实物 Flash、物理掉线、功耗和硬件时延。C09、C11 保留未勾选。
- C09 实板见 `examples/core/esp32`。ESP32-D0WD-V3、4 MB Flash、Arduino FreeRTOS，应用镜像 390416/1310720 B，静态 RAM 21488 B。串口固定工具闭环 3 × 1000 次分别用时 12053、12147、12162 ms。每批含五项故障注入与同实例队列恢复（断连为协议模拟），Core 请求峰值 7171/98304 B，逐轮销毁归零，任务栈高水位 7400/24576 B，内部可用堆每批首尾均为 253508 B。电脑代理真模型一次，板载工具返回 249876 B，模型原值回传，3584 ms。未覆盖物理断连、单会话持续增长及裸机。
- 差异与阻断。尚未验证物理介质掉电、Windows 完整产品、macOS、iOS、裸机板和其他设备的组合性能预算。第三方阻塞操作需要配合关闭信号，宿主等待最后一个租约释放后才能卸载。C10 保持未勾选。
- 下一交付为 C11 固定缓存的冷启动及边缘设备资源对照，保留 C10 跨平台、T10 真实终端和 C09 剩余实板缺口。
