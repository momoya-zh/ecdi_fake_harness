// ============================================================
// 文件导入实现与探针（富内容 §C）
// ------------------------------------------------------------
// 为什么单独一个文件：文件导入与 AppExport（导出转录）呈镜像对称：
//   - 外部文件复制进工作区受控目录 `<工作区>/.ecdi/imports/`；
//   - 协议与 core 零改动，转录与 context 记录干净的相对路径；
//   - 探针通过注入 `importProbeFilePath` 绕开 Win32 原生模态对话框
//     （GetOpenFileNameW），保证自动化测试不被挂死。
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "SessionStore.h"
#include "ThemeUsing.h"
#include "UiKit.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <commdlg.h>   // GetOpenFileNameW

#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace fs = std::filesystem;
using harness::internal::WideFromUtf8Path;
using harness::internal::Utf8FromWidePath;
using harness::internal::PathToUtf8;
using harness::internal::JobHumanBytes;

void HarnessApp::HandleImportFile() {
    // 1. 守卫：未绑定工作区禁止导入
    if (!m_sess || m_sess->workspacePath.empty()) {
        AddNoticeRow("[导入失败] 当前会话未绑定有效工作区", kErrorDark);
        Relayout();
        RequestRepaint();
        return;
    }

    // 2. 获取源文件路径（探针注入或弹出原生打开对话框）
    fs::path srcPath;
    if (!m_probeState.importProbeFilePath.empty()) {
        srcPath = m_probeState.importProbeFilePath;
    } else {
        wchar_t fileBuf[1024]{};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = nullptr;
        ofn.lpstrFilter = L"所有文件 (*.*)\0*.*\0\0";
        ofn.lpstrFile = fileBuf;
        ofn.nMaxFile = static_cast<DWORD>(std::size(fileBuf));
        ofn.lpstrTitle = L"导入文件到工作区";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (!GetOpenFileNameW(&ofn)) {
            // 用户取消：静默返回，不污染转录视图
            return;
        }
        srcPath = fileBuf;
    }

    // 3. 校验源文件存在性与体积上限
    std::error_code ec;
    if (!fs::exists(srcPath, ec) || !fs::is_regular_file(srcPath, ec)) {
        AddNoticeRow("[导入失败] 指定的文件不存在或不是常规文件", kErrorDark);
        Relayout();
        RequestRepaint();
        return;
    }

    const auto sz = fs::file_size(srcPath, ec);
    constexpr uintmax_t kMaxImportBytes = 10 * 1024 * 1024; // 10MB
    if (sz > kMaxImportBytes) {
        AddNoticeRow("[导入失败] 文件体积超过 10MB 上限: " + JobHumanBytes(static_cast<long long>(sz)), kErrorDark);
        Relayout();
        RequestRepaint();
        return;
    }

    // 4. 准备目标落点：<工作区>/.ecdi/imports/
    std::string errStr;
    if (!SessionStore::EnsureEcdiDir(m_sess->workspacePath, errStr)) {
        AddNoticeRow("[导入失败] 初始化 .ecdi 目录失败: " + errStr, kErrorDark);
        Relayout();
        RequestRepaint();
        return;
    }
    const fs::path importsDir = SessionStore::EcdiDir(m_sess->workspacePath) / "imports";
    fs::create_directories(importsDir, ec);

    // 5. 生成目标文件名（加时间戳防覆盖）并复制
    // ★ 统一走 PathToUtf8（WideCharToMultiByte CP_UTF8），严禁裸 .string() 走 MSVC 系统的
    //   ACP（Windows 936 / GBK），否则中文文件名在前端胶囊与发往 core 的 JSON 中全乱码。
    const std::string stem = PathToUtf8(srcPath.stem());
    const std::string ext = PathToUtf8(srcPath.extension());
    std::string stamp;
    {
        std::time_t now = std::time(nullptr);
        std::tm tmBuf{};
#if defined(_WIN32)
        localtime_s(&tmBuf, &now);
#else
        localtime_r(&now, &tmBuf);
#endif
        char buf[32]{};
        std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tmBuf);
        stamp = buf;
    }
    const std::string destName = stem + "-" + stamp + ext;
    const fs::path destPath = importsDir / WideFromUtf8Path(destName);

    fs::copy_file(srcPath, destPath, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        AddNoticeRow("[导入失败] 复制到工作区失败: " + ec.message(), kErrorDark);
        Relayout();
        RequestRepaint();
        return;
    }

    // 6. 装配相对路径（规范化使用正斜杠）并呈现胶囊
    const std::string relPath = ".ecdi/imports/" + destName;
    const std::string displayName = PathToUtf8(srcPath.filename());

    if (m_promptBar) {
        m_promptBar->SetAttachment(displayName, relPath, static_cast<long long>(sz));
    }
    AddNoticeRow("[已暂存附件] " + displayName + " (" + JobHumanBytes(static_cast<long long>(sz)) + ")", kDarkMuted);
    Relayout();
    RequestRepaint();
}

// ── 文件导入探针（--import-probe）────────────────────────────
void HarnessApp::RunImportProbe() {
    if (m_probeState.importProbeDone) return;
    m_probeState.importProbeDone = true;

    auto add = [this](const std::string& phase, bool matched, const std::string& note) {
        m_probeState.importProbeLog.push_back(MdProbeRec{phase, matched, note});
    };

    // 准备临时测试目录与工作区
    std::error_code ec;
    const fs::path tempDir = fs::temp_directory_path(ec) / "ecdi_import_probe";
    fs::create_directories(tempDir, ec);

    const fs::path sampleFile = tempDir / "sample_test_data.txt";
    {
        std::ofstream ofs(sampleFile, std::ios::binary);
        ofs << "hello ecdi import probe content\nsecond line\n";
    }

    const fs::path oversizeFile = tempDir / "oversize_test_data.bin";
    {
        std::ofstream ofs(oversizeFile, std::ios::binary);
        ofs.put('B');
    }
    fs::resize_file(oversizeFile, 10 * 1024 * 1024 + 1, ec);

    const fs::path cjkFile = tempDir / WideFromUtf8Path("测试导入_数据样本.txt");
    {
        std::ofstream ofs(cjkFile, std::ios::binary);
        ofs << "hello cjk content\n第二行中文数据样本\n";
    }

    // 备份原有会话与 PromptBar 状态
    const std::string origWs = m_sess ? m_sess->workspacePath : std::string();
    const int origBarH = m_promptBar ? m_promptBar->GetHeight() : 0;

    // 1. import-stage：正常暂存测试
    {
        if (m_sess) m_sess->workspacePath = PathToUtf8(tempDir);
        m_probeState.importProbeFilePath = sampleFile;

        HandleImportFile();

        bool stagedOk = false;
        std::string relPath;
        if (m_promptBar && m_promptBar->HasAttachment()) {
            const auto& att = m_promptBar->GetAttachment();
            if (att.has_value()) {
                stagedOk = (att->displayName == "sample_test_data.txt" && att->fileSizeBytes > 0);
                relPath = att->relativePath;
            }
        }
        const bool chipVisible = m_promptBar && m_promptBar->chipPanel() && m_promptBar->chipPanel()->IsVisible();
        const bool grew = m_promptBar && (m_promptBar->GetHeight() > origBarH);

        // 验证物理文件确实拷贝至 <ws>/.ecdi/imports/
        bool fileExists = false;
        if (!relPath.empty()) {
            const fs::path targetPhysics = tempDir / WideFromUtf8Path(relPath);
            fileExists = fs::exists(targetPhysics, ec);
        }

        const bool ok = stagedOk && chipVisible && grew && fileExists;
        add("import-stage", ok, "stagedOk=" + std::to_string(stagedOk) + " grew=" + std::to_string(grew) +
            " fileExists=" + std::to_string(fileExists));
    }

    // 2. import-remove：点击 ✕ 移除暂存
    {
        if (m_promptBar) {
            m_promptBar->ClearAttachment();
        }
        const bool hasAtt = m_promptBar && m_promptBar->HasAttachment();
        const bool chipHidden = m_promptBar && m_promptBar->chipPanel() && !m_promptBar->chipPanel()->IsVisible();
        const bool restoredH = m_promptBar && (m_promptBar->GetHeight() == origBarH);

        const bool ok = !hasAtt && chipHidden && restoredH;
        add("import-remove", ok, "hasAtt=" + std::to_string(hasAtt) + " restoredH=" + std::to_string(restoredH));
    }

    // 3. import-submit：带文字提交自动附加相对路径，并自动清空附件胶囊
    {
        // 重新暂存
        m_probeState.importProbeFilePath = sampleFile;
        HandleImportFile();

        std::string sentPrompt;
        if (m_promptBar) {
            m_promptBar->SetOnSend([&sentPrompt](const std::string& p) {
                sentPrompt = p;
            });
            if (m_promptBar->input()) {
                m_promptBar->input()->SetText("请分析这个文件");
            }
            m_promptBar->Submit();
        }

        const bool promptHasText = sentPrompt.find("请分析这个文件") != std::string::npos;
        const bool promptHasAtt = sentPrompt.find("[附件: .ecdi/imports/sample_test_data-") != std::string::npos;
        const bool cleared = m_promptBar && !m_promptBar->HasAttachment();
        const bool chipHidden = m_promptBar && m_promptBar->chipPanel() && !m_promptBar->chipPanel()->IsVisible();

        const bool ok = promptHasText && promptHasAtt && cleared && chipHidden;
        add("import-submit", ok, "prompt='" + sentPrompt + "' cleared=" + std::to_string(cleared));
    }

    // 4. import-oversize：超过 10MB 拒绝导入，不改变胶囊
    {
        m_probeState.importProbeFilePath = oversizeFile;
        HandleImportFile();

        const bool hasAtt = m_promptBar && m_promptBar->HasAttachment();
        const bool ok = !hasAtt;
        add("import-oversize", ok, "hasAtt=" + std::to_string(hasAtt));
    }

    // 5. import-no-workspace：无工作区拒绝导入（前置暂存有效附件，验证无工作区调用时守卫拦截且原有附件不被冲掉）
    {
        // 先设一个已知有效附件
        m_probeState.importProbeFilePath = sampleFile;
        HandleImportFile();
        const bool preStaged = m_promptBar && m_promptBar->HasAttachment();

        // 移除非法工作区，再尝试导入另一个文件
        if (m_sess) m_sess->workspacePath = "";
        m_probeState.importProbeFilePath = cjkFile;
        HandleImportFile();

        // 断言：原有附件未被冲掉（证明非法导入被早退 guard 拦截，且未替换成 cjkFile）
        bool keptOrig = false;
        if (m_promptBar && m_promptBar->HasAttachment()) {
            const auto& att = m_promptBar->GetAttachment();
            if (att.has_value() && att->displayName == "sample_test_data.txt") {
                keptOrig = true;
            }
        }
        // 恢复工作区并清理附件供下一相使用
        if (m_sess) m_sess->workspacePath = PathToUtf8(tempDir);
        if (m_promptBar) m_promptBar->ClearAttachment();

        const bool ok = preStaged && keptOrig;
        add("import-no-workspace", ok, "preStaged=" + std::to_string(preStaged) + " keptOrig=" + std::to_string(keptOrig));
    }

    // 6. import-utf8-name：中文文件名导入全链路（显示名、相对路径、物理复制落盘均正常且无 GBK 乱码）
    {
        m_probeState.importProbeFilePath = cjkFile;
        HandleImportFile();

        bool stagedOk = false;
        std::string displayName;
        std::string relPath;
        if (m_promptBar && m_promptBar->HasAttachment()) {
            const auto& att = m_promptBar->GetAttachment();
            if (att.has_value()) {
                displayName = att->displayName;
                relPath = att->relativePath;
                stagedOk = (displayName == "测试导入_数据样本.txt" && att->fileSizeBytes > 0);
            }
        }
        // 验证物理文件在 <ws>/.ecdi/imports/ 真实存在且文件名保持正确的 Unicode
        bool fileExists = false;
        if (!relPath.empty()) {
            const fs::path targetPhysics = tempDir / WideFromUtf8Path(relPath);
            fileExists = fs::exists(targetPhysics, ec);
        }
        const bool relPathHasCjk = (relPath.find("测试导入_数据样本") != std::string::npos);
        const bool ok = stagedOk && fileExists && relPathHasCjk;
        add("import-utf8-name", ok, "name='" + displayName + "' rel='" + relPath + "' fileExists=" + std::to_string(fileExists));
    }

    // 7. import-narrow-layout：紧凑导入钮 + 提示行出卡片后的竖排/横向判据
    if (m_promptBar && m_promptBar->importButton() && m_promptBar->hintLabel()) {
        const int origW = m_promptBar->GetWidth();
        const int origH = m_promptBar->GetHeight();
        ECDI::Button* imp = m_promptBar->importButton();
        ECDI::Label* hint = m_promptBar->hintLabel();
        ECDI::TextBox* input = m_promptBar->input();

        const bool compactW = (imp->GetWidth() == 28);

        // ★★ 2026-12-02（Composer 单行化）：判据改了**形态**，因为布局改了形态。
        //   旧判据是「提示行与按钮同一行，横向不撞」（`hint 右缘 + 4 ≤ imp 左缘`）——
        //   那个前提是两行卡片。现在提示行在**卡片下方独占一行**，按钮在输入行右侧，
        //   于是「横向不撞」恒真且无意义（它什么都没测）；真正要守的是：
        //     ① 提示行**整体在卡片下方**（不许压住输入框/按钮所在的卡片）；
        //     ② 可用宽仍按三档走（<90 隐藏 / <210 短文案 / ≥210 全文），且全文顶到 340。
        //   ★ 不再按 chip 实测宽推目标宽：chip 已不在 Composer 里，可用宽 =
        //     `min(栏宽 − 24, maxCardW) − 20`，与 chip 文案**无关**——上一版那条
        //     「写死数字会漂」的教训在这里被结构性地消掉了。
        const int midW = 186;    // 卡片宽 162 ⇒ availW 142，带 [90,210) 中心
        const int wideW = 444;   // 实盘中栏地板宽 ⇒ availW 400 > 340 ⇒ 必然顶到上限
        const int narrowW = 120; // 卡片宽 96 ⇒ availW 76 < 90 ⇒ 隐藏档（结构性死区，见下）

        auto hintBelowCard = [&]() {
            if (!hint->IsVisible() || !input) return false;
            const int rowBottom = input->GetY() + input->GetHeight();
            return hint->GetY() >= rowBottom && hint->GetY() >= imp->GetY() + imp->GetHeight();
        };

        m_promptBar->SetSize(midW, origH);
        const bool midVisible = hint->IsVisible();
        const bool midBelowCard = hintBelowCard();
        const bool midShortText = (hint->GetText() == "Enter 发送");

        m_promptBar->SetSize(narrowW, origH);
        const bool narrowHidden = !hint->IsVisible();

        m_promptBar->SetSize(wideW, origH);
        const bool wideVisible = hint->IsVisible();
        const bool wideFullText = (hint->GetText() == "Enter 发送 · Shift+Enter 换行");
        const bool wideBelowCard = hintBelowCard();
        // ★ 元断言：全文档下提示行必须**真的**被拉到 340 上限——只有 availW ≥ 340 才成立。
        //   它把「布局确实按宽度算过」钉在**输出侧**，不复刻待测的算式（复刻会一起漂）。
        const bool wideAtCap = (hint->GetWidth() == 340);

        m_promptBar->SetSize(origW, origH);

        const bool ok = compactW && midVisible && midBelowCard && midShortText &&
                        narrowHidden && wideVisible && wideFullText && wideBelowCard && wideAtCap;
        add("import-narrow-layout", ok,
            "impW=" + std::to_string(imp->GetWidth()) +
            " mid(vis=" + std::to_string(midVisible) + ",txt=" + std::to_string(midShortText) +
            ",below=" + std::to_string(midBelowCard) + ")" +
            " narrowHidden=" + std::to_string(narrowHidden) +
            " wide(vis=" + std::to_string(wideVisible) + ",txt=" + std::to_string(wideFullText) +
            ",below=" + std::to_string(wideBelowCard) + ",cap=" + std::to_string(wideAtCap) +
            ",w=" + std::to_string(wideW) + ")");
    }

    // 恢复状态并清理临时目录
    if (m_sess) m_sess->workspacePath = origWs;
    m_probeState.importProbeFilePath.clear();
    fs::remove_all(tempDir, ec);

    if (m_application) m_application->Exit();
}

void HarnessApp::AppendImportProbeSummary(std::string& json) {
    auto esc = [](const std::string& in) {
        std::string out;
        out.reserve(in.size() + 8);
        for (unsigned char c : in) {
            if (c == '"') out += "\\\"";
            else if (c == '\\') out += "\\\\";
            else if (c == '\n') out += "\\n";
            else if (c == '\r') out += "\\r";
            else if (c == '\t') out += "\\t";
            else out += static_cast<char>(c);
        }
        return out;
    };
    json += "  \"importProbe\": [";
    for (size_t i = 0; i < m_probeState.importProbeLog.size(); ++i) {
        const MdProbeRec& r = m_probeState.importProbeLog[i];
        json += (i ? ", " : "");
        char b[512];
        std::snprintf(b, sizeof(b),
                      "{\"phase\": \"%s\", \"matched\": %s, \"note\": \"%s\"}",
                      r.phase.c_str(), r.matched ? "true" : "false", esc(r.note).c_str());
        json += b;
    }
    json += "],\n";
}
