# MortalSC

MortalSC 是一款面向 Windows 11 的原生高性能录屏工具，采用 C++20、WinUI 3（Windows App SDK 1.8）与 Win32/Direct2D 自绘浮层构建，提供低开销、高帧率的屏幕、窗口、区域与仅摄像头录制体验，并支持全局快捷键、区域精调、摄像头实时预览、单应用独立音频、录制备忘提词与防干扰桌面。

v0.7.0 新增 **GPU 共享帧合成器（Direct3D 11 / Direct2D 1.1 / DirectWrite）首版**、**后期高清矢量光标**（自动还原录制时刻系统光标或手动指定/隐藏、0.25×~6× 无损缩放、静止超时自动淡出 0.2~8 s、移动速度驱动惯性微倾角与按下回弹缩放）、**二阶零相位正反向弹簧轨迹滤波**（原始 / 快速 / 适中 / 平滑四档，点击时刻精准锚定目标像素零滞后，支持 40 分钟 240 Hz 有界缓存与后台取消）、**4 种点击视觉特效**（涟漪扩散、柔和光晕、弹性双环、聚焦微闪，可自定义颜色/不透明度/扩散尺寸）以及**屏幕按键提示胶囊层**（仅当录制时开启默认关闭的按键提示轨时生效，支持快捷键与「正在输入...」胶囊，绝不记录或显示键入正文）；预览画面与导出 MP4 共用同一套 GPU 帧合成管线实现像素级一致。

v0.6.0 引入 fMP4 流式落盘与异步恢复日志、`.mortalsc` 多轨录制工程包以及默认桌面工程保存与一键直出标准 MP4；原有 CLI 单 MP4 与无事件工程导出行为保持兼容。

## 核心功能
- **核心录制引擎 `mortal_core`**（独立 C++20 静态库，供 CLI 与桌面客户端共用）：
  - Windows Graphics Capture（WGC）整屏、指定窗口与物理像素区域裁剪捕获，自动绑定目标显示器所属 DXGI 适配器
  - Media Foundation 异步摄像头采集（`IMFSourceReader` 独立异步回调，不阻塞屏幕采集与编码）与 Direct2D GPU 圆形画中画（PiP）合成（cover 居中裁剪、四角定位、小/中/大三档尺寸、可选水平镜像、细描边与柔和投影，整屏/窗口/区域录制均生效；关闭摄像头时零额外开销）；支持摄像头原生分辨率档位（720p / 1080p / 1440p / 4K）枚举与自动协商回退：仅当原生格式匹配标准档位分辨率时才列入档位列表，非标准分辨率仅作为回退并在警告中如实显示实际分辨率
  - **仅摄像头录制模式（口播模式）**：不启动 WGC 屏幕捕获，直接以 `IMFSourceReader` 采集摄像头原生画面并按目标帧率编码，支持麦克风人声与水平镜像
  - Direct3D 11 `ID3D11VideoProcessor` GPU 色彩空间转换（BGRA -> NV12 BT.709）与等比缩放/黑边适配
  - WASAPI 系统音频回环与麦克风双路采集、48 kHz 立体声混音、实时电平监测与缺失设备优雅降级；支持**单应用独立音频**（WASAPI Process Loopback，按目标 PID 仅采集所选应用及其子进程声音；目标进程提前退出时自动停止该路音频并提示，继续完成视频录制；旧版 Windows 或进程回环激活/初始化/启动失败时，只要系统音频开启即自动回退采集全部系统声音，并在警告、状态字段 `LoopbackStatus=fallback (system loopback)`、`FallbackReason` 与界面提示中明确说明，避免静默无声）、**麦克风增益**（核心与界面统一 0–400%，滑块步进 5%）与**麦克风断开检测**（录制中拔出麦克风时继续采集系统声音并触发提示回调）
  - Media Foundation `IMFSinkWriter` 硬件编码封装（默认 H.264 硬件 MFT，HEVC 经 `D3D11_AWARE` 能力检测后启用，系统硬件 HEVC 缺失时自动回退 H.264）；**大师画质**档位提供更高码率上限与 0.5 秒短 GOP
  - 纯逻辑模块：全局快捷键解析/序列化/冲突检测（`hotkeys`）、选区比例钳制/偶数对齐/八向手柄与微调几何（`selection_geometry`）、每分钟磁盘占用估算（`space_estimate`）、摄像头原生档位选择（`camera_tiers`）、备忘/提词文本规范化与滚动状态机（`prompter`）以及进程回环能力检测（`feature_support`）
  - 窗口/整屏/区域/仅摄像头均支持 HEVC 紧凑码率省空间选项（仅 HEVC 生效，H.264 自动忽略），并同步影响码率、容量估算与 CLI 校验
  - 五态录制状态机、暂停/继续连续时间轴、时间轴标记旁路元数据、使用 Media Foundation 的轻量片段裁剪转码导出（硬件 H.264 MFT 优先并自动软件回退 + AAC 48 kHz 立体声，支持非 48 kHz / 非立体声音频重采样与声道转换、旋转元数据去重、进度回调、安全取消与半成品清理）、**录制库扫描与媒体探测模块 `recording_library`**（顶层 `.mp4` 与 `.mortalsc` 工程目录枚举、确定性倒序排序、标记计数、损坏/更新版本工程降级、排除当前正在写入文件）、完整视频导出目录复制与防重名处理、UTF-8 配置持久化与每日日志
  - **崩溃/断电防丢稿与 fMP4 恢复（v0.6.0）**：所有录制输出采用 Media Foundation 分片 MP4（`MFTranscodeContainerType_FMPEG4`，`moov` 前置、1 秒分片），每 500 ms 由独立心跳线程原子更新 `%USERPROFILE%\.mortalsc\recovery\<sessionId>.journal.json`（记录会话 ID、输出/暂存路径、活动时长、编码/分辨率、帧到达/编码/丢帧计数与帧间隔诊断）；支持解析 ISO BMFF 顶层 box 并截断到最后一个完整 `moof`+`mdat` 分片、修补未封口 WAV 头（`dataSize=0` 等）、统一 `mvhd`/`tkhd`/`mdhd`/`mehd` 容器时长（按音/视频轨实际时长分别写入，容器总时长为两者较大值，不再用视频时长覆盖更长音频轨）并仅在尾部 `mfra` 索引结构无效或索引时间过期（与最终时长偏差超过 0.15 秒）时移除，结构有效且与最终时长一致的索引予以保留；恢复后的 `.mortalsc` 工程标记 `recovered=true` 且可直接打开预览与导出 MP4；正常停止完成封口后删除日志，恢复完成日志保留 `recovered` 状态但不再作为未完成会话提示；启动时自动扫描未完成会话并提供“一键恢复”。journal 路径须位于恢复目录/工作区约束内且与输出同名 `.partial` 暂存一致，损坏或路径非法 journal 不静默跳过而是记录可见诊断并将会话标记 `failed`
  - **帧间隔诊断**：每次录制统计并输出帧间隔样本数、平均/最大与 P50/P90/P95/P99（CLI 汇总与状态输出），用于定位卡顿与掉帧
  - **GPU 共享帧合成器与后期矢量光标 / 弹簧防抖 / 点击特效 / 按键胶囊（v0.7.0）**：
    - `SharedFrameCompositor`（`frame_compositor`）：Direct3D 11 + Direct2D 1.1 + DirectWrite 共享帧合成管线（硬件 GPU 优先，无物理 GPU / 无头环境自动回退 D3D11 WARP），预览与 MP4 导出执行同一套合成代码保证像素级一致；所有矢量光标形态均以 Direct2D 代码几何路径自绘，零外部图标资产与第三方字体依赖
    - `ProjectPreviewSession`（`frame_compositor`）：交互式时间轴拖拽 / 参数调节的常驻预览会话，持有与导出相同的软件 NV12 解码路径的持久 MF Source Reader（每工程仅创建 1 个）、前向顺序读取、最近帧环形缓存（≤ 64 MiB）与仅在大跳转时执行的 seek（含片尾 MF 空返回的指数回退重试），基帧 BGRA 转换仅在帧变化时执行，并提供解码器计数诊断（`DecodeStats`）供回归测试断言
    - `ZeroPhaseSpringTrack` / `CursorTrackCache`（`cursor_motion`）：二阶临界阻尼正反向零相位弹簧轨迹滤波，提供原始（`raw`）/ 快速（`fast`）/ 适中（`moderate`，默认）/ 平滑（`smooth`）四档；结合局部 $C^1$ 对称残差锚定（并对极快连点重叠窗口做归一化保护）确保每次真实点击时刻光标精准落在目标像素上零滞后；支持 240 Hz 采样与 32 MB 上限 LRU 有界缓存及协作式取消（40 分钟 240 Hz 合成轨迹预计算约 27 ms、内存约 9 MB）；支持 0.25×~6× 无损缩放（默认 1.0×）、静止自动淡出隐藏（0.2~8.0 s，默认 3.0 s）、速度驱动自然惯性微倾角（±18°）与围绕热点缩放的按下回弹（不偏移点击像素）；自动映射录制时刻系统光标形态（箭头、手型点击、文本 I-Beam、十字准星、抓手、禁用、触控圆点及缩放/等待/帮助）并支持手动指定或彻底隐藏；旧工程若 `cursorMode="baked"` 默认跳过叠加矢量光标并警告以避免重影（支持显式覆盖）；旧版 v0.6 工程若缺少屏幕轨采集区域元数据（`captureOriginX/Y`/`captureWidth/Height`）且工程清单不含 `compositor` 块，预览、导出与桌面端默认关闭后期光标与点击特效并给出提示以避免区域/缩放偏移（可手动开启；重命名、崩溃恢复、派生等自动保存不会写入该块，默认关闭状态保持不变；新 v0.7 录制工程与用户显式开启的工程则始终持久化 `compositor` 块）
    - **4 种点击视觉特效**：涟漪扩散（`ripple`，默认）、柔和光晕（`glow`）、弹性双环（`double-ring`）、聚焦微闪（`flash`），支持左/右/中/X 键事件触发与自定义颜色（支持 `#RRGGBB` 与 `#RRGGBBAA`，默认 `#FF6B35`；不透明颜色按 `#RRGGBB`、含 alpha 的半透明颜色按 `#RRGGBBAA` 写入工程清单与 AppConfig，保存重开不丢失透明度）、不透明度（默认 `0.85`）与扩散尺寸（12–160 px，默认 `36 px`）
    - **屏幕按键提示胶囊层**：仅当工程包含 `events/keys.jsonl`（默认关闭）时生效，渲染规范化快捷键组合键帽与隐私安全的「正在输入...」脉冲胶囊，支持字号（12–40 px，默认 `18 px`）、不透明度（0.1–1.0，默认 `0.88`）、位置（底部居中/左下角/右下角/顶部居中）与一键隐藏；解析器采用键名白名单与字段白名单校验，严格拒绝未知字段、非白名单词元及带载荷的 `typing` 行，绝不存储或渲染键入正文
  - **`.mortalsc` 多轨录制工程包（v0.6.0 / v0.7.0 扩展）**：目录式工程包包含 `project.json`（保持 `schemaVersion=1` 向后兼容旧工程，保留严格版本保护拒绝高于当前 schema 的工程；新增可选 `compositor` 后期参数块及屏幕轨 `captureOriginX/Y`/`captureWidth/Height` 坐标映射元数据）、`tracks/screen.mp4`（纯屏幕轨，工程模式关闭 WGC 硬件光标以避免重影/鬼影）、`tracks/camera.mp4`（启用摄像头时的独立摄像头视频轨，与屏幕轨共用时间轴并单独编码；摄像头初始化或写入失败时发出警告并继续纯屏幕录制）、`tracks/system_audio.wav`、`tracks/microphone.wav`、`events/mouse.jsonl`（时间戳、类型、坐标、按键、修饰键、`GetCursorInfo` 光标形态 ID 与可见性）与按需 `events/keys.jsonl`（仅规范化快捷键组合或无字符输入脉冲与时间戳）；工程清单内置 `markers`（时间轴标记随工程保存，不写外部 sidecar）、轨道类型/启用状态、每轨真实 QPC 起始偏移 `offset100ns`、设备/活动时长比值 `sourceTimeScale`（限定在 0.98–1.02，活动时长不足 10 秒时回退 1.0）与摄像头轨 `pipPosition`/`pipSize`/`pipMirror` 导出布局字段；导出时按 `TrackClockModel` 反向映射（`track=(ref-offset)/scale`）对齐音轨后混流（`WavPcmReader` 支持 `WAVE_FORMAT_EXTENSIBLE`、`data` 位于 `fmt ` 之前、非 44 字节头、`JUNK`/`LIST`/`BEXT`/`fact` 等 chunk、单声道/多声道与 8/16/24/32-bit PCM 及 float32 输入，统一重采样/下混为 48 kHz 立体声；有效但损坏的缓存/越界读取有明确保护，耗尽后输出静音而非错帧阶梯）；摄像头轨按 2×2 色度块做带边界检查的 NV12 合成（负 stride 翻转、奇数坐标/尺寸保护、镜像与越界裁剪）并叠加到干净屏幕轨，摄像头轨缺失或无法解码时给出明确警告并降级；空/不可读音频轨给出警告并降级为无音轨输出；无事件/无启用后期特效且无音频/摄像头轨的工程仍保留无损快速复制路径；导出先在临时暂存文件上完成并封口（逐轨写入时长），成功后再原子替换目标文件，失败/取消不会破坏既有目标且清理临时文件；界面导出在后台线程执行，提供真实百分比进度与协作式取消（帧/音频块/复制块边界检查，窗口关闭/切换工程时取消并有限等待清理）
- **WinUI 3 桌面客户端 `MortalSC.exe`**（无打包自包含部署 + 原生多分辨率应用图标）：
  - 深色创作者工作台（支持浅色/跟随系统切换）、温暖橙强调色与全套定制控件样式、自定义无边框标题栏与 100%–175% DPI 自适应
  - 录制源卡片（整屏显示器选择、指定窗口选择与刷新、自定义区域框选、**仅摄像头**口播模式）、系统声音/麦克风开关与设备下拉、**系统声音范围（全部系统声音 / 仅所选应用）与应用下拉选择**（选中应用后持久化 PID 及可执行路径/映像名/创建时间身份信息，录制前校验进程身份；PID 被复用或应用已变化时要求重新选择，旧配置缺少身份字段时兼容按存活校验）、**麦克风增益滑块（0–400%，步进 5%）**、**麦克风断开横幅与托盘气泡提示**、帧率/画质（低/中/高/大师）/编码/倒计时分段配置
  - **区域框选微调**：原生 Direct2D 选区浮层支持 8 个缩放手柄（4 边 + 4 角）、拖拽整体移动、方向键 1px / Shift+方向键 10px 微调、自由 / 16:9 / 9:16 / 4:3 / 1:1 比例胶囊与双击确认；比例锚点对单显示器保留任务栏避让工作区，跨显示器选区按相交显示器工作区并集钳制并保持偶数编码对齐，完整支持多显示器与高 DPI 物理坐标映射
  - **摄像头实时预览悬浮窗**：无边框置顶可拖动 Direct2D 浮窗，支持圆形 / 圆角方形 / 原始比例三种形态、镜像与位置形态持久化，启用 `WDA_EXCLUDEFROMCAPTURE` 防自录，录制中可选择隐藏或保持监看，并在空闲预览与录制器之间通过 `IMFSourceReader` 会话平滑交接避免摄像头独占冲突
  - 摄像头画中画与仅摄像头配置卡片（总开关、自动设备枚举与刷新、无摄像头自动禁用提示、720p/1080p/1440p/4K 原生档位选择与不支持档位自动回退提示、右下/左下/右上/左上四角定位、小/中/大尺寸档位、画面镜像开关；即时落盘并在录制中自动锁定）
  - **全局快捷键系统**：通过 Win32 `RegisterHotKey` 注册的 4 组全局热键——开始/停止录制、暂停/继续、添加时间轴标记、显示/隐藏主窗口（默认 `Ctrl+Alt+R` / `Ctrl+Alt+P` / `Ctrl+Alt+M` / `Ctrl+Alt+H`），在设置页支持按键捕获重映射、恢复默认与实时冲突/占用提示，持久化至 `config.json` 且兼容旧配置；捕获期间暂挂全部全局热键并忽略残留 `WM_HOTKEY`，按下已有组合键会进入冲突提示而不触发原动作，候选组合键先试探注册以拒绝被其他程序占用的组合并保留旧绑定，取消/提交/恢复默认/退出时恢复或清理注册；全屏应用下仍可靠触发，空闲时按暂停/标记给出无害提示，注册失败时提示并保留悬浮录制条与界面按钮降级操作
  - **空间预估与紧凑码率**：工作台实时显示“预计每分钟约占 XX MB”（随分辨率/帧率/画质/编码/音频/摄像头档位实时更新）；HEVC 硬件编码可用时可开启紧凑码率省空间模式，估算、CLI 参数与配置校验保持一致
  - **备忘记事与提词悬浮窗**：置顶、点击不抢焦点的轻量悬浮窗，可从工作台底栏或偏好设置一键打开；支持「备忘 / 提词」双标签页与内置编辑模式（500 ms 防抖自动保存）、拖动与缩放、快捷键 `Ctrl+Alt+Shift+↑/↓` 切换提词行、`Ctrl+Alt+Shift+Enter` 从光标行开始、`Ctrl+Alt+Shift+P` 暂停/继续、`Ctrl+Alt+Shift+R` 重播/回到开头（避免与全局录制热键冲突）、字体大小/透明度/显示行数/滚动速度调节与当前行高亮；可选**语音跟随**（默认关闭，开启后仅调用 Windows 自带离线 `Windows.Media.SpeechRecognition` 本机识别，不联网、不上传麦克风音频、不下载模型；异步启动避免阻塞界面，纯逻辑行匹配状态机支持标点/同音/部分识别并前向单调推进当前行与自动滚动；缺少识别语言包、初始化失败、启动超时（6 秒）或无匹配（8 秒）时明确提示并自动降级为按速度滚动；暂停/继续、切换标签、隐藏、关闭与销毁时停止识别会话并释放资源）；备忘与提词文本及识别文本仅保存在内存/本地 `%USERPROFILE%\.mortalsc\memo.txt` 与 `prompter.txt`，绝不写入日志、配置或上传
  - **防干扰桌面模式**：录制期间可自动隐藏桌面图标（可选实验性自动隐藏任务栏），正常停止、窗口关闭、系统关机与会话结束等退出路径均显式恢复原状态；激活时写入 `%USERPROFILE%\.mortalsc\desktop_guard.json` 崩溃恢复标记；标记采用严格 JSON 校验（要求 `version=1` 与全部必需布尔字段完整、无重复键、无截断或尾随内容），残缺/损坏标记按损坏处理：仅恢复桌面图标而不触碰任务栏；恢复动作逐项检查后端返回值，仅在所有应恢复项成功后删除标记，失败时保留标记与原因以便重试，下次启动自动恢复并给出提示
  - Win32/Direct2D 全虚拟桌面透明区域框选浮层、3-2-1 居中倒计时浮层（支持 Esc/点击取消）、可拖动毛玻璃悬浮录制条（带计时、双轨音频电平、暂停/继续、打点标记与结束按钮）
  - 浮层窗口全面启用 `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` 防自录保护（区域选区、倒计时、悬浮录制条、摄像头实时预览窗与备忘/提词悬浮窗）
  - 全局打点快捷键在单 MP4 模式下自动将有效录制时间点写入同目录 `<视频名>.markers.json`，在工程模式下写入 `project.json` 的 `markers`（不生成工程目录外的 sidecar），并同步更新悬浮录制条标记计数
  - **录制库视图**：标题栏一键进入，后台异步扫描录制目录（自动排除正在录制中的 `.partial`/隐藏临时条目，不阻塞 UI），展示文件名、修改时间、时长、视频规格、文件大小与标记数徽标，同时识别 `.mp4` 录制与 `.mortalsc` 多轨工程卡片（更新 schema 的工程仅只读展示并禁用普通操作）；支持损坏文件降级显示、直接打开进入内置预览与轻量剪辑、在资源管理器定位、重命名（工程重命名同步更新 `project.json` 名称）、打开工程、5 秒倒计时撤销删除（超时后移交回收站，联动清理同名旁路文件）以及二次确认删除；应用退出与下次启动时清理残留的过期撤销暂存条目
  - **桌面默认工程、实时合成预览与一键直出 MP4（v0.6.0 / v0.7.0）**：桌面客户端默认以 `.mortalsc` 工程包保存到录制目录，完成后在完成卡片提供「合成预览 / 原轨播放」切换、时间轴拖拽实时预览（后台异步取消渲染，不阻塞界面）以及完整 v0.7 后期调节卡片（矢量光标开关/形态/0.25×~6× 缩放/零相位弹簧四档/静止淡出开关与超时/惯性倾角/按下回弹、4 种点击特效与颜色/不透明度/扩散尺寸、屏幕按键提示胶囊位置/字号/不透明度/一键隐藏，改动自动持久化到工程 `project.json` 与默认配置并在「一键直出标准 MP4」中像素一致生效）；后台线程导出展示真实百分比进度、支持随时取消并清理本次临时/输出文件，成功后原子替换目标文件；含摄像头轨时按清单布局合成画中画；录制库与完成卡片保留「复制完整视频」导出目录能力；设置页保留「极简模式：仅直出单个 MP4」开关（默认关闭）；启动时若检测到未完成会话，弹出恢复对话框支持「一键恢复」
  - 录制完成预览与剪辑视图（内置本地视频播放预览、元数据概览、**轻量剪辑与标记导出**——支持预览位置与滑块 0.1 秒精度设置入点/出点、加载 `.markers.json` 标记点击跳转与快捷设点、后台导出进度条与随时取消、打开视频、**复制完整视频到导出目录**与打开导出文件夹、定位所在文件夹、开始新录制、二次确认移至回收站；同时支持从录制库直接打开已有视频与 `.mortalsc` 工程进行预览与剪辑）
  - 系统托盘图标与动态菜单、关闭最小化至托盘与单实例唤醒；响应 `WM_QUERYENDSESSION` / `WM_ENDSESSION` 优雅退出（若正在录制则同步停止并封口保存 MP4）
  - 偏好设置面板：独立配置录制保存目录与导出目录、默认画质（含大师档）、**极简模式（仅直出单个 MP4，不创建工程）与默认关闭的“记录快捷键与打字提示”开关（附显著隐私提示卡片）**、防干扰桌面（隐藏桌面图标 / 自动隐藏任务栏）、备忘记事与提词器（字体、透明度、显示行数、滚动速度、语音跟随）、全局快捷键重映射/重置与冲突提示、快捷打开配置/日志文件夹、改动即时写入 `%USERPROFILE%\.mortalsc\config.json`
- **自包含分发与 Windows 安装程序（v0.7.0）**：
  - 发布打包流程一键构建 Release、收集 Windows App SDK 1.8 与 Microsoft Visual C++ CRT 运行库并校验依赖完整度，调用 Inno Setup 6 生成 `dist/MortalSC-Setup-0.7.0.exe`（本地打包脚本不随仓库分发；Inno Setup 商业分发许可与代码签名状态见「第三方依赖与发布合规」）
  - 支持标准安装向导（默认 `Program Files\MortalSC`，可选目录、开始菜单与可选桌面快捷方式）、升级前仅匹配当前安装目录下的 `MortalSC.exe` 进程并先尝试优雅关闭（等待其保存并封口当前录制，超时后经用户确认才按精确 PID 强制结束，不误杀其他路径的同名进程）、静默安装仅尝试优雅关闭且失败即安全中止、卸载不删除 `%USERPROFILE%\.mortalsc` 用户配置
- **命令行工具与自动化校验**：
  - `mortalsc-cli.exe`（无界面录制、摄像头画中画与 `--mode camera` 纯摄像头口播录制、摄像头档位 `--camera-tier` 与 `--compact-hevc` 紧凑码率、每分钟空间估算输出、`--quality master`、`--bitrate <1-200>`（省略使用默认码率，拒绝 0/越界）、`--audio-app-pid <pid>`（隐含 `--audio-source app`，与 `--audio-source system` 或 `--system-audio 0` 冲突时明确拒绝）、`--audio-source <system|app>`（`app` 必须指定 PID）、`--mic-gain <0..4>`（对应 0–400%）等录制参数；单应用音频回退时输出 `Source=system (fallback from selectedApp)`、`FallbackReason` 与警告；设备/编码器探测、使用 `IMFSourceReader` 的原生 MP4 校验与媒体探测、原生 WIC 抽帧 PNG、以及 `--clip` 片段裁剪导出；启动前校验输出路径防覆盖、极短时长与参数冲突）
  - **CLI v0.6 / v0.7 工程、合成预览与恢复命令（兼容原有单 MP4 行为）**：`--project`（输出 `.mortalsc` 工程包，未指定时保持原有单 MP4 行为）、`--minimal-mode`（仅单个 MP4，覆盖 `--project`）、`--record-keys [0|1]`（默认 0 关闭）、`--record-mouse [0|1]`（默认 1）、`--export-project <工程.mortalsc> <输出.mp4>`、`--preview-frame <工程.mortalsc> <输出.png> [--at-sec <秒>]`（使用与导出完全相同的 `SharedFrameCompositor` 渲染预览帧 PNG）、`--project-info <工程.mortalsc>`、`--recover-list [--recovery-dir <dir>]`、`--recover-session <sessionId>`、`--recover-all`；支持向 `--export-project` 与 `--preview-frame` 传入 v0.7 后期覆盖参数：`--cursor-render <0|1>`、`--cursor-shape <auto|hidden|arrow|hand|ibeam|cross|grab|forbidden|touch>`、`--cursor-scale <0.25-6.0>`、`--cursor-smooth <raw|fast|moderate|smooth>`、`--cursor-idle-hide <0|1>`、`--cursor-idle-timeout <0.2-8.0>`、`--cursor-tilt <0|1>`、`--cursor-bounce <0|1>`、`--click-effect <none|ripple|glow|double-ring|flash>`、`--click-color <#RRGGBB|#RRGGBBAA>`（PowerShell 中请加引号如 `"#3B82F6"`）、`--click-opacity <0.0-1.0>`、`--click-size <12-160>`、`--key-hints <0|1>`、`--key-hint-size <12-40>`、`--key-hint-opacity <0.1-1.0>`、`--key-hint-pos <bottom-center|bottom-left|bottom-right|top-center>`、`--force-cursor-on-baked <0|1>`
  - `mortal_core_tests.exe` 核心单元测试（3630 项断言，较 v0.6 净增 1269 项；除完整覆盖 v0.1–v0.6 既有测试外，新增 v0.7 二阶零相位正反向弹簧对称性与零滞后、四档高频防抖单调性、点击时刻锚点零偏差与 8 ms 快速连点防叠加、匀速跟随零滞后与三档急停收敛时间量化（快速 / 适中 / 平滑 ≈ 42 / 94 / 216 ms，无过冲）、静止淡出/速度微倾角/按下回弹/全形态映射与坐标映射、4 种点击特效与参数边界、按键胶囊布局与键名/字段白名单隐私拦截、旧 v0.6 无采集元数据工程默认禁用与手动启用回归、旧工程保存/重命名/崩溃恢复/派生往返不写入 `compositor` 块与新 v0.7 工程显式启用持久化回归、半透明点击色 `#RRGGBBAA` 往返、NV12 负 stride/aperture 裁切与 undersized 缓冲显式失败、合成失败/取消清理临时文件、manifest/AppConfig 向后兼容、40 分钟 240 Hz 轨迹预计算性能与 32 MB LRU 有界缓存及取消状态一致性、GPU 共享帧合成器像素校验、1080p 合成基准、合成工程导出抽帧、静止隐藏像素消失、旧轨 `baked` 防重影与预览/导出像素一致性对比，以及实时合成预览低延迟回归：预览会话全程仅创建 1 个 MF Source Reader、前向拖拽顺序读取零 seek、短回退与参数调节命中最近帧环形缓存且不触碰解码器、大跳转才 seek、片尾回退取帧始终成功、取消与关闭重开安全、环形/顺序/seek 路径与单帧渲染器帧选择一致（合成 1080p 片段以亮度编码帧序号校验）、预览专用 2×2 配对 NV12→BGRA 与导出转换位级一致及逐像素参考值校验）

## 隐私与快捷键记录（v0.6.0）

- **“记录快捷键与打字提示”默认关闭**（`recordKeysAndHints=false`，CLI `--record-keys 0`）；关闭时工程不会创建 `events/keys.jsonl`，不安装键盘钩子记录逻辑。
- 开启后仅记录**修饰键组合**（如 `Ctrl+C`、`Ctrl+Shift+S`）与时间戳，以及可选的鼠标轨迹/点击/修饰键/光标形态事件（`events/mouse.jsonl`）；**绝不保存用户输入的文字内容**，不记录普通字符、虚拟键码、扫描码或窗口文本。
- 明确跳过密码与安全输入场景：通过 `GetGUIThreadInfo` 获取实际焦点子窗口并沿父链检查 `GWL_STYLE` 的 `ES_PASSWORD` 样式（覆盖普通 Win32 编辑框/密码框），同时检查 UI Automation `IsPassword` 密码控件；任何焦点查询/UIA 检测失败或异常均按 fail-closed 视为不确定并抑制记录，非默认安全桌面（`IsSecureDesktopName` 判为安全桌面）同样失败关闭抑制记录；在无法确认输入上下文安全时仅抑制而不采集。
- 事件轨仅写入 `t`/`type`/`x`/`y`/`button`/`mods`/`cursor`/`visible`（鼠标）或 `t`/`kind`/`mods`/`combo`（快捷键）等非文本字段；日志、配置与工程清单均不写入任何输入字符、备忘/提词正文或密码内容。
- 设置页与 README 均提供显著隐私提示：开启快捷键记录前请确认符合所在环境与隐私要求；录屏内容本身、鼠标轨迹与快捷键时机仍可能属于敏感元数据，请妥善保管 `.mortalsc` 工程包。

## 技术栈

- **语言标准**：C++20（MSVC x64）
- **视频采集与处理**：Windows Graphics Capture（WGC）、DXGI 1.6、Direct3D 11（`ID3D11VideoProcessor`）
- **音频采集与混音**：WASAPI（Loopback + Process Loopback + Capture）、MMCSS（Pro Audio）、Windows 原生语音识别（可选，`Windows.Media.SpeechRecognition`，默认关闭）
- **编码与封装**：Windows Media Foundation（`IMFSinkWriter` / 硬件 H.264 & HEVC MFT / AAC 编码 / MP4 封装）
- **桌面界面与浮层**：WinUI 3（Windows App SDK 1.8，unpackaged self-contained）+ Win32 / Direct2D / DirectWrite（含备忘与提词透明悬浮窗）
- **字体与图标**：Windows 系统字体（Segoe UI Variable / Segoe UI / Microsoft YaHei UI / Consolas）与系统矢量图标字体（Segoe Fluent Icons）+ Direct2D 纯代码自绘矢量光标与几何图形，不引入任何外部图标资产或第三方字体
- **第三方依赖与发布合规**：
  - 运行时仅使用 Windows 系统 API/系统组件（Windows App SDK 1.8 与 Microsoft Visual C++ 运行库随安装包自包含分发）及微软官方可商用 NuGet 包（`Microsoft.WindowsAppSDK`、`Microsoft.Windows.CppWinRT`），无 GPL 或其他未知许可的运行时依赖
  - 安装包构建工具为 Inno Setup 6（`ISCC.exe`）；本机 6.7.3 编译器可能输出 “Non-commercial use only” 提示，商业分发前需单独确认并购买适用的 Inno Setup 商业授权，或改用符合分发场景的授权/构建方式
  - 本地构建产物（应用与安装包）默认未进行 Authenticode 代码签名；正式对外发布前应为可执行文件与安装包配置代码签名

## 配置与默认路径

- **配置目录**：`%USERPROFILE%\.mortalsc`（使用 Windows Known Folder API 解析，完整支持中文用户名与路径）
  - 配置文件：`%USERPROFILE%\.mortalsc\config.json`
  - 运行日志：`%USERPROFILE%\.mortalsc\logs\mortalsc_YYYY-MM-DD.log`（备忘与提词内容不会写入日志；自动化 smoke 模式默认重定向到临时隔离 profile，不会写入真实用户配置或日志）
  - 本地备忘记事与提词文本：`%USERPROFILE%\.mortalsc\memo.txt`、`%USERPROFILE%\.mortalsc\prompter.txt`（仅保存在本机，不上传）
  - 防干扰桌面崩溃恢复标记：`%USERPROFILE%\.mortalsc\desktop_guard.json`（正常退出时自动清除）
  - 录制恢复日志：`%USERPROFILE%\.mortalsc\recovery\<sessionId>.journal.json`（正常停止完成封口后删除；恢复完成后保留 `state=recovered` 历史记录但不再提示未完成；测试可通过环境变量 `MORTALSC_PROFILE_ROOT` 指向隔离 profile，隔离真实用户配置）
- **默认录制与导出目录**：`%USERPROFILE%\Videos\MortalSC`（通过 `FOLDERID_Videos` 获取，支持视频库重定向与中文显示名，不存在自动创建）
- **默认文件命名**：桌面默认工程 `MortalSC_YYYY-MM-DD_HH-mm-ss.mortalsc`（目录式工程包，重名自动追加 `_2`、`_3` 避免覆盖；极简模式/CLI 默认单 MP4 为同名 `.mp4`）；若录制期间添加了标记，单 MP4 仍自动生成同名 `.markers.json`，工程包内标记写入 `project.json` 的 `markers`（不生成工程目录外 sidecar）；裁剪导出的片段默认命名为 `<源文件名>_clip_<mmss>-<mmss>.mp4`（同样支持防重名后缀）；录制中的工程暂存为 `<Name>.mortalsc.partial`（单 MP4 为 `<Name>.mp4.partial`），正常完成或恢复后转为正式文件
- **默认全局快捷键**：开始/停止 `Ctrl+Alt+R`、暂停/继续 `Ctrl+Alt+P`、添加标记 `Ctrl+Alt+M`、显示/隐藏主窗口 `Ctrl+Alt+H`；可在设置页重映射或恢复默认，旧版 `config.json` 缺少新字段时自动回退默认值

## 目录结构

仓库仅包含源码、资源、构建配置、测试与安装脚本：

```text
MortalSC/
├── .editorconfig               # 编辑器编码、缩进与换行约定
├── .gitattributes              # 行尾规范化与二进制资源属性
├── .github/
│   ├── scripts/                # CI 辅助脚本（版本一致性检查）
│   └── workflows/ci.yml        # GitHub Actions 构建与测试工作流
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

GitHub Actions（`.github/workflows/ci.yml`）在 PR 与推送 `main` 时自动执行版本一致性检查（校验 `CMakeLists.txt`、`src/app/MortalSC.rc`、`installer/MortalSC.iss` 与 `README.md` 中的版本号及安装包名一致），随后执行 Release 构建、核心单元测试与 CLI `--help` 自检。更新版本号或用户可见行为时，请同步更新 `README.md` 中的版本标记（`vX.Y.Z`）、安装包名（`MortalSC-Setup-X.Y.Z.exe`）以及功能、CLI 与单测数说明，避免版本一致性检查失败；该检查为机械校验，不替代版本收尾的完整文档核对。

## 环境要求

### 终端用户运行要求（安装包分发）
- Windows 11 64 位（推荐 22H2 / Build 22621 及以上，最低支持 Windows 10 2004 / Build 19041）
- 单应用独立音频需要 Windows 11 或 Windows Server 2022 及以上（WASAPI Process Loopback）；在更低版本系统上会自动回退为采集全部系统声音并给出提示
- 安装包已自包含 Windows App SDK 1.8 与 Microsoft Visual C++ 运行库，无需预装额外运行时
- 可选：支持硬件 H.264 / HEVC 编码的 GPU、USB/内置摄像头、麦克风；提词器语音跟随为可选项，缺少对应语言包时自动降级为按速度滚动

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

发布打包与端到端集成验证由本地开发脚本完成（不随仓库分发）；安装包通过 Inno Setup 6 读取 `installer\MortalSC.iss` 生成 `dist\MortalSC-Setup-0.7.0.exe`（默认安装至 `Program Files\MortalSC`；升级安装前仅匹配当前安装目录下的 `MortalSC.exe` 进程，先尝试优雅关闭并等待录制封口，交互模式超时经确认后只按精确 PID 强制结束，静默模式仅优雅关闭并在失败时安全中止；卸载不删除 `%USERPROFILE%\.mortalsc` 用户配置）。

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

# 自动化 UI 备忘记事与提词悬浮窗冒烟测试（异步等待语音跟随就绪/降级，最长约 25 秒）
# 无需手动设置 MORTALSC_PROFILE_ROOT：自动化 smoke 模式会自动使用临时隔离 profile 并在退出时清理
.\build\app\Release\MortalSC.exe --smoke-overlay

# 自动化 UI v0.6 冒烟测试：.mortalsc 工程录制（含标记）+ 一键直出 MP4（无音频/带合成 440 Hz 音频并断言 AAC 波形连续性与逐轨时长）+ 后台导出进度/取消清理 + 极简模式 + 合成中断会话恢复并校验导出 + 真实 Win32 ES_PASSWORD 控件规则校验 + 录制库真实扫描
.\build\app\Release\MortalSC.exe --smoke-v06

# 自动化 UI v0.7 冒烟测试：.mortalsc 工程录制 + 合成鼠标点击/快捷键事件 + v0.7 后期控件调节与清单持久化 + GPU 共享帧合成器预览渲染 + 合成导出 MP4 校验
.\build\app\Release\MortalSC.exe --smoke-v07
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

# 录制整屏 1080p60 大师画质（高码率 + 0.5 秒短 GOP）并仅采集指定 PID 应用的声音
.\build\cmake\Release\mortalsc-cli.exe `
    --mode screen --resolution 1080p --fps 60 --codec h264 --quality master `
    --audio-app-pid 1234 --mic 0 --mic-gain 0.85 `
    --duration 8 --output .\build\test-output\demo_master_app_audio.mp4

# 指定目标码率（1-200 Mbps；省略则使用档位默认码率）
.\build\cmake\Release\mortalsc-cli.exe `
    --mode screen --resolution 1080p --fps 60 --codec h264 --quality high `
    --bitrate 12 --system-audio 1 --mic 0 --duration 5 --output .\build\test-output\demo_bitrate12.mp4

# 使用原生 Media Foundation 校验 MP4 流信息与帧率稳定性，并导出指定时间点预览帧 PNG
.\build\cmake\Release\mortalsc-cli.exe --verify .\build\test-output\demo_1080p60_pip.mp4
.\build\cmake\Release\mortalsc-cli.exe --extract-frame .\build\test-output\demo_1080p60_pip.mp4 .\build\test-output\frame.png --at-sec 2.0

# 仅摄像头口播录制（1080p 原生档位、麦克风、镜像；不启动屏幕捕获）
.\build\cmake\Release\mortalsc-cli.exe `
    --mode camera --camera-tier 1080p --fps 30 --codec h264 --quality high --mic 1 --camera-mirror 1 `
    --duration 5 --output .\build\test-output\demo_camera_only.mp4

# HEVC 紧凑码率省空间录制（系统缺少硬件 HEVC MFT 时自动回退 H.264，5 秒后自动封口）
.\build\cmake\Release\mortalsc-cli.exe `
    --mode screen --resolution 1080p --fps 60 --codec hevc --compact-hevc --quality high `
    --system-audio 1 --mic 0 --duration 5 --output .\build\test-output\demo_compact_hevc.mp4

# 探测 MP4 媒体信息并按起止时间裁剪导出片段（H.264 + AAC）
.\build\cmake\Release\mortalsc-cli.exe --clip-probe .\build\test-output\demo_1080p60_pip.mp4
.\build\cmake\Release\mortalsc-cli.exe --clip .\build\test-output\demo_1080p60_pip.mp4 .\build\test-output\demo_clip.mp4 --start 1.5 --end 4.0

# v0.6 工程模式：生成 .mortalsc 多轨工程包（含屏幕轨、鼠标轨；快捷键记录默认关闭）
.\build\cmake\Release\mortalsc-cli.exe --project --mode region --region 160,100,640,360 --resolution original `
    --fps 30 --codec h264 --quality medium --system-audio 0 --mic 0 --duration 3 --record-keys 0 `
    --output .\build\test-output\demo_project.mortalsc

# 查看工程清单/轨道，渲染指定时间点 GPU 合成预览帧，或一键直出带后期光标/点击动效/按键胶囊的标准 MP4
.\build\cmake\Release\mortalsc-cli.exe --project-info .\build\test-output\demo_project.mortalsc
.\build\cmake\Release\mortalsc-cli.exe --preview-frame .\build\test-output\demo_project.mortalsc .\build\test-output\preview.png --at-sec 1.0 --cursor-smooth smooth --cursor-scale 2.0 --click-effect double-ring --click-color "#3B82F6"
.\build\cmake\Release\mortalsc-cli.exe --export-project .\build\test-output\demo_project.mortalsc .\build\test-output\demo_project.mp4 --cursor-smooth moderate --cursor-scale 1.5 --click-effect ripple --click-color "#FF6B35" --key-hints 1

# 极简模式：仅直出单个 MP4，不创建工程（显式覆盖 --project）
.\build\cmake\Release\mortalsc-cli.exe --minimal-mode --mode region --region 160,100,640,360 --resolution original `
    --fps 30 --codec h264 --quality medium --system-audio 0 --mic 0 --duration 2 `
    --output .\build\test-output\demo_minimal.mp4

# 崩溃恢复：列出未完成会话并恢复（可指定 --recovery-dir 或按单个 sessionId 恢复）
.\build\cmake\Release\mortalsc-cli.exe --recover-list
.\build\cmake\Release\mortalsc-cli.exe --recover-all
.\build\cmake\Release\mortalsc-cli.exe --recover-session <sessionId>
```

> CLI 兼容性说明：原有命令行录制参数、默认单 MP4 输出与既有校验行为保持不变；只有显式传入 `--project` 才生成 `.mortalsc` 工程包，`--record-keys` 默认关闭。桌面客户端默认工程保存由配置项 `projectMode`/`minimalMode` 控制，旧版配置缺少新字段时自动迁移为 `projectMode=true`、`minimalMode=false`、`recordKeysAndHints=false`。

## 已知限制（v0.7.0）

- **v0.7 后期光标、点击动效与按键胶囊**：
  - 所有矢量光标形态均采用 Direct2D 代码几何路径自绘（零外部图标资产与第三方字体），覆盖箭头、手型点击、文本 I-Beam、十字准星、抓手、禁用、触控圆点及常见缩放/等待/帮助形态；第三方应用的自定义非标准光标（`shapeId=99`）在自动模式下会安全回退为高清矢量箭头，用户也可手动统一指定形态或彻底隐藏。
  - **旧版 v0.6 工程兼容**：旧版 v0.6 工程未记录屏幕轨采集区域元数据（`captureOriginX/Y`、`captureWidth/Height`）且工程清单不含 `compositor` 块；此类工程在预览、导出、CLI `--project-info` 与桌面客户端均默认关闭后期光标与点击特效并显示明确提示，以避免区域、多屏或缩放录制产生坐标偏移；重命名、崩溃恢复、派生音频工程等自动保存只回写其他字段、不会写入 `compositor` 块，因此默认关闭状态在多次保存/重开后保持不变。如确认素材为主屏全屏且希望启用，可在桌面端后期面板手动打开开关（启用即显式保存 `compositor` 块，重命名/重开仍保持启用），或在 CLI 中显式传入 `--cursor-render 1` / `--click-effect ripple` 等覆盖参数（开启后仍会保留偏移提醒并按屏幕轨分辨率保守映射）。新 v0.7 录制工程自创建起即持久化 `compositor` 块，不受此兼容规则影响。
  - 若打开旧版工程或单 MP4 转换的屏幕轨且清单标明 `cursorMode="baked"`（源视频已包含硬件光标），预览与导出默认跳过后期矢量光标并给出可见警告以避免重影；如需强制叠加可通过 CLI `--force-cursor-on-baked 1` 显式覆盖。
  - **导出性能与像素一致性说明**：导出阶段启用后期叠加时对每帧执行 NV12 ↔ BGRA 转换与 GPU Direct2D 合成（本机硬件 GPU 实测 1080p 单帧平均约 11.9 ms，约 84 FPS 处理余量；4K60 场景下转换与回读开销会显著上升，后续将探索 GPU NV12 表面直通以进一步提速）。预览/导出像素一致性单测在有损 H.264 编码后比对均值误差（本机实测 `meanChannelDiff ≈ 0.29`），不同 GPU/WARP/编码器环境下量化误差可能略有波动。
  - 实时合成预览由单后台工作线程渲染单帧 GPU 合成，预览会话（`ProjectPreviewSession`）持有与导出相同的软件 NV12 解码路径的持久 MF Source Reader：前向拖拽按顺序读取不 seek，短回退与参数调节由最近帧环形缓存（≤ 64 MiB，1080p 约 21 帧）直接命中、不触碰解码器，仅大跳转（前向超过 1 s 或回退超出缓存窗口）才 seek，片尾回退取帧始终成功；UI 侧拖拽/滑块事件按 33 ms 节流（首个事件立即触发、尾随事件必达、不中断进行中的渲染）并以「最新者胜」合并排队请求。本机实测 1080p60 工程前向拖拽单帧由约 0.9–1.1 s 降至约 13 ms，同时间点参数调节约 5 ms，大跳转约 0.1–0.2 s，2560×1600 工程前向拖拽约 20 ms；尚未引入连续时间线实时播放引擎（计划随 v0.8.0 三栏多段剪辑台演进）。
  - 鼠标运动顺滑手感、4 种点击动效（涟漪扩散、柔和光晕、弹性双环、聚焦微闪）视觉质感、快捷键与「正在输入...」胶囊在深浅色界面上的可读性及多显示器/高 DPI 真实交互体验需由 owner 人工验收；自动化门禁已覆盖零相位对称性、点击锚点零偏差与 8 ms 快速连点防叠加、40 分钟 240 Hz 预计算耗时/内存/取消、旧 v0.6 工程兼容、GPU 共享合成器像素校验、导出抽帧像素存在与静止淡出验证，以及预览帧与导出帧像素级一致性比对。

- 桌面工程模式支持独立摄像头视频轨（`tracks/camera.mp4`）：录制时与屏幕轨共用时间轴并单独编码，manifest 注册 `camera` 轨及 `pipPosition`/`pipSize`/`pipMirror` 布局字段；无摄像头或摄像头初始化/写入失败时发出警告并降级为纯屏幕录制，录制过程不受影响。自动化门禁覆盖摄像头轨清单、PiP 合成边界/奇数坐标/负 stride/镜像单测，以及真实摄像头 CLI 工程录制 → 直出 PiP 导出 → `--verify` → 抽帧；真实摄像头采集画质、长时音画对齐、PiP 观感与多摄像头/热插拔场景仍需在带真实摄像头的机器上由 owner 人工验收。
- `.mortalsc` 工程的“一键直出 MP4”在仅含屏幕轨且无摄像头轨时走无损直接复制路径；包含系统音/麦克风轨时按 `TrackClockModel` 反向映射（`track=(ref-offset)/scale`，与录制端真实 QPC 起始偏移/标定比例方向一致）混流为 AAC 48 kHz 立体声，`WavPcmReader` 支持非 44 字节头、`WAVE_FORMAT_EXTENSIBLE`、`data` 先于 `fmt `、`JUNK`/`LIST`/`BEXT`/`fact` 等常见 chunk、8/16/24/32-bit PCM 与 float32、单声道/多声道与非 48 kHz 输入（统一重采样/下混为 48 kHz 立体声，并保证边界/缓存命中读取与耗尽补静音无阶梯错帧）；含摄像头轨时以清单布局将摄像头画面合成矩形画中画（按 2×2 色度块边界检查合成，支持镜像与越界裁剪）叠加到干净屏幕轨。空音频轨导出时明确警告并降级为无音轨输出，不静默丢音；摄像头轨缺失/禁用/无法解码时给出明确警告并按可用轨道降级；导出先在临时暂存文件上完成并封口（逐轨写入正确时长，容器总时长为音/视频轨较大值，尾部有效且在 0.15 秒容差内的 `mfra` 保留、结构无效或过期索引移除），成功后再原子替换目标文件；后台线程导出提供真实百分比进度与协作式取消，取消/切换工程/关闭窗口会取消任务、有限等待并清理本次生成的输出与带任务标识的 `.partial.mp4`（不删除导出前已存在的目标文件）。自动化 `--smoke-v06`（失败时返回非零进程退出码并输出 `SMOKE_V06_FAILED` 原因）使用合成 440 Hz 音频验证 AAC 波形/频率/峰值/分段方差、音频轨时长偏差、进度 100%、取消清理与合成恢复导出；强制结束恢复用例校验恢复音频内容合理性与容器/逐轨时长一致。`sourceTimeScale` 仅反映录制端由 QPC 测得的设备消费帧数与活动时长的比值（限定 0.98–1.02，短时回退 1.0），无法测量音频设备晶振相对 QPC 的长时真实漂移；真实音频素材、非 48 kHz 设备、20 分钟以上唇音同步漂移与第三方播放器兼容仍需人工验收。
- 快捷键与鼠标事件采集通过 `GetGUIThreadInfo` + 焦点子窗口父链 `GWL_STYLE` `ES_PASSWORD` 检查、UI Automation `IsPassword` 检查与非默认安全桌面检测实现失败关闭（查询失败/异常一律按不确定密码语境抑制）；提权窗口、UIPI 隔离环境、部分自绘/游戏输入及输入法组合场景仍可能无法获取安全上下文而直接抑制记录；真实密码对话框、UAC 安全桌面、多显示器/高 DPI 与输入法场景需人工验收。事件轨只记录组合键与时间戳，绝不记录输入文字。
- 崩溃恢复依赖每 500 ms 心跳日志与 1 秒 fMP4 分片：强断电/强制结束最多可能丢失最后一个未完成分片与最近一个心跳窗口的统计信息，恢复后的工程时长以日志活动时长与保留的完整分片为准；恢复/导出前会修补未封口 WAV 头并统一容器时长（逐轨写入真实音频/视频时长，容器时长为两者较大值；保留尾部有效且在 0.15 秒容差内的 `mfra`，仅移除结构无效或过期的索引）。恢复日志路径限于恢复目录与同名 `.partial` 暂存约束，损坏日志产生可见诊断并标记失败（schema 非法或 JSON 损坏的日志保持原状以便排查，不会被自动覆盖）。极端断电、磁盘写满、文件系统损坏、导出取消/覆盖时磁盘写满的原子性失败清理与多次连续崩溃场景需人工结合真实硬件验收。`--recover-all` 只要任一 journal 恢复失败即返回退出码 1，但其余成功会话仍会保留并逐行输出 `RECOVERY_RESULT`，脚本需按行解析。
- 录制库 5 秒撤销删除在超时后尝试移交回收站；若回收站不可用则按清理流程移除暂存条目，应用退出与下次启动时会清理过期的 `.mortalsc_undo_*` 暂存条目；正式删除前仍建议确认重要工程已备份。
- `mortalsc-cli.exe` 未嵌入 PE 版本资源（FileVersion/ProductVersion 为空），安装包与桌面 `MortalSC.exe` 为 0.7.0；不影响功能，但部分文件属性工具不会显示 CLI 版本。
- 摄像头实时预览当前每帧执行一次 CPU 全量拷贝并在 UI 线程重绘，高分辨率/高帧率下仍有优化空间（后续迁移到 GPU 纹理直通与局部更新）。
- 现有整屏 WGC 捕获在 `--fps 30` 下仍按约 60 fps 接收输入帧，导致 `--verify` 中 `NominalFPS` 与 `EffectiveFPS` 与目标帧率存在偏差；编码实际按目标帧率写入，后续统一输入帧节流与时间戳策略。
- 自定义分辨率仅做基础边界校验，极端大分辨率依赖编码器/系统资源自行失败并返回错误，尚未设置更严格的自定义上限。
- 单应用独立音频依赖 WASAPI Process Loopback，仅支持 Windows 11 或 Windows Server 2022 及以上；旧版系统或进程回环激活/初始化/启动失败时会明确警告并回退为采集全部系统声音（`LoopbackStatus=fallback (system loopback)` 与 `FallbackReason`）。鼠标/键盘全局热键与目标应用退出后的成片听感仍需在真实多应用并发场景下进行人工验收。
- 提词器语音跟随仅调用 Windows 自带离线识别，需要系统已安装对应识别语言包；未安装、初始化失败、6 秒内启动超时或 8 秒内无匹配时会明确提示并自动降级为按速度滚动。真实环境下的中文连续识别准确度与降级提示仍需人工验收；备忘记事/提词的显示效果与防自录需在真实多显示器/高 DPI 场景下人工验收。
- 防干扰桌面中的“自动隐藏任务栏”为实验性功能，不同 Windows 版本与多任务栏配置下表现可能不同；异常退出恢复机制（含恢复失败保留标记重试）需结合强退场景人工验收。
- 本机构建的应用与安装包未进行 Authenticode 代码签名，对外分发前需配置代码签名；Inno Setup 商业分发许可需按发布场景确认。

## 许可证

本项目采用 MIT License，版权与许可全文见根目录 [`LICENSE`](LICENSE)。
