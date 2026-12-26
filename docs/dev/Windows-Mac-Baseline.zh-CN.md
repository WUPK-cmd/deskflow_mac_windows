# Windows 与 Mac mini 双机体验基线

**2026 年 12 月 24 日，两端已升级到同一提交，已连接，实际体验待验收。** 暂停发布，等待使用反馈。测试期间保持现有设置，先记录实际现象再决定是否修改代码。

## 对应版本

| 项目 | 已核对的值 |
| --- | --- |
| 私有仓库 | [WUPK-cmd/deskflow_mac_windows](https://github.com/WUPK-cmd/deskflow_mac_windows) |
| 完整提交 | [`bd9e826383d21b1a94bf5c03ea75ef43dc9f4332`](https://github.com/WUPK-cmd/deskflow_mac_windows/commit/bd9e826383d21b1a94bf5c03ea75ef43dc9f4332) |
| 来源分支 | `codex/edge-resume-20261224` |
| GitHub Actions | [51528531787](https://github.com/WUPK-cmd/deskflow_mac_windows/actions/runs/51528531787)，Windows 第 1 次构建，Mac 第 2 次构建 |
| Windows 便携版 | `deskflow-bd9e826383d21b1a94bf5c03ea75ef43dc9f4332-win-x64-portable.zip` |
| Windows ZIP 的 SHA-256 | `816e511a7d7122be6c3296ea748cd7ee70c6c66407e44759f20ec6c7d5e0cc3f` |
| Mac 安装包 | `deskflow-bd9e826383d21b1a94bf5c03ea75ef43dc9f4332-macos-arm64.zip` |
| Mac ZIP 的 SHA-256 | `58061b84ea3faf39f83c39444ca6c302946cf857b797ec5924099353dd5cd6c7` |
| Mac 本地标签 | `local/mac-installed-bd9e8263`，由 Mac 端保留 |

以完整提交和安装包为准。当前 Windows 工作区另有未打包的测试。此前关于 Ctrl 松开和麦克风确认优先级的隔离实验也未进入此版本。

## 已确认的状态

**Windows 端现场核对**（北京时间 15:39:47）

- 笔记本负责发送键鼠。界面进程 29432、核心进程 13128。核心以服务端模式启动。两份运行文件的 SHA-256 均与上述 Windows 包内对应文件一致。沿用的安装目录仍带旧版编号 `2ed91b16`，以文件内容判断版本。
- 服务端监听 24800 端口。核对时已建立的连接与 Mac 端报告的双方地址一致。15:26:39 接受加密连接，以 Barrier 协议 v1.8 握手。服务端识别到与 Mac 端报告一致的屏幕名称。
- 15:26:39 至 15:39:47，服务端记录 21 次从 Windows 切到 Mac、20 次从 Mac 切回。该时段在 Windows 日志中未检出断开、警告或错误。切屏记录只表示服务端发起切换，无法证明 Mac 已显示指针，也不能用于计算输入延迟。
- 剪贴板共享开启，上限 16 MiB。未开启切屏延时、双击边缘和相对移动。保留原配对、便携版设置、启动项和 Windows 升级前备份。

**Mac 端反馈**

- Mac mini 为 Apple Silicon ARM64，macOS 27.2，使用 en0 有线以太网。已确认运行提交、包校验、临时签名、界面连接、TCP 已建立、TLS 1.3 和协议 v1.8。Windows 的普通日志只显示安全连接，TLS 小版本以 Mac 端记录为准。
- 首次启动时旧的辅助功能授权未直接继承。重新授权后辅助功能、输入监控、本地网络均已通过检查，系统安全保护保持开启。后续替换临时签名应用后要重新核对权限。
- 服务器地址、证书、屏幕名称、安装位置、开机启动均保留。麦克风跟随开启，输出和 Mac 默认输入均为 BlackHole 2ch。尚未验证实际音频的连续性。
- 按 Mac 端记录，已清理约 946 MB，保留一套运行程序、源码、配置备份和必要日志。此次 Windows 核对没有远程检查或修改 Mac 文件。

## 两条警告如何判读

| Mac 日志 | 代码与现场证据 | 何时继续排查 |
| --- | --- | --- |
| `server layouts missing on this computer: zh` | 同次握手 Windows 报告 `local layouts: zh`。[客户端](../../src/lib/client/ServerProxy1_8.cpp)通过[布局管理器](../../src/lib/deskflow/KeyboardLayoutManager.cpp)比较语言标识。未匹配到标识，无法单凭这一点判断中文输入失效。 | 若出现无法切换输入法、漏字或重复输入，记录两端输入法和当时的操作。区分 Mac 本机输入和经 Windows 转发输入。 |
| `cursor may not be visible` | [Mac 光标处理](../../src/lib/platform/OSXComputer.mm)在显示和隐藏指针后都会调用同一个检查。隐藏时也可能打印这条警告。 | 若进入 Mac 后看不到指针，记录方向、时间、能否触发按钮悬停、是否刚传图或唤醒屏幕、按 Esc 后是否恢复。按同一时间段核对两端日志。 |

两条警告均为观察项，尚无充分证据认定故障原因。不要为了消除警告直接改代码。

## 后续双机验收

| 观察项 | 关注现象 | 状态 |
| --- | --- | --- |
| 跨屏流畅度 | 慢移和快速折返时，进入后第一段移动是否停顿 | 待实测 |
| 屏幕边缘和返回 | 四角斜穿、沿边移动、切回时的落点和回弹 | 待实测 |
| 鼠标移动 | 跟手程度、跳动、指针消失、是否需要按键恢复 | 待实测 |
| 大图剪贴板 | 相同动作下比较空闲、双向传图、松开 Ctrl 和立即粘贴 | 待实测 |
| 键盘和中文 | 中英文切换、长按、快捷键、松键、漏字和重字 | 待实测 |
| 麦克风 | 切换后首段声音、连续性、反向传图期间的断音 | 待实测 |
| 稳定性 | 长时间运行、休眠唤醒、网络恢复后的自动重连和鼠标取回 | 待实测 |

收到问题时先记录发生时间、切换方向、刚做的动作、看到的现象和恢复方式。无需记录实际输入内容、图片或录音。

## 变更范围

后续每次修复均标注影响范围和需要更新的设备。Windows 服务端关注输入采集、边缘判定和路由。Mac 客户端关注输入注入、光标显示、权限与音频输出。双端共用逻辑关注消息顺序、剪贴板分块和协议兼容。按实际受影响的代码路径确定是否需要同时升级。

涉及 Mac 更新时，交接信息中附完整提交 SHA、GitHub Actions 任务 ID、实际可下载的 macos-arm64 包名和校验值。此前的[跨屏审查](Windows-Mac-Edge-Review.zh-CN.md)及[维护检查表](Windows-Mac-Maintenance.zh-CN.md)保留为升级前的历史记录。
