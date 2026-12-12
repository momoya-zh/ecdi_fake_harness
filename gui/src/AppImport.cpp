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
#include "ImageUtil.h"
#include "SessionStore.h"
#include "ThemeUsing.h"
#include "UiKit.h"
#include "ECDI/Decode/ImageDecoder.h"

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
#include <unordered_set>
#include <vector>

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
        ofn.lpstrFilter = L"所有文件 (*.*)\0*.*\0图片文件 (*.png;*.jpg;*.jpeg;*.gif;*.webp;*.bmp)\0*.png;*.jpg;*.jpeg;*.gif;*.webp;*.bmp\0\0";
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

    if (harness::img::IsImageExtension(PathToUtf8(srcPath.extension()))) {
        StageImageFromPath(srcPath);
        return;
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
    {
        std::unordered_set<std::string> prot;
        if (m_promptBar) {
            for (const auto& img : m_promptBar->GetImageAttachments()) prot.insert(img.relativePath);
            if (m_promptBar->HasAttachment() && m_promptBar->GetAttachment().has_value()) {
                prot.insert(m_promptBar->GetAttachment()->relativePath);
            }
        }
        if (m_sess) {
            for (const std::string& bid : m_sess->transcript.Order()) {
                if (const Block* b = m_sess->transcript.FindBlock(bid)) {
                    for (const auto& im : b->images) prot.insert(im);
                    size_t pos = 0;
                    while ((pos = b->text.find(".ecdi/imports/", pos)) != std::string::npos) {
                        size_t end = b->text.find_first_of(" \t\r\n\"')>]}", pos);
                        prot.insert(b->text.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
                        pos += 14;
                    }
                }
            }
        }
        struct ImpEntry { fs::path path; uint64_t size; fs::file_time_type mtime; };
        std::vector<ImpEntry> entries;
        uint64_t totalBytes = 0;
        for (const auto& de : fs::directory_iterator(importsDir, ec)) {
            if (!de.is_regular_file(ec)) continue;
            const std::string rel = ".ecdi/imports/" + PathToUtf8(de.path().filename());
            const uint64_t fsz = de.file_size(ec);
            totalBytes += fsz;
            if (prot.find(rel) == prot.end()) {
                entries.push_back({de.path(), fsz, de.last_write_time(ec)});
            }
        }
        constexpr size_t kMaxImportFiles = 100;
        constexpr uint64_t kMaxImportTotalBytes = 100ULL * 1024 * 1024;
        if (entries.size() > kMaxImportFiles || totalBytes > kMaxImportTotalBytes) {
            std::sort(entries.begin(), entries.end(), [](const ImpEntry& a, const ImpEntry& b) {
                return a.mtime < b.mtime;
            });
            size_t count = entries.size();
            for (const auto& e : entries) {
                if (count <= kMaxImportFiles && totalBytes <= kMaxImportTotalBytes) break;
                if (fs::remove(e.path, ec)) {
                    --count;
                    if (totalBytes >= e.size) totalBytes -= e.size;
                }
            }
        }
    }
    Relayout();
    RequestRepaint();
}

namespace {

std::string MakeImportStamp() {
    static unsigned long s_seq = 0;
    std::time_t now = std::time(nullptr);
    std::tm tmBuf{};
#if defined(_WIN32)
    localtime_s(&tmBuf, &now);
#else
    localtime_r(&now, &tmBuf);
#endif
    char buf[48]{};
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tmBuf);
    return std::string(buf) + "-" + std::to_string(++s_seq);
}

}  // namespace

bool HarnessApp::StageImageFromPath(const std::filesystem::path& srcPath) {
    if (!m_sess || m_sess->workspacePath.empty()) {
        AddNoticeRow("[导入图片失败] 当前会话未绑定有效工作区", kErrorDark);
        Relayout();
        RequestRepaint();
        return false;
    }
    if (m_promptBar && m_promptBar->GetImageAttachments().size() >= PromptBar::kMaxStagedImages) {
        AddNoticeRow("[导入图片失败] 单条消息最多附带 4 张图片", kWarn);
        Relayout();
        RequestRepaint();
        return false;
    }
    std::error_code ec;
    if (!fs::exists(srcPath, ec) || !fs::is_regular_file(srcPath, ec)) {
        AddNoticeRow("[导入图片失败] 指定的图片不存在或不是常规文件", kErrorDark);
        Relayout();
        RequestRepaint();
        return false;
    }
    const auto sz = fs::file_size(srcPath, ec);
    constexpr uintmax_t kMaxImportBytes = 10 * 1024 * 1024;
    if (sz == 0 || sz > kMaxImportBytes) {
        AddNoticeRow("[导入图片失败] 图片为空或超过 10MB 上限", kErrorDark);
        Relayout();
        RequestRepaint();
        return false;
    }

    std::string errStr;
    uint32_t probeW = 0, probeH = 0;
    if (!harness::img::ProbeImageDimensions(srcPath, probeW, probeH, errStr) ||
        static_cast<uint64_t>(probeW) * static_cast<uint64_t>(probeH) > harness::img::kMaxImagePixels) {
        AddNoticeRow("[导入图片失败] " + (errStr.empty() ? "图片分辨率超过 40MP 上限" : errStr), kErrorDark);
        Relayout();
        RequestRepaint();
        return false;
    }

    if (!SessionStore::EnsureEcdiDir(m_sess->workspacePath, errStr)) {
        AddNoticeRow("[导入图片失败] 初始化 .ecdi 目录失败: " + errStr, kErrorDark);
        Relayout();
        RequestRepaint();
        return false;
    }
    const fs::path importsDir = SessionStore::EcdiDir(m_sess->workspacePath) / "imports";
    fs::create_directories(importsDir, ec);

    const std::string stem = PathToUtf8(srcPath.stem());
    std::string ext = PathToUtf8(srcPath.extension());
    std::string lowerExt;
    for (unsigned char c : ext) lowerExt.push_back(static_cast<char>(std::tolower(c)));

    const std::string stamp = MakeImportStamp();
    std::string destName;
    fs::path destPath;
    if (lowerExt == ".bmp") {
        destName = stem + "-" + stamp + ".png";
        destPath = importsDir / WideFromUtf8Path(destName);
        if (!harness::img::ConvertImageFileToPng(srcPath, destPath, errStr)) {
            AddNoticeRow("[导入图片失败] BMP 转 PNG 失败: " + errStr, kErrorDark);
            Relayout();
            RequestRepaint();
            return false;
        }
    } else {
        destName = stem + "-" + stamp + ext;
        destPath = importsDir / WideFromUtf8Path(destName);
        fs::copy_file(srcPath, destPath, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            AddNoticeRow("[导入图片失败] 复制到工作区失败: " + ec.message(), kErrorDark);
            Relayout();
            RequestRepaint();
            return false;
        }
    }

    const ECDI::Image decoded = harness::img::DecodeImageFileSafe(
        destPath, kMaxImportBytes, harness::img::kMaxImagePixels, errStr);
    if (decoded.width <= 0 || decoded.height <= 0 || decoded.pixels.empty()) {
        fs::remove(destPath, ec);
        AddNoticeRow("[导入图片失败] " + (errStr.empty() ? "无法解码图片文件" : errStr), kErrorDark);
        Relayout();
        RequestRepaint();
        return false;
    }

    const auto finalSz = fs::file_size(destPath, ec);
    StagedImage si;
    si.displayName = PathToUtf8(srcPath.filename());
    si.relativePath = ".ecdi/imports/" + destName;
    si.fileSizeBytes = static_cast<long long>(finalSz);
    si.width = decoded.width;
    si.height = decoded.height;
    si.thumb = harness::img::DownscaleImageToFit(decoded, 96, 96);

    if (m_promptBar && !m_promptBar->AddImageAttachment(std::move(si))) {
        fs::remove(destPath, ec);
        return false;
    }
    Relayout();
    RequestRepaint();
    return true;
}

bool HarnessApp::StageClipboardImageBgra(const uint8_t* bgra, int w, int h) {
    if (!m_sess || m_sess->workspacePath.empty()) {
        AddNoticeRow("[粘贴截图失败] 当前会话未绑定有效工作区", kErrorDark);
        Relayout();
        RequestRepaint();
        return false;
    }
    if (m_promptBar && m_promptBar->GetImageAttachments().size() >= PromptBar::kMaxStagedImages) {
        AddNoticeRow("[粘贴截图失败] 单条消息最多附带 4 张图片", kWarn);
        Relayout();
        RequestRepaint();
        return false;
    }
    std::string errStr;
    if (!SessionStore::EnsureEcdiDir(m_sess->workspacePath, errStr)) {
        AddNoticeRow("[粘贴截图失败] 初始化 .ecdi 目录失败: " + errStr, kErrorDark);
        Relayout();
        RequestRepaint();
        return false;
    }
    std::error_code ec;
    const fs::path importsDir = SessionStore::EcdiDir(m_sess->workspacePath) / "imports";
    fs::create_directories(importsDir, ec);

    const std::string destName = "paste-" + MakeImportStamp() + ".png";
    const fs::path destPath = importsDir / WideFromUtf8Path(destName);
    if (!harness::img::EncodeBgraToPngFile(bgra, w, h, destPath, errStr)) {
        AddNoticeRow("[粘贴截图失败] PNG 编码失败: " + errStr, kErrorDark);
        Relayout();
        RequestRepaint();
        return false;
    }
    const auto sz = fs::file_size(destPath, ec);
    constexpr uintmax_t kMaxImportBytes = 10 * 1024 * 1024;
    if (sz == 0 || sz > kMaxImportBytes) {
        fs::remove(destPath, ec);
        AddNoticeRow("[粘贴截图失败] 截图体积超过 10MB 上限", kErrorDark);
        Relayout();
        RequestRepaint();
        return false;
    }

    const ECDI::Image fullImg = harness::img::MakePremultipliedImageFromBgra(bgra, w, h);
    StagedImage si;
    si.displayName = destName;
    si.relativePath = ".ecdi/imports/" + destName;
    si.fileSizeBytes = static_cast<long long>(sz);
    si.width = w;
    si.height = h;
    si.thumb = harness::img::DownscaleImageToFit(fullImg, 96, 96);

    if (m_promptBar && !m_promptBar->AddImageAttachment(std::move(si))) {
        fs::remove(destPath, ec);
        return false;
    }
    Relayout();
    RequestRepaint();
    return true;
}

bool HarnessApp::HandleClipboardPaste() {
    std::vector<uint8_t> bgra;
    int w = 0;
    int h = 0;
    bool hasNonEmptyText = false;
    std::vector<std::string> dropFiles;
    if (!harness::img::ReadClipboardImageBgra(bgra, w, h, hasNonEmptyText, dropFiles)) {
        return false;
    }
    if (hasNonEmptyText) {
        return false;
    }
    if (!dropFiles.empty()) {
        HandleDroppedFiles(dropFiles);
        return true;
    }
    if (!bgra.empty() && w > 0 && h > 0) {
        return StageClipboardImageBgra(bgra.data(), w, h);
    }
    return false;
}

void HarnessApp::HandleDroppedFiles(const std::vector<std::string>& paths) {
    if (!m_sess || !m_promptBar || m_promptBar->IsReadOnlyMode()) return;
    std::error_code ec;
    for (const std::string& pUtf8 : paths) {
        const fs::path p = WideFromUtf8Path(pUtf8);
        if (!fs::exists(p, ec) || !fs::is_regular_file(p, ec)) continue;
        if (harness::img::IsImageExtension(PathToUtf8(p.extension()))) {
            StageImageFromPath(p);
        } else {
            m_probeState.importProbeFilePath = p;
            HandleImportFile();
            m_probeState.importProbeFilePath.clear();
        }
    }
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
