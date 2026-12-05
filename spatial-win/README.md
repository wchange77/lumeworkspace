# LumeSpatial for Windows（眼镜直插 · C# 版）

AR 眼镜直插 Windows 电脑的多屏应用：用虚拟显示器给眼镜多开左右副屏，读眼镜的 3DoF 转头数据，在眼镜里把主屏和副屏排成一段弧，转头切换视角。对应总仓库路线图的 **M3 — Direct-Plug Win Spatial Mode**，是已经在用户机器上跑过的 v1.0.8 实现。

许可证与仓库一致：`GPL-3.0-only`。

## 目录

| 路径 | 内容 |
| :--- | :--- |
| `src/LumeSpatial.Core` | 显示拓扑与布局恢复、转头读取与滤波（1€ 滤波、消漂移）、虚拟屏控制、诊断 |
| `src/LumeSpatial.App` | WPF 托盘程序、D3D11 渲染、首次引导与设置面板 |
| `src/LumeSpatial.Tests` | xUnit 测试，含模拟电脑（`FakeMachine`）上的多机型显示矩阵 |
| `installer/` | Inno Setup 安装脚本、驱动安装/卸载脚本 |
| `tools/release_gate.ps1` | 发版前检查 |

## 构建与测试

需要 .NET 10 SDK（Windows）。

```powershell
dotnet test spatial-win\src\LumeSpatial.sln
powershell -ExecutionPolicy Bypass -File spatial-win\installer\build.ps1   # 另需 Inno Setup 6
```

## 眼镜硬件配置（不在仓库里）

按仓库的硬件保密边界（[CONTRACTS](../docs/CONTRACTS.md)、[BRINGUP_GUIDE](../docs/BRINGUP_GUIDE.md)），眼镜的 USB HID VID/PID、传感器接口号、显示器 EDID 硬件 ID 不写进代码，运行时从 `glasses.local.json` 读取：

1. 程序所在目录；
2. `%APPDATA%\LumeSpatial\`。

格式见 [glasses.profile.example.json](glasses.profile.example.json)。打安装包时把私有文件放在 `spatial-win\glasses.local.json`（已被 `.gitignore` 忽略），`build.ps1` 会把它一起打包。没有这个文件时程序照常启动，但不识别眼镜。

## 虚拟显示器驱动（不在仓库里）

副屏使用 [VirtualDrivers / Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver)（MIT，"VDD by MTT"）。打包前从上游 25.7.23 正式发布（SignPath 签名版）取驱动包（`MttVDD.inf` 及其 `.dll`、`.cat`），原样放到 `installer\payload\vdd\driver\`。第三方声明见 `installer\payload\THIRD_PARTY_NOTICES.txt`。
