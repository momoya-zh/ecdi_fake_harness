// ============================================================
// 文件路径可点 + 只读预览（P4 Phase I，2026-10-26）
// ------------------------------------------------------------
// 规格住在 docs/P4-gui-usability-plan.md §11。两处与 §11 原文的偏差（均经用户确认）：
//   ① 入口：§11 原文「把标题按钮的点击绑到预览」不可行——标题按钮点击已被
//      折叠占用（BindCollapsible → ToggleRow，AppTranscript.cpp）。改为标题旁
//      小按钮「⤢」，仅当标题文本匹配路径形态时创建（AppTranscript.cpp 构建）。
//   ② Esc 关闭（§11 未提，用户拍板加）——HandleGlobalKeyDown 的 Esc 链最前。
// 「在资源管理器中显示」是本仓**首个 shell 调用**（2026-10-25 核实此前无
//   ShellExecuteW 先例）；探针只断言路径/参数构造，不真开 shell（有副作用）。
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "ImageUtil.h"
#include "ThemeUsing.h"
#include "UiKit.h"
#include "ECDI/Decode/ImageDecoder.h"

#include "ECDI/Layout/HorizontalLayout.h"
#include "ECDI/Layout/VerticalLayout.h"
#include "ECDI/Platform/PlatformWindow.h"   // SetClipboardText（复制路径按钮）
#include "ECDI/Theme/PanelStyle.h"
#include "ECDI/Widget/Button.h"
#include "ECDI/Widget/Label.h"
#include "ECDI/Widget/Panel.h"
#include "ECDI/Widget/ScrollView.h"

using harness::internal::ApplyCompactScrollBars;
using harness::internal::kProbeBg;
using harness::internal::kProbeInk;
using harness::internal::PathToUtf8;
using harness::internal::Pick;
using harness::internal::WideFromUtf8Path;

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>   // ShellExecuteW
#include <shellapi.h>  // ShellExecuteW（windows.h 不自带，LEAN_AND_MEAN 更不会）

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <regex>
#include <sstream>

namespace {

// §11 起步集（正则放常量）：`[\w./-]+\.(go|cpp|py|md|json|jsonl|html|h)`。
// 实现要点（探针 regex-cases 相逐条钉死）：
//   · 交替序 **长扩展在前**（jsonl 先于 json）——否则 `output.jsonl` 贪婪回溯
//     会截成 `output.json`（首版实测）；
//   · 扩展名后跟 `\b` 词边界——`a.json` 后再跟字母的串不允许借尾巴命中；
//   · 惰性主体 `+?` 让匹配从最早可成功点开始，`https://x/a.md` 一类 URL 会带出
//     `//` 前缀 ⇒ 结果统一剥前导 `/`（见函数尾）。
// 已知边界（v1 接受）：`foo.src/main.go` 一类复合串会整段匹配——后续 IO 校验
//   （workspace 内 + 存在性）会把误报挡成 notice，不产生越权读。
const std::regex& PathPattern() {
    static const std::regex pattern(
        "[\\w./\\-]+?\\.(?:jsonl|html|json|jpeg|webp|cpp|png|jpg|gif|bmp|go|py|md|h)\\b");
    return pattern;
}

// IO 纪律（§11）：字节上限 ~512KB；行数上限 2000（一次性 wrap 布局是已知
// 近似 O(n^1.5)，万行 Label 列表会让预览打开变成一次卡顿——双闸各自出 notice）。
constexpr size_t kPreviewMaxBytes = 512 * 1024;
constexpr size_t kPreviewMaxLines = 2000;

int DisplayCols(const std::string& text) {
    int cols = 0;
    for (size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '\t') {
            cols += 4;
            ++i;
            continue;
        }
        const size_t len = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        cols += (len == 1) ? 1 : 2;
        i += std::min(len, text.size() - i);
    }
    return cols;
}

int MeasureTextW(ECDI::Window* win, const ECDI::Font& font, const std::string& text) {
    if (win) {
        return static_cast<int>(win->GetTextMeasurer().MeasureText(font, text).width + 0.999f);
    }
    return DisplayCols(text) * 7;
}

}  // namespace

// ── 判定：文本里抽第一个路径形态匹配 ─────────────────────────────
// 探针与卡片头构建共用这一个函数——「判据只有一份实现」（同 ToggleRow 纪律）。
std::string HarnessApp::PreviewPathFromText(const std::string& text) {
    std::smatch m;
    if (!std::regex_search(text, m, PathPattern())) return {};
    std::string hit = m.str(0);
    // URL 形态（`https://x/a.md`）会带 `//` 前缀：剥掉（真实相对路径不以 / 开头
    // ——workspace 纪律下根相对路径本来就不该是绝对根）。
    size_t pos = 0;
    while (pos < hit.size() && (hit[pos] == '/' || hit[pos] == '\\')) ++pos;
    return hit.substr(pos);
}

// ── 打开预览：IO 纪律全过 ⇒ 读行 + 开面板；任何一步不过 ⇒ m_previewError
//    落因，面板**仍然打开**（体内显示 notice——不静默，探针好断言）。
bool HarnessApp::OpenPreview(const std::string& rawPath) {
    namespace fs = std::filesystem;
    m_previewMode = PreviewMode::File;
    m_pendingRollbackConfirmTurn = 0;
    m_previewError.clear();
    m_previewLines.clear();
    m_previewTruncated = false;
    m_previewIsImage = false;
    m_previewImage = {};
    m_previewImageOrigW = 0;
    m_previewImageOrigH = 0;
    m_previewPath = rawPath;

    auto showPreview = [&]() {
        if (m_hud.previewSv) {
            m_hud.previewSv->SetContentOffset(0, 0);
        }
        if (!m_previewOpen) {
            SetPreviewVisible(true);
        } else {
            LayoutPreviewOverlay();
            RebuildPreviewContent();
            LayoutPreviewOverlay();
            Relayout();
            RequestRepaint();
        }
    };

    // ① 只允许当前会话 workspace（core 确认过的规范化路径，协议 §3.9）之下。
    if (!m_sess || m_sess->workspacePath.empty()) {
        m_previewError = "无工作区：预览只读 core 确认过的路径之下";
        showPreview();
        return false;
    }
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(WideFromUtf8Path(m_sess->workspacePath), ec);
    if (ec) {
        m_previewError = "工作区路径无法解析";
        showPreview();
        return false;
    }
    fs::path target = WideFromUtf8Path(rawPath);
    if (!target.is_absolute()) target = root / target;   // 相对路径按 workspace 根拼接
    const fs::path canon = fs::weakly_canonical(target, ec);
    if (ec) {
        m_previewError = "路径无法解析：" + rawPath;
        showPreview();
        return false;
    }
    // ② weakly_canonical 必须仍在 workspace 之内（防 `..` 逃逸）。
    std::wstring rootStr = root.wstring();
    while (!rootStr.empty() && (rootStr.back() == L'\\' || rootStr.back() == L'/')) {
        rootStr.pop_back();
    }
    const std::wstring& canonStr = canon.wstring();
    const bool inside =
        canonStr == rootStr ||
        (canonStr.rfind(rootStr, 0) == 0 &&
         (canonStr[rootStr.size()] == L'\\' || canonStr[rootStr.size()] == L'/'));
    if (!inside) {
        m_previewError = "路径越出工作区，拒绝读取";
        showPreview();
        return false;
    }
    if (!fs::exists(canon, ec) || !fs::is_regular_file(canon, ec)) {
        m_previewError = "文件不存在或不是常规文件";
        showPreview();
        return false;
    }
    const uintmax_t size = fs::file_size(canon, ec);
    if (ec) {
        m_previewError = "文件大小不可读";
        showPreview();
        return false;
    }

    if (harness::img::IsImageExtension(PathToUtf8(canon.extension()))) {
        constexpr uintmax_t kMaxPreviewImageBytes = 20 * 1024 * 1024;
        if (size == 0 || size > kMaxPreviewImageBytes) {
            m_previewError = "图片为空或超过 20MB 预览上限";
            showPreview();
            return false;
        }
        const std::string canonUtf8 = PathToUtf8(canon);
        std::string imgErr;
        const ECDI::Image decoded = harness::img::DecodeImageFileSafe(
            canon, kMaxPreviewImageBytes, harness::img::kMaxImagePixels, imgErr);
        if (decoded.width <= 0 || decoded.height <= 0 || decoded.pixels.empty()) {
            m_previewError = imgErr.empty() ? "图片解码失败" : imgErr;
            showPreview();
            return false;
        }
        m_previewIsImage = true;
        m_previewImageOrigW = decoded.width;
        m_previewImageOrigH = decoded.height;
        m_previewImage = harness::img::DownscaleImageToFit(decoded, 1200, 900);
        m_previewPath = canonUtf8;
        m_previewLines.push_back(std::to_string(decoded.width) + "×" + std::to_string(decoded.height) +
                                 " · " + harness::internal::JobHumanBytes(static_cast<long long>(size)));
        showPreview();
        return true;
    }

    // ③ 读入（一次；重建按模型投影，不读盘）。二进制读后按 '\n' 拆行、去 '\r'。
    m_previewTruncated = size > kPreviewMaxBytes;
    std::ifstream f(canon, std::ios::binary);
    if (!f) {
        m_previewError = "文件打开失败";
        showPreview();
        return false;
    }
    std::string blob(static_cast<size_t>(std::min<uintmax_t>(size, kPreviewMaxBytes)), '\0');
    f.read(blob.data(), static_cast<std::streamsize>(blob.size()));
    blob.resize(static_cast<size_t>(f.gcount()));

    size_t start = 0;
    while (start < blob.size()) {
        if (m_previewLines.size() >= kPreviewMaxLines) {
            m_previewTruncated = true;
            break;
        }
        size_t end = blob.find('\n', start);
        if (end == std::string::npos) end = blob.size();
        std::string line = blob.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        m_previewLines.push_back(std::move(line));
        start = end + 1;
    }
    m_previewPath = PathToUtf8(canon);   // 显示/复制用规范化后的实际路径
    showPreview();
    return true;
}

// ── sheet 构建：返回所有权，由 BuildTranscriptViewport 挂 scroll（同设置）。
//    结构 = 头（[只读] 徽标 + 文件名 + ×）/ 体（ScrollView + Consolas 行）/
//    底（在资源管理器中显示 + 复制路径）。体内行由 RebuildPreviewContent 填。
std::unique_ptr<ECDI::Widget> HarnessApp::BuildPreviewSheet() {
    auto panel = std::make_unique<ECDI::Panel>();
    m_hud.previewPanel = panel.get();
    panel->SetLayout(std::make_unique<ECDI::VerticalLayout>(6, true, 14));
    // 尺寸基准值；实际几何由 LayoutPreviewOverlay 按视口钳制（同设置 sheet）。
    panel->SetSize(420, 480);
    panel->SetStyle(ECDI::PanelStyleOverride{
        .background = Pick(m_options.probeContrast, kCardBg, kProbeBg),
        .cornerRadius = kRadiusBtn,
        .borderWidth = 1.0f,
        .borderColor = Pick(m_options.probeContrast, kCardBorder, kProbeBg)});

    // ── 头：[只读] · 文件名（弹性） · × ──
    auto head = std::make_unique<ECDI::Panel>();
    head->SetSize(390, 26);
    head->SetLayout(std::make_unique<ECDI::HorizontalLayout>(8, true, 0));
    auto badge = std::make_unique<ECDI::Label>("[只读]");
    m_hud.previewBadge = badge.get();
    badge->SetTextColor(Pick(m_options.probeContrast, kOkDark, kProbeInk));
    badge->SetFont(harness::SansFont(14.0f));
    badge->SetSize(46, 22);
    head->AddChild(std::move(badge));
    auto title = std::make_unique<ECDI::Label>("（未打开）");
    m_hud.previewTitle = title.get();
    title->SetTextColor(Pick(m_options.probeContrast, kDarkInk, kProbeInk));
    title->SetFont(harness::SansFont(14.0f));
    title->SetSize(300, 22);
    title->SetStretch(1);   // 弹性吃掉剩余宽度，× 靠右
    head->AddChild(std::move(title));
    auto close = std::make_unique<ECDI::Button>("×");
    close->SetTextColor(Pick(m_options.probeContrast, kDarkMuted, kProbeInk));
    close->SetFont(harness::SansFont(15.0f));
    close->SetSize(26, 26);
    close->SetStyle(ECDI::ButtonStyleOverride{
        .background = Pick(m_options.probeContrast, kCardBg, kProbeBg),
        .border = Pick(m_options.probeContrast, kCardBorder, kProbeBg),
        .borderWidth = 0.0f,
        .cornerRadius = kRadiusBtn,
        .pressedBackground = Pick(m_options.probeContrast, kToolHeaderPressed, kProbeBg),
        .hoverBackground = Pick(m_options.probeContrast, kToolHeaderHover, kProbeBg)});
    close->SetOnClick([this] { SetPreviewVisible(false); });
    head->AddChild(std::move(close));
    panel->AddChild(std::move(head));

    // ── Diff 模式顶部工具栏（回合胶囊 + 撤销钮 + 文件胶囊，File 模式隐藏）──
    auto diffBar = std::make_unique<ECDI::Panel>();
    m_hud.previewDiffBar = diffBar.get();
    diffBar->SetVisible(false);
    diffBar->SetSize(390, 62);
    diffBar->SetLayout(std::make_unique<ECDI::VerticalLayout>(4, true, 0));
    {
        auto turnRow = std::make_unique<ECDI::Panel>();
        turnRow->SetSize(390, 30);
        turnRow->SetLayout(std::make_unique<ECDI::HorizontalLayout>(6, false, 0));
        auto turnsSv = std::make_unique<ECDI::ScrollView>();
        m_hud.previewDiffTurns = turnsSv.get();
        turnsSv->SetSize(260, 30);
        turnsSv->SetStretch(1);
        turnsSv->SetScrollStep(28);
        ApplyCompactScrollBars(*turnsSv);
        turnsSv->SetContentExtent(1, 24);
        turnRow->AddChild(std::move(turnsSv));

        auto rbBtn = std::make_unique<ECDI::Button>("撤销本轮");
        m_hud.previewRollbackBtn = rbBtn.get();
        rbBtn->SetSize(112, 24);
        rbBtn->SetFont(harness::SansFont(12.0f));
        rbBtn->SetTextColor(kErrorDark);
        rbBtn->SetStyle(ECDI::ButtonStyleOverride{
            .background = kErrSoft,
            .border = kErrBorder,
            .borderWidth = 1.0f,
            .cornerRadius = kRadiusBtn,
            .pressedBackground = kErrBorder,
            .hoverBackground = kErrSoft});
        turnRow->AddChild(std::move(rbBtn));
        diffBar->AddChild(std::move(turnRow));

        auto filesSv = std::make_unique<ECDI::ScrollView>();
        m_hud.previewDiffFiles = filesSv.get();
        filesSv->SetSize(390, 28);
        filesSv->SetScrollStep(28);
        ApplyCompactScrollBars(*filesSv);
        filesSv->SetContentExtent(1, 22);
        diffBar->AddChild(std::move(filesSv));
    }
    panel->AddChild(std::move(diffBar));

    // ── 体：ScrollView（stretch 吃剩余高）+ 内容视（VerticalLayout 行容器）──
    auto sv = std::make_unique<ECDI::ScrollView>();
    m_hud.previewSv = sv.get();
    sv->SetSize(390, 360);   // 基准尺寸（F2/D9 契约，同设置面板写法）；stretch=1 吃剩余高
    sv->SetStretch(1);
    sv->SetScrollStep(18);
    ApplyCompactScrollBars(*sv);   // ★ 条宽全仓统一（kScrollBarThickness）
    ECDI::Widget* content = &sv->GetContentView();
    m_hud.previewBody = content;
    content->SetLayout(std::make_unique<ECDI::VerticalLayout>(1, false, 2));
    panel->AddChild(std::move(sv));

    // ── 底：在资源管理器中显示 · 复制路径 ──
    auto foot = std::make_unique<ECDI::Panel>();
    foot->SetSize(390, 28);
    foot->SetLayout(std::make_unique<ECDI::HorizontalLayout>(8, false, 0));
    auto rawBtn = std::make_unique<ECDI::Button>("查看原文");
    m_hud.previewRawBtn = rawBtn.get();
    rawBtn->SetVisible(false);
    rawBtn->SetFont(harness::SansFont(13.0f));
    rawBtn->SetSize(78, 28);
    rawBtn->SetTextColor(Pick(m_options.probeContrast, kDarkInk, kProbeInk));
    rawBtn->SetStyle(ECDI::ButtonStyleOverride{
        .background = Pick(m_options.probeContrast, kToolHeaderBg, kProbeBg),
        .border = Pick(m_options.probeContrast, kCardBorder, kProbeBg),
        .borderWidth = 1.0f,
        .cornerRadius = kRadiusBtn,
        .pressedBackground = Pick(m_options.probeContrast, kToolHeaderPressed, kProbeBg),
        .hoverBackground = Pick(m_options.probeContrast, kToolHeaderHover, kProbeBg)});
    rawBtn->SetOnClick([this] {
        if (!m_previewDiffPath.empty()) {
            OpenPreview(m_previewDiffPath);
        } else if (!m_previewPath.empty()) {
            OpenPreview(m_previewPath);
        }
    });
    foot->AddChild(std::move(rawBtn));

    auto reveal = std::make_unique<ECDI::Button>("在资源管理器中显示");
    m_hud.previewRevealBtn = reveal.get();
    reveal->SetFont(harness::SansFont(13.0f));
    reveal->SetSize(144, 28);
    reveal->SetTextColor(Pick(m_options.probeContrast, kDarkInk, kProbeInk));
    reveal->SetStyle(ECDI::ButtonStyleOverride{
        .background = Pick(m_options.probeContrast, kToolHeaderBg, kProbeBg),
        .border = Pick(m_options.probeContrast, kCardBorder, kProbeBg),
        .borderWidth = 1.0f,
        .cornerRadius = kRadiusBtn,
        .pressedBackground = Pick(m_options.probeContrast, kToolHeaderPressed, kProbeBg),
        .hoverBackground = Pick(m_options.probeContrast, kToolHeaderHover, kProbeBg)});
    // ★ 本仓首个 shell 调用：explorer /select 定位文件。失败（返回 ≤32）不弹
    //   窗——把原因写进预览体 notice（与 IO 错误同一条显示路径）。
    reveal->SetOnClick([this] {
        const std::wstring wpath = WideFromUtf8Path(m_previewPath);
        const std::wstring params = L"/select,\"" + wpath + L"\"";
        const INT_PTR rc = reinterpret_cast<INT_PTR>(ShellExecuteW(
            nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL));
        if (rc <= 32) {
            m_previewError = "资源管理器打开失败（代码 " + std::to_string(rc) + "）";
            RebuildPreviewContent();
        }
    });
    foot->AddChild(std::move(reveal));
    auto copy = std::make_unique<ECDI::Button>("复制路径");
    m_hud.previewCopyBtn = copy.get();
    copy->SetFont(harness::SansFont(13.0f));
    copy->SetSize(78, 28);
    copy->SetTextColor(Pick(m_options.probeContrast, kDarkInk, kProbeInk));
    copy->SetStyle(ECDI::ButtonStyleOverride{
        .background = Pick(m_options.probeContrast, kToolHeaderBg, kProbeBg),
        .border = Pick(m_options.probeContrast, kCardBorder, kProbeBg),
        .borderWidth = 1.0f,
        .cornerRadius = kRadiusBtn,
        .pressedBackground = Pick(m_options.probeContrast, kToolHeaderPressed, kProbeBg),
        .hoverBackground = Pick(m_options.probeContrast, kToolHeaderHover, kProbeBg)});
    // 复制走 ECDI 口（PlatformWindow.h:76 SetClipboardText），不直调 Win32 剪贴板。
    copy->SetOnClick([this, copyRaw = copy.get()] {
        if (m_window) {
            m_window->GetPlatformWindow().SetClipboardText(m_previewPath);
        }
        copyRaw->SetText("已复制");
        const auto now = std::chrono::steady_clock::now();
        bool updated = false;
        for (auto& kv : m_copiedBtns) {
            if (kv.first == copyRaw) {
                kv.second = now;
                updated = true;
                break;
            }
        }
        if (!updated) {
            m_copiedBtns.emplace_back(copyRaw, now);
        }
    });
    foot->AddChild(std::move(copy));

    auto copyDiff = std::make_unique<ECDI::Button>("复制 Diff");
    m_hud.previewCopyDiffBtn = copyDiff.get();
    copyDiff->SetVisible(false);
    copyDiff->SetFont(harness::SansFont(13.0f));
    copyDiff->SetSize(82, 28);
    copyDiff->SetTextColor(Pick(m_options.probeContrast, kDarkInk, kProbeInk));
    copyDiff->SetStyle(ECDI::ButtonStyleOverride{
        .background = Pick(m_options.probeContrast, kToolHeaderBg, kProbeBg),
        .border = Pick(m_options.probeContrast, kCardBorder, kProbeBg),
        .borderWidth = 1.0f,
        .cornerRadius = kRadiusBtn,
        .pressedBackground = Pick(m_options.probeContrast, kToolHeaderPressed, kProbeBg),
        .hoverBackground = Pick(m_options.probeContrast, kToolHeaderHover, kProbeBg)});
    copyDiff->SetOnClick([this, copyRaw = copyDiff.get()] {
        if (m_window && !m_previewDiffRawText.empty()) {
            m_window->GetPlatformWindow().SetClipboardText(m_previewDiffRawText);
        }
        copyRaw->SetText("已复制");
        const auto now = std::chrono::steady_clock::now();
        bool updated = false;
        for (auto& kv : m_copiedBtns) {
            if (kv.first == copyRaw) {
                kv.second = now;
                updated = true;
                break;
            }
        }
        if (!updated) {
            m_copiedBtns.emplace_back(copyRaw, now);
        }
    });
    foot->AddChild(std::move(copyDiff));

    auto copyTranscript = std::make_unique<ECDI::Button>("复制转录");
    m_hud.previewCopyTranscriptBtn = copyTranscript.get();
    copyTranscript->SetVisible(false);
    copyTranscript->SetFont(harness::SansFont(13.0f));
    copyTranscript->SetSize(82, 28);
    copyTranscript->SetTextColor(Pick(m_options.probeContrast, kDarkInk, kProbeInk));
    copyTranscript->SetStyle(ECDI::ButtonStyleOverride{
        .background = Pick(m_options.probeContrast, kToolHeaderBg, kProbeBg),
        .border = Pick(m_options.probeContrast, kCardBorder, kProbeBg),
        .borderWidth = 1.0f,
        .cornerRadius = kRadiusBtn,
        .pressedBackground = Pick(m_options.probeContrast, kToolHeaderPressed, kProbeBg),
        .hoverBackground = Pick(m_options.probeContrast, kToolHeaderHover, kProbeBg)});
    copyTranscript->SetOnClick([this, copyRaw = copyTranscript.get()] {
        if (m_window) {
            std::string joined;
            for (size_t i = 0; i < m_previewLines.size(); ++i) {
                if (i > 0) joined += '\n';
                joined += m_previewLines[i];
            }
            m_window->GetPlatformWindow().SetClipboardText(joined);
        }
        copyRaw->SetText("已复制");
        const auto now = std::chrono::steady_clock::now();
        bool updated = false;
        for (auto& kv : m_copiedBtns) {
            if (kv.first == copyRaw) {
                kv.second = now;
                updated = true;
                break;
            }
        }
        if (!updated) {
            m_copiedBtns.emplace_back(copyRaw, now);
        }
    });
    foot->AddChild(std::move(copyTranscript));

    auto killJob = std::make_unique<ECDI::Button>("终止任务");
    m_hud.previewKillJobBtn = killJob.get();
    killJob->SetVisible(false);
    killJob->SetFont(harness::SansFont(13.0f));
    killJob->SetSize(82, 28);
    killJob->SetTextColor(kErrorDark);
    killJob->SetStyle(ECDI::ButtonStyleOverride{
        .background = kErrSoft,
        .border = kErrBorder,
        .borderWidth = 1.0f,
        .cornerRadius = kRadiusBtn,
        .pressedBackground = kErrBorder,
        .hoverBackground = kErrSoft});
    killJob->SetOnClick([this] {
        if (!m_previewJobId.empty()) {
            RequestJobKill(m_previewJobId);
        }
    });
    foot->AddChild(std::move(killJob));
    panel->AddChild(std::move(foot));

    return panel;
}

// ── 体内行重建：按模型态（path/error/lines/truncated）重投影。唯一数据源是
//    模型字段——重建不读盘（OpenPreview 时已读入）。
void HarnessApp::RebuildPreviewContent() {
    if (!m_hud.previewBody) return;
    ECDI::Widget& body = *m_hud.previewBody;
    while (body.GetChildCount() > 0) {
        body.RemoveChild(body.GetChildAt(0));   // 清行先例：AppHud.cpp RebuildProjectList
    }
    const bool isDiff = (m_previewMode == PreviewMode::Diff);
    const bool isJob = (m_previewMode == PreviewMode::JobTranscript);
    if (m_hud.previewBadge) {
        m_hud.previewBadge->SetText(isJob ? "[转录]" : (isDiff ? "[Diff]" : "[只读]"));
        m_hud.previewBadge->SetTextColor(
            Pick(m_options.probeContrast, (isDiff || isJob) ? kAccentInk : kOkDark, kProbeInk));
    }
    if (m_hud.previewDiffBar) m_hud.previewDiffBar->SetVisible(isDiff);
    if (m_hud.previewRawBtn) m_hud.previewRawBtn->SetVisible(isDiff);
    if (m_hud.previewCopyDiffBtn) m_hud.previewCopyDiffBtn->SetVisible(isDiff);
    if (m_hud.previewCopyTranscriptBtn) m_hud.previewCopyTranscriptBtn->SetVisible(isJob);
    if (m_hud.previewKillJobBtn) {
        bool showKill = false;
        if (isJob && m_sess && m_sess->writer && !m_sess->liveEof && !m_sess->disconnected) {
            auto cit = m_sess->jobCalls.find(m_previewJobId);
            if (cit != m_sess->jobCalls.end()) {
                auto jit = m_sess->jobsByCall.find(cit->second);
                if (jit != m_sess->jobsByCall.end() && jit->second.status == "running") {
                    showKill = true;
                }
            }
        }
        m_hud.previewKillJobBtn->SetVisible(showKill);
    }
    if (m_hud.previewRevealBtn) {
        m_hud.previewRevealBtn->SetVisible((!isDiff && !isJob) || (!m_previewPath.empty() && (!isDiff || !m_previewDiffPath.empty())));
    }
    if (m_hud.previewCopyBtn) {
        m_hud.previewCopyBtn->SetVisible((!isDiff && !isJob) || (!m_previewPath.empty() && (!isDiff || !m_previewDiffPath.empty())));
    }

    if (m_hud.previewTitle) {
        if (isJob) {
            std::string titleText = m_previewJobId + " · 后台转录";
            if (m_sess) {
                auto cit = m_sess->jobCalls.find(m_previewJobId);
                if (cit != m_sess->jobCalls.end()) {
                    auto jit = m_sess->jobsByCall.find(cit->second);
                    if (jit != m_sess->jobsByCall.end()) {
                        const JobView& jv = jit->second;
                        std::string cmd = jv.command;
                        if (size_t nl = cmd.find_first_of("\r\n"); nl != std::string::npos) cmd.resize(nl);
                        if (cmd.size() > 60) cmd = cmd.substr(0, 60) + "…";
                        titleText = jv.id + " · " + harness::internal::JobStatusLabel(jv.status) + " · " + cmd;
                    }
                }
            }
            m_hud.previewTitle->SetText(titleText);
        } else if (isDiff) {
            m_hud.previewTitle->SetText(m_previewDiffPath.empty() ? "变更 Diff 审阅" : m_previewDiffPath);
        } else {
            m_hud.previewTitle->SetText(m_previewError.empty()
                                            ? m_previewPath
                                            : m_previewPath + "（未读取）");
        }
    }

    const int rowH = uikit::LineBox(14.0f);
    const int baseW = m_hud.previewSv ? std::max(360, m_hud.previewSv->GetWidth() - 12) : 360;
    const auto mkRow = [&](const std::string& text, const ECDI::Color& color,
                           float fontSize = 14.0f, bool mono = true, int minW = 0) {
        auto row = std::make_unique<ECDI::Label>(text);
        row->SetTextColor(color);
        const ECDI::Font font = mono ? harness::MonoFont(fontSize) : harness::SansFont(fontSize);
        row->SetFont(font);
        row->SetWordWrap(false);
        const int textW = mono
                              ? (DisplayCols(text) * 8 + 16)
                              : (MeasureTextW(m_window, font, text) + 12);
        row->SetSize(std::max({baseW, minW, textW}), uikit::LineBox(fontSize));
        body.AddChild(std::move(row));
    };

    if (!m_previewError.empty()) {
        mkRow("[错误] " + m_previewError, Pick(m_options.probeContrast, kErrorDark, kProbeInk));
    } else if (isDiff) {
        // ── Diff 模式：渲染回合胶囊、文件胶囊与语法+增删着色的 Unified Diff ──
        const Session::TurnCheckpoint* activeCp = nullptr;
        int latestActiveTurn = 0;
        if (m_sess) {
            for (const auto& cp : m_sess->checkpoints) {
                if (!cp.reverted && cp.turn > latestActiveTurn) {
                    latestActiveTurn = cp.turn;
                }
                if (cp.turn == m_previewDiffTurn) {
                    activeCp = &cp;
                }
            }
        }
        if (m_hud.previewDiffTurns) {
            ECDI::Widget& turnsView = m_hud.previewDiffTurns->GetContentView();
            while (turnsView.GetChildCount() > 0) {
                turnsView.RemoveChild(turnsView.GetChildAt(0));
            }
            int curX = 0;
            if (m_sess && !m_sess->checkpoints.empty()) {
                const ECDI::Font turnFont = harness::SansFont(11.5f);
                for (auto it = m_sess->checkpoints.rbegin(); it != m_sess->checkpoints.rend(); ++it) {
                    const auto& cp = *it;
                    const bool sel = (cp.turn == m_previewDiffTurn);
                    std::string lbl = "第 " + std::to_string(cp.turn) + " 轮";
                    if (cp.reverted) {
                        lbl += " · 已撤销";
                    } else {
                        lbl += " · " + std::to_string(cp.files.size()) + " 文件";
                    }
                    const int btnW = std::clamp(MeasureTextW(m_window, turnFont, lbl) + 20, 64, 180);
                    auto tBtn = std::make_unique<ECDI::Button>(lbl);
                    tBtn->SetFont(turnFont);
                    tBtn->SetPosition(curX, 0);
                    tBtn->SetSize(btnW, 24);
                    tBtn->SetTextColor(cp.reverted ? kDarkMuted : (sel ? kAccentInk : kDarkInk));
                    tBtn->SetStyle(ECDI::ButtonStyleOverride{
                        .background = sel ? kAccentSoft : kPanel2,
                        .border = sel ? kAccentBorder : kLine,
                        .borderWidth = 1.0f,
                        .cornerRadius = 6.0f,
                        .pressedBackground = kAccentBorder,
                        .hoverBackground = kAccentSoft});
                    const int turnVal = cp.turn;
                    tBtn->SetOnClick([this, turnVal] {
                        m_previewDiffTurn = turnVal;
                        m_pendingRollbackConfirmTurn = 0;
                        m_pendingForceRollbackTurn = 0;
                        if (m_hud.previewSv) {
                            m_hud.previewSv->SetContentOffset(0, 0);
                        }
                        m_previewDiffRebuildDirty = true;
                    });
                    turnsView.AddChild(std::move(tBtn));
                    curX += btnW + 6;
                }
            } else {
                auto lbl = uikit::Label("会话变更（无回合快照）", 180, 22, kDarkMuted, 11.5f);
                lbl->SetPosition(0, 1);
                turnsView.AddChild(std::move(lbl));
                curX = 186;
            }
            m_hud.previewDiffTurns->SetContentExtent(std::max(1, curX - (curX > 0 ? 6 : 0)), 24);
        }
        if (m_hud.previewRollbackBtn) {
            const bool canRollback = (activeCp != nullptr && !activeCp->reverted &&
                                      m_sess && m_sess->hasCheckpointsCap &&
                                      m_sess->writer != nullptr);
            m_hud.previewRollbackBtn->SetVisible(activeCp != nullptr);
            if (activeCp) {
                const ECDI::Font rbFont = harness::SansFont(12.0f);
                auto setRbLabel = [&](const std::string& text) {
                    m_hud.previewRollbackBtn->SetText(text);
                    m_hud.previewRollbackBtn->SetSize(
                        std::clamp(MeasureTextW(m_window, rbFont, text) + 22, 80, 176), 24);
                };
                if (activeCp->reverted) {
                    setRbLabel("已撤销");
                    m_hud.previewRollbackBtn->SetEnabled(false);
                    m_hud.previewRollbackBtn->SetTextColor(kDarkMuted);
                } else if (!canRollback) {
                    setRbLabel("回放只读");
                    m_hud.previewRollbackBtn->SetEnabled(false);
                    m_hud.previewRollbackBtn->SetTextColor(kDarkMuted);
                } else {
                    m_hud.previewRollbackBtn->SetEnabled(true);
                    m_hud.previewRollbackBtn->SetTextColor(kErrorDark);
                    const int t = activeCp->turn;
                    const bool forcing = (m_pendingForceRollbackTurn == t);
                    const bool confirming = (!forcing && m_pendingRollbackConfirmTurn == t);
                    std::string rbText = (t == latestActiveTurn)
                                             ? "撤销本轮"
                                             : ("回退至第 " + std::to_string(t) + " 轮前");
                    if (forcing) {
                        rbText = "强制覆盖第 " + std::to_string(t) + " 轮";
                    } else if (confirming) {
                        rbText = "确认覆盖撤销？";
                    }
                    setRbLabel(rbText);
                    m_hud.previewRollbackBtn->SetOnClick([this, t] {
                        if (m_pendingForceRollbackTurn == t) {
                            m_pendingForceRollbackTurn = 0;
                            m_pendingRollbackConfirmTurn = 0;
                            RequestCheckpointRollback(t, true);
                            return;
                        }
                        if (m_pendingRollbackConfirmTurn != t) {
                            m_pendingRollbackConfirmTurn = t;
                            m_previewDiffRebuildDirty = true;
                            return;
                        }
                        m_pendingRollbackConfirmTurn = 0;
                        RequestCheckpointRollback(t, false);
                    });
                }
            }
        }
        if (m_hud.previewDiffFiles) {
            ECDI::Widget& filesView = m_hud.previewDiffFiles->GetContentView();
            while (filesView.GetChildCount() > 0) {
                filesView.RemoveChild(filesView.GetChildAt(0));
            }
            struct FileTabItem { std::string path; std::string label; };
            std::vector<FileTabItem> fileTabs;
            if (activeCp) {
                for (const auto& fd : activeCp->files) {
                    std::string base = std::filesystem::path(fd.path).filename().generic_string();
                    if (base.empty()) base = fd.path;
                    if (fd.status == "created") {
                        base += " +新";
                    } else if (fd.added > 0 || fd.removed > 0) {
                        base += " +" + std::to_string(fd.added) + " -" + std::to_string(fd.removed);
                    }
                    fileTabs.push_back({fd.path, base});
                }
            } else {
                for (const auto& ch : CollectSessionFileChanges()) {
                    std::string base = std::filesystem::path(ch.path).filename().generic_string();
                    if (base.empty()) base = ch.path;
                    fileTabs.push_back({ch.path, base});
                }
            }
            bool pathFound = false;
            for (const auto& ft : fileTabs) {
                if (ft.path == m_previewDiffPath) { pathFound = true; break; }
            }
            if (!pathFound) {
                if (!fileTabs.empty()) {
                    m_previewDiffPath = fileTabs[0].path;
                } else {
                    m_previewDiffPath.clear();
                }
            }
            if (m_hud.previewRawBtn) m_hud.previewRawBtn->SetVisible(!m_previewDiffPath.empty());
            if (m_hud.previewRevealBtn) m_hud.previewRevealBtn->SetVisible(!m_previewDiffPath.empty());
            if (m_hud.previewCopyBtn) m_hud.previewCopyBtn->SetVisible(!m_previewDiffPath.empty());
            if (m_hud.previewTitle) {
                m_hud.previewTitle->SetText(m_previewDiffPath.empty() ? "变更 Diff 审阅" : m_previewDiffPath);
            }
            if (!m_previewDiffPath.empty() && m_sess && !m_sess->workspacePath.empty()) {
                std::filesystem::path p = WideFromUtf8Path(m_previewDiffPath);
                if (!p.is_absolute()) {
                    p = WideFromUtf8Path(m_sess->workspacePath) / p;
                }
                m_previewPath = PathToUtf8(p);
            } else {
                m_previewPath = m_previewDiffPath;
            }
            int curX = 0;
            const ECDI::Font fileFont = harness::MonoFont(11.5f);
            for (const auto& ft : fileTabs) {
                const bool sel = (ft.path == m_previewDiffPath);
                const int btnW = std::clamp(MeasureTextW(m_window, fileFont, ft.label) + 20, 72, 260);
                auto fBtn = std::make_unique<ECDI::Button>(ft.label);
                fBtn->SetFont(fileFont);
                fBtn->SetPosition(curX, 0);
                fBtn->SetSize(btnW, 22);
                fBtn->SetTextColor(sel ? kAccentInk : kDarkInk);
                fBtn->SetStyle(ECDI::ButtonStyleOverride{
                    .background = sel ? kAccentSoft : kPanel2,
                    .border = sel ? kAccentBorder : kLine,
                    .borderWidth = 1.0f,
                    .cornerRadius = 5.0f,
                    .pressedBackground = kAccentBorder,
                    .hoverBackground = kAccentSoft});
                const std::string p = ft.path;
                fBtn->SetOnClick([this, p] {
                    m_previewDiffPath = p;
                    if (m_hud.previewSv) {
                        m_hud.previewSv->SetContentOffset(0, 0);
                    }
                    m_previewDiffRebuildDirty = true;
                });
                filesView.AddChild(std::move(fBtn));
                curX += btnW + 6;
            }
            m_hud.previewDiffFiles->SetContentExtent(std::max(1, curX - (curX > 0 ? 6 : 0)), 22);
        }

        // 获取当前选中文件的 Diff 文本
        m_previewDiffRawText.clear();
        if (activeCp) {
            for (const auto& fd : activeCp->files) {
                if (fd.path == m_previewDiffPath) {
                    m_previewDiffRawText = fd.diff;
                    break;
                }
            }
        } else if (!m_previewDiffPath.empty()) {
            m_previewDiffRawText = SynthesizeFallbackDiff(m_previewDiffPath);
        }

        if (m_hud.previewCopyDiffBtn) {
            m_hud.previewCopyDiffBtn->SetEnabled(!m_previewDiffRawText.empty());
        }

        if (activeCp && !activeCp->skipped.empty()) {
            for (const auto& sk : activeCp->skipped) {
                mkRow("[未快照·回退跳过] " + sk.path + "（" + sk.reason + "）",
                      Pick(m_options.probeContrast, kWarn, kProbeInk));
            }
        }
        int maxRowW = baseW;
        if (m_previewDiffRawText.empty()) {
            mkRow("（当前无 Diff 内容可展示）", Pick(m_options.probeContrast, kDarkMuted, kProbeInk));
        } else {
            const std::string lang = LangFromFilePath(m_previewDiffPath);
            const CodeSyntaxPalette pal{kSynKw, kSynType, kSynStr, kSynNum, kSynCmt};
            const ECDI::Color plusCol = Pick(m_options.probeContrast, kOkDark, kProbeInk);
            const ECDI::Color minusCol = Pick(m_options.probeContrast, kErrorDark, kProbeInk);
            const ECDI::Color hunkCol = Pick(m_options.probeContrast, kAccentInk, kProbeInk);
            const ECDI::Color mutedCol = Pick(m_options.probeContrast, kDarkMuted, kProbeInk);

            std::vector<ECDI::Panel*> rowPanels;
            std::istringstream iss(m_previewDiffRawText);
            std::string rawLine;
            int oldLineNo = 0;
            int newLineNo = 0;
            int lineCount = 0;
            while (std::getline(iss, rawLine)) {
                if (!rawLine.empty() && rawLine.back() == '\r') rawLine.pop_back();
                if (++lineCount > kPreviewMaxLines) {
                    mkRow("[已截断] Diff 超过 2000 行上限", Pick(m_options.probeContrast, kWarn, kProbeInk));
                    break;
                }

                std::string prefix = "          \xE2\x94\x82 ";
                ECDI::Color rowBg = ECDI::Color(0, 0, 0, 0);
                if (rawLine.rfind("@@ ", 0) == 0) {
                    int a0 = 0, b0 = 0;
                    if (std::sscanf(rawLine.c_str(), "@@ -%d", &a0) == 1) {
                        oldLineNo = a0;
                    }
                    const size_t plusPos = rawLine.find('+');
                    if (plusPos != std::string::npos &&
                        std::sscanf(rawLine.c_str() + plusPos, "+%d", &b0) == 1) {
                        newLineNo = b0;
                    }
                    rowBg = Pick(m_options.probeContrast, kAccentSoft, kProbeBg);
                } else if (rawLine.rfind("--- ", 0) == 0 || rawLine.rfind("+++ ", 0) == 0) {
                    rowBg = Pick(m_options.probeContrast, kPanel2, kProbeBg);
                } else if (!rawLine.empty() && rawLine[0] == '+') {
                    char nb[32];
                    std::snprintf(nb, sizeof(nb), "     %4d \xE2\x94\x82 ", newLineNo++);
                    prefix = nb;
                    rowBg = Pick(m_options.probeContrast, kOkSoft, kProbeBg);
                } else if (!rawLine.empty() && rawLine[0] == '-') {
                    char nb[32];
                    std::snprintf(nb, sizeof(nb), "%4d      \xE2\x94\x82 ", oldLineNo++);
                    prefix = nb;
                    rowBg = Pick(m_options.probeContrast, kErrSoft, kProbeBg);
                } else if (!rawLine.empty() && rawLine[0] == ' ') {
                    char nb[32];
                    std::snprintf(nb, sizeof(nb), "%4d %4d \xE2\x94\x82 ", oldLineNo++, newLineNo++);
                    prefix = nb;
                }

                const std::string fullText = prefix + rawLine;
                const int rowW = std::max(baseW, DisplayCols(fullText) * 8 + 20);
                maxRowW = std::max(maxRowW, rowW);
                auto rowPanel = std::make_unique<ECDI::Panel>();
                rowPanel->SetSize(rowW, rowH);
                rowPanel->SetStyle(ECDI::PanelStyleOverride{.background = rowBg, .borderWidth = 0.0f});

                auto lbl = std::make_unique<ECDI::Label>();
                lbl->SetFont(harness::MonoFont(13.0f));
                lbl->SetWordWrap(false);
                lbl->SetSize(rowW, rowH);
                lbl->SetTextColor(Pick(m_options.probeContrast, kDarkInk, kProbeInk));
                auto spans = BuildDiffLineSpans(prefix, rawLine, lang, pal, plusCol, minusCol, hunkCol, mutedCol, m_options.probeContrast);
                if (!spans.empty()) {
                    lbl->SetStyledText(fullText, spans);
                } else {
                    lbl->SetText(fullText);
                }
                rowPanel->AddChild(std::move(lbl));
                rowPanels.push_back(rowPanel.get());
                body.AddChild(std::move(rowPanel));
            }
            for (ECDI::Panel* rp : rowPanels) {
                rp->SetSize(maxRowW, rowH);
                if (rp->GetChildCount() > 0) {
                    rp->GetChildAt(0)->SetSize(maxRowW, rowH);
                }
            }
        }
        if (activeCp) {
            mkRow("（仅覆盖 write_file / edit_file 变更，不含 run_command 副作用；撤销后不可重做）",
                  Pick(m_options.probeContrast, kDarkMuted, kProbeInk), 12.0f, false, maxRowW);
        }
        body.Arrange();
        if (m_hud.previewSv) {
            m_hud.previewSv->UpdateContentExtent();
        }
        return;
    } else if (m_previewIsImage) {
        if (!m_previewLines.empty()) {
            mkRow(m_previewLines[0], kDarkMuted);
        }
        const int maxBoxW = std::max(240, baseW - 12);
        const int maxBoxH = 420;
        int dispW = maxBoxW;
        int dispH = maxBoxH;
        if (m_previewImage.width > 0 && m_previewImage.height > 0) {
            const float sx = static_cast<float>(maxBoxW) / static_cast<float>(m_previewImage.width);
            const float sy = static_cast<float>(maxBoxH) / static_cast<float>(m_previewImage.height);
            const float s = std::min(1.0f, std::min(sx, sy));
            dispW = std::max(64, static_cast<int>(m_previewImage.width * s));
            dispH = std::max(64, static_cast<int>(m_previewImage.height * s));
        }
        auto imgWidget = std::make_unique<uikit::ImageThumbWidget>(m_previewImage, "", nullptr, nullptr, 8.0f, 4.0f);
        imgWidget->SetSize(dispW, dispH);
        body.AddChild(std::move(imgWidget));
        if (m_hud.previewSv) {
            m_hud.previewSv->SetContentExtent(std::max(baseW, dispW + 12), rowH + dispH + 24);
        }
        return;
    }
    if (m_previewTruncated) {
        mkRow("[已截断] 文件超过预览上限（512KB / 2000 行），只显示前一部分",
              Pick(m_options.probeContrast, kWarn, kProbeInk));
    }
    for (size_t i = 0; i < m_previewLines.size(); ++i) {
        char numBuf[32];
        std::snprintf(numBuf, sizeof(numBuf), "%4zu \xE2\x94\x82 ", i + 1);
        mkRow(std::string(numBuf) + m_previewLines[i],
              Pick(m_options.probeContrast, kDarkInk, kProbeInk));
    }
    body.Arrange();
    if (m_hud.previewSv) {
        m_hud.previewSv->UpdateContentExtent();   // 包围盒 → 滚动范围（extent=0 教训）
    }
}

// ── 投影：BuildUi 首帧与 RebuildUi 共用这一条路径（起始幻影教训）。
// ★★ 2026-10-30（浮层迁移）：与设置同款——先挂（幂等）再投影，关闭只 `SetVisible(false)`
//   不收回（收回会清焦点 ⇒ tick 停摆，理由见 `ApplySettingsVisibility` 的注释）。
// ── ★★ 2026-10-30（浮层迁移）：预览浮层的挂载 / 收回（与设置同一套，见
//    `AppSettings.cpp` 里 `MountSettingsOverlay` 头注的取舍理由）。
void HarnessApp::MountPreviewOverlay() {
    if (!m_window) return;
    ECDI::Widget& overlayRoot = m_window->GetOverlayRoot();
    if (m_previewMaskOwned) overlayRoot.AddChild(std::move(m_previewMaskOwned));
    if (m_previewSheetOwned) overlayRoot.AddChild(std::move(m_previewSheetOwned));
}

void HarnessApp::UnmountPreviewOverlay() {
    if (!m_window) return;
    ECDI::Widget& overlayRoot = m_window->GetOverlayRoot();
    if (m_hud.previewPanel && m_hud.previewPanel->GetParent() == &overlayRoot) {
        m_previewSheetOwned = overlayRoot.RemoveChild(m_hud.previewPanel);
    }
    if (m_hud.previewMask && m_hud.previewMask->GetParent() == &overlayRoot) {
        m_previewMaskOwned = overlayRoot.RemoveChild(m_hud.previewMask);
    }
}

void HarnessApp::ApplyPreviewVisibility() {
    if (!m_hud.previewPanel) return;
    if (m_previewOpen) MountPreviewOverlay();
    m_hud.previewPanel->SetVisible(m_previewOpen);
    if (m_hud.previewMask) m_hud.previewMask->SetVisible(m_previewOpen);
    // 三件套互斥（menu/settings/preview）：开预览合其余浮层——同一时刻只该有
    // 一层模态；反向（开 settings/model 时合预览）在各自的 Set 里做。
    if (m_previewOpen && m_moreMenuOpen) SetMoreMenuOpen(false);
    if (m_previewOpen && m_settingsVisible) SetSettingsVisible(false);
    // ★★ 2026-10-30（浮层迁移，自查补）：同设置——注册式下拉在 Normal 层，
    //   而 `HitTestWindow` 的探测序是 [A] Modal → [B] Normal → [C] 托管挂载，
    //   ⇒ 模态开着时下拉会**先**被命中（迁移前靠"最后 AddChild 在最上层"没这问题）。
    //   互斥把"同时存在"变成结构上不可能，不依赖框架的探测顺序。
    if (m_previewOpen && m_modelPopupOpen) SetModelPopupOpen(false);
    // ★ 2026-11-21：思考浮窗与模型下拉同层同族（Normal 层、注册式）⇒ 同一条互斥。
    //   漏掉它，模态开着时点外会先命中的是浮窗而不是遮罩（探测序见上三行）。
    if (m_previewOpen && m_thinkingPopupOpen) SetThinkingPopupOpen(false);
    if (m_previewOpen && m_permissionPopupOpen) SetPermissionPopupOpen(false);
    LayoutPreviewOverlay();
}

// ── 贴右几何：宽 clamp(rw-80, 280..420)（§11 min(420, rootW-80) 加下限），
//    高 clamp(rh-80, 240..560)，右缘留 16px。浮层无父布局 ⇒ SetSize 后自己
//    Arrange，再 UpdateContentExtent（extent=0 教训，同 LayoutSettingsOverlay）。
void HarnessApp::LayoutPreviewOverlay() {
    if (!m_hud.previewPanel || !m_hud.previewPanel->IsVisible()) return;
    ECDI::Widget& root = m_window->GetRootWidget();
    const int rw = root.GetWidth();
    const int rh = root.GetHeight();
    if (m_hud.previewMask) {
        m_hud.previewMask->SetSize(rw, rh);
        m_hud.previewMask->SetPosition(0, 0);
    }
    const int maxDiffW = std::max(280, rw - 32);
    const bool wideMode = (m_previewMode == PreviewMode::Diff || m_previewMode == PreviewMode::JobTranscript);
    const int w = wideMode
                      ? std::min(maxDiffW, std::clamp(rw - 80, 440, 720))
                      : std::clamp(rw - 80, 280, 420);
    const int h = wideMode
                      ? std::clamp(rh - 64, 300, 660)
                      : std::clamp(rh - 80, 240, 560);
    m_hud.previewPanel->SetSize(w, h);
    m_hud.previewPanel->SetPosition(rw - w - 16, (rh - h) / 2);
    m_hud.previewPanel->Arrange();
    if (!m_previewIsImage && m_hud.previewBody && m_hud.previewSv) {
        const int minRowW = std::max(360, m_hud.previewSv->GetWidth() - 12);
        bool needsWiden = false;
        int maxChildW = minRowW;
        for (size_t i = 0; i < m_hud.previewBody->GetChildCount(); ++i) {
            ECDI::Widget* c = m_hud.previewBody->GetChildAt(i);
            if (!c) continue;
            if (c->GetWidth() < minRowW) needsWiden = true;
            maxChildW = std::max(maxChildW, c->GetWidth());
        }
        if (needsWiden) {
            for (size_t i = 0; i < m_hud.previewBody->GetChildCount(); ++i) {
                ECDI::Widget* c = m_hud.previewBody->GetChildAt(i);
                if (!c) continue;
                c->SetSize(maxChildW, c->GetHeight());
                if (auto* rp = dynamic_cast<ECDI::Panel*>(c); rp && rp->GetChildCount() > 0) {
                    ECDI::Widget* inner = rp->GetChildAt(0);
                    inner->SetSize(maxChildW, inner->GetHeight());
                }
            }
            m_hud.previewBody->Arrange();
        }
    }
    if (m_hud.previewSv) {
        m_hud.previewSv->UpdateContentExtent();
    }
}

void HarnessApp::SetPreviewVisible(bool visible) {
    if (m_previewOpen == visible &&
        (!m_hud.previewPanel || m_hud.previewPanel->IsVisible() == visible)) {
        return;   // 幂等（同 SetSettingsVisible）
    }
    m_previewOpen = visible;   // ① 模型侧先落
    ApplyPreviewVisibility();  // ② 再投影
    if (visible) {
        RebuildPreviewContent();   // 重建后句柄换了 ⇒ 投影后重填体内行
        LayoutPreviewOverlay();
    }
    Relayout();
    RequestRepaint();
}

std::string HarnessApp::LangFromFilePath(const std::string& path) {
    std::string ext = std::filesystem::path(path).extension().generic_string();
    for (char& c : ext) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".h" || ext == ".hpp" || ext == ".c") {
        return "cpp";
    }
    if (ext == ".go") return "go";
    if (ext == ".py") return "py";
    if (ext == ".js" || ext == ".jsx") return "js";
    if (ext == ".ts" || ext == ".tsx") return "ts";
    if (ext == ".rs") return "rust";
    if (ext == ".json" || ext == ".jsonl") return "json";
    if (ext == ".sh" || ext == ".bash") return "bash";
    if (ext == ".yml" || ext == ".yaml") return "yaml";
    return "";
}

std::vector<ECDI::TextSpan> HarnessApp::BuildDiffLineSpans(
    const std::string& displayPrefix, const std::string& rawDiffLine,
    const std::string& lang, const CodeSyntaxPalette& pal,
    const ECDI::Color& plusCol, const ECDI::Color& minusCol,
    const ECDI::Color& hunkCol, const ECDI::Color& mutedCol,
    bool probeContrast) {
    std::vector<ECDI::TextSpan> spans;
    if (probeContrast) return spans;

    auto utf8LenCp = [](const std::string& s) -> size_t {
        size_t cp = 0;
        for (size_t i = 0; i < s.size();) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            const size_t len = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
            i += std::min(len, s.size() - i);
            ++cp;
        }
        return cp;
    };

    const size_t prefixCp = utf8LenCp(displayPrefix);
    const size_t lineCp = utf8LenCp(rawDiffLine);

    if (rawDiffLine.rfind("@@ ", 0) == 0) {
        ECDI::TextSpan sp;
        sp.startCp = 0;
        sp.cpCount = prefixCp + lineCp;
        sp.style.foreground = hunkCol;
        spans.push_back(sp);
        return spans;
    }
    if (rawDiffLine.rfind("--- ", 0) == 0 || rawDiffLine.rfind("+++ ", 0) == 0 ||
        rawDiffLine.rfind("…", 0) == 0 || rawDiffLine.rfind("（", 0) == 0) {
        ECDI::TextSpan sp;
        sp.startCp = 0;
        sp.cpCount = prefixCp + lineCp;
        sp.style.foreground = mutedCol;
        spans.push_back(sp);
        return spans;
    }

    const bool isPlus = (!rawDiffLine.empty() && rawDiffLine[0] == '+');
    const bool isMinus = (!rawDiffLine.empty() && rawDiffLine[0] == '-');
    const bool isCtx = (!rawDiffLine.empty() && rawDiffLine[0] == ' ');

    if (prefixCp > 0) {
        ECDI::TextSpan psp;
        psp.startCp = 0;
        psp.cpCount = prefixCp;
        psp.style.foreground = isPlus ? plusCol : (isMinus ? minusCol : mutedCol);
        spans.push_back(psp);
    }
    if ((isPlus || isMinus) && lineCp >= 1) {
        ECDI::TextSpan msp;
        msp.startCp = prefixCp;
        msp.cpCount = 1;
        msp.style.foreground = isPlus ? plusCol : minusCol;
        msp.style.weight = 700;
        spans.push_back(msp);
    }
    if ((isPlus || isMinus || isCtx) && rawDiffLine.size() > 1 && !lang.empty()) {
        const std::string codePart = rawDiffLine.substr(1);
        auto syn = ParseCodeSyntaxSpans(codePart, lang, pal);
        const size_t codeOffsetCp = prefixCp + 1;
        for (auto sp : syn) {
            sp.startCp += codeOffsetCp;
            spans.push_back(sp);
        }
    }
    return spans;
}

std::string HarnessApp::SynthesizeFallbackDiff(const std::string& targetPath) const {
    if (!m_sess) return {};
    std::string out;
    for (const std::string& id : m_sess->transcript.Order()) {
        const Block* b = m_sess->transcript.FindBlock(id);
        if (!b || b->kind != "tool_call") continue;
        if (b->name != "edit_file" && b->name != "write_file") continue;
        if (b->ended && !b->ok) continue;
        if (b->argsPretty.empty()) continue;
        json::Value root;
        std::string err;
        if (!json::Parse(b->argsPretty, root, err) || !root.IsObject()) continue;
        std::string p = root.GetString("path");
        if (p.empty()) p = root.GetString("file_path");
        if (p != targetPath) continue;
        if (!out.empty()) out += "\n";
        out += "--- a/" + p + "\n+++ b/" + p + "\n";
        if (b->name == "write_file") {
            std::istringstream iss(root.GetString("content"));
            std::string l;
            out += "@@ -0,0 +1,1 @@\n";
            while (std::getline(iss, l)) {
                out += "+" + l + "\n";
            }
        } else {
            auto appendPair = [&](const json::Value& obj) {
                std::string oldS = obj.GetString("old_string");
                if (oldS.empty()) oldS = obj.GetString("old_text");
                std::string newS = obj.GetString("new_string");
                if (newS.empty()) newS = obj.GetString("new_text");
                out += "@@ -1,1 +1,1 @@\n";
                std::istringstream io(oldS);
                std::string l;
                while (std::getline(io, l)) out += "-" + l + "\n";
                std::istringstream in(newS);
                while (std::getline(in, l)) out += "+" + l + "\n";
            };
            if (const json::Value* edits = root.Find("edits"); edits && edits->IsArray()) {
                for (const auto& item : edits->array) {
                    if (item.IsObject()) appendPair(item);
                }
            } else {
                appendPair(root);
            }
        }
    }
    return out;
}

bool HarnessApp::OpenDiffPreview(const std::string& targetPath, int targetTurn) {
    m_previewMode = PreviewMode::Diff;
    m_previewError.clear();
    m_previewIsImage = false;
    m_previewImage = {};
    m_previewLines.clear();
    m_previewTruncated = false;
    m_pendingRollbackConfirmTurn = 0;

    int chosenTurn = targetTurn;
    std::string chosenPath = targetPath;

    if (m_sess && !m_sess->checkpoints.empty()) {
        if (chosenTurn <= 0) {
            for (auto it = m_sess->checkpoints.rbegin(); it != m_sess->checkpoints.rend(); ++it) {
                if (it->reverted) continue;
                if (!chosenPath.empty()) {
                    bool found = false;
                    for (const auto& f : it->files) {
                        if (f.path == chosenPath) { found = true; break; }
                    }
                    if (!found) continue;
                }
                chosenTurn = it->turn;
                break;
            }
            if (chosenTurn <= 0) {
                for (auto it = m_sess->checkpoints.rbegin(); it != m_sess->checkpoints.rend(); ++it) {
                    if (!it->reverted) { chosenTurn = it->turn; break; }
                }
            }
            if (chosenTurn <= 0) {
                chosenTurn = m_sess->checkpoints.back().turn;
            }
        }
        for (const auto& cp : m_sess->checkpoints) {
            if (cp.turn == chosenTurn) {
                bool hasPath = false;
                for (const auto& f : cp.files) {
                    if (f.path == chosenPath) { hasPath = true; break; }
                }
                if (!hasPath && !cp.files.empty()) {
                    chosenPath = cp.files[0].path;
                }
                break;
            }
        }
    } else {
        chosenTurn = 0;
        if (chosenPath.empty()) {
            auto changes = CollectSessionFileChanges();
            if (!changes.empty()) chosenPath = changes[0].path;
        }
    }

    m_previewDiffTurn = chosenTurn;
    m_previewDiffPath = chosenPath;
    if (!chosenPath.empty() && m_sess && !m_sess->workspacePath.empty()) {
        std::filesystem::path p = WideFromUtf8Path(chosenPath);
        if (!p.is_absolute()) {
            p = WideFromUtf8Path(m_sess->workspacePath) / p;
        }
        m_previewPath = PathToUtf8(p);
    } else {
        m_previewPath = chosenPath;
    }

    if (m_hud.previewSv) {
        m_hud.previewSv->SetContentOffset(0, 0);
    }
    if (!m_previewOpen) {
        SetPreviewVisible(true);
    } else {
        LayoutPreviewOverlay();
        RebuildPreviewContent();
        LayoutPreviewOverlay();
        Relayout();
        RequestRepaint();
    }
    return true;
}

void HarnessApp::RequestCheckpointRollback(int turn, bool force) {
    if (!m_sess) return;
    if (!m_sess->hasCheckpointsCap) {
        AddNoticeRow("[core 未声明 checkpoints 能力：不支持撤销]", kDarkMuted);
        return;
    }
    if (!m_sess->writer) {
        AddNoticeRow("[回放会话没有 core：检查点不可撤销]", kDarkMuted);
        return;
    }
    if (m_sess->disconnected || m_sess->protocolIncompatible) {
        AddNoticeRow("[会话已断开：检查点不可撤销]", kDarkMuted);
        return;
    }
    if (m_sess->coreState != "idle" || !m_sess->pendingWorkspaceId.empty() ||
        !m_sess->pendingRollbackId.empty()) {
        AddNoticeRow("[当前正在运行或有未决请求，请等待空闲后再撤销]", kWarn);
        return;
    }
    if (turn < 1) return;

    const std::string id = "cp" + std::to_string(m_sess->writer->LastSeqSent() + 1);
    m_sess->pendingRollbackId = id;
    m_sess->pendingRollbackTurn = turn;
    m_pendingForceRollbackTurn = 0;
    if (!m_sess->writer->CheckpointRollback(id, turn, force)) {
        m_sess->pendingRollbackId.clear();
        m_sess->pendingRollbackTurn = 0;
        AddNoticeRow("[检查点撤销请求发送失败]", kErrorDark);
        return;
    }
    AddNoticeRow(std::string(force ? "[检查点] 正在强制覆盖回退第 " : "[检查点] 正在回退第 ") +
                 std::to_string(turn) + " 轮起的文件变更…", kDarkMuted);
}

void HarnessApp::HandleCheckpointMessage(const json::Value& msg) {
    if (!m_sess) return;
    const std::string phase = msg.GetString("phase");
    if (phase == "created") {
        const int turn = static_cast<int>(msg.GetNumber("turn", 0.0));
        if (turn < 1) return;
        Session::TurnCheckpoint cp;
        cp.turn = turn;
        cp.label = msg.GetString("label");
        cp.reverted = false;
        if (const json::Value* files = msg.Find("files"); files && files->IsArray()) {
            for (const auto& item : files->array) {
                if (!item.IsObject()) continue;
                Session::CheckpointFileDiff fd;
                fd.path = item.GetString("path");
                fd.status = item.GetString("status", "modified");
                fd.diff = item.GetString("diff");
                fd.added = static_cast<int>(item.GetNumber("added", 0.0));
                fd.removed = static_cast<int>(item.GetNumber("removed", 0.0));
                fd.binary = item.GetBool("binary", false);
                if (!fd.path.empty()) {
                    cp.files.push_back(std::move(fd));
                }
            }
        }
        if (const json::Value* skipped = msg.Find("skipped"); skipped && skipped->IsArray()) {
            for (const auto& item : skipped->array) {
                if (!item.IsObject()) continue;
                Session::CheckpointSkippedFile sk;
                sk.path = item.GetString("path");
                sk.reason = item.GetString("reason");
                if (!sk.path.empty() && !sk.reason.empty()) {
                    cp.skipped.push_back(std::move(sk));
                }
            }
        }
        bool replaced = false;
        for (auto& existing : m_sess->checkpoints) {
            if (existing.turn == cp.turn) {
                existing = std::move(cp);
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            m_sess->checkpoints.push_back(std::move(cp));
        }
        m_changesCardDirty = true;
        if (m_previewOpen && m_previewMode == PreviewMode::Diff) {
            m_previewDiffRebuildDirty = true;
        }
        m_hudDirty = true;
        return;
    }

    if (phase == "rollback") {
        const std::string ackId = msg.GetString("id");
        const bool isReplay = (m_sess->writer == nullptr);
        const int reqTurn = m_sess->pendingRollbackTurn;
        if (!isReplay &&
            (m_sess->pendingRollbackId.empty() || ackId != m_sess->pendingRollbackId)) {
            m_sess->pendingRollbackId.clear();
            m_sess->pendingRollbackTurn = 0;
            m_pendingForceRollbackTurn = 0;
            m_changesCardDirty = true;
            m_hudDirty = true;
            AddNoticeRow("[checkpoint ack 不匹配] " + ackId, kErrorDark);
            return;
        }
        m_sess->pendingRollbackId.clear();
        m_sess->pendingRollbackTurn = 0;

        const json::Value* ok = msg.Find("ok");
        if (!ok || !ok->IsBool()) {
            m_pendingForceRollbackTurn = 0;
            AddNoticeRow("[checkpoint ack 无效：ok 必须是 boolean]", kErrorDark);
            return;
        }
        if (!ok->boolean) {
            const std::string errMsg = msg.GetString("message", "（无原因）");
            const json::Value* drifted = msg.Find("drifted");
            if (drifted && drifted->IsArray() && !drifted->array.empty() && reqTurn > 0) {
                m_pendingForceRollbackTurn = reqTurn;
                m_pendingRollbackConfirmTurn = 0;
                m_changesCardDirty = true;
                if (m_previewOpen && m_previewMode == PreviewMode::Diff) {
                    m_previewDiffRebuildDirty = true;
                }
                AddNoticeRow("[检查点存在外部修改] " + errMsg, kWarn);
            } else {
                m_pendingForceRollbackTurn = 0;
                AddNoticeRow("[检查点撤销失败] " + errMsg, kErrorDark);
            }
            return;
        }
        if (const json::Value* rev = msg.Find("revertedTurns"); rev && rev->IsArray()) {
            for (const auto& tItem : rev->array) {
                if (!tItem.IsNumber()) continue;
                const int rt = static_cast<int>(tItem.number);
                for (auto& cp : m_sess->checkpoints) {
                    if (cp.turn == rt) cp.reverted = true;
                }
            }
        } else {
            const int rt = static_cast<int>(msg.GetNumber("turn", 0.0));
            for (auto& cp : m_sess->checkpoints) {
                if (cp.turn >= rt && rt > 0) cp.reverted = true;
            }
        }
        m_pendingRollbackConfirmTurn = 0;
        m_pendingForceRollbackTurn = 0;
        m_changesCardDirty = true;
        if (m_previewOpen && m_previewMode == PreviewMode::Diff) {
            m_previewDiffRebuildDirty = true;
        }
        m_hudDirty = true;
    }
}

bool HarnessApp::OpenJobTranscript(const std::string& jobId) {
    namespace fs = std::filesystem;
    if (!m_sess || jobId.empty()) return false;
    auto cit = m_sess->jobCalls.find(jobId);
    if (cit == m_sess->jobCalls.end()) return false;
    auto jit = m_sess->jobsByCall.find(cit->second);
    if (jit == m_sess->jobsByCall.end()) return false;
    const JobView& jv = jit->second;

    const bool sameJobOpen =
        (m_previewOpen && m_previewMode == PreviewMode::JobTranscript && m_previewJobId == jobId);
    m_previewMode = PreviewMode::JobTranscript;
    m_previewJobId = jobId;
    m_pendingRollbackConfirmTurn = 0;
    m_previewError.clear();
    m_previewLines.clear();
    m_previewTruncated = false;
    m_previewIsImage = false;
    m_previewImage = {};
    m_previewImageOrigW = 0;
    m_previewImageOrigH = 0;
    m_previewPath.clear();

    bool loadedFromDisk = false;
    if (!jv.transcriptPath.empty() && !m_sess->workspacePath.empty()) {
        std::error_code ec;
        const fs::path root = fs::weakly_canonical(WideFromUtf8Path(m_sess->workspacePath), ec);
        if (!ec) {
            fs::path target = WideFromUtf8Path(jv.transcriptPath);
            if (!target.is_absolute()) target = root / target;
            const fs::path canon = fs::weakly_canonical(target, ec);
            if (!ec) {
                std::wstring rootStr = root.wstring();
                while (!rootStr.empty() && (rootStr.back() == L'\\' || rootStr.back() == L'/')) {
                    rootStr.pop_back();
                }
                const std::wstring& canonStr = canon.wstring();
                const bool inside =
                    canonStr == rootStr ||
                    (canonStr.rfind(rootStr, 0) == 0 &&
                     (canonStr[rootStr.size()] == L'\\' || canonStr[rootStr.size()] == L'/'));
                if (inside && fs::exists(canon, ec) && fs::is_regular_file(canon, ec)) {
                    const uintmax_t size = fs::file_size(canon, ec);
                    if (!ec) {
                        constexpr uintmax_t kMaxJobRead = 2ULL * 1024 * 1024;
                        std::ifstream f(canon, std::ios::binary);
                        if (f) {
                            if (size > kMaxJobRead) {
                                f.seekg(static_cast<std::streamoff>(size - kMaxJobRead));
                                m_previewLines.push_back("[前段已省略，完整文件见 " + jv.transcriptPath + "]");
                            }
                            std::string blob(static_cast<size_t>(std::min<uintmax_t>(size, kMaxJobRead)), '\0');
                            f.read(blob.data(), static_cast<std::streamsize>(blob.size()));
                            blob.resize(static_cast<size_t>(f.gcount()));
                            size_t start = 0;
                            while (start < blob.size()) {
                                size_t end = blob.find('\n', start);
                                if (end == std::string::npos) end = blob.size();
                                std::string line = blob.substr(start, end - start);
                                if (!line.empty() && line.back() == '\r') line.pop_back();
                                m_previewLines.push_back(std::move(line));
                                start = end + 1;
                            }
                            if (m_previewLines.size() > 8000) {
                                m_previewLines.erase(m_previewLines.begin(),
                                                     m_previewLines.begin() + static_cast<ptrdiff_t>(m_previewLines.size() - 8000));
                            }
                            m_previewPath = PathToUtf8(canon);
                            loadedFromDisk = true;
                        }
                    }
                }
            }
        }
    }

    if (!loadedFromDisk) {
        m_previewLines.push_back("# job " + jv.id + " · " + harness::internal::JobStatusLabel(jv.status) +
                                 " · 输出 " + harness::internal::JobHumanBytes(jv.bytes));
        if (!jv.command.empty()) m_previewLines.push_back("# command: " + jv.command);
        m_previewLines.push_back("────────────────────────────────────────");
        if (jv.tail.empty()) {
            m_previewLines.push_back("（暂无输出）");
        } else {
            size_t start = 0;
            while (start < jv.tail.size()) {
                size_t end = jv.tail.find('\n', start);
                if (end == std::string::npos) end = jv.tail.size();
                std::string line = jv.tail.substr(start, end - start);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                m_previewLines.push_back(std::move(line));
                start = end + 1;
            }
        }
    }

    if (m_hud.previewSv && !sameJobOpen) {
        m_hud.previewSv->SetContentOffset(0, 0);
    }
    if (!m_previewOpen) {
        SetPreviewVisible(true);
    } else {
        LayoutPreviewOverlay();
        RebuildPreviewContent();
        LayoutPreviewOverlay();
        Relayout();
        RequestRepaint();
    }
    return true;
}
