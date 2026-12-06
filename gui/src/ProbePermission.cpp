// ============================================================
// 权限模式探针（--perm-probe，协议 v7 §3.15）
// ------------------------------------------------------------
// 守的是三条「界面看不见就会错」的东西：
//   ① **cap 门控**：`caps.permission` 决定控件在不在一整行（不是文案，是存在性）；
//   ② **确认 → 文案**：`mode` ack 是唯一真相源，控件文案必须跟着 `m_sess->permissionMode`；
//   ③ **回放拒绝**：没有 writer 的会话（夹具回放）点它不能发请求、不能崩。
//
// 相：
//   · hello-cap            cap 在场 ⇒ 控件可见，且文案与当前档一致
//   · ack-applied          夹具里的 `mode ok:true mode:"edit"` 被吸收 ⇒ 文案翻成「写入：自动」
//   · cap-off-negative     把 cap 摘掉 ⇒ 控件必须**消失**（负对照：可见性由 cap 决定，不是碰巧）
//   · cap-restore          还原 cap ⇒ 控件回来且文案仍是「写入：自动」（可逆）
//   · replay-toggle-refused 回放会话点它 ⇒ 不发请求（pending/queued 全空），只落一行提示
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "PromptBar.h"
#include "ThemeUsing.h"
#include "ECDI/Widget/Button.h"

#include <chrono>
#include <cstdio>
#include <string>

namespace {

const char* BoolText(bool v) { return v ? "true" : "false"; }

std::string TextOf(ECDI::Button* b) { return b ? b->GetText() : std::string(); }

bool VisibleOf(ECDI::Button* b) { return b != nullptr && b->IsVisible(); }

}  // namespace

void HarnessApp::RunPermissionProbe() {
    if (!m_sess || !m_promptBar || !m_promptBar->permissionButton()) {
        m_probeState.permProbeDone = true;
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (m_probeState.permProbeStep > 0 && now < m_probeState.permProbeNextAt) return;

    auto rec = [this](const char* phase, bool matched, std::string note) {
        PermissionProbeRec r;
        r.phase = phase;
        r.cap = m_sess->hasPermissionCap;
        r.visible = VisibleOf(m_promptBar->permissionButton());
        r.text = TextOf(m_promptBar->permissionButton());
        r.mode = m_sess->permissionMode;
        r.matched = matched;
        r.note = std::move(note);
        m_probeState.permProbeLog.push_back(std::move(r));
    };
    auto expectText = [this]() {
        return m_sess->permissionMode == "edit" ? std::string("写入：自动")
                                                : std::string("写入：需确认");
    };

    switch (m_probeState.permProbeStep) {
        case 0: {
            // 先给布局一帧：控件的显隐/尺寸由 SyncPermissionControl + Arrange 落地。
            m_probeState.permProbeStep = 1;
            m_probeState.permProbeNextAt = now + std::chrono::milliseconds(200);
            return;
        }
        case 1: {
            const bool ok = m_sess->hasPermissionCap && VisibleOf(m_promptBar->permissionButton()) &&
                            TextOf(m_promptBar->permissionButton()) == expectText();
            char note[160];
            std::snprintf(note, sizeof(note), "cap=%s visible=%s text=%s mode=%s",
                          BoolText(m_sess->hasPermissionCap),
                          BoolText(VisibleOf(m_promptBar->permissionButton())),
                          TextOf(m_promptBar->permissionButton()).c_str(),
                          m_sess->permissionMode.c_str());
            rec("hello-cap", ok, note);
            m_probeState.permProbeStep = 2;
            m_probeState.permProbeNextAt = now + std::chrono::milliseconds(6000);  // ack 截止
            return;
        }
        case 2: {
            if (m_sess->permissionMode == "edit") {
                const bool ok = TextOf(m_promptBar->permissionButton()) == expectText();
                rec("ack-applied", ok,
                    "text=" + TextOf(m_promptBar->permissionButton()) + " mode=edit");

                // 负对照：摘掉 cap ⇒ 控件必须消失（证明可见性由 cap 决定）。
                m_sess->hasPermissionCap = false;
                SyncPermissionControl();
                rec("cap-off-negative", !VisibleOf(m_promptBar->permissionButton()),
                    std::string("visible=") + BoolText(VisibleOf(m_promptBar->permissionButton())));

                // 还原：控件回来，文案仍是 edit（负对照只动了一个自变量）。
                m_sess->hasPermissionCap = true;
                SyncPermissionControl();
                const bool restored = VisibleOf(m_promptBar->permissionButton()) &&
                                      TextOf(m_promptBar->permissionButton()) == expectText();
                rec("cap-restore", restored,
                    "text=" + TextOf(m_promptBar->permissionButton()));

                // 回放拒绝：没有 writer ⇒ 不发请求，只落提示（不崩、不产生 pending）。
                m_promptBar->TriggerPermissionToggle();
                const bool refused = m_sess->pendingModeId.empty() && m_sess->queuedMode.empty();
                rec("replay-toggle-refused", refused,
                    std::string("pending=") + (m_sess->pendingModeId.empty() ? "empty" : "SET"));

                // 切会话同步：新建无 cap 空会话 ⇒ 控件隐藏；切回原会话 ⇒ 控件恢复并显示「写入：自动」。
                NewSession();
                const bool hiddenInNew = !VisibleOf(m_promptBar->permissionButton());
                SwitchToSession(0);
                const bool restoredInOrig = VisibleOf(m_promptBar->permissionButton()) &&
                                            TextOf(m_promptBar->permissionButton()) == expectText();
                rec("session-switch-sync", hiddenInNew && restoredInOrig,
                    std::string("hiddenInNew=") + BoolText(hiddenInNew) + " restored=" +
                        BoolText(restoredInOrig) + " text=" + TextOf(m_promptBar->permissionButton()));

                // plan / auto 文案投影校验，随后还原回 edit。
                m_sess->permissionMode = "plan";
                SyncPermissionControl();
                const std::string planText = TextOf(m_promptBar->permissionButton());
                m_sess->permissionMode = "auto";
                SyncPermissionControl();
                const std::string autoText = TextOf(m_promptBar->permissionButton());
                m_sess->permissionMode = "edit";
                SyncPermissionControl();
                rec("plan-auto-labels",
                    planText == "模式：规划" && autoText == "模式：全自动",
                    "plan=" + planText + " auto=" + autoText);

                // PermissionPopup 浮层开合生命周期（打开非空、关闭归零，收尾无悬垂句柄）。
                SetPermissionPopupOpen(true);
                const bool popOpened = m_permissionPopupOpen && m_hud.permissionPopup != nullptr;
                SetPermissionPopupOpen(false);
                const bool popClosed = !m_permissionPopupOpen && m_hud.permissionPopup == nullptr;
                rec("permission-popup-lifecycle", popOpened && popClosed,
                    std::string("opened=") + BoolText(popOpened) + " closed=" + BoolText(popClosed));

                m_probeState.permProbeStep = 3;
                m_probeState.permProbeDone = true;
                return;
            }
            if (now >= m_probeState.permProbeNextAt) {
                rec("ack-applied", false, "超时：夹具里的 mode ack 未被吸收");
                m_probeState.permProbeStep = 3;
                m_probeState.permProbeDone = true;
                return;
            }
            m_probeState.permProbeNextAt = now;   // 下个 tick 再来（不等固定间隔）
            return;
        }
        default:
            m_probeState.permProbeDone = true;
            return;
    }
}

void HarnessApp::AppendPermissionProbeSummary(std::string& json) {
    json += "  \"permProbe\": [";
    for (size_t i = 0; i < m_probeState.permProbeLog.size(); ++i) {
        const PermissionProbeRec& r = m_probeState.permProbeLog[i];
        json += (i ? ", " : "");
        char b[640];
        std::snprintf(b, sizeof(b),
                      "{\"phase\": \"%s\", \"cap\": %s, \"visible\": %s, "
                      "\"text\": \"%s\", \"mode\": \"%s\", \"matched\": %s, \"note\": \"%s\"}",
                      r.phase.c_str(), BoolText(r.cap), BoolText(r.visible), r.text.c_str(),
                      r.mode.c_str(), BoolText(r.matched), r.note.c_str());
        json += b;
    }
    json += "],\n";
}
