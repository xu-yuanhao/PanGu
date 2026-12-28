# TUI｜产品定位验收

以 `95ae222` 为审查基线。按 [开发规则](../AGENTS.md) 逐组交付，来源版本见 [参考快照](../README.md#参考快照)。每项须满足下列全部条件和公共验收底线。

**盘古的取舍**　从 Pi 等参考入口选取用户任务和交互反馈。依据盘古的会话事件、终端宽度、输入法和设备性能决定布局与按键。用首次任务、误触恢复和窄屏操作验证选择，界面相似度不计入验收。

## T08 终端专用适配

- [ ] 配合 R11，将 `pg_tui_config`、`pg_tui_actions`、历史适配、终端启停和视图状态留在呈现插件。先用最小宿主消费通用事件，再接实际 Agent。

**验收**　安装后独立 TUI 消费者和默认产品均可运行。对同一事件序列比较无界面、替代呈现与 TUI 的命令、审批、取消和提交结果。重开、切换、插件失败及反复挂卸无重复订阅、旧输入泄漏或悬空回调。C10 证明移除 TUI 后 Agent 仍可运行。

## T09 从安装到首次成功任务

- [ ] 用默认组合提供清晰的首次启动、模型配置、切换和错误恢复体验。与 S10、R11 接通工具、权限和持久会话。

**验收**　在干净用户目录从安装产物启动，不依赖源码、演示参数或手工装插件。无凭据、配置错误、模型不可用都有可执行修复路径，凭据不回显。配置后真模型流式回复、审批、实际文件工具、结果回送、保存退出和重开成功。另用确定性场景验证拒绝、取消、断线重试、命令发现与卸载，避免重复执行。

## T10 真实终端与交互成本

- [ ] 核验长输出的增量渲染、输入响应、空闲消耗和异常退出恢复。与 C11 共用负载和资源口径。

**验收**　固定终端尺寸、滚动历史、流式频率和扩展组合，记录首帧、输入至显示延迟分布、重绘量、空闲 CPU 和峰值内存。Linux 真实终端、Windows Terminal/ConPTY、macOS iTerm2 分别验证中文输入、宽字符、粘贴不误发、焦点、缩放、图片、工具输出、审批、Ctrl+C 和异常退出后的终端恢复。自动 PTY 与人工实机分列，保留 [macOS 实机补测](macOS实机补测.md) 全部要求。

## 当前交接
- P1 粘贴与历史查找。Pi d5b3de22 stdin-buffer.ts 的 indexOf 对应 buffer.c 中的长度限定搜索。粘贴时直接写入现有累积区，保留跨块尾部、重入保护、回调与输入超时。editor.c 的精确历史查询复用同一入口，交互搜索保留 Unicode 折叠。Linux、Buildroot ARM32/64 的 QEMU 用户态均通过 tui_buffer 两种路径，含内嵌零和跨块终止符。Windows x64 原生 MSVC 单字节分块粘贴的中位墙钟耗时由 22.0 降至 5.3 ms。[九轮原始数据](measurements/p1-byte-search-local.json)覆盖 200000 字节、三种分块，不代表完整终端回显。
- P1 按键输入沿用 Pi d5b3de22 keys.ts 的按键及修饰符语义。keys.c 复用已链接的 utf8proc 处理单个 Unicode 标量，保留 buffer.c 的分包等待。tests/tui/keys.c 覆盖四字节往返、截断、过长编码、代理项和数字溢出。Linux tui_keys 与完整回归通过，其他平台运行待验。

- P1 默认聊天窗口输入见[原始数据](measurements/p1-tui-input-local.json)。参考 Pi d5b3de22 的 tui.ts requestRender 合并绘制。POSIX 仅在同批已有下一个可打印 ASCII、空闲备用屏且无菜单或搜索时延后中间帧，最多间隔 32 字节。单键、尾键、控制键前同步显示，公开 feed 不延迟。普通字符保留逐键插入、选择与撤销。WSL2 Release 独立 PTY 按 AB BA AB 每次 100 组、每组 31 字符，输出中位 1110 → 51 B，末字符中位约 3.67 → 0.28 ms。终端测试覆盖单键、成组输入后撤销和紧接编辑。该诊断不替代整机首键门槛。Windows 未复测。

- C11 虚拟板接线。默认终端在 `chat.c` 按列宽复用完整逻辑行的换行索引，保留末行重算，清屏释放索引，同帧小写入用 2 KiB 缓冲。编辑器只在确定下一个字节不能扩展字素时走 ASCII 快速路径。空会话合并启动绘制，有历史时保留逐条回放，避免会话编号滚出后才首次绘制。Linux Release 112/112，包含长工具输出、缩放、选区、重开和安装包资源工具。ARMv7 与 AArch64 256 MiB 的 [PTY 和真实模型实测](measurements/p1-full-qemu-linux.json) 单列，空闲 CPU 未达标，Windows 与实板未在本批复测。

- 当前行为组为 T08 和 R11 的呈现边界。入口为 `pg_agent_app_present_view`、`pg_agent_app_present_native` 和旧 `pg_agent_app_present`。采用 Pi `d5b3de22` 的 `packages/tui/src/tui.ts` 启停与资源恢复语义。原生宿主使用同步作用域和服务租约。
- 取舍与实现。应用只理解通用动作、会话、配置字节和呈现服务。终端配置前缀、原始输入历史适配、启停与状态映射由 `src/tui/app_adapter.c` 负责。未选择 TUI 时旧终端入口返回 PG_NOT_FOUND，通用入口仍能加载静态或显式受信的原生呈现。成功切换先停旧视图并撤销订阅，再采用新会话。
- Linux x86-64 验证。`build/p0mini` 的 `ctest -R agent_view` 1/1。仅用无 TUI 头和库的安装 SDK 编译运行 `tests/agent/view.c` 通过，覆盖命令、审批拒绝、提交、取消、重开、失败保留旧会话、卸载后无重复订阅。另用精简动态 SDK 加载 `tests/agent/native_view.c` 三次，三次启动、提交、停止且最终历史 6 条。无 TUI 的 host-only 安装版 CLI 以 --view-plugin 选择替代呈现，installed_native_view 通过创建、重开、停止、拒绝错误提供者与历史核对；关闭动态加载时 installed_view_disabled 验证创建会话前失败。关闭网络、工具、SQLite、动态加载、资源、Schema 和 Pi 压缩的 TUI 专项 10/10，恢复资源和压缩 11/11，再恢复动态加载和 Schema 12/12，覆盖离线命令行 UI 扩展。默认产品回归由集成负责人集中记录。
- [P1 空闲实测](measurements/p1-tui-idle-local.json)。沿用 Pi d5b3de22 的 terminal.ts 启动 SIGWINCH 和真实窗口更新。chat 与 plugin 的 owner 在输入、注入、停止时由条件变量唤醒，空闲扩展检查最长 100 ms，活动和模态仍为 10 ms。Linux 有无锁整数原子时通过 eventfd 通知 reader，分片输入和协商超时继续计时，创建失败或不支持时保留 10 ms 检查。PTY 验证无按键改尺寸、取消、审批、退出与恢复。Linux Release 117/117。ARM64 冷暖空闲 CPU 中位数由 30 / 30 降至 0 / 10 ms，分辨率 10 ms。桌面 500 ms 自愿切换中位数由主线程 48、读线程 48 降至 4、0。桌面 demo 空闲 RSS 3616 → 4956 KiB，同字节重新复制后文件映射差距明显缩小，保留回退记录。
- [ARMv7 冷启动](measurements/p1-cold-layout-local.json)。src/tui/keys.c 把 is_symbol_key 的同一字符表设为文件内静态常量，供 ARMv7 链接排序识别。三次首次输入的额外 SD 读取由各 144 个扇区降至零。完整负载冷回显中位数由中间版 99.550 降至 48.124 ms，未回到旧版 23.096 ms。桌面新增 profile_product.py --mapping-diagnostic 区分匿名页和程序映射，保留普通计时。
- 差异与阻断。使用确定性模型，未实跑 Windows、macOS、Android、iOS 或真实模型。各呈现路径尚需同一序列的跨平台比较，T08 不勾选。
- 下一交付为 T08 终端实机与替代视图对照，并与 C10 集成矩阵复用。
