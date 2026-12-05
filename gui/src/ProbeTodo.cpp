// ============================================================
// 待办清单探针（--todo-probe，`todo_write`，2026-12-05）
// ------------------------------------------------------------
// 守的是四件「界面错了也看不出来」的事：
//   ① **合并**：一份清单 3 次更新 ⇒ 只许 1 张可见，旧行必须真的被藏起来；
//   ② **内容**：标题是进度（`› 待办 1/3`），正文含三种状态符号（`[x]`/`[~]`/`[ ]`）；
//   ③ **非法不顶掉**：写错参数的那次自己可见（错误要看得见），但**不**替换有效清单；
//   ④ **重建稳定**：整树重建后三条仍然成立（合并规则是确定性的，不是一次性的）。
//
// ★ 全部只读**界面事实**（可见行数 / 标题文本 / span 状态）。一条也不回查模型：
//   「模型记对了、界面画错了」恰恰是这里最该抓的缺陷，回查模型会把它抵消掉。
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "ThemeUsing.h"

#include <chrono>
#include <cstdio>
#include <string>

namespace {

const char* BoolText(bool v) { return v ? "true" : "false"; }

struct TodoSnapshot {
    int listsVisible = 0;
    int invalidRows = 0;
    int hiddenTodoRows = 0;
    std::string title;         // 第一张可见清单的标题
    std::string invalidTitle;  // 第一张可见「参数无效」行的标题
    bool glyphs = false;
};

}  // namespace

void HarnessApp::RunTodoProbe() {
    if (!m_sess || m_sess->rows.empty()) {
        // 没有行 = 夹具还没到（或没配夹具）。不立刻判死：等一帧再回来看。
        const auto now = std::chrono::steady_clock::now();
        if (m_probeState.todoProbeStep > 0 && now < m_probeState.todoProbeNextAt) return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (m_probeState.todoProbeStep > 0 && now < m_probeState.todoProbeNextAt) return;

    // 采样：遍历行，按 `TodoOwnerCallId` / `TodoRowIsList` 分类。
    //   ★ 这两个判定是**界面真正用的那两个**（TodoRow.cpp 单一实现），
    //     探针不另写一份——否则测的是自己。
    auto sample = [this]() -> TodoSnapshot {
        TodoSnapshot s;
        for (const RowRec& r : m_sess->rows) {
            if (r.blockId.empty()) continue;
            const Block* b = m_sess->transcript.FindBlock(r.blockId);
            if (!b) continue;
            const std::string owner = TodoOwnerCallId(*b);
            if (owner.empty()) continue;

            const bool visible = r.panel && r.panel->IsVisible();
            const bool parseable = TodoRowIsList(owner);
            const bool isCallRow = (b->kind == "tool_call");

            if (!visible) {
                ++s.hiddenTodoRows;
                continue;
            }
            if (parseable && isCallRow) {
                ++s.listsVisible;
                if (s.title.empty() && r.headerBtn) s.title = r.headerBtn->GetText();
                // ★ 三项态符号齐全是「正文按状态分支」的唯一公开可读证据。
                //   ★ 为什么不是「删除线生效」：`TextWidget` 的 span 状态查询
                //     （`HasActiveSpans` / `SpansActiveForLayout`）在 ECDI 侧是
                //     **protected**，没有公开读法 ⇒ 删除线**不可机检**。本探针
                //     不假装测了它，只守"符号生成正确"，边界写在此处与文档里。
                if (s.listsVisible == 1 && r.label) {
                    const std::string& text = r.label->GetText();
                    s.glyphs = text.find("[x]") != std::string::npos &&
                               text.find("[~]") != std::string::npos &&
                               text.find("[ ]") != std::string::npos;
                }
            } else if (!parseable) {
                ++s.invalidRows;
                if (s.invalidTitle.empty() && isCallRow && r.headerBtn) {
                    s.invalidTitle = r.headerBtn->GetText();
                }
            }
        }
        return s;
    };

    auto rec = [this, &sample](const char* phase, bool matched, std::string note) {
        const TodoSnapshot s = sample();
        TodoProbeRec r;
        r.phase = phase;
        r.listsVisible = s.listsVisible;
        r.invalidRows = s.invalidRows;
        r.hiddenTodoRows = s.hiddenTodoRows;
        r.title = s.title;
        r.invalidTitle = s.invalidTitle;
        r.glyphs = s.glyphs;
        r.matched = matched;
        r.note = std::move(note);
        m_probeState.todoProbeLog.push_back(std::move(r));
    };

    switch (m_probeState.todoProbeStep) {
        case 0: {
            // 先给布局一帧：可见性与 `Relayout` 算出的行几何都在这一帧落地。
            m_probeState.todoProbeStep = 1;
            m_probeState.todoProbeNextAt = now + std::chrono::milliseconds(200);
            return;
        }
        case 1: {
            const TodoSnapshot s = sample();
            // ① 合并：1 张可见清单；被隐藏的应是旧清单的 call + result 共 2 行。
            //    非法那次有自己的 2 行（call + result），故 invalidRows 也应是 2。
            char note[240];
            std::snprintf(note, sizeof(note),
                          "lists=%d invalid=%d hidden=%d title=%s", s.listsVisible, s.invalidRows,
                          s.hiddenTodoRows, s.title.c_str());
            rec("merge-single", s.listsVisible == 1 && s.hiddenTodoRows == 2, note);
            m_probeState.todoProbeStep = 2;
            m_probeState.todoProbeNextAt = now;
            return;
        }
        case 2: {
            const TodoSnapshot s = sample();
            // ② 内容：标题是进度而不是工具名；正文走 spans（删除线的前提）。
            rec("list-content", s.title == "\u203a \u5f85\u529e 1/3" && s.glyphs,
                "title=" + s.title + " glyphs=" + BoolText(s.glyphs));
            m_probeState.todoProbeStep = 3;
            m_probeState.todoProbeNextAt = now;
            return;
        }
        case 3: {
            const TodoSnapshot s = sample();
            // ③ 非法不顶掉：错误行自己可见（2 行），且标题明说「参数无效」；
            //    同时有效清单仍在、标题仍是 1/3 —— 这一条与 ① 的 title 断言**不同**：
            //    ① 只查"有几张"，这里查"没被那句错误顶掉"。
            const bool badTitle = s.invalidTitle.find("\u53c2\u6570\u65e0\u6548") != std::string::npos;
            rec("invalid-shown", s.invalidRows == 2 && badTitle && s.listsVisible == 1 &&
                                    s.title == "\u203a \u5f85\u529e 1/3",
                "invalid=" + std::to_string(s.invalidRows) + " invalidTitle=" + s.invalidTitle +
                    " listTitle=" + s.title);
            // ④ 重建：走的是与「切主题 / 换会话」同一条 Level-1 重建路径。
            RebuildTranscriptView();
            m_probeState.todoProbeStep = 4;
            m_probeState.todoProbeNextAt = now + std::chrono::milliseconds(200);
            return;
        }
        case 4: {
            const TodoSnapshot s = sample();
            const bool ok = s.listsVisible == 1 && s.hiddenTodoRows == 2 && s.invalidRows == 2 &&
                            s.title == "\u203a \u5f85\u529e 1/3" && s.glyphs;
            rec("replay-rebuild", ok,
                "lists=" + std::to_string(s.listsVisible) +
                    " hidden=" + std::to_string(s.hiddenTodoRows) +
                    " invalid=" + std::to_string(s.invalidRows) + " title=" + s.title);
            m_probeState.todoProbeStep = 5;
            m_probeState.todoProbeDone = true;
            return;
        }
        default:
            m_probeState.todoProbeDone = true;
            return;
    }
}

void HarnessApp::AppendTodoProbeSummary(std::string& json) {
    json += "  \"todoProbe\": [";
    for (size_t i = 0; i < m_probeState.todoProbeLog.size(); ++i) {
        const TodoProbeRec& r = m_probeState.todoProbeLog[i];
        json += (i ? ", " : "");
        char b[720];
        std::snprintf(b, sizeof(b),
                      "{\"phase\": \"%s\", \"listsVisible\": %d, \"invalidRows\": %d, "
                      "\"hiddenTodoRows\": %d, \"title\": \"%s\", \"invalidTitle\": \"%s\", "
                      "\"glyphs\": %s, \"matched\": %s, \"note\": \"%s\"}",
                      r.phase.c_str(), r.listsVisible, r.invalidRows, r.hiddenTodoRows,
                      r.title.c_str(), r.invalidTitle.c_str(), BoolText(r.glyphs),
                      BoolText(r.matched), r.note.c_str());
        json += b;
    }
    json += "],\n";
}
