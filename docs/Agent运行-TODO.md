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
- [ ] **R07 行为覆盖与平台验收。** 逐项核对 Durable README 的公共能力及 `src/index.ts` 导出、`test/` 与 Coding Agent 会话/压缩相关测试，将各项归入 R01～R06 并补齐具体缺口。移植存储、环境和恢复的一致性用例。桌面三平台实跑会话、工具取消与恢复，移动库使用宿主存储/执行能力运行嵌入场景。验收：会话产品操作、持久任务、Core 驱动和 TUI 接线完整，资源随实例关闭释放。

## 开始与反馈

先交付 R01 的接口；存储专项可以独立推进。R02 接通默认可用产品，R05 的会话树与压缩随默认组合交付；R03/R04 的持久执行组合和 R06 的公共接线按各自接口并入同一产品。确定性模型/工具及可控时钟运行恢复测试，真模型验证完整调用链。向集成负责人交接 CMake 目标、依赖和受影响场景。

当前顺序：完成 C04 presence 跨层收尾后，成组闭合 R02/R05/R06 的默认配置、模型切换、会话树/压缩、扩展与 MCP 实际用户流程，再交付 R03/R04。单个字段和存储编解码变化在消费组内完成；平台结果单列到 R07。

## 当前交接

- 当前行为组为 R06 MCP 工具动态刷新。CLI 同一会话收到 tools/list_changed 后在下一次模型请求前原连接重列并重新发布，失败沿用旧工具。
- 来源：Pi `d5b3de22d0e24a3e9c38a9410d3329b099717283`（MIT）`packages/durable/src/{tasks.ts,types.ts,storage/*,session/forks.ts,harness/{submissions,inbox,scheduler,generation,tool,task-graph,live,provider}.ts}` 与 `packages/coding-agent/src/core/{session-manager,agent-session,sdk}.ts`。原生采用 C17 + 公开 C ABI，复用 `PanGu::core`、`PanGu::services`、SQLite、libuv 与 yyjson，未修改任何 `references/` 或跨目录文件。
- 实现：
  - R06 对照 Pi d5b3de22 coding-agent/src/extensions/mcp/runtime.ts 的 connect 和 refreshTools。examples/agent/cli.c 通过 pg_mcp_events 标记服务器，src/services/mcp-client.c 的 pg_mcp_tools_refresh 在原连接上构建独立的全分页工具表。pg_agent_app_set_tool_refresh 在请求边界重取组合，重用资源筛选、审批与 Code Mode 绑定。组合失败撤回候选表，运行结束释放旧租约后再清理旧作用域。
  - R06/R02 对照 Pi d5b3de22 的 extensions/mcp/oauth.ts callbackId、clientMetadataDocument 与 core/mcp-servers.ts validateOAuth。mcp_config.c 与 mcp_oauth.c 复用头字段的单次环境变量展开，向插件传入 client_secret、client_name、client_document_url。宿主以 PANGU_MCP_CIMD_BASE_URL 指定 HTTPS 目录，按原始服务器 URL 的 SHA-256 前 9 字节生成独立文档和回调路径。
  - R06/R02 对照 Pi d5b3de22 packages/coding-agent/src/core/mcp-servers.ts 和 packages/mcp/src/oauth/flow.ts。examples/agent/{mcp_config,cli,mcp_oauth}.c 在 POSIX 且有 PanGu::services_mcp_oauth 时按 oauth 配置安装 pg_mcp_oauth_plugin，普通 HTTP 维持原路径。回环精确校验 Host 和路径，插件核验 state、iss。按完整服务器 URL 加锁并原子替换用户目录下 0600 文件，pg_session_is_cancelled 和 SIGINT 驱动取消。复用服务层 libcurl、OpenSSL Crypto、yyjson。
  - R05 按 Pi `d5b3de22` 的 `virtual-models.ts`（`getBranchSelection`、`findLatestResponse`）、`sdk.ts`（`createAgentSession`）和 `test/virtual-models.test.ts` 实现恢复。`src/agent/tree.c` 从当前叶沿父节点回溯到最近一次显式选择，跳过错误、取消、未完成和虚拟模型消息。读取归档可跨越压缩，重开和查询不追加条目、不更改分支或路由状态。
  - R02 的 `pg_agent_app_open` 绑定目录查询。`src/agent/app.c` 在短期租约内按 provider 和 ID 确认虚拟模型是否仍注册及物理模型是否可用，返回会话持有的切片。协议发生变化或调用方另选模型时按当前目录补齐。无目录时保留显式选择。run、retry、compact 仍按调用持有路由器租约，`PG_ENTRY_ROUTE` 保存分支路由状态，摘要请求不改写状态。
  - CLI 通过 `--prompt` 或 `--deepseek` 输入，从用户目录的 `models.json` 安装模型目录，缺省时使用 DeepSeek 兼容路径。`src/agent/resources.c` 通过 `PG_CREDENTIAL_REQUEST_SERVICE` 传播凭据等待取消，保留旧凭据服务兼容。CLI 收到 `PANGU_ABORTED` 后停止后续输入并以非零状态退出。
  - R05：`include/pangu/agent/{session,tree,plugin,app}.h`、`src/agent/{multi_session,tree,session,plugin,app,storage}.c`、`examples/agent/cli.c`；交付多会话/带文档策略 fork、会话属性/标签、模型与思考等级切换、retry、JSONL 原子临时文件名防碰撞、CLI 工具接线与完整 `pg_session_service`（含 `size` 版本门控）。
  - R03 对照 Pi d5b3de22 的 durable/src/harness/tool.ts、durable/test/codemode.test.ts（Promise.all）。在 execute 内按 key 调 pg_durable_nested_start，复用参数核验、审批、意图检查点及重试策略。pg_durable_nested_next 每次至多 pump 一次，BUSY 表示继续等待，成功返回 key 和已提交的借用消息。pg_durable_nested_cancel 取消指定 key，pg_durable_nested_release 清理全部，外层返回时自动清理。仅异步工具支持并发，串行工具需等现有任务排空。
  - R03 对照 Pi d5b3de22 的 durable/src/codemode/codemode.ts 和 harness/tool.ts。pg_durable_read_tool_replay / pg_durable_write_tool_replay 按活动工具任务保存私有 JSON。原生同步桥保存启动工具目录和 store 快照，在嵌套派发前记录 Date.now()、Math.random() 返回值与调用位置，重开后按序消费并沿用嵌套参数校验。旧任务无日志时无法推回此前的随机值。
  - R03 对照 Pi d5b3de22 `packages/durable/src/codemode/codemode.ts` 的 CodemodeStoreDoc 和 complete()。`examples/services/codemode-durable.c` 通过 Code Mode 插件 read_store / stage_store 回调接入 `pg_durable_codemode_store` 和 `pg_durable_stage_codemode_store`。每个会话独立读取已提交 JSON 对象，旧快照缺失时为空。原生串行执行中，VM 应用增删后暂存完整对象，当前任务的草稿不参与中间检查点。成功时与工具结果和完成状态一次提交，提交后通知监听者。失败、取消或中断丢弃草稿，私有数据不附到模型消息。未配置回调的插件仍使用作用域内存储。
  - R03 按 Pi d5b3de22 的 `packages/durable/src/harness/tool.ts`（`settle`、`startNestedCall`、`NestedCallDoc`）处理工具结果。`durable_exec.c` 在 sink 返回前深拷贝完整消息，after_tool 只替换首个文本块，普通结果与嵌套缓存共用会话消息编解码。子任务与恢复索引一次提交，同键校验工具和 JSON 参数，未完成时沿原检查点恢复。服务层调用 `pg_durable_execute_nested_tool_result` 并将借用消息直接传给 sink。旧接口只返回文本，旧快照只能恢复当时保存的文本和错误标记。
  - R03/R04：`include/pangu/agent/durable.h`、`src/agent/{durable_internal.h,durable_store.c,durable_scheduler.c,durable_exec.c}`，构建为可选库 `PanGu::agent_durable` 与宿主插件 `pg_agent_durable_plugin()`（`pangu.durable` ABI 1）；交付 Memory/JSONL/SQLite 持久存储、requestId 去重接纳、inbox、scheduler、Generation/Tool 阶段、检查点、嵌套调用、实时订阅、父子任务图与子会话原语、`cancel_wait` 与 `cancel_task` 区分、sleep/wake、retry/backoff、崩溃计数 park/retry、缺失定义与版本迁移、错误报告与用量统计。
  - R06/R02 对照 Pi d5b3de22 的 `coding-agent/src/extensions/{codemode,tool-search,mcp}` 和 `core/agent-session.ts`。开启 `PANGU_SERVICES_CODEMODE` 后，CLI 链接 `PanGu::services_codemode`，通过 `pg_agent_app_set_codemode` 注入插件。`src/agent/{app,codemode,resources,session}.c` 按 defaultTools、codemode.mode、CLI 开关和 MCP exposure/toolExposure 组合。插件作用域按应用会话持有，源工具租约和审批包装按运行持有，嵌套调用沿用 Core 的取消、校验及运行钩子。已成功提交的 tool_search 结果 details.loaded 是分支记录，下一轮声明前读取，重开和切换按祖先恢复，reset 截断。兼容旧 CLI，未选择脚本或搜索且无显式 exposure 时仍直接声明 MCP 工具。普通应用脚本 store 随作用域，R03 持久化另见上文。用法见 `examples/agent/README.md`。
  - R06：`include/pangu/agent/runtime.h`、`src/agent/{runtime_internal.h,runtime.c,durable_scheduler.c,resources_internal.h,resources.c,app.c}`、`examples/agent/cli.c`；交付作用域自动撤销的 `pangu.agent.runtime` 注册表（优先级提示片段、before/after 工具包装与钩子、统一工具展示观测、统一 `/name /model /thinking /reset /compact /reload /approve /tasks` 与插件自定义斜杠命令并同时暴露给 TUI/CLI/外部 API、任务定义同步 Durable 与统一任务观测）；同名任务跨作用域重载/回滚按最新存活注册同步到 Durable，仅在最后一个同名注册释放时才真正注销；接入服务层 `pg_resource_bind_tools`，在 `pg_agent_resources_prepare` 与 `request_view` 中按 `defaultTools` / 显式工具选择 / `--no-tools` / `PANGU_UPDATE_TOOLS` 动态替换与资源重载生成一致的工具声明与系统提示词，并在 `pg_agent_resources_release` 随运行结束释放绑定。
- 验证：
  - R06 Linux x86-64 build/code-mode 的 services_mcp 系列 3/3，build/product 关闭 Code Mode 后 agent_cli_mcp 系列 3/3。tests/agent/mcp_refresh.py 使用本地模型、stdio 子进程、HTTP/SSE 与脚本工具，验证在途重复通知、下一轮移除并调用新工具、分页失败保留、再刷新及同会话第二次输入。由传输层交付通知驱动，无空闲后台轮询。
  - Linux x86-64 build/code-mode 的 ctest -R mcp 6/6。tests/agent/mcp_oauth.py 覆盖三种禁用配置、DCR 自定义名称、Basic/POST 密钥、CIMD 文档与回调路径、无密钥泄漏、刷新与重开。无 OAuth 宏的 HTTP CLI 语法检查通过。
  - Linux x86-64 build/code-mode 下 ctest -R 'mcp|codemode_parallel' 7/7。tests/agent/mcp_oauth.py 用实际 CLI、本地授权服务器和模拟浏览器验证禁用项、动态注册、PKCE、错误路径与 Host、401 刷新、重开复用、文件权限及 SIGINT 释放固定端口。R03 --parallel 已通过双后端逆序回放与单次副作用验收。
  - R06/R02 Linux x86-64 `python3 tools/integration/check.py agent --build-dir build/code-mode --parallel 4` 28/28，nm 确认 CLI 包含 pg_mcp_oauth_plugin 和 pg_codemode_plugin。新增 `tests/agent/codemode_cli.py` 用本地 HTTP 模型和实际 MCP 子进程覆盖 JSONL/SQLite 搜索、声明、调用、重开、分支、隐藏工具、审批拒绝、SIGINT 和 --no-tools。`tests/agent/codemode.c` 单独验证外层允许后内层拒绝、允许和取消。关闭选项的 build/product CLI 重开、选项与 MCP 3/3，未链接 Code Mode。本批未调用真实模型或重验其他平台。
  - R03 Linux x86-64 在 build/code-mode 执行 ctest -R 'durable|codemode' 7/7，含 codemode-durable.py --replay 双后端重开、外部写入一次及 store 恢复。其他平台本批未测。
  - R03 Linux x86-64 在 `build/code-mode` 运行 `tools/integration/check.py`，agent 24/24、services 21/21。`tests/agent/durable_r03.c` 覆盖富内容与嵌套重放、会话隔离、工具错误、钩子拒绝、主动取消、任务取消、暂存时强制保存其他快照和结果提交后立即退出。`python3 tests/services/codemode-durable.py build/code-mode/src/services/codemode/pangu_services_codemode_durable --store` 两后端均 store restored=1，嵌套副作用仅发生一次。该检查已加入集成测试。本次未重验其他平台或真模型。
  - Linux x86-64/GCC Debug 下 `python3 tools/integration/check.py agent --build-dir build/product --parallel 4` 通过 24/24。新增 `agent_model_resume`（`tests/agent/model_resume.c`）覆盖 JSONL、SQLite、只读重开、压缩、末尾失败、分支切换、重新注册和协议切换。`agent_resume_without_router` 复用 `python3 tests/services/catalog-session.py build/product/src/services/pangu_services_catalog_session_test --resume-without-router`，重开选择 `second/shared`，本地服务器收到 `/second/chat/completions`，返回状态 0。
  - `integration_product` 和 `integration_service_{resource_session,catalog_session,catalog_cli,extension_session}` 通过 5/5。本轮使用确定性模型和本地协议服务，未请求真实账号。
  - Android ARM64 NDK 交叉编译 `cmake --build build/android-agent-arm64 --target pangu_agent pangu_agent_app --parallel 4` 通过。
  - R02 既有真模型验收在 Linux x86-64 的真实 PTY 中完成 DeepSeek 调用 `read`、TUI 渲染和正常退出。CLI 和 TUI 重开均恢复 6 条持久记录，凭据未写入会话文件。
- 差异/阻断：
  - 启用 CIMD 需要宿主发布对应 HTTPS 文档。未验证线上文档托管、真实账户、桌面浏览器及其他平台。
  - Linux x86-64 的专项及本次相关集成验证已通过。Android ARM64 已交叉编译，移动端嵌入实跑与 Windows、macOS 宿主验收仍归 R07。
  - 独立 `build/agent` 目录配置需 `PKG_CONFIG_PATH=<repo>/build/libgit2-prefix/lib/pkgconfig` 以满足 `services` 侧 `libgit2>=1.8` 依赖要求。
- 下一交付：R07 跨平台实跑验收，MCP OAuth 非 POSIX 宿主需另接浏览器、回环监听和私密存储适配。
