# Agent 运行与持久化：执行任务

你负责 PanGu Agent 的会话、持久执行、产品操作和应用生命周期。先读根文档与 AGENTS.md；默认用户工作流参考 Pi Coding Agent；持久执行插件参考 Pi Durable，服务组合参考 Harness/Cordis。按完整行为组连续完成实现、接线和验证。

**文件归属**：`include/pangu/agent/`、`src/agent/`、`tests/agent/`、`examples/agent/` 和本 TODO。Core 与服务接口由其所有者维护。

首轮连续交付 R01/R02 的保存重开与真实会话，再接 R05 的默认会话树/压缩与 R06 的组合操作；R03/R04 交付可选持久执行插件。专项入口：`python3 tools/integration/check.py agent`，接入 `pangu_check_agent` 目标与 `agent` 标签。

## 执行清单

- [x] **R01 命令/事件契约与存储重开。** 阅读 Durable `src/types.ts`、`entries.ts`、`documents.ts`、`session/`、`storage/` 和 `packages/chord/` 的实际事务调用。交付会话创建/打开、提交、观察、取消与关闭的公开接口，提供 TUI 可编译的订阅示例；交付默认 JSONL 存储插件及原子提交、只读、损坏诊断和重开；Memory 与 SQLite 的完整存储实现随 R03 的持久执行插件接入。验收：独立专项运行存储一致性场景，已提交消息和文档重开后保持一致，未提交状态不对外可见。
- [x] **R02 通用 Agent 可用闭环。** 对照 Coding Agent `src/core/{sdk,agent-session,model-runtime}.ts` 将 Core 驱动注册为执行插件；从配置加载随产品提供的默认插件组合，通过服务层选择模型、工具、提示资源，支持输入、流式事件、取消、排队、保存与重开。提供 `src/agent/app.c` 的应用生命周期和 TUI 启动接线，与 TUI 负责人共同运行。验收：DeepSeek 真模型使用注入的通用工具完成一轮任务，用户能在 TUI 中看到结果，重开保持会话。
- [x] **R03 Durable 持久执行插件。** 成组移植 Durable `src/tasks.ts`、`harness/{scheduler,generation,tool,submissions,inbox,live,provider}.ts`：输入接纳、requestId 去重、Generation/Tool 阶段、检查点、队列、并发、嵌套调用、输出提交与订阅。通过宿主注册可选择的持久执行驱动，复用 Core/服务层公共执行能力，持久调度遵循 Durable 的阶段语义。验收：在接纳、模型、工具及结果提交边界终止进程并重开，对照生成、工具恢复用例验证；外部副作用的重试行为按来源表达。
- [x] **R04 任务图与恢复控制。** 对照 Durable 任务及 `harness/task-graph.ts` 在持久执行插件中提供父子任务、子会话执行原语、等待、睡眠/唤醒、重试/退避、取消传播、关闭、崩溃计数、park/retry、缺失定义与版本迁移、错误报告和用量。验收：任务关系和阻断原因可查询，重开保持检查点，取消等待与取消任务的行为区分正确；单个任务失败后的队列策略符合来源。
- [x] **R05 会话树与压缩插件。** 对照 Durable `harness/{harness,context,prompt,view,compaction,events,usage}.ts`、`session/forks.ts`，以及 Coding Agent `session-manager.ts`、`agent-session.ts`、`compaction/`，以默认插件提供多会话、树形导航、分支/切换、reset/handoff、摘要压缩、手动/自动压缩、重试、模型切换、会话属性与用量统计。验收：在 TUI 及独立宿主可执行这些操作，重开后上下文、分支、队列和费用保持一致。
- [x] **R06 插件运行接线与产品操作。** 将服务层提供的注册表、环境、提示片段、工具包装、hooks、任务定义及 reload 接入真实会话；统一用户命令、审批请求/答复、工具展示信息和任务观察。对照 Coding Agent SDK、会话操作、扩展事件，Durable registry 与 Harness，以及 Harness agent-loop 生命周期。验收：运行中更换组合、重新加载资源和关闭时在途工作/事件的顺序正确，工具与提示词实际请求可核对。
- [x] **R07 行为覆盖与平台验收。** 逐项核对 Durable README 的公共能力及 `src/index.ts` 导出、`test/` 与 Coding Agent 会话/压缩相关测试，将各项归入 R01～R06 并补齐具体缺口。移植存储、环境和恢复的一致性用例。桌面三平台实跑会话、工具取消与恢复，移动库使用宿主存储/执行能力运行嵌入场景。验收：会话产品操作、持久任务、Core 驱动和 TUI 接线完整，资源随实例关闭释放。

## 当前交接

**R07 会话、工具取消、持久恢复与宿主遥测。** 宿主从 pg_session_run 与 pg_durable_set_execution 进入。验收要求关闭重开后恢复已提交数据，取消不污染下一轮，进程中断后按原意图与当前工具共同决定是否重跑。遥测只发布已提交的条目和结算，排队与重开保留关联。五个平台的验收范围和结果见下表。

**来源与覆盖归属**　Pi d5b3de22d0e24a3e9c38a9410d3329b099717283（MIT）。以下按 packages/durable/README.md、src/index.ts、test/ 和 packages/coding-agent/test/ 的行为族对应原生消费者。归属不代表每个上游断言均已移植。

| 组 | 参考入口和用例族 | PanGu 入口和回归（测试路径相对 tests/agent） |
|---|---|---|
| R01 | createSession、Storage、Tx、Doc、Entry、Watch、errors，storage、session-{adoption,deferred-commits,definitions,document-retention,documents,tables,watches}、read-only、storage-failure、storage-runtime-boundary、jsonl/memory/sqlite-storage、sqlite-facade 与迁移 | session.c、storage.c、message.c，session.c、presence.c、regressions.c、durable_r03.c。文档以 JSON 快照提交，document_watch.c 在成功提交后更新观察值，由宿主轮询派发。原生后端为 Memory、JSONL、SQLite，浏览器 IndexedDB 和 Cloudflare 绑定不属于当前平台。 |
| R02 | Harness、ProviderDoc、ModelRef、watchEvents，events、host-inputs、input-entries、system-order-cache、provider-session-cache、agent-session-{concurrent,dynamic-provider,runtime-events} | app.c、session.c、queues.c，queues.c、model_resume.c、cli.py、tui.py。Core 驱动经应用组合使用服务模型与工具。 |
| R03 | InboxDoc、GenerationTask、ToolTask、NestedCallDoc、LiveDoc，submissions、inbox、failed-run-inbox、generation、tools、nested-tools 及恢复、live-deltas、partial-changes、deferred-progress、structured、structured-output、telemetry 与选项、codemode-checkpoints | durable_exec.c、durable_store.c、durable_progress.c、durable_telemetry.c，durable_r03.c、durable_output.c、durable_deferred.c、durable_environment.c、tests/services/codemode-durable.py。requestId、工具意图、嵌套结果、私有 store、并行重放及输出提交。 |
| R04 | defineTask、TaskGraph、BlockedReason、Wake、Report、UsageDoc，tasks 与恢复、scheduler-indexes、scheduler-retention、inspect、task-graph、reports、ownership、sleep、blocked、cancellation-barrier、checkpoints-migrations | durable_scheduler.c，durable_r04.c、runtime_r06.c。父子任务、等待和取消、休眠、版本迁移、故障停放及重试。 |
| R05 | Conversation、ContextView、CompactionTask、UsageDoc，context、view、conversations、forks、compaction，Coding Agent session-manager、agent-session-{branching,tree-navigation,compaction,auto-compaction-queue,retry,stats}、compaction-* | tree.c、multi_session.c、compaction.c、compaction_files.c，tree.c、tree_r05.c、queues.c、model_resume.c。树导航、分支、压缩、恢复和用量。 |
| R06 | createRegistry、defineExtension、defineTool、hook、section、wrapTool、EnvTarget，registry、prompt、callers、lifecycle、env-*、tools-*（含 images、read-differential）、tool-search、codemode-{describe,models}、dynamic-tools | runtime.c、resources.c、app.c、codemode.c，runtime_r06.c、resources.c、approval.c、codemode_cli.py、mcp*.py。文件及执行环境由服务宿主提供，见 tests/services/tools.c。MCP 列表变化在下次请求前刷新，失败沿用旧表。 |

**实现与原生适配**

- session.c、document_watch.c 对照 session-watches 和 documents。pg_session_watch_document 观察顶层 JSON 成员，提交后合并为最新完整值，宿主在线程内调用 poll，支持回调中提交、停止与释放。session 用例覆盖三后端。examples/agent/embedded.c 提供无 main、无进程退出的 pg_example_embedded_check，宿主传入沙盒内新文件路径并注入执行工具。tests/agent/session.c 复用该入口，验证取消、重开继续、只读、在途关闭及拒绝覆盖已有文件。
- 对照 harness/tool.ts 的 execute、clearProgress、fromSlot 和 harness-tools-recovery。Core 提供累计快照，模型尾随合并，工具首条立即发布并按增量字节限速，默认保留前 2000 行及 50 KiB 以内的文本。模型及工具回调驱动持久化，空闲时宿主调用 pg_durable_poll_progress。重开只转换一次已提交的模型片段。工具原策略和新策略均安全且仍可用时清空旧进度并重跑，否则保留内容和 details，另附错误块。
- durable_r03.c 在 Windows 用 _spawnl、POSIX 用 fork，要求子进程在目标边界退出 99。SQLite 触发器拒绝接纳或最终提交，验证首次写入错误只报告一次、禁止继续导出或提交、未发完成事件、重开后按 requestId 恢复。提交前参数错误允许修正后重试。
- durable_environment.c 在 Linux 绑定实际文件及执行插件，覆盖工具可见性、意图前参数校验和规范化、恢复后切换工作目录、环境变量、非零退出、超限输出落盘和进程取消。对照 env-line-scan 和 env-node，用实际 read 工具核对 64 KiB 读取边界的多字节字符、行内 BOM、回车、无尾换行、超长行、越界和缺失文件。durable_output.c 经 pg_durable_set_output_schemas 使用服务层 Schema 校验，覆盖嵌套返回值、模型记录隔离和重开缓存。durable_deferred.c 用 faux 提供者在 JSONL、SQLite 上跨两次重开按句柄轮询，验证退避和取消。
- 对照 harness/telemetry.ts、harness-telemetry 和 harness-telemetry-options。pg_durable_set_telemetry 接入宿主回调，admit、pg_durable_step、run_nested 和 settle_op 关联提交、阶段和并行子调用。存储成功后发布条目、结算、阶段变更及活跃任务增减，失败只报告类型。durable_r03.c 核对去重、队列重开、首次恢复、重放、失败提交和关闭归零。原生适配以 libuv 生成的数值 ID 关联，阶段耗时使用单调时钟。宿主负责导出，任务和阶段名约定为公开标签，不转发正文和错误详情。未实现任意外部追踪载体序列化。
- 对照 harness/scheduler.ts 的首次调度、tool.ts 的子任务策略及 harness-{blocked,cancellation-barrier,nested-tools-restart}。pg_durable_task_create_with_policy 可指定重开时放弃，原入口默认继承不可重放工具的策略。调度前提交整组取消标记，缺失定义时阻塞等待，显式取消后孤立收尾。durable_r03.c 以真实中断验证不可重放父工具下的安全嵌套调用不会重复执行，durable_r04.c 验证二次重开、补注册清理和显式取消。
- Apple 接线经用户授权跨目录修复。TUI 在 Darwin 下使用 SIGWINCH，并在恢复规范模式后通过 FIONREAD 处理内核 PENDIN 状态。PTY 用例退出时继续读取，保留全部终端状态断言。参照 coding-agent/src/utils/child-process.ts 和 #5303，POSIX 管道从每次输出重新计时，独立写入端在父进程退出前完成脱离和同步，持续输出超过 100 ms 的回归见 tests/services/execution.c。
- 无新增外部依赖。可选 PanGu::agent_durable 复用 Agent、Services、SQLite、libuv 和 Core 的 yyjson。公开接口及服务表尾部扩展见 include/pangu/agent/durable.h，观察者所有权见 session.h。

**验证**

| 环境 | 最新适用结果 |
|---|---|
| Linux x86-64 | python3 tools/integration/check.py all --build-dir build/code-mode --parallel 2 通过 100/100，含 Agent 31 项、TUI、安装版及 Code Mode。使用 build/libgit2-prefix 的 libgit2 1.9.1（PKG_CONFIG_PATH、LD_LIBRARY_PATH）。独立 C17 宿主链接安装版 PanGu::agent，含中文和空格的路径两后端通过。session、durable_r03、durable_r04、durable_environment、durable_output、durable_deferred 通过专项 ASan、UBSan 和泄漏检查，复用的依赖库未全部插桩。此前四路并发时 services_resources 一次设置写入失败，单独连续 3 次及最终全量均通过。 |
| Windows x64 | MSYS2 UCRT64 GCC 原生编译并运行 session、durable_r03、durable_r04、durable_output、durable_deferred，5/5，含实际子进程退出重开。范围限这五个宿主程序。 |
| Android ARM64 | NDK 28.2.13676358 API 26，build/android-agent-arm64 的原生 CMake 产物在 Android API 37 ARM64 真机以 shell UID 2000 执行。session、durable_r03、durable_r04、durable_output、durable_deferred 全部通过（5/5）。使用独立临时目录和设备文件系统，已清理。另以 PANGU_AGENT_EMBEDDED_ONLY 独立构建，libuv 1.48.0 和 utf8proc 2.9.0 从源码静态链接，Linux 与 Android 真机会话复测通过。覆盖原生嵌入场景，未安装 APK 或验证应用生命周期。 |
| macOS ARM64 | [Apple CI 5c9e9af](https://github.com/xu-yuanhao/PanGu/actions/runs/50574289193/job/156053057601) 全量 94/94，含 Agent 29 项、真实 PTY、取消、重开、进程中断、模型切换及安装消费。 |
| iOS ARM64 | [Agent 验收](https://github.com/xu-yuanhao/PanGu/actions/runs/50574289193/job/156053057540) 构建 iPhoneOS 与模拟器 ARM64 静态库，UIKit 沙盒 JSONL 和 SQLite 均通过。tests/agent/ios_acceptance.sh 固定并校验 libuv 1.51.0、utf8proc 2.10.0，tests/agent/ios_host.py 启动临时模拟器，按本次启动 ID 读取回执。另有 [Core 安装验收](https://github.com/xu-yuanhao/PanGu/actions/runs/50574289193/job/156053057314)。未使用实体 iPhone。 |
| 真模型 | 沿用 R02 Linux 真实 PTY 的 DeepSeek read、TUI 输出和重开 6 条记录结果。本批使用确定性回调及本地协议服务。 |

**原生边界与后续维护**　R01～R07 验收完成。文档与进度观察使用完整值和宿主轮询。原生 pg_file_environment 的同步 read/write 覆盖当前文件工具，Node 目录监听预算、逐块读取取消不在已开放的宿主接口内。非 POSIX 的 MCP OAuth 浏览器、回环监听和私密存储由平台宿主适配。后续由集成负责人合入运行层分支，服务层扩展环境接口时再接入对应一致性用例。
