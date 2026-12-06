#include "App.h"
#include "AppConfig.h"
#include "AppInternal.h"
#include "PromptBar.h"
#include "ThemeUsing.h"
#include "ECDI/Platform/PlatformWindow.h"
#include "ECDI/Widget/Button.h"
#include "ECDI/Widget/Label.h"
#include "ECDI/Widget/Panel.h"
#include "ECDI/Widget/ScrollView.h"

#include <algorithm>
#include <string>
#include <vector>

// ── ★ v7（2026-12-05，协议 §3.15）：权限模式 ───────────────────────────────
//
// 三条纪律（都能在代码里找到对应行）：
//  1. **cap 门控**：`caps.permission` 没声明 ⇒ 不发请求（对它是未知消息）；
//     回放会话没有 writer ⇒ 也不发（如实提示，不假装成功）。
//  2. **排队**：running/waiting 时不发，记 `queuedMode`，等 `state:idle` 兑现
//     （与 `model` 同族，I15 要求请求仅 idle 合法）。
//  3. **不乐观更新**：本地 `permissionMode` 只在收到 `mode` 确认后改；
//     显示滞后只是多点一次，「显示需确认、实际自动写」才是危险方向。

namespace {

const char* PermissionModeLabel(const std::string& m) {
    if (m == "plan") return "规划（只读）";
    if (m == "edit") return "写入自动";
    if (m == "auto") return "全自动";
    return "写入需确认";
}

}  // namespace

void HarnessApp::RequestPermissionMode(const std::string& target) {
    if (!m_sess) return;
    if (!m_sess->hasPermissionCap) {
        AddNoticeRow("[core 未声明 permission 能力：不发送切换请求]", kDarkMuted);
        return;
    }
    if (!m_sess->writer) {
        AddNoticeRow("[回放会话没有 core：权限模式不可切换]", kDarkMuted);
        return;
    }
    if (m_sess->disconnected || m_sess->protocolIncompatible) {
        AddNoticeRow("[会话已断开：权限模式不可切换]", kDarkMuted);
        return;
    }
    if (!IsValidPermissionMode(target)) return;
    if (m_sess->coreState != "idle" || !m_sess->pendingWorkspaceId.empty() ||
        !m_sess->pendingModeId.empty()) {
        if (target == m_sess->permissionMode && m_sess->pendingModeId.empty()) {
            if (!m_sess->queuedMode.empty()) {
                m_sess->queuedMode.clear();
                AddNoticeRow("[已取消排队中的权限模式切换]", kDarkMuted);
            }
            return;
        }
        m_sess->queuedMode = target;
        AddNoticeRow("[权限模式切换已排队：" + std::string(PermissionModeLabel(target)) +
                         (m_sess->pendingModeId.empty() ? "（本轮结束后生效）]" : "（上一条确认后生效）]"),
                     kDarkMuted);
        return;
    }
    if (target == m_sess->permissionMode) return;
    SendPermissionMode(target);
}

void HarnessApp::SendPermissionMode(const std::string& target) {
    if (!m_sess || !m_sess->writer || !m_sess->hasPermissionCap) return;
    // ★ id 用写方向 seq 派生（与 model 的 `m<seq>` 同构，前缀不同 ⇒ I15 的
    //   「一份流内互不相同」在两类消息混排时也成立）。
    const std::string id = "pm" + std::to_string(m_sess->writer->LastSeqSent() + 1);
    m_sess->pendingModeId = id;
    if (!m_sess->writer->Mode(id, target)) {
        m_sess->pendingModeId.clear();
        AddNoticeRow("[权限模式切换请求发送失败]", kErrorDark);
        return;
    }
    AddNoticeRow("[权限模式切换已发送] 等待 core 确认", kDarkMuted);
}

void HarnessApp::SendPendingModeSwitchIfIdle() {
    if (!m_sess || !m_sess->writer || m_sess->queuedMode.empty()) return;
    if (m_sess->coreState != "idle" || !m_sess->pendingWorkspaceId.empty()) return;
    const std::string target = m_sess->queuedMode;
    m_sess->queuedMode.clear();
    SendPermissionMode(target);
}

void HarnessApp::SyncPermissionControl() {
    if (!m_promptBar) return;
    const bool cap = (m_sess != nullptr) && m_sess->hasPermissionCap;
    m_promptBar->SetPermissionIndicator(cap, cap ? m_sess->permissionMode : std::string("ask"));
}

std::unique_ptr<ECDI::Widget> HarnessApp::BuildPermissionPopup() {
    const int kPopW = 248;
    const int kPadX = 8;
    const int kRowH = 26;
    const int kGapY = 2;

    const std::string curMode = (m_sess && !m_sess->queuedMode.empty())
                                    ? m_sess->queuedMode
                                    : (m_sess ? m_sess->permissionMode : std::string("ask"));

    struct Option {
        std::string value;
        std::string label;
    };
    const std::vector<Option> opts = {
        {"plan", "规划（只读，禁写/命令/MCP）"},
        {"ask", "需确认（默认，逐次弹窗）"},
        {"edit", "写入自动（.git/ 除外）"},
        {"auto", "全自动（L1 沙盒，删改仍确认）"},
    };

    const int titleH = 20;
    const int listH = static_cast<int>(opts.size()) * (kRowH + kGapY);
    const int popH = 8 + titleH + 4 + listH + 6;

    auto pop = std::make_unique<ECDI::Panel>();
    m_hud.permissionPopup = pop.get();
    pop->SetStyle(ECDI::PanelStyleOverride{
        .background = kCardBg,
        .cornerRadius = kRadiusBtn,
        .borderWidth = 1.0f,
        .borderColor = kCardBorder});

    auto title = std::make_unique<ECDI::Label>("权限模式");
    title->SetTextColor(kDarkInk);
    title->SetFont(harness::SansFont(harness::kFontSmall));
    title->SetSize(kPopW - 2 * kPadX, titleH);
    title->SetPosition(kPadX, 8);
    pop->AddChild(std::move(title));

    auto list = std::make_unique<ECDI::Panel>();
    m_hud.permissionPopupList = list.get();
    list->SetSize(kPopW - 2 * kPadX, listH);
    list->SetPosition(kPadX, 8 + titleH + 4);

    int y = 0;
    for (const auto& o : opts) {
        const bool active = (o.value == curMode);
        auto btn = std::make_unique<ECDI::Button>((active ? "● " : "   ") + o.label);
        btn->SetTextColor(active ? kDarkInk : kDarkMuted);
        btn->SetFont(harness::SansFont(harness::kFontSmall));
        btn->SetStyle(ECDI::ButtonStyleOverride{
            .background = active ? kPanel2 : ECDI::Color(0, 0, 0, 0),
            .borderWidth = 0.0f,
            .cornerRadius = 6.0f,
            .pressedBackground = kToolHeaderPressed,
            .hoverBackground = kToolHeaderHover,
            .textAlignment = ECDI::TextAlignment::Left});
        btn->SetSize(kPopW - 2 * kPadX, kRowH);
        btn->SetPosition(0, y);
        btn->SetOnClick([this, val = o.value] {
            SetPermissionPopupOpen(false);
            RequestPermissionMode(val);
        });
        list->AddChild(std::move(btn));
        y += kRowH + kGapY;
    }
    pop->AddChild(std::move(list));
    pop->SetSize(kPopW, popH);
    return pop;
}

void HarnessApp::RepositionPermissionPopup() {
    if (!m_hud.permissionPopup) return;
    const int pw = m_hud.permissionPopup->GetWidth();
    const int ph = m_hud.permissionPopup->GetHeight();
    int x = 0;
    int y = 0;
    if (m_promptBar && m_promptBar->permissionButton()) {
        const ECDI::Point b = m_promptBar->permissionButton()->GetAbsolutePosition();
        x = static_cast<int>(b.x);
        y = static_cast<int>(b.y) - ph - 6;
    } else if (m_scroll) {
        const ECDI::Point s = m_scroll->GetAbsolutePosition();
        x = static_cast<int>(s.x) + 12;
        y = static_cast<int>(s.y) + std::max(0, m_scroll->GetHeight() - ph - 8);
    }
    if (m_window) {
        const ECDI::Size client = m_window->GetPlatformWindow().GetClientSize();
        const int cw = static_cast<int>(client.width);
        const int ch = static_cast<int>(client.height);
        x = std::clamp(x, 8, std::max(8, cw - pw - 8));
        y = std::clamp(y, 0, std::max(0, ch - ph - 8));
    }
    m_hud.permissionPopup->SetPosition(x, y);
}

void HarnessApp::ClosePermissionPopup() {
    if (m_window && m_hud.permissionPopup) {
        m_window->HideOverlay(m_hud.permissionPopup);
    }
    m_hud.permissionPopup = nullptr;
    m_hud.permissionPopupList = nullptr;
}

void HarnessApp::SetPermissionPopupOpen(bool open) {
    const bool shown = (m_hud.permissionPopup != nullptr);
    if (m_permissionPopupOpen == open && shown == open) {
        return;
    }
    if (!open) {
        m_permissionPopupOpen = false;
        ClosePermissionPopup();
        RequestRepaint();
        return;
    }
    if (!m_window || !m_scroll) return;
    m_permissionPopupOpen = true;
    if (m_moreMenuOpen) SetMoreMenuOpen(false);
    if (m_modelPopupOpen) SetModelPopupOpen(false);
    if (m_thinkingPopupOpen) SetThinkingPopupOpen(false);
    auto pop = BuildPermissionPopup();
    pop->SetVisible(true);

    ECDI::OverlayOptions options;
    options.layer = ECDI::OverlayLayer::Normal;
    options.lightDismiss = ECDI::LightDismissPolicy::PassThrough;
    options.exemptWidget = m_promptBar ? m_promptBar->permissionButton() : nullptr;
    ECDI::Widget* const thisPopup = pop.get();
    options.onClosed = [this, thisPopup] {
        if (m_hud.permissionPopup != thisPopup) return;
        m_permissionPopupOpen = false;
        m_hud.permissionPopup = nullptr;
        m_hud.permissionPopupList = nullptr;
    };
    if (!m_window->ShowOverlay(std::move(pop), options)) {
        m_permissionPopupOpen = false;
        m_hud.permissionPopup = nullptr;
        m_hud.permissionPopupList = nullptr;
        return;
    }
    RepositionPermissionPopup();
    RequestRepaint();
}
