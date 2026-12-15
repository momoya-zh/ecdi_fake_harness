#include "App.h"
#include "AppInternal.h"
#include "ThemeUsing.h"
#include "UiKit.h"

#include "ECDI/Layout/HorizontalLayout.h"
#include "ECDI/Layout/VerticalLayout.h"
#include "ECDI/Theme/ButtonStyle.h"
#include "ECDI/Theme/PanelStyle.h"
#include "ECDI/Widget/Button.h"
#include "ECDI/Widget/Label.h"
#include "ECDI/Widget/Panel.h"
#include "ECDI/Widget/ScrollView.h"
#include "ECDI/Widget/TextBox.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace {

std::string TrimCopy(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

void StylePillBtn(ECDI::Button* btn, bool active) {
    if (!btn) return;
    btn->SetTextColor(active ? kAccentInk : kDarkMuted);
    btn->SetStyle(ECDI::ButtonStyleOverride{
        .background = active ? kUserBg : kPanel2,
        .border = active ? kDarkAccent : kLine,
        .borderWidth = 1.0f,
        .cornerRadius = kRadiusBtn,
        .pressedBackground = active ? kUserBg : kToolHeaderPressed,
        .hoverBackground = active ? kUserBg : kToolHeaderHover,
        .textAlignment = ECDI::TextAlignment::Center});
}

std::string CurrentWorkspaceRootForMcp(const std::string& sessWs, const AppConfig& cfg) {
    if (!sessWs.empty()) return sessWs;
    return cfg.defaultWorkspace;
}

}  // namespace

std::filesystem::path HarnessApp::ActiveMcpScopePath(std::string* outUnavailableReason) const {
    if (outUnavailableReason) outUnavailableReason->clear();
    if (m_mcpScope == mcpcfg::McpScope::Global) {
        return mcpcfg::GlobalConfigPath();
    }
    const std::string ws = CurrentWorkspaceRootForMcp(m_sess ? m_sess->workspacePath : std::string(), m_appConfig);
    if (ws.empty()) {
        if (outUnavailableReason) *outUnavailableReason = "当前未选择工作区";
        return {};
    }
    std::string norm;
    if (!harness::internal::NormalizeExistingDirectory(ws, norm)) {
        if (outUnavailableReason) *outUnavailableReason = "当前工作区目录不存在";
        return {};
    }
    return mcpcfg::WorkspaceConfigPath(harness::internal::WideFromUtf8Path(norm));
}

void HarnessApp::LoadMcpDraftForScope(mcpcfg::McpScope scope) {
    m_mcpScope = scope;
    m_mcpDoc = mcpcfg::McpConfigDoc{};
    m_mcpFileExists = false;
    m_mcpLoadError.clear();

    std::string unavailable;
    const auto path = ActiveMcpScopePath(&unavailable);
    if (path.empty()) {
        m_mcpLoadError = unavailable;
        ClearMcpForm();
        return;
    }
    if (!mcpcfg::LoadConfig(path, m_mcpDoc, m_mcpFileExists, m_mcpLoadError)) {
        ClearMcpForm();
        return;
    }
    if (!m_editingMcpName.empty()) {
        auto it = m_mcpDoc.servers.find(m_editingMcpName);
        if (it != m_mcpDoc.servers.end()) {
            FillMcpFormFromEntry(it->second, it->first);
            return;
        }
    }
    if (!m_mcpDoc.servers.empty()) {
        const auto& first = *m_mcpDoc.servers.begin();
        FillMcpFormFromEntry(first.second, first.first);
    } else {
        ClearMcpForm();
    }
}

void HarnessApp::FillMcpFormFromEntry(const mcpcfg::McpServerEntry& entry,
                                      const std::string& editingName) {
    m_editingMcpName = editingName;
    m_draftMcpTransport = entry.transport.empty() ? "stdio" : entry.transport;
    m_draftMcpDisabled = entry.disabled;
    if (m_hud.mcpNameBox) m_hud.mcpNameBox->SetText(entry.name);
    if (m_hud.mcpTimeoutBox) {
        if (entry.hasTimeout) {
            std::string s = std::to_string(entry.timeoutSec);
            if (s.find('.') != std::string::npos) {
                while (!s.empty() && s.back() == '0') s.pop_back();
                if (!s.empty() && s.back() == '.') s.pop_back();
            }
            m_hud.mcpTimeoutBox->SetText(s);
        } else {
            m_hud.mcpTimeoutBox->SetText("");
        }
    }
    if (m_hud.mcpCommandBox) m_hud.mcpCommandBox->SetText(entry.command);
    if (m_hud.mcpArgsBox) m_hud.mcpArgsBox->SetText(mcpcfg::FormatArgsLines(entry.args));
    if (m_hud.mcpEnvBox) m_hud.mcpEnvBox->SetText(mcpcfg::FormatEnvLines(entry.env));
    if (m_hud.mcpUrlBox) m_hud.mcpUrlBox->SetText(entry.url);
    if (m_hud.mcpHeadersBox) m_hud.mcpHeadersBox->SetText(mcpcfg::FormatHeadersLines(entry.headers));
}

void HarnessApp::ClearMcpForm() {
    m_editingMcpName.clear();
    m_draftMcpTransport = "stdio";
    m_draftMcpDisabled = false;
    if (m_hud.mcpNameBox) m_hud.mcpNameBox->SetText("");
    if (m_hud.mcpTimeoutBox) m_hud.mcpTimeoutBox->SetText("");
    if (m_hud.mcpCommandBox) m_hud.mcpCommandBox->SetText("");
    if (m_hud.mcpArgsBox) m_hud.mcpArgsBox->SetText("");
    if (m_hud.mcpEnvBox) m_hud.mcpEnvBox->SetText("");
    if (m_hud.mcpUrlBox) m_hud.mcpUrlBox->SetText("");
    if (m_hud.mcpHeadersBox) m_hud.mcpHeadersBox->SetText("");
}

void HarnessApp::ApplyMcpPreset(const std::string& presetId) {
    const std::string ws = CurrentWorkspaceRootForMcp(m_sess ? m_sess->workspacePath : std::string(), m_appConfig);
    for (const auto& p : mcpcfg::BuiltinPresets(ws)) {
        if (p.id == presetId) {
            FillMcpFormFromEntry(p.entry, "");
            RefreshMcpControls();
            if (m_hud.settingsHint) {
                m_hud.settingsHint->SetText("已套用模板「" + p.label + "」：按需补充参数/密钥后点「保存并重载」");
                m_hud.settingsHint->SetTextColor(kDarkMuted);
            }
            RequestRepaint();
            return;
        }
    }
}

void HarnessApp::RefreshMcpControls() {
    StylePillBtn(m_hud.mcpScopeWorkspaceBtn, m_mcpScope == mcpcfg::McpScope::Workspace);
    StylePillBtn(m_hud.mcpScopeGlobalBtn, m_mcpScope == mcpcfg::McpScope::Global);
    StylePillBtn(m_hud.mcpTransportStdioBtn, m_draftMcpTransport == "stdio");
    StylePillBtn(m_hud.mcpTransportHttpBtn, m_draftMcpTransport == "http");
    StylePillBtn(m_hud.mcpTransportSseBtn, m_draftMcpTransport == "sse");
    if (m_hud.mcpDisabledBtn) {
        m_hud.mcpDisabledBtn->SetText(m_draftMcpDisabled ? "状态：已禁用" : "状态：启用");
        StylePillBtn(m_hud.mcpDisabledBtn, !m_draftMcpDisabled);
    }
    if (m_hud.mcpScopePathLabel) {
        std::string unavailable;
        const auto path = ActiveMcpScopePath(&unavailable);
        if (path.empty()) {
            m_hud.mcpScopePathLabel->SetText("路径：" + unavailable);
            m_hud.mcpScopePathLabel->SetTextColor(kErrorDark);
        } else {
            const std::string pStr = harness::internal::PathToUtf8(path);
            m_hud.mcpScopePathLabel->SetText(
                "路径：" + pStr + (m_mcpFileExists ? "" : "（尚未创建）"));
            m_hud.mcpScopePathLabel->SetTextColor(kDarkMuted);
        }
    }
    const bool isStdio = (m_draftMcpTransport == "stdio");
    if (m_hud.mcpStdioGroup) m_hud.mcpStdioGroup->SetVisible(isStdio);
    if (m_hud.mcpRemoteGroup) m_hud.mcpRemoteGroup->SetVisible(!isStdio);
    if (m_hud.mcpImportPanel) m_hud.mcpImportPanel->SetVisible(m_mcpImportOpen);

    if (m_hud.settingsPanel) m_hud.settingsPanel->Arrange();
    if (m_hud.settingsMcpSv) m_hud.settingsMcpSv->UpdateContentExtent();
}

void HarnessApp::RebuildSettingsMcpList() {
    if (!m_hud.mcpServerList) return;
    while (m_hud.mcpServerList->GetChildCount() > 0) {
        m_hud.mcpServerList->RemoveChild(m_hud.mcpServerList->GetChildAt(0));
    }

    const bool scopeMatchesLive =
        m_sess && m_sess->mcp.has &&
        ((m_mcpScope == mcpcfg::McpScope::Workspace && m_sess->mcp.source == "workspace") ||
         (m_mcpScope == mcpcfg::McpScope::Global && m_sess->mcp.source == "global"));

    auto findLiveStatus = [this, scopeMatchesLive](const std::string& name, bool disabled,
                                                   std::string& outBadge, ECDI::Color& outCol) {
        if (disabled) {
            outBadge = "已禁用";
            outCol = kDarkMuted;
            return;
        }
        if (!scopeMatchesLive || !m_sess) {
            outBadge = "未重载";
            outCol = kDarkMuted;
            return;
        }
        for (const auto& svc : m_sess->mcp.services) {
            if (svc.name == name) {
                outBadge = "✓ " + std::to_string(svc.tools) + " 工具";
                outCol = kDarkInk;
                return;
            }
        }
        for (const auto& f : m_sess->mcp.failed) {
            if (f.name == name) {
                outBadge = "✗ 失败";
                outCol = kErrorDark;
                return;
            }
        }
        outBadge = "待重载";
        outCol = kDarkMuted;
    };

    for (const auto& kv : m_mcpDoc.servers) {
        const std::string& name = kv.first;
        const mcpcfg::McpServerEntry& entry = kv.second;
        const bool selected = (name == m_editingMcpName);

        auto row = std::make_unique<ECDI::Panel>();
        row->SetSize(500, 26);
        row->SetLayout(std::make_unique<ECDI::HorizontalLayout>(4, false, 0));

        std::string badge;
        ECDI::Color badgeCol = kDarkMuted;
        findLiveStatus(name, entry.disabled, badge, badgeCol);

        const std::string label =
            (selected ? "● " : "○ ") + name + " · " + entry.transport + " · " + badge;
        auto selBtn = std::make_unique<ECDI::Button>(label);
        selBtn->SetTextColor(selected ? kAccentInk : (entry.disabled ? kDarkMuted : kDarkInk));
        selBtn->SetFont(harness::SansFont(harness::kFontSmall));
        selBtn->SetStyle(ECDI::ButtonStyleOverride{
            .background = selected ? kUserBg : kPanel2,
            .border = selected ? kDarkAccent : kLine,
            .borderWidth = 1.0f,
            .cornerRadius = kRadiusBtn,
            .pressedBackground = kToolHeaderPressed,
            .hoverBackground = kToolHeaderHover,
            .textAlignment = ECDI::TextAlignment::Left});
        selBtn->SetSize(372, 24);
        selBtn->SetStretch(1);
        selBtn->SetOnClick([this, name, entry] {
            FillMcpFormFromEntry(entry, name);
            if (m_hud.settingsHint) {
                m_hud.settingsHint->SetText("正在编辑 MCP 服务「" + name + "」");
                m_hud.settingsHint->SetTextColor(kDarkMuted);
            }
            m_mcpListDirty = true;
        });
        row->AddChild(std::move(selBtn));

        auto toggleBtn = std::make_unique<ECDI::Button>(entry.disabled ? "启用" : "禁用");
        toggleBtn->SetTextColor(kDarkInk);
        toggleBtn->SetFont(harness::SansFont(harness::kFontMicro));
        toggleBtn->SetStyle(ECDI::ButtonStyleOverride{
            .background = kPanel2,
            .border = kLine,
            .borderWidth = 1.0f,
            .cornerRadius = kRadiusBtn,
            .pressedBackground = kToolHeaderPressed,
            .hoverBackground = kToolHeaderHover});
        toggleBtn->SetSize(58, 24);
        toggleBtn->SetOnClick([this, name] {
            ToggleMcpServerDisabled(name);
        });
        row->AddChild(std::move(toggleBtn));

        auto delBtn = std::make_unique<ECDI::Button>("删除");
        delBtn->SetTextColor(kErrorDark);
        delBtn->SetFont(harness::SansFont(harness::kFontMicro));
        delBtn->SetStyle(ECDI::ButtonStyleOverride{
            .background = kPanel2,
            .border = kLine,
            .borderWidth = 1.0f,
            .cornerRadius = kRadiusBtn,
            .pressedBackground = kToolHeaderPressed,
            .hoverBackground = kToolHeaderHover});
        delBtn->SetSize(58, 24);
        delBtn->SetOnClick([this, name] {
            DeleteMcpServer(name);
        });
        row->AddChild(std::move(delBtn));

        m_hud.mcpServerList->AddChild(std::move(row));
    }

    if (m_mcpDoc.servers.empty()) {
        auto tip = std::make_unique<ECDI::Label>(
            m_mcpLoadError.empty()
                ? "当前作用域暂无 MCP 服务——可点下方模板或粘贴 JSON 导入"
                : "读取配置失败：" + m_mcpLoadError);
        tip->SetTextColor(m_mcpLoadError.empty() ? kDarkMuted : kErrorDark);
        tip->SetFont(harness::SansFont(harness::kFontSmall));
        tip->SetSize(500, 22);
        m_hud.mcpServerList->AddChild(std::move(tip));
    }

    const int rows = static_cast<int>(m_hud.mcpServerList->GetChildCount());
    int listH = 22;
    if (!m_mcpDoc.servers.empty()) {
        listH = rows * 30 - 4;
        if (listH > 120) listH = 120;
    }
    m_hud.mcpServerList->SetSize(500, listH);
    if (m_hud.settingsPanel) m_hud.settingsPanel->Arrange();
    if (m_hud.settingsMcpSv) m_hud.settingsMcpSv->UpdateContentExtent();
}

void HarnessApp::ToggleMcpServerDisabled(const std::string& name) {
    auto it = m_mcpDoc.servers.find(name);
    if (it == m_mcpDoc.servers.end()) return;
    std::string unavailable;
    const auto path = ActiveMcpScopePath(&unavailable);
    if (path.empty()) {
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText(unavailable);
            m_hud.settingsHint->SetTextColor(kErrorDark);
        }
        return;
    }
    it->second.disabled = !it->second.disabled;
    std::string err;
    if (!mcpcfg::SaveConfig(path, m_mcpDoc, err)) {
        it->second.disabled = !it->second.disabled;
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText(err);
            m_hud.settingsHint->SetTextColor(kErrorDark);
        }
        return;
    }
    m_mcpFileExists = true;
    if (m_editingMcpName == name) {
        m_draftMcpDisabled = it->second.disabled;
    }
    m_mcpListDirty = true;
    RequestMcpReload();
}

void HarnessApp::DeleteMcpServer(const std::string& name) {
    auto it = m_mcpDoc.servers.find(name);
    if (it == m_mcpDoc.servers.end()) return;
    std::string unavailable;
    const auto path = ActiveMcpScopePath(&unavailable);
    if (path.empty()) {
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText(unavailable);
            m_hud.settingsHint->SetTextColor(kErrorDark);
        }
        return;
    }
    const mcpcfg::McpServerEntry backup = it->second;
    m_mcpDoc.servers.erase(it);
    std::string err;
    if (!mcpcfg::SaveConfig(path, m_mcpDoc, err)) {
        m_mcpDoc.servers[name] = backup;
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText(err);
            m_hud.settingsHint->SetTextColor(kErrorDark);
        }
        return;
    }
    m_mcpFileExists = true;
    if (m_editingMcpName == name) {
        ClearMcpForm();
    }
    m_mcpListDirty = true;
    if (m_hud.settingsHint) {
        m_hud.settingsHint->SetText("已删除 MCP 服务「" + name + "」");
        m_hud.settingsHint->SetTextColor(kDarkMuted);
    }
    RequestMcpReload();
}

void HarnessApp::OnMcpSave() {
    std::string unavailable;
    const auto path = ActiveMcpScopePath(&unavailable);
    if (path.empty()) {
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText(unavailable);
            m_hud.settingsHint->SetTextColor(kErrorDark);
        }
        return;
    }

    mcpcfg::McpServerEntry entry;
    entry.name = m_hud.mcpNameBox ? TrimCopy(m_hud.mcpNameBox->GetText()) : "";
    entry.transport = m_draftMcpTransport.empty() ? "stdio" : m_draftMcpTransport;
    entry.disabled = m_draftMcpDisabled;

    if (m_hud.mcpTimeoutBox) {
        const std::string tStr = TrimCopy(m_hud.mcpTimeoutBox->GetText());
        if (!tStr.empty()) {
            char* endp = nullptr;
            double v = std::strtod(tStr.c_str(), &endp);
            if (endp == tStr.c_str() || *endp != '\0' || v < 0.0) {
                if (m_hud.settingsHint) {
                    m_hud.settingsHint->SetText("超时秒数必须是非负数字（如 60 或 0）");
                    m_hud.settingsHint->SetTextColor(kErrorDark);
                }
                return;
            }
            entry.hasTimeout = true;
            entry.timeoutSec = v;
        }
    }

    std::string parseErr;
    if (entry.transport == "stdio") {
        entry.command = m_hud.mcpCommandBox ? TrimCopy(m_hud.mcpCommandBox->GetText()) : "";
        entry.args = m_hud.mcpArgsBox ? mcpcfg::ParseArgsLines(m_hud.mcpArgsBox->GetText())
                                      : std::vector<std::string>{};
        if (m_hud.mcpEnvBox && !mcpcfg::ParseEnvLines(m_hud.mcpEnvBox->GetText(), entry.env, parseErr)) {
            if (m_hud.settingsHint) {
                m_hud.settingsHint->SetText(parseErr);
                m_hud.settingsHint->SetTextColor(kErrorDark);
            }
            return;
        }
    } else {
        entry.url = m_hud.mcpUrlBox ? TrimCopy(m_hud.mcpUrlBox->GetText()) : "";
        if (m_hud.mcpHeadersBox &&
            !mcpcfg::ParseHeadersLines(m_hud.mcpHeadersBox->GetText(), entry.headers, parseErr)) {
            if (m_hud.settingsHint) {
                m_hud.settingsHint->SetText(parseErr);
                m_hud.settingsHint->SetTextColor(kErrorDark);
            }
            return;
        }
    }

    std::string valErr;
    if (!mcpcfg::ValidateEntry(entry, valErr)) {
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText(valErr);
            m_hud.settingsHint->SetTextColor(kErrorDark);
        }
        return;
    }

    if (!m_editingMcpName.empty() && entry.name != m_editingMcpName &&
        m_mcpDoc.servers.count(entry.name) > 0) {
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText("目标服务名「" + entry.name + "」已存在，请先改名或删除原条目");
            m_hud.settingsHint->SetTextColor(kErrorDark);
        }
        return;
    }

    mcpcfg::McpConfigDoc nextDoc = m_mcpDoc;
    if (!m_editingMcpName.empty() && entry.name != m_editingMcpName) {
        nextDoc.servers.erase(m_editingMcpName);
    }
    nextDoc.servers[entry.name] = entry;

    std::string saveErr;
    if (!mcpcfg::SaveConfig(path, nextDoc, saveErr)) {
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText(saveErr);
            m_hud.settingsHint->SetTextColor(kErrorDark);
        }
        return;
    }

    m_mcpDoc = std::move(nextDoc);
    m_mcpFileExists = true;
    m_mcpLoadError.clear();
    m_editingMcpName = entry.name;
    RebuildSettingsMcpList();
    RefreshMcpControls();
    RequestMcpReload();
}

void HarnessApp::OnMcpImportApply() {
    if (!m_hud.mcpImportBox) return;
    std::string unavailable;
    const auto path = ActiveMcpScopePath(&unavailable);
    if (path.empty()) {
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText(unavailable);
            m_hud.settingsHint->SetTextColor(kErrorDark);
        }
        return;
    }

    std::map<std::string, mcpcfg::McpServerEntry> imported;
    std::string err;
    if (!mcpcfg::ParseImportJson(m_hud.mcpImportBox->GetText(), imported, err)) {
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText(err);
            m_hud.settingsHint->SetTextColor(kErrorDark);
        }
        return;
    }

    mcpcfg::McpConfigDoc nextDoc = m_mcpDoc;
    for (const auto& kv : imported) {
        nextDoc.servers[kv.first] = kv.second;
    }
    if (!mcpcfg::SaveConfig(path, nextDoc, err)) {
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText(err);
            m_hud.settingsHint->SetTextColor(kErrorDark);
        }
        return;
    }
    m_mcpDoc = std::move(nextDoc);
    m_mcpFileExists = true;
    m_mcpLoadError.clear();
    if (!imported.empty()) {
        const auto& first = *imported.begin();
        FillMcpFormFromEntry(first.second, first.first);
    }
    m_mcpImportOpen = false;
    RebuildSettingsMcpList();
    RefreshMcpControls();
    if (m_hud.settingsHint) {
        m_hud.settingsHint->SetText("已导入 " + std::to_string(imported.size()) + " 个 MCP 服务");
        m_hud.settingsHint->SetTextColor(kDarkMuted);
    }
    RequestMcpReload();
}

void HarnessApp::RequestMcpReload() {
    if (!m_sess || !m_sess->writer || m_sess->disconnected || m_sess->protocolIncompatible) {
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText("配置已保存；启动或重连会话后生效");
            m_hud.settingsHint->SetTextColor(kDarkMuted);
        }
        return;
    }
    if (m_sess->coreState != "idle" || !m_sess->pendingWorkspaceId.empty()) {
        m_sess->queuedMcpReload = true;
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText("配置已保存，MCP 重载已排队（本轮结束后自动生效）");
            m_hud.settingsHint->SetTextColor(kDarkMuted);
        }
        AddNoticeRow("[MCP 重载已排队：本轮结束后自动生效]", kDarkMuted);
        return;
    }
    SendMcpReload();
}

void HarnessApp::SendMcpReload() {
    if (!m_sess || !m_sess->writer) return;
    const std::string id = "mr" + std::to_string(m_sess->writer->LastSeqSent() + 1);
    if (!m_sess->writer->McpReload(id)) {
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText("MCP 重载请求发送失败");
            m_hud.settingsHint->SetTextColor(kErrorDark);
        }
        return;
    }
    if (m_hud.settingsHint) {
        m_hud.settingsHint->SetText("已保存并发送 MCP 热重载请求");
        m_hud.settingsHint->SetTextColor(kDarkMuted);
    }
}

void HarnessApp::SendPendingMcpReloadIfIdle() {
    if (!m_sess || !m_sess->writer || !m_sess->queuedMcpReload) return;
    if (m_sess->coreState != "idle" || !m_sess->pendingWorkspaceId.empty()) return;
    m_sess->queuedMcpReload = false;
    SendMcpReload();
}
