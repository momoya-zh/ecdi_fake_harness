// ============================================================
// --checkpoint-probe：变更文件 Diff 审阅抽屉 + 回合级检查点/撤销判据
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "ThemeUsing.h"

#include "ECDI/Widget/Button.h"
#include "ECDI/Widget/Label.h"
#include "ECDI/Widget/Panel.h"
#include "ECDI/Widget/ScrollView.h"

#include <cstdio>
#include <string>
#include <vector>

void HarnessApp::RunCheckpointProbe() {
    if (m_probeState.checkpointProbeDone) return;
    m_probeState.checkpointProbeDone = true;

    auto add = [this](const std::string& phase, bool matched, const std::string& note) {
        m_probeState.checkpointProbeLog.push_back(MdProbeRec{phase, matched, note});
    };

    // 1. cap-and-model：hello.caps 含 checkpoints，解析到 Turn 1（active, 2 files）与 Turn 2（reverted, 1 file）
    {
        const bool hasCap = m_sess && m_sess->hasCheckpointsCap;
        const size_t cpCount = m_sess ? m_sess->checkpoints.size() : 0;
        bool t1Ok = false;
        bool t2Ok = false;
        if (m_sess && cpCount == 2) {
            const auto& c1 = m_sess->checkpoints[0];
            const auto& c2 = m_sess->checkpoints[1];
            t1Ok = (c1.turn == 1 && !c1.reverted && c1.files.size() == 2);
            t2Ok = (c2.turn == 2 && c2.reverted && c2.files.size() == 1);
        }
        add("cap-and-model", hasCap && t1Ok && t2Ok,
            "hasCap=" + std::to_string(hasCap) + " cpCount=" + std::to_string(cpCount) +
            " t1Ok=" + std::to_string(t1Ok) + " t2Ok=" + std::to_string(t2Ok));
    }

    // 2. changes-summary：排除已撤销的 Turn 2，只统计 Turn 1 的 +4/-1
    {
        auto changes = CollectSessionFileChanges();
        const bool countOk = (changes.size() == 2);
        int totAdd = 0;
        int totRem = 0;
        for (const auto& c : changes) {
            totAdd += c.added;
            totRem += c.removed;
        }
        const bool chipVis = m_hud.convDiffChip && m_hud.convDiffChip->IsVisible();
        const bool cardVis = m_hud.inspChangesCard && m_hud.inspChangesCard->IsVisible();
        const bool ok = countOk && totAdd == 4 && totRem == 1 && chipVis && cardVis;
        add("changes-summary", ok,
            "files=" + std::to_string(changes.size()) + " +" + std::to_string(totAdd) +
            " -" + std::to_string(totRem) + " chipVis=" + std::to_string(chipVis) +
            " cardVis=" + std::to_string(cardVis));
    }

    // 3. open-diff-drawer：打开 Diff 审阅抽屉，渲染 Unified Diff 行
    {
        const bool opened = OpenDiffPreview("src/app.cpp", 1);
        const bool modeOk = (m_previewOpen && m_previewMode == PreviewMode::Diff);
        const bool diffOk = (m_previewDiffRawText.find("@@ ") != std::string::npos &&
                             m_previewDiffRawText.find("+int x = 10;") != std::string::npos);
        const size_t bodyChildren = m_hud.previewBody ? m_hud.previewBody->GetChildCount() : 0;
        const bool ok = opened && modeOk && diffOk && bodyChildren >= 5;
        add("open-diff-drawer", ok,
            "opened=" + std::to_string(opened) + " modeOk=" + std::to_string(modeOk) +
            " bodyChildren=" + std::to_string(bodyChildren));
    }

    // 3b. diff-drawer-layout：校验全宽填充、底栏不裁切、胶囊可滚动与行宽一致
    {
        const int panelW = m_hud.previewPanel ? m_hud.previewPanel->GetWidth() : 0;
        const int innerW = panelW - 28;
        const int svW = m_hud.previewSv ? m_hud.previewSv->GetWidth() : 0;
        const int barW = m_hud.previewDiffBar ? m_hud.previewDiffBar->GetWidth() : 0;
        const int filesW = m_hud.previewDiffFiles ? m_hud.previewDiffFiles->GetWidth() : 0;
        ECDI::Widget* head = (m_hud.previewPanel && m_hud.previewPanel->GetChildCount() > 0)
                                 ? m_hud.previewPanel->GetChildAt(0)
                                 : nullptr;
        ECDI::Widget* foot = (m_hud.previewPanel && m_hud.previewPanel->GetChildCount() > 3)
                                 ? m_hud.previewPanel->GetChildAt(3)
                                 : nullptr;
        const bool widthsOk = (panelW >= 440 && svW == innerW && barW == innerW &&
                               filesW == innerW && head && head->GetWidth() == innerW &&
                               foot && foot->GetWidth() == innerW);
        auto btnFits = [foot](ECDI::Button* b) {
            return b && b->IsVisible() && foot && (b->GetX() + b->GetWidth() <= foot->GetWidth());
        };
        const bool footOk = btnFits(m_hud.previewRawBtn) && btnFits(m_hud.previewRevealBtn) &&
                            btnFits(m_hud.previewCopyBtn) && btnFits(m_hud.previewCopyDiffBtn);
        int uniformRowW = -1;
        bool rowsOk = true;
        if (m_hud.previewBody) {
            for (size_t i = 0; i < m_hud.previewBody->GetChildCount(); ++i) {
                if (auto* rp = dynamic_cast<ECDI::Panel*>(m_hud.previewBody->GetChildAt(i))) {
                    if (uniformRowW < 0) uniformRowW = rp->GetWidth();
                    if (rp->GetWidth() != uniformRowW) rowsOk = false;
                }
            }
        }
        rowsOk = rowsOk && (uniformRowW >= svW - 12);
        const bool extentsOk = m_hud.previewDiffTurns && m_hud.previewDiffTurns->GetContentExtent().width > 0 &&
                               m_hud.previewDiffFiles && m_hud.previewDiffFiles->GetContentExtent().width > 0;
        add("diff-drawer-layout", widthsOk && footOk && rowsOk && extentsOk,
            "panelW=" + std::to_string(panelW) + " innerW=" + std::to_string(innerW) +
            " widthsOk=" + std::to_string(widthsOk) + " footOk=" + std::to_string(footOk) +
            " rowsOk=" + std::to_string(rowsOk) + " extentsOk=" + std::to_string(extentsOk));
    }

    // 4. diff-syntax-coloring：验证 BuildDiffLineSpans 与 LangFromFilePath
    {
        const CodeSyntaxPalette pal{kSynKw, kSynType, kSynStr, kSynNum, kSynCmt};
        auto plusSpans = BuildDiffLineSpans("     1 │ ", "+int x = 10;", "cpp", pal,
                                            kOkDark, kErrorDark, kAccentInk, kDarkMuted, false);
        auto minusSpans = BuildDiffLineSpans("   1   │ ", "-return \"ok\";", "go", pal,
                                             kOkDark, kErrorDark, kAccentInk, kDarkMuted, false);
        const bool langOk = (LangFromFilePath("src/app.cpp") == "cpp" &&
                             LangFromFilePath("core/main.go") == "go" &&
                             LangFromFilePath("tools/run.py") == "py");
        const bool ok = langOk && plusSpans.size() >= 3 && minusSpans.size() >= 3;
        add("diff-syntax-coloring", ok,
            "langOk=" + std::to_string(langOk) +
            " plusSpans=" + std::to_string(plusSpans.size()) +
            " minusSpans=" + std::to_string(minusSpans.size()));
    }

    // 5. switch-turn-and-file：切到 Turn 1 的 created 文件与已撤销的 Turn 2
    {
        const bool ok1 = OpenDiffPreview("src/helper.h", 1);
        const bool createdDiffOk = (m_previewDiffRawText.find("--- /dev/null") != std::string::npos);
        const bool ok2 = OpenDiffPreview("src/app.cpp", 2);
        const bool revertedBtnOk = (m_hud.previewRollbackBtn &&
                                    m_hud.previewRollbackBtn->GetText() == "已撤销" &&
                                    !m_hud.previewRollbackBtn->IsEnabled());
        const bool ok = ok1 && createdDiffOk && ok2 && revertedBtnOk;
        add("switch-turn-and-file", ok,
            "createdDiffOk=" + std::to_string(createdDiffOk) +
            " revertedBtnOk=" + std::to_string(revertedBtnOk));
    }

    // 6. toggle-raw-and-close：切回原文模式再 Esc 关闭，零悬垂引用
    {
        (void)OpenPreview("src/app.cpp");
        const bool fileModeOk = (m_previewMode == PreviewMode::File);
        SynthesizeKey(ECDI::KeyCode::Escape, false);
        const bool closedOk = !m_previewOpen;
        const size_t deadRefs = VerifyWidgetInvariants();
        add("toggle-raw-and-close", fileModeOk && closedOk && deadRefs == 0,
            "fileModeOk=" + std::to_string(fileModeOk) +
            " closedOk=" + std::to_string(closedOk) +
            " deadRefs=" + std::to_string(deadRefs));
    }

    // 7. replay-rollback-guard：回放会话调用 RequestCheckpointRollback 安全拦截
    {
        const size_t beforeRows = m_sess ? m_sess->rows.size() : 0;
        RequestCheckpointRollback(1);
        const size_t afterRows = m_sess ? m_sess->rows.size() : 0;
        add("replay-rollback-guard", afterRows == beforeRows + 1,
            "before=" + std::to_string(beforeRows) + " after=" + std::to_string(afterRows));
    }

    if (m_application) m_application->Exit();
}

void HarnessApp::AppendCheckpointProbeSummary(std::string& json) {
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
    json += "  \"checkpointProbe\": [";
    for (size_t i = 0; i < m_probeState.checkpointProbeLog.size(); ++i) {
        const MdProbeRec& r = m_probeState.checkpointProbeLog[i];
        json += (i ? ", " : "");
        char b[512];
        std::snprintf(b, sizeof(b),
                      "{\"phase\": \"%s\", \"matched\": %s, \"note\": \"%s\"}",
                      r.phase.c_str(), r.matched ? "true" : "false", esc(r.note).c_str());
        json += b;
    }
    json += "],\n";
}
