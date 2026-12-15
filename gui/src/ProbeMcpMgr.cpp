// ============================================================
// --mcp-mgr-probe：GUI MCP 管理页与配置持久化判据
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "McpConfig.h"

#include "ECDI/Widget/Button.h"
#include "ECDI/Widget/Label.h"
#include "ECDI/Widget/Panel.h"
#include "ECDI/Widget/ScrollView.h"
#include "ECDI/Widget/TextBox.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>

void HarnessApp::RunMcpMgrProbe() {
    if (m_probeState.mcpMgrProbeDone) return;
    m_probeState.mcpMgrProbeDone = true;

    auto add = [this](const std::string& phase, bool matched, const std::string& note) {
        m_probeState.mcpMgrProbeLog.push_back(MdProbeRec{phase, matched, note});
    };

    namespace fs = std::filesystem;
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmpRoot =
        fs::temp_directory_path(ec) / ("ecdi-mcp-mgr-probe-" + std::to_string(stamp));
    const fs::path tmpWs = tmpRoot / "ws";
    const fs::path tmpGlobal = tmpRoot / "global-mcp.json";
    fs::create_directories(tmpWs, ec);

    const std::string savedSessWs = m_sess ? m_sess->workspacePath : std::string();
    const std::string savedDefaultWs = m_appConfig.defaultWorkspace;
    const int savedTab = m_settingsTab;
    const bool savedVis = m_settingsVisible;
    const mcpcfg::McpScope savedScope = m_mcpScope;

    mcpcfg::SetGlobalConfigPathForTesting(tmpGlobal);
    if (m_sess) m_sess->workspacePath = harness::internal::PathToUtf8(tmpWs);
    m_appConfig.defaultWorkspace = harness::internal::PathToUtf8(tmpWs);

    // 1. tab-switch
    OpenSettingsPanelOnTab(2);
    const bool tabOk = (m_settingsTab == 2) &&
                       m_hud.settingsMcpSv && m_hud.settingsMcpSv->IsVisible() &&
                       m_hud.settingsSv && !m_hud.settingsSv->IsVisible() &&
                       m_hud.settingsOrchSv && !m_hud.settingsOrchSv->IsVisible() &&
                       m_hud.settingsSave && m_hud.settingsSave->GetText() == "保存并重载";
    add("tab-switch", tabOk,
        "tab=" + std::to_string(m_settingsTab) +
            " saveText=" + (m_hud.settingsSave ? m_hud.settingsSave->GetText() : ""));

    // 2. preset-and-save
    ApplyMcpPreset("tavily");
    const bool presetFilled =
        m_hud.mcpNameBox && m_hud.mcpNameBox->GetText() == "tavily" &&
        m_hud.mcpCommandBox && m_hud.mcpCommandBox->GetText() == "npx" &&
        m_hud.mcpArgsBox && m_hud.mcpArgsBox->GetText().find("tavily-mcp") != std::string::npos;
    if (m_hud.mcpEnvBox) {
        m_hud.mcpEnvBox->SetText("TAVILY_API_KEY=tvly-probe-key");
    }
    OnMcpSave();
    const fs::path wsCfgPath = tmpWs / ".ecdi" / "mcp.json";
    mcpcfg::McpConfigDoc doc;
    bool exists = false;
    std::string loadErr;
    const bool loaded = mcpcfg::LoadConfig(wsCfgPath, doc, exists, loadErr);
    const bool savedTavily =
        presetFilled && loaded && exists && doc.servers.count("tavily") == 1 &&
        doc.servers["tavily"].env["TAVILY_API_KEY"] == "tvly-probe-key";
    add("preset-and-save", savedTavily,
        "exists=" + std::to_string(exists ? 1 : 0) + " err=" + loadErr);

    // 3. toggle-and-delete
    ToggleMcpServerDisabled("tavily");
    mcpcfg::McpConfigDoc docAfterToggle;
    bool ex2 = false;
    std::string err2;
    mcpcfg::LoadConfig(wsCfgPath, docAfterToggle, ex2, err2);
    const bool toggledOk =
        docAfterToggle.servers.count("tavily") == 1 && docAfterToggle.servers["tavily"].disabled;
    DeleteMcpServer("tavily");
    mcpcfg::McpConfigDoc docAfterDel;
    bool ex3 = false;
    std::string err3;
    mcpcfg::LoadConfig(wsCfgPath, docAfterDel, ex3, err3);
    const bool deletedOk = docAfterDel.servers.empty();
    add("toggle-and-delete", toggledOk && deletedOk,
        "toggled=" + std::to_string(toggledOk ? 1 : 0) +
            " deleted=" + std::to_string(deletedOk ? 1 : 0));

    // 4. json-import (valid + invalid)
    if (m_hud.mcpImportBox) {
        m_hud.mcpImportBox->SetText(
            "{\"mcpServers\":{"
            "\"fs\":{\"command\":\"npx\",\"args\":[\"-y\",\"server-fs\"]},"
            "\"cloud\":{\"url\":\"https://mcp.example.com/mcp\"}"
            "}}");
    }
    OnMcpImportApply();
    mcpcfg::McpConfigDoc docImport;
    bool ex4 = false;
    std::string err4;
    mcpcfg::LoadConfig(wsCfgPath, docImport, ex4, err4);
    const bool importValidOk =
        docImport.servers.count("fs") == 1 &&
        docImport.servers.count("cloud") == 1 &&
        docImport.servers["cloud"].transport == "http";

    if (m_hud.mcpImportBox) {
        m_hud.mcpImportBox->SetText(
            "{\"mcpServers\":{\"bad\":{\"command\":\"npx\",\"url\":\"https://x.com\"}}}");
    }
    OnMcpImportApply();
    mcpcfg::McpConfigDoc docAfterBad;
    bool ex5 = false;
    std::string err5;
    mcpcfg::LoadConfig(wsCfgPath, docAfterBad, ex5, err5);
    const bool badRejected = docAfterBad.servers.size() == 2;
    add("json-import", importValidOk && badRejected,
        "valid=" + std::to_string(importValidOk ? 1 : 0) +
            " badRejected=" + std::to_string(badRejected ? 1 : 0));

    // 5. scope-global
    LoadMcpDraftForScope(mcpcfg::McpScope::Global);
    RefreshMcpControls();
    RebuildSettingsMcpList();
    ApplyMcpPreset("http");
    OnMcpSave();
    mcpcfg::McpConfigDoc gDoc;
    bool gEx = false;
    std::string gErr;
    mcpcfg::LoadConfig(tmpGlobal, gDoc, gEx, gErr);
    const bool globalOk = gEx && gDoc.servers.count("remote") == 1 &&
                          gDoc.servers["remote"].transport == "http";
    add("scope-global", globalOk, "gEx=" + std::to_string(gEx ? 1 : 0) + " err=" + gErr);

    // 6. validation-reject
    ClearMcpForm();
    if (m_hud.mcpNameBox) m_hud.mcpNameBox->SetText("empty-cmd");
    OnMcpSave();
    mcpcfg::McpConfigDoc gDoc2;
    bool gEx2 = false;
    std::string gErr2;
    mcpcfg::LoadConfig(tmpGlobal, gDoc2, gEx2, gErr2);
    add("validation-reject", gDoc2.servers.count("empty-cmd") == 0,
        "count=" + std::to_string(gDoc2.servers.count("empty-cmd")));

    // 7. inspector-entry
    const bool inspOk = (m_hud.inspMcpManageBtn != nullptr) && (m_hud.mcpList != nullptr);
    add("inspector-entry", inspOk,
        "manageBtn=" + std::to_string(m_hud.inspMcpManageBtn ? 1 : 0));

    // Restore state and clean temp dir
    mcpcfg::SetGlobalConfigPathForTesting(fs::path{});
    if (m_sess) m_sess->workspacePath = savedSessWs;
    m_appConfig.defaultWorkspace = savedDefaultWs;
    m_mcpScope = savedScope;
    SetSettingsTab(savedTab);
    SetSettingsVisible(savedVis);
    fs::remove_all(tmpRoot, ec);
}

void HarnessApp::AppendMcpMgrProbeSummary(std::string& json) {
    json += "  \"mcpMgrProbe\": [";
    for (size_t i = 0; i < m_probeState.mcpMgrProbeLog.size(); ++i) {
        const MdProbeRec& r = m_probeState.mcpMgrProbeLog[i];
        json += (i ? ", " : "");
        char b[512];
        std::snprintf(b, sizeof(b),
                      "{\"phase\": \"%s\", \"matched\": %s, \"note\": \"%s\"}",
                      r.phase.c_str(), r.matched ? "true" : "false", r.note.c_str());
        json += b;
    }
    json += "],\n";
}
