# C04 公开导出与代理请求覆盖

当前行为组涵盖 C04 公开导出、代理请求和响应、独立嵌入以及跨层消息保存重开。

来源：只读 Pi `d5b3de22d0e24a3e9c38a9410d3329b099717283`（本轮 `git -C references/pi rev-parse HEAD` 一致）。入口 `packages/agent/src/index.ts`，直接展开 `agent.ts`、`agent-loop.ts`、`proxy.ts`、`types.ts`，以及显式 `stream-fn.ts:setDefaultStreamFn`。wire 数据类型查 `packages/ai/src/types.ts`。直接测试 `agent/test/{agent,agent-loop,proxy}.test.ts`。Pi MIT 许可沿用仓库记录。

## 全部导出归属

以下为源码导出清点与现有真实消费者位置；“已有消费者”不是声明每一个 TS 类型的每一种组合已完成差分。

| 导出 | C 适配与实际消费者 |
|---|---|
| Agent；AgentOptions、AgentInitialState | state.h/loop.h；state.c 的 streaming_busy、continuation_startup、settlement_barrier、legacy_hooks；loop.c 请求和错误场景 |
| agentLoop、agentLoopContinue、runAgentLoop、runAgentLoopContinue | pangu_core_loop/loop_continue 与事件订阅/同步返回；transcript.c 默认流 10 场景；loop.c 和 loop-diff.mjs 实际低层入口 |
| DEFAULT_AGENT_IDENTITY | loop.h 身份配置；loop.c/loop-diff.mjs 的身份与关闭/覆盖归属请求消费者；产品身份为 PanGu |
| runToolCall；ToolCallHooks、RunToolCallOptions | pangu_core_call_tool；tool-call.c 的独立/嵌套、参数更新、钩子、错误诊断、OOM；parallel.c 实际并行循环 |
| setDefaultStreamFn | pangu_core_set_default_stream；transcript.c 默认/显式优先级；实例作用域是有意原生适配，Pi 为模块作用域 |
| streamProxy；ProxyStreamOptions、ProxyAssistantMessageEvent | proxy.h、proxy_request.h；proxy.c 实际 typed/SSE→sink→终态；proxy-request.c 序列化；proxy-http.c/.py 可选真实 HTTP |
| AgentEventSink、StreamFn | loop.h 回调/sink 与 operation；loop.c/parallel.c/proxy.c/provider.c 的实际回调 |
| ToolExecutionMode、QueueMode（agent.ts 重导出同一 QueueMode） | loop.h/state.h 枚举；parallel.c、state.c 队列与 continuation 矩阵 |
| AgentToolCall、AgentTool、AgentToolResult、AgentToolCallOutcome、AgentToolUpdateCallback | core.h/loop.h 标签、长度与工具接口；tool-call.c、loop.c、state.c 迟到更新消费者 |
| BeforeToolCallResult、AfterToolCallResult、BeforeToolCallContext、AfterToolCallContext | loop.h before/after/update/patch；tool-call.c 参数和结果替换、拦截、失败事务 |
| AgentTurnContext、AgentTurnDecision、FinishTurn | loop.h turn view/decision/finish；state.c legacy_hooks、loop.c finish/error 消费者 |
| AgentLoopTurnUpdate、PrepareRequestContext、AgentRequestUpdate、PrepareRequest、PrepareNextTurnContext | loop.h prepare 更新 sink；loop.c、transcript.c 实际 model/tools/context 替换与错误；state.c continuation_startup |
| AgentLoopConfig、AgentContext | loop.h 配置、core transcript 和活动工具集合；loop.c、transcript.c、examples/core/embed.c |
| ThinkingLevel | core.h 七级枚举；已有默认级别和本轮 wire_matrix 的 max；未穷举全部七级与七种 stopReason 的笛卡尔积 |
| CustomAgentMessages、AgentMessage | core.h 标签 + custom_role/JSON；transcript.c 转换消费者；proxy serializer 明确拒绝未转换 custom |
| AgentState、AgentEvent | state.h 查询/订阅/队列/取消；state.c、loop.c、parallel.c；不暴露 JS 可直接赋值数组或 Set |

index.ts 不导出 getDefaultStreamFn；未把内部读取函数误列成必须提供的独立 ABI。事件数据、配置与结果的 TS 类型本身没有运行时符号，C 以头文件契约和实际回调消费覆盖。

## 请求字段及新增可执行组合

`pangu_proxy_request_json` → yyjson writer → 持有一个 JSON block 的新 Core；`pangu_proxy_active_request_json` 从真实 provider 的当前 owner/model/options 获取输入。原 `provider_options` 仍在真实 run 内调用后者，确认 idle 拒绝、未知字段仅 direct 保留、observer 顺序/失败与下次运行选项刷新。本轮 `wire_matrix` 使用前者；没有另建 serializer 或重写生产逻辑。

| wire 面 | 既有与本轮断言 |
|---|---|
| model | 原 id 覆盖/contextWindow；本轮 id/provider/api 覆盖旧 metadata，name/baseUrl/reasoning/input/cost/contextWindow/maxTokens/compat 逐值比较保留 |
| context.messages | system/user/assistant/toolResult 顺序、时间戳和内容；本轮四角色同请求，源 append 后覆写 stack text，源 Core 销毁后解析 output |
| options 11 字段 | temperature、samplingParams、maxTokens、reasoning、cacheRetention、sessionId、headers、metadata、transport、thinkingBudgets、maxRetryDelayMs：空对象全省略；同请求完整有效值（0/off/none、中文/NUL session、嵌套数组/null/false）；同请求全部 null；每字段 yyjson_equals 对比输入并断言成员数 |
| 本地/未知 options | apiKey/authToken/proxyUrl/signal/onPayload/onResponse/customOption 全部被过滤；这些是合成测试值，不用真实凭据。null 场景仅验证 JSON.stringify 保留，并不声称 TS 类型或 provider 接受 null |
| system sections/tools | 删除 null、显式空文本；toolsRemoved 两项；toolsAdded 覆盖旧布尔 false/true、JSON Schema prefer/require、Lark + Regex 双变体；嵌套 array/anyOf/null/string/enum/required/additionalProperties=false 的 Schema 与原 JSON 完整相等，无 Schema 转换声明 |
| content | text 的中文/NUL/换行/引号/反斜杠及 textSignature；image base64/mimeType；thinkingSignature/redacted true（原 false）；toolCall arguments 嵌套 null/空串/中文/0/false、namespace/thoughtSignature/argumentsError |
| assistant | 原 responseModel/responseId（内含NUL）、rawStopReason、diagnostics/deferred、endTurn=false、非有限成本 null；本轮 max/length/endTurn=true/errorMessage/durationMs=0、非零 usage 与 totalFromProvider=true |
| toolResult | 原 isError=true/details/nestedCalls；本轮 isError=false、text+image、details 数组（null/false/object）、durationMs=7；structured_json 为本地工具结果能力，不属于来源 ToolResultMessage wire，继续断言不发送 structuredContent |
| 非法/OOM | 原非法 tool arguments、diagnostics/deferred/nestedCalls 根类型 18 场景、全序列化逐分配失败扫描继续运行；失败 out=NULL、不改源 transcript、allocator live=0 |

来源 proxy.test.ts 四个直接测试主要是响应：terminal tool metadata、无 LF terminal metadata、无 terminal EOF、增量参数增长/性能。对应 proxy.c 的 repeated_tool_end、terminal_events/wire_fragments、eof_partial、参数预览及 streaming-json-diff 来源向量；本轮不重复这些响应测试，也不把原生预览测试当作全链路线性性能证明。provider.c 实际 prepare_payload→send→observe_response→body 与替换/错误/OOM 是 provider hook 证据，不是全 proxy 请求字段证据。

## 请求差分与生命周期

`tests/core/loop-diff.mjs` 独立构造 Pi 输入，调用原始 `streamProxy` 捕获 POST body，逐对象对照以下原生入口。

| 原生入口 | 来源差分 |
|---|---|
| `--request-json` | 选项白名单、未知及本地字段过滤、零值与 null |
| `--trace-wire` | 角色、模型、Schema、内容、嵌套结果和完整 options |
| `--trace-content-presence` | 五个可选内容字符串的缺省与显式空值 |
| `--trace-message-presence` | 三条完整请求，分别覆盖缺省、显式空/零值和旧式非空值。断言 SYSTEM/USER 字符串形状、SYSTEM 空容器、assistant 字段和 toolResult usage |

来源 `proxy.test.ts` 的响应覆盖对应 `proxy.c` 中的重复工具终态、逐段 SSE、无 terminal 的 EOF 与增量工具参数。可选 HTTP 模块使用本地服务器覆盖请求、取消与流终态。独立 `core_installed_consumer` 从安装前缀链接 Core，`integration_installed_services` 通过安装头文件编译动态模块并拒绝旧 ABI，`agent_presence` 覆盖 JSONL/SQLite 和旧记录重开。

`pangu_core_append` 深拷贝输入，request serializer 的输出有独立所有权。自定义 allocator 的 context 必须存活到输出释放。长消息、并行工具、逐点分配失败、订阅回调重入和异步释放分别由 messages、parallel、tool-call、state 与 proxy 场景覆盖。原生嵌入契约见公开头文件及 `examples/core`。
