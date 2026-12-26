# MortalSC

MortalSC 是一款面向 Windows 11 的原生高性能录屏工具，采用 C++20、WinUI 3（Windows App SDK 1.8）与 Win32/Direct2D 自绘浮层构建，提供低开销、高帧率的屏幕、窗口与区域录制体验。

## 核心功能
- **核心录制引擎 `mortal_core`**（独立 C++20 静态库，供 CLI 与桌面客户端共用）：
  - Windows Graphics Capture（WGC）整屏、指定窗口与物理像素区域裁剪捕获，自动绑定目标显示器所属 DXGI 适配器
  - Media Foundation 异步摄像头采集（`IMFSourceReader` 独立异步回调，不阻塞屏幕采集与编码）与 Direct2D GPU 圆形画中画（PiP）合成（cover 居中裁剪、四角定位、小/中/大三档尺寸、可选水平镜像、细描边与柔和投影，整屏/窗口/区域录制均生效；关闭摄像头时零额外开销）
  - Direct3D 11 `ID3D11VideoProcessor` GPU 色彩空间转换（BGRA -> NV12 BT.709）与等比缩放/黑边适配
  - WASAPI 系统音频回环与麦克风双路采集、48 kHz 立体声混音、实时电平监测与缺失设备优雅降级
  - Media Foundation `IMFSinkWriter` 硬件编码封装（默认 H.264 硬件 MFT，HEVC 经 `D3D11_AWARE` 能力检测后启用）
  - 五态录制状态机、暂停/继续连续时间轴、时间轴标记旁路元数据（`.markers.json`）、使用 Media Foundation 的轻量片段裁剪转码导出（硬件 H.264 MFT 优先并自动软件回退 + AAC 48 kHz 立体声，支持非 48 kHz / 非立体声音频重采样与声道转换、旋转元数据去重、进度回调、安全取消与半成品清理）、**录制库扫描与媒体探测模块 `recording_library`**（顶层 `.mp4` 枚举、确定性倒序排序、标记计数、损坏文件降级、排除当前正在写入文件）、完整视频导出目录复制与防重名处理、UTF-8 配置持久化与每日日志
- **WinUI 3 桌面客户端 `MortalSC.exe`**（无打包自包含部署 + 原生多分辨率应用图标）：
  - 深色创作者工作台（支持浅色/跟随系统切换）、温暖橙强调色与全套定制控件样式、自定义无边框标题栏与 100%–175% DPI 自适应
  - 录制源卡片（整屏显示器选择、指定窗口选择与刷新、自定义区域框选）、系统声音/麦克风开关与设备下拉、帧率/画质/编码/倒计时分段配置
  - 摄像头画中画配置卡片（总开关、自动设备枚举与刷新、无摄像头自动禁用提示、右下/左下/右上/左上四角定位、小/中/大尺寸档位、画面镜像开关；即时落盘并在录制中自动锁定）
  - Win32/Direct2D 全虚拟桌面透明区域框选浮层、3-2-1 居中倒计时浮层（支持 Esc/点击取消）、可拖动毛玻璃悬浮录制条（带计时、双轨音频电平、暂停/继续、打点标记与结束按钮）
  - 浮层窗口全面启用 `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` 防自录保护
  - 全局打点快捷键 `Ctrl+Alt+M`，自动将有效录制时间点写入同目录 `<视频名>.markers.json`
  - **录制库视图**：标题栏一键进入，后台异步扫描录制目录（自动排除正在录制中的文件，不阻塞 UI），展示文件名、修改时间、时长、视频规格、文件大小与标记数徽标；支持损坏文件降级显示、直接打开进入内置预览与轻量剪辑、在资源管理器定位以及二次确认移至回收站（联动清理同名 `.markers.json`）
  - 录制完成预览与剪辑视图（内置本地视频播放预览、元数据概览、**轻量剪辑与标记导出**——支持预览位置与滑块 0.1 秒精度设置入点/出点、加载 `.markers.json` 标记点击跳转与快捷设点、后台导出进度条与随时取消、打开视频、**复制完整视频到导出目录**与打开导出文件夹、定位所在文件夹、开始新录制、二次确认移至回收站；同时支持从录制库直接打开已有视频进行预览与剪辑）
  - 系统托盘图标与动态菜单、关闭最小化至托盘与单实例唤醒；响应 `WM_QUERYENDSESSION` / `WM_ENDSESSION` 优雅退出（若正在录制则同步停止并封口保存 MP4）
  - 偏好设置面板：独立配置录制保存目录与导出目录、快捷打开配置/日志文件夹、改动即时写入 `%USERPROFILE%\.mortalsc\config.json`
- **自包含分发与 Windows 安装程序（v0.3.0）**：
  - 发布打包流程一键构建 Release、收集 Windows App SDK 1.8 与 Microsoft Visual C++ CRT 运行库并校验依赖完整度，调用 Inno Setup 6 生成 `dist/MortalSC-Setup-0.3.0.exe`（本地打包脚本不随仓库分发；Inno Setup 商业分发许可与代码签名状态见「第三方依赖与发布合规」）
  - 支持标准安装向导（默认 `Program Files\MortalSC`，可选目录、开始菜单与可选桌面快捷方式）、升级前仅匹配当前安装目录下的 `MortalSC.exe` 进程并先尝试优雅关闭（等待其保存并封口当前录制，超时后经用户确认才按精确 PID 强制结束，不误杀其他路径的同名进程）、静默安装仅尝试优雅关闭且失败即安全中止、卸载不删除 `%USERPROFILE%\.mortalsc` 用户配置
- **命令行工具与自动化校验**：
  - `mortalsc-cli.exe`（无界面录制、摄像头画中画参数、设备/编码器探测、使用 `IMFSourceReader` 的原生 MP4 校验与媒体探测、原生 WIC 抽帧 PNG、以及 `--clip` 片段裁剪导出）
  - `mortal_core_tests.exe` 核心单元测试（388 项断言）

## 技术栈

- **语言标准**：C++20（MSVC x64）
- **视频采集与处理**：Windows Graphics Capture（WGC）、DXGI 1.6、Direct3D 11（`ID3D11VideoProcessor`）
- **音频采集与混音**：WASAPI（Loopback + Capture）、MMCSS（Pro Audio）
- **编码与封装**：Windows Media Foundation（`IMFSinkWriter` / 硬件 H.264 & HEVC MFT / AAC 编码 / MP4 封装）
- **桌面界面与浮层**：WinUI 3（Windows App SDK 1.8，unpackaged self-contained）+ Win32 / Direct2D / DirectWrite
- **字体与图标**：Windows 系统字体（Segoe UI Variable / Segoe UI / Microsoft YaHei UI / Consolas）与系统矢量图标字体（Segoe Fluent Icons）+ 代码自绘几何图形，不引入外部素材
- **第三方依赖与发布合规**：
  - 运行时仅使用 Windows 系统 API/系统组件（Windows App SDK 1.8 与 Microsoft Visual C++ 运行库随安装包自包含分发）及微软官方可商用 NuGet 包（`Microsoft.WindowsAppSDK`、`Microsoft.Windows.CppWinRT`），无 GPL 或其他未知许可的运行时依赖
  - 安装包构建工具为 Inno Setup 6（`ISCC.exe`）；本机 6.7.3 编译器可能输出 “Non-commercial use only” 提示，商业分发前需单独确认并购买适用的 Inno Setup 商业授权，或改用符合分发场景的授权/构建方式
  - 本地构建产物（应用与安装包）默认未进行 Authenticode 代码签名；正式对外发布前应为可执行文件与安装包配置代码签名

## 配置与默认路径

- **配置目录**：`%USERPROFILE%\.mortalsc`（使用 Windows Known Folder API 解析，完整支持中文用户名与路径）
  - 配置文件：`%USERPROFILE%\.mortalsc\config.json`
  - 运行日志：`%USERPROFILE%\.mortalsc\logs\mortalsc_YYYY-MM-DD.log`
- **默认录制与导出目录**：`%USERPROFILE%\Videos\MortalSC`（通过 `FOLDERID_Videos` 获取，支持视频库重定向与中文显示名，不存在自动创建）
- **默认文件命名**：`MortalSC_YYYY-MM-DD_HH-mm-ss.mp4`（重名自动追加 `_2`、`_3` 避免覆盖）；若录制期间添加了标记，自动生成同名 `.markers.json`；裁剪导出的片段默认命名为 `<源文件名>_clip_<mmss>-<mmss>.mp4`（同样支持防重名后缀）

## 目录结构

仓库仅包含源码、资源、构建配置、测试与安装脚本：

```text
MortalSC/
├── .editorconfig               # 编辑器编码、缩进与换行约定
├── .gitattributes              # 行尾规范化与二进制资源属性
├── .gitignore                  # 构建产物与本地目录忽略规则
├── CMakeLists.txt              # 核心库、CLI 与单元测试构建配置
├── LICENSE                     # MIT License 许可全文
├── nuget.config                # NuGet 包源配置
├── README.md                   # 项目说明
├── src/
│   ├── core/                   # mortal_core 录制核心静态库
│   │   ├── include/mortalsc/   # 公开头文件（UTF-8 API）
│   │   └── src/                # 核心实现（WGC / D3D11 / D2D PiP / MF Camera / WASAPI / Config）
│   ├── cli/                    # mortalsc-cli 命令行工具
│   │   └── main.cpp
│   └── app/                    # MortalSC WinUI 3 桌面客户端、Direct2D 浮层与 ICO/RC 资源
├── installer/
│   └── MortalSC.iss            # Inno Setup 6 安装包配置脚本
└── tests/
    └── core_tests.cpp          # 核心逻辑单元测试
```

构建与测试产物（`build/`、`dist/`）以及本地开发文档与辅助脚本目录均已由 `.gitignore` 忽略，不随源码仓库分发。

## 环境要求

### 终端用户运行要求（安装包分发）
- Windows 11 64 位（推荐 22H2 / Build 22621 及以上，最低支持 Windows 10 2004 / Build 19041）
- 安装包已自包含 Windows App SDK 1.8 与 Microsoft Visual C++ 运行库，无需预装额外运行时
- 可选：支持硬件 H.264 / HEVC 编码的 GPU 与 USB/内置摄像头

### 开发与打包环境要求
- Windows 11（已在 Build 26200 验证）
- Visual Studio 2022/2026（或 Build Tools）含 C++ 桌面开发工具链、Windows 11 SDK 26100、CMake 与 Ninja 组件
- NuGet 包（`Microsoft.WindowsAppSDK`、`Microsoft.Windows.CppWinRT`）从 nuget.org 还原；可通过环境变量 `NUGET_PACKAGES` 指定自定义缓存目录，未设置时使用默认全局缓存 `%USERPROFILE%\.nuget\packages`
- 安装包生成需要 Inno Setup 6（商业分发前请确认其适用许可，详见「第三方依赖与发布合规」）；打包所需的本地打包脚本不随仓库分发

## 构建与运行

### 1. 构建核心库、CLI 与单元测试（CMake）

在已加载 Visual Studio C++ 工具链环境的终端中执行：

```powershell
cmake -S . -B build\cmake\Release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build\cmake\Release
```

仅需要核心库与 CLI 时可单独构建对应目标：

```powershell
cmake --build build\cmake\Release --target mortal_core
cmake --build build\cmake\Release --target mortalsc-cli
```

### 2. 运行核心单元测试

```powershell
ctest --test-dir build\cmake\Release --output-on-failure
```

也可直接运行生成的测试程序：`.\build\cmake\Release\mortal_core_tests.exe`。

### 3. 构建 WinUI 3 桌面客户端（MSBuild）

```powershell
msbuild src\app\MortalSC.vcxproj /t:Restore /p:Configuration=Release /p:Platform=x64
msbuild src\app\MortalSC.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64
```

应用输出位于 `build\app\Release\`，依赖核心库 `build\cmake\Release\mortal_core.lib`，请先完成核心库构建。

### 4. 本地发布与安装包

发布打包与端到端集成验证由本地开发脚本完成（不随仓库分发）；安装包通过 Inno Setup 6 读取 `installer\MortalSC.iss` 生成 `dist\MortalSC-Setup-0.3.0.exe`（默认安装至 `Program Files\MortalSC`；升级安装前仅匹配当前安装目录下的 `MortalSC.exe` 进程，先尝试优雅关闭并等待录制封口，交互模式超时经确认后只按精确 PID 强制结束，静默模式仅优雅关闭并在失败时安全中止；卸载不删除 `%USERPROFILE%\.mortalsc` 用户配置）。

### 启动桌面客户端

```powershell
# 正常启动桌面客户端（支持单实例唤醒与系统托盘）
.\build\app\Release\MortalSC.exe

# 自动化 UI 窗口冒烟测试
.\build\app\Release\MortalSC.exe --smoke-test

# 自动化 UI 端到端录制与标记冒烟测试（整屏 3 秒录制 + 悬浮录制条 + 打点）
.\build\app\Release\MortalSC.exe --smoke-record

# 自动化 UI 录制库扫描与预览打开冒烟测试
.\build\app\Release\MortalSC.exe --smoke-library .\build\test-output
```

### CLI 常用命令

构建完成后，CLI 位于 `build\cmake\Release\mortalsc-cli.exe`：

```powershell
# 枚举显示器、窗口、音频设备、摄像头与硬件编码器能力
.\build\cmake\Release\mortalsc-cli.exe --list-displays
.\build\cmake\Release\mortalsc-cli.exe --list-windows
.\build\cmake\Release\mortalsc-cli.exe --list-audio
.\build\cmake\Release\mortalsc-cli.exe --list-cameras
.\build\cmake\Release\mortalsc-cli.exe --check-encoders

# 录制整屏 1080p60（开启系统声音 + 默认摄像头右下角中等尺寸画中画）
.\build\cmake\Release\mortalsc-cli.exe `
    --mode screen --resolution 1080p --fps 60 --codec h264 --quality high `
    --system-audio 1 --mic 0 --camera 0 --camera-position br --camera-size medium --camera-mirror 1 `
    --duration 8 --output .\build\test-output\demo_1080p60_pip.mp4

# 使用原生 Media Foundation 校验 MP4 流信息与帧率稳定性，并导出指定时间点预览帧 PNG
.\build\cmake\Release\mortalsc-cli.exe --verify .\build\test-output\demo_1080p60_pip.mp4
.\build\cmake\Release\mortalsc-cli.exe --extract-frame .\build\test-output\demo_1080p60_pip.mp4 .\build\test-output\frame.png --at-sec 2.0

# 探测 MP4 媒体信息并按起止时间裁剪导出片段（H.264 + AAC）
.\build\cmake\Release\mortalsc-cli.exe --clip-probe .\build\test-output\demo_1080p60_pip.mp4
.\build\cmake\Release\mortalsc-cli.exe --clip .\build\test-output\demo_1080p60_pip.mp4 .\build\test-output\demo_clip.mp4 --start 1.5 --end 4.0
```

## 许可证

本项目采用 MIT License，版权与许可全文见根目录 [`LICENSE`](LICENSE)。
