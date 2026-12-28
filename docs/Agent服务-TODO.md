# Agent服务｜产品定位验收

以 `95ae222` 为审查基线。按 [开发规则](../AGENTS.md) 逐组交付，来源版本见 [参考快照](../README.md#参考快照)。每项须满足下列全部条件和公共验收底线。

**盘古的取舍**　沿用 Harness 与 Cordis 的服务注入、作用域和副作用清理语义。按目标设备选择静态注册或动态加载，验证两条路径的依赖选择、失败回滚和资源释放。仅支持静态链接的宿主也应能组合插件。

## S09 可配置的插件组合

- [ ] 复用现有作用域、服务租约和插件依赖，提供通用组合加载入口。允许选择提供者、配置、依赖和静态注册，产品默认选择由 R11 接入。

**验收**　同一宿主读取两套组合，外部模型和工具替换内置实现并实际完成往返。静态注册与允许动态加载的平台共享 ABI 和生命周期。缺依赖、循环、冲突、错误版本、非法配置均定位到具体插件，失败回滚且不影响原组合。可选缺失保留无关功能。未受信项目不能通过配置自动加载原生代码。

## S10 默认能力与第三方替换

- [ ] 逐项检查模型、认证、工具、执行环境、资源、提示模板、扩展、命令、MCP 和审批，按消费者补齐服务选择与注销。交给 R11 的默认组合保留首次使用路径。

**验收**　为每项列出公开注册点、真实消费者、替代提供者、缺失行为和释放检查。安装 SDK 的外部插件通过配置接入，验证切换模型、文件读写、命令取消、模板与技能重载、MCP 调用和审批拒绝无副作用。测试缺凭据和无效配置诊断，真实模型另验工具结果回送，输出脱敏。

## S11 卸载与在途操作

- [ ] 验证 `pg_service_acquire`、`pg_scope_dispose` 和动态库卸载边界，修复泄漏、悬空回调、重载竞争和失败回滚。

**验收**　用同步屏障控制模型流、子进程、MCP、订阅和依赖租约。在执行中取消、卸载、重载和关闭，停止新获取，按契约等待在途释放，再卸载代码。检查逆序清理、子进程回收、监听器和命令消失、资源只释放一次。重复安装和失败注入无死锁、泄漏或旧回调。

## S12 服务依赖裁剪

- [ ] 按能力拆分构建和安装依赖，给 C10 提供版本、许可、链接目标和各组合依赖清单。

**验收**　在缺少相应开发包的环境分别构建静态最小宿主、无网络、无 Git、无 MCP 和无 Schema 桥接组合。用宿主注入的离线模型和工具完成循环。核对安装导出和链接闭包，未选能力不强制引入专属依赖，保留能力仍满足校验、安全与错误契约。完整组合再跑协议与动态加载回归。

## 当前交接
- S12 校验器。外部 SDK、文件工具、MCP 与 Code Mode 仍使用 `PanGu::services_schema`。保留 Pi d5b3de22 的 `validation.ts` 参数转换路径和 C ABI，`schema.c` 用 yyjson 0.12.0 与 PCRE2-8 10.42+ 实现 Draft-7，引用只在提交文档内解析。WJElement c5495a2 的 schema.c 仅识别到 Draft-4，libfyjs 58cf30b 的 configure.ac 另需 libfyaml 和 PCRE1。保留错误状态、回调和点分路径，错误描述不保证逐字一致。单次校验最多 256 层、100 万次规则与相等性访问。旧校验器及其第三方头文件已移除，构建和安装仅提供这一个实现。
- S12 验证。Linux Release 用 `PANGU_DRAFT7_TEST_DIR` 指向 JSON-Schema-Test-Suite 245a45ab 的 tests/draft7，900 项离线结果和 27 项外部引用拒绝均与原实现相同。ASan/UBSan 同组通过。扩展探测另有 120 个可选样例，31 个结果更符合样例，4 个 content 与 2 个跨版本引用仍同旧版。date、time、date-time、ipv4 225 个场景与旧版相同，4 个年份边界沿用旧行为。Windows、Apple、Android 和实板本轮未验证。下一交付继续 S12 安装组合跨平台核查。
- P1 [模型协议与编解码](measurements/p1-wire-codec-local.json)。Pi d5b3de22 api/openai-prompt-cache.ts 的 64 码点限制由 Responses 与 Azure 共享，已校验 JSON 上使用 utf8proc。模型 SSE 用 memchr 定位 CR/LF，分块检查取消，保留跨回调 CRLF、多行和 Pi 语义。浏览器登录、MCP OAuth、Vertex 共用 OpenSSL Base64URL，Vertex 直接写入目标缓冲。Bedrock 保留单块严格校验与独立填充，大块使用 EVP，小块、无 OpenSSL 或运行库缺失走可移植路径。Codex 路由声明兼容两套字母表，QuickJS 隔离环境和独立 TUI 不硬依赖 OpenSSL，保留原有处理。
- Linux 直接链接、延迟加载、禁用 OpenSSL 适配的模型测试均通过。tests/services/deepseek 覆盖分块重放、嵌入零、非法填充、空白、Unicode 截断与工具回调。Linux ASan/UBSan 和 ARM32/64 QEMU 用户态分别对两条编解码路径各做 2 万组差异检查。Linux 64 KiB Base64 往返中位 CPU 899.81→111.06 µs；SSE 4096 字节分包仅计行解析 74.33→1.42 µs。Windows 服务、Apple、移动平台及真模型待验。
- P1 复用 src/byte-search.h。Pi d5b3de22 edit.ts 要求原文唯一，tools.c 从首个命中后一字节继续，发现第二处即拒绝。tests/services/tools.c 覆盖 aaaa 中 aaa 的重叠与失败不改写。Copilot 端点、Anthropic 凭据类型、Pi 与 Bedrock 报错过滤使用相同长度语义，保留各自空密钥规则。[搜索专项](measurements/p1-byte-search-local.json)仅计匹配耗时。
- P1 Bedrock 事件流的帧头和整帧校验优先调用 zlib 1.2.9+ 的 crc32_z。常规构建按静态链接关系导出 SDK 依赖，Linux 延迟加载构建从已加载的 curl 依赖中解析，无符号时保留原 CRC。Linux 三种路径均通过 services_deepseek 的正常、损坏和截断帧用例。回退构建只验证适配器不依赖 zlib，未验证整机无 zlib。见[原始记录](measurements/p1-system-interfaces-local.json)。
- P1 [流式模型接线](measurements/p1-core-append-local.json)。pg_chat_emit 仅对原生首块文本和思考追加调用 pg_chat_forward_append，经模型目录计费层保留 usage 及追加保证。外部快照、结束事件、工具与未知回调继续完整传递。独立链接插桩验证默认 CLI 本地 SSE 1024 × 1024 B，普通和追加全文相同，传入 memcmp 的累计长度 533237821 → 2156605 B。该数字不是物理读盘量或端到端耗时。
- P1 [非聊天模型与 Schema](measurements/p1-lazy-inference-local.json)。沿用 Pi d5b3de22，154 条分类及图像模型的类别及每条六个字段逐字节核对。import-catalog.py 共用字符串池，model-catalog.c 按需发布稳定只读条目，覆盖项仍归配置实例所有，认证和可见性照旧。tests/services/deepseek.c 验证四线程首次访问、全目录元数据与越界。以下是旧 Valijson 桥接版本的历史结果。Linux 两阶段各 118/118。含两项改动时相对重定位 4804 → 3879，ELF 闭包 18213816 B，仍未达到 NullClaw 水平。
- P1 [目录与启动成本](measurements/p1-replay-catalog-local.json)。Pi d5b3de22 的 41 个提供者和 1677 条聊天模型按相邻端点分组，顺序和元数据不变。默认宿主按组查询，配置、账户过滤和 Radius 改变顺序前才分配可写索引。保留全表 at/find 对照和并发发布。以下为替换前的历史测量。Valijson 1.1.3 和 picojson 1.3.0 仅缩小头文件依赖，异常路径保留，避免初始化全局标准流。专用桌面 curl 8.23.0 将 IDN、PSL、Unicode 和 Brotli 所需归档对象私有链接，安装包保留许可。升级需重建。Linux 离线验证 IDNA、公共后缀、Brotli、Zstd、TLS 拒绝与真实加载路径。

- P1 按需网络/加密。`PANGU_SERVICES_CURL_LAZY` 与 `PANGU_SERVICES_CRYPTO_LAZY` 默认关闭，专用 Linux 性能发布构建开启；libcurl 在首次网络使用、libcrypto 在首次加密使用时经 `dlopen` 解析并固定首个提供者。缺失时网络/加密明确失败，`OPENSSL_cleanse` 与 `CRYPTO_memcmp` 保持安全退化实现，不作无操作。`services_lazy_deps` 注入加载失败并验证 64 位 `curl_off_t` setopt 路径，网络/OAuth/MCP/生命周期/产品焦点 11/11，默认直接链接焦点 8/8，当前 static 专用 Release 118/118。`agent_lazy_network_startup` 验证 CLI 帮助不加载网络/加密提供者；安装树无启动 libcurl/libcrypto 依赖，LD_DEBUG 验证实际网络路径解析私有 libcurl。完整闭包测量仍计入按需库。ARM 嵌入式 curl 8.23.0 另用 Linux `getrandom` 服务 curl 通用随机数，并推迟 OpenSSL provider/config 初始化到首次 TLS/crypto；HTTP(S)、WebSocket、认证、代理、HSTS、alt-svc、MIME、TLS、zstd 保留，产品不可达协议不进入嵌入式 libcurl。Codex WebSocket 显式 `ws,wss`；ARM32/ARM64 本地 CA 受信/默认不受信探针均通过。
- P1 历史基线（替换前的静态小型系统库与 Schema 数值路径）。专用 Linux 性能发布构建额外开启 `PANGU_STATIC_SYSTEM_LIBS`，将 libuv、utf8proc、yaml 和 expat 静态链入最终 executable；共享测试模块继续使用共享 libuv，因为发行版静态归档不保证 PIC。Schema 桥接使用精确 binary64 整数位运算，vendored Valijson 的 integer/multipleOf 不再为类型判断调用 libm；产品用 C 链接驱动并静态 libgcc，启动共享对象只剩 libc/loader。`services_schema` 覆盖 `"42.0"`、`1e21`、越界大整数 multipleOf 以及非整数 multipleOf 拒绝，`services_schema_source` 继续与固定 Pi/TypeBox 源差分；static Release 118/118，ASan/UBSan `services_schema` 1/1，动态默认 Release 115/115。该专用构建不删除能力，但静态 yaml/expat/uv/utf8proc 不随发行版共享库自动获得运行时安全更新，发布必须用固定依赖版本重建；通用发行配置保持动态系统库。ARM32/ARM64 性能镜像采用同一小型系统库静态策略并静态选择 libstdc++/libgcc 运行库；启动 loader 只剩 zstd 与 musl loader，完整运行闭包仍计入按需网络、加密、SQLite 与 libgit2。
- P1 资源扫描。ARM 完整组合开启 PANGU_SERVICES_LAZY_GIT2，resource-ignore.c 以匹配器生命周期持有共享库，保留 libgit2 的规则实现。常规和静态构建仍直接链接。Linux 共享库专项通过，坏库不阻断普通 CLI，选择技能扫描明确失败。ARM32/64 256 MiB 虚拟板各三次重载通过，libgit2 保留在安装和依赖计数中。见[本轮数据](measurements/p1-arm-storage.json)。

- C11 ARMv7 和 AArch64 服务已随当前 curl/OpenSSL 延迟初始化完整 CLI/TUI 在 256 MiB 虚拟 Linux 复测。当前镜像同时开启按需 curl/SQLite/libgit2；启动 loader 清单不含 curl/crypto/SQLite/libgit2，但完整运行闭包仍计入。确定性本地 HTTP CLI 实际加载 lazy libcurl，两端三轮完成；OpenSSL 保持共享运行库，但 provider/config 初始化推迟到首次 TLS/crypto。`.private/deepseek.env` 缺失，当前构建未重跑真实 DeepSeek；旧的 DeepSeek 结果只保留在 [历史整机测量](measurements/p1-full-qemu-linux.json)，当前结果见 [ARM curl/OpenSSL 复测](measurements/p1-arm-curl-lazy-2026-12-25.json)。其他模型和实板范围未扩展。

- 当前行为组 S10、S11。静态宿主通过公开的 pg_composition_install 选择和安装组合，pg_agent_app_open_composed 消费相同描述。本批验证实际插件卸载在途操作，结束条件见 S11。
- 来源为 Harness 22ddee3792402c3e70ec5f86a63c3e3e895a2f60 的 packages/core/agent-loop/src/index.ts 注入及注册，Cordis df4431eb43086bd1f8263a0e8c03e9b7c5233b68 的 packages/core/src/fiber.ts 注入及副作用清理。
- 取舍与实现。include/pangu/services/composition.h 和 src/services/composition.c 使用宿主解析的描述符、唯一槽 ID 和显式前置 ID，不根据项目路径自动执行代码。pg_plugin_install 仍持有服务依赖租约。安装期间服务可见，失败按反序撤销新作用域，调用方先释放使用者再销毁组合。失败索引指向输入数组。审批独立为 PanGu::services_approval，PANGU_SERVICES_HOST_ONLY=ON 不构建网络、工具实现、资源或 MCP，默认静态，PANGU_SERVICES_DYNAMIC=ON 可恢复加载。
- Linux x86-64 验证。build/s09mini 关闭 CURL 发现，构建 pangu_check_services 和 pangu_services_approval，ctest -R ^services_ 3/3。tests/services/composition.c 验证两套模型及工具往返、撤销恢复、缺失、冲突、环、ABI、配置失败、静态加载诊断。安装至独立前缀后由独立 CMake 工程仅用 SDK 重跑成功，ldd 为 libuv 和 libc，服务静态库无 uv_dlopen、uv_dlsym、curl 未解析引用。
- 产品接线通过 `pg_native_provider_plugin` 按槽验证显式受信路径和服务 ABI，缺失时撤销。安装测试 `tests/integration/agent-consumer/native-driver.cmake` 以同一 CLI 验证动态驱动、错误提供者、外部模型与工具往返及卸下插件后的离线重开。Linux 完整组合 109/109，精简动态组合 24/24。安装版跨插件组合见 `native-combination.cmake`。
- 盘古服务生命周期契约。pg_scope_on_close 在撤销可见性后、等待租约前通知一次。src/services/scope-stop.h 以原子标志将停止请求传给进程执行、MCP stdio 和 HTTP 的执行线程；只有执行线程取消 Core。仅返回 CANCELLED 会令工具错误进入后续模型轮，故回归直接断言 Core 运行取消。执行环境必须轮询，阻塞用户回调仍需自行返回。
- Linux x86-64 专项。build/s11live 的 services_execution、services_mcp、services_mcp_http 3/3，tests/services/live-module.c 仅使用公开 ABI，装饰宿主提供的真实进程、MCP stdio 和 HTTP 插件。每项除静态场景外重复两轮动态加载，先注入注册后的失败再重装。close-barrier.h 在共享库轮询回调内等待另一线程撤销服务，检查取消时仍持有租约、释放后恰好清理一次、关闭后订阅不可再用及重载。保留进程树、请求取消和原有超时断言。build/s11test 动态宿主 4/4，build/s12offline 4/4。S12 依赖矩阵由集成侧 tools/integration/check_modules.py 验证。
- S10 第三方资源服务。pg_resource_snapshot_create 从调用方配置、最终系统提示和模板列表复制出只读快照。与内置文件扫描分离，绑定工具仅筛选 defaultTools，不向第三方提示追加内置内容。Linux build/s12resources 的 services_snapshot 1/1，验证借用数据被修改、模板展开、绑定结果独立存活及非法 JSON、UTF-8、NUL 和列表输入失败。构造、读取、工具绑定与模板展开由 PanGu::services_snapshot 提供，链接 PanGu::core，PanGu::services_resources 保持传递兼容。build/s12offline 关闭文件资源后 services_snapshot 1/1，ldd 仅 libc。build/s12bare 关闭 PANGU_SERVICES_RESOURCES 与 PANGU_SERVICES_SNAPSHOT 后不再生成快照目标。
- 差异与阻断。Linux 动态装饰插件已覆盖执行工具及两种 MCP 传输。任意不轮询的阻塞回调仍需插件自行实现中断。Windows x64 精简宿主实跑 `services_drain` 模型流动态库 12 轮通过。Windows 的 MCP 与子进程动态卸载、macOS、Android、iOS、小板及真实模型未在此专项验收。
- 下一交付为跨平台动态插件整机重载联测，C10 复核安装依赖。
