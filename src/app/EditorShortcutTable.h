#pragma once

// ---------------------------------------------------------------------------
// Editor shortcut cheatsheet rows shared by the timeline editor overlay and the
// Settings › Hotkey cheatsheet page. Raw zh literals: localized at use time so a
// language hot switch never serves strings cached in another language.
// `group == nullptr` continues the previous group.
// ---------------------------------------------------------------------------
#include <cstddef>

namespace mortalsc::ui
{
    struct EditorShortcutRow
    {
        const wchar_t* group;
        const wchar_t* keys;
        const wchar_t* desc;
    };

    inline constexpr EditorShortcutRow kEditorShortcutRows[] =
    {
        { L"播放", L"Space", L"播放 / 暂停" },
        { nullptr, L"← / →", L"上一帧 / 下一帧" },
        { nullptr, L"Shift+← / Shift+→", L"后退 / 前进 5 帧" },
        { nullptr, L"Home / End", L"跳到开头 / 结尾" },
        { L"编辑", L"S", L"在播放头分割片段" },
        { nullptr, L"Alt+点击片段", L"在点击位置分割" },
        { nullptr, L"Q / W", L"波纹修剪播放头之前 / 之后" },
        { nullptr, L"D / Delete", L"删除所选片段（后续前移）；选中运镜片段时删除该运镜片段" },
        { nullptr, L"F", L"插入冻结帧" },
        { nullptr, L"B", L"插入黑场" },
        { nullptr, L"M / 双击标尺", L"添加 / 移除标记" },
        { nullptr, L"悬停切口处", L"合并相邻同源片段" },
        { L"运镜", L"Ctrl+C", L"复制选中的缩放 / 3D 运镜片段" },
        { nullptr, L"Ctrl+V", L"粘贴运镜片段：粘到所选同类片段之后，否则到播放头；位置被占用时顺延到空位" },
        { nullptr, L"Ctrl+Shift+V", L"仅粘贴运镜属性（缩放 / 焦点 / 缓动等），保留目标片段的时机" },
        { nullptr, L"点击 / 拖拽缩放、3D 轨道空白处", L"新建运镜片段（拖拽定义时机）" },
        { nullptr, L"拖动运镜片段边缘", L"调整运镜开始 / 结束时机（可撤销）" },
        { nullptr, L"拖动监视器焦点标记", L"调整缩放焦点（边界安全区内）" },
        { L"音频", L"点击音频片段", L"选择音乐 / 音效 / 旁白片段（Ctrl 切换）" },
        { nullptr, L"Alt+点击音频片段", L"在点击位置分割音频片段" },
        { nullptr, L"D / Delete", L"选中音频片段时删除该片段" },
        { nullptr, L"旁白录制中：Space", L"停止并把旁白落到播放头处的旁白轨" },
        { nullptr, L"旁白录制中：Esc", L"放弃本次旁白录制" },
        { L"视觉图层", L"点击 / 拖拽隐私・视觉轨道空白处", L"新建模糊遮罩（隐私轨）或 B-Roll 画中画（视觉轨）" },
        { nullptr, L"拖动监视器中的图层框", L"移动选中的模糊 / 聚光 / B-Roll / 贴纸；拖边手柄调整大小，自动吸附画布中心与边缘" },
        { nullptr, L"Alt+拖动图层框", L"跳过画布吸附（不吸附中心 / 边缘 / 其他图层）" },
        { nullptr, L"属性区「上移 / 下移」", L"改变选中图层的层台（越上越靠前）" },
        { nullptr, L"D / Delete", L"选中视觉图层时删除该图层" },
        { L"历史", L"Ctrl+Z", L"撤销" },
        { nullptr, L"Ctrl+Y / Ctrl+Shift+Z", L"重做" },
        { L"视图", L"+ / - / 滚轮", L"放大 / 缩小时间线" },
        { nullptr, L"Ctrl+0", L"适应整个时间线" },
        { nullptr, L"Shift+滚轮 / 中键拖动", L"平移时间线" },
        { L"面板", L"Ctrl+E", L"导出面板" },
        { nullptr, L"Alt+X", L"导出所选范围" },
        { nullptr, L"Ctrl+S", L"保存时间线" },
        { nullptr, L"Ctrl+/", L"快捷键一览" },
        { L"智能助手", L"Ctrl+K", L"快捷指令栏：输入一句话，助手在后台逐步执行工具并记录步骤（v0.15）" },
        { nullptr, L"本轮记录·撤销本轮", L"一次助手回合 = 一个历史快照，一键还原（Ctrl+Z 也只需一次）" },
        { nullptr, L"Esc", L"关闭浮层" },
    };
    inline constexpr size_t kEditorShortcutRowCount = std::size(kEditorShortcutRows);
} // namespace mortalsc::ui
