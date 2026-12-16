#include "App.h"
#include "AppInternal.h"

#include "ECDI/EventSystem/Input/KeyBoard/KeyCode.h"
#include "ECDI/EventSystem/Input/KeyBoard/KeyDownEvent.h"
#include "ECDI/Widget/Label.h"
#include "ECDI/Widget/Panel.h"

#include <cstdio>
#include <string>

void HarnessApp::RunTimerProbe() {
    m_probeState.timerProbeDone = true;
    TimerProbeRec rec;
    if (!m_sess) {
        rec.note = "no active session";
        m_probeState.timerProbeLog.push_back(std::move(rec));
        return;
    }
    rec.modelTimers = m_sess->timersById.size();
    for (const auto& kv : m_sess->timersById) {
        if (kv.second.status == "fired") ++rec.firedTimers;
    }
    rec.unknownTypes = m_sess->transcript.UnknownTypes();
    if (rec.modelTimers == 0) {
        rec.matched = (rec.firedTimers == 0 && rec.unknownTypes == 0);
    } else {
        rec.matched = (rec.firedTimers == rec.modelTimers && rec.unknownTypes == 0 && m_sess->hasTimersCap);
    }
    if (!rec.matched) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "modelTimers=%zu fired=%zu unknown=%zu hasTimersCap=%d",
                      rec.modelTimers, rec.firedTimers, rec.unknownTypes, m_sess->hasTimersCap ? 1 : 0);
        rec.note = buf;
    }
    m_probeState.timerProbeLog.push_back(std::move(rec));
}

void HarnessApp::AppendTimerProbeSummary(std::string& json) {
    if (m_probeState.timerProbeLog.empty()) return;
    const TimerProbeRec& r = m_probeState.timerProbeLog.back();
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "  \"timerProbe\": [{\"phase\": \"%s\", \"modelTimers\": %zu, \"firedTimers\": %zu, "
                  "\"unknownTypes\": %zu, \"matched\": %s}],\n",
                  r.phase.c_str(), r.modelTimers, r.firedTimers, r.unknownTypes,
                  r.matched ? "true" : "false");
    json += buf;
}

void HarnessApp::RunCloseGuardProbe() {
    m_probeState.closeGuardProbeDone = true;
    CloseGuardProbeRec rec;
    if (!m_sess) {
        rec.note = "no active session";
        m_probeState.closeGuardProbeLog.push_back(std::move(rec));
        return;
    }

    // Save session state and force live idle baseline.
    const std::string savedOrigin = m_sess->originKind;
    const bool savedLiveEof = m_sess->liveEof;
    const bool savedDisc = m_sess->disconnected;
    const std::string savedCoreState = m_sess->coreState;
    const auto savedJobs = m_sess->jobsByCall;
    const auto savedTimers = m_sess->timersById;

    m_sess->originKind = "live";
    m_sess->liveEof = false;
    m_sess->disconnected = false;
    m_sess->coreState = "idle";
    m_sess->jobsByCall.clear();
    m_sess->timersById.clear();

    // 1. Idle session allows close.
    rec.idleAllowed = ShouldAllowWindowClose();

    // 2. Running job blocks close & opens overlay.
    JobView jv;
    jv.id = "j-probe";
    jv.call = "c-probe";
    jv.status = "running";
    m_sess->jobsByCall["c-probe"] = jv;
    rec.jobBlocked = !ShouldAllowWindowClose() && m_closeConfirmOpen &&
                     m_hud.closeConfirmPanel && m_hud.closeConfirmPanel->IsVisible();
    CloseCloseConfirmOverlay();
    m_sess->jobsByCall.clear();

    // 3. Pending timer blocks close.
    TimerView tv;
    tv.id = "t-probe";
    tv.label = "probe";
    tv.status = "pending";
    m_sess->timersById["t-probe"] = tv;
    rec.timerBlocked = !ShouldAllowWindowClose() && m_closeConfirmOpen;
    CloseCloseConfirmOverlay();
    m_sess->timersById.clear();

    // 4. Waiting ask blocks close.
    m_sess->coreState = "waiting";
    rec.askBlocked = !ShouldAllowWindowClose() && m_closeConfirmOpen;
    CloseCloseConfirmOverlay();

    // 5. Running/thinking blocks close + Esc cancels overlay.
    m_sess->coreState = "running";
    rec.runningBlocked = !ShouldAllowWindowClose() && m_closeConfirmOpen;
    if (m_closeConfirmOpen) {
        ECDI::KeyDownEvent esc(m_window, ECDI::KeyCode::Escape, ECDI::KeyModifier::None);
        rec.escCanceled = HandleGlobalKeyDown(esc) && !m_closeConfirmOpen;
    }

    // 6. Force confirm allows close.
    m_forceCloseConfirmed = true;
    rec.forceAllowed = ShouldAllowWindowClose();
    m_forceCloseConfirmed = false;

    // Restore session state.
    m_sess->originKind = savedOrigin;
    m_sess->liveEof = savedLiveEof;
    m_sess->disconnected = savedDisc;
    m_sess->coreState = savedCoreState;
    m_sess->jobsByCall = savedJobs;
    m_sess->timersById = savedTimers;

    rec.matched = rec.idleAllowed && rec.jobBlocked && rec.timerBlocked &&
                  rec.askBlocked && rec.runningBlocked && rec.escCanceled && rec.forceAllowed;
    if (!rec.matched) {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "idle=%d job=%d timer=%d ask=%d run=%d esc=%d force=%d",
                      rec.idleAllowed, rec.jobBlocked, rec.timerBlocked,
                      rec.askBlocked, rec.runningBlocked, rec.escCanceled, rec.forceAllowed);
        rec.note = buf;
    }
    m_probeState.closeGuardProbeLog.push_back(std::move(rec));
}

void HarnessApp::AppendCloseGuardProbeSummary(std::string& json) {
    if (m_probeState.closeGuardProbeLog.empty()) return;
    const CloseGuardProbeRec& r = m_probeState.closeGuardProbeLog.back();
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "  \"closeGuardProbe\": [{\"phase\": \"%s\", \"idleAllowed\": %s, \"jobBlocked\": %s, "
                  "\"timerBlocked\": %s, \"askBlocked\": %s, \"runningBlocked\": %s, "
                  "\"escCanceled\": %s, \"forceAllowed\": %s, \"matched\": %s}],\n",
                  r.phase.c_str(), r.idleAllowed ? "true" : "false", r.jobBlocked ? "true" : "false",
                  r.timerBlocked ? "true" : "false", r.askBlocked ? "true" : "false",
                  r.runningBlocked ? "true" : "false", r.escCanceled ? "true" : "false",
                  r.forceAllowed ? "true" : "false", r.matched ? "true" : "false");
    json += buf;
}
