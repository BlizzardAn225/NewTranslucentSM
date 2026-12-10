# TranslucentSM（25H2 适配版）

让 Windows 11 开始菜单变成半透明 / 毛玻璃效果的小工具。
原理：用 XAML Diagnostics 把一个 TAP DLL 注入 `StartMenuExperienceHost.exe`，修改开始菜单的 XAML（`AcrylicBorder` 的 `AcrylicBrush` 参数）。

> 基于 [rounk-ctrl/TranslucentSM](https://github.com/rounk-ctrl/TranslucentSM)（GPL-3.0）适配，
> 面向 **Windows 11 25H2（26200）**；改动摘要见下文『本版本变化』。
> 英文 [README.md](README.md)。

## 特别说明：

由于我的电脑不会频繁更新系统，难以及时适配新版Windows，故提供Agent分析包 `TranslucentSM-porting-kit.zip`，供Agent分析适配其他版本的Windows.

## 功能

| 功能 | 说明 |
| --- | --- |
| 开始菜单半透明 | 修改 `AcrylicBrush` 的 `TintOpacity` / `TintLuminosityOpacity` |
| 滑块 ×2 | 实时调节色调浓度与亮度层（见下方"参数含义"） |
| 开关 ×3 | 隐藏搜索栏、隐藏白色边框、隐藏推荐区 |
| 设置入口 | 开始菜单底栏的铅笔按钮（电源按钮左侧）→ 弹出设置面板 |
| 中英双语界面 | 跟随系统语言；注册表 `Language=zh/en` 可强制 |
| 开机自启 + 常驻看护 | 见下文；重启资源管理器 / 开始菜单进程重建后自动恢复 |

## 参数含义（重要）

- **色调浓度**：控制**色调**由全彩到全黑白。
  >`100%` = 色调层完全不透明，整个表面变成实色。这是 Windows `AcrylicBrush` 的标准语义。
- **不透明度**：模糊背景之上的灰白罩强度。默认 30%。

## 使用

一键方式（推荐）：双击发布包中的 `register.cmd`，无需管理员。

手动方式：

1. 把 `StartTAP.dll`、`start.exe` 放同一个目录。
2. 运行 `start.exe`（等 StartMenuExperienceHost 起来，最多等 30 秒）。
3. 打开开始菜单即可看到效果；点底栏铅笔按钮调参数，改动立即生效并写入注册表。

升级时，把新版 `start.exe` 和 `StartTAP.dll` 一起解压后再运行新版 `start.exe` 或同目录的
`register.cmd`。检测到文件变更时，安装器会刷新登录自启文件、重启当前用户的开始菜单进程，
并验证新版 DLL 已载入。已保存的设置会保留，重复运行同一版本会保留当前开始菜单进程。

设置保存在 `HKCU\SOFTWARE\TranslucentSM`：

| 键 | 类型 | 含义 |
| --- | --- | --- |
| `TintOpacity` | DWORD 0-100 | 色调 |
| `TintLuminosityOpacity` | DWORD 0-100 | 不透明度 |
| `HideSearch` / `HideBorder` / `HideRecommended` | DWORD 0/1 | 三个开关 |
| `Language` | 字符串 `zh` / `en` | 强制界面语言（不设=跟随系统） |
| `GearAutoPlace` | DWORD 0/1 | 设置按钮自动摆位（默认开；0=旧的固定位置） |

## 开机自启、常驻看护与文件清单

运行一次 `start.exe`（或双击 `register.cmd`）即完成安装：把 **自身**（改名 `TranslucentSM.exe`）和 **`StartTAP.dll`**
复制到 `shell:startup` 目录。Windows 登录时运行该 exe，它**常驻后台做看护**（GUI 子系统、无窗口、内存约 10 MB）：

- 每秒检查 `StartMenuExperienceHost.exe`，新实例出现即在 1~2 秒内自动注入；
- **重启资源管理器、开始菜单进程被结束 / 崩溃后，效果自动恢复**，与 ExplorerBlurMica
  注册进 explorer 的持久化思路一致；
- 每个宿主进程只注入一次（模块级查重 + 注册表指纹兜底，不会重复注入）。

再次运行会刷新这两个副本（升级）；若 `Startup` 里的 DLL 正被开始菜单进程占用，
会自动重启该进程释放文件后重试。移动工具目录不影响已部署的自启。

### 写入的文件

| 位置 | 内容 |
| --- | --- |
| `%APPDATA%\Microsoft\Windows\Start Menu\Programs\Startup\TranslucentSM.exe` | 自启动副本（登录时启动，常驻看护） |
| `%APPDATA%\Microsoft\Windows\Start Menu\Programs\Startup\StartTAP.dll` | TAP 副本（供上面的 exe 注入使用） |
| `%TEMP%\TranslucentSM.log` | 调试日志（`[exe]` 行来自看护，其余来自 TAP） |
| 工具目录 | `start.exe`、`StartTAP.dll`（你自己放的那套） |

### 写入的注册表（仅当前用户）

`HKCU\SOFTWARE\TranslucentSM`：`TintOpacity`、`TintLuminosityOpacity`（DWORD 0-100），
`HideSearch` / `HideBorder` / `HideRecommended` / `GearAutoPlace`（DWORD 0/1），
`Language`（字符串 `zh`/`en`），以及注入去重用的 `LastInjectedPid` / `LastInjectTime`。

### 运行时涉及的进程

| 进程 | 说明 |
| --- | --- |
| `StartMenuExperienceHost.exe` | 系统的开始菜单进程，`StartTAP.dll` 注入其中；在任务管理器结束它 → 系统自动拉起新进程，**看护随即自动重新注入，效果不丢** |
| `TranslucentSM.exe` | 登录时启动的常驻看护（无窗口），负责对每个新的开始菜单进程自动注入 |

### 卸载

双击 `uninstall.cmd`（停看护、删自启、清设置、重启开始菜单进程还原）。

手动卸载等价操作：

1. 任务管理器结束 `TranslucentSM.exe`（看护）。
2. 删除 `Startup` 目录下的 `TranslucentSM.exe` 和 `StartTAP.dll`。
3. 删除工具目录。
4. （可选）删除注册表 `HKCU\SOFTWARE\TranslucentSM` 与 `%TEMP%\TranslucentSM.log`。

想临时跳过自启部署：`start.exe /noautostart`。

## 构建

只需要 **MSVC（v143+）** 和 **Windows SDK（10.0.22621+）**，不需要 NuGet / VS 解决方案：

```
python build\build_adapted.py
```

或双击 `build\build.cmd`。产物在 `build_out\`：`StartTAP.dll`、`start.exe`（x64，静态 CRT，无第三方依赖）。
完整编译日志写到 `build_out\build.log`。`deploy\` 是一键安装/卸载脚本（`register.cmd`、`uninstall.cmd`、`ReadMe.txt`），随产物一起发布。

## 杀软提示

本工具会把 XAML-Diagnostics TAP DLL 注入 `StartMenuExperienceHost.exe`，
Defender / SmartScreen 可能误报。源码全部开放，不放心可以自行用上面的命令编译。

## 许可

GPL-3.0（见 [LICENSE](LICENSE)）。改动部分同样以 GPL-3.0 发布。
