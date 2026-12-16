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
#include "ECDI/Window/Window.h"

#include <algorithm>
#include <string>
#include <vector>

using harness::internal::Pick;
using harness::internal::kProbeBg;
using harness::internal::kProbeInk;

std::string HarnessApp::SessionBusyInfo::Summary() const {
    std::vector<std::string> parts;
    if (runningJobs > 0) parts.push_back(std::to_string(runningJobs) + " 个后台任务运行中");
    if (pendingTimers > 0) parts.push_back(std::to_string(pendingTimers) + " 个定时器等待触发");
    if (runningAgents > 0) parts.push_back(std::to_string(runningAgents) + " 个子代理运行中");
    if (waitingAsk) parts.push_back("等待确认提问");
    if (streamingOrThinking) parts.push_back("正在思考 / 输出内容");
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += "、";
        out += parts[i];
    }
    return out;
}

HarnessApp::SessionBusyInfo HarnessApp::DescribeSessionBusy(const Session& s) const {
    SessionBusyInfo info;
    info.label = s.label.empty() ? "当前会话" : s.label;
    if (s.originKind != "live" || s.liveEof || s.disconnected) {
        return info;
    }
    for (const auto& kv : s.jobsByCall) {
        if (kv.second.status == "running") ++info.runningJobs;
    }
    for (const auto& kv : s.timersById) {
        if (kv.second.status == "pending") ++info.pendingTimers;
    }
    for (const auto& kv : s.transcript.Agents()) {
        if (kv.second.started && !kv.second.ended) ++info.runningAgents;
    }
    if (s.coreState == "waiting") {
        info.waitingAsk = true;
    }
    if (s.coreState == "running") {
        info.streamingOrThinking = true;
    } else {
        for (const std::string& id : s.transcript.Order()) {
            const Block* b = s.transcript.FindBlock(id);
            if (b && !b->ended && (b->kind == "reasoning" || b->kind == "assistant" || b->kind == "tool_call")) {
                info.streamingOrThinking = true;
                break;
            }
        }
    }
    return info;
}

std::vector<HarnessApp::SessionBusyInfo> HarnessApp::CollectBusySessions() const {
    std::vector<SessionBusyInfo> out;
    for (const auto& sp : m_sessions) {
        if (!sp) continue;
        SessionBusyInfo info = DescribeSessionBusy(*sp);
        if (info.IsBusy()) {
            out.push_back(std::move(info));
        }
    }
    return out;
}

bool HarnessApp::ShouldAllowWindowClose() {
    if (m_forceCloseConfirmed) {
        m_forceCloseConfirmed = false;
        return true;
    }
    if (m_options.HasAnyProbe() && !m_options.closeGuardProbe) {
        return true;
    }
    const auto busy = CollectBusySessions();
    if (busy.empty()) {
        return true;
    }
    OpenCloseConfirmOverlay(CloseConfirmKind::Window, nullptr);
    return false;
}

std::unique_ptr<ECDI::Widget> HarnessApp::BuildCloseConfirmSheet() {
    auto panel = std::make_unique<ECDI::Panel>();
    m_hud.closeConfirmPanel = panel.get();
    panel->SetSize(440, 260);
    panel->SetLayout(std::make_unique<ECDI::VerticalLayout>(10, true, 18));
    panel->SetStyle(ECDI::PanelStyleOverride{
        .background = Pick(m_options.probeContrast, kCardBg, kProbeBg),
        .cornerRadius = kRadiusCard,
        .borderWidth = 1.0f,
        .borderColor = Pick(m_options.probeContrast, kCardBorder, kProbeBg)});

    auto title = std::make_unique<ECDI::Label>("仍有进行中的任务，确认关闭？");
    m_hud.closeConfirmTitle = title.get();
    title->SetSize(404, 24);
    title->SetFont(harness::SansFont(15.0f));
    title->SetTextColor(Pick(m_options.probeContrast, kDarkInk, kProbeInk));
    panel->AddChild(std::move(title));

    auto body = std::make_unique<ECDI::Panel>();
    m_hud.closeConfirmBody = body.get();
    body->SetSize(404, 140);
    body->SetStretch(1);
    body->SetLayout(std::make_unique<ECDI::VerticalLayout>(6, true, 0));
    body->SetStyle(ECDI::PanelStyleOverride{
        .background = Pick(m_options.probeContrast, kCardBg, kProbeBg),
        .borderWidth = 0.0f});
    panel->AddChild(std::move(body));

    auto foot = std::make_unique<ECDI::Panel>();
    foot->SetSize(404, 32);
    foot->SetLayout(std::make_unique<ECDI::HorizontalLayout>(10, false, 0));
    foot->SetStyle(ECDI::PanelStyleOverride{
        .background = Pick(m_options.probeContrast, kCardBg, kProbeBg),
        .borderWidth = 0.0f});

    auto spacer = std::make_unique<ECDI::Panel>();
    spacer->SetSize(10, 32);
    spacer->SetStretch(1);
    spacer->SetStyle(ECDI::PanelStyleOverride{
        .background = Pick(m_options.probeContrast, kCardBg, kProbeBg),
        .borderWidth = 0.0f});
    foot->AddChild(std::move(spacer));

    auto cancelBtn = std::make_unique<ECDI::Button>("继续保留");
    m_hud.closeConfirmCancelBtn = cancelBtn.get();
    cancelBtn->SetSize(96, 30);
    cancelBtn->SetFont(harness::SansFont(13.0f));
    cancelBtn->SetTextColor(Pick(m_options.probeContrast, kDarkInk, kProbeInk));
    cancelBtn->SetStyle(ECDI::ButtonStyleOverride{
        .background = Pick(m_options.probeContrast, kToolHeaderBg, kProbeBg),
        .border = Pick(m_options.probeContrast, kCardBorder, kProbeBg),
        .borderWidth = 1.0f,
        .cornerRadius = kRadiusBtn,
        .pressedBackground = Pick(m_options.probeContrast, kToolHeaderPressed, kProbeBg),
        .hoverBackground = Pick(m_options.probeContrast, kToolHeaderHover, kProbeBg)});
    cancelBtn->SetOnClick([this] { CloseCloseConfirmOverlay(); });
    foot->AddChild(std::move(cancelBtn));

    auto forceBtn = std::make_unique<ECDI::Button>("仍然关闭");
    m_hud.closeConfirmForceBtn = forceBtn.get();
    forceBtn->SetSize(96, 30);
    forceBtn->SetFont(harness::SansFont(13.0f));
    forceBtn->SetTextColor(kErrorDark);
    forceBtn->SetStyle(ECDI::ButtonStyleOverride{
        .background = kErrSoft,
        .border = kErrBorder,
        .borderWidth = 1.0f,
        .cornerRadius = kRadiusBtn,
        .pressedBackground = kErrBorder,
        .hoverBackground = kErrSoft});
    forceBtn->SetOnClick([this] { ConfirmForceClose(); });
    foot->AddChild(std::move(forceBtn));

    panel->AddChild(std::move(foot));
    return panel;
}

void HarnessApp::OpenCloseConfirmOverlay(CloseConfirmKind kind, Session* target) {
    if (!m_window || !m_hud.closeConfirmPanel) return;
    m_closeConfirmKind = kind;
    m_closeConfirmTargetSession = target;
    m_closeConfirmOpen = true;

    ECDI::Widget& overlayRoot = m_window->GetOverlayRoot();
    if (m_closeConfirmMaskOwned) overlayRoot.AddChild(std::move(m_closeConfirmMaskOwned));
    if (m_closeConfirmSheetOwned) overlayRoot.AddChild(std::move(m_closeConfirmSheetOwned));

    if (m_hud.closeConfirmTitle) {
        m_hud.closeConfirmTitle->SetText(kind == CloseConfirmKind::Session
                                             ? "该会话仍有进行中的任务，确认删除？"
                                             : "仍有进行中的任务，确认关闭窗口？");
    }
    if (m_hud.closeConfirmBody) {
        while (m_hud.closeConfirmBody->GetChildCount() > 0) {
            m_hud.closeConfirmBody->RemoveChild(m_hud.closeConfirmBody->GetChildAt(0));
        }
        std::vector<SessionBusyInfo> items;
        if (kind == CloseConfirmKind::Session && target) {
            items.push_back(DescribeSessionBusy(*target));
        } else {
            items = CollectBusySessions();
        }
        for (const auto& info : items) {
            auto lbl = uikit::Label("• " + info.label + "：" + info.Summary(),
                                    404, 22, Pick(m_options.probeContrast, kDarkMuted, kProbeInk), 13.0f);
            lbl->SetWordWrap(true);
            m_hud.closeConfirmBody->AddChild(std::move(lbl));
        }
        auto hint = uikit::Label("关闭后将中断正在运行的后台任务与未触发定时器。",
                                 404, 20, kWarn, 12.0f);
        m_hud.closeConfirmBody->AddChild(std::move(hint));
    }

    if (m_hud.closeConfirmMask) m_hud.closeConfirmMask->SetVisible(true);
    m_hud.closeConfirmPanel->SetVisible(true);
    LayoutCloseConfirmOverlay();
    RequestRepaint();
}

void HarnessApp::CloseCloseConfirmOverlay() {
    m_closeConfirmOpen = false;
    m_closeConfirmKind = CloseConfirmKind::None;
    m_closeConfirmTargetSession = nullptr;
    if (m_hud.closeConfirmPanel) m_hud.closeConfirmPanel->SetVisible(false);
    if (m_hud.closeConfirmMask) m_hud.closeConfirmMask->SetVisible(false);
    RequestRepaint();
}

void HarnessApp::LayoutCloseConfirmOverlay() {
    if (!m_window || !m_hud.closeConfirmPanel || !m_hud.closeConfirmPanel->IsVisible()) return;
    ECDI::Widget& root = m_window->GetRootWidget();
    const int rw = root.GetWidth();
    const int rh = root.GetHeight();
    if (m_hud.closeConfirmMask) {
        m_hud.closeConfirmMask->SetSize(rw, rh);
        m_hud.closeConfirmMask->SetPosition(0, 0);
    }
    const int w = std::clamp(rw - 80, 320, 460);
    const int h = std::clamp(rh - 80, 200, 280);
    m_hud.closeConfirmPanel->SetSize(w, h);
    m_hud.closeConfirmPanel->SetPosition((rw - w) / 2, (rh - h) / 2);
    m_hud.closeConfirmPanel->Arrange();
}

void HarnessApp::ConfirmForceClose() {
    const CloseConfirmKind kind = m_closeConfirmKind;
    Session* target = m_closeConfirmTargetSession;
    CloseCloseConfirmOverlay();
    m_forceCloseConfirmed = true;
    if (kind == CloseConfirmKind::Session && target) {
        for (size_t i = 0; i < m_sessions.size(); ++i) {
            if (m_sessions[i].get() == target) {
                DeleteSessionAt(i);
                break;
            }
        }
        m_forceCloseConfirmed = false;
    } else if (kind == CloseConfirmKind::Window && m_window) {
        m_window->RequestClose();
    }
}
