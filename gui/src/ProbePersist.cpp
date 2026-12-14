// ============================================================
// --persist-probe：会话持久化与恢复（L1~L4）判据
// ------------------------------------------------------------
// 判据组：
//   discover-metas        扫描与排序（按 createdAt, id 升序）
//   restore-sessions      启动恢复（originKind=journal，label 正确，timeline 恢复）
//   readonly-ui           只读外观（侧栏 [只读]，PromptBar 只读模式，继续按钮可见）
//   readonly-guard        只读拦截（禁止向 journal 会话追加 prompt）
//   continue-flow         继续功能（新建 live 会话并继承 workspace 与模型）
//   negative-missing-file 负对照（有 meta 但缺 jsonl 时优雅跳过不崩）
//   cleanup               测试临时目录清理完成
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "SessionStore.h"
#include "ThemeUsing.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace fs = std::filesystem;

void HarnessApp::RunPersistProbe() {
    m_probeState.persistProbeDone = true;
    auto& log = m_probeState.persistProbeLog;
    auto snap = [&log](const char* phase, bool matched, std::string detail) {
        PersistProbeRec rec;
        rec.phase = phase;
        rec.matched = matched;
        rec.detail = std::move(detail);
        log.push_back(std::move(rec));
    };

    std::error_code ec;
    const fs::path tempBase = fs::temp_directory_path(ec);
    if (ec) {
        snap("skipped-no-tempdir", false, "temp_directory_path failed: " + ec.message());
        return;
    }

    auto removeAllWithRetry = [](const fs::path& p, std::error_code& outEc) {
        // Windows 实时防护/索引器可能对刚落盘的测试文件短暂加锁，短重试避免偶发假红；
        // 若进程自身真有句柄未关，重试 10 次后仍会失败。
        for (int attempt = 0; attempt < 10; ++attempt) {
            outEc.clear();
            fs::remove_all(p, outEc);
            if (!outEc) break;
            if (attempt + 1 < 10) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    };

    const fs::path rootDir = tempBase / "ecdi-persist-probe";
    removeAllWithRetry(rootDir, ec);
    fs::create_directories(rootDir, ec);
    if (ec) {
        snap("skipped-no-tempdir", false, "failed to create test root: " + ec.message());
        return;
    }

    const fs::path wsA = rootDir / "workspaceA";
    const fs::path wsB = rootDir / "workspaceB";
    fs::create_directories(wsA, ec);
    fs::create_directories(wsB, ec);

    // ── ① discover-metas ──
    std::string wsA_str = wsA.generic_string();
    std::string wsB_str = wsB.generic_string();

    std::string ensureErr;
    SessionStore::EnsureEcdiDir(wsA, ensureErr);
    SessionStore::EnsureEcdiDir(wsB, ensureErr);

    SessionMeta m1;
    m1.id = "s-20261028-010000-aaaa";
    m1.createdAt = "2026-10-28T01:00:00Z";
    m1.lastUsedAt = m1.createdAt;
    m1.label = "Session Alpha";
    m1.providerId = "prov1";
    m1.modelName = "model-alpha";

    SessionMeta m2;
    m2.id = "s-20261028-020000-bbbb";
    m2.createdAt = "2026-10-28T02:00:00Z";
    m2.lastUsedAt = m2.createdAt;
    m2.label = "Session Beta";
    m2.providerId = "prov1";
    m2.modelName = "model-alpha";

    std::string err;
    bool s1 = SessionStore::SaveMetaAtomic(wsA_str, m1, err);
    bool s2 = SessionStore::SaveMetaAtomic(wsB_str, m2, err);

    // 写对应的 journal 简要内容（含真实 live 会话必有的 workspace ack 与 model ack，验证恢复时不误报 ack 不匹配）
    auto writeJournal = [](const fs::path& p, const std::string& wsPath) {
        std::ofstream f(p, std::ios::binary);
        f << "{\"t\":\"hello\",\"protocol\":3,\"caps\":[\"tools\",\"ask\",\"workspace\"],\"seq\":0}\n";
        f << "{\"t\":\"workspace\",\"request_id\":\"w1\",\"ok\":true,\"path\":\"" << wsPath << "\",\"seq\":1}\n";
        f << "{\"t\":\"state\",\"value\":\"running\",\"seq\":2}\n";
        f << "{\"t\":\"block_start\",\"id\":\"b1\",\"kind\":\"user\",\"client_id\":\"p1\",\"text\":\"hello world\",\"seq\":3}\n";
        f << "{\"t\":\"block_end\",\"id\":\"b1\",\"ok\":true,\"seq\":4}\n";
        f << "{\"t\":\"block_start\",\"id\":\"b2\",\"kind\":\"assistant\",\"seq\":5}\n";
        f << "{\"t\":\"delta\",\"id\":\"b2\",\"text\":\"greetings\",\"seq\":6}\n";
        f << "{\"t\":\"block_end\",\"id\":\"b2\",\"ok\":true,\"seq\":7}\n";
        f << "{\"t\":\"state\",\"value\":\"idle\",\"seq\":8}\n";
        return !f.fail();
    };

    const auto j1Path = SessionStore::JournalPath(wsA_str, m1.id);
    const auto j2Path = SessionStore::JournalPath(wsB_str, m2.id);
    bool w1 = writeJournal(j1Path, wsA_str);
    bool w2 = writeJournal(j2Path, wsB_str);

    auto metasA = SessionStore::ScanSessionMetas(wsA_str, err);
    auto metasB = SessionStore::ScanSessionMetas(wsB_str, err);

    bool discoverOk = s1 && s2 && w1 && w2 && (metasA.size() == 1) && (metasB.size() == 1) &&
                      (metasA[0].id == m1.id) && (metasB[0].id == m2.id);
    snap("discover-metas", discoverOk, discoverOk ? "scanned 2 sessions across 2 workspaces"
                                                  : "meta discovery or write failed");

    // ── ② restore-sessions ──
    m_appConfig.knownWorkspaces = {wsA_str, wsB_str};
    DiscoverAndRestoreJournalSessions();

    Session* restoredA = nullptr;
    Session* restoredB = nullptr;
    for (const auto& sess : m_sessions) {
        if (sess->sessionId == m1.id) restoredA = sess.get();
        if (sess->sessionId == m2.id) restoredB = sess.get();
    }

    auto hasAckErrorNotice = [](const Session* s) {
        if (!s) return true;
        for (const auto& e : s->timeline) {
            if (e.kind == TimelineEntry::Kind::Notice &&
                e.text.find("ack 不匹配") != std::string::npos) {
                return true;
            }
        }
        return false;
    };

    bool restoreOk = (restoredA != nullptr) && (restoredB != nullptr) &&
                     (restoredA->originKind == "journal") && (restoredB->originKind == "journal") &&
                     (restoredA->label == m1.label) && (restoredB->label == m2.label) &&
                     (!restoredA->timeline.empty()) && (!restoredB->timeline.empty()) &&
                     (restoredA->transcript.Violations() == 0) && (restoredB->transcript.Violations() == 0) &&
                     !hasAckErrorNotice(restoredA) && !hasAckErrorNotice(restoredB) &&
                     (restoredA->meta.lastSeq == 8) && (restoredB->meta.lastSeq == 8) &&
                     (restoredA->nextClientId == 2) && (restoredB->nextClientId == 2);
    snap("restore-sessions", restoreOk, restoreOk ? "both sessions restored with timeline"
                                                  : "session restoration failed");

    // ── ②b startup-gate：启动恢复的**闸**本身（受控对照）──
    //   2026-10-28 的缺陷就是这道闸：判据读 `corePath` 空不空，而无参启动的自动连接
    //   （`AppSettings.cpp:245`）已经把它填上 ⇒ 判据恒真 ⇒ 恢复被静默跳过。
    //   为什么在这里造两个 `CliOptions` 而不直接读 `m_options`：要判的是**判据函数**
    //   （`ShouldAutoRestoreSessions`），受控输入才有区分力——真跑一次的 `m_options`
    //   只有一个形状，任何实现都能绿。旧实现（读 corePath）会让 positive 变 false。
    {
        CliOptions autoConnected;                   // 无参启动 + 配置自动连上了 core
        autoConnected.corePath = "X:/ecdi-core.exe";
        autoConnected.sourceFromCli = false;

        CliOptions explicitCli;                     // 用户显式 --core
        explicitCli.corePath = "X:/ecdi-core.exe";
        explicitCli.sourceFromCli = true;

        const bool positive = ShouldAutoRestoreSessions(autoConnected);
        const bool negative = !ShouldAutoRestoreSessions(explicitCli);
        // ★ 元断言：两个输入只在 **一个**自变量上不同（corePath 逐字相同）。
        //   若这里写错成"两处都不同"，本相对任何实现都会绿——夹具没区分力。
        const bool inputsDiffer = (autoConnected.sourceFromCli != explicitCli.sourceFromCli) &&
                                  (autoConnected.corePath == explicitCli.corePath);
        const bool gateOk = inputsDiffer && positive && negative;
        snap("startup-gate", gateOk,
             gateOk ? "gate keys on sourceFromCli only (auto-filled corePath does not block restore)"
                    : (!inputsDiffer ? "fixture lacks discrimination (inputs identical)"
                                     : "gate re-derives source from paths"));
    }

    // ── ③ readonly-ui ──
    bool readonlyUiOk = false;
    if (restoredA) {
        SwitchToSessionByPtr(restoredA);
        RefreshHud();
        const bool barReadOnly = m_promptBar && m_promptBar->IsReadOnlyMode();
        const bool sendHidden = m_promptBar && m_promptBar->sendButton() && !m_promptBar->sendButton()->IsVisible();
        const bool contVisible = m_promptBar && m_promptBar->continueButton() && m_promptBar->continueButton()->IsVisible();
        const bool headContVisible = m_hud.continueBtn && m_hud.continueBtn->IsVisible();

        // 校验侧栏行文本含 [只读]
        auto rowW = BuildSessionRow(m_activeIndex, true);
        bool hasReadOnlyLabel = false;
        if (rowW) {
            for (size_t c = 0; c < rowW->GetChildCount(); ++c) {
                if (const auto* lbl = dynamic_cast<const ECDI::Label*>(rowW->GetChildAt(c))) {
                    if (lbl->GetText().find("[只读]") != std::string::npos) {
                        hasReadOnlyLabel = true;
                        break;
                    }
                }
            }
        }

        readonlyUiOk = barReadOnly && sendHidden && contVisible && headContVisible && hasReadOnlyLabel;
        snap("readonly-ui", readonlyUiOk, readonlyUiOk ? "all read-only visual markers present"
                                                       : "missing read-only visual markers");
    } else {
        snap("readonly-ui", false, "no restored session to test UI");
    }

    // ── ④ readonly-guard ──
    bool guardOk = false;
    if (restoredA) {
        const size_t rowsBefore = restoredA->rows.size();
        SendPrompt("testing forbidden prompt in read-only session");
        // 验证 SendPrompt 未将 prompt 加入转录内容（仅有 notice 或无变化）
        bool noUserBubbleAdded = true;
        for (const auto& entry : restoredA->timeline) {
            if (entry.text == "testing forbidden prompt in read-only session") {
                noUserBubbleAdded = false;
                break;
            }
        }
        guardOk = noUserBubbleAdded;
        snap("readonly-guard", guardOk, guardOk ? "prompt correctly blocked for journal session"
                                                : "prompt leaked into journal session");
    } else {
        snap("readonly-guard", false, "no restored session for guard test");
    }

    // ── ⑤ continue-flow ──
    bool continueOk = false;
    if (restoredA) {
        const size_t countBefore = m_sessions.size();
        ContinueCurrentSession();
        const size_t countAfter = m_sessions.size();
        const bool newSessionCreated = (countAfter == countBefore + 1);
        const bool inheritedWs = (m_sess && m_sess->workspacePath == wsA_str);
        const bool inputEditable = (m_promptBar && !m_promptBar->IsReadOnlyMode());
        const bool sendVisible = (m_promptBar && m_promptBar->sendButton() && m_promptBar->sendButton()->IsVisible());
        const bool contHidden = (m_promptBar && m_promptBar->continueButton() && !m_promptBar->continueButton()->IsVisible());
        const bool headContHidden = (m_hud.continueBtn && !m_hud.continueBtn->IsVisible());

        continueOk = newSessionCreated && inheritedWs && inputEditable && sendVisible && contHidden && headContHidden;
        snap("continue-flow", continueOk, continueOk ? "continued into editable session with inherited workspace"
                                                     : "continue flow failed to initialize new session");
    } else {
        snap("continue-flow", false, "no restored session for continue test");
    }

    // ── ⑥ negative-missing-file ──
    SessionMeta m3;
    m3.id = "s-20261028-030000-cccc";
    m3.createdAt = "2026-10-28T03:00:00Z";
    m3.label = "Missing Journal";
    SessionStore::SaveMetaAtomic(wsA_str, m3, err);
    // 故意不写 .jsonl 文件

    const size_t sessBeforeNeg = m_sessions.size();
    DiscoverAndRestoreJournalSessions();
    const size_t sessAfterNeg = m_sessions.size();

    // 缺失 journal 文件的会话应被安全跳过，不崩溃也不增加坏会话
    bool negativeOk = (sessAfterNeg == sessBeforeNeg);
    snap("negative-missing-file", negativeOk, negativeOk ? "missing journal safely ignored"
                                                         : "missing journal caused invalid session");

    // ── ⑥b delete-session-files：删除会话（含打开的 journal 句柄）必须真删磁盘文件 ──
    {
        bool delDiskOk = false;
        size_t idxA = static_cast<size_t>(-1);
        for (size_t i = 0; i < m_sessions.size(); ++i) {
            if (m_sessions[i] && m_sessions[i]->sessionId == m1.id) {
                idxA = i;
                break;
            }
        }
        if (idxA != static_cast<size_t>(-1)) {
            m_sessions[idxA]->journal = std::make_unique<SessionStore::JournalWriter>();
            std::string jOpenErr;
            m_sessions[idxA]->journal->Open(j1Path, jOpenErr);
            const bool deleted = DeleteSessionAt(idxA);
            const auto m1MetaPath = SessionStore::MetaPath(wsA_str, m1.id);
            std::error_code ec1, ec2;
            const bool j1Gone = !fs::exists(j1Path, ec1);
            const bool meta1Gone = !fs::exists(m1MetaPath, ec2);
            delDiskOk = deleted && j1Gone && meta1Gone;
        }
        snap("delete-session-files", delDiskOk,
             delDiskOk ? "session and its disk files removed even with open journal handle"
                       : "failed to remove session disk files");
    }

    // ── ⑥c remove-workspace-preserves-ecdi：移除工作区应清理内存与配置但保留磁盘 .ecdi ──
    {
        bool remWsOk = false;
        Workspace* wsBObj = WorkspaceByPath(wsB_str);
        if (wsBObj) {
            const std::string wsBId = wsBObj->id;
            const bool removed = RemoveWorkspace(wsBId);
            const bool wsGoneFromMem = (WorkspaceByPath(wsB_str) == nullptr);
            bool sessGoneFromMem = true;
            for (const auto& s : m_sessions) {
                if (s && s->workspaceId == wsBId) {
                    sessGoneFromMem = false;
                    break;
                }
            }
            bool goneFromConfig = true;
            for (const auto& kw : m_appConfig.knownWorkspaces) {
                if (kw == wsB_str) {
                    goneFromConfig = false;
                    break;
                }
            }
            std::error_code ecEcdi, ecJ2;
            const bool ecdiPreserved = fs::exists(SessionStore::EcdiDir(wsB), ecEcdi) &&
                                       fs::exists(j2Path, ecJ2);
            remWsOk = removed && wsGoneFromMem && sessGoneFromMem && goneFromConfig && ecdiPreserved;
        }
        snap("remove-workspace-preserves-ecdi", remWsOk,
             remWsOk ? "workspace removed from UI/config while preserving .ecdi on disk"
                     : "workspace removal or .ecdi preservation check failed");
    }

    // ── ⑦ cleanup ──
    removeAllWithRetry(rootDir, ec);
    snap("cleanup", !ec, ec ? "cleanup failed: " + ec.message() : "temporary test workspaces cleaned up");

    if (m_application) {
        m_application->Exit();
    }
}

void HarnessApp::AppendPersistProbeSummary(std::string& json) {
    json += "  \"persistProbe\": [";
    auto escP = [](const std::string& s) {
        std::string out;
        for (unsigned char c : s) {
            switch (c) {
                case '\\': out += "\\\\"; break;
                case '"': out += "\\\""; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char e[8];
                        std::snprintf(e, sizeof(e), "\\u%04x", c);
                        out += e;
                    } else {
                        out += static_cast<char>(c);
                    }
            }
        }
        return out;
    };
    for (size_t i = 0; i < m_probeState.persistProbeLog.size(); ++i) {
        const PersistProbeRec& r = m_probeState.persistProbeLog[i];
        json += (i ? ", " : "");
        char b[512];
        std::snprintf(b, sizeof(b),
                      "{\"phase\": \"%s\", \"matched\": %s, \"detail\": \"%s\"}",
                      escP(r.phase).c_str(), r.matched ? "true" : "false",
                      escP(r.detail).c_str());
        json += b;
    }
    json += "],\n";
}
