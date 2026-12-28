# Native service host and direct provider

Public C17 headers: `host.h`, `model.h`, `tools.h`. The administration thread
creates a host, installs descriptors, acquires a service lease and calls the
returned function table with `pg_lease_context()`. Return every lease before
teardown; workers may release leases while the administration thread waits.
Callbacks must not dispose a scope whose lease they own. The base host starts no background threads and never cancels work implicitly.
The Codex pool starts an expiry thread when it first retains a session. Scope handles survive disposal until host destruction. Scope cleanup waits for users, runs children and injected
consumers first, reverses effects, then releases borrowed dependencies.

Plugin registration publishes to the installing parent namespace. Plain child
scopes keep their registrations local. Newest matching publication wins; an ABI
mismatch is an error rather than falling back to an older incompatible service.
Replacement preserves existing leases; withdrawal reveals the previous binding.
Missing dependencies fail setup, and partial setup rolls back. Dependency removal
disposes consumers; automatic dependency restart belongs to S06 and is absent.

`pangu_services_embed` installs two external descriptors under `execution.driver`,
executes the selected table and verifies restoration after unload. These are
small deterministic driver fixtures, not implementations of Durable. The real
Core/session driver is owned by the Agent runtime (`pangu.agent.core`).

`pg_deepseek_plugin` publishes `pangu.model` ABI 1. Copy its `request_events` to
`pangu_loop_config`, set `has_request_ctx=1`, and use the lease context as
`request_ctx`. Keep `config.ctx` for the host's key resolver, hooks and events.
Keep the lease and immutable `pg_deepseek_config` alive until run returns. Keys
come from `pangu_core_active_api_key()` on each request; a Core `get_api_key`
callback refreshes them. The adapter calls `prepare_payload` after constructing
JSON, `observe_response` after headers before body, and
`observe_provider_event` for each raw JSON chunk. Poll is optional, synchronous,
nonblocking and called from curl progress/body delivery; return failure or call
Core cancellation to stop. Curl is initialized once for process lifetime. Only
the owning application may clean up global curl after all consumers stop.

`pg_file_tools_plugin` publishes `pangu.tools` ABI 1 (`pg_tools_service` contains
Core tool declarations/executors). Supply an injected filesystem environment and
Schema validator; `pg_local_file_environment(cwd)` uses libuv. The local adapter resolves file URLs with
libcurl and Unicode filename variants with utf8proc. Writes and edits queue
per file until callbacks settle. Reads load the complete file before paging.
Install `pg_execution_tools_plugin` for shell and search tools, and optionally
`pg_images_plugin` for image attachments. `pg_schema_validate` from `<pangu/services/schema.h>` is a production Draft-7
validator using yyjson and PCRE2-8. Link `PanGu::services_schema` and assign it to
`pg_file_tools_config.validate`. It enforces strict types without coercion and
resolves references within the submitted document only. No input is fetched.
Use `pg_schema_check` for validation diagnostics. Treat the dot paths and
status codes as structured output. Message wording can change between versions.
The static SDK discovers libpcre2-8 >=10.42 through pkg-config.

## Build and checks

```
cmake -S src/services -B build/services -DCMAKE_BUILD_TYPE=Debug
cmake --build build/services --target pangu_check_services -j2
ctest --test-dir build/services -L services --output-on-failure
```

To run the offline Draft-7 corpus, set `PANGU_DRAFT7_TEST_DIR` to the
`tests/draft7` directory from JSON-Schema-Test-Suite revision
`245a45abc90190c0bff04d97e6d2b541b4bb9f12`. Run `ctest -R services_schema`.
This verifies 900 offline outcomes and 27 explicit remote rejections.
The optional Pi source comparison remains separate.

The five CTest programs cover host lifecycle, an external table consumer, five
local HTTP scenarios (tool roundtrip/key refresh/hooks, cancellation, response
hook abort, HTTP 429, missing finish_reason), a Core write/read roundtrip on
space/Unicode paths, and strict Schema regression cases. HTTP fixtures use synthetic credentials. `deepseek_test`
also has `live` mode; inject `PANGU_LIVE_KEY` only into its child environment from
`.private`, and supply the HTTPS endpoint. Its output is status/counters only.
Never record actual request bodies, headers or model text.

The services subtree can also be added by the root build; it reuses `PanGu::core`.
The root installation provides `find_package(PanGuServices CONFIG REQUIRED)`.
It discovers Core, libuv, CURL and the selected static dependencies (utf8proc,
LibXml2, OpenSSL Crypto and zstd) before loading `PanGuServicesTargets.cmake`.
For non-system installs, set `CMAKE_PREFIX_PATH` and `PKG_CONFIG_PATH` for the consumer too.
Standalone verification exports its test-only minimal Core as well; it does not
claim to install the optional proxy APIs. Root packaging owns the full Core.

## Adopted behavior and dependencies

- Harness `22ddee3792402c3e70ec5f86a63c3e3e895a2f60`,
  `packages/core/scope/src/{index,store}.ts`: scoped visibility, reverse effects,
  shared quiescent teardown. Architecture service/provider/consumer seam.
- Cordis `df4431eb43086bd1f8263a0e8c03e9b7c5233b68`,
  `packages/core/src/{context,registry,fiber,service,events}.ts`,
  `tests/{dispose,service-dispose}.spec.ts`: ownership, failed setup rollback,
  dependency retention while consumers drain. C leases replace JS tracked calls;
  serialized synchronous installation replaces Promise activation.
- Pi `d5b3de22d0e24a3e9c38a9410d3329b099717283`,
  `packages/ai/src/providers/deepseek.ts`, `api/openai-completions.ts`,
  `test/openai-completions-provider-stream-event.test.ts`: direct request,
  reasoning before text, indexed tool deltas, usage, finish and raw chunk hooks.
  The C adapter currently preserves raw incomplete argument JSON during deltas,
  validates complete JSON before tool_end; Pi's partial parsed object projection
  remains a difference.
- Pi `api/constrained-sampling.ts` and `test/openai-codex-stream.test.ts`
  guide the shared adapters in `chat-schema.c` and `chat-grammar.c`.
  Set `tool.sampling.kind` to `PANGU_SAMPLING_JSON_SCHEMA_PREFER` to
  permit ordinary function calls when strict sampling is unavailable, or
  `PANGU_SAMPLING_JSON_SCHEMA_REQUIRE` to reject that request locally.
  For `PANGU_SAMPLING_GRAMMAR`, supply a schema with one required string
  and set `openai_lark` or `openai_regex`. With both set, Lark wins.
  Compatible Chat Completions and Responses routes use custom calls and
  replay raw input. Core receives JSON deltas and complete object snapshots.
  Other routes retain the ordinary function schema.
- Pi Durable `src/tools/{read,write,path-utils,file-mutation-queue}.ts`,
  `src/env/node.ts`, Coding Agent `src/core/tools/write.ts`: environment seam,
  parent creation, write ordering and cancellation after settled IO. See S03 below for the native adaptations.

All three sources are MIT; full notices are in `THIRD-PARTY-NOTICES`.

| Dependency | Version/source | License | Actual target |
|---|---|---|---|
| libuv | system 1.52.1, minimum 1.44; https://github.com/libuv/libuv | MIT | `pangu_services` drain/synchronization; `pangu_services_tools` filesystem |
| libcurl | system 8.23.0, minimum 7.85; https://curl.se/libcurl/ | curl | `pangu_services_deepseek` HTTP/TLS/progress |
| Schema | yyjson 0.12.0 and PCRE2-8 >=10.42 | MIT and PCRE2 BSD notices | PanGu::services_schema |
| yyjson | existing `deps/yyjson` 0.12.0, https://github.com/ibireme/yyjson/tree/0.12.0 | MIT | provider/tool JSON; symbols linked from Core, no duplicate parser object |

Historical Linux x86-64 GCC 16.2.1 runs with the retired bridge: normal 5/5 and full C/C++ ASan/UBSan 5/5 passed. A C-only parent consumer also compiled, linked and ran the validator successfully. Actual DeepSeek:
two requests, tool roundtrip, final text passed; response content redacted.
See [service tests](../../tests/services/) for desktop and mobile checks.

## S03 文件组合与可选图片

文件插件现在注册 `read`、`write`、`edit`。`read`接受1起始`offset`和非负`limit`，文本最多2000完整行/51200字节，继续位置在结果中，截断元数据在`details_json.truncation`。当前仍完整读取输入文件。`edit`接受`{path, edits:[{oldText,newText}]}`，全部匹配原文件，拒绝重复/重叠/无变化，保留BOM和CRLF；`details_json`携带全文件统一`patch`、`diff`与`firstChangedLine`。同一文件的写入与编辑按登记顺序执行，不同文件可并发。注入环境按上下文和原始路径区分队列，回调需支持不同路径并发。

配置 `-DPANGU_SERVICES_IMAGES=ON` 后，文件工具在没有宿主图像服务时自动安装 `pg_images_plugin` 子作用域。已有的 `pangu.images` 注册优先。选用此组合时工具链接 `PanGu::services_images`，依赖 [GdkPixbuf](https://gitlab.gnome.org/GNOME/gdk-pixbuf) 2.42 及以上（LGPL-2.0-or-later），关闭选项时工具不链接该库。Core 不依赖图片库。服务从活动模型元数据或目录读取 `inputLimits.images.resize` 中的 maxWidth、maxHeight、maxBytes 和 jpegQuality，默认 2000×2000、base64 严格小于 4.5 MiB、JPEG 质量 80。合规 PNG、JPEG、GIF 和 WebP 保留原始字节。BMP 转换为 PNG，大图等比缩放，尝试 PNG、JPEG 及逐步降分辨率。配套服务 `pangu.images.info` 提供尺寸和来源格式。read 返回说明后附图片，无法满足限制时返回省略说明。Chat Completions 将连续工具结果中的图片合并至紧随其后的用户消息。

`pg_execution_tools_plugin` 默认在 Windows 注册 powershell，在 POSIX 注册 bash。配置 shell 为 pwsh 或 powershell 可显式选择 PowerShell。Windows 通过 Job Object 取消进程树，POSIX 通过 libuv 独立进程组取消。grep、find 需要 rg、fd。ls 通过 libuv 读取目录。搜索与本地文件工具共用路径解析，只有 read 会尝试截图时间空格、NFD 和弯引号变体。

行为来源：Pi `d5b3de22d0e24a3e9c38a9410d3329b099717283` 的Coding Agent `read.ts`/`truncate.ts`/`edit.ts`/`edit-diff.ts`和Durable `tools/{read,edit}.ts`、`test/tools.test.ts`（read offsets/limits、trailing newline、edit disjoint/overlap/duplicate/BOM+CRLF/concurrent mutation）、`test/tools-images.test.ts`（image block/decode failure）。尚未覆盖全部来源用例，不据此勾选S03。

DeepSeek请求的工具声明只来自Core `pangu_core_active_tool_count/at`。旧config工具字段保留兼容，但prepare替换或清空后绝不fallback。离线HTTP专项覆盖替换名字、实际执行、下一请求清空和首请求空集合。

## Settings and resources (S05 native entry)

Enable `PANGU_SERVICES_RESOURCES` (default ON), link `PanGu::services_resources`,
and include `pangu/services/resources.h`. `examples/services/resources.c` is the
small public-header consumer; `tests/services/resources.c` also selects a model
from the merged settings and sends the resource prompt through a real Core run.
The library links existing services/Core plus libyaml 0.2.5 (`yaml-0.1`, MIT,
https://github.com/yaml/libyaml). The parent owns package dependency discovery
and license installation. OFF skips yaml discovery and all resource targets.

Install `pg_resources_plugin` with explicit absolute `user_directory` (normally
`$HOME/.pangu/agent`) and `cwd`. It copies configuration. Query `pangu.resources`
ABI1 and pass the lease context to its functions. `snapshot` returns an owned,
immutable snapshot; hold it through Core request return, release using
`pg_resource_snapshot_release`. Snapshots survive reload and plugin unload;
readers can inspect them on other threads. Service administration is serialized
and occurs outside Core requests. `reload` swaps only a successfully built
snapshot. `patch_settings` reads latest disk content, merges keys, and commits
by same-directory temporary file, fsync and rename under a directory lock.
A post-commit reload error does not roll disk changes back. Locks time out after
about two seconds and are not automatically stolen after a crashed writer.

Settings precedence: user settings.json, trusted project .pangu/settings.json,
then overrides_json. Nested objects merge; arrays replace, except that a layer
containing only `defaultTools` +name/-name modifiers extends inherited selection.
The snapshot resolves the final tool list, preserving an explicit empty list.
Legacy queueMode, websockets, skill directories and retry delay settings are
migrated before the layers merge. Loading alone leaves disk contents intact.
The next settings patch saves migrated keys alongside unrelated settings.
Runtime owns applying model/provider/thinking and tool selection to its loop;
the service does not retain a second model/tool cache.

Resource discovery includes user/project prompts and recursive skills, explicit
`prompts`/`skills` paths, user and ancestor context files (candidate order:
AGENTS.override.md, AGENTS.md, AGENTS.MD, CLAUDE.md, CLAUDE.MD), SYSTEM.md and
APPEND_SYSTEM.md. Project special files override user ones when trusted. A
SKILL.md at a directory root takes precedence over nested skills. Canonical
visited paths prevent symlink cycles and duplicate file loading. Frontmatter is
parsed by libyaml, with diagnostics for invalid YAML, missing descriptions and
name collisions. First discovered resource name wins. Disabled skills remain
available for explicit invocation but stay out of model discovery. Skill bodies
are not eagerly inserted in the system prompt; names/descriptions/locations are.
`pg_resource_expand` supports quoted empty arguments, $N, $@, $ARGUMENTS,
${N:-default}, ${@:-default}, ${ARGUMENTS:-default} and ${@:N[:L]}, with no recursive
substitution. Unknown slash commands pass through.

Host trust decisions 0/1 are explicit. `set_project_trusted` changes the current
session; `remember_project_trust` also writes user trust.json. Configuration -1
loads the nearest remembered canonical ancestor, denying if absent. Mode -2
also honors the user defaultProjectTrust policy when no decision is stored.
Only "always" grants trust without a decision. Project settings cannot grant
trust. Pass -1 to remember_project_trust to forget the current directory's
decision and resolve inheritance again. Invalid stores fail before writing.
Untrusted
project .pangu settings/resources are not loaded; ancestor AGENTS context is
still loaded, following the source's separate context path. Trust UI belongs to
the runtime/TUI. `pangu.credentials` ABI1 is a separate service on this plugin:
get_api_key re-reads auth.json per request, resolves literal and $ENV/${ENV}
values (including $$/$! escapes and entry-local env), and falls back to
PROVIDER_API_KEY. Returned key bytes are malloc-owned and must not be logged.
put_api_key atomically writes/removes a provider's api_key entry. Secrets never
enter resource snapshots or diagnostics. Command-valued credentials return an invalid status.
Stored OAuth credentials use the catalog's refresh service. The optional
`PG_CREDENTIAL_REQUEST_SERVICE` companion accepts a Core owner and polls while
waiting for the auth lock. Check the matching table and lease context before use.
See `tests/services/oauth.c` for an embedding example.

Local prompts and skills resolve relative to the settings file that lists
them. Host override paths use cwd. Explicit paths precede automatic discovery.
Within each group, trusted project entries precede user entries. Use * and ?
within components, ** across directories, ! for exclusions, + for exact
re-enabling and - for final exact exclusion. Skill rules also match the parent
directory of SKILL.md. Automatic roots only use the !, + and - overrides.
The loader applies .gitignore, .ignore and .fdignore, checks linked-worktree
context shadowing and discovers trusted ancestor .agents/skills up to the Git
root. User ~/.agents/skills remains independent of project trust.
The ignore matcher uses libgit2 (PkgConfig::PANGU_GIT2, >=1.8, GPL-2.0
with linking exception, see COPYING). It registers an immutable config backend
on an in-memory repository. It never writes user or project Git config.
The exported backend registration API works with builds that do not export
git_config_backend_from_string.

For Core requests, bind the available tools and the snapshot together with
`pg_resource_bind_tools`. Pass 1 to apply configured built-in defaults, or 0 for
a caller-selected list. Set the loop's tools and tool_count from the result and
use binding.prompt for the system message. Keep provider leases through the run,
then call `pg_resource_binding_release`. The snapshot-only prompt describes the
settings selection and cannot infer CLI exclusions. The working example in
`tests/services/resources.c` exercises the file plugin and active Core request.
The Agent uses the binding to align request tools and the system prompt.
The integration_service_resource_session test exercises additions, removals
and reload against the CLI on both JSONL and SQLite with a local model peer.
Package-manifest rules and extended minimatch syntax remain extension work.

## Explicit native extension paths

`dynamic.h` is part of `PanGu::services` and reuses its libuv dependency.
`pg_dynamic_plugin_load(parent, cwd, path, config, config_size, &scope, &diag)`
loads one explicit local path. Relative paths require an absolute cwd; paths
are length-delimited, canonicalized and never searched through PATH. Perform
product trust decisions before calling: library constructors execute native code.
This is loading, not discovery, package installation or sandboxing.

Native modules now require `PG_DYNAMIC_ABI == 5`: the public `pangu_tool`
and `pangu_tool_declaration` layouts add provider sampling configuration.
Rebuild ABI 1–4 modules. The loader rejects the old descriptor before invoking
its factory; the stable `_v1` export name does not select an older ABI.
The regression fixture advertises ABI 4 and aborts if its factory runs.

Service producers need no new flags here: assistant usage is always present,
and Core marks thinking on finalization. File/execution/approval/MCP results do
not supply usage. A tool result intentionally supplying all-zero usage must set
the Core `HAS_USAGE` presence bit; nonzero usage remains inferred for compatibility.

A MODULE exports the const `pangu_plugin_descriptor_v1` descriptor. Its factory
receives the versioned host function table; do not link a second host/Core
implementation into the module. `native-plugin/plugin.c` demonstrates registering
an actual Core tool through that table. Plugin-specific configuration is borrowed
through apply; this example copies its configuration and borrows the validator
context and cleanup counter until scope disposal.

Build `pangu_check_services`, then run from the repository root:

```sh
build/services/pangu_services_dynamic_example "$PWD" build/services/libpangu_services_native_fixture.so
```

The example injects the production Schema validator, loads the module, acquires
its tool service, validates and invokes native_echo, and prints
`external native result`. `tests/services/dynamic.c` additionally drives the
external tool through the actual Core model/tool loop. Keep service leases while
using tool arrays, callback pointers or contexts. Stop/cancel consumers and
release leases before disposing the returned scope; disposal waits for other
leases, rolls back effects in reverse order and closes the library last.
Failures return a NULL scope and a bounded stage diagnostic. Successful unload
restores an older provider. Do not replace loaded binaries on disk before unload.
CLI loading and its trust/configuration policy belong to the runtime owner;
installed SDK MODULE integration belongs to the root integration owner.

## MCP stdio tools

Enable `PANGU_SERVICES_MCP` (default ON) and link `PanGu::services_mcp`.
The optional target uses only the existing host/Core/libuv/yyjson closure.
`pg_mcp_stdio_plugin` installs one explicitly configured local stdio server:
`pg_mcp_stdio_config` supplies an argv vector including its executable, optional
absolute cwd, complete env (NULL inherits), unique service_name and tool_prefix,
and the production `pg_schema_validate` callback. No shell expansion occurs.
The public contract and ownership are in `include/pangu/services/mcp.h`.

Install synchronously spawns the process, negotiates initialize, sends
notifications/initialized, follows all tools/list pages and only then publishes
an ABI1 `pg_tools_service`. Unsupported versions, invalid tool declarations,
repeated cursors, duplicate names and partial discovery roll back the scope and
close/reap the process. A server can negotiate any of the four Pi snapshot
versions, from 2024-11-05 through 2025-11-25.

To keep default local tools, install all source scopes first, then call
`pg_tools_aggregate_install(root, PG_NAME(PG_TOOLS_SERVICE), sources, count,
&aggregate_scope)` from `tools.h`. Sources are ordered pg_dependency entries,
each ABI1: the existing pangu.tools followed by each MCP service_name (and other
tool groups when selected). The aggregate copies declarations and holds injected
leases on the sources. Duplicate tool names fail without publishing. The old
output binding is restored on failure/unload. Acquire the aggregate once per
Core run and release after the run; dispose aggregate before source scopes.
Source removal also automatically withdraws its aggregates before cleaning up.
The aggregate function lives in `PanGu::services`, with no extra target.

`examples/services/mcp.c` is an executable public API consumer. After building
`pangu_check_services`, an isolated fixture example from the repository root is:

```sh
mkdir -p "$PWD/build/services/mcp-demo"
build/services/pangu_services_mcp_example echo '{"text":"hello MCP"}' python3 "$PWD/tests/services/mcp-server.py" example "$PWD/build/services/mcp-demo"
```

It calls the remote tool through pangu_core_call_tool and prints its independent
copied result after releasing the lease and closing the server. The service
fixture additionally executes a model→MCP tool→model loop, local file tools in
the same aggregate, Schema preflight, structured and image results, RPC/tool
errors, cancellation, timeout, late responses and connection reuse.

Calls on one scope are serialized on the Core caller thread; poll supports
same-thread cancellation. Cancelled/timed-out requests send
notifications/cancelled except for initialize. Cancellation does not guarantee
remote rollback. Text and image blocks pass through, embedded resource text
becomes text, and empty content with structuredContent becomes pretty JSON.
The full remote result remains in details_json; rich structured_json survives
standalone call_tool and tool-end callbacks. Core intentionally omits that rich
field from its committed model transcript. Tool RPC errors preserve their
message/code/data (details_json); isError becomes result.is_error; timeout and
connection closure produce distinct safe tool errors. stderr is drained and
discarded. Malformed/oversize NDJSON lines are discarded through the next newline
without failing unrelated pending replies; the response frame limit defaults to
16MiB. Outbound write buffers remain owned until libuv completion.

Stop consumers and release leases before disposing. Cleanup closes stdin, then
escalates TERM/KILL for a stubborn POSIX process group, reaps the direct child and
quiesces pipe/write callbacks. Tests verify that a descendant cannot perform its
delayed filesystem side effect. Windows uses a Job Object for process-tree cleanup. The UCRT64 test checks descendant termination and pipe handling. Other platforms are unverified. The stdio transport uses a trusted command. HTTP has token callbacks.
The optional OAuth plugin uses the host browser callback. The CLI marks the
server dirty on notifications/tools/list_changed and calls
`pg_mcp_tools_refresh` before the next model request. It reuses the connection,
publishes all pages together and keeps the previous aggregate on failure.
Hold the catalog lease while reading `pg_mcp_tool_definition`. Both examples
accept `--list-tools '*'` in place of the tool name and arguments to print
the full protocol definitions, including annotations and outputSchema.
These are untrusted server data. HTTP failures expose status codes while
withholding response bodies that may contain credentials.

Both transports support Pi client resources and templates. Acquire a companion
lease with `pg_mcp_resources_acquire` using the same tool service name.
`server_info` borrows the negotiated initialize result. Treat instructions
as untrusted server text. `query` returns owned JSON. Release it through
the table. A NULL cursor collects pages with cycle detection. An empty
cursor requests the first page. A missing resource name falls back to its URI.
The examples accept `--resources '*'`, `--templates '*'` or
`--read-resource URI` in place of TOOL_NAME and ARGUMENTS_JSON.

Only explicitly configured roots are advertised. The owner thread handles
notifications and one close callback per published connection. Setting
`progress` requests a token and renews the timeout on valid matching updates.
Audio and binary resources use omission labels. Resource links show the name
and URI, and embedded image blobs become image blocks.

## MCP Streamable HTTP tools

Enable `PANGU_SERVICES_MCP_HTTP` and link `PanGu::services_mcp_http`.
This is independent of `PANGU_SERVICES_MCP`: HTTP-only builds share the same
`PanGu::services_mcp_client` discovery, Schema callback and result mapping as
stdio. The HTTP target adds libcurl >=7.85 (system 8.23.0, curl license).
Public configuration and lifetime rules are in `pangu/services/mcp.h`.

Install `pg_mcp_http_plugin` with a unique service name, tool prefix, URL and
`pg_schema_validate` callback. Headers and URL are copied during installation;
authentication/poll/validator contexts must survive scope disposal. Token and
unauthorized callbacks run on the calling thread and support one authentication
recovery for each request. They may cancel the Core; cancelled dispatch does not
reach the server. Close reuses the last token without calling either callback.
GET streams are pumped during calls; no background notification worker is
created. HTTP errors expose status, not remote response bodies, to avoid leaking
credentials into model output. Session expiry fails the request without replay.
SSE response recovery uses GET/Last-Event-ID without replaying tools/call.

```sh
build/services/pangu_services_mcp_http_example echo '{"text":"hello HTTP"}' http://127.0.0.1:8080/mcp
ctest --test-dir build/services -R '^services_mcp(_http)?$' --output-on-failure
```

The real local peer in `tests/services/mcp-http.py` covers JSON/SSE fragmentation,
session/version headers, two-page discovery, actual Core model/tool consumers,
rich results and error mapping, cancellation/timeout and reuse, authentication
refresh, stream resumption, server ping and lease-gated close. For installed SDK
consumers, run `python3 tests/services/mcp-http.py CONSUMER --installed`:
the executable receives the complete `/normal` URL as its sole argument. Use
`disable_get_stream=1`, headers `X-PanGu-Fixture: controlled` and
`Authorization: Basic Zml4dHVyZTpwYXNz`. Discover eight tools, call remote `echo`
once with `{"text":"installed HTTP reply"}`, then release leases and dispose.
The peer checks initialization, two pages, one call, one DELETE and no GET or
cancel; it does not run the full protocol suite in installed mode.

### Tool argument normalization

File and execution plugins configured with `validate = pg_schema_validate`
automatically use the C17 `pg_schema_normalize` path when Core runs their tools.
Optional non-nullable null properties are omitted, serialized JSON Schema
primitive types are converted, and pg_schema_check validates the complete converted
value before Core calls execution. Raw model arguments remain in the transcript.
`pg_schema_validate` itself remains strict for existing independent callers.
An injected `validate_arguments` callback overrides the default conversion;
its context must outlive the plugin scope and its sink inputs are synchronous.

`pg_schema_normalize` accepts optional `pg_schema_diagnostics` with a borrowed
tool name and diagnostic sink. `pg_schema_normalize_tool` accepts the current
Core owner and raw call explicitly and reports through `pangu_core_report_error`.
The latter needs an owner-aware Core preflight callback; binding a current owner
through global/TLS state is unsupported. See `schema.h` for lifetime/status rules.

Direct source comparison (requires an existing TypeBox 1.3.27 installation):

```sh
cmake -S src/services -B build/services \
  -DPANGU_SERVICES_PI_SOURCE_NODE_MODULES=/absolute/node_modules
cmake --build build/services --target pangu_check_services -j2
ctest --test-dir build/services -L services --output-on-failure
```

The opt-in test copies the fixed reference `validation.ts` unchanged into the
build directory and runs the actual exported function against the native
normalizer. It never installs packages or edits `references/`. JSON C ABI tools
use the serialized plain-schema branch; TypeBox symbol/transform metadata is
not carried over by serialization. This does not claim the complete TypeBox
runtime/format vocabulary or every JavaScript scalar-number edge case.

## 本地原生扩展包

在可信的绝对目录中放置 `packages/example.workflow/pangu.json` 和同目录的动态库 `module.bin`。Linux x86_64 示例使用构建目标 `pangu_services_workflow` 的产物，平台和架构以管理服务的 `platform` 和 `architecture` 为准。

```json
{"name":"example.workflow","version":"1.0","platform":"linux","arch":"x86_64","abi":5,"entry":"module.bin","config":{"enabled":true}}
```

宿主在根作用域安装 `pg_extensions_plugin`，向 `pg_extensions_config.directory` 传入上述目录。通过 `PG_EXTENSIONS_SERVICE` ABI 1 获取管理服务。界面调用 `list` 读取候选、安装状态和可用性，调用 `change` 安装、启停、移除或重载，在 `PG_EXTENSIONS_CHANGED` 后安排刷新。操作在宿主线程、运行和事件回调之外执行，变更前释放受管服务租约。安装将选择持久化到 `extensions.json`，移除保留源包。只加载可信本地代码，元数据校验无法替代签名或隔离。

`native-plugin/workflow.c` 只通过宿主函数表接入。基础宿主获得工具。宿主先安装模型目录时，扩展还会取得 `PG_VIRTUAL_REGISTRY_SERVICE`，用自己的作用域注册 `workflow/auto`。清单中 `config` 为字符串 `"pro"` 时路由到 deepseek-v4-pro，其他配置选择 deepseek-flash。物理目标仍需凭据。扩展可通过同一服务的 set 和 remove 替换或撤销单项注册，旧目录租约保留旧视图。调用者在重载或卸载前释放自己持有的目录、路由租约。候选扩展失败时保留上一代注册，停用后作用域自动撤销其全部定义。完整示例 `tests/services/extension-session.c` 在根作用域注册生命周期覆盖整个应用的静态 `example.runtime` 表，扩展由此提供提示片段、命令、工具结果包装、任务及演示用本地模型。生产宿主启用示例时会覆盖现有模型选择。用 `ctest --test-dir build/product -R 'services_extensions|integration_service_extension_session'` 验证两种组合。

## 内置目录、自定义模型与协议选择

`pg_model_catalog_plugin` 支持 NULL/0 直接装入内置目录。兼容入口 `pg_deepseek_plugin` 同样发布目录，其自定义端点仅用于 DeepSeek。用户 `models.json` 的显式模型在默认选择时优先，同一提供者下同 ID 的定义可替换原模型。只想更换端点或部分模型属性时可以保留其余目录信息。

```json
{"providers":{"openai":{"baseUrl":"http://127.0.0.1:8080/v1","modelOverrides":{"gpt-4o":{"maxTokens":4096}}}}}
```

目录采用 Pi AI 1.4.0（MIT）构建快照，生成于 2026-11-21，价格和能力仅代表该快照。更新时在仓库根目录运行 `python3 src/services/import-catalog.py build/pi-product/packages/ai/src/providers/data`。导入器核对参考生成器内容、清单版本和每份文件的 SHA-256，输出 `builtin-models.inc` 和 `builtin-inference.inc`。正常构建无需运行导入器。已收录十种协议下 41 个提供者、1,677 个聊天模型。收录表示存在静态路由和能力数据，未逐一联网验证。

#### 虚拟模型

Agent 宿主可在目录插件之后安装 `pg_virtual_model_plugin`，每次传一个 `pg_virtual_model`（见 `pangu/services/virtual.h`，需要 Agent 头文件）。定义提供 provider、id、name 和 route 回调，可设置初始上下文限制、思考等级位掩码和输入能力。每个作用域覆盖上一个目录，卸载按安装逆序进行。物理模型同名时安装失败。

通过 `pg_session_set_model` 选择逻辑 provider、id 和 `PG_VIRTUAL_MODEL_API`。route 收到消息、触发原因、前次成功和重试失败的物理模型、当前分支状态。返回目标 provider、id、思考等级及可选 JSON 状态。运行层在发出物理请求前提交变化的状态，摘要的 DIRECT 路由忽略状态。回调上下文需活到插件卸载完成。宿主自行注入凭据时通过 check_auth 校验目标。完整示例见 `tests/services/catalog-session.c` 的 virtual_session。

#### 聊天请求头和网络代理

普通 Chat、Responses、Anthropic、Gemini、Vertex 和 Mistral 请求使用 Core 当前的客户端身份。应用归属按目标映射到 OpenRouter、OpenCode 和 NVIDIA，未设置应用 URL 时不发送 HTTP-Referer。模型定义、modelOverrides 和单次请求可依次覆盖提供者 headers。会话亲和请求头遵循 Chat 兼容项和 Responses 的 sessionAffinityFormat，cacheRetention 为 none 时停用。Copilot、Codex、Bedrock 和 pi-messages 保留专用请求头。

Bedrock 与 Codex 支持可信 models.json 的提供者 env 对象。HTTP_PROXY、HTTPS_PROXY、ALL_PROXY、NO_PROXY 同时支持小写。先查提供者再查进程环境，同一级先查小写。NO_PROXY 支持域名后缀、IPv6 和端口。只接受 HTTP 和 HTTPS 代理，配置错误会终止请求。不要将代理凭据放入会话参数。

#### 分类与图像生成

目录插件同时注册 `PG_INFERENCE_SERVICE`（`pangu/services/inference.h`）。通过 lease 枚举 80 个分类模型和 74 个图像生成模型，按 kind、provider、id 调用 run。结果为 UTF-8 JSON，读取后调用服务表的 release。分类失败也可能产生费用，调用者需检查 usage。请求头按大小写无关的名称合并，null 移除默认头。请求选项和模型配置只接受可信输入。

构建 `pangu_services_inference_example` 后，在可执行文件所在目录运行以下示例。首个参数 `-` 使用内置目录，也可传入受信任的 models.json，覆盖提供者 baseUrl 或 apiKey。密钥由进程环境提供，分类示例读取 TYPESAFE_API_KEY，图片示例读取 OPENROUTER_API_KEY。后两个命令会调用实际服务并可能产生费用。

```sh
./pangu_services_inference_example -
./pangu_services_inference_example - classifier typesafe jev-latest classify.json
./pangu_services_inference_example - image openrouter openrouter/auto image.json
```

自定义目录可在同一个提供者下声明不同类型的同名模型。以下 models.json 将分类和图像生成分别路由到 `/systemone` 与 `/chat/completions`。示例域名仅作占位，运行前换成可信端点。

```json
{
  "providers": {
    "private-gateway": {
      "baseUrl": "https://gateway.example.org/v1",
      "apiKey": "$PANGU_GATEWAY_KEY",
      "models": [
        {"id":"sample","type":"classifier","api":"typesafe-system-one","input":["text","image"],"compat":{"imageInput":"state-image-urls"}},
        {"id":"sample","type":"image","api":"openrouter-images","output":["image","text"]}
      ]
    }
  }
}
```

分类还支持 `openai-decisions` 和 `cloudflare-workers-ai-system-one`。同类型、提供者、ID 的内置条目可以覆盖一次。重复定义或类型与协议不匹配会使安装失败。非聊天模型通过推理服务和 Code Mode 目录消费，不参与默认聊天模型选择。

请求头按提供者、模型、modelOverrides、单次请求顺序覆盖。选项文件中 `identity.userAgent` 可用 `"short"`、`"detailed"` 或 `{"custom":"my-client"}`。只有显式设置 `identity.attribution` 的 name 和 url 后才向 OpenRouter、OpenCode 或 NVIDIA 发送应用标识。OpenRouter 还可用 categories 数组指定应用分类。请求头与密钥不写入公开模型元数据。

classify.json 示例

```json
{"state":{"title":"PanGu build succeeded"},"questions":{"passed":{"type":"bool","instructions":"Did the build pass?","criteria":{"true":"successful","false":"failed"}}}}
```

image.json 示例

```json
{"input":[{"type":"text","text":"A watercolor of a mountain lake at sunrise"}]}
```

分类问题支持 bool、score 和 choice。分类上下文的 images 数组与图片生成的 input 数组均可包含 `{"type":"image","mimeType":"image/png","data":"…"}`，data 为 base64。可选的最后一个参数是包含 timeoutMs、maxRetries、maxRetryDelayMs、headers 的 JSON 文件。分类默认重试两次，OpenAI Decisions 的 504 不重试，图像生成默认不重试。Ctrl+C 可中断请求和退避。

#### 聊天模型的接入方式

使用 `--model amazon-bedrock amazon.nova-2-lite-v1:0` 时，设置 `AWS_BEARER_TOKEN_BEDROCK`，或提供 `AWS_ACCESS_KEY_ID`、`AWS_SECRET_ACCESS_KEY` 与可选的 `AWS_SESSION_TOKEN` 使用 SigV4。也可用请求选项 `profile` 或 `AWS_PROFILE` 选择命名配置，`AWS_CONFIG_FILE` 和 `AWS_SHARED_CREDENTIALS_FILE` 可覆盖默认文件。支持静态凭据、容器角色与 Web Identity。Web Identity 需要构建时找到 libxml2，缺库或显式配置无效时不会换用其他身份。不执行 credential_process，不支持 SSO 或 source_profile 角色链。区域按推理配置 ARN、请求 region、AWS_REGION、AWS_DEFAULT_REGION、配置文件、标准端点的顺序选择，默认 us-east-1。仅将 baseUrl 设置为可信服务，模型 ID 由服务层编码并追加到路径。工具结果、图片和签名思考可跨轮回放，缓存选项 cacheRetention 支持 none、short 和 long。响应按 AWS 二进制事件流解析，校验两处 CRC，读取 messageStop 之后的用量。

使用 `--model radius balanced` 时从 `RADIUS_API_KEY` 读取密钥，自定义提供者可选 `api: "pi-messages"`。网关接收完整会话上下文，baseUrl 应指向可信网关。请求选项支持 temperature、maxTokens、reasoning、cacheRetention、sessionId、toolChoice，debug 仅影响查询参数。网关的终态事件决定用量与费用，单独收到 [DONE] 仍视为缺少终态。

使用 `--model google-vertex gemini-2.5-flash` 时，普通 `GOOGLE_CLOUD_API_KEY` 走 Express 模式。没有密钥或使用 `gcp-vertex-credentials`、`<placeholder>` 时，设置 `GOOGLE_CLOUD_PROJECT`（也可用 `GCLOUD_PROJECT`）、`GOOGLE_CLOUD_LOCATION` 和 `GOOGLE_APPLICATION_CREDENTIALS`。请求选项 `project`、`location` 优先。也可在用户 auth.json 的 google-vertex 条目中用 type 为 api_key 的 env 对象保存上述三个 GOOGLE_ 变量。凭据相对路径以 Agent 用户目录为基准，未指定路径时读取 gcloud 默认 ADC 文件。支持 authorized_user、service_account（需 OpenSSL Crypto）和 external_account 的文件或 URL 身份源。外部身份可通过 STS 交换并模拟服务账号。未指定凭据且不存在默认 ADC 文件时可使用 Compute 元数据身份。只使用可信来源提供的 ADC 配置。不执行外部命令，不支持 AWS 签名或证书身份源。每次请求重新交换令牌。Vertex 和 Gemini 的 headers 依次从提供者、聊天模型、modelOverrides 和请求选项合并，名称忽略大小写，null 移除请求头。显式 User-Agent 覆盖默认值。这些请求头只用于模型端点，不会转发给 ADC 令牌端点。请勿在会话选项中保存密钥。自定义 baseUrl 应指向可信代理并含所需项目和位置路径，未指定版本时自动追加 /v1。

将可信用户目录中的 `models.json` 读取为 `pg_catalog_config.json`，用 `pg_model_catalog_plugin` 安装。服务复制配置，调用方可在安装返回后释放输入。下面的地址仅用于本地演示。

```json
{
  "providers": {
    "local": {
      "baseUrl": "http://127.0.0.1:8080/v1",
      "api": "openai-completions",
      "apiKey": "$LOCAL_MODEL_KEY",
      "models": [
        {"id": "example", "name": "Local", "input": ["text", "image"],
         "contextWindow": 8192, "maxTokens": 512}
      ]
    }
  }
}
```

通过 `PG_MODEL_CATALOG_SERVICE` ABI 1 的 `count/at/find` 列表或查询。目录返回的 `model_config.metadata_json` 可供宿主读取费用、图片限制等能力字段。模型级 `baseUrl` 可覆盖提供者地址。密钥优先使用 Core 本次请求的值，再读取配置中的环境变量或字面量。仅将密钥交给可信的提供者地址。命令式密钥尚未接入。

| models.json 的 api | 地址后缀 | 当前传输 |
|---|---|---|
| openai-completions | /chat/completions | Bearer，流式文本、工具和用户图片，DeepSeek 专有思考开关 |
| openai-responses | /responses | Bearer，store=false，推理摘要和签名、函数调用、图文与结构化 text 选项 |
| anthropic-messages | /v1/messages，已有 /v1 时追加 /messages | x-api-key，签名思考与脱敏块、图文、工具及缓存写入分档 |
| google-generative-ai | /models/{id}:streamGenerateContent?alt=sse | x-goog-api-key，图文、思考签名、工具往返和缓存用量 |
| mistral-conversations | /v1/chat/completions | Bearer，图文、思考块、严格工具 Schema、工具调用 ID 归一化与缓存统计 |
| azure-openai-responses | /responses?api-version=v1 | api-key，部署映射、加密思考回放和工具调用 |
| openai-codex-responses | /codex/responses | WebSocket 续传、SSE、账户 ID、缓存键、加密思考、工具及服务等级计费 |

旧版 Codex 使用 `--model openai-codex gpt-5.6-luna --prompt hello`。用户 `auth.json` 内已有的 `openai-codex` OAuth 凭据可自动刷新，刷新时从新令牌读取账户 ID。宿主也可直接提供带账户声明的访问令牌。构建时发现 zstd 共享库后，Codex SSE 在请求回调后以级别 3 压缩，重试复用压缩数据。缺少库时发送原始 JSON。SSE 的 `timeoutMs` 限制等待响应头时间，`maxRetries` 默认 0，`maxRetryDelayMs` 默认 60000。开始接收成功响应后不自动重放。交互式登录见下方设备码和浏览器示例。

Codex 的 `request_options_json` 支持 `{"transport":"auto","sessionId":"example"}`。libcurl 启用 ws/wss 后，默认尝试 WebSocket。连接按目录实例、会话、账户和端点隔离。`auto` 和 `websocket-cached` 仅在参数不变且历史前缀与上次请求及助手输出一致时用 `previous_response_id` 发送增量。`websocket` 复用连接并发送全部历史，`sse` 跳过升级。缺少会话 ID 或 `cacheRetention` 为 `none` 时使用独立连接。

`websocketConnectTimeoutMs` 默认 15000，`timeoutMs` 限制等待下一条完整消息的时间。连接传输失败且尚无输出时回退到 SSE，已开始输出、服务端明确拒绝或取消均不重放。连接空闲 5 分钟或累计使用 55 分钟后过期。宿主持有 `PG_MODEL_SESSIONS_SERVICE` 租约后可调用 `close(ctx,session_id)` 释放指定会话，空切片选择全部。正在执行的请求在返回时关闭对应连接。测试入口为 `services_codex_ws`，无 ws 的构建只执行 SSE 回退场景。


GitHub Copilot 可使用 `COPILOT_GITHUB_TOKEN` 或用户 `auth.json` 中已有的 `github-copilot` 凭据。例如 `--model github-copilot gpt-5.3-codex --prompt hello`。OAuth 刷新会交换访问令牌并查询账户模型，二者都成功才更新凭据文件。安装目录时按 `availableModelIds` 过滤，发请求前再次校验。新开放的模型需要重新加载目录才能列出。默认端点按令牌的 `proxy-ep`、企业域名、个人账户依次解析，显式配置的自定义代理地址优先。尚未接入交互式设备登录。

Cloudflare 聊天模型读取 `CLOUDFLARE_API_KEY` 与 `CLOUDFLARE_ACCOUNT_ID`。Workers AI 示例为 `--model cloudflare-workers-ai @cf/deepseek-ai/deepseek-v4-flash-0731 --prompt hello`。AI Gateway 还需要 `CLOUDFLARE_GATEWAY_ID`，例如 `--model cloudflare-ai-gateway gpt-4.1 --prompt hello`。Gateway 使用 `cf-aig-authorization`，不发送 Authorization 或 x-api-key。Workers AI 使用 Bearer。

用户目录的 `auth.json` 可为这两个提供者分别保存 `type=api_key` 的条目，`key` 存放密钥或环境引用，`env` 对象内的账户和网关 ID 逐字段优先于进程环境。自定义代理地址可在路径中使用 `{CLOUDFLARE_ACCOUNT_ID}` 与 `{CLOUDFLARE_GATEWAY_ID}`。ID 仅允许字母、数字、连字符、下划线和点，不能是单独的 `.` 或 `..`。缺少必需字段时请求在本地失败。System One 分类模型尚未接入。

Azure 使用 `AZURE_OPENAI_API_KEY`。设置 `AZURE_OPENAI_BASE_URL` 或 `AZURE_OPENAI_RESOURCE_NAME`，用 `--model azure gpt-4o --prompt hello` 选择模型。请求先取 `azureBaseUrl` 或环境中的 URL，再取 `azureResourceName` 或环境中的资源名，最后取目录 baseUrl。Azure 根地址自动补 /openai/v1，自定义代理保留路径。Responses 版本按 `azureApiVersion`、`AZURE_OPENAI_API_VERSION`、v1 的顺序取值。

部署名可以通过 `AZURE_OPENAI_DEPLOYMENT_NAME_MAP=gpt-4o=production,deepseek-v4-pro=chat` 指定。单次请求的 `azureDeploymentName` 优先，未映射时使用模型 ID。会话保留原始模型 ID。`--model azure deepseek-v4-pro` 使用 Chat Completions 和 Bearer，发送 reasoning_effort，不发送 DeepSeek 专有开关和提示缓存参数。


Mistral 内置模型读取 `MISTRAL_API_KEY`。示例为 `--model mistral mistral-large-4 --prompt hello`。自定义 baseUrl 不带 /v1。请求选项 `sessionId` 同时设置缓存键与 x-affinity，`cacheRetention: "none"` 禁用。超时限制等待响应头的时间，流开始后可由 Core 取消。模型模块与工具模块共用 utf8proc 依赖，处理非 ASCII 工具 ID。


Google 内置模型读取 `GEMINI_API_KEY`。例如设置好环境变量后，在 CLI 的 create 命令中使用 `--model google gemini-2.5-flash --prompt hello`。自定义 baseUrl 保留版本段（如 /v1beta），密钥仅在请求头中发送。


使用 `--agent-dir DIR --model local example --prompt hello` 选择上述模型，文件放在 `DIR/models.json`。同一会话可再用 `--model` 切换。协议测试见 `tests/services/deepseek.{c,py}`，真实应用宿主和 CLI 路由见 `tests/services/catalog-session.{c,py}`。

### 设备授权登录

构建 `pangu_services_device_login` 后，在交互终端运行 `./pangu_services_device_login /absolute/path/to/agent-dir kimi-coding`。最后一个参数也可以是 `openai-codex`、`meta`、`github-copilot`、`xai`。示例只在终端显示验证地址和用户码。确认这是本人发起的登录后，在提供者页面输入用户码。不要把验证码或授权地址写入日志。Ctrl+C 取消。成功后该提供者的凭据写入指定用户目录的 auth.json，下一次启动使用同一目录。

宿主安装资源插件和模型目录插件后，获取 `PG_DEVICE_LOGIN_SERVICE` ABI 1，在调用线程通过 notify 展示验证信息，用 poll 响应取消。设备码和访问令牌留在服务内。等待授权期间不持有认证锁。成功后加锁重读、替换单个提供者并原子保存。拒绝、超时或提交前取消保留旧凭据。Copilot 登录后重新安装目录以刷新可见模型。默认使用公共 GitHub，登录不会修改策略。

企业登录使用 `PG_COPILOT_DEVICE_SERVICE` ABI 1。只传入可信企业域名，服务从 URL 提取主机名并使用 HTTPS。示例用法为 `pangu_services_device_login AGENT_DIR github-copilot ghe.example.org`。末尾显式加 `--enable-policy` 才会尝试启用符合条件的未配置模型。公共站点可用空字符串代替域名。取消会阻止本地凭据提交，已生效的远端策略仍然保留。

### 已有 OAuth 凭据的刷新

Anthropic 请求优先使用显式密钥或已保存凭据。环境变量按 `ANTHROPIC_AUTH_TOKEN`、`ANTHROPIC_OAUTH_TOKEN`、`ANTHROPIC_API_KEY` 顺序解析，第一项只用于 Bearer 请求头。使用工作负载身份时设置 `ANTHROPIC_IDENTITY_TOKEN_FILE`、`ANTHROPIC_FEDERATION_RULE_ID`、`ANTHROPIC_ORGANIZATION_ID`，可选 `ANTHROPIC_SERVICE_ACCOUNT_ID` 和 `ANTHROPIC_WORKSPACE_ID`。断言文件上限 16 KiB，换取的令牌只缓存在当前目录实例内。

OpenAI 订阅 OAuth 不用于分类。切换凭据后重新加载目录以更新分类列表，旧目录也会在调用时复核凭据。

用户目录 `auth.json` 中的 OAuth 条目使用 `type=oauth`、`access`、`refresh` 和 Unix 毫秒时间戳 `expires`。OpenAI 直连还需原登录返回的 `clientId`。这些字段应由登录流程保存，勿放入项目或模型元数据。xAI、Kimi、Anthropic、OpenAI 直连和 Meta 已支持刷新，OpenRouter 长期凭据直接复用。登录授权界面和其他提供者不在本批验证内。

服务在有效期剩余五分钟以内加锁重读。锁内刷新由模型插件提供，超时 15 秒，成功后原子替换用户凭据文件。失败不会改用环境密钥。开始刷新后即使用户取消也会保存已轮换的令牌。嵌入宿主可使用 `pg_oauth_plugin` 为单个提供者指定可信交换端点，支持 HTTPS 和本机回环 HTTP。常规模型配置中的 `baseUrl` 不会重定向刷新请求。

### 浏览器登录

构建时找到 OpenSSL Crypto 1.1.1 或以上版本后，模型目录会同时注册 `PG_BROWSER_LOGIN_SERVICE`。在交互终端运行以下命令，按提示在本机浏览器打开授权地址。支持 `anthropic`、`openai-codex`、`openrouter` 和 `openai`。最后一种需要宿主提供该安装的稳定 UUID。

```sh
./pangu_services_device_login /absolute/path/to/agent-dir anthropic browser
./pangu_services_device_login /absolute/path/to/agent-dir openai browser "$INSTALLATION_UUID"
```

示例通过 IPv4 回环监听回调。Codex 和 ChatGPT 需要端口 1455，Anthropic 优先使用 53692，OpenRouter 使用临时端口。Ctrl+C 取消。请勿分享或记录授权链接、回调地址和验证码。嵌入宿主可提供非阻塞 `input` 接收粘贴内容，ChatGPT 要求完整回调 URL。Anthropic 还可设置 `copy_code` 直接使用复制码模式。服务在授权成功后更新同一个用户目录的 auth.json。

### 列举已配置认证的模型

构建资源和模型服务后运行 `pangu_services_available /absolute/path/to/agent-dir [provider]`。每行按制表符分隔模型类型、提供者、模型 ID 和认证来源。来源为 `stored`、`oauth`、`environment`、`config` 或 `ambient`。查询不发起模型请求，不触发登录、OAuth 刷新或工作负载令牌交换。过期 OAuth 仍显示为已配置。实际调用仍可能遇到授权失败。

宿主持有 `PG_AVAILABLE_MODELS_SERVICE` 的 ABI 1 租约，调用 `check` 检查单个提供者，或用 `visit` 按目录顺序遍历聊天、分类和图像模型。回调返回非 OK 时立即停止。默认虚拟路由也使用这条检查路径。自定义凭据插件发布 `PG_CREDENTIAL_PROBE_SERVICE` 时须与凭据主表和上下文配对。未提供探测器时，只检查目录和环境配置。OpenAI 订阅不提供分类，Copilot 依据账户允许列表筛选。更换 Copilot 账户后重新安装目录以加载新增的模型。

Bedrock 在可信的提供者 `env` 中读取区域和签名配置，同名项优先于进程环境。请求指定的区域覆盖默认区域，推理配置 ARN 指定的区域优先。勿在项目配置、会话或日志中保存凭据。

### 离线可编程模型

宿主链接 `PanGu::services_deepseek`，在独立作用域安装 `pg_faux_plugin`，通过 `PG_FAUX_SERVICE` 的 `queue` 排队助手消息或响应工厂。默认模型为 `faux/faux-1`，也可以传入多模型目录。通过 `PG_MODEL_CATALOG_SERVICE` 取得模型配置，用 `PG_MODEL_SERVICE` 的 `request_events` 驱动 Core。完整调用见 `tests/services/faux.c`。

- 消息入队时深拷贝。工厂和模型配置由宿主持有到卸载。请求线程同步执行工厂，可通过 owner 检查取消，同一插件实例一次执行一个请求。
- 用 `sessionId` 模拟前缀缓存，`cacheRetention: "none"` 跳过读写。每 4 个 UTF-16 单元估算一个 token，分块保留完整 UTF-8 字符。将 `min_tokens` 和 `max_tokens` 设为相同值可固定分块。
- 请求选项 `{"deferred":true}` 返回含 id 的 `deferred_json`。随后用同一模型和 `{"fetchDeferred":"返回的 id"}` 获取结果，或通过 `cancel` 取消。首次完成后重放已保存的消息，卸载释放队列、会话和延迟记录。只用合成数据测试。

### Radius 动态模型目录

构建 `pangu_services_radius_refresh` 后，运行 `./pangu_services_radius_refresh /absolute/path/to/agent-dir`。用户目录下的 auth.json 或进程环境 RADIUS_API_KEY 提供凭据。缺少凭据时只读取已有目录。默认网关为 https://radius.pi.dev。第二个参数可指定受信任网关，该网关将接收凭据。不要使用来自项目的地址。

宿主可用 `pg_radius_catalog_plugin` 和 `pg_radius_config` 在新作用域安装目录。设置 `allow_network=1` 时请求网关的 /v1/config，失败时保留旧作用域。成功后从新租约读取目录并使用同一作用域的模型服务。已持有的目录指针只在原租约内有效。刷新在安装线程同步执行，可用 cancel 中断网络操作。

缓存按提供者写入用户目录的 `models-<provider>.json`，重新安装时检查网关是否一致。默认模型目录离线恢复 radius 的默认网关快照。自定义网关需用相同配置重新安装，建议使用独立的 `radius-dev` 等提供者名。账号目录整体替换内置项，空目录表示组织已禁用全部内置模型。用户显式配置的模型仍保留。

### 模型切换与会话续接

除直接传输会话的 pi-messages 外，聊天请求在序列化前跳过失败和已取消的助手消息。会话中仍保留这些记录。切换到其他模型后不回放原模型的思考和签名。模型不支持图片时，用户及工具消息中连续的图片会替换成一条文字说明。

并行工具调用先匹配已有结果，为未返回的调用补充 `No result provided`，随后发送这组工具之间插入的系统消息。补充的结果只用于本次请求，不写入会话。Chat Completions 转换其他模型的复合调用 ID 时保留条目标识，并对过长 ID 加入短哈希。

### 流式请求重试

OpenAI Chat 和 Responses、Azure、Anthropic、Gemini 和 Vertex 可通过 Core 的 request_options_json 指定 {"maxRetries":2,"maxRetryDelayMs":60000,"timeoutMs":30000}。默认不自动重试。每次尝试独立计时。网络错误和 HTTP 408、409、429、5xx 支持重试，x-should-retry 响应头可覆盖状态判断。优先采用 retry-after-ms，其次采用 Retry-After，缺省时使用带随机抖动的指数退避。服务器指定的延迟超过上限时立即报错，零表示不限制。等待中可取消。收到成功流后即使输出截断也不会重放。请求体钩子只执行一次，响应钩子收到最终 HTTP 响应。

Bedrock 默认最多尝试 3 次，可通过 `AWS_MAX_ATTEMPTS` 调整总次数。显式请求选项 `maxRetries` 优先，表示首次尝试之外的重试次数。仅重试连接故障、限流和可恢复的服务错误，成功响应开始后不重放。

## Optional Code Mode and tool discovery

Build with QuickJS 2025-09-13-2 (Bellard, MIT). Set the two paths to the
directory containing quickjs.h and the matching static library.

```sh
cmake -S . -B build/code-mode -DPANGU_BUILD_SERVICES=ON -DPANGU_BUILD_AGENT=ON \
  -DPANGU_SERVICES_CODEMODE=ON -DPG_QUICKJS_INCLUDE_DIR="$QJS" \
  -DPG_QUICKJS_LIBRARY="$QJS/libquickjs.a"
cmake --build build/code-mode --target pangu_services_codemode_test pangu_services_codemode_durable
ctest --test-dir build/code-mode -R codemode --output-on-failure
```

Link the consuming host to `PanGu::services_codemode`. Keep one configuration
and nested loop per conversation. Install `pg_codemode_plugin` with a
`pg_codemode_config` pointing to the approved source tools and their hooks.
Keep source leases alive through disposal. Acquire `PG_CODEMODE_TOOLS` ABI 1
as a `pg_tools_service` and aggregate its public tools with the model's
direct tools. See `tests/services/codemode.c` for a complete Core caller.

Supply both deferred and activate callbacks to expose tool_search. Stage
loaded names in the current branch until successful tool commit. Refresh
declarations for the next request. Keep the two tools returned by
`pg_codemode_model_tools` in the nested registry only. Their inference and
catalog tables are borrowed. The availability predicate checks configured
authentication without returning secrets. The synchronous inference adapter serializes model calls.
For concurrent Durable tools supply nested_start, nested_next and
nested_release together in place of nested. The --parallel integration
scenario in codemode-durable.c demonstrates reverse completion order,
replay of cached results in delivery order, and cleanup of pending calls.

For Durable see `codemode-durable.c`. Its example writer uses a temporary
test directory. In a host use a private directory per execution with stable
names across retries. The writer receives raw bytes. Without a writer the
script still returns images and a truncation notice. The integration test
uses separate processes and checks both JSONL and SQLite.


## MCP HTTP OAuth clients

With HTTP and OpenSSL Crypto enabled, link `PanGu::services_mcp_oauth`
and include `pangu/services/mcp-oauth.h`. Pass a `pg_mcp_oauth_config` to
`pg_mcp_oauth_plugin` instead of installing the HTTP transport separately.
The plugin publishes the same tool and resource services. Use trusted
configuration only. Keep HTTP token and unauthorized callbacks unset.

Supply an exact redirect URI and a synchronous browser callback. Check
the redirect origin and path before returning decoded code, state and
optional issuer. Keep those buffers valid until the next host callback.
The plugin verifies state and issuer and exchanges the code using S256.
Set client_id for a registered public client or leave it empty for dynamic
registration. Host code supplies the browser and loopback listener.
For a pre-registered confidential client, pass client_id and client_secret
from trusted host settings. The plugin prefers client_secret_basic and
falls back to client_secret_post when advertised. A cross-origin token
endpoint for a configured secret requires a trusted metadata_url. Secrets
are copied during install and excluded from the browser URL and saved record.
Use client_name to customize dynamic registration.

For CIMD, pass a trusted HTTPS client_document_url with a non-root path
instead of client_id. Supply the matching registered redirect_uri. The
authorization server must advertise public CIMD support. If it advertises
issuer identification, the callback must return the issuer. Otherwise use
a separate registered document and callback path for each MCP endpoint.
The plugin does not publish a client document or select a third-party identity.

Share one pg_mcp_grant across connections using the same credentials and initial record to serialize token rotation. Destroy it after all participating connections close. Store save records privately
and atomically, indexed by the exact server URL. Supply saved_json when
reopening. Never log these records, authorization URLs or callback values.
Without save the scope retains tokens only in memory. The transport retries
once after refreshing on 401 or requesting the combined scopes on 403.
See tests/services/mcp-oauth.c and mcp-oauth.py for a loopback exchange
and negative cases using synthetic credentials.

### Android arm64 static host smoke test

On Linux, set ANDROID_NDK_HOME to the NDK (tested with 28.2.13676358).
Use an Android arm64 prefix containing libuv 1.48, libcurl and utf8proc
with static archives and pkg-config metadata. From the repository root run

```sh
prefix="$PWD/build/android-deps/prefix"
ndk="$ANDROID_NDK_HOME"
out=build/android-services-static
export PKG_CONFIG_LIBDIR="$prefix/lib/pkgconfig"
cmake -S . -B "$out" \
  -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=26 -DANDROID_STL=c++_static \
  -DCMAKE_FIND_ROOT_PATH="$prefix" -DCMAKE_EXE_LINKER_FLAGS=-static \
  -Dpkgcfg_lib_PANGU_UV_uv="$prefix/lib/libuv.a" \
  -Dpkgcfg_lib_PANGU_UV_dl="$ndk/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libdl.a" \
  -DCMAKE_CROSSCOMPILING_EMULATOR=/usr/bin/qemu-aarch64 \
  -DBUILD_SHARED_LIBS=OFF -DPANGU_BUILD_SERVICES=ON \
  -DPANGU_BUILD_AGENT=OFF -DPANGU_BUILD_TUI=OFF \
  -DPANGU_SERVICES_IMAGES=OFF -DPANGU_SERVICES_RESOURCES=OFF \
  -DPANGU_SERVICES_MCP=OFF -DPANGU_SERVICES_MCP_HTTP=OFF
cmake --build "$out" --target pangu_services_embed pangu_services_execution_test pangu_services_host_test
ctest --test-dir "$out" -R '^services_(embed|execution|host)$' --output-on-failure
```

The execution test uses --injected-only on mobile. The host callback receives
the shell arguments and supplies the result without launching a shell.
QEMU user mode covers the NDK binaries and plugin lifecycle. Device sandbox
and application integration still require a device or system emulator.

### 服务生命周期测量

在 Linux、macOS 或 Windows 的服务构建中运行 `ctest --test-dir build/code-mode -R '^services_lifecycle$' -V`，按实际构建目录替换路径。测试通过 `pangu_services_profile` 安装模型目录和文件工具，使用回环服务，不读取真实凭据。Linux 和 macOS 通过 /dev/fd 与 fcntl 统计有效描述符，排除采样目录自身。Linux 还通过 /proc 独立核对，并复用 `tools/integration/resource_sampling.py` 的进程采样和握手。Windows 使用进程句柄数及 libuv 的 CPU 和常驻内存读数。启用图片组件时，GIO 加载后的异步初始化会改变 Windows 进程句柄数，因此采样前等待稳定，超时即失败。

预热后连续运行两轮，每轮在四个独立宿主中用相同的会话名发起请求。启用 ws 时应保持四条独立连接，无 ws 时验证 SSE 释放。每轮八个工作线程校验参数并读取 4 KiB 文件共 1,024 次，之后每个宿主替换文件工具 32 次。半数宿主主动关闭会话，其余直接撤销目录。检查实际内容、旧租约、注册撤销、连接归零以及销毁后回到预热时的句柄数量。Linux 额外检查线程数。

`idle_cpu_us` 是 250 毫秒空闲窗口与采样握手的进程 CPU 时间，`read_cpu_us` 含线程创建与回收，`reload_cpu_us` 为工具替换阶段的进程 CPU 时间。计时分辨率不足时可能显示零。常驻内存用于比较运行阶段，分配器保留的内存不直接判作泄漏。Windows 图片组合与 Linux 无图片组合的绝对占用不可直接比较。

## Native UI example

With resources and testing enabled, build the demo module. On Linux x86-64
use a new private directory under your control. Native packages execute with
the privileges of the CLI. Never point this flag at an untrusted checkout.
The demo displays its configuration on screen, so use public values only.

```sh
cmake --build build/code-mode --target pangu_services_ui_demo
root=$(mktemp -d)
pkg="$root/packages/ui-demo"
mkdir -p "$pkg"
cp build/code-mode/src/services/libpangu_services_ui_demo.so "$pkg/module.bin"
cat > "$pkg/pangu.json" <<'EOF'
{"name":"ui-demo","version":"1","entry":"module.bin","platform":"linux","arch":"x86_64","abi":5}
EOF
```

Start the CLI with `--tui --extensions-dir "$root"`. Run
`/extensions install ui-demo`, select Red or Blue, confirm and enter a
message to see a notification. With the optional runtime command registry,
look for `Show UI demo status` in `/commands` and run `/ui-demo` to print
`UI demo ready`. Removing the package also unregisters the command.
The example also publishes a color status,
a panel and a read tool label. Try `/extensions config ui-demo {"x":1}`,
then `/extensions config ui-demo default`. Reconfiguration rebuilds the
package, replacing any pending prompt. Use `/extensions remove ui-demo`
to clear the registration. Package files stay in the trusted directory.

Embedders install pg_ui_plugin before pg_extensions_plugin and dispose in
reverse order. Poll PG_UI_SERVICE on the owner thread. Copy each snapshot
before answering, and discard missing IDs after a reload. Configuration
is optional via PG_EXTENSION_SETTINGS_SERVICE ABI 1. See services_extensions
for a dynamic loading and reply example without a terminal.
