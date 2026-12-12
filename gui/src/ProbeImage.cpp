// ============================================================
// 多模态图片与截图粘贴探针（--image-probe）
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "ImageUtil.h"
#include "ThemeUsing.h"
#include "UiKit.h"
#include "ECDI/Decode/ImageDecoder.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using harness::internal::PathToUtf8;
using harness::internal::WideFromUtf8Path;

void HarnessApp::RunImageProbe() {
    if (m_probeState.imageProbeDone) return;
    m_probeState.imageProbeDone = true;

    auto add = [this](const std::string& phase, bool matched, const std::string& note) {
        m_probeState.imageProbeLog.push_back(MdProbeRec{phase, matched, note});
    };

    std::error_code ec;
    const fs::path tempDir = fs::temp_directory_path(ec) / "ecdi_image_probe";
    fs::remove_all(tempDir, ec);
    fs::create_directories(tempDir, ec);

    const std::string origWs = m_sess ? m_sess->workspacePath : std::string();
    const int origBarH = m_promptBar ? m_promptBar->GetHeight() : 0;

    // 1. 生成合成 PNG 与测试文本文件
    const fs::path pngPath = tempDir / "shot.png";
    {
        const int w = 40;
        const int h = 30;
        std::vector<uint8_t> bgra(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
        for (int i = 0; i < w * h; ++i) {
            bgra[i * 4 + 0] = 200;
            bgra[i * 4 + 1] = 100;
            bgra[i * 4 + 2] = 40;
            bgra[i * 4 + 3] = 255;
        }
        std::string err;
        harness::img::EncodeBgraToPngFile(bgra.data(), w, h, pngPath, err);
    }
    const fs::path txtPath = tempDir / "note.txt";
    {
        std::ofstream ofs(txtPath, std::ios::binary);
        ofs << "hello drop\n";
    }

    if (m_sess) m_sess->workspacePath = PathToUtf8(tempDir);

    // Phase 1: stage-image
    {
        const bool staged = StageImageFromPath(pngPath);
        const bool hasImg = m_promptBar && m_promptBar->GetImageAttachments().size() == 1;
        const bool stripVis = m_promptBar && m_promptBar->imageStripPanel() &&
                              m_promptBar->imageStripPanel()->IsVisible();
        const bool grew = m_promptBar && (m_promptBar->GetHeight() > origBarH);
        bool thumbOk = false;
        bool diskOk = false;
        if (hasImg) {
            const StagedImage& si = m_promptBar->GetImageAttachments()[0];
            thumbOk = (si.thumb.width > 0 && si.thumb.height > 0 && !si.thumb.pixels.empty());
            diskOk = fs::exists(tempDir / WideFromUtf8Path(si.relativePath), ec);
        }
        const bool ok = staged && hasImg && stripVis && grew && thumbOk && diskOk;
        add("stage-image", ok, "staged=" + std::to_string(staged) + " thumbOk=" + std::to_string(thumbOk) +
            " grew=" + std::to_string(grew) + " diskOk=" + std::to_string(diskOk));
    }

    // Phase 2: stage-max-4
    {
        StageImageFromPath(pngPath);
        StageImageFromPath(pngPath);
        StageImageFromPath(pngPath);
        const bool fifthRejected = !StageImageFromPath(pngPath);
        const size_t count = m_promptBar ? m_promptBar->GetImageAttachments().size() : 0;
        const bool ok = fifthRejected && count == 4;
        add("stage-max-4", ok, "count=" + std::to_string(count) + " fifthRejected=" + std::to_string(fifthRejected));
    }

    // Phase 3: remove-image
    {
        if (m_promptBar) m_promptBar->RemoveImageAttachment(0);
        const size_t afterOne = m_promptBar ? m_promptBar->GetImageAttachments().size() : 99;
        if (m_promptBar) m_promptBar->ClearImageAttachments();
        const size_t afterClear = m_promptBar ? m_promptBar->GetImageAttachments().size() : 99;
        const bool stripHidden = m_promptBar && m_promptBar->imageStripPanel() &&
                                 !m_promptBar->imageStripPanel()->IsVisible();
        const bool restoredH = m_promptBar && (m_promptBar->GetHeight() == origBarH);
        const bool ok = (afterOne == 3) && (afterClear == 0) && stripHidden && restoredH;
        add("remove-image", ok, "afterOne=" + std::to_string(afterOne) + " afterClear=" + std::to_string(afterClear));
    }

    // Phase 4: clipboard-bgra-roundtrip (alpha == 0 fixup)
    {
        const int cw = 32;
        const int ch = 24;
        std::vector<uint8_t> zeroAlphaBgra(static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4, 0);
        for (int i = 0; i < cw * ch; ++i) {
            zeroAlphaBgra[i * 4 + 0] = 30;
            zeroAlphaBgra[i * 4 + 1] = 180;
            zeroAlphaBgra[i * 4 + 2] = 240;
            zeroAlphaBgra[i * 4 + 3] = 0; // Windows XRGB screenshot trap
        }
        const bool okPaste = StageClipboardImageBgra(zeroAlphaBgra.data(), cw, ch);
        bool decodedOk = false;
        if (okPaste && m_promptBar && m_promptBar->GetImageAttachments().size() == 1) {
            const fs::path pastedFile = tempDir / WideFromUtf8Path(m_promptBar->GetImageAttachments()[0].relativePath);
            const ECDI::Image dec = ECDI::Decode::DecodeFile(PathToUtf8(pastedFile));
            decodedOk = (dec.width == cw && dec.height == ch && dec.pixels.size() >= 4 && dec.pixels[3] == 255);
        }
        if (m_promptBar) m_promptBar->ClearImageAttachments();
        add("clipboard-bgra-roundtrip", okPaste && decodedOk,
            "okPaste=" + std::to_string(okPaste) + " decodedOk=" + std::to_string(decodedOk));
    }

    // Phase 5: drop-files (1 image + 1 txt)
    {
        HandleDroppedFiles({PathToUtf8(pngPath), PathToUtf8(txtPath)});
        const size_t imgCount = m_promptBar ? m_promptBar->GetImageAttachments().size() : 0;
        const bool hasFileAtt = m_promptBar && m_promptBar->HasAttachment();
        const bool ok = (imgCount == 1) && hasFileAtt;
        if (m_promptBar) {
            m_promptBar->ClearAttachment();
            m_promptBar->ClearImageAttachments();
        }
        add("drop-files", ok, "imgCount=" + std::to_string(imgCount) + " hasFileAtt=" + std::to_string(hasFileAtt));
    }

    // Phase 6: submit-with-images
    {
        StageImageFromPath(pngPath);
        StageImageFromPath(pngPath);
        std::string sentText;
        std::vector<std::string> sentImgs;
        if (m_promptBar) {
            m_promptBar->SetOnSendEx([&](const std::string& t, const std::vector<std::string>& imgs) {
                sentText = t;
                sentImgs = imgs;
            });
            if (m_promptBar->input()) m_promptBar->input()->SetText("");
            m_promptBar->Submit();
        }
        const bool cleared = m_promptBar && !m_promptBar->HasImageAttachments();
        const bool ok = !sentText.empty() && sentImgs.size() == 2 && cleared;
        add("submit-with-images", ok, "imgs=" + std::to_string(sentImgs.size()) + " cleared=" + std::to_string(cleared));
    }

    // Phase 7: bubble-and-preview-drawimage
    {
        size_t userThumbs = 0;
        if (m_sess) {
            for (const RowRec& r : m_sess->rows) {
                if (!r.userImageThumbs.empty()) {
                    userThumbs += r.userImageThumbs.size();
                }
            }
        }
        const size_t deadRefs = VerifyWidgetInvariants();
        const bool previewOk = OpenPreview(PathToUtf8(pngPath)) && m_previewIsImage && m_previewImage.width > 0;
        SetPreviewVisible(false);
        const bool ok = (userThumbs >= 1) && (deadRefs == 0) && previewOk;
        add("bubble-and-preview-drawimage", ok,
            "userThumbs=" + std::to_string(userThumbs) +
            " deadRefs=" + std::to_string(deadRefs) +
            " previewOk=" + std::to_string(previewOk));
    }

    // Phase 8: reject-pixel-bomb (20000x20000 = 400MP > 40MP limit)
    {
        const fs::path bombPath = tempDir / "bomb.png";
        {
            static constexpr uint8_t kBombPng[] = {
                0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A,
                0x00, 0x00, 0x00, 0x0D, 'I', 'H', 'D', 'R',
                0x00, 0x00, 0x4E, 0x20, // width = 20000
                0x00, 0x00, 0x4E, 0x20, // height = 20000
                0x08, 0x06, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, // dummy CRC
                0x00, 0x00, 0x00, 0x00, 'I', 'E', 'N', 'D',
                0xAE, 0x42, 0x60, 0x82
            };
            std::ofstream ofs(bombPath, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(kBombPng), sizeof(kBombPng));
        }
        const size_t beforeAtt = m_promptBar ? m_promptBar->GetImageAttachments().size() : 0;
        const bool stageRejected = !StageImageFromPath(bombPath);
        const size_t afterAtt = m_promptBar ? m_promptBar->GetImageAttachments().size() : 0;
        const bool previewRejected = !OpenPreview(PathToUtf8(bombPath)) && !m_previewError.empty();
        SetPreviewVisible(false);
        const bool ok = stageRejected && (afterAtt == beforeAtt) && previewRejected;
        add("reject-pixel-bomb", ok,
            "stageRejected=" + std::to_string(stageRejected) +
            " previewRejected=" + std::to_string(previewRejected));
    }

    if (m_sess) m_sess->workspacePath = origWs;
    fs::remove_all(tempDir, ec);

    if (m_application) m_application->Exit();
}

void HarnessApp::AppendImageProbeSummary(std::string& json) {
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
    json += "  \"imageProbe\": [";
    for (size_t i = 0; i < m_probeState.imageProbeLog.size(); ++i) {
        const MdProbeRec& r = m_probeState.imageProbeLog[i];
        json += (i ? ", " : "");
        char b[512];
        std::snprintf(b, sizeof(b),
                      "{\"phase\": \"%s\", \"matched\": %s, \"note\": \"%s\"}",
                      r.phase.c_str(), r.matched ? "true" : "false", esc(r.note).c_str());
        json += b;
    }
    json += "],\n";
}
