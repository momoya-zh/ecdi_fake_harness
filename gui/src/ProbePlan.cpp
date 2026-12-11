#include "App.h"
#include "Json.h"

#include <ECDI/Widget/Button.h>
#include <ECDI/Widget/Label.h>
#include <ECDI/Widget/ScrollView.h>
#include <ECDI/Widget/TextBox.h>

#include <algorithm>

namespace {
std::string EscapeJsonStr(const std::string& s) {
    json::Value v;
    v.type = json::Value::Type::String;
    v.text = s;
    std::string d = v.Dump();
    if (d.size() >= 2 && d.front() == '"' && d.back() == '"') {
        return d.substr(1, d.size() - 2);
    }
    return s;
}
}  // namespace

void HarnessApp::RunPlanProbe() {
    if (m_probeState.planProbeDone || !m_sess || !m_window) return;
    if (m_sess->replay && !m_sess->replay->Empty()) return;

    std::vector<RowRec*> planRows;
    for (RowRec& r : m_sess->rows) {
        if (r.ask && r.askPlanCard) planRows.push_back(&r);
    }

    auto record = [&](const std::string& phase, bool matched, const std::string& detail) {
        PlanProbeRec rec;
        rec.phase = phase;
        rec.planRows = static_cast<int>(planRows.size());
        rec.answered1 = planRows.size() >= 1 && planRows[0]->answered;
        rec.answered2 = planRows.size() >= 2 && planRows[1]->answered;
        rec.permissionMode = m_sess ? m_sess->permissionMode : std::string();
        rec.matched = matched;
        rec.detail = detail;
        m_probeState.planProbeLog.push_back(std::move(rec));
    };

    auto clickBtn = [&](RowRec* row, ECDI::Button* btn) {
        if (!btn) return;
        Relayout();
        if (m_scroll && row) {
            m_scroll->SetContentOffset(0, std::clamp(row->y - 24, 0, m_scroll->GetMaxOffsetY()));
        }
        const ECDI::Point abs = btn->GetAbsolutePosition();
        SynthesizeClickAt(static_cast<int>(abs.x) + btn->GetWidth() / 2,
                          static_cast<int>(abs.y) + btn->GetHeight() / 2);
    };

    switch (m_probeState.planProbeStep) {
        case 0: {
            bool ok = planRows.size() == 2 &&
                      planRows[0]->planBodySv != nullptr &&
                      planRows[0]->planBodyLabel != nullptr &&
                      !planRows[0]->planBodyLabel->GetText().empty() &&
                      planRows[1]->planBodySv != nullptr &&
                      planRows[1]->planBodyLabel != nullptr &&
                      planRows[0]->clarifyOptionBtns.size() >= 2 &&
                      planRows[1]->clarifyOptionBtns.size() >= 2 &&
                      planRows[0]->allowBtn == nullptr &&
                      planRows[0]->denyBtn == nullptr &&
                      planRows[0]->clarifyInput != nullptr &&
                      planRows[0]->clarifySubmitBtn != nullptr &&
                      planRows[0]->clarifyDismissBtn != nullptr &&
                      m_sess->permissionMode == "edit";
            record("render", ok, ok ? "" : "unexpected plan card count, controls, or permissionMode");
            m_probeState.planProbeStep = 1;
            break;
        }
        case 1: {
            if (planRows.size() >= 1 && planRows[0]->clarifyInput && planRows[0]->clarifySubmitBtn) {
                planRows[0]->clarifyInput->SetText("请补充单测步骤");
                clickBtn(planRows[0], planRows[0]->clarifySubmitBtn);
            }
            bool ok = false;
            if (planRows.size() >= 1 && planRows[0]->timelineIdx < m_sess->timeline.size()) {
                const TimelineEntry& e = m_sess->timeline[planRows[0]->timelineIdx];
                ok = planRows[0]->answered && e.answer == "revise" &&
                     e.answerText == "请补充单测步骤" &&
                     planRows[0]->conclusion && planRows[0]->conclusion->IsVisible() &&
                     planRows[0]->planBodySv && planRows[0]->planBodySv->IsVisible();
            }
            record("revise-submit", ok, ok ? "" : "revise submit failed on plan card 1");
            m_probeState.planProbeStep = 2;
            break;
        }
        case 2: {
            if (planRows.size() >= 2 && planRows[1]->clarifyOptionBtns.size() >= 1 &&
                planRows[1]->clarifyOptionBtns[0]) {
                clickBtn(planRows[1], planRows[1]->clarifyOptionBtns[0]);
            }
            bool ok = false;
            if (planRows.size() >= 2 && planRows[1]->timelineIdx < m_sess->timeline.size()) {
                const TimelineEntry& e = m_sess->timeline[planRows[1]->timelineIdx];
                ok = planRows[1]->answered && e.answer == "approve_edit" &&
                     planRows[1]->conclusion && planRows[1]->conclusion->IsVisible() &&
                     !planRows[1]->clarifyOptionBtns[0]->IsVisible() &&
                     planRows[1]->planBodySv && planRows[1]->planBodySv->IsVisible();
            }
            record("approve-click", ok, ok ? "" : "approve click failed on plan card 2");
            m_probeState.planProbeStep = 3;
            break;
        }
        case 3: {
            RebuildTranscriptView();
            planRows.clear();
            for (RowRec& r : m_sess->rows) {
                if (r.ask && r.askPlanCard) planRows.push_back(&r);
            }
            const size_t dead = VerifyWidgetInvariants();
            bool ok = dead == 0 && planRows.size() == 2 &&
                      planRows[0]->answered && planRows[1]->answered &&
                      planRows[0]->conclusion && planRows[0]->conclusion->IsVisible() &&
                      planRows[1]->conclusion && planRows[1]->conclusion->IsVisible() &&
                      planRows[0]->planBodySv != nullptr && planRows[1]->planBodySv != nullptr &&
                      m_sess->permissionMode == "edit";
            record("rebuild", ok, ok ? "" : "rebuild lost plan card state or left dead refs");
            m_probeState.planProbeStep = 4;
            m_probeState.planProbeDone = true;
            break;
        }
        default:
            m_probeState.planProbeDone = true;
            break;
    }
}

void HarnessApp::AppendPlanProbeSummary(std::string& json) {
    json += "  \"planProbe\": [";
    for (size_t i = 0; i < m_probeState.planProbeLog.size(); ++i) {
        const PlanProbeRec& r = m_probeState.planProbeLog[i];
        if (i > 0) json += ", ";
        json += "{\"phase\": \"" + EscapeJsonStr(r.phase) +
                "\", \"planRows\": " + std::to_string(r.planRows) +
                ", \"answered1\": " + std::string(r.answered1 ? "true" : "false") +
                ", \"answered2\": " + std::string(r.answered2 ? "true" : "false") +
                ", \"permissionMode\": \"" + EscapeJsonStr(r.permissionMode) +
                "\", \"matched\": " + std::string(r.matched ? "true" : "false") +
                ", \"detail\": \"" + EscapeJsonStr(r.detail) + "\"}";
    }
    json += "],\n";
}
