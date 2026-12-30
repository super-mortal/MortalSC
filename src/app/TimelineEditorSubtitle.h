#pragma once

// ---------------------------------------------------------------------------
// v0.13 字幕与气口剪辑工作台 shared UI types & pure helpers.
// Included by TimelineEditorWindow.h (header-only; keeps MortalSC.vcxproj lean).
// ---------------------------------------------------------------------------

#include "TimelineEditorCommon.h"
#include "mortalsc/acoustic_pause.h"
#include "mortalsc/speech_transcriber.h"
#include "mortalsc/subtitle_track.h"

#include <string>
#include <vector>

namespace mortalsc::ui
{
    namespace te_sub
    {
        inline std::wstring CueLabel(const SubtitleCue& cue)
        {
            std::string txt = !cue.primaryText.empty() ? cue.primaryText : cue.secondaryText;
            if (txt.empty()) txt = cue.id;
            return mortalsc::Utf8ToWide(txt);
        }

        inline std::wstring FormatPauseSummaryText(const AcousticPauseReport& rep, const PauseTightenPlan& plan)
        {
            if (rep.pauses.empty())
            {
                return TrSource(L"未检测到 ≥ 0.35 秒的静音停顿。");
            }
            wchar_t buf[256]{};
            swprintf_s(buf, TrSource(L"检测到 %zu 处停顿（总计 %.2f s），保留两侧换气余量后可收紧 %zu 处、节省 %.2f s（底噪 %.1f dBFS / 阈值 %.1f dBFS）").c_str(),
                rep.pauses.size(),
                static_cast<double>(rep.totalPauseDuration100ns) / 1e7,
                plan.cuts.size(),
                static_cast<double>(plan.totalRemoved100ns) / 1e7,
                rep.noiseFloorDbfs,
                rep.effectiveThresholdDbfs);
            return buf;
        }

        inline bool PickSrtOpenFileUtf8(HWND owner, std::string& outPath)
        {
            outPath.clear();
            winrt::com_ptr<IFileOpenDialog> dlg;
            HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.put()));
            if (FAILED(hr) || !dlg) return false;
            DWORD opts = 0;
            if (SUCCEEDED(dlg->GetOptions(&opts)))
            {
                dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
            }
            const std::wstring specLabel0 = TrSource(L"SRT 字幕文件 (*.srt)");
            const std::wstring specLabel1 = TrSource(L"所有文件 (*.*)");
            const COMDLG_FILTERSPEC spec[] = {
                { specLabel0.c_str(), L"*.srt" },
                { specLabel1.c_str(), L"*.*" },
            };
            dlg->SetFileTypes(2, spec);
            dlg->SetTitle(TrSource(L"导入 SRT 字幕文件").c_str());
            if (SUCCEEDED(dlg->Show(owner)))
            {
                winrt::com_ptr<IShellItem> item;
                if (SUCCEEDED(dlg->GetResult(item.put())) && item)
                {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path)
                    {
                        outPath = mortalsc::WideToUtf8(path);
                        CoTaskMemFree(path);
                        return !outPath.empty();
                    }
                }
            }
            return false;
        }

        inline bool PickSrtSaveFileUtf8(HWND owner, const std::wstring& defaultName, std::string& outPath)
        {
            outPath.clear();
            winrt::com_ptr<IFileSaveDialog> dlg;
            HRESULT hr = CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.put()));
            if (FAILED(hr) || !dlg) return false;
            DWORD opts = 0;
            if (SUCCEEDED(dlg->GetOptions(&opts)))
            {
                dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_OVERWRITEPROMPT);
            }
            const std::wstring specLabel0 = TrSource(L"SRT 字幕文件 (*.srt)");
            const COMDLG_FILTERSPEC spec[] = {
                { specLabel0.c_str(), L"*.srt" },
            };
            dlg->SetFileTypes(1, spec);
            dlg->SetDefaultExtension(L"srt");
            dlg->SetTitle(TrSource(L"导出 SRT 字幕文件").c_str());
            if (!defaultName.empty()) dlg->SetFileName(defaultName.c_str());
            if (SUCCEEDED(dlg->Show(owner)))
            {
                winrt::com_ptr<IShellItem> item;
                if (SUCCEEDED(dlg->GetResult(item.put())) && item)
                {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path)
                    {
                        outPath = mortalsc::WideToUtf8(path);
                        CoTaskMemFree(path);
                        return !outPath.empty();
                    }
                }
            }
            return false;
        }
    } // namespace te_sub

    // Left pane: sentence-by-sentence bilingual subtitle proofreading workbench +
    // acoustic pause tightening + compliant speech recognition controls.
    struct SubtitleWorkbenchUi
    {
        te::ctl::Grid root{ nullptr };
        te::ctl::Button tabMediaBtn{ nullptr };
        te::ctl::Button tabSubBtn{ nullptr };
        te::ctl::Button tabAiBtn{ nullptr };        // v0.15 third tab (智能助手)
        te::ctl::ScrollViewer mediaScroll{ nullptr };
        te::ctl::ScrollViewer subScroll{ nullptr };

        // Guidance & acoustic pause controls
        te::ctl::TextBlock guideText{ nullptr };
        te::ctl::ComboBox audioScopeCombo{ nullptr };
        te::ctl::ComboBox padFramesCombo{ nullptr };
        te::ctl::Button analyzePausesBtn{ nullptr };
        te::ctl::Button tightenPausesBtn{ nullptr };
        te::ctl::TextBlock pauseStatusText{ nullptr };

        // Speech recognition controls
        te::ctl::ComboBox channelCombo{ nullptr };
        te::ctl::ComboBox langCombo{ nullptr };
        te::ctl::CheckBox filterFillersCheck{ nullptr };
        te::ctl::Button transcribeBtn{ nullptr };
        te::ctl::Button openSpeechSettingsBtn{ nullptr };
        te::ctl::TextBlock speechStatusText{ nullptr };
        te::ctl::StackPanel apiConfigBox{ nullptr };
        te::ctl::TextBox apiUrlBox{ nullptr };
        te::ctl::TextBox apiModelBox{ nullptr };
        te::ctl::PasswordBox apiKeyBox{ nullptr };
        te::ctl::Button saveApiConfigBtn{ nullptr };

        // Background job progress & cooperative cancel controls
        te::ctl::StackPanel subJobBox{ nullptr };
        te::ctl::ProgressBar subJobProgress{ nullptr };
        te::ctl::TextBlock subJobText{ nullptr };
        te::ctl::Button cancelSubJobBtn{ nullptr };

        // SRT & cue controls
        te::ctl::ComboBox srtSlotCombo{ nullptr };
        te::ctl::Button importSrtBtn{ nullptr };
        te::ctl::Button exportSrtBtn{ nullptr };
        te::ctl::Button addCueBtn{ nullptr };
        te::ctl::TextBlock cueCountText{ nullptr };
        te::ctl::StackPanel cueList{ nullptr };
    };

    // Right inspector: bilingual subtitle style inspector (font scale, bottom
    // margin, text colors, backdrop opacity, local fonts, bold, bilingual
    // visibility, entrance animation & holdToNext).
    struct SubtitleInspectorUi
    {
        te::ctl::StackPanel section{ nullptr };
        te::ctl::CheckBox enabledCheck{ nullptr };
        te::ctl::ComboBox bilingualCombo{ nullptr };
        te::ctl::CheckBox showPrimaryCheck{ nullptr };
        te::ctl::CheckBox showSecondaryCheck{ nullptr };
        te::ctl::ComboBox fontCombo{ nullptr };
        te::ctl::CheckBox boldCheck{ nullptr };
        te::ctl::Slider fontScaleSlider{ nullptr };
        te::ctl::TextBlock fontScaleText{ nullptr };
        te::ctl::Slider bottomMarginSlider{ nullptr };
        te::ctl::TextBlock bottomMarginText{ nullptr };
        te::ctl::TextBox primaryColorBox{ nullptr };
        te::ctl::TextBox secondaryColorBox{ nullptr };
        te::ctl::Slider backdropOpacitySlider{ nullptr };
        te::ctl::TextBlock backdropOpacityText{ nullptr };
        te::ctl::ComboBox animCombo{ nullptr };
        te::ctl::Slider animMsSlider{ nullptr };
        te::ctl::TextBlock animMsText{ nullptr };
        te::ctl::CheckBox holdToNextCheck{ nullptr };
        te::ctl::TextBlock selectedCueText{ nullptr };
        te::ctl::CheckBox lockCueCheck{ nullptr };
        te::ctl::Button snapSilenceBtn{ nullptr };
        te::ctl::Button splitCueBtn{ nullptr };
        te::ctl::Button deleteCueBtn{ nullptr };
    };

} // namespace mortalsc::ui
