# PanGu

PanGu 是以 C17 为主体的通用 AI Agent。开发者可以单独使用执行内核，用户可以安装基于同一内核的完整产品。

## 产品定位与边界

- **PanGu Core 面向二次开发。** 保持 Pi 风格的最小 Agent 循环，负责消息、状态、模型与工具调用、流式事件、队列、取消和钩子。宿主通过公开 C ABI 注入能力，无需安装或初始化 PanGu Agent、插件宿主、会话存储或 TUI。
- **PanGu Agent 面向最终用户。** 它是 Core 的实际消费者。目标是让用户像使用 Codex、Claude Code 或 Cursor 一样，安装后配置模型即可开展工作。追求低资源占用、快速响应和跨设备嵌入。产品层实行“一切皆插件、皆模块”，包括默认实现。小型宿主管理组合和生命周期，用户无需自行组装插件。
- **PanGu TUI 是首个交互窗口。** 它负责终端输入、显示、焦点与交互，通过公共会话、命令和事件接口连接 Agent。无界面宿主应能独立运行，未来桌面、移动端、IDE 等入口可复用同一 Agent。

### 盘古如何取舍

**先看盘古的用户要完成什么，再决定向上游学什么。** 我们从 Pi 学习最小执行循环，从 DeepSeek Harness 和 Cordis 学习能力组合。每次采用一种设计，都要能说明它给盘古的使用者带来什么价值，以及谁承担它的依赖和运行成本。

例如，开发板上的宿主可能只需要接收指令、调用一个工具并回传结果。它应当能保留与桌面端一致的取消和工具调用语义，同时自行提供时钟与模型传输。桌面用户安装默认产品后应能直接使用文件工具和会话恢复。两种使用方式共享内核，各自只承担所选能力的成本。

上游已有的好方案可以直接沿用。遇到目标不同的地方，盘古可以改进实现、调整交互，或提供上游没有的能力。取舍依据是实际用户任务、公开契约、可替换性和目标设备上的测量结果。

### 当前实现与目标的距离

根构建默认只选择 Core。[独立嵌入示例](examples/core/embed.c) 可注入模型与工具，纯文本组合可进一步移除 JSON 和代理实现。[应用启动和重开](src/agent/app.c) 按服务选择执行驱动、存储和压缩策略。[CLI](examples/agent/cli.c) 通过组合安装资源、工具、模型和会话能力。[产品组合](examples/agent/product.c) 选择内置或外部提供者。MCP 聚合在插件作用域中安装，呈现可通过通用接口替换，Durable 可显式选作会话驱动。宿主仍负责会话提交、审批、取消和插件生命周期。

“轻、快”分别测独立 Core、嵌入 Agent 和完整产品的 Release 安装依赖、启动、首个本地事件、空闲与峰值资源、长会话和并发开销。模型服务延迟单列。当前长会话模拟测试发现累计耗时增长偏快，需复测定位。

“具备条件的设备”按**设备、交付组合、工作负载**共同定义。测试前公布架构与工具链、系统或宿主提供的时间与内存接口、模型传输、可用 Flash/磁盘、RAM、堆栈和时延预算。小板可由宿主转发模型请求，板上必须实际运行所声明的循环和工具。本地推理另计。通过 Core 不等于通过完整 Agent，模拟器、交叉编译和实机结果分别记录。当前不承诺任意 MCU、裸机或 RTOS 可用。具体设备和压力场景见 [Core 与集成验收](docs/Core-TODO.md)。

## 默认能力与插件组合目标

默认组合提供模型接入与切换、会话保存/重开与会话树、上下文压缩、输入编辑、工具执行、扩展管理、skills/提示模板及 MCP。文件与命令工具随产品提供，用户配置模型后即可使用，并可按用途选择工具。

模型提供者与认证、工具与执行环境、配置、会话存储、压缩、提示资源、命令、执行驱动和 TUI 接入均通过插件注册。计划模式、子 Agent 的组织方式和领域工作流由用户选择的插件组合表达。Durable 的检查点、恢复和任务调度作为可选择的持久执行插件交付，同一个 Agent 和 TUI 消费其能力。

构建和安装按组合选择模块；运行时按配置启用。默认组合的依赖闭包、可选插件的安装体积和启用后的资源占用分别测量。

## 实现方式

直接查阅参考实现、调用者与测试，明确采用的行为及适用条件，再选择适合原生环境的数据结构和所有权。PanGu 使用自己的身份、`.pangu` 配置和数据格式，提示词中的产品名、路径和入口适配 PanGu。

| 来源 | 采用内容 | 本地入口 |
|---|---|---|
| Pi agent-core | 最小循环、状态、事件、队列和工具执行语义 | `references/pi/packages/agent/` |
| Pi pi-ai | 模型协议、流式内容、用量、认证与模型能力 | `references/pi/packages/ai/` |
| Pi Coding Agent | 工具、会话操作、配置、提示资源、扩展和终端工作流 | `references/pi/packages/coding-agent/` |
| Pi Durable | 提交与可见性、存储重开、任务/调度、Generation/Tool、恢复、分支和压缩 | `references/pi/packages/durable/`，依赖语义查 `packages/chord/` |
| DeepSeek Harness / Cordis | 服务注入、作用域、可替换循环、插件组合、生命周期和卸载清理 | `references/deepseek-harness/docs/architecture.zh.md`、`references/cordis/packages/core/` |
| Pi TUI | 渲染、输入、组件和交互的主要行为 | `references/pi/packages/tui/`、`packages/coding-agent/src/modes/` |
| Grok Build / Codex / Claude Code | 简单易上手的布局、输入反馈、工具展示和操作体验 | `references/grok-build/`、`references/codex/codex-rs/tui/`、`references/Claude-Code/src/` |

Core 提供独立循环和可组合的执行能力。Agent 通过插件安装 Core 驱动；持久执行驱动移植 Durable 的阶段、检查点和调度，复用公共消息、模型、工具与事件能力。持久化及恢复属于 Agent。两种驱动共享能力接口，由会话组合选择。

插件宿主保持小型：负责加载、服务注入、作用域、事件与生命周期。Core 库由执行驱动插件调用，Core 的独立嵌入接口保持可用。插件边界按可替换能力与生命周期划分，内部函数按模块组织。原生插件采用版本化 C 接口，静态注册和动态加载采用相同的生命周期；插件分发适配目标平台/架构，扩展 API 面向 PanGu。

## 技术栈与性能

- Core、Services、Agent 和 TUI 均以 **C17** 构建，公开接口使用 C ABI。完整产品和安装版 SDK 均无需 C++ 编译器。[ESP32 示例](examples/core/esp32/README.md) 通过 ESP-IDF 的 UART 和 FreeRTOS 接口运行 C 宿主。
- CMake + CTest 管理构建与测试，依赖固定版本及许可证。依赖按实际模块链接，Core 可单独构建和安装。
- JSON 优先采用 [yyjson](https://github.com/ibireme/yyjson)；HTTP/TLS 采用 [libcurl](https://curl.se/libcurl/)；事件、进程和文件平台能力采用 [libuv](https://docs.libuv.org/)；持久存储采用 [SQLite](https://www.sqlite.org/)。按实际消费者引入。Unicode、Schema、代码执行等能力同样复用成熟实现。
- 性能按完整依赖计算：分发/安装体积、启动时间、空闲与运行内存、空闲 CPU、流式处理和多会话开销。固定场景分别测 Core、Agent、TUI，与采用的 Pi 快照对照；记录工具、输入、平台、编译选项和实测结果。
- 消息与队列按实际数据增长；资源策略由宿主配置。使用事件驱动、增量处理、必要的背压及及时释放，依据分析结果优化热点。

## 多平台

开发板测试优先使用目标实板。实板不可用时，使用匹配的虚拟板继续验证，单独归档结果。板载外设、功耗和真实硬件时延等项目留待实板补测。

[QEMU 与 Buildroot 虚拟板](tools/integration/boards/README.md) 提供 ARMv7 和 AArch64 单核 Linux 配置。256、128、64、32 MiB 各三次冷启动的[串口验收结果](docs/measurements/p1-qemu-linux.json)仅覆盖精简 CLI、确定性 Agent、网络和持久会话。另有 [256 MiB 完整产品实测](docs/measurements/p1-full-qemu-linux.json)，覆盖两种架构的默认 Release Agent、TUI、真实模型和文件工具。两端空闲 CPU 超出原预算，实板仍待测。

共享 C 源码、C ABI 和同一构建系统，系统差异集中到有实际调用者的平台适配中。

| 目标 | 同步开发与验收内容 |
|---|---|
| Linux x86-64、Windows x86-64、macOS ARM64 | Core、Agent、TUI 的构建与行为测试；终端、路径、进程取消和插件加载实跑 |
| Android ARM64、iOS ARM64 | Core/Agent 的库构建、嵌入示例和宿主能力接入；使用对应 SDK 与运行环境验证 |

移动系统的文件、后台执行和进程权限由宿主提供；插件静态组合适配平台分发规则。平台能力可查询，缺失能力返回明确诊断。每个执行批次维护同一套源码和目标配置，结果区分编译、自动测试与人工交互验证。可移植性通过实际目标证明。

Linux 上设置 `ANDROID_NDK_HOME` 后，可用 QEMU 用户态执行 Android ARM64 的
静态 Core 测试和安装版消费者。该路径覆盖 NDK ABI 与嵌入调用，应用沙盒和
生命周期仍需 Android 宿主验证。

```sh
cmake -S . -B build/c06-android-qemu -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/toolchains/android-arm64.cmake" \
  -DCMAKE_CROSSCOMPILING_EMULATOR="$(command -v qemu-aarch64)" \
  -DCMAKE_EXE_LINKER_FLAGS=-static -DPANGU_BUILD_TUI=OFF -DBUILD_TESTING=ON
cmake --build build/c06-android-qemu --parallel 3
ctest --test-dir build/c06-android-qemu -L core --output-on-failure
```

### Android 应用宿主验收

在 Linux 上用 JDK 21、SDK 36、Build Tools 36.0.0 和 NDK 28.2.13676358，
运行 `bash tests/integration/android-host/build.sh`。配置 `ANDROID_HOME`、
`ANDROID_NDK_HOME` 和 `ANDROID_DEPS`。后者默认指向 `build/android-deps`，
需要 `uv/`、`utf8proc/` 源码和目标 ARM64 的 `prefix/include/sqlite3.h`、
`prefix/lib/libsqlite3.a`。产物为 `build/c06-android-host/sessioncheck.apk`。
脚本只构建并签名，使用一次性调试密钥。不同构建的签名不兼容。

应用不申请网络权限。首次启动在私有目录验证 JSONL 和 SQLite 的工具取消、
会话恢复和持久写入。结束进程后再次启动会只读核对保存的回复。
在已安装的测试设备上，使用以下命令检查两个阶段，每次等界面显示通过后读取回执。

```sh
adb shell am start -W -n org.pangu.coreacceptance/.SessionCheck
adb shell run-as org.pangu.coreacceptance cat files/created
adb shell am force-stop org.pangu.coreacceptance
adb shell am start -W -n org.pangu.coreacceptance/.SessionCheck --ez reopen true
adb shell run-as org.pangu.coreacceptance cat files/reopened
```

## 开发入口

开发规范与模块归属见 [AGENTS.md](AGENTS.md)。上轮功能验收记录保留。当前架构与设备验收分别见 [Core 与集成](docs/Core-TODO.md)、[Agent 运行](docs/Agent运行-TODO.md)、[Agent 服务](docs/Agent服务-TODO.md)、[TUI](docs/TUI-TODO.md)。[macOS 实机补测](docs/macOS实机补测.md) 单独跟踪。

## 参考快照

| 项目 | 初始采用提交 |
|---|---|
| Pi | `d5b3de22d0e24a3e9c38a9410d3329b099717283` |
| DeepSeek Harness | `22ddee3792402c3e70ec5f86a63c3e3e895a2f60` |
| Cordis | `df4431eb43086bd1f8263a0e8c03e9b7c5233b68` |
| Grok Build | `2bdd1d6a6369de0e8c68132ea4539e9abd9e14a8` |
| Codex | `8dd6099e265f14b80cb1b3fcf10c29a12bb6b23d` |
| Claude Code 参考源码 | `b78dd22a091b717c8938ab98c736bc04825a8ee8` |

批次沿采用快照实现，集成时检查上游必要修复并更新采用记录。来源署名和许可证随移植模块保留，第三方许可按实际文件核对。

## Core 嵌入接口交接

当前公共契约与可运行宿主示例见 [Core embedding](examples/core/README.md)。
运行层从 `loop.h` 驱动，服务层注入模型/工具/校验器，呈现层通过 `state.h`
订阅与排队；回调线程、借用数据和销毁屏障以公开头文件为准。
在新构建目录中执行以下命令即可安装独立 SDK。已有 CMake 缓存保留原先显式选择的模块。

```sh
cmake -S . -B build/sdk-core -DCMAKE_BUILD_TYPE=Release
cmake --build build/sdk-core
cmake --install build/sdk-core --prefix "$PWD/build/sdk-core-prefix" --component Core
```

只处理文本时，在另一构建目录加 `-DPANGU_CORE_TEXT_ONLY=ON`。使用相同的 `find_package(PanGuCore CONFIG REQUIRED)` 和 `PanGu::core`，该目标导出同名编译宏。此组合仅接受文本块，不支持工具、JSON 载荷转换或代理。需要工具时用默认 Core 保留工具声明和 JSON 参数校验。可选 HTTP 代理通过 `PANGU_BUILD_PROXY_HTTP` 构建独立的 `PanGuProxyHTTP` 包。

在 Linux 上运行 `bash tools/integration/clean-sdk.sh`，可在一次性 Ubuntu 容器中只安装 C 工具链和构建工具，验证两个 Core 安装包。随后脚本添加 libuv、utf8proc 的开发包和 pkg-config，检查系统里没有 SQLite 头文件或库，再验证精简 Agent。首次运行需要访问 Docker 镜像和发行版软件源。

## Agent SDK 安装

在根构建中启用 `PANGU_BUILD_AGENT=ON`，构建后使用
`cmake --install build/product --prefix "$PWD/build/sdk"` 安装库、头文件及
`bin/pangu_agent_cli`。外部 C 项目以安装目录设置 `CMAKE_PREFIX_PATH`，调用
`find_package(PanGuAgent CONFIG REQUIRED)`，链接 `PanGu::agent_app`（宿主组合）
或 `PanGu::agent`（会话库）。实际调用示例与安装验收见
[独立 C 消费者](tests/integration/agent-consumer/main.c)。

### 选择 Agent 组合

CLI 文件会话使用增量 JSONL。执行 `pangu_agent_cli create chat.jsonl --demo hello`，再用 `pangu_agent_cli open chat.jsonl --demo again` 续写。SQLite 构建可在两次调用中指定 `--sqlite`。两种后端只接受从版本序号 0 开始的连续增量日志，不读取或迁移旧完整快照及检查点文件。

第三方会话存储使用 `PG_STORAGE_ABI` 2。open 返回有序日志，append 原子提交一条记录，close 释放句柄。旧插件须更新并重新编译。

- 完整终端产品同时启用 `PANGU_BUILD_AGENT=ON` 和 `PANGU_BUILD_TUI=ON`。
- 精简宿主使用 `PANGU_BUILD_AGENT=ON`、`PANGU_SERVICES_HOST_ONLY=ON`、`PANGU_AGENT_SQLITE=OFF` 和 `PANGU_AGENT_PI_COMPACTION=OFF`。保留内存、JSONL、服务注册和审批，依赖 libuv 与 utf8proc。模型与工具由宿主注入。精简宿主如需动态库，另设 `PANGU_SERVICES_DYNAMIC=ON`。启用 Pi 压缩时可以单独构建 `pangu_agent_pi_compaction` 目标，安装时其对象随会话库交付。
- `pg_agent_app_open` 保留默认选择。要显式替换，调用 `pg_agent_app_defaults_v2` 填充 `PG_APP_DEFAULT_COUNT_V2` 个组件（旧版三槽接口仍保留），替换对应槽后调用 `pg_agent_app_open_composed`。显式组合缺驱动或存储会失败，缺压缩服务则关闭压缩。切换文件用 `pg_agent_app_switch`，失败保留原会话。见[外部驱动](tests/integration/agent-consumer/driver.c)、[存储](tests/agent/storage_provider.c)和[窗口压缩](tests/agent/compaction_plugin.c)。
- 在完整构建中可独立关闭 `PANGU_SERVICES_MODELS`、`PANGU_SERVICES_TOOLS`、`PANGU_SERVICES_SCHEMA`、`PANGU_SERVICES_MCP`（stdio）、`PANGU_SERVICES_MCP_HTTP`、`PANGU_SERVICES_DYNAMIC`、`PANGU_SERVICES_RESOURCES`。关闭 `PANGU_SERVICES_NETWORK` 同时关闭网络模型和 MCP HTTP。关闭资源发现后仍可用 `PanGu::services_snapshot` 构造快照和展开模板，无需 Git 和 YAML。若也不需要快照，另设 `PANGU_SERVICES_SNAPSHOT=OFF`。
- 支持动态加载的 CLI 可指定 `--driver-plugin PATH`、`--storage-plugin PATH`、`--compaction-plugin PATH`、`--model-plugin PATH`、`--tools-plugin PATH`、`--resources-plugin PATH`、`--classifier-plugin PATH`，也可用 `--no-compaction` 或 `--no-classifier` 关闭对应能力。仅传入明确受信的本地原生库，加载会执行本机代码。每次启动重新选择，路径相对 `--cwd`。指定的库必须提供对应 ABI，加载失败会停止启动。`--plugin` 仍用于会话创建后加载扩展。

- 自定义呈现可用 `--tui-demo --view-plugin PATH` 或 `--tui --view-plugin PATH`，即使没有构建内置 TUI。外部 Code Mode 使用 `--codemode-plugin PATH`，在首次执行时接收 `pg_codemode_config`。启用 `PANGU_AGENT_CODEMODE_ADAPTER` 可在没有 QuickJS 的情况下接入第三方实现。上述原生代码都需显式信任。示例见[安装消费者](tests/integration/agent-consumer)。
- Linux 下运行 `python3 tools/integration/check_modules.py`，逐组安装到新目录，检查 CLI 和 SDK 的链接与替换行为。可传入 `git stdio http static` 等组合名限定本次验证。网络开关只控制 PanGu 的网络提供者。带 HTTPS 的 libgit2 会传递引入 TLS，要求完全移除时可使用 `offline` 组合，或选用关闭 HTTPS 的 libgit2。运行 `schema-full schema schema-no-xml` 可检查启用和关闭校验器、无 XML 时的直接及间接依赖。Bedrock STS 优先使用 Expat 2.4+，回退到未启用 ICU 的 libxml2。

需要持久执行时，在根构建配置中加 `-DPANGU_INSTALL_DURABLE=ON`。安装后链接
`PanGu::agent_durable`，由宿主通过 `pg_plugin_install` 注册 `pg_agent_durable_plugin()`，
并获取 `PG_DURABLE_SERVICE`。注册和崩溃恢复示例见
[R03 用例](tests/agent/durable_r03.c)。该选项默认关闭。启用后使用 `--tasks-db FILE --durable-driver` 选择持久驱动，重开时使用同一对会话与任务文件。只指定任务库不会切换驱动。该驱动要求持久会话。它在生成前及工具批次后消费 steering，整轮结算后消费 follow-up。两种队列均支持逐条和整批投递、运行中入队，消费进度与会话历史一起提交。自定义 `prepare_next_turn_update` 时由回调管理队列，不与内置队列混用。进程中断后不自动重放结果未知的非幂等工具，见[崩溃恢复测试](tests/agent/durable_driver.c)。切换组合时请使用独立安装目录，避免旧归档残留。

Linux 上可用下面的测试验证第三方存储在虚拟机断电后的恢复。先在 `build/p0dynamic` 构建启用动态加载的精简宿主并运行 `integration_installed_agent`。脚本只把已安装 CLI、测试插件和运行依赖复制到临时目录，虚拟机使用独立的内存磁盘。运行阶段无需联网。

```sh
docker build -t pangu-p0vm - < tools/integration/storage-vm.Dockerfile
bash tools/integration/storage-vm.sh build/p0dynamic/installed-agent-consumer
```

测试在半写入、临时文件同步、重命名、目录同步四个时点杀死虚拟机，丢弃未同步块，再次引导并检查旧记录、队列和后续写入。重命名后至目录同步前允许旧版或新版完整快照。目录同步后必须看到新版。该测试只覆盖虚拟块设备和 ext4，不代表物理介质的掉电保证。

在 Linux Release 组合上设置 `PANGU_BUILD_PROFILES=ON`，可对照默认驱动与 Durable。
两个测量宿主使用同一累计流模型，校验每轮最终消息和存储重开。多会话场景同时
保留 32 个实例并顺序运行。进程 CPU 包括启动与重开，工作耗时包含持久提交。

```sh
cmake --build build/product --target pangu_agent_profile pangu_durable_profile
for driver in agent durable; do
  python3 tools/integration/profile_agent.py --driver "$driver" --repeats 5 \
    --native "build/product/pangu_${driver}_profile" --output "build/product/${driver}.json"
done
```

该包发现 Core、Services、SQLite、libuv 和 utf8proc；Agent app 自动选入服务宿主。
关闭 `PANGU_BUILD_TUI` 后 SDK 与 CLI 的确定性模型保存重开仍可用。
当前 CLI 组合另链接模型、文件工具及 C17 Schema 校验器，正则使用 PCRE2-8；
外部 SDK 示例仅启用 C 语言。系统依赖需由目标环境提供，安装不复制系统动态库。

Linux 上可用 `python3 tools/integration/profile_read.py --help` 查看安装版 PTY 对照参数。
`--default-cli` 与 `--code-cli` 分别指向关闭和启用 `PANGU_SERVICES_CODEMODE` 的
Release 安装版，`--node` 与 `--pi-cli` 指向固定 Pi 快照的运行时与已安装 JS 入口。
脚本轮换三种宿主，使用本地 SSE 和临时目录，核对工具回送、终端恢复和重开，
将原始样本、中位数和输入哈希保存到 `--output`。不需要模型凭据。

## TUI SDK 安装

启用 `PANGU_BUILD_TUI=ON` 的根构建安装后，外部 C 工程使用
`find_package(PanGuTUI CONFIG REQUIRED)` 并链接 `PanGu::tui`，获得终端、编辑器、
输入缓冲与聊天视图；其链接闭包为 libuv、utf8proc 和平台线程库。
需要会话呈现插件时同时启用 Agent，并使用
`find_package(PanGuTUIPresentation CONFIG REQUIRED)` 与 `PanGu::tui_plugin`。
两种实际调用见 [安装消费者](tests/integration/tui-consumer)，包含真实终端输入、
回复、退出、终端模式恢复和呈现插件的会话重开。当前这些运行验证在 Linux 完成。

## 当前可运行集成入口

Linux 开发组合可通过 `python3 tools/integration/check.py all --build-dir build/product` 配置并验证 Core、服务、Agent、TUI 和跨层场景。`PANGU_BUILD_SERVICES`、`PANGU_BUILD_AGENT` 是独立组合开关；Core 专项关闭它们和 TUI，保持基础依赖闭包。

确定性会话演示：`build/product/src/agent/pangu_agent_cli create build/product/demo.jsonl --demo "hello"`；重开用 `open build/product/demo.jsonl`，终端交互演示用 `open build/product/demo.jsonl --tui-demo`。这些入口明确使用确定性模型，不代表真模型产品验收。跨层 `integration_product` 则通过本地 HTTP 模型协议、实际文件工具和 JSONL/SQLite 完成结果回送、取消复用及保存重开。生产 Schema 能力使用 [C17 校验器](src/services/schema.c)、yyjson 和 PCRE2，保留公开 C ABI；依赖版本/许可见 `deps/README.md`。

当前 CLI/TUI 真模型工具闭环已有各角色脱敏验证，会话树/压缩与持久队列已有确定性集成场景；CLI/app 的用户及显式受信项目配置、skill/模板和reload已有离线协议与保存重开验证；交互资源管理、MCP 和 Durable 的集成用例见 tests/integration/。确定性整机与真实模型结果分别记录，不能互相代替。

嵌入宿主可在运行或呈现前调用 `pg_agent_app_set_approval(app, PG_APP_APPROVAL_ASK)` 显式启用工具审批；`PG_APP_APPROVAL_NEVER` 禁止工具执行，默认策略为 disabled。审批经服务插件应答，默认 TUI 提供允许一次、拒绝与取消；会话保存 asked/decided 审计，重开后由宿主重新选择策略。外部 C 调用与两后端验证见 [安装审批消费者](tests/integration/agent-consumer/approval.c)。

CLI 用 `--approval ask` 或 `--approval never` 选择同一策略；`ask` 配合 `--tui` 使用呈现插件应答，没有应答者时工具返回审批 unavailable。安装后的实际 MCP 工具询问、禁止执行及保存重开见 [CLI 安装消费者](tests/integration/agent-consumer/cli.cmake)。

CLI 通过 `--mcp-config file` 加载显式 MCP 配置，可同时组合 stdio 与 Streamable HTTP 服务；HTTP 能力按 `PANGU_SERVICES_MCP_HTTP` 构建选项选择。配置格式、认证头和当前支持边界见 [Agent 示例说明](examples/agent/README.md)。安装 SDK 的 HTTP 工具调用、保存及无服务器重开见 [HTTP 应用消费者](tests/integration/agent-consumer/mcp-http.c)。

Linux 上可用 `python3 tools/integration/check_modules.py schema-full schema schema-no-xml` 检查安装版的链接和裁剪。校验器对照见 [Linux 原始测量](docs/measurements/schema-c17-linux.json)。同一份 [校验基准](tests/integration/profile-schema.c) 分别链接前后两版 SDK，生成两个可执行文件，再运行 `python3 tools/integration/profile_schema.py OLD NEW result.json`。每组交替运行 11 对，每次校验 10000 次。整机另测 `profile_product.py`、`profile_read.py` 和 `profile_agent.py`。

## 重装恢复

```sh
git clone https://github.com/xu-yuanhao/PanGu.git
cd PanGu
python3 tools/restore-references.py
```

参考仓库不随主仓库提交；真实来源、固定提交及 Grok `SOURCE_REV` 见
`tools/references.json`。恢复脚本不会覆盖已有不同提交或有修改的参考目录。
Bun 摘录按固定上游文件与 SHA-256 恢复，PR/commit API 元数据重新下载；
原 API 响应的字节格式和 PR 当前状态不属于固定源码。参考工作区未发现本地修改，
Bun 五份源码已与固定上游逐字节核对。

构建需要 C17、CMake、pkg-config；默认服务的 Schema 校验另需启用 Unicode 的 libpcre2-8 10.42+。
系统开发依赖见 [依赖清单](deps/README.md)（curl、libuv、SQLite、utf8proc、
libgit2、libyaml、Expat；图片和溢出分类按组合选择）。回归工具需要 Python 3，
Pi 差分另需支持原生 TypeScript 的 Node.js/npm；运行
`python3 tools/integration/prepare_pi_diff.py`（完整入口另加 `--full-runtime`）
重建隔离依赖。Android 库编译另需 NDK，其他平台按 `cmake/` 工具链配置。
安装版 SDK 消费者可用 `CMAKE_PREFIX_PATH` 传入 SDK 及依赖前缀；
依赖的 `.pc` 文件不在默认搜索目录时，用 `PKG_CONFIG_PATH` 指定。静态
Services 安装包仅查找构建时启用的私有可选依赖，不写入构建机的依赖路径。

凭据不在 Git 中，从独立私密备份恢复 `.private/`，设置目录 700、文件 600，
按原说明注入进程环境。不要将私密备份或真实用户会话加入公开仓库。
`build/` 是可再生成目录；历史测量 JSON 中的构建路径仅记录当时环境，
清理后不保证仍存在。已有测量与验收结果只对应注明的源码点；
工具的 `sampling` 可声明 JSON Schema 的 prefer/require 或 Lark/Regex 语法，
并通过 Core 请求、代理与会话记录传递；旧布尔输入仍可用。原生插件需用
ABI 5 头文件重新编译。跨层验证见 [集成测试](tests/integration/)。
