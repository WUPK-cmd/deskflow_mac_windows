# Deskflow 中文增强版 · Windows 与 Mac 共享键鼠

用 Windows 的一套键盘和鼠标操作两台电脑。把鼠标移过屏幕边缘，就能在 Mac 上打字。两台电脑各自显示自己的桌面，还能互相复制文字和图片。

这是基于 [Deskflow](https://github.com/deskflow/deskflow) 的社区修改版，增加了可选的 Windows 麦克风跟随功能。

## 下载安装

**两台电脑各下载一份。** 第一次安装选中间一列。无需登录 GitHub，也不用下载源码。

| 你的电脑 | 推荐下载 | 其他选择 |
| --- | --- | --- |
| Windows 64 位（x64） | [**下载安装版 · MSI**](https://github.com/WUPK-cmd/deskflow_mac_windows/releases/download/v1.27.0-microphone.20261224/deskflow-bd9e826383d21b1a94bf5c03ea75ef43dc9f4332-win-x64.msi) | [便携版 · ZIP](https://github.com/WUPK-cmd/deskflow_mac_windows/releases/download/v1.27.0-microphone.20261224/deskflow-bd9e826383d21b1a94bf5c03ea75ef43dc9f4332-win-x64-portable.zip) |
| Mac（Apple 芯片，macOS 14 及以上） | [**下载磁盘映像 · DMG**](https://github.com/WUPK-cmd/deskflow_mac_windows/releases/download/v1.27.0-microphone.20261224/deskflow-bd9e826383d21b1a94bf5c03ea75ef43dc9f4332-macos-arm64.dmg) | [应用包 · ZIP](https://github.com/WUPK-cmd/deskflow_mac_windows/releases/download/v1.27.0-microphone.20261224/deskflow-bd9e826383d21b1a94bf5c03ea75ef43dc9f4332-macos-arm64.zip) |

[版本说明 · `bd9e8263`](https://github.com/WUPK-cmd/deskflow_mac_windows/releases/tag/v1.27.0-microphone.20261224) · [文件校验值 SHA-256](https://github.com/WUPK-cmd/deskflow_mac_windows/releases/download/v1.27.0-microphone.20261224/SHA256SUMS.txt) · [所有版本](https://github.com/WUPK-cmd/deskflow_mac_windows/releases)

- **Windows** 先安装 [Microsoft Visual C++ x64 运行库](https://aka.ms/vc14/vc_redist.x64.exe)，再双击 MSI。已用便携版的用户建议继续用 ZIP，解压后运行 `deskflow.exe`。
- **Mac** 在苹果菜单 → 关于本机查看芯片。M 系列可用，Intel Mac 不适用。打开 DMG，把 Deskflow 拖进“应用程序”，再从那里启动。
- **升级前** 先备份配置和证书，退出旧版。Mac 建议留一套能直接输入密码的键鼠，以便重新授权。

> [!IMPORTANT]
> Windows 安装包未签名，Mac 应用使用临时签名，未经 Apple 公证。如果系统拦截安装，请联系设备管理员，保留系统安全保护。

## 第一次连接

1. **接入同一个局域网。** 两台电脑都能接网线时，优先走有线网络。打开两端的 Deskflow。
2. **在 Mac 上选「接收键鼠」。** 记下窗口里的“电脑名称”。按系统提示允许 Deskflow 访问本地网络、辅助功能（部分系统称“设备控制和数据访问”）和输入监控。
3. **在 Windows 上选「发送键鼠」。** 点「排列电脑位置」，添加 Mac，名称和上一步完全一致。Mac 如果在你右手边，就把它放在 Windows 屏幕右边。点「启动共享」。在 Windows 命令提示符运行 `ipconfig`，记下正在使用的网卡的 IPv4 地址。
4. **回到 Mac 填写服务器地址。** 输入 Windows 的 IP，使用默认端口 `24800`，再点「连接」。保持 TLS 开启，首次连接时核对对方的证书指纹，确认一致后再信任。

**试一下跨屏和复制。** 如果 Mac 在右边，把鼠标滑出 Windows 屏幕右边缘，在 Mac 的文本编辑器里打几个字。再从 Mac 复制一行文字，移回 Windows 粘贴。

## 可选功能与排查

| 遇到的情况 | 先做什么 |
| --- | --- |
| 一直在连接 | 确认 Windows 已启动共享，Mac 填的是 Windows 的局域网地址。检查本地网络权限和防火墙是否允许 Deskflow 使用 TCP 24800。 |
| 连上了，鼠标过不去 | 核对两端的 Mac 名称和屏幕位置，再检查 Mac 的辅助功能与输入监控授权。 |
| 想把 Windows 麦克风也带到 Mac | 先完成键鼠连接，再按手册配置 VB-CABLE 和 BlackHole 2ch。驱动需另装。只用键鼠和剪贴板可以跳过。 |

[**中文使用手册**](../docs/WindowsMac-Usage.zh-CN.md) · [编译与测试](../docs/SelfBuilt.md) · [上游项目说明（英文）](README.upstream.md)

## 开源许可

沿用 [GPL-2.0](../LICENSE) 及 [OpenSSL 例外条款](../LICENSES/LicenseRef-OpenSSL-Exception.txt)。感谢 [Deskflow 上游贡献者](https://github.com/deskflow/deskflow/graphs/contributors)。
