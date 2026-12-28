# C11 双竞品性能对照

NullClaw 是轻量化候选，ZeroClaw 是功能覆盖较广的性能候选。两个仓库只为性能实验提供源码。PanGu 的功能范围由已有产品文档决定，只有用户明确点名才借鉴某项功能。禁止删减默认功能、切换默认存储或省略校验以改善成绩。

除文末“当前会话日志”外，本文涉及 v1 全量快照、ABI 2、旋转暂存、reflink 克隆或 rename/exchange 的段落均为历史测量和归因，不描述现行 JSONL v3 格式。

## 重现本轮

在 Ubuntu 24.04 WSL2 x86-64 使用 GCC 13.3、Zig 0.16.0 和 rustc 1.100.0，准备默认完整 Release 的 build/p1session 和 libgit2 运行库。Git 忽略 references/，脚本可取回固定提交。已经存在的仓库必须干净且提交一致，脚本不会覆盖本地修改。需要系统 curl、ldd、strip、Python 3；若 Ubuntu 24.04 测量容器未安装 curl，先在容器内安装同一发行版 curl 包并记录版本。模型服务只监听回环地址，测试进程使用临时 HOME 和合成密钥。首次构建需要联网拉取工具链依赖。

```bash
source build/p1session/env
cmake --build build/p1session --target pangu_agent_cli pangu_agent_profile --parallel 3
bash tools/integration/claw-build.sh
python3 -B tools/integration/claw.py >build/claw/results.json
# 需要提前保留优化前的同配置 CLI
python3 -B tools/integration/claw_reopen.py build/claw/before >build/claw/reopen.json
```

[本轮归档](../../docs/measurements/p1-claw-linux.json)合并两份结果。主程序统一去符号，共享库按实际路径去重。另用独立探针确认是否调用 curl，再加入其额外依赖。此口径不包含证书、SDK、所有可选工具或安装缓存。运行中峰值使用 Linux wait4，不能当成整个进程树的同时驻留量。

每个场景预热一次，轮换次序各九次。独立空用户目录，操作系统缓存保持自然状态。帮助命令要求成功退出。单轮使用标准 CLI、新建会话、固定提示词和模型名。计时从 fork 到服务端收到请求头、再到程序退出。端点要求唯一请求、正确模型与用户输入，进程必须成功退出并输出端点生成的随机答案。保留各自默认系统提示和工具声明，允许原生流式或非流式协议。任何失败都不出排名。比较各项中位数，严格小于两者才算领先。退出成功仅表示测量完成，验收读取 beats_both 和 all_metrics_pass。

这组实验只覆盖命令行入口与一次合成回复。实际工具、长会话重开、并发、真实模型、TUI、Core 及 ARM 环境需要独立证据。P1 既有对照和预算继续生效。

## P1 完整 CLI 和跨架构扩展

桌面专用 Release 需要 GCC 13、LLD、qemu-x86_64 和 binutils。PanGu 对象使用 -Oz，仅 CLI 采用 LLD 安全折叠和两轮独立 Markdown 会话采集的函数顺序。每次从无排序链接开始，核验排序后的符号。私有 curl 使用 -Oz 和双任务 LTO，保留压缩与网络协议，系统工具不变。按相同复制方式重复部署时同步记录映射 RSS 和峰值，不把副本替代正式 strip 输出。使用 profile_product.py 的 --mapping-diagnostic 在 500 ms 空闲后单独采集 smaps，按设备和 inode 识别程序映射，写时复制页与匿名页可能重叠。正式计时不加这个选项。

Linux Release 的 LLD 链接启用 `-O2` 合并可共享字符串的公共后缀。编译参数仍为 `-Oz`，安全折叠与布局采集不变。桌面专用包从校验过的 curl 8.23.0 压缩包独立解压，沿用 ARM Linux 的 `boards/curl-linux-lazy-init.patch`。HTTP 通用随机数使用系统 getrandom，失败时回到原库。OpenSSL 3 在首次使用 TLS 或其密码接口时初始化，网络库及其依赖仍全部计入运行闭包。系统 libcurl、其他平台和 SDK 使用方不依赖该补丁。新增 `python3 -B tools/integration/boards/curl_tls_probe.py native --curl build/p1race/prefix/bin/curl` 校验本地 CA、默认不受信、主机名、TLS 1.2 与 OpenSSL 配置限制。HTTP 首次请求数据不能外推 HTTPS 连接。

Ubuntu 24.04 专用包的私有 libcurl 静态链接 Zstd、Brotli 解码器、libpsl、libidn2 和用到的 libunistring 对象。归档符号对外隐藏。依赖更新需要重建私有库，保留对应版本源码、重链接材料及安装包内的许可。check_idn.py 通过本机服务器验证 IDNA、公共后缀 Cookie 拒绝、合法父域 Cookie 和 Brotli。check_private_curl.py 用安装目录运行完整一轮并核验实际加载路径。完整闭包统计仍含私有库及传递依赖。主程序保留静态 Codex 请求编码器。更新 Zstd 时需重建两者。构建脚本检查 ELF 依赖、符号和真实 HTTP(S) 解码、损坏响应及证书拒绝，安装包保留 Zstd 许可。复测见[本地归档](../../docs/measurements/p1-tui-idle-local.json)。

在已准备好上面的两个参考构建、Pi 差分目录、libgit2 源码、Buildroot 的 curl 8.23.0 缓存和 Ubuntu 开发依赖后，从项目根执行。脚本只在 build 目录组装 Release。保留默认服务、SQLite、TUI 和 SDK，使用按需加载的私有 libcurl/OpenSSL/SQLite、静态 libgit2、静态链接用到的小型系统库 libuv/utf8proc/yaml/expat/PCRE2-8、静态 libgcc、按节回收和 RELR；通用发行配置仍使用动态系统库。libgit2 只服务 PanGu 内存 ignore 匹配，因此该专用依赖构建不含未消费的 Git 网络传输/NTLM；这不是删除 PanGu 产品能力。私有 libcurl 与系统 curl 的通用协议集合不同。PanGu 使用的 HTTP(S)、HTTP/2、WebSocket、代理、TLS、GSSAPI、IDN 和压缩保留。系统 curl 工具不替换，第三方插件依赖其他 libcurl 协议时需独立验证。此构建未替换通用发行配置。静态进入主程序的 yaml/expat/uv/utf8proc/PCRE2-8 不再随发行版共享库自动获得运行时安全更新，发布必须用固定依赖版本重建。完整闭包统计必须把按需加载的 libcurl、SQLite 及其传递依赖计入，lazy 只降低启动闭包和未使用路径内存，不能算作删除运行依赖。

```bash
bash tools/integration/claw-release.sh
export PANGU_CLAW_BUILD=$PWD/build/p1race/app
export PANGU_CLAW_LIB=$PWD/build/p1race/installed/lib
export PANGU_CLAW_STAGE=$PWD/build/p1race/new
b=build/p1race
python3 -B tools/integration/claw.py >"$b/current.json"
python3 -B tools/integration/claw_load.py >"$b/current.jsonl"
```

扩展场景独立 HOME，预热编号 0，正式编号 1–3，按项目轮换。读取随机文件内容，验证下一次模型请求和最终输出。并发要求 4 个 CLI 存活区间相交，计最早启动到最后退出和最重单进程 wait4 峰值。此处没有计算进程树合计。历史场景验证 64 次请求、每次 16×64 字节、前序全部回答及顺序。流式逐片发送，非流式返回同样文本。使用本地确定性模型端点，不代表推理性能。

两参考项目默认历史上限在第 52 次请求无法保持规定输入，一个触发压缩，一个丢失前序回复。保留默认失败。扩展另用公开配置设 256 条历史和 131072 上下文，ZeroClaw 启用原生工具。NullClaw 交互输入自带等待，180 秒控制器在约 60 轮超时，扩展控制器允许等待 600 秒，等待时间全部计入原始耗时。不得据此把默认失败改判通过。PanGu 使用默认 JSONL；早期历史段落对应 ABI 2。当前 ABI 3 static 复测已按相同负载完成，现行格式见文末“当前会话日志”。

### ABI 3 static Linux 最终结果

[CLI 对照](../../docs/measurements/p1-claw-static-2026-12-25.json)与[扩展对照](../../docs/measurements/p1-claw-extended-static-2026-12-25.json)使用当前 ABI 3 static 构建；原始扩展行保存在同名 `.jsonl`。完整 Release 回归 118/118。PanGu 主程序 3844400 B，启动 ELF 闭包 6206344 B，完整网络运行闭包 19625824 B；单轮 request/elapsed/peak 中位数为 6.982812/8.347445 ms、10624 KiB，help 为 0.957259 ms/2944 KiB。read/parallel/history 中位数分别为 9.532561 ms/10752 KiB、18.441168 ms/11008 KiB、119.232283 ms/11520 KiB，六项耗时和峰值均严格低于 NullClaw 与 ZeroClaw。NullClaw history 为 193372.636998 ms/11776 KiB，ZeroClaw 为 371.453644 ms/40896 KiB。

仍未全胜：help elapsed 输给 NullClaw 的 0.845502 ms，严格 `elf_bytes` 也输给 NullClaw，因为 PanGu 的 lazy 网络/SQLite 运行闭包计入该字段，而 NullClaw 外部 curl 只在 `elf_plus_curl_bytes` 中计入。按 curl-inclusive 公平闭包 PanGu 19625824 B 低于 NullClaw 25850032 B 和 ZeroClaw 59155808 B。`all_metrics_pass=false`；ABI 3 ARM 虚拟板对照见下节，峰值缺口和 ARM32 NullClaw 缺口仍未消除。

### ARM 虚拟板

先按 boards 说明准备两种 full.ext2 和交叉工具链，安装对应 Rust musl targets，Zig 固定 0.16.0。单核 TCG，256 MiB，无交换，180 秒内登录。每次复制干净镜像，三次独立冷启动，任务按轮换运行。900 秒是客机任务控制器上限，登录门槛独立。ARM32 的 NullClaw 在 qq.zig 的 64 位原子操作编译失败，保留未覆盖。不得删掉通道再报完整版本。虚拟板不覆盖真机耗电、闪存掉电和物理时序。

```bash
export PATH="$PWD/build/claw/zig-x86_64-linux-0.16.0:$PATH"
for a in arm64 arm32; do
  bash tools/integration/boards/claw-build.sh "$a" pangu
  bash tools/integration/boards/claw-build.sh "$a" zeroclaw
done
bash tools/integration/boards/claw-build.sh arm64 nullclaw
python3 -B tools/integration/boards/claw_guest.py arm64 >"$b/arm64.guest"
python3 -B tools/integration/boards/claw_guest.py arm32 --names pangu zeroclaw >"$b/arm32.guest"
python3 -B tools/integration/claw_report.py "$b/current"
```

汇总拒绝丢失或重复的样本。缺席的架构、对手、未满足的默认功能与性能门槛都不能判为整体验收通过。负载并发与后台交叉编译可能影响耗时，保留当次数据，独立空闲复测另列。

[ABI 3 ARM 对照](../../docs/measurements/p1-arm-reference-abi3-2026-12-25.json)和两份 JSONL 原始样本已按上述命令在编译结束后的空闲宿主上完成，三端二进制哈希逐行核验。ARM64 中位数：PanGu read/parallel/history 耗时 485/1006/1791 ms，低于 NullClaw 977/2945/214849 ms 和 ZeroClaw 2149/5616/10454 ms；对应峰值 8960/9060/9572 KiB，低于 ZeroClaw 25884/26104/27232 KiB，但高于 NullClaw 的父进程 wait4 峰值 5428/5428/5592 KiB。ARM32 对 ZeroClaw 六项中位数均严格领先：read 5338 ms/7200 KiB 对 23449 ms/28396 KiB，parallel 1357 ms/7516 KiB 对 7084 ms/28824 KiB，history 2837 ms/7756 KiB 对 11558 ms/29368 KiB。相对上一轮 ARM 存储归档，PanGu ARM32 history 耗时下降 95.9%、ARM64 history 耗时下降 59.2%，两种架构各项峰值下降 13.1%–21.5%。NullClaw 会派生 curl，父进程 wait4 不计算该子进程内存；此指标不是进程树合计。ARM32 NullClaw 上游编译缺口保留，`beats_both` 为 null，`all_metrics_pass=false`。

### 默认功能和运行时内存归因

```bash
python3 -B tools/integration/claw_resident.py >"$b/resident.jsonl"
python3 -B tools/integration/claw_resident.py --history >"$b/reshist.jsonl"
```

[诊断样本](../../docs/measurements/p1-claw-resident.json)来自独立运行，不能混入计时。模型端点收到请求后暂缓返回，从本次观察进程的子树读取 Linux smaps 与 smaps_rollup。PSS 按共享比例计，顺序读取各进程，近似同一时点。单轮和工具场景各一次预热、三次轮换。长会话只做一次诊断，保存第 1 和 64 次请求。wait4 高水位与请求时点的进程树 PSS 分列。后者不代表峰值，不能替代原验收指标。

PanGu examples/agent/product.c 默认安装文件插件，执行工具由 --exec-tools 选择。NullClaw src/agent/cli.zig 调用 allTools，src/capabilities.zig 将运行时工具清单写进提示词。ZeroClaw 按 Cargo.toml 的默认 agent-runtime、default-channels、ACP、gateway、Prometheus 和 schema-export 构建。工具场景实见 PanGu 的三个原生工具、NullClaw 提示词中的 21 个加载项、ZeroClaw 的 44 个原生工具。这个计数只能说明模型接收的能力清单，未逐工具验证可执行性，不能给整个产品的功能多少排序。默认 CLI 不启动 TUI，不能把 TUI 的全部功能归入运行中内存成本。

单轮请求时 PanGu 进程内的 libcrypto 映射驻留 3644 KiB，NullClaw 另起 curl，不能把 curl 的内存算作零，也不能把其独立峰值与父进程峰值直接相加。PanGu 额外注册 bash 的九轮交替诊断只测试注册，未执行命令，未发现稳定的额外内存负担。保留原 RSS 门槛。进一步归因关注请求期间的依赖触页、历史缓冲和持久写入，避免削减功能。

## P1 分段写入与按需加载复测

Linux 完整性能构建和虚拟板镜像显式选择 `PANGU_AGENT_SQLITE_LAZY=ON`。通用构建仍直接链接，静态目标不依赖 dlopen。按需模式需要 Linux libsqlite3.so.0 和构建时的 sqlite3ext.h。首个数据库操作解析所需函数表，进程内保留同一份库。SQLite 选择失败必须报错，普通 JSONL 仍可用。使用真实 SQLite 创建探针确认加载路径，将 SQLite 及其依赖计入完整 ELF。ARM 镜像保留该库，客机完成计时后还需创建、检查数据库文件头并重开。

在构建前保存旧版去符号 CLI 为独立目录中的 pangu，保证其 HTTP 库可解析。下列步骤沿用上节构建、环境和镜像，b 为 build/p1race/next，before 为旧版二进制路径。Pi 对照单独使用已安装 CLI 和固定的 Node、Pi 哈希。每个场景 3 次轮换，不将其峰值与独立 C 观察器的数据混排。

```bash
b=build/p1race/next
mkdir -p "$b"
cp "$before" "$b/before"
export PANGU_CLAW_STAGE=$PWD/$b/stage
python3 -B tools/integration/claw.py >"$b/full.json"
python3 -B tools/integration/claw_load.py >"$b/full.jsonl"
for a in arm64 arm32; do
  mkdir -p "$b/$a"
  ln -sfn "$PWD/build/p1race/$a/bin" "$b/$a/bin"
  opts=()
  if [ "$a" = arm32 ]; then opts=(--names pangu zeroclaw); fi
  python3 -B tools/integration/boards/claw_guest.py "$a" "${opts[@]}" >"$b/$a.guest" || exit 1
done
python3 -B tools/integration/claw_storage.py "$(dirname "$before")" >"$b/io.json"
python3 -B tools/integration/claw_reopen.py build/claw/before >"$b/reopen.json"
 # baseline_profile 指向独立保留的 v1 性能宿主，同目录需有对应探针
python3 -B tools/integration/profile_journal.py build/p1race/app/pangu_agent_profile "$baseline_profile" >"$b/journal.json"
cli=build/p1race/installed/bin/pangu_agent_cli
export NODE_COMPILE_CACHE=$PWD/build/p1session/node-cache
for mode in headless parallel tui long; do
  opts=()
  case "$mode" in
    headless) opts=(--headless) ;;
    parallel) opts=(--headless --parallel 4) ;;
    long) opts=(--long-pty) ;;
  esac
  python3 -B tools/integration/profile_read.py --default-cli "$cli" --baseline-cli "$b/before" \
    --node build/package/bin/node --pi-cli build/pi-product/c06-install/node_modules/@earendil-works/pi-coding-agent/dist/bundle/cli.js \
    --repeats 3 --output "$b/$mode.json" "${opts[@]}"
done
python3 -B tools/integration/claw_archive.py "$b" "$cli"
```

## 历史实验（仅对应归档版本）

默认 v1 的文件每行仍是完整快照。内置写入用偏移复用已编码的不可变数组前缀，封装对象只序列化一次，使用 libuv 向量写入。分段后仍按实际发布的每行长度计算逻辑字节。CLI 的 /proc/io 统计取第 1 到 64 次请求之间的差值，含终端和网络。存储专项使用标准 profile 宿主，64 轮、128 次提交，分别测 v1 和显式增量模式，逐次验证重开。两种统计窗口、宿主、负载不同。两种模式保持原同步及事务边界。禁止拿增量模式分数代替默认产品。

### 复用已发布数据块和延迟加载技能匹配器

[本轮复测](../../docs/measurements/p1-arm-storage.json)沿用上面的标准输入、脚本和阈值。Linux 桌面使用上一轮 stage/pangu 为配对版本，正式重开仍对照 build/claw/before。运行时分开保存各项退出状态，重开耗时失败也保留样本，继续执行独立的存储与虚拟板验证。claw_archive.py 可选读取同目录 diagnostics.json，额外复测不参与正式判定。

默认 JSONL v1 仍在私有文件写完且 fsync 成功后才 rename。Linux 有可复用的独占暂存文件时，可通过 FICLONERANGE 共享上一次发布的完整块。只校验刚复制的范围。目标字节与内存记录不符时从块首重写，防止外部编辑混入新提交。文件系统不支持时保持原分段写入。旧读者、外部改写和失败重试分别由 agent_tree 和 agent_session 检查。普通 ext4、虚拟板 ext2 没有测得共享块的收益。XFS 使用独立启用 reflink 的临时文件系统，claw_storage.py 的工作目录与 observer 链接放在该文件系统，使用同一组二进制。/proc/io 的 write_bytes 是进程归因统计，不能直接推断闪存实际写入量。

ARM 完整构建显式启用 PANGU_SERVICES_LAZY_GIT2。Linux GCC/Clang 及 libgit2 1.9 组合在扫描技能目录时加载 libgit2.so.1.9，每个匹配器持有库引用至销毁。镜像保留库并计入完整体积，客机在定时场景之后创建技能目录并重载。常规配置保持直接链接。桌面可在使用共享 libgit2 的构建中开启同一选项并运行 services_resources 和 agent_lazy_git2。仅在 SQLite 延迟加载配置上测完整依赖的桌面脚本使用静态 libgit2，不能将其直接用于估算另一种动态部署的体积。

### ARM C++ 运行库和默认会话写盘

[原始样本](../../docs/measurements/p1-arm-runtime.json)沿用 256 MiB 单核无交换虚拟板、三次冷启动和同一 64 轮历史校验。只改 ARM 最终链接，桌面与 Pi 性能复用前轮。按原流程重建两架构 full 镜像和 claw 客户端，运行 claw_guest.py、claw_archive.py。构建使用交叉工具链的 libstdc++.a，局部搜索路径同时覆盖 CMake 显式生成的 -lstdc++，链接器回收未引用节。full_image.py 在 strip 前查已定义的异常运行库符号，并核对运行闭包。完整 CLI 加共享依赖和证书，ARM32 从 14107439 降至 12542547 B，ARM64 从 17062471 降至 15245287 B。CLI 自身体积增加。ARM64 长会话耗时从上轮中位 4.39 秒变为本轮 4.63、22.33、22.42 秒，保留回退。跨批次未交错配对，不能把速度变化归因于链接。

Linux 按前文设置 PANGU_CLAW_STAGE 为已测的三个 Release 程序所在目录，确保 PATH 中有 strace。单独运行 python3 -B tools/integration/claw_syscalls.py，按 sha256 对照 cli.samples 后保存为 linux_history_syscalls。每款一次，含子进程和失败调用，错误单列。只计调用次数，不纳入计时，不从次数推断写入字节或断电恢复能力。

PanGu 的 src/agent/storage.c 中 publish_json 保持写私有文件、同步再替换。ZeroClaw 的 crates/zeroclaw-kernel/src/agent/loop_.rs 交互分支向 history 追加消息，按 should_autosave_user_message 决定是否存入记忆。NullClaw 的 src/agent/cli.zig 调用 collectCliDebouncedInput，src/config_types.zig 默认等待 3000 ms。三者的模型输入经过相同历史校验，但保存语义和输入等待不同。Linux 跟踪结果不能代替 ARM 板内计时。

### 默认 v1 大记录分段写回

[本轮全量数据及诊断](../../docs/measurements/p1-writeback.json)采用原有 claw.py、claw_load.py、claw_guest.py、claw_archive.py 和 Pi 工作负载。ARM Release 采用 -Os 与函数、数据分节。保留 256 MiB 单核无交换 ext2、每架构三次冷启、原历史及工具校验。没有实板或真模型结论。后续 guest 行附加 host_wall_s 与 qemu_cpu_s，含启动作业的 shell 开销，不进入正式 elapsed_ms。首次计时冒烟见 context_smoke。

Linux 回收私有暂存文件时，若前一代待补数据和新快照均至少 128 KiB，在两者边界先对截止至 64 KiB 对齐处的已写范围发出 SYNC_FILE_RANGE_WRITE。仍逐次完整 fsync，再原子发布。Linux 上用 strace -f -e trace=sync_file_range -e inject=sync_file_range:error=ENOSYS 运行 pangu_agent_test 验证不支持预写回时的路径。桌面配对 storage_bytes 仍为 44126208，syscw 从 252 增至 331。不能把等待下降算成写入量下降。

writeback_diagnostics 中 compare 为同一次启动分别执行前轮和本轮完整 CLI，三个冷启按旧新、新旧、旧新轮换。每次独立目录，复用 history 的 64 轮输入和输出校验。诊断另用 LD_PRELOAD 包装 fsync、curl_multi_poll、pwritev，以 CLOCK_MONOTONIC 计微秒和返回写入字节。ARM32 同步中位 28.51 → 18.28 秒，整段 41.22 → 37.06 秒，第二次整段变慢。ARM64 配对 4.15 → 4.53 秒。control 仅将新构建的 libpangu_agent.a 中 storage.c.o 换为旧源码按相同参数编译的对象后重新链接，ARM64 4.40 → 4.22 秒。pair 用前轮二进制在 ZeroClaw 前后跑，4.51 和 4.53 秒。正式样本与诊断独立，历史 22 秒异常缺同期宿主计时，仍无法确定原因。

### 文档历史、请求正文和 ARM64 运行库

[本轮原始结果](../../docs/measurements/p1-snapshot-spans.json)保持上述 Release 组合及全部门槛。文档索引在发布前预留容量，草稿只保存变更后缀。内置 v1 用第三个数组标记共享文档历史，第三方整文件实现作逐字节对照。模型适配器用 pangu_core_prepare_payload_override 保留原请求，钩子提供覆盖值时才返回独立对象。原 SDK 入口仍返回独立对象。两条路径都验证 JSON，回调和错误语义相同。

交错存储测试使用上轮 CLI 与本轮 CLI，分别 753.71 和 685.51 ms。第 1 至 64 个请求之间发布增长 21972610 B，实际 write_bytes 均为 44126208 B。v1 包含每个历史版本的完整快照。旧读者持有的文件不能原地追加，两份交替文件在没有共享块的 ext2 上都需要补齐缺失记录。相同内容没有减少物理写入，v2 结果不代替 v1。

ARM64 全量构建需要 ld.lld，旧版缓存需重建 OpenSSL。固定 musl 1.2.5 镜像使用 LLD 的 pack-relative-relocs，full_image.py 验证 libssl 和 libcrypto 的 DT_RELR。本轮使用现有同一批 ARM64 对象按 OpenSSL 生成的链接命令重新链接，CLI 也重新链接并核验哈希。板内 curl 访问本机 HTTPS，显式信任测试 CA 成功，不信任返回 60。未替换模型负载。arm64_before_relr 保留改动前的三次全产品对照，最终对照包括共享同一套库的参考程序。

arm64_smaps 是额外的三次冷启诊断，交替执行旧版及本轮 CLI，在 curl_easy_perform 前读取 /proc/self/smaps 并按映射汇总 KiB。比较 before 和 libraries_only 的 pangu 行时保持 CLI 哈希一致，仅换运行库，第 64 请求 RSS 10692 → 10264 KiB，libcrypto 3976 → 3568 KiB。final 第 64 请求 10156 KiB。这是请求时常驻集，空闲和峰值单列。正式三次耗时 5.46、23.47、7.35 秒。慢样本宿主墙钟 24.10 秒、QEMU 进程 CPU 25.32 秒，CPU 累计多线程可超过墙钟，未确定板内瓶颈。

### 默认 v1 大文件重开

[最终样本](../../docs/measurements/p1-stream-replay.json)仍按上述 Release、三次冷启及 Pi 套件运行。对 65536 B 及以上的内置 v1 文件，从同一打开的描述符分块读取，完整校验每条记录和序号。只读重开释放已消费的文本，可写重开按字节匹配共享不可变前缀。分隔符只提示压缩位置，不参与语义校验，匹配失败时原样保留。无法共享的自定义历史仍可能线性占用内存。第三方存储接口和原子替换语义不变。

claw_reopen.py 先传入上轮 stage/pangu 得到 reopen_pair，再用 build/claw/before 得到原验收项 reopen。两次使用相同的 64 轮形状，文件均为 20959095 B，逐次比较输出和重开前后的文件内容。前者峰值中位数 30404 → 10664 KiB，耗时 120.05 → 109.11 ms。后者 52460 → 10576 KiB，105.90 → 92.49 ms。另测新建并连续写入的 storage 配对耗时上升约 5.6%，写入量不变。最终 ARM64 三轮 4.15、4.58、4.12 秒，不抵消上次 23.47 秒异常。

### 默认 v1 重开续写

[完整样本](../../docs/measurements/p1-resume-v1.json)沿用全部原有基准，额外测量重开后两次提交，不合并到新建长会话排名。Linux 按前文设置环境，在目标文件系统的工作目录执行以下命令。

```sh
python3 -B tools/integration/claw_resume.py "$previous_cli" "$current_cli" "$work"
python3 -B tools/integration/boards/claw_guest.py arm32 --names pangu --modes history --resume-before "$previous_arm32_cli"
```

桌面使用 profile 生成 129 条记录的 v1 日志，预热一次，三轮交替运行。以两次名称修改为负载，按每个子进程 ru_oublock × 512 计写入，排除准备文件的写入。校验原始前缀、两条版本和序号及最终文件逐字节一致。ext4 42967040 → 22011904 B，支持 reflink 的 XFS 42967040 → 729088 B。记账值不等于闪存介质实际擦写。全新会话的原始 storage 指标仍为 44126208 B。

ARM32 三次额外冷启动。完整 CLI 生成 130 条记录，原始 64 轮模型输入校验后分别在副本上用前后版本修改两次名称，交替顺序，最终 132 条且 cmp 相同。首次调试误用 profile 的行数，修正后完整重跑。旧版 60.15、38.98、118.51 秒，新版 29.85、31.05、44.45 秒。

ARM64 使用与 OpenSSL 相同的 LLD 压缩主程序重定位，镜像构建校验 DT_RELR。额外三次冷启按前文 smaps 诊断方法交错运行新旧版，第 64 次请求 RSS 中位数 10068 → 10032 KiB。正式三次长会话 11.13、6.09、14.34 秒，保留相对上轮的回退。

### 默认 v1 连续读取专项

[本轮原始样本](../../docs/measurements/p1-reader-reuse.json)中 storage 继续使用原无读者负载。另设 readers，按上文设置 PANGU_CLAW_STAGE 指向本轮，执行 python3 -B tools/integration/claw_readers.py "$previous_stage"。一次预热，三次交替。每次模型请求打开已发布日志，直到下一次请求再核对旧读者文件长度并关闭。仍核对 64 轮输入和答案。请求 1 到 64 之间的进程记账写入由 505384960 降到 65466368 B，耗时中位数由 2502.44 降到 978.02 ms，峰值由 12432 增到 12968 KiB。无读者写入仍为 44126208 B，不能以新增专项代替。额外候选在释放读者后最多占用一个旧文件的数据块，空间查询失败或不足时不保留。XFS 仍走块克隆。

ARM64 的 libcurl 采用与 OpenSSL 相同的 LLD 压缩重定位，旧缓存需要先重新链接 libcurl。对照导出函数相同，测试 CA 受信和不受信的 curl 请求通过。板上 observer 以 wait4 同步收集用户态和内核态微秒、次缺页和主缺页，在原计时结束后输出。guest_usage 依进程顺序保存，原计时统计不变。

另做三次冷启动，每次交错运行两版。ARM64 在同一套运行库下，第 64 请求 RSS 中位数 9884 → 10092 KiB。ARM32 诊断通过 LD_PRELOAD 计时 fsync、sync_file_range、pwritev 和 curl_easy_perform。两版均有 130 次 fsync、44309024 B 向量写入。新版预写回加同步占进程计时 76.9%、69.1%、78.3%。交错计时中位数 50.14 → 58.91 秒。正式 ARM32 三次长会话 102.69、126.33、148.14 秒，其中内核态 91.80、109.96、129.79 秒。工具计时范围不同，不能以跟踪时间覆盖正式结果。旧版也发生大幅波动，宿主负载和设备模拟对波动的贡献尚未分离。

### 历史写回归因与参考实现

- Jcode baca09306 的 crates/jcode-app-core/src/agent.rs 调用 Session::save。crates/jcode-base/src/session/persistence.rs 的常规路径只构建增量，crates/jcode-storage/src/lib.rs 的 append_json_line_fast 编码整行后追加，未逐行 fsync。超过 512 KiB 或追加失败等情况才转完整检查点。恢复时处理残行和重复消息。server.rs 的后台回收针对分配器保留的空闲页，不能释放仍在使用的 TLS 映射。
- Pi d5b3de2 的 session-manager.ts 追加条目，Codex 8dd6099 的 rollout/src/recorder.rs 写事件并处理 flush。NullClaw 5f1cade 的 src/agent/cli.zig 在退出时保存命令历史，另有输入防抖。ZeroClaw 405c81f 的 zeroclaw-kernel/src/agent/loop_.rs 将交互历史加入内存，用户消息按配置自动保存。这些路径都没有逐次发布 PanGu v1 全量快照的成本。源码核对不构成同负载跑分。
- PanGu 的第 N 行包含该版本的完整状态。等长追加消息会使最终文件本身按轮数平方增长。复用私有旧文件可以避免每次从零写出整个日志，但无读者时它通常仍落后两个版本。当前 ext2 无共享区间克隆。直接追加到公开文件会让已有描述符看到增长，短写或同步失败时还可能暴露半行。租约只能描述当前访问状态，不能提供原子提交。保留原格式、失败回滚、同步和旧读者隔离。
- ARM32 Linux 6.12.27 的 drivers/mmc/host/mmci.c 中 mmci_pio_write 经 iowrite32_rep 填充 FIFO。对比整盘扇区、客户机系统时间和 QEMU CPU 时间，避免把模拟设备处理成本归因给 JSON 编码。未逐条追踪实际执行的控制器指令，不能将所有抖动归因于 PIO。

### 当前会话日志

ABI 3 使用流式 receive；JSONL v3 的公开路径是固定 256 B 双槽清单，兄弟 `<path>.journal` 保存追加式 framed records。每帧含长度、xxHash64、显式 commit marker 和确定性 512 B 对齐 padding。已提交前缀不重写，提交不 rename/link/exchange，也不依赖 reflink。重开逐条回放；完整但未采纳的尾部在可写打开时截断，已提交帧内 corruption fail-closed。外部改写不再由内存中的完整权威副本自愈，这是相对 ABI 2 的明确语义差异。

[Linux 同负载复测](../../docs/measurements/p1-v3-session-cost-2026-12-25.json)使用固定 64 轮 16×64 B：JSONL wchar/write_bytes 430848/950272→147501/655360 B，最终文件对 216496→131840 B。[真实 loopback 文件系统矩阵](../../docs/measurements/p1-v3-jsonl-fs-2026-12-25.json)覆盖 ext4、ext2、reflink=1 XFS、reflink=0 XFS，四项写量相同。ARM32 qemu-user ext2 直接 ABI 探针同时记录在该归档中；它不是虚拟板或实板验收。

[分支日志诊断](../../docs/measurements/p1-v3-branches-2026-12-25.json)仍写入 15 条各含 44000 个 x 的输入，验证 40 条 framed records、标签、父节点和分支切换重开：

```sh
python3 -B tools/integration/profile_journal_branches.py "$PANGU_CLAW_STAGE/pangu"
```

`claw_reopen.py` 和 `claw_resume.py` 不再把不同格式的文件逐字节互开。两者分别用每个被测 CLI 经公开命令生成语义相同的 64 轮 fixture；跨二进制比较 reopen 输出，逐二进制校验自己的 manifest/journal 文件不变或 append-only。`claw_resume.py` 用法仍是：

```sh
python3 -B tools/integration/claw_resume.py "$previous_cli" "$current_cli" "$work"
```

当前 Linux 配对样本中，重开后两次名称提交的 write_bytes 为 94208→16384 B，原始数据见 [重开续写](../../docs/measurements/p1-v3-resume-linux-2026-12-25.json)。write_bytes 是进程归因统计，不等于闪存介质实际擦写。

### ARM curl/OpenSSL 延迟初始化完整板复测

[汇总](../../docs/measurements/p1-arm-curl-lazy-2026-12-25.json)与 JSONL 原始样本记录 ARM32/ARM64 各三次独立冷启的完整产品确定性负载。当前镜像保留静态小型系统库、按需 curl/SQLite/libgit2 和 ARM64 DT_RELR；嵌入式 curl 8.23.0 使用 `curl-linux-lazy-init.patch`，用 Linux `getrandom` 服务 curl 通用随机数，并把 OpenSSL provider/config 初始化推迟到首次 TLS/crypto。完整运行闭包为 ARM32 11.16 MiB、ARM64 12.68 MiB，较静态小库的 11.29/12.82 MiB 继续下降。完整 CLI 长会话中位数为 3502/1591 ms、峰值 5192/6088 KiB、重开 2600/3440 KiB。ARM32 个别耗时样本受单核 TCG 噪声影响变长，原始行保留分布；这些是 QEMU TCG 虚拟板结果，不代表实板。

产品可达协议边界不变，嵌入式实现收敛到该集合：HTTP(S)、WebSocket、HTTP 认证、代理、HSTS、alt-svc、MIME、TLS 和 zstd 保留；DICT/FILE/FTP/GOPHER/IMAP/IPFS/LDAP/MQTT/POP3/RTSP/SMTP/TELNET/TFTP 不从嵌入式 libcurl 暴露。Codex WebSocket 在 PanGu 侧显式限制 `ws,wss`。`curl_tls_probe.py` 在两端用本地测试 CA 验证受信 HTTPS 返回 0、默认不受信返回 60。把 OpenSSL 静态链入 libcurl 的探针反而增加 curl 常驻页并恶化峰值，未采用；也未使用 non-PIE 或削弱安全性的链接方式。

ARM64 参考负载的 PanGu read/parallel/history 父进程 wait4 峰值降至 5628/5676/6084 KiB，ARM32 降至 4804/4916/5292 KiB。父进程峰值仍未胜 NullClaw 4712/4776/5184 KiB，差距 916/900/900 KiB；诊断 smaps 显示剩余固定成本主要是产品 executable、libcrypto 约 1.2 MiB 和 libcurl 约 0.6 MiB，history 的匿名内存较 read 增加约 0.6 MiB。当前 PanGu read tree RSS/PSS 为 5556/5010 KiB，低于前轮同一诊断中 NullClaw 派生外部 curl 后的 10272/9731 KiB。该进程树数据只是归因证据，不改变既定 wait4 验收。

复现命令先构建镜像，再执行非 live 用例；编译与测量不要并行，避免宿主机负载污染 QEMU 计时：

```sh
bash tools/integration/boards/build_full.sh arm32
bash tools/integration/boards/build_full.sh arm64
python3 -B tools/integration/boards/curl_tls_probe.py arm32
python3 -B tools/integration/boards/curl_tls_probe.py arm64
python3 -B tools/integration/boards/full.py arm32 \
  --cases tui warm-tui startup-cli cli stream-tui memory jsonl sqlite long-cli long-sql long-tui long-sql-tui \
  --trials 3 > build/p1full/audit-arm32-curl-lazy.jsonl
python3 -B tools/integration/boards/full.py arm64 \
  --cases tui warm-tui startup-cli cli stream-tui memory jsonl sqlite long-cli long-sql long-tui long-sql-tui \
  --trials 3 > build/p1full/audit-arm64-curl-lazy.jsonl
```

参考负载复测先构建 installed PanGu CLI 和 observer，再执行相同的 read/parallel/history 负载。`claw-build.sh` 测量安装后的产品二进制，不再使用带构建树 RUNPATH 的未安装二进制。ARM32 NullClaw 上游编译缺口保留：

```sh
bash tools/integration/boards/claw-build.sh arm32 pangu
bash tools/integration/boards/claw-build.sh arm64 pangu
python3 -B tools/integration/boards/claw_guest.py arm64 \
  --modes read parallel history --trials 3 \
  > build/p1race/arm64-curl-lazy-normal.jsonl
python3 -B tools/integration/boards/claw_guest.py arm32 \
  --names pangu zeroclaw --modes read parallel history --trials 3 \
  > build/p1race/arm32-curl-lazy-normal.jsonl
```

内存归因是单独诊断，不计入正式耗时。它会轮询直接子进程 smaps，并扫描后代进程树的 Rss/Pss；因此能区分 executable、libcurl、libcrypto、匿名内存以及 NullClaw 外部 curl，但会显著增加 QEMU CPU 开销：

```sh
python3 -B tools/integration/boards/claw_guest.py arm64 \
  --names pangu --trials 1 --memory-attribution \
  > build/p1race/arm64-curl-lazy-attribution.jsonl
```
