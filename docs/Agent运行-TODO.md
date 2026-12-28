# Agent运行｜产品定位验收

以 `95ae222` 为审查基线。按 [开发规则](../AGENTS.md) 逐组交付，来源版本见 [参考快照](../README.md#参考快照)。每项须满足下列全部条件和公共验收底线。

**盘古的取舍**　沿用 Pi 与 Durable 的提交可见性、恢复和工具副作用语义。由盘古定义可替换的驱动、存储和压缩边界。用同一故障序列比较默认与第三方实现，验证更换后端仍能守住提交边界。

## R08 可替换的执行与会话入口

- [ ] 把 `pg_agent_app_open` 和重开时固定的 `pg_agent_core_plugin()` 改为组合选择。区分宿主生命周期与可替换的运行策略，公开工厂、能力和所有权契约。

**验收**　默认驱动保持 Core 语义。外部驱动仅用安装 SDK 在同一应用的首次打开、发送、重试、取消、切换、重开和退出中被实际调用，用标记证明没有绕回默认循环。缺失、ABI 不兼容、工厂失败明确报错且释放已装资源。Durable 在选择后实际执行、检查点恢复、分支和任务观察，验证无重复工具副作用，不能仅注册任务服务。

## R09 独立存储插件

- [ ] 将 `pg_session_backend` 固定分支迁移至公开存储契约，提供内存、JSONL、SQLite 实现，保留原数据和调用兼容。运行层持有提交、事件可见性和恢复顺序。

**验收**　在无 SQLite 头和库的环境构建并运行内存组合。仓库外实现第四种后端，无需新增枚举。各后端验证树、队列、审批、取消、写入失败与回滚。持久后端另验旧数据、损坏尾部、进程中断和重开，提交前不可见，恢复无丢失或重复。内存后端明确证实关闭即释放。

## R10 压缩策略插件

- [ ] 将 `pg_session_compact_internal` 的策略与摘要生成从会话提交中拆出。手动、自动、溢出重试均使用同一可选服务。

**验收**　默认 Pi 策略、外部窗口策略及无压缩组合分别实跑。验证触发阈值、工具消息配对、保留区间、分支、重开、重试次数与事件顺序。取消、分配失败、摘要失败、存储失败不污染历史。关闭时无隐式调用且可不链接实现。

## R11 精简宿主和通用呈现

- [ ] 与 S09、T08 同步发布通用命令、事件、审批与呈现生命周期。将 `app.c` 中的 TUI 布局知识移至适配器，将 CLI 的供应商、工具、资源和任务安装分支迁至默认组合。

**验收**　无 TUI 头和库可构建应用。默认 CLI、TUI、替代呈现都能消费同一会话，服务配置变化无需改入口源码。验证旧公开入口兼容、历史回放、切换失败保留原会话、嵌套调用拒绝、订阅撤销和退出顺序。与 S10、T09 验证空配置到首次成功任务。

## R12 会话提交峰值

- [ ] 量化 `clone(s->committed)`、`pg_tree_clone` 和队列副本，减少重复复制并保持事务隔离。

**验收**　复用 C08 长历史负载，补充多分支、并发会话与持久写入。分别记录 Core 与会话额外峰值、复制字节、提交延迟。证明未改历史不再逐轮深拷贝，故障注入覆盖草稿、提交和通知边界。可见前缀、取消、审批和恢复顺序与参考一致。

## 当前交接
- P1 [存储校验对照](measurements/p1-byte-search-local.json)。storage.c 和系统 libxxhash 0.8.2 的无对齐输入 0 至 4096 字节结果相同。32/256 B 的系统实现略慢，且引入额外动态库，未替换。保持帧格式、提交标记、校验与恢复路径。
- R12/P1 [树节点持有与日志重开](measurements/p1-replay-catalog-local.json)。沿用 Pi d5b3de22 的分块读思路，PGJ3 只预读至清单提交边界，4 KiB 窗口外的大帧补读剩余字节。固定小写十六进制解析，保留逐帧校验、行号和同步。64 轮 strace 含初始校验，日志读取 260 → 34 次，含填充的读取量 113208 → 131950 B，129 次数据同步、128 次追加无历史回读。新旧 CLI 双向重开，输出和源文件校验通过。
- tree.c 与 input_history.c 使用 Core 内部共享消息引用，替代每条消息持有独立 Core 与索引。外部消息经相同校验和深复制，输入正文相同可复用。回滚与清理逐引用释放，分支复制保持独立。对直接前版三次交替，2000 轮峰值 11304 → 7748 KiB，工作 57.94 → 39.61 ms，64 轮 JSONL / SQLite 峰值 2652 → 2544 / 4612 → 4488 KiB，写量不变。ASan、UBSan、泄漏检查 6/6，分配失败注入空队列 8、双队列 20 点通过。CLI 64 轮重开对前轮 0ad30fa2 为 3.247 → 2.111 ms、3692 → 3120 KiB，峰值未降足 20%。继续定位重开固定开销，保留原门槛。

- R12/P1 [请求与日志复测](measurements/p1-layout-request-local.json)。默认会话的资源适配通过 pangu_core_with_system_prompt 借用不可变消息，动态提示词持有到同步提供者返回，自动压缩保留原输入。单文本请求在 yyjson 序列化完成前借用字节。JSONL v3 保留两槽布局、数据同步和回放校验，普通发布只写 40 B，重开识别到无效槽时完整修复 128 B。重开合读数据和提交标记。tests/agent/session.c 同时覆盖槽头和填充损坏，tests/core/messages.c 覆盖分配失败、嵌入零和取消返回。
- Linux Release 117/117，补充两种槽损坏后 agent_session、core_messages 2/2。64 轮配对的第 1 至 64 次请求之间，wchar 中位数 244125 → 233037 B，write_bytes 均为 614400 B，已发布长度增量均为 161280 B。重开内容和文件不变，峰值 4128 → 3988 KiB，未达到脚本要求的 20% 降幅。未测掉电。下一组追踪长文本请求的 JSON 校验分配和会话回放，不削弱外部输入校验。

- ABI 3 与 JSONL v3 同负载复测见 [Linux 会话成本](measurements/p1-v3-session-cost-2026-12-25.json)。Ubuntu 24.04 x86-64 容器、GCC 13.3 Release、三次交替中位数：memory 2000 轮 96.925→30.468 ms、峰值 16792→12056 KiB；SQLite 64 轮 wchar 2428461→335405 B、write_bytes 3407872→860160 B、耗时 105.700→43.264 ms、峰值 5056→4732 KiB；JSONL 64 轮 wchar 430848→147501 B、write_bytes 950272→655360 B、耗时 75.401→54.209 ms、峰值 3864→3388 KiB、最终文件对 216496→131840 B。memory 耗时与两种持久后端的 wchar 门槛均通过，持久耗时和峰值低于基线；耗时样本波动大，稳定收益以原始 wchar/write_bytes、RSS 和逐字节行为校验为准。JSONL v3 每次提交分别写数据帧和固定清单槽，syscw 129→257，但不再重写已提交载荷、创建替换文件或执行 rename/link/exchange。CLI、SDK 和第三方插件使用存储 ABI 3 的流式 open/receive、append、close。旧快照、v1/v2 记录及检查点拒绝打开，无迁移或兼容层。ARM32/ARM64 256 MiB 虚拟板确定性完整产品已按当前 curl/OpenSSL 延迟初始化构建复测，见 [ARM curl/OpenSSL 复测](measurements/p1-arm-curl-lazy-2026-12-25.json)；真实模型凭据仍缺失。Linux x86-64 竞品扩展对照已用 ABI 3 static 构建完成，结果见 Core 当前交接。

- R12 沿用 Pi d5b3de22 的条目追加。会话从序号 0 回放，校验连续序号和基线。删除完整状态检查点，避免周期性全量编码；ABI 3 重开仍读取全部已提交记录，但存储提供方逐条调用 receive，不再把完整序列化日志作为第二份内存副本交给会话。
- storage.c 的 SQLite v2 采用 FULL 同步、事务性单行插入；可写会话内使用预编译 INSERT、1024 B 页和 WAL，干净关闭时先刷新 schema 可见性再转回 DELETE，保留只读打开和单文件复制。`sql_append` 在借用文本绑定前后显式 reset/clear cached statement，重开可写库会重新进入 WAL；`agent_sqlite_journal` 用真实触发器故障、堆文本释放、分配失败、并发读者和异常退出子进程覆盖首次重试、关闭清理、恢复和单文件语义。JSONL v3 的公开路径是固定 256 B 双槽清单，兄弟 `<path>.journal` 是追加式 framed data log；每帧含 40 B 文本长度/xxHash64 头、载荷、`#PGCOMMIT` 尾标和确定性 512 B 对齐零 padding。提交先写并 fdatasync 数据帧，再原地交替写 128 B 清单槽；序列和槽校验识别撕裂槽，完整但未采纳的尾部在可写打开时截断。无 reflink 探测、文件克隆、hardlink、rename 或 exchange 特殊路径。message.c 的 v2 消息记录继续稀疏编码零值、空字符串和空数组，presence 位区分显式空 wire 容器；session.c 对未变化的文档、审批审计、默认空队列和压缩策略写入 null 继承标记。解码仍接受本格式中的稀疏/密集 v2 记录字段，不兼容旧文件格式。小于等于 2048 B 的帧先打包成一次 positioned write，避免静态 libuv 在 ARM32 把 writev 模拟成三段写。
- 外部存储验证见 tests/agent/storage_provider.c 和 tests/integration/agent-consumer/native-storage.c。
- JSONL v3 文件系统复核归档为 [文件系统矩阵](measurements/p1-v3-jsonl-fs-2026-12-25.json)。同一 64 轮 16×64 B 负载在 ext4、ext2 loopback、reflink=1 XFS 和 reflink=0 XFS 的 wchar/write_bytes/最终文件对均为 147501/655360/131840 B，只有耗时随文件系统变化；收益不再依赖 reflink。32×8192 B 直接 ABI 探针在 x86-64 ext4 为 wchar/write_bytes/syscw 282624/393216/64，在 ARM32 qemu-user ext2 为 282624/397312/128；8192 B 大帧在静态 ARM32 libuv 中仍按三段 positioned write 加清单写计数，315 B 小帧经打包后降为 64 次写系统调用。qemu-user ext2 只验证 ARM32 指令路径与 ext2 语义，不替代虚拟板或实板验收。
- ARM32/ARM64 256 MiB 完整产品虚拟板三轮确定性复测通过，当前归档为 [ARM curl/OpenSSL 复测](measurements/p1-arm-curl-lazy-2026-12-25.json)及 JSONL 原始样本。完整运行闭包 11.16/12.68 MiB；memory 2000 轮 2494/1265 ms、7284/10748 KiB；JSONL 64 轮 701/763 ms、1140/1288 KiB；SQLite 64 轮 2383/792 ms、2264/2488 KiB；完整 CLI 长会话 3502/1591 ms、峰值 5192/6088 KiB、重开 2600/3440 KiB。相对静态小库构建，ARM32/ARM64 网络型完整产品峰值下降 23.2%–33.4%，非网络 memory/JSONL/SQLite 峰值基本不变；ARM32 个别耗时样本受单核 TCG 噪声影响变长，原始行保留分布。静态小库发布需按固定依赖版本重建以接收安全更新。这是 QEMU TCG 结果，不代表实板。


- R12 追加 Linux 静态 Release 安装 SDK 事务探针。预置 128 条各 1024 B 消息，切到第 64 条后追加 32 条，保留原分支。空队列和双队列各一条，分别测三次。草稿构建时未改正文复制必须为零，双队列只允许复制待入队内容及其原文。记录提交延迟，逐次注入分配失败，提交前不可见、通知精确一次、可回滚并重试。

- 当前行为组为 R08–R10 和 R11 的启动组合。入口为 `pg_agent_app_open`、`pg_agent_app_open_composed`、`pg_agent_app_switch` 与 CLI。验收要求外部实现经历实际执行、取消、重开及清理，选择失败不能切回默认驱动。
- 来源为 Harness `22ddee37` 的 `packages/core/agent-loop/src/index.ts`、Pi `d5b3de22` 的 `agent-loop.ts`、`session-manager.ts` 和 Durable `harness/compaction.ts`。采用同步 C 工厂和作用域租约。驱动对会话草稿执行，提交、审批、压缩结果校验与恢复仍由会话层负责。
- 默认组件通过 `pg_agent_app_defaults_v2` 生成，含可关闭或替换的上下文分类器。`pg_agent_app_defaults` 保留原三槽 ABI。标准会话插件按 ABI 获取驱动、存储和压缩策略，先校验再打开存储。旧会话 API 仍可独立使用。SQLite 和 Pi 生成器可在构建期移除。Pi 实现可单独构建 `pangu_agent_pi_compaction`，选中时合入会话归档，避免两个静态库循环依赖。
- 实现与验证见 `src/agent/{app,plugin,session,storage,compaction_dispatch}.c`、`examples/agent/cli.c`、`tests/integration/agent-consumer/{driver,native-driver}.c`、`tests/agent/{storage_provider,compaction_plugin}.c`。安装后用外部驱动验证发送、重试、取消、重开、失败切换保留原会话与清理。外部存储和窗口策略组合验证摘要分配失败、存储回滚和恢复，连续截断仅重试一次。
- CLI 的 `--fork` 由 `pg_agent_app_fork` 调用会话服务的 fork 槽，在租约内关闭新分支。普通分支和多会话分支默认继承外部存储上下文。独立消费者用 `pg_session_fork_with_storage` 和 `pg_session_manager_fork_with_storage` 自行指定目标实现。沿用 Pi `SessionManager.forkFrom` 的独立目标语义，盘古额外支持队列复制和审批审计隔离。
- Linux x86-64 无 SQLite 构建 `ctest --test-dir build/storage-no -R storage` 2/2，另用 TEST_APP 编译 `storage_provider.c` 通过应用启动、外部存储分支创建失败、重试和重开。进程退出用例覆盖审批已提交但尚未答复，恢复后验证同一请求仅取消一次。确定性模型，未调用真实模型。
- Durable 对照 Pi `d5b3de22` 的 `harness/{submissions,generation,tool}.ts`。`src/agent/durable_driver.c` 根据持久会话路径、树大小和叶节点匹配检查点，验证历史和重发输入，任务落盘后整轮提交。取消后按 ID 重取提交。拒绝内存会话、无路径会话和内存任务库，避免不具备恢复标识的会话共享检查点。
- Linux x86-64 `build/storage-yes` 的 `agent_durable_driver`、`agent_plugins` 与 `core_overflow` 均通过。覆盖工具副作用后中断、错误输入拒绝、无输入恢复、分支、任务观察、取消与再次执行。PCRE2 10.46 验证内置分类器、关闭、组合替换与旧入口覆盖。安装 SDK 的动态存储样例验证临时文件发布失败前后快照一致。
- 差异与阻断。Durable 在首次生成及工具批次边界处理 steering，结算后处理 follow-up。请求标识保留首批队列种类、显式输入长度与所选前缀，检查点记录工具后插入的位置，恢复核对内容后随会话历史原子提交。build/storage-yes 的 agent_durable_driver 通过 ONE/ALL、运行中入队、取消、工具后进程中断与重开副作用次数验证。显式 prepare_next_turn_update 与 Core 相同，不能混用内置队列。第三方存储四阶段进程退出及 Linux QEMU 虚拟断电恢复通过，物理断电仍未验证。Linux 动态在途卸载、Windows 精简动态模型流和 Windows SQLite Durable 的双队列、工具检查点、外部存储恢复均通过，其他平台和实板未全面复验。
- R12 沿用 Pi d5b3de22 的 agent-session.ts message_end 持久化时序。session.c 的执行、草稿和提交索引分离。公开 Core append 仍复制输入；Agent 内部在同一所有者线程上对执行 Core、树节点、草稿及精确匹配的原始输入使用引用计数的不可变消息块，投影和重放解码同样只增加引用，不把该共享入口暴露为公共 ABI。默认模型转换确认无自定义角色后保留索引至回调结束，含隐藏消息的视图仍过滤。tree.c 只借用已提交范围，尾部扩容或改旧标签才复制节点表。提交成功才移交所有权，失败只销毁草稿增量。队列仍独立复制。文档、审批历史和名称由事务借用，文档写入才分离索引，替换叶节点快照时保留已提交版本至提交成功。tests/agent/session.c 覆盖同一草稿多次修改、回滚、追加与重开。
- session.c、tree.c 为消息和树节点分别缓存内部编码的 JSON 数组，追加只编码新尾部。更换投影、改已有标签或提交失败使对应缓存失效。重开时以验证通过的对象重建，不复用外部原始字节。文档和审批嵌入由 yyjson 已生成的记录。检查用 integration_snapshot_encoding，在标准应用、模型与存储路径计数，分开报告输入匹配，重开核对完整正文。
- Linux 与 Android 静态 GNU/Clang 可链接 PanGu::agent_budget，在会话所有者线程上先 pg_agent_budget_begin，再打开宿主，关闭后 pg_agent_budget_end。仅约束该作用域静态链接对象经 malloc/calloc/realloc 的请求及跟踪记录，线程栈、TLS、分配器开销与 SQLite、libuv 等动态库内部内存另计。不能跨线程释放受控对象。tests/agent/budget.c 四线程在模型请求内同步，验证不同内容、单线程拒绝提交、回滚重试、持久重开和销毁归零。
- tools/integration/profile_session_metadata.c 使用两版安装 SDK，4096 条 1024 B 消息，先设置并清除一个标签以发布首批索引，再测无标签和 64 个 4096 B 标签，各 3 次 begin 与 rollback。纯消息两组分配请求均为 34030→1184 B、6→3 次。另加 `--documents` 在 64 个位置分别保存 4096 B 文档，两组均为 301356→1184 B、71→3 次。校验标签、文档、序号与消息数。这些是分配请求量，不代表 RSS 或正文复制量。
- 安装 SDK tests/integration/session-fork.c 空队列和双队列草稿正文分别复制 0/2048 B，提交中位数 887/771 ns，逐次拒绝 12+23 个分配点，通知、回滚和分支复用通过。ASan、UBSan 与泄漏检查发现空文档分叉漏释放 4 B，修复所有权移交后 7/7 和两组注入通过。两种持久后端 64 轮都观察到 128 次消息编码、128 次节点消息编码、128 次输入匹配，重开验证完整。原始记录见 [P1](measurements/p1-carry-linux.json)。
- 默认 Linux Release 115/115；当前 ABI 3 static 专用性能构建 Release 118/118，含固定 Pi/TypeBox `services_schema_source`、按需 SQLite/网络和静态启动闭包检查。上轮 113/113 与本轮早前 109/109 相差的四项不是被删除的测试，而是 `core_pi_loop_diff`、`core_pi_streaming_json_diff`、`integration_schema_diff` 和 `services_schema_source` 依赖固定 Pi 源、Node 与 TypeBox 的条件配置；恢复 Pi d5b3de22、Node 24.11.1 和 `build/pi-diff` 后四项均实际通过。`core_pi_overflow_diff` 不属于这四项，因为两套 Linux Release 配置都未启用可选 PCRE2 overflow。当前另新增 `agent_sqlite_journal` 与 `integration_jsonl_publish`，故默认总数为 115。ASan/UBSan 焦点 11/11 通过，含 `agent_sqlite_journal`；最终 Schema 数值修正后的 `services_schema` sanitizer 直测 1/1 通过。[四线程预算实测](measurements/p1-budget-linux-2026-12-25.json)为 3 个独立进程，每个进程 4 个同步宿主线程，memory 1000 轮、JSONL/SQLite 64 轮；整进程 ru_maxrss 最高 21248 KiB，四个线程受控峰值分别为 memory 4432634 B、JSONL 451198 B、SQLite 471311 B，均低于 16/64 MiB 上限。上限仅针对静态链接中受控的分配请求及跟踪记录，进程 RSS 单独测量。Android 历史对应峰值 7202705、41921443、3487200 B，本轮未重跑。
- Android NDK 28.2 API 26 ARM64 Release、API 37 真机 adb shell，静态 SQLite、动态 libuv。用 pthread 键保存预算，避免模拟 TLS 在分配器内递归。压力复测暴露 SQLite 并发首次初始化的 72 B 跨线程释放，Linux 和 Android 在会话与 Durable 打开前串行调用 sqlite3_initialize，仍在原预算内。修复后 12 轮四线程通过，最高 153696 KiB。此验证不覆盖移动应用生命周期。
- 剩余线性成本包括索引竞争分离、带隐藏消息的模型过滤、队列副本、文档修改时的索引、逐条日志回放，以及会话模型本身持有的逻辑历史；JSONL v3 写句柄不再持有完整序列化权威日志，也不会重复物理写入已提交前缀。消息稀疏编码、队列/策略继承和追加式 framed journal 已降低每轮序列化字节、数据写入量和元数据操作；模型/思考级别分支扫描已按不可变祖先增量缓存，工具声明只在系统消息增量出现时重放折叠基线。外部对已提交 framed 前缀的改写现在 fail-closed 为 corruption，而不是用内存权威副本自愈；这是消除完整副本后的明确语义差异，撕裂或未提交尾部仍截断恢复。下一交付继续真实模型凭据覆盖、ARM64 父进程 wait4 残余差距、会话/请求匿名内存和重开内存优化；不得删除现有 ARM、竞品和持久写入验收要求。
