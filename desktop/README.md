# LumeWorkspace Desktop

桌面端以 CrossDesk 的 `mcp` 分支为基础，按[品牌规范](../docs/BRANDING_SPEC.md)生成 LumeWorkspace。关于页保留 CrossDesk 的 GPL-3.0-only 归属和原作者版权。上游的赞助入口（赞助商卡片，以及爱发电、Ko-fi、GitHub Sponsors 按钮）在准备源码时去掉，不随 LumeWorkspace 发布；打包冒烟测试会检查安装包里没有这些链接。

## 构建安装包

使用 Python 3.9+、Git 和 [upstream.json](upstream.json) 指定的 Xmake 版本。打包也按清单中的 Git 提交锁定 Xmake 依赖配方和 Windows 预编译索引；索引曾被改动或版本不匹配时停止构建，不回退到远端最新版本。`--work-dir` 指向数据盘上的专用构建目录。

```sh
python3 desktop/scripts/build_desktop.py --work-dir "$LUME_BUILD_DIR" --version v0.3.0
```

| 系统 | 构建工具与产物 |
| --- | --- |
| Windows x64 | MSVC 和 Windows SDK、LLVM `clang-cl`、CMake、Ninja、NSIS 3.11、7-Zip。管理员安装时启动 `LumeWorkspaceService`，服务随后随系统开机。无人值守连接需要管理员在设置里显式开启。桌面启动及虚拟屏命令使用当前用户权限。 |
| macOS arm64 / x86_64 | Xcode 26 或更新版本。产物是拖放式 `.dmg`，首次启动在系统设置里授予屏幕录制和辅助功能权限。 |
| Ubuntu 24.04 | C++ 工具链和 [CI 所列系统依赖](../.github/workflows/desktop-packages.yml)。产物是标准 `.deb` 和带 Xfce 虚拟桌面依赖的 `.deb`。Wayland 采集构建加 `--wayland`。 |

macOS 本地签名在 Keychain 中使用始终可信的代码签名身份 `LumeWorkspace Local Development`。重建和升级沿用同一身份与应用 ID `io.lumeworkspace.desktop`。`APPLE_DEVELOPER_ID` 可选用 Developer ID，`--adhoc-mac-test` 生成带 `adhoc-test` 后缀的 CI 验证镜像。后者只用于载入和启动检查。

版本可写作 `0.3.0` 或 `v0.3.0`，产物统一使用 `0.3.0`。次版本、补丁号都必须在 0–99，超出时在构建或发布预检时拒绝。打包脚本解包审计并运行包内程序，验收后把安装包和 `SHA256SUMS.txt` 写到 `dist/` 或 `--output` 指定的目录。清单按文件名排序，覆盖本次生成的全部安装包。

加 `--bundle-hubbridge` 时用 Go 构建并随包附带 `lume-hubbridge`，文件名带 `-hubbridge`。普通包省略该程序。附带的程序需手动启动，并显式传入含 `"enabled": true` 的配置。[HubBridge 使用说明](hubbridge/README.md)

单独验包用 `python3 desktop/scripts/smoke_desktop.py "$INSTALLER" --version v0.3.0`。脚本读取同目录的 `SHA256SUMS.txt`，也可用 `--checksums` 指定必验的清单。验带 HubBridge 的包时加 `--bundle-hubbridge`，脚本会运行包内的桥接程序并检查默认状态。

## 深色主题

桌面端使用 LumeBox 深色配色，与盒子和手机端一致。颜色集中在 [branding.json](branding.json) 的 `desktop_theme`：`tokens` 是配色，`globals` 指定上游共用样式（`WorkbenchStyle`、`ControlStyle`、`ButtonStyle`、`UiSurface`、`DeviceCardStyle`）各属性用哪个颜色。

准备源码时，[desktop_theme.py](scripts/desktop_theme.py) 按每个颜色所在的属性判断它是底色、文字还是线条，再按色系和明暗换成对应配色。上游文件不手改，跟进上游时照常重新生成。深蓝色半透明遮罩换成同样透明度的黑色，深色界面上才会变暗；其余半透明阴影、视频区的纯黑、头像色和远端光标保持原样。Slint 标准控件改用 `fluent-dark`。准备时会打印换色数量；上游新增的颜色会自动归类，归类不对时在 `globals` 里补一项。

## 连接与输入

- 首次启动选择局域网直连，默认信令地址为 `wss://localhost:9090`。在设置中的「自托管服务器」填写局域网信令地址和端口。信令服务器需要客户端信任的 TLS 证书。后台更新查询关闭，手动检查打开 LumeWorkspace Releases。
- 在 `LumeWorkspace/config.ini` 的 `[Settings]` 中设置 `input_coexistence_mode = view_only` 可让其他键鼠共享程序独立接管。`coexist_yield` 使用已聚焦远端窗口的键盘事件，失焦沿用现有的按键释放流程。`native` 保持原生输入功能。修改配置后重新启动。
- 配置根目录在 Windows 的 `%APPDATA%`，macOS 和 Linux 的默认根目录是 `~/.config`。临时文件与日志使用各系统的本地缓存目录。

## Windows 窗口与虚拟屏

独立的 `lume-direct-win.exe` 支持无头自检、显示器枚举和 WGC 采集测速。[构建与真机验收](direct_win/README.md)

```powershell
.\lumeworkspace.exe --list-windows
.\lumeworkspace.exe --capture-window 0x1203A
.\lumeworkspace.exe --virtual-displays status
.\lumeworkspace.exe --virtual-displays 3
.\lumeworkspace.exe --virtual-displays 0
```

窗口采集前先退出已运行的桌面端，并关闭无人值守共享。选择列表返回的 HWND。WGC 绑定指定窗口，最小化期间暂停传帧，窗口关闭后停流。该模式提供单路只读视频。

在 Windows 交互会话中，从生成的 `source/` 目录运行 `xmake run lume_wgc_smoke`，测试窗口缩放、最小化、恢复和关闭。

虚拟屏由已安装服务的会话助手处理，唯一且默认采用开源 MIT [`VirtualDrivers/Virtual-Display-Driver`](https://github.com/VirtualDrivers/Virtual-Display-Driver)（`MttVDD`，版本锁定于 `desktop/extensions/VDD_MIT_PIN.txt`）。由管理员单独安装带受保护管道 DACL 的签名 `MttVDD` 驱动，并使用 `python3 desktop/scripts/vdd_mit_config.py --generate-binding "<INSTANCE_ID>"` 生成受管理员 ACL 保护的 `%ProgramFiles%\LumeWorkspace\vdd-mit-device.txt`（默认开启 `require-pipe-dacl`）。在本机控制台运行 `--virtual-displays 1..4` 时，只接管管理员绑定、尚未启用的唯一 MIT 设备；必须先保存物理显示布局。自动显示任务运行期间会拒绝手动切换。模式与位置仍可在 Windows 显示设置中调整。

驱动掉线或会话助手重启后，只回收有受保护恢复记录的 Lume 虚拟屏。先恢复并核对物理布局，再停用绑定设备；不接管第三方虚拟屏，也不在无法确认物理屏可用时强制关闭。恢复未完成会留档，并在 `--virtual-displays status` 中提示。`--virtual-displays 0` 可显式清理绑定设备（包括旧版遗留的虚拟屏），仍需确认有本机物理屏。助手不提升权限：设备启停仍需 Windows 允许，权限不足时保留恢复记录供管理员处理。

## 跟进上游与验收

[branding.json](branding.json) 集中定义品牌。构建脚本在专用的 `source/` 下按 [upstream.json](upstream.json) 拉取上游和 MiniRTC，再应用品牌生成器及 [桌面功能接点](scripts/desktop_extensions.py)。上游更新时在纯上游工作树执行 `git fetch upstream` 和 `git merge upstream/mcp`，更新锁定 SHA，再用新的构建目录运行 `--prepare-only`。接点移动会报出文件和锚点，便于单独修补。

```sh
python3 -m unittest discover -s desktop/scripts -v
bash ./tools/audit-public.sh
```

真机联调前运行 `python3 desktop/scripts/bringup_check.py`。脚本离线核对品牌与上游清单，以及配置和缓存目录是否与旧版分离。它还会报告当前平台的签名身份或 Windows 服务状态。清单和目录检查失败会返回非零退出码，尚未安装签名身份或服务的主机会得到状态提示。

真机验收使用独立测试账号和实际自托管信令。运行 `python3 desktop/scripts/smoke_signal_startup.py --application "$APP" --log "$LOG"` 验证首次连接在 30 秒内完成。可加 `--capture "$PCAP"` 检查该次运行的 DNS、TLS SNI 和 HTTP Host。

Windows 在有驱动的机器上验证窗口遮挡、缩放、最小化、关闭和虚拟屏 `0 → 3 → 0`。macOS 用同一签名身份打包两个版本，在系统授予权限后覆盖安装并再次验证。独立 AR 悬浮窗仍需通过 Hub 的 Windows 命名管道联测挂接、暂停、恢复和下线。[Hub 源协议](../hub/SOURCE_PROTOCOL.md)
