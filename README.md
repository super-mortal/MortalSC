# MortalSC

MortalSC 是一款面向 Windows 11 的原生高性能录屏工具，采用 C++20、WinUI 3（Windows App SDK 1.8）与 Win32/Direct2D 自绘浮层构建，提供低开销、高帧率的屏幕、窗口、区域与仅摄像头录制体验，并支持全局快捷键、区域精调、摄像头实时预览、单应用独立音频、录制备忘提词与防干扰桌面。

v0.14.0 新增**离线可编辑 HTML 动效与后台空闲预渲染缓存**：基于系统 WebView2 运行时的**离线确定性 HTML 动效引擎**（透明背景 HTML/CSS/JS 离屏渲染、禁用计时器 / 动画 / 时钟与随机源、注入确定性 `window.mortalsc.seek(t)` 逐帧定位，同一时刻 t 逐像素一致，预览与导出共用同一引擎与布局；屏蔽全部外部网络请求；运行时缺失时编辑器不崩溃、仅提示官方安装指引且**不自动下载 / 安装**，导出含动效的范围时以明确错误中止）；**4 个 100% 原创模板**（章节开场卡 / 要点列表卡 / 快捷键·代码讲解卡 / 结尾关注卡，程序化节拍与音效、内嵌摄像头画中画槽位、仅系统字体，不引用任何外部模板 / 素材 / 字体 / 脚本）；动效卡既可作为**全屏章节转场**放在主轨（后续片段自动后移，删除转场闭合间隙，撤销 / 重做时间重映射一致），也可作为**叠加图层**（最多 2 条轨道）叠加在画面上；画布中**点击选中**文字 / 形状元素、拖拽 / 旋转 / 缩放、颜色 / 字重、替换图片槽位、`Delete` 隐藏，编辑以 `MotionElementEdit` 保存在片段上（模板目录只读、同级片段互不影响）并支持撤销重做与持久化（`edit_timeline.json` schema 7 的 `htmlMotion` 块（叠加在 v0.13 `subtitles` 块之上），兼容 schema 1–6、高于 7 拒绝、未触碰动效的旧工程字节不变）；**空闲预渲染缓存**——接通电源 + 编辑器空闲 + 片段 ≥ 10 秒时以最低优先级线程按 ≤ 30 秒分段预渲染当前导出设置下的视频，导出时直接复用（仅改音频不必重新合成视频），分辨率 / 编码 / 画质 / 视觉参数变化自动失效，无损单片段快速路径始终优先，设置页显示缓存条目 / 大小 / 配额并支持「一键清理」，工具栏「缓存」开关可关闭；CLI 新增 `--timeline-html-motion` 命令族、`--html-template-list`、`--html-render`、`--prerender-cache-*` 与 `--use-prerender-cache`（严格校验，未知或越界参数均以退出码 1 拒绝）。

v0.13.0 新增**纯本地声学气口停顿收紧、双语字幕轨道与逐句校对工作台、标准 `.srt` 导入导出以及合规分层语音识别建轴**（并与 v0.11.0 音频混音管线及 v0.12.0 隐私/视觉图层完整整合）：内置纯 C++ 10 ms 帧能量 dBFS 与自适应底噪阈值分析，识别 `>=0.35 s` 静音停顿并跨 `<=20 ms` 轻微杂音，按源汇总停顿统计，一键批量收紧口播停顿并在两侧对称保留 2–4 帧换气余量（单步原子撤销）；默认音频提取提供者 `V011MixTimelineAudioSource` 直接衔接 v0.11.0 `AudioMixEngine` 与 `PackageAudioBusSource`（包含麦克风降噪、补录旁白、EBU R128 响度归一化、人声闪避、峰值限幅以及 v0.12.0 B-Roll 音轨），同时保留 `ITranscriptAudioSource` 接口可扩展性；三栏时间线编辑器左栏新增「字幕校对」工作台（含「先定剪再生成字幕」工作流提示、主字幕/第二语言副字幕逐句编辑、超长行与异常标点语义拆分提示、静音边缘一键吸附），时间线新增蓝色「字幕」轨道支持拖拽与两端微调，右栏新增字幕样式检查器（字号比例、底边距、主/副文字颜色、底板不透明度、Windows 本机系统字体枚举、粗体、双语显隐、淡入/上浮/弹出/打字机入场动画与 `holdToNext`），预览与 MP4 导出统一经 `SharedFrameCompositor`（Direct2D/DirectWrite）逐帧合成在视觉图层之上保持一致；支持标准 `.srt` 主/副/双语导入导出（UTF-8 BOM / CRLF / 毫秒精度 / 序号与标点完整往返）；支持 Windows 内置离线语音识别通道（自动检测本机语言包、缺失时引导前往 `ms-settings:speech`，安装包绝不捆绑第三方语音大模型二进制或权重）及可选用户自配兼容音频转写 API（端点经 `WinHttpCrackUrl` 严格校验、密钥经 Windows DPAPI 加密仅存本机配置、绝不写入仓库/工程/日志），自动过滤纯填充音并保留真实口语与版本号/数字；`edit_timeline.json` 升级至 schema 6（在 v0.11 `audio` 与 v0.12 `visual` 块之上新增增量可选 `subtitles` 块，完整向后兼容 schema 1/2/3/4/5，恒等字幕省略该块，`project.json` 不变）；CLI 新增 `--timeline-analyze-pauses`、`--timeline-tighten-pauses`、`--timeline-subtitles`、`--timeline-import-srt`、`--timeline-export-srt`、`--speech-check-packs` 与 `--timeline-transcribe`（与既有命令互斥校验，越界/非法参数均以退出码 1 拒绝）。

v0.12.0 新增**隐私遮罩与视觉图层**：时间范围内生效的**模糊遮罩**与**聚光**（圆角、模糊强度 / 暗化与边缘柔化、平滑淡入淡出，坐标以源画面归一化保存，跟随 v0.9 Auto-Zoom 与 3D 运镜一起变换、零偏移不漏边）；**多图层 B-Roll 画中画视频**（来自媒体区任一视频源，位置 / 大小 / 不透明度 / 独立音量 / 0.25×–4× 变速、矩形 / 圆角 / 圆形蒙版，默认位于摄像头画面之下，可切换为之上；可开启「随运镜」让叠加层在源画面空间随缩放 / 3D 一起变换放大）与**多图层图片贴纸**（PNG / JPG / WebP / GIF 首帧，旋转 / 圆角 / 描边 / 投影 / 毛玻璃背景模糊、自动隐藏下层、11 种入场 / 出场动画、记住上次选择；图片复制进工程包 `stickers/` 仅本地引用）；每个家族 4 条独立图层轨道，新建自动落入空闲层，**一键整理图层**，监视器画布拖拽 / 八向手柄缩放吸附画布中心与边缘（`Alt` 跳过吸附）；全部编辑可撤销重做并持久化为 `edit_timeline.json` 的独立 `visual` 块（v0.12.0 起为 schema 5，v0.13.0 升级至 schema 6，完整兼容 schema 1/2/3/4/5，恒等视觉省略 `visual` 块，`project.json` 不变）；预览（含低分辨率流畅模式）与导出统一经由 `SharedFrameCompositor::CompositeSceneFrame` 逐帧合成；CLI 新增 `--timeline-visual` 命令族（严格校验，未知或越界参数均以退出码 1 拒绝）。

v0.11.0 新增**分轨音频混音、补录旁白、程序化操作音效与纯音频导出**：三栏时间线编辑器在运镜轨道下方新增「音乐 / 音效」「旁白」两条音频轨道行（最多 8 条逻辑子轨堆叠显示）与属性区「音频混音 (v0.11)」分组——系统声 / 麦克风分轨增益与静音、麦克风降噪（`off | light | standard | strong`，STFT 谱减 + 滑窗中位数噪声估计）、全片 EBU R128 响度标准化（编辑停止后自动在后台分析、结果缓存至 `%USERPROFILE%\.mortalsc\cache\loudness`，不阻塞编辑）、峰值软限幅（上限 −24–0 dBFS）与 Audio Ducking 人声闪避（以麦克风 / 旁白为侧链按攻击 / 释放曲线压低音乐 / 音效 / 合成音效：攻击 1–500 ms、释放 10–5000 ms、压低量 0–24 dB、阈值 −80–0 dB）；多轨背景音乐 / 音效（导入本地 WAV / MP3 / M4A / AAC / FLAC / OGG / WMA 等 Media Foundation 可解码音频，复制进工程包 `media/` 或按绝对路径引用，放置到播放头后可裁剪 / 增益 / 淡入淡出 / 0.5×–2× 倍速 / 静音 / 锁定 / 更改类型与轨道，一键整理压缩空轨，随涟漪剪辑自动重映射）；**补录旁白**（在播放头处用麦克风实时录制，录制期间原片静音播放并显示实时波形与峰值，`Space` 落轨、`Esc` 放弃，WAV 存于工程包 `audio/`）；**程序化操作音效**（纯 C++ 数学合成的 4 种打字 / 3 种鼠标点击 / 2 种缩放呼啸音色，自动对齐录制的按键、鼠标按下与缩放段时间点，停顿处保持安静，分类开关 / 试听 / 音量 / 音高 / 打字间隔随场景预设保存）；**纯音频导出 `.m4a`**（AAC-LC 48 kHz 立体声，经与 MP4 导出和编辑器预览完全相同的 `AudioMixEngine` 混音管线，预览与导出逐样本一致并由单测比对）；`edit_timeline.json` 新增独立 `audio` 块（v0.11.0 为 schema 4，v0.14.0 起随 schema 7 保存，完整兼容 schema 1/2/3/4/5/6，恒等子对象省略，未触碰音频的工程保持字节稳定）；CLI 新增 `--timeline-audio*`、`--export-audio-m4a` 与 `--sound-synth-render` 命令，`--verify` 支持纯音频 `.m4a` 校验（未知或越界参数均以退出码 1 拒绝）。

v0.10.0 新增**画布比例与无损裁切、动态背景与卡片布局、矢量样机外框、摄像头后期编排与轻量美颜以及个人场景预设**：支持 9 种画布比例（自适应 / 16:9 / 9:16 / 4:3 / 3:4 / 1:1 / 2.39:1 / 1:2.39 / 自定义，偶数像素对齐，高分屏 + 内边距超出 4096 px 时 H.264 路径自动等比收敛至 4096 内并提示、HEVC 路径保留原生超高像素）与整段源/单片段独立无损裁切（交互式九宫格 + 8 向手柄、光标与点击坐标源↔画布精准映射）；支持纯色、渐变、5 种程序化几何图案（浅/深网格、浅/深点阵、等角网格）、3 种确定性 GPU HLSL 动态流光（流动网格、流动点阵、流体渐变）、本地图片壁纸、循环视频壁纸、Windows 系统壁纸只读路径引用（绝不复制系统版权图片）以及卡片内边距/缩放/圆角/描边/阴影/背景模糊；支持 7 种 100% 中性现代几何矢量样机外框（无边框、浅/深桌面窗口、浅/深浏览器含自定义标题与网址栏文字、横竖自适应手机/平板），并可随 v0.9 3D 透视运镜一起透视变形且不露黑边；支持摄像头 6 种形状预设与连续圆角插值（含全屏口播 ↔ 角落圆形画中画平滑过渡）、监视器画布拖拽与缩放、蒙版内平移缩放、联动 v0.9 Auto-Zoom 的屏幕局部放大自动缩小避让、`±10 s` 多锚点音画同步曲线、HLSL 保边双边滤波磨皮与柔和亮肤（零第三方人脸 SDK）以及时间线第 3 条**摄像头运镜轨道**（波纹剪辑自动重映射）；支持个人场景预设存取/设为新录制默认/套用全片或选中片段及主轨切点两侧样式平滑插值；`edit_timeline.json` 升级至 schema 3（完整兼容 schema 1/2，恒等场景省略 `scene` 块），预览与导出统一经由 `SharedFrameCompositor::CompositeSceneFrame` 逐帧合成；CLI 新增 `--timeline-canvas` 与 `--scene-preset-*` 命令（严格校验参数、未知或越界参数均以退出码 1 拒绝）。

v0.9.0 新增**相机运镜**：一键**自动缩放**按录制时的鼠标点击生成缩放片段（点击聚类、死区去抖、末次点击后保持，后台生成并替换既有自动片段，手动片段不受影响），三栏时间线编辑器新增「缩放」「3D」两条运镜轨道与运镜属性区（缩放倍数、起止时机、保持 / 慢推、线性 / 二次 / 三次 / 五次 / 弹簧 / 自定义贝塞尔缓动、入场 / 出场过渡、焦点坐标；3D 关键帧列表：俯仰 / 偏航 / 滚转 / 透视 / 缩放 / 偏移）、可拖动的**焦点板**（最近一帧 + 焦点锚点 + 边缘安全内缩可达框，与画布一致、不露黑边，相邻缩放片段间无缝重聚焦）、**全局运镜**（鼠标跟随视差、暗角、多子帧运动模糊、景深，硬件 GPU 与软件渲染的质量降级规则明确）与**开场**（聚拢 / 侧滑 / 轻 3D / 关闭，屏幕 / 摄像头 / 海报元素，时长 + 交错），`Ctrl+C` / `Ctrl+V` / `Ctrl+Shift+V` 复制 / 粘贴运镜片段与属性，所有运镜编辑均可撤销重做并保存为 `edit_timeline.json` schema 2（v0.8 工程以无运镜方式打开；v0.10.0 起统一升级为 schema 3）；预览与时间线导出共用同一套运镜合成管线（缩放视口 → 3D 姿态 / 视差（含过扫描）→ 开场姿态（无过扫描）→ 暗角 / 子帧模糊 / 景深 → 开场海报 → 按画布坐标叠加在最上层的摄像头画中画与按键胶囊），3D 运镜可叠加在自动缩放之上；CLI 新增 `--timeline-auto-zoom`、`--timeline-motion`、`--timeline-opening` 与 `--export-motion`，并修复媒体缓存缩略图定位偶发被拒的问题。

v0.8.0 新增 **三栏时间线编辑器**（左侧媒体区 / 中部监视器与多段剪辑时间线 / 右侧属性区：分割、波纹修剪、波纹删除、合并相邻同源片段、1×–100× 变速、冻结帧、黑场、标记与多级撤销/重做，复制或引用方式导入外部 MP4 与其他工程，缺失媒体重新链接，三栏布局与缩放持久化；编辑结果保存为工程包内独立的 `edit_timeline.json`，`project.json` 与录制轨保持字节不变，v0.6/v0.7 工程打开即为单个派生片段）、**时间线导出**（整个时间线或所选连续片段范围，原始分辨率 / 1080p / 1440p / 4K，30 / 60 fps，H.264 / HEVC，紧凑 / 高 / 母版，导出前估算文件大小，后台进度与取消；沿用 Media Foundation 编码与 v0.7 GPU 共享帧合成器，使光标 / 点击特效 / 按键胶囊 / 摄像头画中画与预览逐帧一致）、**CLI 时间线编辑与导出命令**（`--timeline-*`、`--timeline-export`、`--estimate-only`、`--dry-run`）与**媒体分析命令及缓存**（`--waveform`、`--thumbnails`，结果缓存于 `%USERPROFILE%\.mortalsc\cache`），并修复摄像头画中画 NV12 色度采样错位（预览与导出同路径生效）。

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
  - **时间线编辑核心模块（v0.8.0）**：不可变 `EditTimeline`（`sources` / `clips` / `markers`，媒体 / 冻结帧 / 黑场三类片段，输出时间 ↔ 片段源时间映射与 `ClipAt` 查询）与 `EditHistory` 多级撤销重做；`SplitClip` / `RippleTrimClip` / `RippleDeleteClip` / `RippleDeleteRange` / `MergeClips` / `MergeAllAdjacentClips` / `SetClipSpeed` / `InsertFreezeFrame` / `InsertBlack` / `InsertClipFromSource` / `AddMarker` 编辑操作；`ImportMedia`（复制进工程包 `media/` 目录或原地引用，支持 MP4 与其他 `.mortalsc` 工程包）与 `RelinkSource`；`LoadEditTimeline` / `SaveEditTimeline` 持久化到工程包内 `edit_timeline.json`（`project.json` 不变；旧工程按单个派生片段打开，首次保存编辑后 `derivedFromProject` 置 0）；`MediaCache` 波形 / 缩略图分析缓存（内存 LRU + 磁盘二进制条目，按路径 / 大小 / 修改时间 / 请求参数键控，统计提取 / 内存命中 / 磁盘命中 / 取消次数，支持协作式取消，并在未初始化 COM 的调用线程上自行作用域初始化以保证磁盘回写与回读）；`TimelineExportOptions` / `ExportEditTimelineToMp4` 时间线导出（范围、分辨率、帧率、编码、质量、码率、音频 / 摄像头开关，`estimateOnly` 估算，单片段恒等条件委托 v0.7 工程导出快速路径，否则 Media Foundation `IMFSinkWriter` 编码 + v0.7 `SharedFrameCompositor` 逐帧合成，HEVC 硬件优先软件回退、均不可用时明确报错不静默降级，临时文件封口后原子替换目标，取消清理）；`TimelinePreviewSession` 编辑器逐帧预览会话（与导出同一套源时间映射 / floor 取帧 / 黑边缩放 / 画中画 / 叠加管线，支持低分辨率流畅模式，静音）；v0.11.0 修复：播放头或导出范围落在最后一个编码采样结束时间之后时（录制器停止时以墙钟时长覆写容器时长并写入清单，首帧采集延迟使其略长于末帧结束时间；编辑器会为下一个打开的工程恢复上次播放头位置），预览会话与导出的首次定位不再报「未解码出任何视频帧」，而是与顺序读取一致保持末帧；片尾回退为有限两步（先从请求位置后退 2 s，再回到文件开头，绝不重复同一位置），声明时长远长于末样本（尾隙超过 2 s）或视频流为空时在有限步内返回末帧或明确错误，不再在同一位置反复重试
  - **相机运镜核心模块（v0.9.0）**：`MotionTrack`（挂载在输出时钟上）——缩放片段 `ZoomClip`（起止 / 1–6× 缩放 / 源归一化焦点坐标 / 缓动 / 入场出场过渡 / `automatic` 标记 / Hold | SlowPush 保持方式）、3D 片段 `Motion3dClip`（可关键帧化的俯仰 / 偏航 / 滚转 ±45°、透视 0–1、缩放 0.5–4×、偏移 ±1，至多 16 帧，首帧固定在片段起点）、全局设置（鼠标跟随视差 0–15°、暗角、多子帧运动模糊子帧数 + 快门、景深、边缘安全内缩）与开场（`gather | slide | light3d | none`，屏幕 / 摄像头 / 海报元素，时长 + 交错，交错不超过时长；时长 0 = 无开场）；`GenerateAutoZoomClips`（点击聚类 800 ms 间隔 + 48 px 死区去抖 → 经 v0.8 输出时钟映射覆盖变速 / 冻结 / 黑场 / 多段片段 → 默认 2.5×、弹簧缓动、末次点击后保持 1.2 s 的自动缩放片段；替换既有自动片段，手动片段保留）、相邻缩放片段间隔 ≤1.5 s 时的无缝重聚焦、线性 / 二次 / 三次 / 五次 / 物理弹簧（稳定收敛）/ 自定义三次贝塞尔缓动、3D 姿态单应变换 + 过扫描（任意姿态不露黑边）、鼠标跟随微视差、确定性多子帧运动模糊（静止帧自动折叠为单子帧）、浅景深与固定的合成顺序（缩放视口（对数空间插值）→ 3D 姿态 / 视差（含过扫描）→ 开场姿态（无过扫描）→ 暗角 / 子帧模糊 / 景深 → 开场海报 → 按画布坐标叠加在最上层的摄像头画中画与按键胶囊）；`CopyMotionClip` / `PasteMotionClip` / `PasteMotionAttributesOnly` 复制粘贴；`LoadEditTimeline` / `SaveEditTimeline` 持久化为 `edit_timeline.json`（v0.10.0 起为 schema 3，v0.11.0 起为 schema 4，v0.12.0 起为 schema 5；`ValidateMotionTrack` 严格校验，v0.8 / schema-1 工程以无运镜加载、v0.9 / schema-2 工程保留运镜、v0.10 / schema-3 工程保留运镜与场景，打开后均归一化为 5，高于 5 的版本拒绝，恒等运镜不写 `motion` 键以保持 v0.8 文件布局字节稳定，`project.json` 不变）；`RenderMotionFrame`（D3D11 / D2D / HLSL：warp + 3D 透视着色器、2× 超采样、线性光边缘覆盖、DoF 环形核、暗角）；`TimelinePreviewSession` 与 `ExportEditTimelineToMp4` 共用 `EvaluateMotionFrame` 与同一合成器（预览与导出逐帧一致，由单测逐帧比对），运镜开启时 v0.8 无损快速导出路径不适用；质量档位明确：硬件 GPU 2× 超采样（开启子帧模糊 / 景深时为 1×）、至多 4（开启景深）/ 8 子帧、允许景深；**软件渲染（WARP）降级规则：无超采样、至多 2 子帧、无景深**
  - **视觉场景与画布合成核心模块（v0.10.0）**：新增 `canvas_layout`（9 种画布比例预设、偶数对齐、`ApplyCodecDimensionPolicy` H.264 4096 px 自动等比收敛 vs HEVC 原生保留、整段源/单片段无损裁切与源↔画布坐标映射、九宫格构图线与 8 向手柄拖拽几何）、`canvas_background`（纯色/渐变/5 种程序化几何图案/3 种确定性 GPU HLSL 动态流光/本地图片 WIC 解码与 Media Foundation 循环视频壁纸/Windows 系统壁纸只读路径发现 `DiscoverWindowsWallpapers`/卡片几何布局）、`mockup_frame`（7 种中性几何矢量外框与 Direct2D 渲染器，无第三方品牌图标，支持自定义窗口标题与网址栏文字）、`camera_post`（6 种摄像头形状预设、连续圆角与全屏↔圆形画中画平滑插值、蒙版内平移缩放、联动屏幕缩放焦点的自动缩小避让规则、`±10 s` 多锚点音画同步偏移插值、HLSL 保边双边滤波磨皮与柔和亮肤滤镜）、`scene_preset`（隔离目录预设 JSON 存取/默认预设标记/跨切点样式平滑插值）与 `scene_timeline`（`SceneTrack`、`CameraMotionClip` 与波纹剪辑协同重映射，`edit_timeline.json` 升级至 schema 3，向后兼容 schema 1/2，高于 3 返回 `SchemaUnsupported`；v0.11.0 起文件为 schema 4 并新增可选 `audio` 块，v0.12.0 起为 schema 5 并新增可选 `visual` 块）；`SharedFrameCompositor::CompositeSceneFrame` 统一驱动实时预览与 MP4 导出（背景层 + 可选背景模糊 → 无损裁切主屏 + 光标/点击映射 + 卡片圆角/描边/阴影 + 矢量样机外框 → 联合 v0.9 3D 透视与开场变换 → 摄像头运动轨/避让/同步偏移/HLSL 美颜/连续圆角层 → 最顶层按键提示胶囊）
  - **音频混音核心模块（v0.11.0）**：`audio_mix`（纯逻辑值模型：系统 / 麦克风总线增益 / 静音 / 麦克风降噪模式、闪避设置、响度标准化设置、峰值软限幅设置、导入音频源与最多 8 条逻辑轨上的音频片段——类型 `music | sfx | voiceover`（别名 `bgm | effect | narration`）、起止 / 入出点 / 0.5×–2× 倍速 / 增益 / 线性淡入淡出 / 静音 / 锁定，以及程序化音效设置；`Validate*Settings` 与整轨严格校验，同轨片段永不重叠，锁定片段不参与涟漪重映射；持久化为 `edit_timeline.json` 的可选 `audio` 块（v0.11.0 为 schema 4，v0.12.0 起随 schema 5 保存），恒等子对象省略以保持未触碰音频工程的字节稳定）、`audio_mix_engine`（`AudioMixEngine`：以绝对帧索引寻址的 48 kHz 立体声逐样本混音链——系统 / 麦克风总线增益与静音 → 麦克风 STFT 谱减降噪（2048 点 FFT、64 块滑窗中位数噪声估计、3 bin 增益平滑抑制音乐噪声，随机访问前预卷 67 个 hop 块）→ 旁白片段（干声）+ 音乐 / 音效片段与合成音效 × 闪避包络（512 帧块，以麦克风为侧链）→ 静态 EBU R128 响度增益（整片顺序分析一次得到）→ 软拐点峰值限幅 → int16；`PackageAudioBusSource` 绑定工程包轨道，并为每层 v0.12 B-Roll 叠加按 `sourceId/overlay/<clipId>` 键独立解码、按自身源时间 / 变速 / 音量 / 淡入淡出采样后混入系统总线；MP4 导出、`.m4a` 导出与编辑器预览共用同一引擎与同一 `IPcmSource` 解码结果，预览与导出逐样本一致）、`sound_synth`（纯 C++ 数学合成，确定性且无任何外部采样：打字 `mechanical | membrane | soft | typewriter`、鼠标点击 `crisp | soft | deep`、缩放呼啸 `airy | cinematic`，`RenderSynthSound` 输出 48 kHz 立体声）、`audio_file_reader`（工程 WAV 轨读取器与 Media Foundation PCM 读取器统一为 48 kHz 立体声 s16 随机访问 `IPcmSource`，供导出 / 预览 / 混音引擎共用）、`audio_loudness_cache`（EBU R128 综合 / 瞬时 / 短期响度、采样峰值、静态增益与门控标记的 JSON 缓存，位于 `%USERPROFILE%\.mortalsc\cache\loudness`，遵循 `MORTALSC_PROFILE_ROOT`，以全部影响测量的输入（音频设置 / 音频片段与来源 / 时间线片段 / 运镜缩放片段 / 外部视频源文件 / v0.12 B-Roll 叠加层的时机 / 变速 / 音量 / 淡入淡出 / 工程音频与事件文件的大小 + 修改时间）的 64 位 FNV-1a 指纹为键，仅缓存响度数值、不缓存音频与闪避包络）以及 `audio_player` / `audio_session`（WASAPI 共享模式事件驱动的 `PcmPlayer` 推送渲染与 `TimelineAudioSession` 时间线音频会话，编辑器监听与旁白录制走与导出相同的混音链；重采样位置状态为纯函数式 `PcmResampler`——队列排空即输出静音并复位，空闲 / 暂停 / 欠载期间不累积源位置，恢复出帧后不会吞音或跳位）
  - **隐私遮罩与视觉图层核心模块（v0.12.0）**：新增 `visual_timeline`（`VisualTrack`：`BlurRegionClip` / `SpotlightClip` / `OverlayVideoClip` / `StickerClip` 四个家族各 4 条图层轨道，源归一化或画布归一化矩形、圆角、模糊强度 / 暗化 / 边缘柔化、独立音量 / 变速 / 源入点、蒙版形状、旋转 / 描边 / 投影 / 毛玻璃背景、入场出场动画与时长、淡入淡出；`Add*Clip` / `Update*Clip` / `Remove*Clip` 不可变编辑，`MakeUniqueVisualClipId` 生成 `blur-` / `spot-` / `ovl-` / `stk-` 前缀 ID，`AssignLowestFreeTrack` 半开区间空闲层分配，`OrganizeVisualLayers` 按开始时间贪心整理，`ComputeCanvasSnap` / `CollectCanvasSnapGuides` 画布中心与边缘吸附（默认阈值 0.01），`EvaluateVisualFrame` 逐帧求值淡入淡出 / 层序 / 隐藏下层 / 11 种贴纸动画，`RemapVisualTrackIntervals` 随波纹剪辑重映射，`CopyStickerIntoPackage` 将 PNG / JPG / WebP / GIF 复制进工程包 `stickers/` 并返回包内相对路径（拒绝包外相对路径与绝对路径），`ValidateVisualTrack` 严格校验矩形 / 轨道 / 时长 / 动画名 / 图片路径与源存在性，`edit_timeline.json` 升级至 schema 5 并在 v0.11 `audio` 块之上新增可选 `visual` 块，向后兼容 schema 1/2/3/4（schema 4 文件的音频数据完整保留），恒等视觉省略 `visual` 块以保持旧文件布局，高于 5 返回 `SchemaUnsupported`）与 `visual_assets`（`VisualAssetCache`：贴纸 WIC 解码按字节上限 LRU，B-Roll 叠加视频解码器按数量上限 LRU 并以帧序列号识别原地更新的解码帧，避免复用旧帧；所有资产仅来自工程包内本地文件）；隐私模糊在源像素空间（卡片裁剪内）以 CPU 可分离三通道盒式模糊（近似高斯、边缘钳制、1 px 抗锯齿圆角 / 椭圆蒙版）完成，聚光以 A8 不透明度层 + 黑色遮罩实现，二者均在光标之前合成并随 Auto-Zoom / 3D 一起变换；叠加视频 / 贴纸默认按画布坐标位于摄像头之下（可切换为之上），「随运镜」时在源画面空间合成；`SharedFrameCompositor::CompositeSceneFrame` 在同一帧内完成上述所有层级，`TimelinePreviewSession` 与 `ExportEditTimelineToMp4` 共用该管线（预览含低分辨率模式与导出逐帧一致）；混音引擎的 `PackageAudioBusSource` 新增 `SourceAudio{mediaSourceId, isOverlay}` 与按 `sourceId/overlay/<clipId>` 键控的叠加条目，按片段源时间采样并乘以音量与淡入淡出系数后混入系统总线，预览 / MP4 / `.m4a` 导出共用同一实现，只影响 B-Roll 自身音轨
  - **离线 HTML 动效核心模块（v0.14.0）**：新增 `html_motion_timeline`（`HtmlMotionTrack.overlays` 叠加片段 `HtmlMotionClip` 与主轨 `EditClipKind::Motion` 转场片段；`HtmlMotionClipData` 保存模板 id、声明参数覆盖 `params`、逐元素编辑 `edits`（`MotionElementEdit`：偏移 / 缩放 / 旋转 / 颜色 / 字重 / 隐藏 / 图片替换）、摄像头槽位、程序化音频开关与增益；`FindHtmlMotionTemplate` 提供 4 个原创模板的只读目录——章节开场卡（默认 4 s / 最长 30 s，不透明背景）、要点列表卡（6 s / 60 s，声明 11 个元素 card / title / badge-1..4 / line-1..4 / camera-slot）、快捷键·代码讲解卡（7 s / 60 s，图片槽位）、结尾关注卡（5 s / 30 s，图片槽位）；`SetHtmlMotionParam` / `SetHtmlMotionElementEdit` 严格校验（未知参数、非 `#RRGGBB` 颜色、超出声明行数、未知元素、越界变换一律拒绝）；`InsertHtmlMotionTransition` / `RemoveHtmlMotionTransition` 的波纹时间重映射（后续片段平移、删除闭合间隙、撤销重做一致、叠加片段按时机同步平移）；JSON 持久化为 `htmlMotion` 块（`overlays[]` 每项含 `timing` 与 `htmlMotion`（`template` / `params` / `edits` / `cameraSlot` 等），主轨转场随片段保存 `kind=motion` + `htmlMotion`，恒等时省略整块）；`html_motion_engine`（系统 WebView2 离屏确定性引擎：透明背景、禁用计时器 / 时钟、`window.mortalsc.seek(t)` 逐帧定位并回读 BGRA 与元素框、`WebResourceRequested` / `NavigationStarting` 仅放行 `about:blank` 与内联 `data:` URI（其余一切协议一律以 403 / 取消拦截），运行时缺失时 `Availability::RuntimeMissing` 优雅降级并输出官方指引，不下载 / 不安装；编辑模式 `editorMode` 显示槽位占位并返回元素框供命中测试）；`html_motion_audio`（随模板节拍程序化合成打字 / 点击 / 呼啸音效，确定性、与画面对齐、可按片段静音 / 调增益）；`prerender_cache`（`PlanPrerenderSegments` 把 ≥ 10 s 的媒体片段按 ≤ 30 s 帧对齐分段，`BuildPrerenderKeyInputs` + `ComputePrerenderSegmentKey` 以导出分辨率 / 帧率 / 编码 / 画质 / 摄像头 / 运镜开关、估算宽高与码率、合成器设置、v0.13 字幕轨道、事件文件与源文件指纹构成 FNV-1a 64 位键，`RenderPrerenderSegment` 仅视频渲染并写入 `<媒体缓存目录>\prerender\entries\<key>\`（`meta.json` + `segment.mp4`），`LookupPrerenderSegment` 校验元数据与文件，LRU 2 GB 配额 + 残留清理 `RunPrerenderCacheMaintenance`，`QueryPrerenderScheduleState` 判断交流电源 + 用户空闲 ≥ 8 s + 编辑器空闲，线程安全、可取消、退出时清理）；`ExportEditTimelineToMp4` 新增 `usePrerenderCache`（命中片段解码后重编码而非重新合成，音频仍实时混音，无损快速路径优先级始终更高），`TimelinePreviewSession` 与导出共用 `EvaluateHtmlMotionFrame` + `HtmlMotionEngine::RenderFrame` 逐帧取图后由 `SharedFrameCompositor::CompositeSceneFrame` 合成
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
  - **三栏时间线编辑器（v0.8.0）**：从录制库 / 完成卡片打开 `.mortalsc` 工程进入编辑器——左侧**媒体区**（媒体源缩略图与文件状态、「复制导入」将外部 MP4 或其他工程包的媒体复制进工程包 / 「引用导入」按绝对路径原地引用、「插入到播放头」、缺失文件「重新链接」）、中部**监视器**（由 `TimelinePreviewSession` 在后台线程按输出时间逐帧渲染，与导出相同的源时间映射 → 解码 → 黑边缩放 → 摄像头画中画 → 光标 / 点击 / 按键胶囊叠加；「流畅」低分辨率预览与原画预览切换；默认静音）与**时间线**（标尺 + 缩略图轨道 + 波形 + 播放头 + 标记；片段选择、`Alt+点击` 原位分割、吸附到片段边界 / 标记 / 播放头、`+` / `-` / 滚轮缩放、`Ctrl+0` 适应整个时间线、`Shift+滚轮` / 中键拖动平移）、右侧**属性区**（所选片段信息与标签、1×–100× 对数变速滑块、「合并全部相邻同源片段」、标记列表点击跳转、「恢复默认布局」与「保存 (Ctrl+S)」）；工具栏提供撤销 / 重做、分割（`S`）、删除（`D` / `Delete`，后续前移）、冻结帧（`F`，默认 1 秒）、黑场（`B`，默认 1 秒）、标记（`M` / 双击标尺）、适应、吸附、流畅、媒体区 / 属性区显隐、快捷键一览（`Ctrl+/`）与导出（`Ctrl+E`）；`Q` / `W` 波纹修剪播放头之前 / 之后，悬停切口处合并相邻同源片段，`Space` 播放 / 暂停、`←` / `→` 逐帧、`Shift+←` / `→` 5 帧、`Home` / `End` 首尾、`Ctrl+Z` / `Ctrl+Y`（`Ctrl+Shift+Z`）撤销 / 重做、`Esc` 关闭浮层。编辑结果保存于工程包内独立的 `edit_timeline.json`（`Ctrl+S` 或关闭编辑器时自动保存，`project.json` 字节不变；v0.6 / v0.7 工程打开时为单个派生片段，首次保存后成为独立时间线）。**导出面板**（`Ctrl+E`）：整个时间线或所选连续片段范围（`Alt+X`）、原始分辨率 / 1080p / 1440p / 4K、30 / 60 fps、H.264 / HEVC、紧凑 / 高 / 母版，导出前实时显示分辨率 / 帧率 / 编码 / 质量 / 时长 / 视频与音频码率 / 预计文件大小（HEVC 可明显减小体积或硬件 HEVC 不可用时给出提示）；后台导出显示真实百分比，可「继续后台」或「取消导出」（清理本次临时文件，不破坏既有目标），完成后可「打开」/「定位文件」；导出默认使用 Media Foundation 编码与 v0.7 共享 GPU 帧合成器逐帧渲染（单片段恒等条件走 v0.7 工程导出快速路径）。媒体区 / 属性区显隐与宽度、时间线高度、缩放、吸附与流畅预览开关持久化到 `config.json` 的 `editor` 块
  - **运镜编辑（v0.9.0，三栏时间线编辑器扩展）**：时间线在主轨道下方新增「缩放」「3D」两条运镜轨道——点击或拖拽轨道空白处新建片段（拖拽定义时机，落点被同类片段占用时顺延到空位），拖动片段边缘调整起止（与同类片段重叠被拒绝），自动生成的片段带「自动」徽标，`D` / `Delete` 删除所选运镜片段；属性区「运镜」卡片的「自动缩放（按录制的点击）」在后台按 `events/mouse.jsonl` 的左键点击一键生成缩放片段（替换既有自动片段，手动片段不受影响），「清除自动」移除全部自动片段。选中缩放片段时属性区提供缩放倍数（1×–6×）、起点 / 终点、保持 / 慢推（慢推末倍率）、焦点 X / Y、缓动（线性 / 二次 / 三次 / 五次 / 弹簧（阻尼）/ 贝塞尔 X1 Y1 X2 Y2）、入场 / 出场过渡、「自动」标记开关与复制 / 粘贴 / 粘贴属性 / 删除按钮；选中 3D 片段时提供关键帧列表（「+帧」在播放头位置添加、「−帧」移除所选帧，至少保留一帧）、俯仰 / 偏航 / 滚转 / 透视 / 偏移 X / Y 滑块与「缓动至下一帧」。未选中片段时属性区显示「全局运镜」（鼠标跟随视差开关与强度（推荐 6°–8°）、暗角、多子帧运动模糊子帧数 / 快门、景深（硬件 GPU；软件渲染自动降级关闭）、边缘内缩，并显示当前硬件 / 软件渲染质量提示）与「开场」（预设 聚拢 / 侧滑 / 轻 3D / 关闭，屏幕 / 摄像头 / 海报元素，时长与交错）。监视器下方的**焦点板**显示预览最近一帧与焦点锚点：拖动锚点调整焦点（虚线框为含边缘安全内缩的可达范围，不露黑边，与画布几何一致），当前帧带 3D / 开场姿态时改显示姿态标注。`Ctrl+C` 复制所选运镜片段，`Ctrl+V` 把完整片段粘贴到所选同类片段之后（否则到播放头，被占用时顺延到空位），`Ctrl+Shift+V` 仅把剪贴板中的属性（缩放 / 焦点 / 缓动或关键帧姿态）应用到所选片段并保留其时机；这三个组合键只作用于运镜片段（v0.8 编辑器未占用，既有快捷键全部不变），已列入 `Ctrl+/` 快捷键一览。滑块、锚点与边缘拖拽等连续调节以实时编辑立即反映到预览，停止操作 700 ms 后记为一条历史记录；自动缩放生成、粘贴、属性 / 时机 / 关键帧 / 全局设置 / 开场等全部运镜编辑均可 `Ctrl+Z` / `Ctrl+Y` 撤销重做，并随 `Ctrl+S` 或关闭编辑器保存为 `edit_timeline.json`（v0.10.0 起为 schema 3）；预览与导出均渲染运镜（3D 可叠加在自动缩放之上）
  - **视觉场景与画布编排（v0.10.0，三栏时间线编辑器扩展）**：工具栏与监视器底栏新增「裁切」「摄像头框」「摄像头段」「场景」入口；监视器内置严格按面板 `RectangleGeometry` 裁剪的无损裁切叠加层（九宫格辅助线 + 8 向手柄拖拽，支持整段源与当前片段切换，流畅/原画预览下画布归一化坐标一致）与摄像头画布拖拽缩放叠加层；时间线新增第 3 条「摄像头」轨道（点击/拖拽创建与修剪 `CameraMotionClip` 全屏↔画中画姿态过渡段，`D` / `Delete` 删除，与撤销重做和波纹剪辑联动）；右侧属性区新增「画布与视觉场景 (v0.10)」分组（画布比例/自定义宽高与裁切复位、14 项背景模式与 Windows 系统壁纸只读列表、卡片内边距/缩放/圆角/描边/阴影/背景模糊、7 种中性矢量样机外框与标题/网址栏/随 3D 透视开关、摄像头 6 种形状/连续圆角/蒙版缩放/自动缩小避让/`±10 s` 多锚点音画同步/HLSL 轻量美颜、个人场景预设保存/列举/套用全片或选中段/设为新录制默认/删除与切点过渡时长/缓动）；连续滑块与叠加层拖拽均按 700 ms 防抖合并为单条撤销记录；导出面板在 H.264 因高分屏 + 内边距触发 4096 px 自动等比收敛时展示清晰提示（标注原画布尺寸与收敛后偶数尺寸，并说明切换 HEVC 可保留原生超高分辨率）
  - **隐私遮罩与视觉图层编辑（v0.12.0，三栏时间线编辑器扩展）**：时间线在「摄像头」轨道下方、v0.11 音频轨道行之上按需新增**隐私**（模糊 + 聚光共用层空间）与**视觉**（B-Roll + 贴纸共用层空间）两组动态图层轨道——每个家族按实际占用的最高层显示 1–4 行（无片段且未固定时为 0 行，v0.8–v0.10 布局不变），点击 / 拖拽空白处新建（隐私轨默认新建模糊遮罩，视觉轨默认新建 B-Roll 画中画），新建片段自动落入该家族的空闲层，拖动片段移动时机、拖动边缘调整起止，`D` / `Delete` 删除所选视觉图层；属性区新增「视觉图层 (v0.12)」分组：「新建模糊遮罩 / 新建聚光 / 添加 B-Roll 视频（从媒体区任一视频源）/ 添加贴纸图片…（文件对话框选择 PNG / JPG / WebP / GIF，自动复制进工程包 `stickers/`）」、「一键整理图层」（按开始时间贪心重排各家族层序）、「固定显示图层轨道」与「B-Roll / 贴纸显示在摄像头画面之上」开关；选中片段时显示所属家族 / ID、起止时机 / 时长 / 淡入淡出、X / Y / 宽 / 高（模糊与聚光为源归一化坐标、叠加与贴纸为画布坐标）、层台「上移 / 下移」、家族专属属性（模糊：圆角 / 模糊强度；聚光：圆角 / 暗化 / 边缘柔化；B-Roll：视频源 / 蒙版形状 / 不透明度 / 音量 / 变速 / 源入点 / 随运镜；贴纸：不透明度 / 旋转 / 圆角 / 描边与颜色 / 投影 / 毛玻璃背景 / 隐藏下层 / 入场与出场动画及「记住上次选择」）、「随运镜」切换（在源坐标与画布坐标之间换算）与「删除图层」；监视器中选中片段显示带标签的图层框与 8 向手柄，拖拽移动 / 缩放吸附画布中心与边缘（`Alt` 跳过吸附，含其他图层）；视觉图层选择与主轨片段 / 运镜片段 / 摄像头运镜 / v0.11 音频片段选择互斥；滑块、手柄拖拽与轨道拖动均按 700 ms 防抖合并为单条撤销记录，所有编辑可 `Ctrl+Z` / `Ctrl+Y` 撤销重做并随 `Ctrl+S` 保存为 `edit_timeline.json` schema 5 的 `visual` 块；预览（含流畅低分辨率）与导出均渲染视觉图层
  - **HTML 动效编辑（v0.14.0，三栏时间线编辑器扩展）**：时间线在 v0.12 隐私 / 视觉图层轨道下方按需新增「HTML 动效」叠加轨道行（最多 2 行，同一轨道允许时间重叠，渲染按 轨道 → 开始时间 → 时长 → ID 排序），主轨上的章节转场以独立的全宽片段显示，可像其他主轨片段一样选中与波纹修剪；属性区新增「HTML 动效 (v0.14)」分组——模板下拉 + 「添加叠加」/「插入章节转场」（转场插入到主轨后后续片段自动后移，删除转场自动闭合间隙，撤销 / 重做均正确重映射）、按模板**声明参数自动生成的表单**（文本 / 多行文本（`Ctrl+Enter` 提交，JSON 中以 `\n` 保存）/ 颜色 / 行列表，未知参数与非法颜色在写入前即被拒绝）、**逐元素编辑**（声明元素列表 + 显隐开关、监视器中点击选中文字 / 形状元素并拖拽移动、旋转与缩放手柄、颜色 / 字重、替换图片槽位（图片复制进工程包 `html-motion\` 目录）、`Delete` 隐藏）、内嵌**摄像头画中画槽位**开关与槽位矩形 / 圆角、程序化节拍 / 音效开关与增益、叠加不透明度 / 淡入淡出 / 轨道 / 标签；所有编辑以 `MotionElementEdit` 保存在片段上（模板目录只读，同模板的其他片段互不影响），滑块 / 手柄 / 轨道拖动按既有防抖合并为单条撤销记录，`Ctrl+Z` / `Ctrl+Y` 撤销重做，`Ctrl+S` 保存为 `edit_timeline.json` schema 7 的 `htmlMotion` 块；预览与导出统一经由 `HtmlMotionEngine::RenderFrame` 逐帧取图后由 `SharedFrameCompositor::CompositeSceneFrame` 合成（预览 `editorMode=true` 显示元素框 / 槽位占位，导出 `false`）；工具栏新增「缓存」开关（空闲预渲染 + 导出复用开 / 关，记忆为配置 `editorPrerenderCacheEnabled`，默认开）；设置页新增「编辑器空闲预渲染缓存 (v0.14)」卡片显示条目数 / 总大小 / 配额并提供「一键清理」；状态栏在后台预渲染进行中显示「空闲预渲染」、其后显示「预渲染 c/p」；WebView2 运行时缺失时编辑器照常工作，动效层不绘制并在日志中提示官方指引
  - **音频混音编辑（v0.11.0，三栏时间线编辑器扩展）**：时间线在运镜轨道与 v0.12 隐私 / 视觉图层轨道下方新增「音乐 / 音效」与「旁白」两条音频轨道行（按片段类型分行显示，同类的逻辑轨 0–7 作为子行堆叠，最多显示 3 个子行；点击片段选中、`Ctrl+点击` 切换选中、点击空白处取消选中、`Alt+点击` 在点击处分割，`D` / `Delete` 删除所选（删除键按 运镜 → 摄像头运镜 → 视觉图层 → 音频片段 → 主轨片段 的优先级作用于当前选中的对象），锁定的片段不可分割 / 删除（删除按钮与 CLI `--audio-clip-remove` 均拒绝，静音仍允许）且不参与涟漪重映射，波纹编辑后若未锁定片段与同轨锁定片段重叠则自动顺延到空轨（8 轨全满时按校验拒绝）；片段随主轨的波纹删除 / 修剪 / 合并自动重映射，起点 / 轨道 / 类型 / 倍速等在属性区片段卡中修改）；工具栏新增「音频」按钮（打开属性区并定位到「音频混音」分组）与「旁白」按钮；右侧属性区「音频混音 (v0.11)」分组：「系统声 / 麦克风」卡（分轨增益 −60..12 dB 与静音、麦克风降噪 `关闭 / 轻度 / 标准 / 强烈`）、「人声闪避」卡（开关、攻击 / 释放 / 压低量 / 阈值）、「全片响度标准化（LUFS）」卡（开关与目标响度 −30..−6 LUFS，显示实测综合响度 / 峰值与增益，编辑停止后自动在后台分析并缓存、不阻塞编辑，命中缓存即时显示）、「峰值软限幅」卡（开关与上限）、「程序化操作音效」卡（总开关，打字 / 鼠标点击 / 缩放呼啸分类开关，4 / 3 / 2 种音色下拉，各类音量 −60..6 dB、统一音高 0.5–2.0、打字最小间隔 0–1000 ms，三类「试听」按钮经预览设备播放当前音色）；「导入音频…」把本地音乐 / 音效文件复制进工程包并放置到播放头（随后可更改类型）；选中音频片段时显示片段卡（类型 / 轨道 / 标签（回车应用）、增益 −60..12 dB、淡入 / 淡出秒数、0.5×–2× 倍速、静音、锁定、在播放头分割、删除）与轨道波形缩略；「整理轨道」一键把全部音频片段重新排到最低可用轨并压缩空轨；「录制旁白」在播放头处用麦克风实时录制（录制期间原片静音播放、显示实时波形与峰值 / 麦克风电平，`Space` 落轨为 `voiceover` 片段并选中，`Esc` 放弃，WAV 写入工程包 `audio/`；落轨时自动裁去开头静音——以首个有声块前 80 ms 为片段起点，全片峰值低于 0.02 的录音视为人声未出现、不裁剪）；「导出纯音频 .m4a」以与预览 / MP4 导出相同的混音管线导出 AAC 48 kHz 立体声（后台进度，完成后状态栏显示文件名 / 码率 / 实测响度 / 增益 / 时长，取消会清理未完成文件，失败时弹窗说明）；监视器播放经 `TimelineAudioSession` 走同一 `AudioMixEngine`（无音频设备时明确提示「音频预览不可用」而不影响编辑）；全部音频编辑均可撤销 / 重做并随 `Ctrl+S` 保存为 `edit_timeline.json` 的 `audio` 块（v0.11.0 为 schema 4，v0.12.0 起随 schema 5 保存）；MP4 导出音频同样经该混音链渲染
  - 录制完成预览与剪辑视图（内置本地视频播放预览、元数据概览、**轻量剪辑与标记导出**——支持预览位置与滑块 0.1 秒精度设置入点/出点、加载 `.markers.json` 标记点击跳转与快捷设点、后台导出进度条与随时取消、打开视频、**复制完整视频到导出目录**与打开导出文件夹、定位所在文件夹、开始新录制、二次确认移至回收站；同时支持从录制库直接打开已有视频与 `.mortalsc` 工程进行预览与剪辑）
  - 系统托盘图标与动态菜单、关闭最小化至托盘与单实例唤醒；响应 `WM_QUERYENDSESSION` / `WM_ENDSESSION` 优雅退出（若正在录制则同步停止并封口保存 MP4）
  - 偏好设置面板：独立配置录制保存目录与导出目录、默认画质（含大师档）、**极简模式（仅直出单个 MP4，不创建工程）与默认关闭的“记录快捷键与打字提示”开关（附显著隐私提示卡片）**、防干扰桌面（隐藏桌面图标 / 自动隐藏任务栏）、备忘记事与提词器（字体、透明度、显示行数、滚动速度、语音跟随）、全局快捷键重映射/重置与冲突提示、快捷打开配置/日志文件夹、改动即时写入 `%USERPROFILE%\.mortalsc\config.json`
- **自包含分发与 Windows 安装程序（v0.7.0 / v0.8.0 / v0.9.0 / v0.10.0 / v0.11.0 / v0.12.0 / v0.13.0 / v0.14.0）**：
  - 发布打包流程一键构建 Release、收集 Windows App SDK 1.8 与 Microsoft Visual C++ CRT 运行库并校验依赖完整度，调用 Inno Setup 6 生成 `dist/MortalSC-Setup-0.14.0.exe`（本地打包脚本不随仓库分发；Inno Setup 商业分发许可与代码签名状态见「第三方依赖与发布合规」）
  - 支持标准安装向导（默认 `Program Files\MortalSC`，可选目录、开始菜单与可选桌面快捷方式）、升级前仅匹配当前安装目录下的 `MortalSC.exe` 进程并先尝试优雅关闭（等待其保存并封口当前录制，超时后经用户确认才按精确 PID 强制结束，不误杀其他路径的同名进程）、静默安装仅尝试优雅关闭且失败即安全中止、卸载不删除 `%USERPROFILE%\.mortalsc` 用户配置
- **命令行工具与自动化校验**：
  - `mortalsc-cli.exe`（无界面录制、摄像头画中画与 `--mode camera` 纯摄像头口播录制、摄像头档位 `--camera-tier` 与 `--compact-hevc` 紧凑码率、每分钟空间估算输出、`--quality master`、`--bitrate <1-200>`（省略使用默认码率，拒绝 0/越界）、`--audio-app-pid <pid>`（隐含 `--audio-source app`，与 `--audio-source system` 或 `--system-audio 0` 冲突时明确拒绝）、`--audio-source <system|app>`（`app` 必须指定 PID）、`--mic-gain <0..4>`（对应 0–400%）等录制参数；单应用音频回退时输出 `Source=system (fallback from selectedApp)`、`FallbackReason` 与警告；设备/编码器探测、使用 `IMFSourceReader` 的原生 MP4 校验与媒体探测、原生 WIC 抽帧 PNG、以及 `--clip` 片段裁剪导出；启动前校验输出路径防覆盖、极短时长与参数冲突）
  - **CLI v0.6 / v0.7 工程、合成预览与恢复命令（兼容原有单 MP4 行为）**：`--project`（输出 `.mortalsc` 工程包，未指定时保持原有单 MP4 行为）、`--minimal-mode`（仅单个 MP4，覆盖 `--project`）、`--record-keys [0|1]`（默认 0 关闭）、`--record-mouse [0|1]`（默认 1）、`--export-project <工程.mortalsc> <输出.mp4>`、`--preview-frame <工程.mortalsc> <输出.png> [--at-sec <秒>]`（使用与导出完全相同的 `SharedFrameCompositor` 渲染预览帧 PNG）、`--project-info <工程.mortalsc>`、`--recover-list [--recovery-dir <dir>]`、`--recover-session <sessionId>`、`--recover-all`；支持向 `--export-project` 与 `--preview-frame` 传入 v0.7 后期覆盖参数：`--cursor-render <0|1>`、`--cursor-shape <auto|hidden|arrow|hand|ibeam|cross|grab|forbidden|touch>`、`--cursor-scale <0.25-6.0>`、`--cursor-smooth <raw|fast|moderate|smooth>`、`--cursor-idle-hide <0|1>`、`--cursor-idle-timeout <0.2-8.0>`、`--cursor-tilt <0|1>`、`--cursor-bounce <0|1>`、`--click-effect <none|ripple|glow|double-ring|flash>`、`--click-color <#RRGGBB|#RRGGBBAA>`（PowerShell 中请加引号如 `"#3B82F6"`）、`--click-opacity <0.0-1.0>`、`--click-size <12-160>`、`--key-hints <0|1>`、`--key-hint-size <12-40>`、`--key-hint-opacity <0.1-1.0>`、`--key-hint-pos <bottom-center|bottom-left|bottom-right|top-center>`、`--force-cursor-on-baked <0|1>`
  - **CLI v0.8 时间线编辑 / 导出与媒体分析命令**：`--timeline-info <工程.mortalsc>`（逐片段列表与 `TIMELINE_INFO clips= sources= markers= durationSec= derivedFromProject= editTimelineFile= valid= missingFiles=` 机器行，退出码 0 = 可加载且结构有效、媒体齐全，1 = 工程包或 `edit_timeline.json` 无法读取，2 = 已加载但结构无效（`valid=0`）或媒体缺失（`missingFiles>0`）；`--project-info` 亦追加该行但仅作信息提示、不改变其退出码）、`--timeline-split <工程> --clip-id <id> --at-sec <秒>`、`--timeline-trim <工程> --clip-id <id> --side before|after --at-sec <秒>`、`--timeline-delete <工程> (--clip-id <id> | --range [<起>]-[<止>])`（`--range` 任一端可省略：`1-` 删除 1 s 至末尾、`-0.5` 删除开头至 0.5 s，`TIMELINE_EDIT` 行输出 `deletedRange=`）、`--timeline-merge <工程> [--clip-id <id>]`（省略 id 合并全部可合并的相邻同源片段）、`--timeline-speed <工程> --clip-id <id> --speed <1-100>`、`--timeline-freeze <工程> --clip-id <id> --at-sec <秒> --duration <秒>`、`--timeline-black <工程> --at-sec <秒> --duration <秒>`、`--timeline-import <工程> --media <mp4|工程.mortalsc> [--import-mode copy|reference] [--at-sec <秒>]`、`--timeline-relink <工程> --source-id <id> --media <路径>`，所有编辑命令支持 `--dry-run`（只校验并输出 `TIMELINE_EDIT op= ok=1 saved=0`，不落盘），时间参数支持秒 / `mm:ss` / `hh:mm:ss`；`--timeline-export <工程> <输出.mp4>` 配合 `--export-range <起>-<止>`、`--export-resolution original|1080p|1440p|4k`、`--export-fps 30|60`、`--export-codec h264|hevc`、`--export-quality compact|high|master`、`--export-bitrate <1-200>`、`--export-audio 0|1`、`--export-camera 0|1` 与 `--estimate-only`（输出 `TIMELINE_ESTIMATE` / `TIMELINE_EXPORT success=1 path= size= durationSec= width= height= fps= codec= quality= videoBitrateMbps= videoFrames= audioFrames= fastPath= composited= motion= motionFrames= supersample= maxSubframes= poster=` 机器行）；媒体分析：`--waveform <媒体> (--waveform-out <png> | --waveform-csv <csv>)`（`--waveform-width` / `--waveform-height` / `--waveform-bins`，输出 `WAVEFORM success=1 … bins= durationSec= sampleRate= channels= fromCache= cacheDir=`，CSV 列为 `index,timeSec,min,max,rms`）与 `--thumbnails <媒体> --thumbnails-out <目录>`（`--thumbnails-width` 默认 160、`--thumbnails-count` 默认 20，逐张写出 `thumb_NNN.png`，输出 `THUMBNAILS success=1 … count= width= height= durationSec= fromCache= cacheDir= outDir=`）；波形与缩略图按「路径 + 大小 + 修改时间 + 参数」键缓存于 `%USERPROFILE%\.mortalsc\cache`，二次分析命中 `fromCache=1`。参数缺失或越界均以退出码 1 与明确错误信息拒绝
  - **CLI v0.9 相机运镜命令**（与 v0.8 编辑命令一样只读写 `edit_timeline.json`，`--dry-run` 同样适用；参数缺失 / 越界 / 冲突均以退出码 1 与明确错误信息拒绝；取值解析大小写不敏感并接受别名）：`--timeline-auto-zoom <工程.mortalsc>` 按录制的主屏左键点击生成自动缩放片段并替换既有自动片段（手动片段保留；选项 `--auto-zoom-zoom <1-6>`（默认 2.5）、`--auto-zoom-gap <ms>`（聚类间隔，默认 800）、`--auto-zoom-deadzone <px>`（死区，默认 48）、`--auto-zoom-hold <ms>`（末次点击后保持，默认 1200）、`--auto-zoom-easing <linear|quad|cubic|quint|spring|bezier>`（默认 spring）、`--auto-zoom-hold-mode <hold|slowpush>`（默认 hold）；`--auto-zoom-clear` 改为移除全部自动片段）；`--timeline-motion <工程.mortalsc>` 每次调用执行一个操作——`--motion-add-zoom`（在 `--at-sec`（默认 0）添加时长 `--duration`（默认 2 s）的手动缩放片段）、`--motion-add-3d`（在 `--at-sec` 添加由平面过渡到姿态的 3D 透视片段）、`--motion-remove <id>`、`--motion-copy <zoom|3d>:<id>` 配合 `--motion-paste-at <秒>`（完整粘贴）或 `--motion-paste-attrs <zoom|3d>:<id>`（仅把属性粘贴到目标片段）、`--motion-settings`（应用命令行给出的全局效果选项，至少需一项）；片段选项 `--motion-zoom <1-6 | 0.5-4>`（缩放片段 / 3D 片段）、`--motion-focus <x,y>`（源归一化 0..1，默认 0.5,0.5）、`--motion-easing`、`--motion-hold-mode`、`--motion-push-zoom <1-1.5>`（默认 1.12）、`--motion-pitch / --motion-yaw / --motion-roll <deg>`（−45..45）、`--motion-perspective <0-1>`（默认 0.5）、`--motion-offset <x,y>`（−1..1）；全局选项 `--motion-parallax <0|1>`、`--motion-parallax-strength <deg>`（0–15，默认 6）、`--motion-vignette <0|1>`、`--motion-vignette-strength <0-1>`（默认 0.35）、`--motion-blur <0|1>`、`--motion-blur-subframes <2-8>`（默认 4，受 GPU 档位限制）、`--motion-blur-shutter <0-1>`（默认 0.5）、`--motion-dof <0|1>`（仅硬件 GPU 渲染时生效）、`--motion-dof-strength <0-1>`（默认 0.5）、`--motion-edge-inset <0-0.25>`（默认 0.02）；`--timeline-opening <工程.mortalsc>`：`--opening-preset <none|gather|slide|light3d>`、`--opening-duration <秒>`（0–10，0 = 无开场）、`--opening-stagger <秒>`（0–10，默认保持）、`--opening-screen / --opening-camera / --opening-poster <0|1>`；成功时输出 `TIMELINE_AUTO_ZOOM` / `TIMELINE_MOTION` / `TIMELINE_OPENING` 机器行（`ok=1 saved=<0|1> …`，`--dry-run` 为 `saved=0`）；`--timeline-info` 的 `TIMELINE_INFO` 行在原有字段之后追加 `motionZooms= motionAuto= motion3d= opening= motionActive=`；`--timeline-export` 新增 `--export-motion <0|1>`（默认 1 渲染运镜，0 导出 v0.8 平面画面）
  - **CLI v0.10 视觉场景与个人预设命令**（只读写 `edit_timeline.json` schema 3；所有未知前缀子参数、孤立参数、越界值或空操作命令均以退出码 1 立即拒绝，绝不静默吞参或触发默认录屏）：`--timeline-canvas <工程.mortalsc>` 支持画布（`--canvas-aspect adaptive|16:9|9:16|4:3|3:4|1:1|2.39:1|1:2.39|custom`、`--canvas-size <WxH>`、`--canvas-ratio <W:H>`）、无损裁切（`--crop-rect <l,t,w,h>`、`--clip-id <id>`、`--crop-clear`）、背景与卡片（`--bg-enable <0|1>`、`--bg-kind solid|gradient|pattern|dynamic|image|video|windows_wallpaper`、`--bg-color <#RRGGBB|#RRGGBBAA>`、`--bg-pattern light_grid|dark_grid|light_dots|dark_dots|isometric_grid`、`--bg-pattern-density`、`--bg-pattern-opacity`、`--bg-dynamic flowing_grid|flowing_dots|fluid_gradient`、`--bg-dynamic-speed`、`--bg-media <路径>`、`--bg-fit cover|contain|stretch|tile|center`、`--bg-loop <0|1>`、`--bg-windows-wallpaper <路径>`、`--card-padding`、`--card-scale`、`--card-offset <x,y>`、`--card-radius`、`--card-border`、`--card-border-color`、`--card-shadow`、`--card-blur`）、矢量样机外框（`--mockup-preset none|desktop_window_light|desktop_window_dark|browser_light|browser_dark|phone_auto|tablet_auto`、`--mockup-title <文字>`、`--mockup-url <文字>`、`--mockup-follow-3d <0|1>`、`--mockup-orientation auto|portrait|landscape`）、摄像头后期/美颜/同步与运动轨（`--camera-post-enable <0|1>`、`--camera-post-shape rounded_square|landscape|portrait|original|circle|fullscreen`、`--camera-post-radius`、`--camera-post-pos <x,y>`、`--camera-post-size`、`--camera-post-opacity`、`--camera-post-mirror <0|1>`、`--camera-post-zoom`、`--camera-post-pan <x,y>`、`--camera-post-avoid <0|1>`、`--camera-post-avoid-scale`、`--camera-post-sync <t:offset>`、`--camera-post-sync-clear`、`--camera-beauty <0|1>`、`--camera-beauty-smooth`、`--camera-beauty-brighten`、`--camera-motion-add`、`--camera-motion-in`、`--camera-motion-out`、`--camera-motion-remove <id>`）以及切点过渡（`--cut-transition <0-5>`、`--cut-easing linear|smoothstep|cubic_in_out|quintic_in_out`）和 `--dry-run`；个人场景预设管理：`--scene-preset-list`、`--scene-preset-save <工程> --scene-preset-id <id> [--scene-preset-name <名>] [--scene-preset-default 0|1]`、`--scene-preset-apply <工程> --scene-preset-id <id> [--clip-id <id>] [--dry-run]`、`--scene-preset-delete <id>`（均支持 `--scene-preset-dir <目录>` 隔离目录）；`--timeline-export` 估算与导出输出追加 `scene=<0|1> clampedForCodec=<0|1>`。
  - **CLI v0.11 音频混音、纯音频导出与音效合成命令**（只读写 `edit_timeline.json` 的 `audio` 块并升级为当前 schema（v0.11.0 为 schema 4，v0.12.0 为 5，v0.13.0 为 6，v0.14.0 起为 7）；`--dry-run` 同样适用；所有未知子参数、孤立参数、越界值、未知片段 id 或空操作命令均以退出码 1 与明确错误信息拒绝，绝不静默吞参）：`--timeline-audio <工程.mortalsc>` 应用混音设置——系统 / 麦克风总线（`--audio-system-gain <db>` / `--audio-system-mute <0|1>` / `--audio-mic-gain <db>` / `--audio-mic-mute <0|1>`，增益 −60..12 dB；`--audio-mic-denoise <off|light|standard|strong>`）、人声闪避（`--audio-duck <0|1>`、`--audio-duck-attack <ms>` 1–500 默认 20、`--audio-duck-release <ms>` 10–5000 默认 300、`--audio-duck-depth <db>` 0–24 默认 12、`--audio-duck-threshold <db>` −80..0 默认 −40）、响度（`--audio-loudness <0|1>`、`--audio-loudness-target <lufs>` −30..−6 默认 −16）、限幅（`--audio-limiter <0|1>`、`--audio-limiter-ceiling <db>` −24..0 默认 −1）与程序化音效（`--audio-synth <0|1>`、`--audio-synth-typing / -click / -whoosh <0|1>`、`--audio-synth-typing-sound <mechanical|membrane|soft|typewriter>`、`--audio-synth-click-sound <crisp|soft|deep>`、`--audio-synth-whoosh-sound <airy|cinematic>`、`--audio-synth-typing-gain / -click-gain / -whoosh-gain <db>` −60..6、`--audio-synth-pitch <0.5-2.0>`、`--audio-synth-gap <ms>` 0–1000 默认 60）；`--timeline-audio-import <工程> --media <音频文件> [--import-mode copy|reference] [--at-sec <秒>] [--duration <秒>] [--audio-kind music|sfx|voiceover] [--audio-lane <0-7>]`（默认复制进工程包 `media/`，引用模式记录绝对路径）；`--timeline-audio-clip <工程> --clip-id <id>` 配合 `--audio-clip-gain <db>`、`--audio-clip-fade-in <秒>`、`--audio-clip-fade-out <秒>`、`--audio-clip-speed <0.5-2.0>`（保留源范围，片段随之变短 / 变长）、`--audio-clip-mute <0|1>`、`--audio-clip-lock <0|1>`、`--audio-clip-kind <kind>`、`--audio-clip-start <秒>`、`--audio-clip-lane <0-7>` 或 `--audio-clip-remove`（同一次调用可组合多个 `--audio-clip-*` 选项，按 解锁 → 增益 → 倍速 → 淡入淡出（按倍速后的时长校验，未给出的淡入淡出沿用缩放后的值）→ 静音 → 类型 → 起点 / 轨道（同时给出时为一次原子移动，只校验目标位置）→ 加锁 的顺序依次应用，任一步失败整体不写盘并退出码 1；`--audio-clip-remove` 与其他选项互斥；已锁定片段拒绝包括移除在内的一切编辑（静音除外）；移除后不再被引用的来源一并清理）；`--timeline-audio-compact <工程>`（全部音频片段重排到最低可用轨并压缩空轨）；成功时输出 `TIMELINE_AUDIO op=<settings|import|clip|compact> ok=1 saved=<0|1> file= schema=7 …` 机器行（`--dry-run` 为 `saved=0 (dry run)`），并刷新 `TIMELINE_INFO` 列表（在 `motionActive=` 之后追加 `audioClips= audioSources= audioActive= synth=`，随后为 v0.12 的 `visual*=`、v0.13 的 `subtitle*=` 与 v0.14 的 `htmlOverlays= motionClips= htmlActive=` 字段）；`--timeline-audio-loudness <工程>` 对整片做一次顺序分析（EBU R128 综合 / 瞬时 / 短期响度、采样峰值、静态增益；瞬时 / 短期最大值只取完整的 400 ms / 3 s 窗口，不计片头不足整窗的残窗），数值结果缓存至 `%USERPROFILE%\.mortalsc\cache\loudness`（遵循 `MORTALSC_PROFILE_ROOT`；闪避包络每次由侧链即时分析、不落盘），输出 `TIMELINE_AUDIO_ANALYSIS success=1 totalFrames= durationSec= integratedLufs= momentaryMaxLufs= shortTermMaxLufs= samplePeakDbfs= gainDb= targetLufs= loudnessApplied= fromCache= duckingApplied= duckBlocks= duckMinGain= cacheDir=`（二次运行 `fromCache=1`；`duckMinGain` 为闪避包络最深处对应的线性增益 `10^(−深度/20)`，关闭闪避或没有任何块被衰减时为 `1.00`），并输出 `Loudness:` / `Gain:` / `Ducking:`（含 `minGain=`）/ `Cache:` 四行可读摘要；`--export-audio-m4a <工程> [<输出.m4a>] [--export-range <起>-<止>]` 经与 MP4 导出完全相同的混音链导出纯音频 AAC-LC 48 kHz 立体声（输出路径省略时写为工程包同目录的 `<工程名>.m4a`，`EXPORT_M4A success=1 path= size= durationSec= audioFrames= audioKbps= …`，`--export-range` 越界或失败退出码 1）；`--sound-synth-render <输出.wav> --synth-kind <typing|click|whoosh> [--synth-variant <n>] [--synth-pitch <0.5-2.0>]` 把单个程序化音色渲染为 48 kHz 立体声 16-bit WAV（`SYNTH_RENDER success=1 file= kind= variant= variantName= pitch=`）；`--verify` 新增对 `.m4a` 的纯音频校验（`Audio Only: YES`，无视频流时要求音频帧可解码且为 48 kHz 立体声）
  - **CLI v0.12 隐私遮罩与视觉图层命令**（只读写 `edit_timeline.json` 当前 schema 的 `visual` 块；与 v0.10 命令同样要求每次调用恰好一个操作，所有未知前缀子参数、孤立参数、越界值、对当前操作不适用的属性或空操作均以退出码 1 立即拒绝）：`--timeline-visual <工程.mortalsc>` 配合 `--visual-blur-add`（在 `--at-sec`（默认 0）新建时长 `--duration`（默认 2 s，最长 12 h）的模糊遮罩）、`--visual-spotlight-add`（新建聚光）、`--visual-overlay-add --source-id <源ID>`（把媒体区已有视频源添加为 B-Roll 画中画，源不存在即拒绝）、`--visual-sticker-add --visual-image <路径>`（PNG / JPG / WebP / GIF 首帧，自动复制进工程包 `stickers/` 并以包内相对路径引用）、`--visual-update <id>`（至少一项属性或 `--at-sec` / `--duration`）、`--visual-remove <id>`、`--visual-organize`（一键整理图层，输出 `changed=`）、`--visual-above-camera <0|1>`（B-Roll / 贴纸显示在摄像头画面之上）；属性选项 `--visual-rect <l,t,w,h>`（模糊 / 聚光为源归一化 0..1，叠加 / 贴纸默认为画布归一化）、`--visual-track <0-3>`、`--visual-radius <0-1>`（0.5 = 椭圆 / 圆形）、`--visual-blur <0-1>`、`--visual-dimming <0-1>`、`--visual-concentration <0-1>`、`--visual-opacity <0-1>`、`--visual-volume <0-1>`（仅影响该 B-Roll 自身音轨）、`--visual-speed <0.25-4>`、`--visual-source-in <秒>`、`--visual-mask rect|rounded|circle`、`--visual-follow-motion <0|1>`（随 Auto-Zoom / 3D 在源画面空间变换，矩形改按源归一化解释）、`--visual-rotation <-360..360>`、`--visual-stroke <0-64>`、`--visual-stroke-color <#RRGGBB|#RRGGBBAA>`、`--visual-shadow <0-1>`（投影强度）、`--visual-backdrop <0-1>`（毛玻璃背景模糊）、`--visual-hide-below <0|1>`（隐藏下层）、`--visual-enter / --visual-exit none|fade|pop|slide_up|slide_down|slide_left|slide_right|zoom_in|zoom_out|bounce|spin|flip`、`--visual-enter-dur / --visual-exit-dur <0-5>`、`--visual-fade-in / --visual-fade-out <0-5>`（默认 0.3 s）、`--visual-label <文字>` 与 `--dry-run`；成功输出 `TIMELINE_VISUAL ok=1 saved=<0|1> schema=7 op= blurs= spotlights= overlays= stickers= aboveCamera= id=… [source=]`（`--dry-run` 为 `saved=0`）；`--timeline-info` 的 `TIMELINE_INFO` 行在 v0.11 音频字段（`synth=`）之后追加 `visualBlur= visualSpotlight= visualOverlays= visualStickers= visualActive=`（随后为 v0.13 的 `subtitle*=` 与 v0.14 的 `html*=` 字段）；`--timeline-export` 估算与导出输出追加 `visual=<0|1>`（位于 `scene=` 之后、v0.11 `audio*=` 字段之前）
  - **CLI v0.14 HTML 动效与预渲染缓存命令**（v0.14 命令彼此独占且不得与任何其他命令（含 v0.13 字幕 / 气口 / 语音识别命令与 `--timeline-info`）混用；每次调用恰好一个操作；所有未知子参数、孤立参数、越界值、未知模板 / 元素 / 片段 id、非法颜色、对当前操作不适用的属性与空操作均以退出码 1 拒绝且不写文件，`--dry-run` 同样适用并输出 `saved=0`）：`--timeline-html-motion <工程.mortalsc>` 配合恰好一个操作——`--html-add --template <id>`（叠加图层，`--at-sec` 默认 0 / `--duration` 默认模板默认时长，`--html-track <0-1>` 默认最低空闲轨道）、`--html-transition <id> --at-sec <sec> --duration <sec>`（主轨全屏章节转场，后续片段按 `--duration` 波纹后移）、`--html-update <id>`、`--html-remove <id>`（删除转场闭合间隙）；可选 `--html-param <name> <value>`（可重复；`""` 恢复默认）、`--html-element <el>` + 该元素选项（`--html-hidden <0|1>` / `--html-offset <x,y>`（-2..2）/ `--html-scale <0.1-8>` / `--html-rotation <-360..360>` / `--html-color <#RRGGBB>` / `--html-weight <100-900>` / `--html-image <path>`（复制进工程包 `html-motion\`）；每次调用只针对一个元素）、`--html-camera-slot <0|1>` / `--html-slot-rect <l,t,w,h>` / `--html-slot-radius <0-1>`、`--html-audio <0|1>` / `--html-gain <0-2>`、`--html-opacity <0-1>` / `--html-fade-in <sec>` / `--html-fade-out <sec>`（0–5）、`--html-label <text>`；输出 `TIMELINE_HTML_MOTION ok=1 saved=<0|1> schema=7 op= overlays= transitions= id= template= params= edits= cameraSlot= audioMuted=`；`--html-template-list` 输出 4 行 `HTML_TEMPLATE id= name= defaultDurationSec= maxDurationSec= opaqueBackground= audio= imageSlot= cameraSlot= params= elements= manifestOk=` 与 `HTML_TEMPLATE_COUNT count=4 runtime= runtimeVersion=`；`--html-render <template> --out <png> [--at-sec <sec>] [--html-size <WxH>] [--html-param …]` 用 WebView2 渲染单帧 PNG（`HTML_RENDER success=1 …`；运行时缺失时 `success=0 reason=runtime-missing`、打印官方指引、退出码 3，不下载任何内容）；`--prerender-cache-stats` / `--prerender-cache-clear` / `--prerender-cache-run <工程> [--export-* 选项]`（输出 `PRERENDER_CACHE entries= totalBytes= total= tempBytes= stale= quotaBytes= onAc= idleMs=`、`PRERENDER_CACHE_CLEAR ok=1 removedBytes=`、`PRERENDER_RUN ok=1 planned= rendered= cached= failed= bytes=`；`-run` 立即渲染全部缺失分段，不要求交流电源 / 空闲）；`--timeline-export` 新增 `--use-prerender-cache`（默认关闭；分辨率 / 编码 / 画质 / 视觉输入均参与缓存键，仅改音频时条目仍有效；无损单片段快速路径优先），输出依次追加 `subtitles= subtitleFrames=`（v0.13）与 `html= htmlFrames= prerenderSegments= prerenderFrames=`；`--timeline-info` 追加 `htmlOverlays= motionClips= htmlActive=` 并列出叠加与转场片段
  - `mortal_v012_visual_tests.exe` v0.12 隐私遮罩与视觉图层独立单元测试（14 组 / 1561 项断言，0 失败；含 D3D11 WARP 确定性校验、D2D WIC 解码与容器时间戳 floor-rule 对齐，无需硬件编码器）：(a) 枚举与名称往返（4 个家族、11 种贴纸动画、3 种蒙版、`Parse*` 严格拒绝未知名）；(b) 不可变模型编辑——`Add*` / `Update*` / `Remove*` 唯一 ID 与 `blur-` / `spot-` / `ovl-` / `stk-` 前缀、同家族多片段自动分配最低空闲层、`RemapVisualTrackIntervals` 随分割 / 变速 / 冻结 / 波纹删除正确重映射区间与淡入淡出、`CopyStickerIntoPackage` 复制进 `stickers/`（包内已有文件原样引用、不同外部文件各自落入 `stickers/`、不存在 / 空路径 / 空工程目录报错且不产生文件）、`SourceTimeAt` 精确不累积；(c) 校验——轨道越界 / 隐私矩形超出源画面 / 零或超长时长 / 负起点 / 超出时间线末尾（减法判据，`start + duration` 不溢出）/ 空时间线上的视觉片段（所在时间线为空）/ 空或跨轨重复 ID / 越界属性（圆角 / 模糊强度 / 压暗 / 聚光度 / 淡入淡出 / 变速 / 音量 / 不透明度 / 蒙版圆角与形状 / 旋转 / 描边 / 阴影 / 背景模糊 / 非法动画枚举与动画时长）/ 不存在的叠加源 / 空或非包内相对贴纸路径 / NaN 或零面积区域 / 宽高超过画布 10 倍均拒绝，画布空间的叠加矩形允许超出画布，同层重叠允许；(d) JSON 持久化——当前 schema（7）`visual` 块往返逐字段相等、恒等视觉不写 `visual` 键、schema 1/2/3/4/5 文件加载后保留原数据（含 schema 4 的 `audio` 块与 schema 5 的 `visual` 块）并归一化为 7、高于 7 返回 `SchemaUnsupported`、非法 `visual` 字段拒绝；(e) 画布吸附——中心 / 边缘吸附阈值、`Alt` 跳过、与其他图层框吸附、钳制在画布内、`AssignLowestFreeTrack` 半开区间、`ComputeCanvasEdgeSnap` 只移动被拖拽的边（对边不动、宽高吸收吸附量、矩形中心不作为边候选、阈值 0 / NaN 关闭）；(f) `OrganizeVisualLayers` 一键整理按开始时间贪心重排且保留各家族内层序语义；(g) `EvaluateVisualFrame` 逐帧淡入淡出系数 / 层序 / 隐藏下层 / 跟随运镜标志；(h) 11 种贴纸入出场动画的位移 / 缩放 / 旋转 / 透明度曲线端点与单调性；(i) CPU 隐私蒙版——`PrivacyShapeMask` 圆角 / 椭圆 1 px 抗锯齿（圆角按短边一半取比例：0.3 → 6 px，与 0.5 椭圆变体连续）、`PrivacyCornerRadiusPx` / `LayerCornerRadiusPx` 半径助手、`BoxBlurBgra3Pass` 四通道可分离盒式模糊与朴素参考一致、半径 ≤ 0 不模糊、预乘不变量（RGB ≤ A）跨软边保持、`BuildBlurPatches` 跳过零淡入与空框、`BlurBackdropRegion` 毛玻璃背景模糊（内部平坦 / 均值保持 / 全不透明 / 输出矩形钳制 / 空矩形与过小半径拒绝）；(j) GPU 合成——隐私模糊仅作用于矩形内且保持平均亮度（是遮蔽不是涂抹）、半程淡入约半量变化、**缩放 + 3D 运镜下零偏移**（模糊补丁中心落在单应映射位置、远处像素不变即无漏边、变化像素包围盒贴合映射后的补丁矩形）、**无损裁切下聚光 / 模糊 / 随运镜贴纸按源画面映射**（裁切 0.25/0.5 下聚光中心与模糊质心落在映射位置、未映射位置被压暗；裁切 + 缩放 + 3D 下聚光中心跟随单应映射）、画布对齐贴纸在裁切 / 运镜下保持画布位置、聚光椭圆外暗化 / 中心不变 / 淡入比例、聚光 + 模糊叠放（均在光标之前、卡片之内）、叠加视频矩形 / 圆角 / 圆形蒙版与 0.5 不透明度混合、图层圆角 1.0 达到完整胶囊（角落裁掉、直边与顶点保留，贴纸同样）、缺失位图不绘制、摄像头画中画与叠加层默认 / `aboveCamera` 两种层序、贴纸 `hideLayersBelow` 隐藏卡片 / 下层叠加 /（摄像头之上时）摄像头、不随运镜的静态样机外框在隐藏下层时同步减淡（0.5 → 半强度、0 → 不绘制）、贴纸旋转 / 动画位移与缩放 / 描边、贴纸投影只压暗贴纸下方画布且远处不变、毛玻璃背景（画布回读 + CPU 盒式模糊）只在贴纸图层内生效 / 保持均值 / 弱模糊比全模糊保留更多结构、贴纸位图缓存按资产序号识别（同一地址的新图像不复用旧位图）、`followMotion` 叠加层随屏幕单应一起变换（与无视觉轨的纯运镜渲染质心一致）、仅含标志的空视觉轨渲染字节一致、两次渲染确定性相同；(k) 资产缓存——贴纸按字节上限 LRU 淘汰、叠加解码器按数量上限 LRU 淘汰与重开、多图层叠加视频内存上限压测（3 源轮询经 2 解码器上限缓存，验证淘汰计数 ≤ 上限且重取帧序号正确、复用解码器不复用旧帧——`source_video_reader` 串行修复回归）、**同一源两层同帧取帧各自持有独立像素**（新解码独占缓冲、同内容复用上次缓冲、淘汰与 `Clear()` 后已取出的帧 / 贴纸仍有效——共享所有权）、空工程目录读取贴纸拒绝；(l) 波纹剪辑重映射——波纹删除 / 插入黑场 / 变速时视觉片段区间与贴纸动画时长按比例重映射、恰好结束于插入点的片段不移动、输入不变、幂等；(m) 导出与预览一致——含视觉图层的工程强制走场景合成管线且 `IsTimelineExportFastPathEligible` 为假（实导 `fastPath=0`，绝不流拷贝绕过视觉层），导出前 `ValidateEditSourceFiles` 校验 B-Roll 源与贴纸文件存在（缺失文件在编码器启动前报错；纯音频导出改用 `EditSourceFileScope::AudioMix` 作用域——仍校验主轨与 B-Roll 视频源、跳过贴纸图片，因此贴纸 PNG 缺失时 MP4 导出拒绝且不写文件、`.m4a` 导出成功且无 `.partial.m4a` 残留），实导 MP4 抽帧校验（B-Roll 区域逐帧显示源灰码、贴纸区域为蓝色、屏幕区域保持原码、屏幕自身音轨不受 B-Roll 音量影响、B-Roll 880 Hz 音调按独立音量与 300 ms 淡入混入、音量 0 时静音），保存 / 重读字节稳定，预览会话与导出在同一时刻 RGB 一致、低分辨率 160×90 预览一致、确定性逐像素相同、无视觉图层时 `visualApplied=false`；(n) CLI——`--timeline-visual` 正向增删改 / 整理 / 摄像头之上开关与 `--dry-run` 不落盘，负向：缺少操作 / 多个或重复操作 / 非时机操作（整理 / 删除 / 摄像头之上）携带 `--at-sec` / `--duration` / 与 `--timeline-edit` / `--timeline-auto-zoom` / `--timeline-canvas` / `--timeline-audio*` / `--export-audio-m4a` 等包命令混用 / 与 `--timeline-info` / `--timeline-export` 混用（任一参数顺序均退出码 1，不产生导出文件）/ 未知子参数 / 孤立参数 / 越界值 / 不存在源 / 非法图片路径 / 非法 `id` 均退出码 1 且不写文件。
  - `mortal_v014_html_motion_tests.exe` v0.14 HTML 动效与预渲染缓存独立单元测试（14 组 / 2617 项断言，0 失败，WebView2 运行时可用时；无 WebView2 SDK / 运行时的构建走 `RuntimeMissing` 降级断言，CI 与本地无运行时下限门禁均为 2204 项）：(a) 模板目录（4 个模板、声明参数 / 元素、默认 / 最长时长、清单完整性、确定性 CSS/JS 守卫）；(b) `HtmlMotionClipData` 与 `MotionElementEdit` 序列化往返、模板完整性（编辑不修改目录、`IsDefault` 省略、同级片段互不影响）与 v0.11 响度缓存键（HTML 转场与叠加卡音效参数失效矩阵）；(c) 校验（未知参数 / 非法颜色 / 超出行数 / 未知元素 / 越界变换 / 未知模板 / 超模板时长上限一律拒绝）；(d) `EvaluateHtmlMotionFrame`（时机、轨道排序、不透明度与淡入淡出、转场片段、槽位几何）；(e) JSON 持久化（schema 7 `htmlMotion` 块、schema 1–6 归一化、恒等省略、高于 7 拒绝、非法或负整数时机拒绝、旧工程字节稳定）；(f) 转场时间重映射（插入 / 删除 / 波纹平移、撤销重做一致、叠加片段同步平移）；(g) 撤销重做；(h) 图片复制进工程包；(i) 预渲染分段与缓存键矩阵（≥ 10 s / ≤ 30 s 分段、分辨率 / 帧率 / 编码 / 画质 / 视觉 / 运镜 / v0.13 字幕变化各自失效、仅音频变化保持命中）；(j) 缓存存储与复用（真实 Media Foundation 渲染 360 帧仅视频分段、复用导出 `prerenderSegments=1 prerenderFrames=360`、部分区间命中、含 v0.13 字幕工程命中预渲染不二次叠绘且变更失效、损坏条目回退实时渲染逐帧像素核验非黑帧、快速路径优先于复用、配置偏好 `editorPrerenderCacheEnabled` 往返）；(k) WebView2 引擎（同一 t 两次 seek 逐像素一致、不同 t 不同、布局元素框、PNG 输出、越界图片 canonical 路径拒绝、运行时缺失降级）；(l) 预览 / 导出一致性；(m) CLI 校验矩阵（独占性、转场拒绝叠加专属参数、超长前置校验不泄漏复制图片、未知 / 孤立 / 越界参数、`--dry-run` 无副作用、`--html-render` 运行时缺失退出码 3、`--prerender-cache-*` 全套输出）
  - `mortal_v010_foundation_tests.exe` v0.10 独立基础单元测试（6 组 / 401 项断言，0 失败）：覆盖画布比例与偶数对齐、H.264 4096 自动收敛与 HEVC 保留、无损裁切坐标映射/构图辅助线/拖拽钳位、5 种几何图案与 3 种动态流光着色器（含 D3D11 WARP 确定性校验）及系统壁纸只读发现 mock、7 种中性矢量样机几何与 Direct2D 渲染、摄像头连续形状插值/蒙版取景/Auto-Zoom 自动避让/`±10 s` 多锚点同步/HLSL 轻量美颜 CPU 与 GPU 参考一致性，以及场景预设 JSON 往返、隔离目录存取与跨切点平滑插值。
  - `mortal_v013_subtitle_tests.exe` v0.13 独立声学停顿、双语字幕与语音识别单元测试（10 组 / 566 项断言，0 失败；已纳入 `.github/workflows/ci.yml` 独立 CI 步骤与 566 断言下限门禁）：覆盖 10 ms 帧能量与自适应底噪（含低动态范围保护、全静音整段跳过与时间线音频拓扑指纹防过期计划误删）、>=0.35 s 停顿检测与 <=20 ms 杂音桥接、两侧对称 2–4 帧换气留白与实际应用/跳过统计、SRT 往返（含 BOM/CRLF/双语/毫秒精度/非 1 起始与跳号序号保留/非递增或零序号拒绝）、超长行与异常标点语义拆分（含单字符侧保留不丢字）、静音边缘仅向内贴齐、显式锁定/解锁与批量替换/副语合并保护、填充音过滤（保留版本号、数字与单位词如 `5 mm`）、Typewriter 逐词时间戳推进、Windows 语音语言包探测与兼容 API 解析、WinHttpCrackUrl 精确环回白名单与 host 混淆拒绝、Windows DPAPI 密钥加密存储/旧明文自动迁移与只读 dry-run 不改写磁盘、错误与日志密钥脱敏、`V011MixTimelineAudioSource` 分块流式渲染衔接 v0.11 `AudioMixEngine` 与 `PackageAudioBusSource`（覆盖 `auto`/`mic`/`system`/`mixed` 全作用域、旁白/降噪/响度、v0.12 B-Roll 经系统总线混入、静音总线预检（含仅有媒体片段的工程在系统总线静音时明确报“静音”而非“无可用音轨”）与取消中断——经 `AudioExtractRequest::chunkHook` 分块回调确定性复现入口早退、分块进度语义、分块间检查与 `Render` 中止两条循环内取消路径）及 `ITranscriptAudioSource` 接口注入、schema 6（v0.13）/ 7（v0.14）读写与 schema 1/2/3/4/5/6 兼容（保留 `audio`、`visual` 与 `subtitles` 块）及波纹重映射、1080p/4K 与极小画布（12×12 / 160×90 / 320×180）GPU 字幕渲染与预览/导出像素一致性，以及 `mortalsc-cli` v0.13 负向/孤立/跨版本冲突参数子进程退出码 1 与零误录校验。
  - `mortal_core_tests.exe` 核心单元测试（7,640,524 项断言，0 失败；含 v0.11 `--v11-only` 9 组 22995 项断言、v0.10 `--v10-only` 7 组 235 项断言、v0.9 运镜 21186 项断言与 v0.1–v0.8 全量回归，新增 `CameraFrameReader` 宏块填充裁切与 `MF_MT_MINIMUM_DISPLAY_APERTURE` 回归 31 项断言）。

## 隐私与快捷键记录（v0.6.0 / v0.8.0 / v0.9.0 / v0.11.0 / v0.12.0 / v0.13.0 / v0.14.0）

- **“记录快捷键与打字提示”默认关闭**（`recordKeysAndHints=false`，CLI `--record-keys 0`）；关闭时工程不会创建 `events/keys.jsonl`，不安装键盘钩子记录逻辑。
- 开启后仅记录**修饰键组合**（如 `Ctrl+C`、`Ctrl+Shift+S`）与时间戳，以及可选的鼠标轨迹/点击/修饰键/光标形态事件（`events/mouse.jsonl`）；**绝不保存用户输入的文字内容**，不记录普通字符、虚拟键码、扫描码或窗口文本。
- 明确跳过密码与安全输入场景：通过 `GetGUIThreadInfo` 获取实际焦点子窗口并沿父链检查 `GWL_STYLE` 的 `ES_PASSWORD` 样式（覆盖普通 Win32 编辑框/密码框），同时检查 UI Automation `IsPassword` 密码控件；任何焦点查询/UIA 检测失败或异常均按 fail-closed 视为不确定并抑制记录，非默认安全桌面（`IsSecureDesktopName` 判为安全桌面）同样失败关闭抑制记录；在无法确认输入上下文安全时仅抑制而不采集。
- 事件轨仅写入 `t`/`type`/`x`/`y`/`button`/`mods`/`cursor`/`visible`（鼠标）或 `t`/`kind`/`mods`/`combo`（快捷键）等非文本字段；日志、配置与工程清单均不写入任何输入字符、备忘/提词正文或密码内容。
- 设置页与 README 均提供显著隐私提示：开启快捷键记录前请确认符合所在环境与隐私要求；录屏内容本身、鼠标轨迹与快捷键时机仍可能属于敏感元数据，请妥善保管 `.mortalsc` 工程包。
- **v0.8.0 时间线编辑与媒体分析**：编辑结果仅写入工程包内独立的 `edit_timeline.json`（片段 / 源 / 标记清单），`project.json` 与录制轨文件保持不变；「引用导入」与 `--timeline-import --import-mode reference` 不复制媒体文件，而是在 `edit_timeline.json` 中记录外部媒体的**绝对路径**（复制导入则将媒体复制进工程包 `media/` 目录并记录包内路径），分享工程包前请自行确认引用路径是否包含敏感目录或用户名信息。波形 / 缩略图分析缓存仅保存在本机 `%USERPROFILE%\.mortalsc\cache`（由已打开媒体派生，不含任何输入内容），可随时整目录安全删除。
- **v0.9.0 相机运镜**：自动缩放只读取工程包内已有的 `events/mouse.jsonl`（录制时的鼠标点击时间与坐标，不新增任何采集），生成的缩放片段与其余运镜数据只写入 `edit_timeline.json` 的 `motion` 块（缩放片段 / 3D 关键帧 / 全局效果 / 开场设置），不改动 `project.json`、轨道文件与事件轨；鼠标跟随视差同样只用工程内的鼠标事件在合成时求值。运镜数据不含任何输入内容，分享工程包时随 `edit_timeline.json` 一起携带。
- **v0.11.0 音频混音**：全部混音设置、音频片段与程序化音效设置只写入 `edit_timeline.json` 的 `audio` 块，不改动 `project.json`、录制轨与事件轨；导入音频的复制模式把文件复制进工程包 `media/`，引用模式仅在 `edit_timeline.json` 中记录外部文件的绝对路径（含 `originalPath`），分享工程包前请自行确认；**补录旁白会把麦克风录到的人声以 WAV 写入工程包 `audio/`，属于敏感内容，请妥善保管工程包**；响度分析缓存仅保存数值（响度 / 峰值 / 增益 / 门控标记）并以内容指纹为键，不缓存任何音频与闪避包络；程序化音效只读取工程内已有的 `events/keys.jsonl`（快捷键组合）与 `events/mouse.jsonl`（鼠标按下）时间点，不新增任何采集，也不记录输入文字。
- **v0.12.0 隐私遮罩与视觉图层**：模糊遮罩 / 聚光是**导出与预览时的合成效果**，不是对录制文件的改写——源视频帧与 `project.json` 保持原样，遮罩仅遮住合成后的输出画面；遮罩是时间范围内的画面区域，录制时被遮住区域之外的原始内容仍可能出现在其他时间段或其他导出中，请勿把遮罩当作对源文件的脱敏。贴纸图片由用户显式选择后复制进工程包 `stickers/` 目录并在 `edit_timeline.json` 的 `visual` 块中以包内相对路径引用（仅本地引用，不上传、不引用包外路径），分享工程包前请自行确认贴纸内容；B-Roll 画中画只能引用工程包媒体区已有的视频源，不新增任何采集或网络访问；所有视觉渲染均为自研 Direct2D / Direct3D 11 / WIC 与自带 HLSL，无第三方图像、视频或人脸识别 SDK。
- **v0.13.0 语音识别与双语字幕隐私合规**：默认通道仅调用本机 Windows 离线语音识别运行时与用户系统已安装的语音语言包，绝不捆绑第三方语音大模型二进制或权重，绝不联网上传音频；若用户主动开启并配置兼容音频转写 API，接口地址经 `WinHttpCrackUrl` 严格校验（强制 `https://`，仅精确本机环回 `localhost`/`127.0.0.1`/`[::1]` 允许 `http://`，拒绝 userinfo 与前缀混淆域名），在桌面端调用外部 API 上传音频前提供显式确认对话框，CLI `--timeline-transcribe --dry-run` 仅校验配置与语言包、不提取也不上传音频；API 密钥通过当前用户 Windows DPAPI（`CryptProtectData`）加密保存为 `%USERPROFILE%\.mortalsc\config.json` 中的 `speechApiKeyProtected` 字段（不明文落盘，旧版明文配置加载时自动加密迁移并移除明文；CLI 优先支持 `MORTALSC_SPEECH_API_KEY` 环境变量），绝不写入工程包 `edit_timeline.json`、`project.json` 或代码仓库，转写错误消息与 CLI 输出均经 `RedactSecretsInText` 自动脱敏；字幕渲染仅通过 DirectWrite 枚举并使用本机 Windows 已安装字体，不捆绑第三方字体、素材或模板。
- **v0.14.0 HTML 动效与预渲染缓存**：动效模板为 100% 原创 HTML/CSS/JS，仅使用系统字体（Segoe UI / Microsoft YaHei UI / Cascadia Mono / Consolas），不引用任何外部模板、素材、字体、脚本或网络资源；WebView2 离屏环境屏蔽全部外部网络请求并取消外部导航，运行时缺失时只显示官方安装指引、绝不自动下载或安装；模板参数 / 元素编辑 / 替换图片仅保存在工程包内（`edit_timeline.json` 与 `html-motion\` 目录），不上传；预渲染缓存仅存于本机 `%USERPROFILE%\.mortalsc\cache\prerender\`（仅视频分段 + 元数据，不含音频），可在设置页一键清理或 CLI `--prerender-cache-clear`，卸载不删除用户配置目录；预渲染只在接通电源且用户空闲时以最低优先级进行，不采集任何额外设备或网络数据。

## 技术栈

- **语言标准**：C++20（MSVC x64）
- **视频采集与处理**：Windows Graphics Capture（WGC）、DXGI 1.6、Direct3D 11（`ID3D11VideoProcessor`）
- **音频采集与混音**：WASAPI（Loopback + Process Loopback + Capture）、MMCSS（Pro Audio）、Windows 原生语音识别（可选，`Windows.Media.SpeechRecognition`，默认关闭）；v0.11.0 的混音引擎（总线增益 / STFT 谱减降噪 / 闪避 / EBU R128 响度 / 软限幅）、程序化音效合成与 WAV / M4A 导出均为自研纯 C++ 实现，音频文件解码与 AAC 编码仅使用 Windows Media Foundation，不引入任何第三方音频库、效果器 SDK 或外部采样素材
- **编码与封装**：Windows Media Foundation（`IMFSinkWriter` / 硬件 H.264 & HEVC MFT / AAC 编码 / MP4 封装）
- **桌面界面与浮层**：WinUI 3（Windows App SDK 1.8，unpackaged self-contained）+ Win32 / Direct2D / DirectWrite（含备忘与提词透明悬浮窗）；v0.8.0 三栏时间线编辑器与 v0.9.0 运镜编辑（缩放 / 3D 轨道、属性区、焦点板）为纯 C++/WinRT 代码构建的 WinUI 3 布局，不引入任何第三方 UI 框架或编辑引擎；v0.9.0 运镜合成只使用 Direct3D 11 / Direct2D 与自带 HLSL 着色器，无第三方图像 / 视频库；v0.12.0 隐私遮罩（CPU 盒式模糊 + A8 蒙版层）、B-Roll 画中画与图片贴纸（WIC 解码、毛玻璃背景复用同一 CPU 盒式模糊并经 Direct2D 图层裁剪、Direct2D 图层）同样只使用系统自绘 API，不引入任何第三方贴纸素材、动画库或滤镜；v0.14.0 HTML 动效由系统 WebView2 运行时（Windows 11 自带组件，应用静态链接其 Loader、不随包分发运行时、不下载 / 不安装）离屏渲染，模板 / 节拍音效 / 字体均为自带原创内容，不引入第三方动效库，预渲染缓存复用既有 Media Foundation 编解码管线
- **字体与图标**：Windows 系统字体（Segoe UI Variable / Segoe UI / Microsoft YaHei UI / Consolas）与系统矢量图标字体（Segoe Fluent Icons）+ Direct2D 纯代码自绘矢量光标与几何图形，不引入任何外部图标资产或第三方字体
- **第三方依赖与发布合规**：
  - 运行时仅使用 Windows 系统 API/系统组件（Windows App SDK 1.8 与 Microsoft Visual C++ 运行库随安装包自包含分发）及微软官方可商用 NuGet 包（`Microsoft.WindowsAppSDK`、`Microsoft.Windows.CppWinRT`），无 GPL 或其他未知许可的运行时依赖
  - v0.14 HTML 动效引擎静态链接本机 NuGet 缓存中的 `WebView2LoaderStatic.lib`，遵守 Microsoft Edge WebView2 SDK 许可条款（允许静态链接 Loader、不随包分发 WebView2 运行时，运行时使用终端用户系统已安装的组件）
  - 安装包构建工具为 Inno Setup 6（`ISCC.exe`）；本机 6.7.3 编译器可能输出 “Non-commercial use only” 提示，商业分发前需单独确认并购买适用的 Inno Setup 商业授权，或改用符合分发场景的授权/构建方式
  - 本地构建产物（应用与安装包）默认未进行 Authenticode 代码签名；正式对外发布前应为可执行文件与安装包配置代码签名

## 配置与默认路径

- **配置目录**：`%USERPROFILE%\.mortalsc`（使用 Windows Known Folder API 解析，完整支持中文用户名与路径）
  - 配置文件：`%USERPROFILE%\.mortalsc\config.json`（v0.8.0 起含 `editor` 编辑器布局块：`mediaBinVisible` / `inspectorVisible` / `lowResPreview` / `snapEnabled`、`mediaBinWidth`（200–480）/ `inspectorWidth`（240–520）/ `timelineHeight`（160–640）/ `zoomPxPerSec`（4–2000），单位 DIP；旧配置缺少该块时回退默认值，「恢复默认布局」重置为默认值）
  - 运行日志：`%USERPROFILE%\.mortalsc\logs\mortalsc_YYYY-MM-DD.log`（备忘与提词内容不会写入日志；自动化 smoke 模式默认重定向到临时隔离 profile，不会写入真实用户配置或日志）
  - 本地备忘记事与提词文本：`%USERPROFILE%\.mortalsc\memo.txt`、`%USERPROFILE%\.mortalsc\prompter.txt`（仅保存在本机，不上传）
  - 防干扰桌面崩溃恢复标记：`%USERPROFILE%\.mortalsc\desktop_guard.json`（正常退出时自动清除）
  - 录制恢复日志：`%USERPROFILE%\.mortalsc\recovery\<sessionId>.journal.json`（正常停止完成封口后删除；恢复完成后保留 `state=recovered` 历史记录但不再提示未完成；测试可通过环境变量 `MORTALSC_PROFILE_ROOT` 指向隔离 profile，隔离真实用户配置）
  - 媒体分析缓存（v0.8.0）：`%USERPROFILE%\.mortalsc\cache\waveform\` 与 `%USERPROFILE%\.mortalsc\cache\thumbs\`（按媒体路径 / 大小 / 修改时间与提取参数键控的派生波形与缩略图二进制条目，仅用于本机加速，可随时整目录安全删除，删除后按需重新提取）
  - 响度分析缓存（v0.11.0）：`%USERPROFILE%\.mortalsc\cache\loudness\`（整片 EBU R128 响度 / 瞬时与短期最大值 / 采样峰值 / 静态增益 / 门控标记的小型 JSON 文档，以全部影响测量的输入——音频设置、音频片段与来源、时间线片段、运镜缩放片段、外部视频源文件、v0.12 B-Roll 叠加层的时机 / 变速 / 音量 / 淡入淡出、v0.14 HTML 动效主轨转场与叠加卡的程序化音效参数、工程音频与事件文件的大小 + 修改时间——的 64 位指纹为键；只缓存响度数值，不缓存音频与闪避包络；遵循 `MORTALSC_PROFILE_ROOT`；可随时整目录安全删除，删除后下次分析重新计算）
  - 预渲染缓存（v0.14.0）：`%USERPROFILE%\.mortalsc\cache\prerender\entries\<key>\`（`meta.json` + `segment.mp4`：仅视频的 ≤ 30 秒分段，键为导出设置 / 估算分辨率与码率 / 合成器设置 / 事件文件与源文件指纹的 64 位 FNV-1a；LRU 2 GB 配额，残留临时文件在维护时清理；遵循 `MORTALSC_PROFILE_ROOT`；可随时整目录安全删除，删除后下次导出重新合成）
  - 时间线编辑数据（v0.8.0 / v0.9.0 / v0.10.0 / v0.11.0 / v0.12.0 / v0.13.0 / v0.14.0）：工程包内 `edit_timeline.json`（与 `project.json` 分离；旧工程首次保存编辑时创建；v0.10.0 起为 schema 3 并含 `scene` 视觉场景块，v0.11.0 起为 schema 4 并新增可选 `audio` 块，v0.12.0 起为 schema 5 并新增可选 `visual` 块，v0.13.0 起升级为 schema 6 并新增可选 `subtitles` 字幕轨块，v0.14.0 起升级为 schema 7 并新增可选 `htmlMotion` 块（`overlays[]` 叠加片段数组，每项含 `timing` 与 `htmlMotion`（`template` / `params` / `edits` / `cameraSlot` 等），主轨章节转场随片段保存 `kind=motion` 与内嵌 `htmlMotion` 键；元素替换图片复制进工程包 `html-motion\`）；schema 1/2/3/4/5/6 文件打开时完整保留既有数据并归一化为 7，恒等子对象省略以保持未触碰工程的字节稳定，高于 7 的版本拒绝）
  - 工程包贴纸目录（v0.12.0）：`<工程>.mortalsc\stickers\`（编辑器「添加贴纸图片…」或 CLI `--visual-sticker-add --visual-image` 时复制进来的 PNG / JPG / WebP / GIF，`edit_timeline.json` 只记录包内相对路径；删除贴纸片段不会自动清理已复制的图片文件）
  - 个人场景预设（v0.10.0）：`%USERPROFILE%\.mortalsc\presets\<presetId>.json`（遵循 `MORTALSC_PROFILE_ROOT` 隔离；Windows 系统壁纸仅保存只读路径引用，绝不复制系统版权图片进预设目录或仓库）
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
│   ├── core/                   # mortal_core 录制核心静态库（录制 / 合成 / 时间线编辑与导出 / 媒体分析缓存 / 隐私遮罩与视觉图层）
│   │   ├── include/mortalsc/   # 公开头文件（UTF-8 API）
│   │   └── src/                # 核心实现（WGC / D3D11 / D2D PiP / MF Camera / WASAPI / Config / EditTimeline / MotionTrack / SceneTimeline / VisualTrack / AudioMix / AudioMixEngine / SoundSynth / AudioLoudnessCache / TimelineExport / MediaCache）
│   ├── cli/                    # mortalsc-cli 命令行工具
│   │   └── main.cpp
│   └── app/                    # MortalSC WinUI 3 桌面客户端、三栏时间线编辑器（含 TimelineEditorAudioUi.h 音频混音编辑）、Direct2D 浮层与 ICO/RC 资源
├── installer/
│   └── MortalSC.iss            # Inno Setup 6 安装包配置脚本
└── tests/
    ├── core_tests.cpp              # 核心逻辑与集成单元测试
    ├── media_synth.cpp             # 测试用合成媒体生成器实现
    ├── media_synth.h               # 测试用合成媒体生成器接口
    ├── v010_foundation_tests.cpp   # v0.10 基础模块独立单元测试
    ├── v012_visual_tests.cpp       # v0.12 隐私遮罩与视觉图层独立单元测试
    ├── v013_subtitle_tests.cpp     # v0.13 声学停顿、双语字幕与语音识别独立单元测试
    └── v014_html_motion_tests.cpp  # v0.14 HTML 动效与预渲染缓存独立单元测试
```

构建与测试产物（`build/`、`dist/`）以及本地开发文档与辅助脚本目录均已由 `.gitignore` 忽略，不随源码仓库分发。

GitHub Actions（`.github/workflows/ci.yml`）在 PR 与推送 `main` 时自动执行版本一致性检查（校验 `CMakeLists.txt`、`src/app/MortalSC.rc`、`installer/MortalSC.iss` 与 `README.md` 中的版本号及安装包名一致），随后执行 Release 构建、核心单元测试、v0.10 / v0.12 / v0.13 / v0.14 独立单元测试（各带断言数下限门禁）、CLI `--help` 自检与 WinUI 应用 `--smoke-v14` 冒烟步骤（GitHub 托管运行器没有硬件 D3D11 设备、录制器无法启动，该步骤在运行器上只核对应用启动与这一精确原因并报告 SKIPPED；完整冒烟由本地门禁真实执行）。更新版本号或用户可见行为时，请同步更新 `README.md` 中的版本标记（`vX.Y.Z`）、安装包名（`MortalSC-Setup-X.Y.Z.exe`）以及功能、CLI 与单测数说明，避免版本一致性检查失败；该检查为机械校验，不替代版本收尾的完整文档核对。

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

也可直接运行生成的测试程序：`.\build\cmake\Release\mortal_core_tests.exe`、`.\build\cmake\Release\mortal_v010_foundation_tests.exe`（v0.10 基础模块）、`.\build\cmake\Release\mortal_v012_visual_tests.exe`（v0.12 隐私遮罩与视觉图层）、`.\build\cmake\Release\mortal_v013_subtitle_tests.exe`（v0.13 声学停顿、双语字幕与语音识别）与 `.\build\cmake\Release\mortal_v014_html_motion_tests.exe`（v0.14 HTML 动效与预渲染缓存）；五者均已注册为 CTest 用例与 CI 门禁，运行前可为 `MORTALSC_PROFILE_ROOT` 指向隔离目录以免触碰真实用户配置。

### 3. 构建 WinUI 3 桌面客户端（MSBuild）

```powershell
msbuild src\app\MortalSC.vcxproj /t:Restore /p:Configuration=Release /p:Platform=x64
msbuild src\app\MortalSC.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64
```

应用输出位于 `build\app\Release\`，依赖核心库 `build\cmake\Release\mortal_core.lib`，请先完成核心库构建。

### 4. 本地发布与安装包

发布打包与端到端集成验证由本地开发脚本完成（不随仓库分发）；安装包通过 Inno Setup 6 读取 `installer\MortalSC.iss` 生成 `dist\MortalSC-Setup-0.14.0.exe`（默认安装至 `Program Files\MortalSC`；升级安装前仅匹配当前安装目录下的 `MortalSC.exe` 进程，先尝试优雅关闭并等待录制封口，交互模式超时经确认后只按精确 PID 强制结束，静默模式仅优雅关闭并在失败时安全中止；卸载不删除 `%USERPROFILE%\.mortalsc` 用户配置）。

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

# 自动化 UI v0.8 冒烟测试：打开 v0.7 工程进入三栏时间线编辑器 → GPU 逐帧预览首帧 → 分割/变速/撤销重做/合并/波纹删除/标记 → 播放与逐帧步进 → 媒体区缩略图 → 保存 edit_timeline.json（project.json 不变）→ 整个时间线与所选范围导出 MP4 → 引用导入与重新链接 → 导出取消清理 → 布局持久化/恢复默认 → 原画与流畅预览刷新 → 关闭释放宿主；日志写入 mortalsc_smoke_v08.log（失败时返回非零退出码并输出 SMOKE_V08_FAILED 原因；开发机 Release 构建实测通常 11–15 秒，首次运行 / 低配机器因录制、编码与缓存预热可长达 70 秒；录制窗口由 UI 定时器 tick 异步等待、UI 线程不阻塞；媒体缓存的解码读取若停滞会在有界超时后以 media_cache_timeout 明确失败而不是无限挂起，可循环重复运行作为稳定性门禁）
.\build\app\Release\MortalSC.exe --smoke-v08

# 自动化 UI v0.9 运镜冒烟测试：录制 4 秒区域工程并预写 v0.8 schema-1 edit_timeline.json → 打开编辑器（schema-1 以无运镜加载并归一化为当前 schema）→ GPU 预览首帧（无运镜）→ 一键自动缩放（后台按合成鼠标点击生成并选中）→ 再次生成替换 → 手动缩放片段（属性 / 时机 / 焦点锚点实时编辑 / 自动标记 / 重叠拒绝 / 撤销重做）→ 3D 片段（时机、关键帧姿态与缓动、越界钳位、重复关键帧拒绝、增删关键帧）→ 全局运镜设置与开场（实时编辑合并为一条历史记录）→ Ctrl+C / Ctrl+V / Ctrl+Shift+V 经窗口快捷键路径复制 / 粘贴 / 仅粘贴属性（含跨类拒绝）与撤销重做 → 运镜预览帧（多子帧模糊 + 3D / 开场姿态标注）与缩放预览帧（焦点板）→ 保存并校验内存与文件一致 → 关闭重开往返一致 → 带运镜导出 MP4 → 关闭释放；日志写入 mortalsc_smoke_v09.log（失败时返回非零退出码并输出 SMOKE_V09_FAILED 原因；开发机 Release 构建实测通常 13–15 秒；可循环重复运行作为稳定性门禁）
.\build\app\Release\MortalSC.exe --smoke-v09

# 自动化 UI v0.10 视觉场景冒烟测试：录制区域工程 → 打开编辑器 → 画布多比例切换 + 无损裁切叠加层（含 RectangleGeometry Clip 与流畅/原画坐标一致校验）→ 动态流光背景 + 卡片布局 + 矢量样机外框 + 3D 联合预览 → 摄像头形状/拖拽框 Clip/避让/±10s 同步/HLSL 美颜与摄像头运动轨增删撤销 → 场景预设隔离目录存取/默认标记/全片与片段套用/跨切点过渡 → H.264 4096px 自动收敛 vs HEVC 保留估算提示 → schema 5 保存重开往返 → 真实 MP4 导出校验与窗口干净关闭；日志写入 mortalsc_smoke_v10.log
.\build\app\Release\MortalSC.exe --smoke-v10

# 自动化 UI v0.11 音频混音冒烟测试：打开区域工程 → 应用混音设置（总线 / 闪避 / 响度 / 限幅 / 合成音效）→ 导入合成音乐 WAV（校验已复制进工程包）→ 放置旁白片段 → 选中 / 分割 / 删除 / 一键整理轨道 → 待定选区互斥探针（已选模糊遮罩时分割音频片段须清除视觉选中、已选音频片段时新建模糊遮罩须清除音频选中、已选字幕块时分割音频 / 新建模糊遮罩 / 新建缩放片段 / 新建摄像头运镜段须清除字幕选中、已选模糊遮罩时新建缩放片段须清除视觉选中、已选音频片段时新建摄像头运镜段须清除音频选中，且此时 Delete 须删除新建的运镜 / 摄像头段而字幕块保留；各用例经撤销原位还原，音乐片段区间逐位恢复、2 片段 / 2 轨道不变、各轨选区清空）→ 后台响度分析（LUFS 与增益）→ 导出纯音频 .m4a 并校验 48 kHz 立体声与音频帧数、无残留临时文件 → 保存并重开（当前 schema、audio 块往返一致）→ 关闭释放宿主；日志写入 mortalsc_smoke_v11.log（失败时返回非零退出码并输出 SMOKE_V11_FAILED 原因）
.\build\app\Release\MortalSC.exe --smoke-v11

# 自动化 UI v0.12 隐私遮罩与视觉图层冒烟测试：录制 2 秒区域工程 → 打开编辑器（当前 schema、恒等视觉；以“恢复的播放头位于片尾最后一帧之后”重开，冷启动首个预览帧须成功取到最后一帧 end_playhead=true）→ 属性区新建模糊遮罩 ×2（自动落入空闲层 0 / 1）+ 聚光 + B-Roll 画中画（引用媒体区源）+ 贴纸（合成 PNG 经复制进入工程包 stickers/ 并选中）→ 强制同层重叠后「一键整理图层」→ 选中与主轨互斥 + 监视器图层框 / 手柄显示 → 属性区圆角滑块为四类家族共用的同一行且显示值跟随所选片段（模糊默认 0.0 与聚光默认 0.5 不串值）→ 预览帧 visual_applied（含聚光、模糊、叠加、贴纸，逐帧 8 帧）→ 删除 / 撤销 / 重做 / 再撤销 → 保存当前 schema 的 visual 块（project.json 不变）→ 关闭重开 JSON 一致 → 真实 MP4 导出校验与窗口干净关闭；日志写入 mortalsc_smoke_v12.log（失败时返回非零退出码并输出 SMOKE_V12_FAILED 原因）
.\build\app\Release\MortalSC.exe --smoke-v12

# 自动化 UI v0.13 字幕与气口工作台冒烟测试：录制区域工程 → 打开编辑器 → 切换左栏「字幕校对」工作台 → 添加双语字幕、语义拆分、调整样式（字号比例/底边距/粗体/上浮动画/holdToNext）与撤销重做 → 双语 SRT（BOM+CRLF）导出与回导 → 当前 schema 保存重开往返 → 带双语字幕导出 MP4 校验与干净关闭；日志写入 mortalsc_smoke_v13.log
.\build\app\Release\MortalSC.exe --smoke-v13

# 自动化 UI v0.14 HTML 动效冒烟测试：录制 2.5 秒区域工程 → 打开编辑器（schema 7、恒等动效、运行时状态）→ 在 1.0 秒插入 2 秒章节转场（媒体片段分割、后续片段后移 2 秒、总时长 +2 秒）
# + 两个叠加卡（第二张落入空闲轨道 1，选择互斥，未知模板被拒绝）→ 参数覆盖 / 元素编辑 / 隐藏 / 轨道切换 / 增益滑块（含负向用例，模板目录不变、同级片段不受影响）→ 播放头 0.8 秒预览帧 html_applied
# （运行时可用时）→ 删除 / 撤销 / 重做 / 再撤销 → 保存 schema 7 htmlMotion 块（project.json 不变）→ 关闭重开 JSON 一致 → 真实 MP4 导出校验与窗口干净关闭；
# 日志写入 mortalsc_smoke_v14.log（失败时返回非零退出码并输出 SMOKE_V14_FAILED 原因）
.\build\app\Release\MortalSC.exe --smoke-v14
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

# v0.8 时间线编辑：查看片段列表（#<序号> [类型] <id> 起止 与 TIMELINE_INFO 机器行）→ 先 --dry-run 校验再在 1.0 秒处分割 → 第二段 2× 变速
#   → 插入 1 秒冻结帧与 0.5 秒黑场 → 删除 0.5-1.0 秒范围（后续前移）→ 合并全部相邻同源片段；所有编辑只写 edit_timeline.json
.\build\cmake\Release\mortalsc-cli.exe --timeline-info .\build\test-output\demo_project.mortalsc
.\build\cmake\Release\mortalsc-cli.exe --timeline-split .\build\test-output\demo_project.mortalsc --clip-id <clipId> --at-sec 1.0 --dry-run
.\build\cmake\Release\mortalsc-cli.exe --timeline-split .\build\test-output\demo_project.mortalsc --clip-id <clipId> --at-sec 1.0
.\build\cmake\Release\mortalsc-cli.exe --timeline-speed .\build\test-output\demo_project.mortalsc --clip-id <clipId2> --speed 2
.\build\cmake\Release\mortalsc-cli.exe --timeline-freeze .\build\test-output\demo_project.mortalsc --clip-id <clipId2> --at-sec 0.5 --duration 1
.\build\cmake\Release\mortalsc-cli.exe --timeline-black .\build\test-output\demo_project.mortalsc --at-sec 1.0 --duration 0.5
.\build\cmake\Release\mortalsc-cli.exe --timeline-delete .\build\test-output\demo_project.mortalsc --range 0.5-1.0
.\build\cmake\Release\mortalsc-cli.exe --timeline-merge .\build\test-output\demo_project.mortalsc --dry-run

# v0.9 相机运镜：先 --dry-run 预览自动缩放结果 → 按录制的点击生成自动缩放（替换既有自动片段，默认 2.5× / 弹簧 / 保持）
#   → 添加 2 秒 3× 手动缩放片段并复制后粘贴到 6 秒处、仅把属性粘贴到另一片段 → 开启视差 / 暗角 / 运动模糊 / 景深 → 侧滑开场 1.2 秒
#   → TIMELINE_INFO 追加 motionZooms= motionAuto= motion3d= opening= motionActive=；所有编辑只写 edit_timeline.json（v0.10 起为 schema 3，v0.12 起为 schema 4）
.\build\cmake\Release\mortalsc-cli.exe --timeline-auto-zoom .\build\test-output\demo_project.mortalsc --dry-run
.\build\cmake\Release\mortalsc-cli.exe --timeline-auto-zoom .\build\test-output\demo_project.mortalsc
.\build\cmake\Release\mortalsc-cli.exe --timeline-motion .\build\test-output\demo_project.mortalsc --motion-add-zoom --at-sec 3 --duration 2 --motion-zoom 3 --motion-focus 0.4,0.6 --motion-easing spring --motion-hold-mode slowpush
.\build\cmake\Release\mortalsc-cli.exe --timeline-motion .\build\test-output\demo_project.mortalsc --motion-copy zoom:<zoomId> --motion-paste-at 6
.\build\cmake\Release\mortalsc-cli.exe --timeline-motion .\build\test-output\demo_project.mortalsc --motion-copy zoom:<zoomId> --motion-paste-attrs zoom:<otherZoomId>
.\build\cmake\Release\mortalsc-cli.exe --timeline-motion .\build\test-output\demo_project.mortalsc --motion-settings --motion-parallax 1 --motion-parallax-strength 7 --motion-vignette 1 --motion-blur 1 --motion-blur-subframes 4 --motion-dof 1
.\build\cmake\Release\mortalsc-cli.exe --timeline-opening .\build\test-output\demo_project.mortalsc --opening-preset slide --opening-duration 1.2 --opening-stagger 0.25
.\build\cmake\Release\mortalsc-cli.exe --timeline-info .\build\test-output\demo_project.mortalsc

# v0.10 视觉场景与个人预设：设置画布比例、无损裁切、动态流光背景、卡片样式、浏览器样机外框、摄像头圆角/美颜/音画同步与切点过渡，并存取隔离场景预设
.\build\cmake\Release\mortalsc-cli.exe --timeline-canvas .\build\test-output\demo_project.mortalsc --canvas-aspect 16:9 --crop-rect 0.05,0.05,0.90,0.90 --bg-dynamic fluid_gradient --card-padding 0.10 --card-radius 16 --card-shadow 0.55 --mockup-preset browser_dark --mockup-title "Studio" --mockup-url "https://studio.local" --camera-post-shape rounded_square --camera-post-radius 0.25 --camera-post-sync 0.5:0.20 --camera-beauty 1 --cut-transition 0.35
.\build\cmake\Release\mortalsc-cli.exe --scene-preset-save .\build\test-output\demo_project.mortalsc --scene-preset-id studio_dark --scene-preset-name "Studio Dark" --scene-preset-default 1
.\build\cmake\Release\mortalsc-cli.exe --scene-preset-list

# v0.11 音频混音：系统声 / 麦克风分轨增益、麦克风降噪、人声闪避、响度标准化与软限幅，以及程序化打字 / 点击 / 缩放音效
.\build\cmake\Release\mortalsc-cli.exe --timeline-audio .\build\test-output\demo_project.mortalsc --audio-system-gain -3 --audio-mic-gain -6 --audio-mic-denoise standard --audio-duck 1 --audio-duck-depth 10 --audio-loudness 1 --audio-loudness-target -16 --audio-limiter 1 --audio-limiter-ceiling -1 --audio-synth 1 --audio-synth-typing-sound mechanical --audio-synth-click-sound crisp --audio-synth-gap 60

# v0.11 多轨音频：导入本地音乐（复制进工程包，放置到 2 s 处、音效轨），调整片段增益 / 淡入淡出 / 倍速，再一键整理轨道
.\build\cmake\Release\mortalsc-cli.exe --timeline-audio-import .\build\test-output\demo_project.mortalsc --media .\build\test-output\bgm.mp3 --at-sec 2 --audio-kind sfx --audio-lane 1
.\build\cmake\Release\mortalsc-cli.exe --timeline-audio-clip .\build\test-output\demo_project.mortalsc --clip-id <clipId> --audio-clip-gain -6
.\build\cmake\Release\mortalsc-cli.exe --timeline-audio-clip .\build\test-output\demo_project.mortalsc --clip-id <clipId> --audio-clip-fade-in 0.5
.\build\cmake\Release\mortalsc-cli.exe --timeline-audio-compact .\build\test-output\demo_project.mortalsc

# v0.11 响度分析（首次计算并写入 .mortalsc\cache\loudness，二次运行 fromCache=1）与纯音频导出 / 校验
.\build\cmake\Release\mortalsc-cli.exe --timeline-audio-loudness .\build\test-output\demo_project.mortalsc
.\build\cmake\Release\mortalsc-cli.exe --export-audio-m4a .\build\test-output\demo_project.mortalsc .\build\test-output\demo_audio.m4a --export-range 0.5-2.5
.\build\cmake\Release\mortalsc-cli.exe --verify .\build\test-output\demo_audio.m4a

# v0.11 把单个程序化音色渲染为 48 kHz 立体声 WAV（kind = typing | click | whoosh）
.\build\cmake\Release\mortalsc-cli.exe --sound-synth-render .\build\test-output\typing_mechanical.wav --synth-kind typing --synth-variant 0 --synth-pitch 1.0

# v0.12 隐私遮罩与视觉图层：先 --dry-run 校验，再新建 1-4 秒源归一化模糊遮罩（自动落入空闲层）→ 1.5-4 秒聚光 → 把媒体区源 src-1 作为 B-Roll 画中画（圆角蒙版、60% 不透明度、独立 50% 音量、2× 变速、随运镜）→ 添加贴纸（复制进工程包 stickers/，弹入 + 右滑出场、描边 + 投影 + 毛玻璃）→ 修改模糊遮罩的矩形 / 模糊强度 / 层 → 一键整理图层 → 切换 B-Roll / 贴纸显示在摄像头之上 → 删除聚光
.\build\cmake\Release\mortalsc-cli.exe --timeline-visual .\build\test-output\demo_project.mortalsc --visual-blur-add --at-sec 1 --duration 3 --visual-rect 0.60,0.30,0.25,0.18 --visual-radius 0.3 --visual-blur 0.8 --dry-run
.\build\cmake\Release\mortalsc-cli.exe --timeline-visual .\build\test-output\demo_project.mortalsc --visual-blur-add --at-sec 1 --duration 3 --visual-rect 0.60,0.30,0.25,0.18 --visual-radius 0.3 --visual-blur 0.8
.\build\cmake\Release\mortalsc-cli.exe --timeline-visual .\build\test-output\demo_project.mortalsc --visual-spotlight-add --at-sec 1.5 --duration 2.5 --visual-rect 0.2,0.2,0.6,0.6 --visual-radius 0.5 --visual-dimming 0.7 --visual-concentration 0.4
.\build\cmake\Release\mortalsc-cli.exe --timeline-visual .\build\test-output\demo_project.mortalsc --visual-overlay-add --source-id src-1 --at-sec 0.5 --duration 4 --visual-rect 0.68,0.62,0.28,0.31 --visual-mask rounded --visual-radius 0.1 --visual-opacity 0.6 --visual-volume 0.5 --visual-speed 2 --visual-source-in 1.5 --visual-follow-motion 1
.\build\cmake\Release\mortalsc-cli.exe --timeline-visual .\build\test-output\demo_project.mortalsc --visual-sticker-add --visual-image .\build\test-output\logo.png --at-sec 0.3 --duration 5 --visual-rect 0.03,0.03,0.12,0.12 --visual-enter pop --visual-exit slide_right --visual-enter-dur 0.6 --visual-stroke 3 --visual-stroke-color "#FFFFFFFF" --visual-shadow 0.6 --visual-backdrop 1
.\build\cmake\Release\mortalsc-cli.exe --timeline-visual .\build\test-output\demo_project.mortalsc --visual-update blur-1 --visual-rect 0.55,0.28,0.30,0.20 --visual-blur 1 --visual-track 2 --visual-fade-in 0.5 --visual-label "隐私-账号"
.\build\cmake\Release\mortalsc-cli.exe --timeline-visual .\build\test-output\demo_project.mortalsc --visual-organize
.\build\cmake\Release\mortalsc-cli.exe --timeline-visual .\build\test-output\demo_project.mortalsc --visual-above-camera 1
.\build\cmake\Release\mortalsc-cli.exe --timeline-visual .\build\test-output\demo_project.mortalsc --visual-remove spot-1

# v0.13 声学停顿分析/收紧、双语字幕样式、SRT 导入导出与语音识别建轴（--dry-run 适用，非法参数退出码 1）
.\build\cmake\Release\mortalsc-cli.exe --timeline-analyze-pauses .\build\test-output\demo_project.mortalsc --pause-min-ms 350 --pause-noise-ms 20 --pause-pad-frames 3
.\build\cmake\Release\mortalsc-cli.exe --timeline-tighten-pauses .\build\test-output\demo_project.mortalsc --pause-pad-frames 3 --dry-run
.\build\cmake\Release\mortalsc-cli.exe --timeline-subtitles .\build\test-output\demo_project.mortalsc --sub-add 0.2-2.0 --sub-primary "欢迎使用 MortalSC v0.13.0" --sub-secondary "Welcome to MortalSC v0.13.0" --sub-animation slide-up --sub-hold-to-next 1
.\build\cmake\Release\mortalsc-cli.exe --timeline-export-srt .\build\test-output\demo_project.mortalsc .\build\test-output\demo_bilingual.srt --srt-slot bilingual --srt-bom 1 --srt-crlf 1
.\build\cmake\Release\mortalsc-cli.exe --timeline-import-srt .\build\test-output\demo_project.mortalsc .\build\test-output\demo_bilingual.srt --srt-slot bilingual
.\build\cmake\Release\mortalsc-cli.exe --speech-check-packs
.\build\cmake\Release\mortalsc-cli.exe --timeline-transcribe .\build\test-output\demo_project.mortalsc --speech-channel windows --speech-lang zh-CN --speech-filter-fillers 1 --dry-run

# v0.14 HTML 动效与预渲染缓存：模板目录 → 先 --dry-run 校验，再在 1 秒处插入 2 秒章节转场（后续片段后移）→ 添加要点列表卡叠加（参数覆盖 + 标题元素编辑）
# → 更新（隐藏元素 / 摄像头槽位 / 轨道）→ 删除 → 单帧 PNG → 预渲染缓存统计 / 立即预渲染 / 带缓存复用导出 / 清理
.\build\cmake\Release\mortalsc-cli.exe --html-template-list
.\build\cmake\Release\mortalsc-cli.exe --timeline-html-motion .\build\test-output\demo_project.mortalsc --html-transition chapter-opener --at-sec 1 --duration 2 --dry-run
.\build\cmake\Release\mortalsc-cli.exe --timeline-html-motion .\build\test-output\demo_project.mortalsc --html-transition chapter-opener --at-sec 1 --duration 2 --html-param number "02" --html-param title "第二章"
.\build\cmake\Release\mortalsc-cli.exe --timeline-html-motion .\build\test-output\demo_project.mortalsc --html-add --template bullet-list --at-sec 3 --duration 4 --html-param title "三个要点" --html-param accent "#2D6CDF" --html-element title --html-scale 1.2 --html-color "#112233"
.\build\cmake\Release\mortalsc-cli.exe --timeline-html-motion .\build\test-output\demo_project.mortalsc --html-update hclip-1 --html-element badge-4 --html-hidden 1
.\build\cmake\Release\mortalsc-cli.exe --timeline-html-motion .\build\test-output\demo_project.mortalsc --html-update hclip-1 --html-camera-slot 1 --html-track 1 --html-fade-in 0.3
.\build\cmake\Release\mortalsc-cli.exe --timeline-html-motion .\build\test-output\demo_project.mortalsc --html-remove hclip-1
.\build\cmake\Release\mortalsc-cli.exe --html-render chapter-opener --out .\build\test-output\chapter.png --at-sec 1.5 --html-param title "第一章"
.\build\cmake\Release\mortalsc-cli.exe --prerender-cache-stats
.\build\cmake\Release\mortalsc-cli.exe --prerender-cache-run .\build\test-output\demo_project.mortalsc --export-quality compact
.\build\cmake\Release\mortalsc-cli.exe --timeline-export .\build\test-output\demo_project.mortalsc .\build\test-output\demo_html.mp4 --export-quality compact --use-prerender-cache
.\build\cmake\Release\mortalsc-cli.exe --prerender-cache-clear

# v0.8 时间线导出：先只估算大小（TIMELINE_ESTIMATE），再按所选范围导出 1080p60 母版 MP4 并校验（v0.9 起默认渲染运镜，--export-motion 0 导出平面画面）
.\build\cmake\Release\mortalsc-cli.exe --timeline-export .\build\test-output\demo_project.mortalsc .\build\test-output\demo_timeline.mp4 --export-range 0.5-2.5 --export-resolution 1080p --export-fps 60 --export-quality master --estimate-only
.\build\cmake\Release\mortalsc-cli.exe --timeline-export .\build\test-output\demo_project.mortalsc .\build\test-output\demo_timeline.mp4 --export-range 0.5-2.5 --export-resolution 1080p --export-fps 60 --export-quality master
.\build\cmake\Release\mortalsc-cli.exe --verify .\build\test-output\demo_timeline.mp4

# v0.8 媒体分析：波形 PNG + CSV 与等距缩略图（首次提取，二次运行命中 .mortalsc\cache 磁盘缓存 fromCache=1）
.\build\cmake\Release\mortalsc-cli.exe --waveform .\build\test-output\demo_1080p60_pip.mp4 --waveform-out .\build\test-output\demo_waveform.png --waveform-csv .\build\test-output\demo_waveform.csv
.\build\cmake\Release\mortalsc-cli.exe --thumbnails .\build\test-output\demo_1080p60_pip.mp4 --thumbnails-out .\build\test-output\demo_thumbnails --thumbnails-count 20 --thumbnails-width 160

# 崩溃恢复：列出未完成会话并恢复（可指定 --recovery-dir 或按单个 sessionId 恢复）
.\build\cmake\Release\mortalsc-cli.exe --recover-list
.\build\cmake\Release\mortalsc-cli.exe --recover-all
.\build\cmake\Release\mortalsc-cli.exe --recover-session <sessionId>
```

> CLI 兼容性说明：原有命令行录制参数、默认单 MP4 输出与既有校验行为保持不变；只有显式传入 `--project` 才生成 `.mortalsc` 工程包，`--record-keys` 默认关闭。桌面客户端默认工程保存由配置项 `projectMode`/`minimalMode` 控制，旧版配置缺少新字段时自动迁移为 `projectMode=true`、`minimalMode=false`、`recordKeysAndHints=false`。v0.8.0 的 `--timeline-*` 编辑命令与桌面时间线编辑器只读写工程包内独立的 `edit_timeline.json`，不改动 `project.json`、轨道文件与既有 `--export-project` / `--preview-frame` 行为；`--timeline-export` 按编辑时间线导出（默认逐帧渲染，单片段恒等条件委托 v0.7 工程导出快速路径），`--export-project` 仍按原轨快速导出。v0.9.0 的 `--timeline-auto-zoom` / `--timeline-motion` / `--timeline-opening` 与桌面运镜编辑同样只读写 `edit_timeline.json`；v0.10.0 引入 schema 3（`scene` 块），v0.11.0 引入 schema 4（`audio` 块），v0.12.0 引入 schema 5（`visual` 块），v0.13.0 升级为 schema 6（在 `audio` 与 `visual` 之上新增增量可选 `subtitles` 块，无字幕且样式默认时省略该块以保持文件精简），v0.14.0 升级为 schema 7（在其上新增可选 `htmlMotion` 块，恒等动效省略该块）；`--timeline-analyze-pauses` / `--timeline-tighten-pauses` / `--timeline-subtitles` / `--timeline-import-srt` / `--timeline-export-srt` / `--timeline-transcribe` 与 v0.11 `--timeline-audio*` / `--export-audio-m4a` / `--sound-synth-render` 及 v0.12 `--timeline-visual` 互相独立校验、不可混用，均只读写 `edit_timeline.json` 且不改录制轨原始字节；v0.14 的 `--timeline-html-motion` / `--html-template-list` / `--html-render` / `--prerender-cache-*` 同样只读写 `edit_timeline.json`（缓存命令只读写本机缓存目录），与上述全部命令双向互斥（任一顺序均退出码 1 且无副作用）；schema 1/2/3/4/5/6 文件打开时自动向后兼容并保留原有 `motion`/`scene`/`audio`/`visual`/`subtitles` 数据后归一化至 schema 7，高于 schema 7 的文件拒绝打开（`SchemaUnsupported`）；`TIMELINE_INFO` 依次包含 `audio*`、`visual*`、`subtitleCues=/subtitleEnabled=/subtitleActive=` 与 `htmlOverlays=/motionClips=/htmlActive=` 字段，`TIMELINE_EXPORT` 依次包含 `visual=`、`audio*=`、`subtitles=/subtitleFrames=` 与 `html=/htmlFrames=/prerenderSegments=/prerenderFrames=` 字段。

## 已知限制（v0.10.0 / v0.11.0 / v0.12.0 / v0.13.0 / v0.14.0）

- **v0.14.0 HTML 动效与预渲染缓存**：
  - **WebView2 运行时**：动效渲染依赖系统 WebView2 运行时（Windows 11 通常自带）；缺失时编辑器与 CLI 不崩溃——预览不绘制动效层并在日志中给出官方安装指引，导出范围含动效时以明确错误中止（不写入任何文件，`--html-render` 退出码 3），应用与 CLI 都不会下载或安装任何组件。CMake 仅从本机 NuGet 缓存探测最新可用的 `microsoft.web.webview2` SDK 并向构建目录生成 `MortalSC.WebView2.props`，`MortalSC.vcxproj` 导入该文件与 `mortal_core.lib` 保持同一 SDK 版本并静态链接 `WebView2LoaderStatic.lib`（不随包分发运行时、不自动下载；本机无缓存 SDK 时自动走降级构建）。
  - **模板与元素编辑**：仅提供 4 个原创模板，不支持导入外部 HTML / 自定义模板；元素编辑限于声明元素（偏移 / 缩放 / 旋转 / 颜色 / 字重 / 隐藏 / 图片替换），不支持关键帧动画、自由绘制或任意样式；多行参数在编辑器中以 `Ctrl+Enter` 提交、JSON / CLI 中以 `\n` 分行（要点列表最多 4 行、代码卡最多 6 行）；CLI 每次调用只编辑一个元素。
  - **章节转场与摄像头槽位**：转场是主轨上的独立 `motion` 片段，插入时会把所在媒体片段一分为二并后移后续片段，删除转场闭合间隙但相邻媒体片段保持分离状态（撤销可恢复）；转场片段期间不解码摄像头画面，因此即便为转场开启 `cameraSlot`，画中画也只在叠加卡下方有媒体片段时显示（编辑器预览以占位显示槽位）。
  - **预览与导出**：预览以 `editorMode=true` 渲染（元素框 / 槽位占位，按预览输出尺寸取图），导出以 `editorMode=false` 按输出分辨率取图；逐帧画面来自同一引擎与同一 `seek(t)`，但缩放与抗锯齿随分辨率不同，不做逐像素比对。
  - **叠加轨道**：最多 2 条叠加轨道，同一轨道允许时间重叠（渲染按 轨道 → 开始时间 → 时长 → ID 排序，后出现者覆盖），不做自动避让；插入 / 删除转场时位于其后的叠加片段按时机同步平移。
  - **预渲染缓存**：复用 = 解码缓存分段后重新编码（二次压缩，画质略低于一次性合成；无损单片段快速路径优先，不受影响）；缓存键覆盖导出分辨率 / 帧率 / 编码 / 画质 / 摄像头与运镜开关、估算宽高与码率、合成器设置、事件文件与源文件指纹，任何视觉输入变化都重新渲染；仅媒体片段 ≥ 10 s 的工程受益，分段 ≤ 30 s 且按帧对齐，区间导出的起点非帧对齐时最多偏移 1 帧；缓存只存视频（音频始终实时混音），LRU 2 GB 配额，残留临时文件在维护时清理；预渲染只在交流电源 + 用户空闲 ≥ 8 s + 编辑器空闲时进行，自动化冒烟模式与工具栏「缓存」关闭时从不调度；工具栏开关关闭后已缓存分段仍保留（键仍有效）。
  - **CLI**：v0.14 命令彼此独占且不能与任何其他命令（含 `--timeline-info`）混用；`--prerender-cache-run` 不要求交流电源 / 空闲，渲染的视频分段与编辑器空闲预渲染共用同一缓存与键。
  - **CI 与本地门禁**：GitHub Actions 按独立步骤运行 `mortal_v014_html_motion_tests.exe`（无 WebView2 SDK / 运行时的构建走 `RuntimeMissing` 降级断言，下限 2204，且不少于 14 组；带 WebView2 SDK 与运行时的运行器走完整断言，2617 项）与 WinUI 应用的 `--smoke-v14` 冒烟步骤（自包含应用在运行器上启动并执行完整流程——录制 2.5 秒区域工程 → 编辑器 → 导出 MP4；GitHub 托管运行器自带 WebView2 运行时，单测按完整断言执行，CI 下限 2204 覆盖无 SDK / 运行时构建走 `RuntimeMissing` 降级路径；但运行器没有硬件 D3D11 设备，录制器以 0x887A0004 无法启动，步骤只在这一精确原因下报告 SKIPPED，其余任何失败仍判为失败）；完整冒烟（真实录制 → HTML 合成 → 导出）由本地门禁脚本真实执行并通过，脚本完整覆盖 v0.14 单测、CLI 正反向用例与 `--smoke-v14`。

- **v0.13.0 声学停顿、双语字幕与语音识别**：
  - **v0.11 混音管线集成**：默认音频提取提供者 `V011MixTimelineAudioSource` 直接通过 v0.11 `AudioMixEngine` 与 `PackageAudioBusSource` 渲染用于声学分析与语音识别的单声道音频（支持麦克风降噪、补录旁白、EBU R128 响度归一化、人声闪避、峰值限幅以及 v0.12 B-Roll 音轨），保留 `LegacyTimelineAudioSource` 与 `SetDefaultTranscriptAudioSource` 钩子以兼容自定义注入。
  - **本机离线语音语言包依赖与隐私合规**：Windows 内置离线识别依赖用户系统已安装的 Windows 语音语言包（如 `zh-CN`、`en-US`）；若系统未安装对应语言包，客户端与 CLI 会明确提示并引导前往 `ms-settings:speech`，不会自动联网下载或捆绑第三方大模型权重。用户可选自配兼容 HTTP 音频转写 API（端点经 `WinHttpCrackUrl` 严格校验，密钥经当前用户 Windows DPAPI 加密保存于 `%USERPROFILE%\.mortalsc\config.json` 的 `speechApiKeyProtected` 字段或通过 `MORTALSC_SPEECH_API_KEY` 环境变量提供，不明文落盘，绝不写入仓库或工程包，错误与 CLI 诊断输出经 `RedactSecretsInText` 自动脱敏，外部上传前需用户显式确认）；字幕排版仅使用 DirectWrite 枚举的本机系统字体，不捆绑第三方字体或模板素材。
  - **CI 与本地门禁**：GitHub Actions 按独立步骤自动执行 `mortal_core_tests.exe`、`mortal_v010_foundation_tests.exe`、`mortal_v012_visual_tests.exe`（下限 1556，且不少于 14 组）与 `mortal_v013_subtitle_tests.exe`（下限 566）与 `mortal_v014_html_motion_tests.exe`（下限 2204，且不少于 14 组），各独立单元步骤均在前面步骤失败后继续执行（`always() && !cancelled()`），一次运行即可看到全部失败套件；本地门禁脚本完整覆盖 `--smoke-v08` 至 `--smoke-v14`。
  - **人工验收重点**：一键收紧气口后的口播节奏自然度（不吞字、不截尾音）、1080p/4K 中英双语字幕排版与动效观感、本机识别建轴与逐句校对顺手度需结合真实口播录制素材进行人工验收。

- **v0.12.0 隐私遮罩与视觉图层**：
  - **遮罩是合成效果而非源文件脱敏**：模糊 / 聚光只在预览与导出时作用于合成画面，源视频帧与 `project.json` 不变；被遮区域在其他时间段或其他导出中仍可能可见。模糊为 CPU 可分离盒式模糊（近似高斯，强度按源尺寸比例限制上限以保证逐帧实时），在极大模糊半径下与真正高斯核的视觉略有差异；遮罩随 Auto-Zoom / 3D 一起变换时按源像素空间计算，边缘为 1 px 抗锯齿，极端透视角度下边缘可能出现 1 px 级别的过渡。隐私遮罩仅支持矩形（可圆角至椭圆），不支持任意多边形 / 追踪式人脸遮罩。
  - **GIF 贴纸仅取首帧**：GIF 以静态图导入（第一帧），不做逐帧播放；贴纸图片复制进工程包后删除片段不会自动清理 `stickers/` 下的文件，需要时请手动删除。
  - **毛玻璃背景的开销**：贴纸毛玻璃每帧回读贴纸下方的画布区域（GPU→CPU 同步），用与隐私遮罩相同的 CPU 盒式模糊（半径按画布高度比例，最大 5%，内部按半径自动降采样）处理后上传并只在贴纸图层内绘制，预览与导出逐帧一致；贴纸面积接近整幅画布或同帧启用多个毛玻璃贴纸时预览帧率会下降，建议配合「流畅」低分辨率预览。
  - **B-Roll 画中画范围**：只能引用工程包媒体区已有的视频源（录制屏幕轨 / 摄像头轨 / 导入的 MP4 或工程），不支持从包外路径直接链接；音量 / 变速只作用于该 B-Roll 自身音轨；B-Roll 解码器按数量上限（默认 6）LRU 复用，超出后重新打开解码器会有短暂寻址；多图层 B-Roll 同时解码显著增加预览 / 导出的 CPU 负载，建议开启「流畅」低分辨率预览。
  - **视觉图层与 v0.8 单视频轨模型**：每个家族（模糊 / 聚光 / B-Roll / 贴纸）各 4 条图层轨道且同层允许重叠（渲染按 轨道 → 开始时间 → 时长 → ID 排序），不支持关键帧插值与图层间转场（全屏章节转场请使用 v0.14 的 HTML 动效转场片段（主轨），双语字幕请使用 v0.13 字幕轨）；贴纸动画仅为入出场预设（11 种），不支持自定义路径。
  - **快速路径**：含视觉图层、HTML 动效或启用字幕的工程导出始终逐帧合成（`fastPath=0`），无视觉图层、动效与字幕时沿用既有快速路径判定；`--export-project` / `--preview-frame` 不渲染视觉图层与字幕（与运镜 / 场景一致）。
  - **schema 兼容**：schema 1/2/3/4/5/6 文件打开时保留原有数据并归一化为 schema 7，保存后写为 schema 7（恒等子对象省略，旧版本布局不变）；高于 schema 7 的文件拒绝打开（`SchemaUnsupported`）。

- **v0.11.0 音频混音、旁白、程序化音效与纯音频导出**：
  - **混音模型与范围**：音频混音作用于 48 kHz 立体声主输出（系统 / 麦克风两条录制总线 + 最多 8 条逻辑轨上的音乐 / 音效 / 旁白片段 + 合成音效），提供总线增益 / 静音、麦克风降噪、闪避、全片响度标准化与峰值软限幅；不提供 VST 等插件加载器、参量 EQ / 压缩器 / 混响等效果器台、多输出总线或环绕声导出。麦克风降噪为 STFT 谱减（2048 点 FFT、64 块滑窗中位数噪声估计），对稳态宽带底噪有效，但会把持续超过约 0.68 s 的平稳单频当作噪声而削弱，可按素材切换 `light / standard / strong` 或关闭。
  - **响度标准化与闪避为静态分析结果**：全片响度增益来自一次整片顺序分析（EBU R128 综合响度），是对整条时间线统一施加的静态增益而非逐段动态压缩；闪避包络由麦克风 / 旁白侧链即时分析得到（512 帧块、线性插值），每次预览 / 导出重新计算、不落盘；响度数值由常驻后台线程分析并按内容指纹缓存（`%USERPROFILE%\.mortalsc\cache\loudness`），音频设置、片段、源文件、运镜缩放、外部视频源或时间线任一变化都会使缓存失效并重新分析。
  - **预览与导出一致性**：编辑器监听、MP4 导出音轨与 `.m4a` 导出共用同一 `AudioMixEngine`，编码前 PCM 逐样本一致（单测比对）；`.m4a` 解码后与预览 PCM 的差异仅来自 AAC 有损编码。监视器播放需要可用的音频输出设备，无设备或 WASAPI 初始化失败时明确提示「音频预览不可用」但不影响编辑与导出。
  - **补录旁白与程序化操作音效**：旁白录制为 48 kHz 立体声 WAV 写入工程包 `audio/`；程序化操作音效全部由纯 C++ 数学合成（无外部采样），打字音仅对齐录制的快捷键组合事件，点击音对齐主屏鼠标按下事件，呼啸音对齐缩放片段起点。
  - **音频导入与引用**：支持 Media Foundation 可解码的 WAV / MP3 / M4A / AAC / FLAC / OGG / WMA 等，统一重采样 / 下混为 48 kHz 立体声；同一条逻辑轨上的片段不可重叠，引用导入记录绝对路径。

- **v0.10.0 画布、背景、样机、摄像头后期与场景预设**：
  - **H.264 4096 px 自动收敛 vs HEVC 保留**：当高分屏（如 4K）叠加画布内边距导致画布边长超过 4096 px 时，选择 H.264 编码器会自动按原始宽高比等比收敛到 `<= 4096` 的偶数尺寸并在导出面板与 CLI 输出中给出提示；如需保留原生超高分辨率，请切换至 HEVC（H.265）编码器（依赖系统可用硬件或软件 HEVC 编码器）。
  - **Windows 系统壁纸只读引用**：系统壁纸选择器仅枚举当前桌面壁纸路径与 Windows 系统主题目录中的已有图片路径，不会复制系统图片进仓库、安装包或工程包；若跨机分享引用了系统壁纸或本地图片/循环视频壁纸的工程，目标机器缺失该路径时会自动回退至纯色背景并给出警告。
  - **轻量美颜范围**：摄像头磨皮与柔和亮肤完全采用自研 D3D11 HLSL 保边双边滤波与柔和肤色提亮曲线（零外部人脸识别 SDK 与 AI 模型），提供自然柔和的实时磨皮提亮，不做人脸关键点瘦脸/大眼/虚拟背景抠像。
  - **矢量样机外框风格**：7 种样机外框全部为 100% 中性现代几何 Direct2D 矢量绘制，不包含任何第三方厂商商标或特定平台专属图标。
  - **性能与人工验收**：同时开启背景模糊、动态流光着色器、循环视频壁纸、矢量样机 + 3D 透视运镜与 HLSL 美颜时，每帧合成负载较纯平面导出明显提升，建议编辑期间保持「流畅」预览；动态流光视觉观感、卡片阴影圆角质感、样机与 3D 透视联动的文字清晰度、磨皮自然度及深浅色/高 DPI 交互细节需结合真实录屏与摄像头素材由 owner 人工验收。

- **v0.9.0 相机运镜（编辑器与导出）**：
  - 运镜作用于屏幕画面及其上源对齐的光标 / 点击叠加（二者一起缩放与 3D 变换），不能只对屏幕轨或单个片段单独运镜；摄像头画中画与按键提示胶囊在运镜之后按画布坐标叠加在最上层，不随缩放 / 3D 倾斜（摄像头画中画只参与开场的元素动画）；缩放片段与 3D 片段各自在同一条轨道内不重叠（3D 片段可叠在缩放片段之上），开场只作用于时间线开头；单视频轨模型（见 v0.8 限制）不变。
  - 自动缩放依赖工程内 `events/mouse.jsonl` 的左键点击：没有点击事件或时间线没有屏幕源时明确提示而不生成；点击坐标经屏幕轨采集区域元数据映射到画面，缺少采集区域元数据的旧工程按屏幕轨尺寸映射（整屏录制结果正确，旧版区域录制可能焦点偏移，此时可拖动锚点手动修正）。聚类按固定 800 ms 间隔与 48 px 死区，快速连点会合并为一段，意图性的「强调某处」仍建议手动调整或新建缩放片段。
  - 运镜质量随 GPU 档位降级：硬件 GPU 在未开启子帧模糊 / 景深时 2× 超采样、开启景深时至多 4 子帧、否则至多 8 子帧并允许景深；软件渲染（WARP，无物理 GPU / 无头环境）无超采样、至多 2 子帧、景深自动关闭（编辑器属性区与 CLI 均给出当前档位提示，`--motion-dof 1` 在软件渲染下导出不含景深）。静止帧的运动模糊自动折叠为单子帧，不增加开销。开启多子帧模糊 / 景深 / 超采样后预览与导出的每帧合成开销上升，4K 长工程导出耗时明显延长；监视器「流畅」低分辨率预览下的运镜观感与导出的全分辨率画面细节略有差异（几何一致）。
  - 3D 姿态（俯仰 / 偏航 / 滚转 ±45°、透视、偏移）通过过扫描保证不露黑边，但大角度 + 强透视会放大源画面边缘（画质略软）；带文字的画面在大角度 3D 下的文字抗锯齿清晰度、运动模糊与景深对文字可读性的影响需由 owner 人工验收，必要时降低姿态 / 透视强度或关闭景深。
  - 自动缩放的节奏舒适度（2.5× 默认倍率、弹簧缓动、末次点击后保持 1.2 s、相邻片段 ≤1.5 s 无缝重聚焦）、开场预设（聚拢 / 侧滑 / 轻 3D）与交错时长的观感、鼠标跟随视差强度（推荐 6°–8°）与暗角 / 景深强度在真实录制素材上的效果需由 owner 人工验收；所有参数均可在属性区或 CLI 调整并实时预览。自动化门禁（`--smoke-v09`、核心单测 v0.9 分组与 CLI 用例）已覆盖 schema-1 兼容加载、自动缩放生成 / 替换、缩放 / 3D / 全局设置 / 开场编辑、复制粘贴与仅粘贴属性、撤销重做、实时编辑合并为单条历史、保存 / 重开往返、运镜预览帧与导出、焦点板（流畅 / 原画画布下 1080p 与 4K 源的归一化可达范围与焦点钳位一致、监视器与缩略图叠加层按面板裁剪、缩略图发起拖拽时各面板按自身尺寸绘制）、关闭释放，以及预览与导出逐帧一致性与过扫描边缘覆盖的像素校验；核心单测另覆盖范围导出起点落在开场区间内时海报仍取时间线首帧、未知 `--motion-*` / `--auto-zoom-*` / `--opening-*` 子参数以退出码 1 拒绝、`--motion-focus` 严格限定 0–1 与无参数的 `--timeline-opening` 拒绝执行。
  - 编辑器实时编辑（滑块、焦点锚点、边缘拖拽）在停止操作 700 ms 后记为一条历史记录；连续不断调节期间 `Ctrl+Z` 会先把当前调节整体记为一条再撤销，不会丢失中间状态。`Ctrl+C` / `Ctrl+V` / `Ctrl+Shift+V` 仅作用于运镜片段（主轨道片段尚无复制粘贴）。
  - v0.8 的 schema-1、v0.9 的 schema-2、v0.10 的 schema-3、v0.11 的 schema-4、v0.12 的 schema-5、v0.13 的 schema-6 与 v0.14 的 schema-7 `edit_timeline.json` 打开时分别按向后兼容规则保留原有数据并补齐默认块（v0.14.0 补齐空 HTML 动效轨道），归一化为当前 schema 7（恒等子对象省略），保存后写为 schema 7；高于 schema 7 的文件被拒绝打开（`SchemaUnsupported`），用更早版本的 MortalSC 打开新工程会按其既有版本保护拒绝，请保留备份。
  - 焦点板的焦点锚点只在当前帧被缩放片段覆盖且无 3D / 开场姿态时可拖动；带 3D / 开场姿态的帧显示姿态标注而非锚点。

- **v0.8.0 三栏时间线编辑器与时间线导出**：
  - 单视频轨线性模型：主时间线仅支持一条主视频轨（屏幕 / 摄像头合成画面 + 导入的外部 MP4 / 工程媒体片段，外部片段的自身音轨随片段一起映射混入），不支持多主视频轨剪辑、图层间转场、文字 / 字幕（计划 v0.13）与关键帧（全屏章节转场自 v0.14.0 起以主轨上的 HTML 动效片段提供，见「HTML 动效编辑」）；独立音频轨编辑与多轨混音（淡入淡出、倍速、闪避、响度标准化等）自 v0.11.0 起由时间线下方的音频轨道行与「音频混音」分组提供（见「音频混音编辑」），视频轨本身仍为单轨；v0.12.0 起可在主轨之外叠加多图层 B-Roll 画中画视频与图片贴纸（各自独立的图层轨道与淡入淡出，B-Roll 自身音轨以独立音量混入系统总线，见上）。
  - 变速仅支持 1×–100× 加速（对数滑块），不支持慢放与倒放；冻结帧与黑场默认插入 1 秒，可在插入后通过分割 / 修剪调整时长。
  - v0.8.0 的监视器播放默认静音（不做编辑监听）；v0.11.0 起播放经 `TimelineAudioSession` 以与导出相同的混音链实时监听（需要可用的音频输出设备，无设备时提示「音频预览不可用」并改用系统时钟继续播放画面）。预览按输出时间逐帧渲染，「流畅」模式为低分辨率，高分辨率 / 多段工程在低配 GPU 上预览帧率可能低于目标帧率。
  - 时间线导出默认逐帧重编码合成（`fastPath=0`），沿用 Media Foundation `IMFSinkWriter` 编码与 v0.7/v0.9/v0.10/v0.12 共享 GPU 帧合成器（NV12 ↔ BGRA 转换 + Direct2D 合成与运镜 / 场景 / 视觉图层 / HTML 动效层管线），4K 长工程导出耗时明显；仅当整个时间线为单个未变速、未修剪、未外部引用且帧率与导出目标一致的主屏源片段，且导出整段全片、原始分辨率、H.264、高画质、自动码率、包含音频与摄像头、无运镜（或 `--export-motion 0`）、场景为恒等、视觉为恒等（v0.12.0）且音频混音为恒等（v0.11.0：无音频片段、合成音效关闭、总线 / 闪避 / 响度 / 限幅均为默认）时，才委托 v0.7 工程导出路径（`fastPath=1`；其中无音频 / 摄像头轨且无后期合成时仍走无损直接复制，否则走 v0.7 混流 / 画中画合成），其余情况逐帧合成导出；机器行 `fastPath=<0|1>` 表示是否走该快速路径，`composited=<0|1>` 表示是否应用后期合成器（v0.9 / v0.10 / v0.12 运镜、场景与视觉图层合成记录在 `motion=` / `scene=` / `visual=` 字段，v0.14 的 HTML 动效层与缓存复用记录在 `html=` / `prerenderSegments=` 字段）；HEVC 依赖硬件或软件 HEVC 编码器，均不可用时明确报错并提示改用 H.264（不静默降级）。
  - 「引用导入」与 `--import-mode reference` 在 `edit_timeline.json` 中记录外部媒体绝对路径（不复制文件），移动 / 重命名原文件后需「重新链接」或 `--timeline-relink`；复制导入会增加工程包体积。
  - v0.6 / v0.7 工程首次打开为单个派生片段（`derivedFromProject=1`），首次保存编辑后 `edit_timeline.json` 成为剪辑事实来源（`derivedFromProject=0`），原 `project.json` 一键直出路径不受影响。
  - 剪辑手感（拖动平移、吸附、缩放、`Alt+点击` 分割位置、`Q`/`W` 修剪）、监视器画面、导出面板、快捷键一览在深浅色主题、多显示器与 100%–175% DPI 下的观感与真实摄像头 / 长工程下的预览流畅度需由 owner 人工验收；自动化门禁（`--smoke-v08`、CLI `[3i/4]` 用例与核心单测）已覆盖打开 / 预览首帧 / 编辑 / 撤销重做 / 播放 / 缓存 / 保存 / 整段与范围导出 / 导入 / 重链 / 取消清理 / 布局持久化与重置 / 预览模式切换 / 关闭释放。
  - **媒体分析缓存（波形 / 缩略图）的读取超时与退出**：缓存只有一条后台工作线程；每次解码读取都经异步 Source Reader 限时等待——取消在约 50 ms 内生效，单次读取超过 10 秒未返回则放弃该读取器并重建（波形从头重新解码，缩略图重新定位到当前目标），最多重建 2 次后仍超时则该次提取以「解码超时」失败并在媒体区显示为波形 / 缩略图失败（不写入半成品缓存）。缓存析构时队列中的任务全部以取消完成（回调始终在工作线程上执行，`CancelAllAsync()` 也不在调用方线程内联执行任何回调），最多等待工作线程 5 秒，超时则分离线程，进程退出不会被卡住的读取器阻塞。尚未覆盖：磁盘 I/O 本身不设超时（位于不可用网络共享上的媒体可能让对应任务在 I/O 返回前一直处于加载中，但进程仍可正常退出）；超时 / 重建 / 取消 / 析构路径由核心单测中的可控「停滞读取」用例覆盖，真实挂起的解码器或网络盘仍需结合实际环境人工验收。v0.9.0 另修复缩略图提取的间歇失败：异步 Source Reader 偶发在没有进行中的读取时仍拒绝定位（`MF_E_INVALIDREQUEST`，表现为「视频定位失败」），现在定位被拒后会按有界退避重试（25 / 50 / 100 / 200 / 200 ms，第 3 / 5 次尝试前重建读取器，退避等待期间轮询取消标志、取消后在一个 50 ms 步长内以「已取消」返回），仍被拒时才按原错误报告；该路径由单测中的确定性「拒绝定位」用例（含退避期间取消）覆盖。
  - **软件编码器环境下 v0.8 预览 / 时间线导出的帧选择落后一帧**：无硬件 H.264 编码器的机器上，Media Foundation 软件编码器把文件首帧的时间戳记为一帧时长之后而非 0。v0.8 预览与时间线导出按原始时间戳选帧（不晚于目标时间的最新帧，目标早于首帧时显示首帧），对这类源会比名义时间线落后一帧（首帧重复一次、末帧不出现）；v0.6 / v0.7 一键直出按解码顺序透传帧，画面与名义时间线一致。摄像头画中画在两条路径上都与所属画面帧保持同步（目标时间落在首帧之前时始终显示首帧，回跳到源时间 0 不再残留跳转前的帧）。核心单测 cam_seek 按文件时间戳原点自适应校验两条路径。

- **v0.7 后期光标、点击动效与按键胶囊**：
  - 所有矢量光标形态均采用 Direct2D 代码几何路径自绘（零外部图标资产与第三方字体），覆盖箭头、手型点击、文本 I-Beam、十字准星、抓手、禁用、触控圆点及常见缩放/等待/帮助形态；第三方应用的自定义非标准光标（`shapeId=99`）在自动模式下会安全回退为高清矢量箭头，用户也可手动统一指定形态或彻底隐藏。
  - **旧版 v0.6 工程兼容**：旧版 v0.6 工程未记录屏幕轨采集区域元数据（`captureOriginX/Y`、`captureWidth/Height`）且工程清单不含 `compositor` 块；此类工程在预览、导出、CLI `--project-info` 与桌面客户端均默认关闭后期光标与点击特效并显示明确提示，以避免区域、多屏或缩放录制产生坐标偏移；重命名、崩溃恢复、派生音频工程等自动保存只回写其他字段、不会写入 `compositor` 块，因此默认关闭状态在多次保存/重开后保持不变。如确认素材为主屏全屏且希望启用，可在桌面端后期面板手动打开开关（启用即显式保存 `compositor` 块，重命名/重开仍保持启用），或在 CLI 中显式传入 `--cursor-render 1` / `--click-effect ripple` 等覆盖参数（开启后仍会保留偏移提醒并按屏幕轨分辨率保守映射）。新 v0.7 录制工程自创建起即持久化 `compositor` 块，不受此兼容规则影响。
  - 若打开旧版工程或单 MP4 转换的屏幕轨且清单标明 `cursorMode="baked"`（源视频已包含硬件光标），预览与导出默认跳过后期矢量光标并给出可见警告以避免重影；如需强制叠加可通过 CLI `--force-cursor-on-baked 1` 显式覆盖。
  - **导出性能与像素一致性说明**：导出阶段启用后期叠加时对每帧执行 NV12 ↔ BGRA 转换与 GPU Direct2D 合成（本机硬件 GPU 实测 1080p 单帧平均约 11.9 ms，约 84 FPS 处理余量；4K60 场景下转换与回读开销会显著上升，后续将探索 GPU NV12 表面直通以进一步提速）。预览/导出像素一致性单测在有损 H.264 编码后比对均值误差（本机实测 `meanChannelDiff ≈ 0.29`），不同 GPU/WARP/编码器环境下量化误差可能略有波动。
  - 实时合成预览由单后台工作线程渲染单帧 GPU 合成，预览会话（`ProjectPreviewSession`）持有与导出相同的软件 NV12 解码路径的持久 MF Source Reader：前向拖拽按顺序读取不 seek，短回退与参数调节由最近帧环形缓存（≤ 64 MiB，1080p 约 21 帧）直接命中、不触碰解码器，仅大跳转（前向超过 1 s 或回退超出缓存窗口）才 seek，片尾回退取帧始终成功；UI 侧拖拽/滑块事件按 33 ms 节流（首个事件立即触发、尾随事件必达、不中断进行中的渲染）并以「最新者胜」合并排队请求。本机实测 1080p60 工程前向拖拽单帧由约 0.9–1.1 s 降至约 13 ms，同时间点参数调节约 5 ms，大跳转约 0.1–0.2 s，2560×1600 工程前向拖拽约 20 ms；v0.8.0 已在三栏时间线编辑器中引入按输出时间逐帧渲染的播放 / 逐帧步进预览（`TimelinePreviewSession`，与时间线导出共用同一套源时间映射、取帧与合成管线；监视器默认静音）。
  - 鼠标运动顺滑手感、4 种点击动效（涟漪扩散、柔和光晕、弹性双环、聚焦微闪）视觉质感、快捷键与「正在输入...」胶囊在深浅色界面上的可读性及多显示器/高 DPI 真实交互体验需由 owner 人工验收；自动化门禁已覆盖零相位对称性、点击锚点零偏差与 8 ms 快速连点防叠加、40 分钟 240 Hz 预计算耗时/内存/取消、旧 v0.6 工程兼容、GPU 共享合成器像素校验、导出抽帧像素存在与静止淡出验证，以及预览帧与导出帧像素级一致性比对。

- 桌面工程模式支持独立摄像头视频轨（`tracks/camera.mp4`）：录制时与屏幕轨共用时间轴并单独编码，manifest 注册 `camera` 轨及 `pipPosition`/`pipSize`/`pipMirror` 布局字段；无摄像头或摄像头初始化/写入失败时发出警告并降级为纯屏幕录制，录制过程不受影响。自动化门禁覆盖摄像头轨清单、PiP 合成边界/奇数坐标/负 stride/镜像单测，以及真实摄像头 CLI 工程录制 → 直出 PiP 导出 → `--verify` → 抽帧；真实摄像头采集画质、长时音画对齐、PiP 观感与多摄像头/热插拔场景仍需在带真实摄像头的机器上由 owner 人工验收。
- `.mortalsc` 工程的“一键直出 MP4”在仅含屏幕轨且无摄像头轨时走无损直接复制路径；包含系统音/麦克风轨时按 `TrackClockModel` 反向映射（`track=(ref-offset)/scale`，与录制端真实 QPC 起始偏移/标定比例方向一致）混流为 AAC 48 kHz 立体声，`WavPcmReader` 支持非 44 字节头、`WAVE_FORMAT_EXTENSIBLE`、`data` 先于 `fmt `、`JUNK`/`LIST`/`BEXT`/`fact` 等常见 chunk、8/16/24/32-bit PCM 与 float32、单声道/多声道与非 48 kHz 输入（统一重采样/下混为 48 kHz 立体声，并保证边界/缓存命中读取与耗尽补静音无阶梯错帧）；含摄像头轨时以清单布局将摄像头画面合成矩形画中画（按 2×2 色度块边界检查合成，支持镜像与越界裁剪）叠加到干净屏幕轨。空音频轨导出时明确警告并降级为无音轨输出，不静默丢音；摄像头轨缺失/禁用/无法解码时给出明确警告并按可用轨道降级；导出先在临时暂存文件上完成并封口（逐轨写入正确时长，容器总时长为音/视频轨较大值，尾部有效且在 0.15 秒容差内的 `mfra` 保留、结构无效或过期索引移除），成功后再原子替换目标文件；后台线程导出提供真实百分比进度与协作式取消，取消/切换工程/关闭窗口会取消任务、有限等待并清理本次生成的输出与带任务标识的 `.partial.mp4`（不删除导出前已存在的目标文件）。自动化 `--smoke-v06`（失败时返回非零进程退出码并输出 `SMOKE_V06_FAILED` 原因）使用合成 440 Hz 音频验证 AAC 波形/频率/峰值/分段方差、音频轨时长偏差、进度 100%、取消清理与合成恢复导出；强制结束恢复用例校验恢复音频内容合理性与容器/逐轨时长一致。`sourceTimeScale` 仅反映录制端由 QPC 测得的设备消费帧数与活动时长的比值（限定 0.98–1.02，短时回退 1.0），无法测量音频设备晶振相对 QPC 的长时真实漂移；真实音频素材、非 48 kHz 设备、20 分钟以上唇音同步漂移与第三方播放器兼容仍需人工验收。
- 快捷键与鼠标事件采集通过 `GetGUIThreadInfo` + 焦点子窗口父链 `GWL_STYLE` `ES_PASSWORD` 检查、UI Automation `IsPassword` 检查与非默认安全桌面检测实现失败关闭（查询失败/异常一律按不确定密码语境抑制）；提权窗口、UIPI 隔离环境、部分自绘/游戏输入及输入法组合场景仍可能无法获取安全上下文而直接抑制记录；真实密码对话框、UAC 安全桌面、多显示器/高 DPI 与输入法场景需人工验收。事件轨只记录组合键与时间戳，绝不记录输入文字。
- 崩溃恢复依赖每 500 ms 心跳日志与 1 秒 fMP4 分片：强断电/强制结束最多可能丢失最后一个未完成分片与最近一个心跳窗口的统计信息，恢复后的工程时长以日志活动时长与保留的完整分片为准；恢复/导出前会修补未封口 WAV 头并统一容器时长（逐轨写入真实音频/视频时长，容器时长为两者较大值；保留尾部有效且在 0.15 秒容差内的 `mfra`，仅移除结构无效或过期的索引）。恢复日志路径限于恢复目录与同名 `.partial` 暂存约束，损坏日志产生可见诊断并标记失败（schema 非法或 JSON 损坏的日志保持原状以便排查，不会被自动覆盖）。极端断电、磁盘写满、文件系统损坏、导出取消/覆盖时磁盘写满的原子性失败清理与多次连续崩溃场景需人工结合真实硬件验收。`--recover-all` 只要任一 journal 恢复失败即返回退出码 1，但其余成功会话仍会保留并逐行输出 `RECOVERY_RESULT`，脚本需按行解析。
- 录制库 5 秒撤销删除在超时后尝试移交回收站；若回收站不可用则按清理流程移除暂存条目，应用退出与下次启动时会清理过期的 `.mortalsc_undo_*` 暂存条目；正式删除前仍建议确认重要工程已备份。
- `mortalsc-cli.exe` 未嵌入 PE 版本资源（FileVersion/ProductVersion 为空），安装包与桌面 `MortalSC.exe` 为 0.14.0；不影响功能，但部分文件属性工具不会显示 CLI 版本。
- 摄像头实时预览当前每帧执行一次 CPU 全量拷贝并在 UI 线程重绘，高分辨率/高帧率下仍有优化空间（后续迁移到 GPU 纹理直通与局部更新）。
- 现有整屏 WGC 捕获在 `--fps 30` 下仍按约 60 fps 接收输入帧，导致 `--verify` 中 `NominalFPS` 与 `EffectiveFPS` 与目标帧率存在偏差；编码实际按目标帧率写入，后续统一输入帧节流与时间戳策略。
- 自定义分辨率仅做基础边界校验，极端大分辨率依赖编码器/系统资源自行失败并返回错误，尚未设置更严格的自定义上限。
- 单应用独立音频依赖 WASAPI Process Loopback，仅支持 Windows 11 或 Windows Server 2022 及以上；旧版系统或进程回环激活/初始化/启动失败时会明确警告并回退为采集全部系统声音（`LoopbackStatus=fallback (system loopback)` 与 `FallbackReason`）。鼠标/键盘全局热键与目标应用退出后的成片听感仍需在真实多应用并发场景下进行人工验收。
- 提词器语音跟随仅调用 Windows 自带离线识别，需要系统已安装对应识别语言包；未安装、初始化失败、6 秒内启动超时或 8 秒内无匹配时会明确提示并自动降级为按速度滚动。真实环境下的中文连续识别准确度与降级提示仍需人工验收；备忘记事/提词的显示效果与防自录需在真实多显示器/高 DPI 场景下人工验收。
- 防干扰桌面中的“自动隐藏任务栏”为实验性功能，不同 Windows 版本与多任务栏配置下表现可能不同；异常退出恢复机制（含恢复失败保留标记重试）需结合强退场景人工验收。
- 本机构建的应用与安装包未进行 Authenticode 代码签名，对外分发前需配置代码签名；Inno Setup 商业分发许可需按发布场景确认。

## 许可证

本项目采用 MIT License，版权与许可全文见根目录 [`LICENSE`](LICENSE)。
