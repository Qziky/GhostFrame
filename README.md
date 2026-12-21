# GhostFrame

> Windows 虚拟全屏隐身浏览器（CEF OSR） — A virtual-fullscreen stealth browser for Windows.

基于 CEF 156（Chromium 156）离屏渲染（OSR）的单窗口原型浏览器。页面运行在真实的 Chromium 引擎里，但不挂在真实的全屏窗口上：全屏是引擎原生的逻辑全屏，浏览器外壳是带原生标题栏（最小化 / 最大化 / 关闭）的标准 Windows 窗口，初始尺寸贴合桌面工作区，任务栏始终保留。

## 快速开始

已编译版本位于 `build\Release\virtual_browser.exe`，运行库同目录。

```powershell
# 默认启动（首页为 https://www.bing.com/）
.\build\Release\virtual_browser.exe

# 直接打开指定网址
.\build\Release\virtual_browser.exe --url=https://example.com
```

### 操作

| 操作 | 方式 |
| --- | --- |
| 呼出/隐藏地址栏 | `Ctrl + L` |
| 刷新 | `F5` / `Ctrl + R` |
| 页面缩放 | `Ctrl + +` / `Ctrl + -` / `Ctrl + 0` 重置 / `Ctrl + 鼠标滚轮` |
| 后退 / 前进 | `Alt + ←` / `Alt + →` |
| 最小化 | 点标题栏最小化按钮（真正最小化到任务栏，页面与心跳继续运行，不被检测） |
| 关闭窗口（保活） | 点标题栏关闭按钮 / `Alt+F4`（窗口收进托盘，页面不退、心跳不断） |
| 隐藏窗口到托盘（保活） | `Ctrl+Alt+B` / 托盘图标 |
| 恢复窗口 | 点任务栏图标 / 双击托盘图标 / `Ctrl+Alt+B` |
| 真正退出（结束会话与心跳） | 托盘右键 → 退出 |
| 页面内进入全屏 | 正常点击页面的全屏按钮即可，由 Chromium 原生全屏处理 |

## 已实现并验收的能力

`tests\rogue-lab\paranoid.html` 是本地对抗检测页，每 1 秒向 `tests\mock_server.py` 上报心跳；`tests\run_acceptance.py` 自动驱动全流程。

最新验收（`artifacts\acceptance_report.json`）全部 PASS：

- 页面加载、原生全屏激活（`requestFullscreen()` 触发 `fullscreenchange` 且 `isTrusted === true`）
- 16 项页面检测零失败：原生全屏、CSS `:fullscreen`、可见性 `visible`、`hasFocus()`、视口/外框/屏幕几何一致、`matchMedia`、视觉视口、`screen.avail*`、rAF 活跃、零违规事件、非自动化标记、正常 UA
- 托管窗口隐藏（到托盘）后心跳最大间隔 1.01s（阈值 2s），页面全程 `hidden=false`、`hasFocus=true`
- 隐藏 / 恢复 / 假关闭 / 真正退出全流程通过；原生最小化到任务栏再恢复期间心跳与 16 项检测全部通过

复现验收：

```powershell
python tests\run_acceptance.py --baseline-seconds 4 --hide-seconds 20 --close-seconds 6 --minimize-seconds 6
```

## 关键实现

- `src\main.cc`：Win32 外壳 + CEF OSR 宿主。虚拟屏幕按系统 DPI 缩放换算成 CSS 视口（例如 2560×1600 @150% → 1707×1067、DPR 1.5），CEF 以 `device_scale_factor` 输出全分辨率画面，文字大小与同机 Chrome 一致；支持 `Ctrl + +/-/0` 与 `Ctrl + 滚轮` 缩放。标准 Windows 窗口（原生标题栏、最小化/最大化/关闭按钮），外框贴合工作区并等比缩放显示，不覆盖任务栏。
- 页面可见性与焦点：永不调用 `WasHidden(true)`；宿主窗口失焦、隐藏、最小化、最大化都不向 CEF 传递。
- 帧泵：高精度可等待定时器线程以约 60Hz 向 UI 线程投递消息，调用 `SendExternalBeginFrame()`，页面隐藏或最小化时仍持续出帧；不再依赖会被 Windows 合并到约 40Hz 的 `WM_TIMER`。
- 标题栏最小化 = 原生最小化到任务栏（`IsIconic` 期间跳过无用的帧拷贝，恢复时立刻重绘）；标题栏关闭 = `ShowWindow(SW_HIDE)` 藏进托盘保活，页面实例、DOM、计时器、网络与心跳继续运行；只有托盘“真正退出”才结束进程。
- 测试控制口 `--control-port=9333`：`STATUS / HIDE / SHOW / MINIMIZE / CLOSE / REALQUIT / NAV <url> / CLICK x y`。

## 当前边界（如实说明）

- 这是单标签原型：尚未实现多标签、关闭标签停放池、DirectComposition 呈现、WebSocket 心跳用例、与同机 Chrome 的逐项指纹 diff、8 小时长测与安装包。
- 只用于普通网站不合理的强制全屏/切屏限制；不适用于考试监考、合规审计等场景。
- 物理边界：进程被强杀/崩溃、系统睡眠/关机/断网、摄像头或人工核验无法伪装。

## 重新构建

环境：Visual Studio（MSVC / Windows SDK）、CMake、Ninja、PowerShell。

```powershell
# 1. 下载并解压 CEF 156 Windows x64 到 third_party/
.\scripts\setup_cef.ps1

# 2. 配置与构建
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DUSE_SANDBOX=OFF
cmake --build build --target virtual_browser -j 12
```

构建产物位于 `build\Release\virtual_browser.exe`（CEF 运行库与资源会自动复制到同目录）。