// ============================================================
// --orchestrator-probe：双模型编排器 cap / 阶段切换 / chip 前缀判据
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "Json.h"
#include "ThemeUsing.h"

#include "ECDI/Widget/Button.h"
#include "ECDI/Widget/Label.h"
#include "ECDI/Widget/Panel.h"
#include "ECDI/Widget/ScrollView.h"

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
        !m_sess->orchExecutorModel.empty() &&
        (m_sess->transcript.UnknownTypes() == 0);
    add("cap-and-hello", helloOk,
        "cap=" + std::to_string(m_sess->hasOrchestratorCap ? 1 : 0) +
        " planner=" + m_sess->orchPlannerModel +
        " executor=" + m_sess->orchExecutorModel +
        " unknownTypes=" + std::to_string(m_sess->transcript.UnknownTypes()));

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

    // 6. orch-tab-ui：独立「双模型编排」选项卡可切换、列出已录入模型、并选择规划/执行模型
    {
        const AppConfig savedCfg = m_appConfig;
        const bool savedOrch = m_draftOrchEnabled;
        const std::string savedApp = m_draftOrchApproval;
        const std::string savedPP = m_draftPlannerProvider;
        const std::string savedPM = m_draftPlannerModel;
        const std::string savedEP = m_draftExecutorProvider;
        const std::string savedEM = m_draftExecutorModel;
        const int savedTab = m_settingsTab;
        const bool savedVis = m_settingsVisible;

        OpenSettingsPanel();
        const bool tab0Ok = (m_settingsTab == 0) &&
                            m_hud.settingsSv && m_hud.settingsSv->IsVisible() &&
                            m_hud.settingsOrchSv && !m_hud.settingsOrchSv->IsVisible();

        ProviderConfig p1;
        p1.id = "orch-p1";
        p1.name = "OrchP1";
        p1.baseUrl = "https://p1.invalid/v1";
        p1.models.push_back(ModelConfig{"glm-5.2", 200000, 8192});
        p1.activeModel = "glm-5.2";

        ProviderConfig p2;
        p2.id = "orch-p2";
        p2.name = "OrchP2";
        p2.baseUrl = "https://p2.invalid/v1";
        p2.models.push_back(ModelConfig{"u2-flash", 1048576, 8192});
        p2.activeModel = "u2-flash";

        m_appConfig.providers.push_back(p1);
        m_appConfig.providers.push_back(p2);

        SetSettingsTab(1);
        const bool tab1Ok = (m_settingsTab == 1) &&
                            m_hud.settingsSv && !m_hud.settingsSv->IsVisible() &&
                            m_hud.settingsOrchSv && m_hud.settingsOrchSv->IsVisible() &&
                            m_hud.settingsSave && m_hud.settingsSave->GetText() == "保存并应用";

        m_draftPlannerProvider = "orch-p1";
        m_draftPlannerModel = "glm-5.2";
        m_draftExecutorProvider = "orch-p2";
        m_draftExecutorModel = "u2-flash";
        RefreshOrchControls();
        RebuildSettingsOrchModelList();

        const std::string pSum = m_hud.orchPlannerSummary ? m_hud.orchPlannerSummary->GetText() : "";
        const std::string eSum = m_hud.orchExecutorSummary ? m_hud.orchExecutorSummary->GetText() : "";
        const bool summaryOk =
            (pSum.find("glm-5.2") != std::string::npos) &&
            (eSum.find("u2-flash") != std::string::npos);
        const bool listOk = m_hud.orchModelList && m_hud.orchModelList->GetChildCount() >= 4;
        const bool effortBtnsOk =
            m_hud.orchPlannerEffortBtns.size() == 5 &&
            m_hud.orchExecutorEffortBtns.size() == 5;

        m_appConfig = savedCfg;
        m_draftOrchEnabled = savedOrch;
        m_draftOrchApproval = savedApp;
        m_draftPlannerProvider = savedPP;
        m_draftPlannerModel = savedPM;
        m_draftExecutorProvider = savedEP;
        m_draftExecutorModel = savedEM;
        SetSettingsTab(savedTab);
        SetSettingsVisible(savedVis);
        RefreshOrchControls();
        RebuildSettingsOrchModelList();

        add("orch-tab-ui", tab0Ok && tab1Ok && summaryOk && listOk && effortBtnsOk,
            "tab0=" + std::to_string(tab0Ok ? 1 : 0) +
            " tab1=" + std::to_string(tab1Ok ? 1 : 0) +
            " sum=" + std::to_string(summaryOk ? 1 : 0) +
            " list=" + std::to_string(listOk ? 1 : 0) +
            " effortBtns=" + std::to_string(effortBtnsOk ? 1 : 0));
    }

    // 7. thinking-sync：hello 与 orchestrator 事件回显的思考参数同步到 Session 与 thinkingChip
    {
        UpdateThinkingChip();
        const std::string chipText = m_hud.thinkingChip ? m_hud.thinkingChip->GetText() : std::string();
        const bool thinkSyncOk =
            m_sess->hasActiveThinkingFromCore &&
            m_sess->orchPlannerThinkingStyle == "thinking" &&
            m_sess->orchPlannerThinkingEffort == "high" &&
            m_sess->orchExecutorThinkingStyle == "reasoning_effort" &&
            m_sess->orchExecutorThinkingEffort == "low" &&
            m_sess->activeThinkingStyle == "reasoning_effort" &&
            m_sess->activeThinkingEffort == "low" &&
            chipText.find("思考: 低") != std::string::npos &&
            chipText.find("未启用") == std::string::npos;
        add("thinking-sync", thinkSyncOk,
            "plan=" + m_sess->orchPlannerThinkingStyle + "/" + m_sess->orchPlannerThinkingEffort +
            " exec=" + m_sess->orchExecutorThinkingStyle + "/" + m_sess->orchExecutorThinkingEffort +
            " active=" + m_sess->activeThinkingStyle + "/" + m_sess->activeThinkingEffort +
            " chip=" + chipText);
    }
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
