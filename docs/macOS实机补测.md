# macOS 实机补测

- [ ] 使用最新源码复跑 [Apple CI](../.github/workflows/apple-acceptance.yml)，在真实 Mac 的 iTerm2 中完成交互验收。

此项独立跟踪，不阻塞当前交付。[66d0c5f 的 Apple CI](https://github.com/xu-yuanhao/PanGu/actions/runs/50668569834) 已通过全量复跑，仍需在桌面环境确认下列行为。

在 iTerm2 中退出 tmux，按 [实机脚本](../tests/tui/desktop-mac.sh) 的提示准备依赖。从仓库根目录执行 `bash tests/tui/desktop-mac.sh`。

| 场景 | 验收要点 |
| --- | --- |
| 中文输入 | 输入法候选、提交和光标定位正常 |
| 剪贴板 | 跨应用复制、拖选高亮和多行粘贴正常，粘贴不误发 |
| 终端恢复 | 缩放后布局正常，中断和退出后终端设置恢复 |
| 扩展 | ui-demo 的交互、命令发现、执行和卸载清理正常 |
| 图片 | 显示比例正确，返回后无残留 |

记录提交号、macOS 和 iTerm2 版本、CI 链接及逐项结果。失败时附复现步骤和脱敏日志。

首次 CI 的 services_execution 曾收到 28/32 字节，同一提交复跑通过。原因未确认，复测时留意子进程退出后的管道输出。
