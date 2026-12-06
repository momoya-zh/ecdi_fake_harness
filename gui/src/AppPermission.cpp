#include "App.h"
#include "AppInternal.h"
#include "PromptBar.h"
#include "ThemeUsing.h"

#include <string>

// ── ★ v7（2026-12-05，协议 §3.15）：权限模式 ───────────────────────────────
//
// 三条纪律（都能在代码里找到对应行）：
//  1. **cap 门控**：`caps.permission` 没声明 ⇒ 不发请求（对它是未知消息）；
//     回放会话没有 writer ⇒ 也不发（如实提示，不假装成功）。
//  2. **排队**：running/waiting 时不发，记 `queuedMode`，等 `state:idle` 兑现
//     （与 `model` 同族，I15 要求请求仅 idle 合法）。
//  3. **不乐观更新**：本地 `permissionMode` 只在收到 `mode` 确认后改；
//     显示滞后只是多点一次，「显示需确认、实际自动写」才是危险方向。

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
    if (target != "ask" && target != "edit") return;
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
        AddNoticeRow("[权限模式切换已排队：" +
                         std::string(target == "edit" ? "写入自动" : "写入需确认") +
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
