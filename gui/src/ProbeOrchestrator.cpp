// ============================================================
// --orchestrator-probe：双模型编排器 cap / 阶段切换 / chip 前缀判据
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "Json.h"
#include "ThemeUsing.h"

#include "ECDI/Widget/Button.h"

#include <cstdio>
#include <string>
#include <vector>

void HarnessApp::RunOrchestratorProbe() {
    if (m_probeState.orchestratorProbeDone) return;
    m_probeState.orchestratorProbeDone = true;

    auto add = [this](const std::string& phase, bool matched, const std::string& note) {
        m_probeState.orchestratorProbeLog.push_back(MdProbeRec{phase, matched, note});
    };

    if (!m_sess) {
        add("cap-and-hello", false, "no active session");
        return;
    }

    // 1. cap-and-hello：hello.caps 含 orchestrator 且解析到 planner/executor 配置
    const bool helloOk =
        m_sess->hasOrchestratorCap &&
        m_sess->orchestratorEnabled &&
        !m_sess->orchPlannerModel.empty() &&
        !m_sess->orchExecutorModel.empty();
    add("cap-and-hello", helloOk,
        "cap=" + std::to_string(m_sess->hasOrchestratorCap ? 1 : 0) +
        " planner=" + m_sess->orchPlannerModel +
        " executor=" + m_sess->orchExecutorModel);

    // 2. phase-handoff：夹具中经历 execute -> plan -> execute 三次切换，终态为 execute，handoffCount == 3
    const bool handoffOk =
        (m_sess->orchestratorPhase == "execute") &&
        (m_sess->orchHandoffCount == 3) &&
        (m_sess->modelName == "u2-flash") &&
        (m_sess->ctxCapacity == 1048576);
    add("phase-handoff", handoffOk,
        "phase=" + m_sess->orchestratorPhase +
        " handoffs=" + std::to_string(m_sess->orchHandoffCount) +
        " model=" + m_sess->modelName +
        " ctx=" + std::to_string(m_sess->ctxCapacity));

    // 3. chip-prefix：UpdateModelChip 在 execute 阶段输出带 "[实施] " 前缀，且切换回 plan 时变为 "[规划] "
    UpdateModelChip();
    const std::string execChip = m_hud.modelChip ? m_hud.modelChip->GetText() : std::string();
    const std::string savedPhase = m_sess->orchestratorPhase;
    m_sess->orchestratorPhase = "plan";
    UpdateModelChip();
    const std::string planChip = m_hud.modelChip ? m_hud.modelChip->GetText() : std::string();
    m_sess->orchestratorPhase = savedPhase;
    UpdateModelChip();
    const bool chipOk =
        (execChip.find("[实施]") != std::string::npos) &&
        (planChip.find("[规划]") != std::string::npos);
    add("chip-prefix", chipOk, "exec=" + execChip + " plan=" + planChip);

    // 4. notice-rows：转录时间线中存在编排器阶段切换通告
    int orchNotices = 0;
    for (const auto& entry : m_sess->timeline) {
        if (entry.kind == TimelineEntry::Kind::Notice &&
            entry.text.find("[编排器]") != std::string::npos) {
            ++orchNotices;
        }
    }
    add("notice-rows", orchNotices >= 3, "notices=" + std::to_string(orchNotices));

    // 5. negative-no-cap：关闭 orchestratorEnabled 后 chip 不再带阶段前缀
    m_sess->orchestratorEnabled = false;
    UpdateModelChip();
    const std::string offChip = m_hud.modelChip ? m_hud.modelChip->GetText() : std::string();
    m_sess->orchestratorEnabled = true;
    UpdateModelChip();
    const bool negOk =
        (offChip.find("[实施]") == std::string::npos) &&
        (offChip.find("[规划]") == std::string::npos);
    add("negative-no-cap", negOk, "offChip=" + offChip);
}

void HarnessApp::AppendOrchestratorProbeSummary(std::string& json) {
    json += "  \"orchestratorProbe\": [";
    for (size_t i = 0; i < m_probeState.orchestratorProbeLog.size(); ++i) {
        if (i) json += ", ";
        const auto& r = m_probeState.orchestratorProbeLog[i];
        json += "{\"phase\": \"" + r.phase + "\", \"matched\": " + (r.matched ? "true" : "false") +
                ", \"note\": \"";
        for (char c : r.note) {
            if (c == '"' || c == '\\') {
                json.push_back('\\');
                json.push_back(c);
            } else if (static_cast<unsigned char>(c) >= 0x20) {
                json.push_back(c);
            }
        }
        json += "\"}";
    }
    json += "],\n";
}
