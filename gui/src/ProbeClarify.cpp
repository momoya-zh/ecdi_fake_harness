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

void HarnessApp::RunClarifyProbe() {
    if (m_probeState.clarifyProbeDone || !m_sess || !m_window) return;
    if (m_sess->replay && !m_sess->replay->Empty()) return;

    std::vector<RowRec*> clarifyRows;
    for (RowRec& r : m_sess->rows) {
        if (r.ask && r.askClarify) clarifyRows.push_back(&r);
    }

    auto record = [&](const std::string& phase, bool matched, const std::string& detail) {
        ClarifyProbeRec rec;
        rec.phase = phase;
        rec.clarifyRows = static_cast<int>(clarifyRows.size());
        rec.answered1 = clarifyRows.size() >= 1 && clarifyRows[0]->answered;
        rec.answered2 = clarifyRows.size() >= 2 && clarifyRows[1]->answered;
        rec.matched = matched;
        rec.detail = detail;
        m_probeState.clarifyProbeLog.push_back(std::move(rec));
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

    switch (m_probeState.clarifyProbeStep) {
        case 0: {
            bool ok = clarifyRows.size() == 2 &&
                      clarifyRows[0]->clarifyOptionBtns.size() == 2 &&
                      clarifyRows[1]->clarifyOptionBtns.size() == 3 &&
                      clarifyRows[0]->allowBtn == nullptr &&
                      clarifyRows[0]->denyBtn == nullptr &&
                      clarifyRows[0]->clarifyInput != nullptr &&
                      clarifyRows[0]->clarifySubmitBtn != nullptr &&
                      clarifyRows[0]->clarifyDismissBtn != nullptr;
            record("render", ok, ok ? "" : "unexpected clarify card count or controls");
            m_probeState.clarifyProbeStep = 1;
            break;
        }
        case 1: {
            if (clarifyRows.size() >= 1 && clarifyRows[0]->clarifyOptionBtns.size() >= 1 &&
                clarifyRows[0]->clarifyOptionBtns[0]) {
                clickBtn(clarifyRows[0], clarifyRows[0]->clarifyOptionBtns[0]);
            }
            bool ok = clarifyRows.size() >= 1 && clarifyRows[0]->answered &&
                      clarifyRows[0]->answer == "1" &&
                      clarifyRows[0]->conclusion && clarifyRows[0]->conclusion->IsVisible() &&
                      !clarifyRows[0]->clarifyOptionBtns[0]->IsVisible();
            record("single-click", ok, ok ? "" : "single-select click did not resolve clarify card 1");
            m_probeState.clarifyProbeStep = 2;
            break;
        }
        case 2: {
            if (clarifyRows.size() >= 2 && clarifyRows[1]->clarifyOptionBtns.size() >= 3) {
                if (clarifyRows[1]->clarifyOptionBtns[0]) clickBtn(clarifyRows[1], clarifyRows[1]->clarifyOptionBtns[0]);
                if (clarifyRows[1]->clarifyOptionBtns[2]) clickBtn(clarifyRows[1], clarifyRows[1]->clarifyOptionBtns[2]);
                if (clarifyRows[1]->clarifyInput) clarifyRows[1]->clarifyInput->SetText("补充说明");
                if (clarifyRows[1]->clarifySubmitBtn) clickBtn(clarifyRows[1], clarifyRows[1]->clarifySubmitBtn);
            }
            bool ok = false;
            if (clarifyRows.size() >= 2 && clarifyRows[1]->timelineIdx < m_sess->timeline.size()) {
                const TimelineEntry& e = m_sess->timeline[clarifyRows[1]->timelineIdx];
                ok = clarifyRows[1]->answered && e.answer == "multi" &&
                     e.answerChoices.size() == 2 && e.answerChoices[0] == "1" &&
                     e.answerChoices[1] == "3" && e.answerText == "补充说明" &&
                     clarifyRows[1]->conclusion && clarifyRows[1]->conclusion->IsVisible();
            }
            record("multi-submit", ok, ok ? "" : "multi-select + custom submit failed");
            m_probeState.clarifyProbeStep = 3;
            break;
        }
        case 3: {
            RebuildTranscriptView();
            clarifyRows.clear();
            for (RowRec& r : m_sess->rows) {
                if (r.ask && r.askClarify) clarifyRows.push_back(&r);
            }
            const size_t dead = VerifyWidgetInvariants();
            bool ok = dead == 0 && clarifyRows.size() == 2 &&
                      clarifyRows[0]->answered && clarifyRows[1]->answered &&
                      clarifyRows[0]->conclusion && clarifyRows[0]->conclusion->IsVisible() &&
                      clarifyRows[1]->conclusion && clarifyRows[1]->conclusion->IsVisible();
            record("rebuild", ok, ok ? "" : "rebuild lost clarify answered state or left dead refs");
            m_probeState.clarifyProbeStep = 4;
            m_probeState.clarifyProbeDone = true;
            break;
        }
        default:
            m_probeState.clarifyProbeDone = true;
            break;
    }
}

void HarnessApp::AppendClarifyProbeSummary(std::string& json) {
    json += "  \"clarifyProbe\": [";
    for (size_t i = 0; i < m_probeState.clarifyProbeLog.size(); ++i) {
        const ClarifyProbeRec& r = m_probeState.clarifyProbeLog[i];
        if (i > 0) json += ", ";
        json += "{\"phase\": \"" + EscapeJsonStr(r.phase) +
                "\", \"clarifyRows\": " + std::to_string(r.clarifyRows) +
                ", \"answered1\": " + std::string(r.answered1 ? "true" : "false") +
                ", \"answered2\": " + std::string(r.answered2 ? "true" : "false") +
                ", \"matched\": " + std::string(r.matched ? "true" : "false") +
                ", \"detail\": \"" + EscapeJsonStr(r.detail) + "\"}";
    }
    json += "],\n";
}
