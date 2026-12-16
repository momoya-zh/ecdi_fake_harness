// ============================================================
// 流式接收：协议行解包 / 唤醒通路 / tick 派发 / 自动关闭
// ------------------------------------------------------------
// 为什么单独一个文件：这条链是**协议正确性的落点**——一行 jsonl 进来，
//   走哪条分支、什么时候标 live EOF、什么时候判「断流」、探针的派发链插在哪，
//   全在这里。它与"控件长什么样"无关（唯一例外是 CreateBlockRow/CreateAskRow
//   两个建行入口，那是协议事件与视图的唯一接缝）。
// ★ 纪律：`RouteLastMessage` 里**不许**直接摆控件——一律经建行入口。
//   （现状里它调 CreateBlockRow/CreateAskRow/AddNoticeRow，这条一直守着。）
// ★ 2026-10-25：从 App.cpp 切出（Stage 1d）。函数体逐字节相同。
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "Json.h"
#include "ThemeUsing.h"
#include "Transcript.h"
#include "UiKit.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#ifdef DrawText
#undef DrawText
#endif

#include "ECDI/Core/Logger.h"
// Window.h 只前置声明 PlatformWindow；这里要调它的 StartTimer/SetTitle ⇒ 完整类型。
#include "ECDI/Platform/PlatformWindow.h"
// ★ 2026-10-25（Stage 3 刀③）：App.h 不再传递包含控件头，用到就自己包。
#include "ECDI/Widget/ScrollView.h"

#include <string>
#include <vector>

// 跨 TU 共享符号（定义见 UiCommon.cpp）
using harness::internal::kProtocolMaxSupported;   // RouteLastMessage 判 hello.protocol 上限
using harness::internal::ReasoningTitle;
using harness::internal::UnknownKindText;
using harness::internal::JobStatusLabel;   // v6 后台作业（- UNUSED? 用于 HandleJobMessage 的提示与探针）
using harness::internal::JobHumanBytes;

// 冻结活动会话的 timed 锚点：记下暂停时刻（幂等——已暂停则不动）。
void HarnessApp::PauseActiveTimedClock() {
    if (!m_sess || !m_options.timed) return;
    if (!m_sess->timedPaused) {
        m_sess->timedPaused = true;
        m_sess->timedPausedAt = std::chrono::steady_clock::now();
    }
}

// 恢复某会话的 timed 锚点：把锚点整体后移"被冻结了多久"。
//   ★ 为何需要补偿：elapsedMs = now - anchor。会话被切走期间 anchor 不动而 now 前进，
//     切回来若不补偿，elapsedMs 会凭空多出"离开的那段墙上时间" ⇒ 一次性抽干夹具。
void HarnessApp::ResumeSessionTimedClock(Session& s) {
    if (!m_options.timed) return;
    if (s.timedPaused) {
        const auto pausedFor = std::chrono::steady_clock::now() - s.timedPausedAt;
        s.timedAnchor += pausedFor;
        s.timedPaused = false;
    }
}

void HarnessApp::MarkLiveEof() {
    m_sess->liveEof = true;   // core 退出（stdin EOF 或 bye 收尾）
    for (auto& kv : m_sess->timersById) {
        if (kv.second.status == "pending") {
            kv.second.status = "canceled";
            kv.second.reason = "session_closed";
        }
    }
    for (auto& kv : m_sess->jobsByCall) {
        if (kv.second.status == "running") {
            kv.second.status = "killed";
        }
    }
    FailPendingOperations("core EOF / 断连");
    if (m_sess->journalPromoted) {
        SyncSessionMeta(*m_sess);
        if (m_sess->journal) m_sess->journal->Close();
    }
    RebuildBackgroundCard();
    m_hudDirty = true;
    RefreshHud();
}

void HarnessApp::InstallWakeHandler(Session& session) {
    if (!session.child || !m_application) return;
    // ★ 值捕获 `app`：读线程不该去读 `m_application` 这个由 UI 线程写的裸指针
    //   （没有同步、语义上就是 data race）。这次读发生在**本函数**（UI 线程）、
    //   只读一次，之后这个指针由 lambda 自己持有。
    ECDI::Application* const app = m_application;
    session.child->SetWakeHandler([this, app]() -> bool {
        // ★ 本 lambda 跑在**读线程**上：除了 `PostToUi`，这里不许碰任何 UI 状态。
        try {
            return app->PostToUi([this] { DrainActiveLive(true); });
        } catch (...) {
            // `Application.h:83` 明写：入队分配失败会**抛** `bad_alloc`（框架不吞）。
            // 这里吞掉并返回 false ⇒ `ChildSource` 复位在途标志、下一行再试，
            // 期间 tick 兜底取数 ⇒ 最坏是 33ms 延迟，而不是把读线程炸掉。
            return false;
        }
    });
    if (m_options.asyncProbe) session.child->EnableLineStamps(true);
}

void HarnessApp::InstallWakeHandlers() {
    if (m_options.legacyPoll) return;   // 对照世界：不装唤醒，逐字保留 8ms 拉取
    for (auto& session : m_sessions) InstallWakeHandler(*session);
}

void HarnessApp::DrainActiveLive(bool fromWake) {
    if (!m_sess || !m_sess->child) return;

    // ★ 预算 = **行数与时间谁先到**。行数防「2000 块一次抽干」（那会冻住一整帧），
    //   时间防慢机（同样的行数在低端机上可能要几十 ms，帧预算就没了）。
    //   ★ 没取完的部分由 `RearmWake()` **立刻再投一次**——不能指望"下一行到达"
    //     顺带唤醒：数据可能早就全在队列里了，不会有下一行。
    static constexpr size_t kMaxLinesPerCallback = 256;
    static constexpr uint64_t kBudgetUs = 4000;

    const auto drainStart = std::chrono::steady_clock::now();
    size_t handled = 0;
    // ★ 2026-10-30：记下「循环为什么停」。预算是**双界**（行数/时间），
    //   而哪个界先到取决于单行成本 = 机器速度 ⇒ 判据不能只认其中一个
    //   （`--regress` 的 C3b 曾因此在本机恒红：4000µs 只够 ~250 行）。
    bool stoppedByBudget = false;
    std::string line;
    while (handled < kMaxLinesPerCallback) {
        if (handled > 0 &&
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                      std::chrono::steady_clock::now() - drainStart)
                                      .count()) >= kBudgetUs) {
            stoppedByBudget = true;
            break;
        }
        std::chrono::steady_clock::time_point stamp;
        if (!m_sess->child->NextWithinStamped(line, 0, stamp)) break;
        if (m_options.asyncProbe && stamp.time_since_epoch().count() != 0) {
            // 入队 → 现在。0 计数的 stamp = 该行没有戳（探针没开 / 戳之前入队），
            // **跳过而不是补 now()**——补 now() 会伪造一个"零延迟"读数。
            m_probeState.apLatencyUs.push_back(static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - stamp)
                    .count()));
        }
        ++m_sess->liveLines;
        HandleLiveJournalLine(*m_sess, line, false);
        HandleLine(line);
        ++handled;
    }
    if (handled > 0 && m_sess->journal && m_sess->journal->IsOpen()) {
        m_sess->journal->Flush();
    }

    if (m_options.asyncProbe) {
        if (fromWake) {
            m_probeState.apLinesWake += handled;
            ++m_probeState.apCallbacks;
            if (handled > m_probeState.apMaxLinesPerCallback) m_probeState.apMaxLinesPerCallback = handled;
            // ★ 停止原因只统计**唤醒回调**（与 `apMaxLinesPerCallback` 同口径）：
            //   tick 兜底那条路径不是被测对象（它的存在本身是 C2 的兜底项）。
            if (handled == kMaxLinesPerCallback) {
                ++m_probeState.apCapStops;
            } else if (stoppedByBudget) {
                ++m_probeState.apBudgetStops;
            }
        } else {
            m_probeState.apLinesTick += handled;
        }
    }

    // ★ 复位唤醒标志的口径（2026-11-07 TIMER-STARVATION 修，WorkBuddy 归因）：
    //   · **活动会话**：RearmWake()——清旗标 +「有积压就立刻再投」（预算没抽完
    //     的部分靠它；本会话就是 drain 对象，再投必被消费）。
    //   · **冻结中会话**：只 ClearWakeFlag()、**不重投**——drain 只抽 m_sess，
    //     冻结会话的积压行无人消费；「有积压 ⇒ 再投」在这里成为确定性死循环
    //     （每投一次 drain 的仍是活动会话，积压永远在 ⇒ PostToUi 无限洪泛 ⇒
    //     普通优先级线程消息饿死 WM_TIMER/WM_PAINT：实测一个核烧满、caret/
    //     tooltip/--auto-close 全哑、0 paint）。2026-10-30 那笔「复位所有 live 源」
    //     修的是「冻结会话旗标恒 true」——那个问题由 ClearWakeFlag + 激活路径
    //     的 RearmWake（AppSession.cpp:507）解决，自投半边是错的。
    for (auto& session : m_sessions) {
        if (!session->child) continue;
        if (session.get() == m_sess) {
            session->child->RearmWake();
        } else {
            session->child->ClearWakeFlag();
        }
    }

    if (handled > 0) {
        const auto now = std::chrono::steady_clock::now();
        const bool intervalElapsed =
            (m_lastLiveUiFlush.time_since_epoch().count() == 0) ||
            (std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastLiveUiFlush).count() >= 33);
        if (m_liveStructuralDirty || (!fromWake && (m_liveUiDirty || m_hudDirty)) || intervalElapsed) {
            if (m_liveUiDirty || m_liveStructuralDirty || !m_sess->dirtyTextRows.empty()) {
                FlushLiveUi();
            } else if (m_hudDirty) {
                CacheEvalMetrics();
                RefreshHud();
                RequestRepaint();
            }
        }
    }
    if (m_sess->child && m_sess->child->Eof() && !m_sess->liveEof) {
        if (m_liveUiDirty || m_liveStructuralDirty || !m_sess->dirtyTextRows.empty()) {
            FlushLiveUi();
        }
        MarkLiveEof();
    }
}

void HarnessApp::OnReplayTick() {
    // ★★ Step 1：侧栏列表的**唯一重建点**。
    //   为什么必须在 `if (!m_sess->source) return;` **之前**：回放模式新建的空会话
    //   `source == nullptr`，本函数会在下一行直接 return —— 把重建放在后面就意味着
    //   "新建会话后侧栏永远不刷新"（列表说 1 个、模型已经 2 个）。
    //   为什么放在 tick 里而不是回调里：见 `m_sidebarDirty` 的声明注释（派发栈 UAF）。
    //   ★ timer 回调不在事件派发栈上 ⇒ 此刻 `RemoveChild` 拆树是安全的。
    if (m_sidebarDirty) {
        m_sidebarDirty = false;
        RebuildSessionList();
        RequestRepaint();
    }
    if (m_agentTabBarDirty) {
        m_agentTabBarDirty = false;
        RebuildAgentTabBar();
        RequestRepaint();
    }
    // ★★ Step 4：整树重建的**唯一执行点**（同族的派发栈 UAF 理由见
    //   `m_uiRebuildPending` 的声明注释）。放在 `if (!m_sess->source) return;`
    //   **之前**：空会话（回放模式新建的）也要能换主题。
    //   ★ 顺序上先于侧栏重建之后无所谓——两者不会同时置脏（同一 tick 内至多一个来源），
    //     但若真同时发生，整树重建会把旧列表一起丢掉，故它必须在后。
    if (m_uiRebuildPending) {
        m_uiRebuildPending = false;
        RebuildUi();
        RequestRepaint();
    }
    // ★★ Step 5：历史区在 tick 里重建（行数是扫盘来的，回调里不能扫也不能拆树）。
    if (m_historyDirty) {
        m_historyDirty = false;
        RebuildHistoryList();
        RequestRepaint();
    }
    // ★ P3.6：检查器模型列表重建（同族派发栈纪律；守卫之前 ⇒ 空会话也能刷新）。
    if (m_modelListDirty) {
        m_modelListDirty = false;
        RebuildModelList();
        RebuildSettingsProviderList();
    }
    // ★★ 2026-11-05：设置面板编辑目标切换后的两表重建（tick 里拆树才安全）。
    //   OnClick 只置脏、不在派发栈上 RemoveChild；详见 AppSettings.cpp 的调用点注释。
    //   kReplayTimer 在窗口初始化时无条件启动（App.cpp:688，33ms）⇒ 空会话也会消费，
    //   且本块位于 `if (!m_sess->source) return;` 之前。
    if (m_settingsListDirty) {
        m_settingsListDirty = false;
        RebuildSettingsProviderList();
        RebuildSettingsModelList();
    }
    if (m_orchListDirty) {
        m_orchListDirty = false;
        RefreshOrchControls();
        RebuildSettingsOrchModelList();
    }
    if (m_mcpListDirty) {
        m_mcpListDirty = false;
        RebuildSettingsMcpList();
        RefreshMcpControls();
    }
    if (m_thinkingPopupDirty) {
        m_thinkingPopupDirty = false;
        if (m_thinkingPopupOpen) {
            CloseThinkingPopup();
            SetThinkingPopupOpen(true);
        }
    }
    if (m_changesCardDirty) {
        m_changesCardDirty = false;
        RebuildChangesCard();
        RequestRepaint();
    }
    if (m_previewDiffRebuildDirty) {
        m_previewDiffRebuildDirty = false;
        if (m_previewOpen && m_previewMode == PreviewMode::Diff) {
            RebuildPreviewContent();
            LayoutPreviewOverlay();
            RequestRepaint();
        }
    }
    if (m_previewJobRebuildDirty) {
        m_previewJobRebuildDirty = false;
        if (m_previewOpen && m_previewMode == PreviewMode::JobTranscript && !m_previewJobId.empty()) {
            OpenJobTranscript(m_previewJobId);
        }
    }
    {
        static auto s_lastTimerTick = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (ActiveTimerCount() > 0 && now - s_lastTimerTick >= std::chrono::seconds(1)) {
            s_lastTimerTick = now;
            RebuildBackgroundCard();
        }
    }
    // ★★ Step 5：打开历史会话（延迟到此：派发栈已退，拆树/抽干都安全）。
    if (!m_historyOpenPending.empty()) {
        const std::filesystem::path file = m_historyOpenPending;
        m_historyOpenPending.clear();
        OpenHistorySession(file);   // 内部会置 m_sidebarDirty + RequestRepaint
    }
    // ★★ 2026-11-04（用户裁决 A+C）：思考中 spinner 的**唯一推进点**。
    //   放在源守卫**之前**：它只读行状态（`reasoning && !ended`），与有没有
    //   数据源无关；而放在重建块之后，是因为 `RebuildTranscriptView` 会换掉
    //   整批 `RowRec`（旧 spinner 指针随之作废）⇒ 新行的首帧必须在重建之后判。
    AdvanceThinkingSpinners();
    if (m_focusedAgentPulse > 0 && !m_options.HasAnyProbe()) {
        if (--m_focusedAgentPulse == 0) {
            ClearFocusedAgentHighlight();
        }
    }
    if (!m_sess->source) {
        if (m_options.workspaceProbe && !m_probeState.workspaceProbeDone) RunWorkspaceProbe();
        return;   // 源启动失败（Run 已报错退出路径）/ 0d 空会话：无可拉取
    }
    if (m_options.workspaceProbe && !m_sess->source->IsLive()) {
        RunWorkspaceProbe();  // Probe requires a live core; report unavailable instead of hanging on replay.
        return;
    }
    if (m_sess->source->IsLive()) {
        // ── ★★ REQ-03（2026-10-24）：两条通路，只有一条是本次工作的对象 ──
        //   · `--legacy-poll` = **拉**：逐字保留改动前的形状（每 tick 首行等 8ms）。
        //     它是对照世界，也是回滚开关。没有它，「推更快」这句话就没有对照物。
        //   · 默认 = **推**：读线程已经用 `Application::PostToUi` 投递了唤醒，
        //     数据由 `DrainActiveLive(true)` 在消息循环里取；tick 这边只做
        //     **非阻塞**兜底——投递可能失败（关闭中 / 唤醒失败 / `bad_alloc`），
        //     兜底保证最坏情况退化成「33ms 内取到」，而不是永远不取。
        if (m_options.asyncProbe) ++m_probeState.apTicks;
        if (m_options.legacyPoll) {
            bool gotAny = false;
            const int budgetMs = 8;
            std::string line;
            for (;;) {
                const auto waitStart = std::chrono::steady_clock::now();
                std::chrono::steady_clock::time_point stamp;
                const bool got = m_sess->child->NextWithinStamped(
                    line, gotAny ? 0 : budgetMs, stamp);
                if (got && m_options.asyncProbe && stamp.time_since_epoch().count() != 0) {
                    // ★ 对照世界也用**同一套仪器**：只改唤醒机制这一个自变量，
                    //   不能连"怎么量"都换了——那会让两组读数不可比。
                    m_probeState.apLatencyUs.push_back(static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - stamp)
                            .count()));
                }
                // ★ 只把**带超时**的那次等待计入「阻塞」：`gotAny` 之后的 0ms 调用
                //   根本不等，把它算进来会把代价记成 0（自欺）。
                if (!gotAny && m_options.asyncProbe) {
                    const uint64_t us = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - waitStart)
                            .count());
                    ++m_probeState.apBlockedTicks;
                    m_probeState.apBlockedUs += us;
                    if (us > m_probeState.apMaxBlockedUs) m_probeState.apMaxBlockedUs = us;
                }
                if (!got) break;
                ++m_sess->liveLines;
                if (m_options.asyncProbe) ++m_probeState.apLinesTick;
                HandleLiveJournalLine(*m_sess, line, false);
                HandleLine(line);
                gotAny = true;
            }
            if (gotAny && m_sess->journal && m_sess->journal->IsOpen()) {
                m_sess->journal->Flush();
            }
            if (gotAny) {
                FlushLiveUi();
            }
            if (m_sess->child->Eof() && !m_sess->liveEof) {
                if (m_liveUiDirty || m_liveStructuralDirty || !m_sess->dirtyTextRows.empty()) {
                    FlushLiveUi();
                }
                MarkLiveEof();   // core 退出（stdin EOF 或 bye 收尾）
            }
        } else {
            DrainActiveLive(false);   // 非阻塞兜底（含 EOF 检测）
            if (m_liveUiDirty || m_liveStructuralDirty || (m_sess && !m_sess->dirtyTextRows.empty())) {
                FlushLiveUi();
            }
        }
        if (m_relayoutPulse > 0) {
            --m_relayoutPulse;
            const bool wasPinned = IsPinnedToTail();
            Relayout();
            FollowTailIfPinned(wasPinned);
            RequestRepaint();
        }
        // ★★ 2026-10-27：live 分支也要吃 `m_hudDirty`。
        //   以前只有下面「replay 已 settle」那条分支（`if (m_hudDirty) RefreshHud()`）
        //   消费这个脏位 ⇒ live 空闲（core 不再吐行）时，**纯 UI 驱动**的模型变化没有
        //   任何人刷 HUD：点会话行的「×」删掉一个会话后，侧栏「N 个会话」和头栏
        //   「会话 i/n」一直停在删除前的值（实测 1s 与 7s 两张截图逐字相同，
        //   而 `--out` 摘要里的 `sessionCount` 已经是删后的值），要等 core 下一行才纠正。
        if (m_hudDirty) {
            CacheEvalMetrics();
            RefreshHud();
        }
        if (m_options.workspaceProbe && !m_probeState.workspaceProbeDone) RunWorkspaceProbe();
        // ★★ P3.5 设置探针跨 tick 的另一半：save 之后活动会话已是 live ⇒
        //   tick 走**本分支**（replay settle 分支走不到）——stage 0 在 save 那一 tick
        //   已产出 first-run + save 两相，stage 1+ 只能在这里推进。
        //   ★ 教训同 reasoning-probe 的"第一版只放末尾"：探针的跨 tick 推进点
        //     必须铺满**所有**能让它所在的会话形态，缺一个就是永远停在那一拍。
        if (m_options.settingsProbe && !m_probeState.settingsProbeDone) RunSettingsProbe();
        // ★★ 2026-11-07：sidebar 探针的 live 臂（HUD 脏位门 + TIMER-STARVATION
        //   回归牙）。上面那条脏位消费正是它要门住的对象；且修前「live 拉起第二
        //   会话」本身会让本臂永远跑不完（唤醒洪泛）——推进点必须铺满所有会话形态。
        if (m_options.sidebarProbe && !m_probeState.sidebarProbeDone) RunSidebarProbeLive();
        return;
    }

    bool justSettled = false;
    if (m_sess->replay->Empty() && !m_sess->waitForAnswer) {
        if (m_sess->replaySettled) {
            if (m_relayoutPulse > 0) {   // 折叠/展开动画、settle 后新增行：几何持续跟随
                --m_relayoutPulse;
                const bool wasPinned = IsPinnedToTail();
                Relayout();
                FollowTailIfPinned(wasPinned);
                RequestRepaint();
            }
            if (m_hudDirty) {   // 已拉完：只在有新读数时刷一次 HUD，不再制造重绘
                CacheEvalMetrics();
                RefreshHud();
            }
            // ★★ 2026-10-25（Stage 4）：探针派发表。**顺序即契约**，见下。
            //
            //   为什么改成表：这 19 条形状完全一致
            //   （`if (m_options.x && !m_probeState.xDone) RunX();`），以前是手抄的
            //   19 份样板；加一个探针要改三处（开关 / done 标志 / 调用），漏一处就是
            //   「探针一步没跑」而摘要看起来只是少了几个键。现在只有一行。
            //
            //   ★ 顺序为什么不能乱（都是踩过的）：
            //     · 同步组里多条探针收尾会**同步 `Exit()`**，排在前面的先跑；
            //       反过来说，任何一个同步探针跑到就 Exit，排在它后面的同 tick 就没机会了
            //       ⇒ 这也是为什么这些探针「互斥使用」（同一进程只开一个 `--*-probe`）。
            //     · 跨 tick 组（settings / theme / history）必须排在同步组**之后**：
            //       它们靠后续 tick 推进，若前面有同步探针 Exit，它们永远等不到下一拍。
            //     · 第一版把 reasoning 只放在函数末尾 ⇒ 夹具拉完后本函数已 `return`，
            //       状态机永远停在 step 0（只有 settle 那一 tick 采到 default）。
            struct ProbeStep {
                bool CliOptions::*enabled;   // 哪个 --xxx-probe 开关
                bool ProbeState::*done;      // 对应的「已跑过」标志
                void (HarnessApp::*run)();   // 跑它
            };
            static constexpr ProbeStep kSettleSteps[] = {
                // ── 同步组：跑完即 Exit ──
                {&CliOptions::reasoningProbe, &ProbeState::reasoningProbeDone, &HarnessApp::RunReasoningProbe},
                {&CliOptions::rebuildProbe, &ProbeState::rebuildProbeDone, &HarnessApp::RunRebuildProbe},
                {&CliOptions::sessionProbe, &ProbeState::sessionProbeDone, &HarnessApp::RunSessionProbe},
                {&CliOptions::sidebarProbe, &ProbeState::sidebarProbeDone, &HarnessApp::RunSidebarProbe},
                {&CliOptions::answerProbe, &ProbeState::answerProbeDone, &HarnessApp::RunAnswerProbe},
                {&CliOptions::menuProbe, &ProbeState::menuProbeDone, &HarnessApp::RunMenuProbe},
                // ★ 2026-10-30：浮层拓扑。同步组（跑完即 Exit）——它全部判据都在
                //   一次派发里可观测：`HideOverlay` **立刻**从层里摘除（只有析构延后到
                //   帧末），所以"孩子数对不对"当场就能读，不需要等下一帧。
                {&CliOptions::overlayProbe, &ProbeState::overlayProbeDone, &HarnessApp::RunOverlayProbe},
                {&CliOptions::resizeProbe, &ProbeState::resizeProbeDone, &HarnessApp::RunResizeProbe},
                {&CliOptions::enterProbe, &ProbeState::enterProbeDone, &HarnessApp::RunEnterProbe},
                {&CliOptions::growProbe, &ProbeState::growProbeDone, &HarnessApp::RunGrowProbe},
                {&CliOptions::valignProbe, &ProbeState::valignProbeDone, &HarnessApp::RunValignProbe},
                {&CliOptions::hudProbe, &ProbeState::hudProbeDone, &HarnessApp::RunHudProbe},
                {&CliOptions::jumpProbe, &ProbeState::jumpProbeDone, &HarnessApp::RunJumpProbe},
                {&CliOptions::keyProbe, &ProbeState::keyProbeDone, &HarnessApp::RunKeyProbe},
                {&CliOptions::emptyProbe, &ProbeState::emptyProbeDone, &HarnessApp::RunEmptyProbe},
                {&CliOptions::modelProbe, &ProbeState::modelProbeDone, &HarnessApp::RunModelProbe},
                {&CliOptions::selectProbe, &ProbeState::selectProbeDone, &HarnessApp::RunSelectProbe},
                {&CliOptions::tableProbe, &ProbeState::tableProbeDone, &HarnessApp::RunTableProbe},
                // ★★ 2026-11-08（富内容 B+）：块级全套解析判据。同步组——8 相全在纯函数上，
                //   不依赖窗口/帧，跑完即判。
                {&CliOptions::mdProbe, &ProbeState::mdProbeDone, &HarnessApp::RunMdProbe},
                {&CliOptions::importProbe, &ProbeState::importProbeDone, &HarnessApp::RunImportProbe},
                {&CliOptions::imageProbe, &ProbeState::imageProbeDone, &HarnessApp::RunImageProbe},
                {&CliOptions::copyProbe, &ProbeState::copyProbeDone, &HarnessApp::RunCopyProbe},
                // ★ 协议 v5（2026-11-04）：子代理缩进。同步组——判据全在跑完后的
                //   行几何与生命周期表上，不需要等下一帧。
                {&CliOptions::agentProbe, &ProbeState::agentProbeDone, &HarnessApp::RunAgentProbe},
                // ★ 协议 v5（2026-11-05）：ask 提案卡。同步组——折叠体行在 settle 后
                //   已建完，行数/配色统计是建行期数据，不需要等下一帧。
                {&CliOptions::proposalProbe, &ProbeState::proposalProbeDone, &HarnessApp::RunProposalProbe},
                // ★ 协议 v6（2026-11-05）：后台作业卡片。同步组——卡片挂在工具行上，
                //   标题/正文在 settle 后已是终态，不需要等下一帧。
                {&CliOptions::jobProbe, &ProbeState::jobProbeDone, &HarnessApp::RunJobProbe},
            {&CliOptions::timerProbe, &ProbeState::timerProbeDone, &HarnessApp::RunTimerProbe},
            {&CliOptions::closeGuardProbe, &ProbeState::closeGuardProbeDone, &HarnessApp::RunCloseGuardProbe},
                // ★ 2026-11-06：MCP 产品面可见性。同步组——hello.mcp 在 settle
                //   前已解析完，卡片/副标/失败行都是终态。
                {&CliOptions::mcpProbe, &ProbeState::mcpProbeDone, &HarnessApp::RunMcpProbe},
                {&CliOptions::mcpMgrProbe, &ProbeState::mcpMgrProbeDone, &HarnessApp::RunMcpMgrProbe},
                // ★★ 2026-11-06：回合级折叠。同步组——折叠发生在 `state:idle`，
                //   而回放收尾时夹具末尾就是 idle ⇒ settle 那一刻已是折叠态。
                //   ★ 它必须排在所有"数行"的探针**之后**：本探针会做一次展开↔折叠
                //     往返（两次整表重建），行指针/行表都会换代。
                {&CliOptions::foldProbe, &ProbeState::foldProbeDone, &HarnessApp::RunFoldProbe},
                {&CliOptions::delProvProbe, &ProbeState::delProvProbeDone, &HarnessApp::RunDelProvProbe},
                {&CliOptions::previewProbe, &ProbeState::previewProbeDone, &HarnessApp::RunPreviewProbe},
                {&CliOptions::persistProbe, &ProbeState::persistProbeDone, &HarnessApp::RunPersistProbe},
                // ── 跨 tick 组：靠后续 tick 推进，必须排在同步组之后 ──
                {&CliOptions::settingsProbe, &ProbeState::settingsProbeDone, &HarnessApp::RunSettingsProbe},
                {&CliOptions::themeProbe, &ProbeState::themeProbeDone, &HarnessApp::RunThemeProbe},
                {&CliOptions::historyProbe, &ProbeState::historyProbeDone, &HarnessApp::RunHistoryProbe},
                {&CliOptions::modeProbe, &ProbeState::modeProbeDone, &HarnessApp::RunModeProbe},
                {&CliOptions::permProbe, &ProbeState::permProbeDone, &HarnessApp::RunPermissionProbe},
                {&CliOptions::todoProbe, &ProbeState::todoProbeDone, &HarnessApp::RunTodoProbe},
                {&CliOptions::clarifyProbe, &ProbeState::clarifyProbeDone, &HarnessApp::RunClarifyProbe},
                {&CliOptions::planProbe, &ProbeState::planProbeDone, &HarnessApp::RunPlanProbe},
                {&CliOptions::checkpointProbe, &ProbeState::checkpointProbeDone, &HarnessApp::RunCheckpointProbe},
                {&CliOptions::orchestratorProbe, &ProbeState::orchestratorProbeDone, &HarnessApp::RunOrchestratorProbe},
            };
            for (const ProbeStep& step : kSettleSteps) {
                if (m_options.*step.enabled && !(m_probeState.*step.done)) (this->*step.run)();
            }
            return;
        }
        m_sess->replaySettled = true;
        justSettled = true;
    }
    const bool drained = m_options.timed ? DrainTimed() : DrainInstant();
    const bool hadPulse = (m_relayoutPulse > 0);
    if (hadPulse) --m_relayoutPulse;
    if (drained || justSettled || m_hudDirty || hadPulse ||
        (m_options.scrollSweepStep > 0 && !m_sweepStarted && m_sess->replaySettled) ||
        (m_options.hitProbe && m_sess->replaySettled && !m_probeState.hitProbeDone) ||
        (m_options.reasoningProbe && m_sess->replaySettled && !m_probeState.reasoningProbeDone)) {
        // timed 回放是逐条推进的；instant 回放一次性填满大夹具，保持既有的「停在顶部」基线。
        const bool wasPinned = m_options.timed && IsPinnedToTail();
        FlushDirtyStreamText();
        FlushPendingFolding();
        Relayout();
        FollowTailIfPinned(wasPinned);
        if (m_sess->replaySettled && m_options.scrollSweepStep > 0 && !m_sweepStarted && m_scroll) {
            // --scroll-sweep：等夹具拉完且尾随完成后，从顶部开始逐 tick 扫描到底
            m_sweepStarted = true;
            m_scroll->SetContentOffset(0, 0);
            if (m_window) {
                m_window->GetPlatformWindow().StartTimer(kSweepTimer, 33);
            }
        }
        CacheEvalMetrics();
        RefreshHud();
        // ★★ --hit-probe（REQ-04 边界）：夹具拉完 + `Relayout()` 之后**跑一次**。
        if (m_options.hitProbe && m_sess->replaySettled && !m_probeState.hitProbeDone) {
            m_probeState.hitProbeDone = true;
            RunHitProbe();
        }
        // ★ 思维链折叠行为取证（协议 v2 §7）：跨 tick 状态机（每次只推进一步，
        //   步间等过 200ms 折叠动画）⇒ 不能像 --hit-probe 那样一次跑完。
        if (m_options.reasoningProbe && m_sess->replaySettled && !m_probeState.reasoningProbeDone) {
            RunReasoningProbe();
        }
        RequestRepaint();
    }
}

void HarnessApp::OnAutoClose() {
    if (m_application) m_application->Exit();
}

// --scroll-sweep 步进：每次前进 step px；扫到底即退出（摘要由 Run() 返回后落盘）
void HarnessApp::OnSweepTick() {
    if (!m_scroll || m_sweepDone) return;
    const int maxY = m_scroll->GetMaxOffsetY();
    const int y = m_scroll->GetScrollOffsetY() + m_options.scrollSweepStep;
    if (y >= maxY) {
        m_scroll->SetContentOffset(0, maxY);
        m_sweepDone = true;
    } else {
        m_scroll->SetContentOffset(0, y);
    }
    CacheEvalMetrics();
    RefreshHud();
    RequestRepaint();
    if (m_sweepDone && m_application) {
        m_application->Exit();
    }
}

bool HarnessApp::DrainInstant() {
    if (m_sess->instantDone) return false;
    m_sess->instantDone = true;
    bool anyConsumed = false;
    std::string line;
    // ★ 协议 §9：版本不兼容 ⇒ **停止消费**（"拒绝连接"的实质）。
    while (m_sess->source->Next(line)) {
        anyConsumed = true;
        HandleLine(line);
        if (m_sess->protocolIncompatible) break;
    }
    if (!m_sess->pendingTruncated.empty()) {
        anyConsumed = true;
        AddNoticeRow(m_sess->pendingTruncated, kErrorDark);   // 协议 §1.2：截断必须显式报错
        m_sess->pendingTruncated.clear();
    }
    return anyConsumed;
}

bool HarnessApp::DrainTimed() {
    if (m_sess->waitForAnswer) return false;   // I3：ask 未答前 core 不再发消息
    if (m_sess->protocolIncompatible) return false;   // ★ 协议 §9：版本不兼容 ⇒ 不再消费
    // ★ 0d：会话被切走（冻结）期间不拉取——它不在屏上，"到期"没有意义。
    if (m_sess->timedPaused) return false;
    const double elapsedMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                  m_sess->timedAnchor)
            .count();
    bool anyConsumed = false;
    std::string line;
    while (m_sess->replay->NextDue(elapsedMs, line)) {
        anyConsumed = true;
        HandleLine(line);
        if (m_sess->waitForAnswer) break;   // ask 已显示，停在 waiting（协议 §8.3）
        if (m_sess->protocolIncompatible) break;   // ★ 协议 §9：版本不兼容 ⇒ 停止消费
    }
    if (m_sess->replay->Empty() && !m_sess->pendingTruncated.empty()) {
        anyConsumed = true;
        AddNoticeRow(m_sess->pendingTruncated, kErrorDark);
        m_sess->pendingTruncated.clear();
    }
    return anyConsumed;
}

void HarnessApp::FlushDirtyStreamText() {
    if (!m_sess || m_sess->dirtyTextRows.empty()) return;
    for (size_t idx : m_sess->dirtyTextRows) {
        if (idx >= m_sess->rows.size()) continue;
        RowRec& r = m_sess->rows[idx];
        if (!r.textSyncPending) continue;
        const Block* block = m_sess->transcript.FindBlock(r.blockId);
        if (!block) {
            r.textSyncPending = false;
            continue;
        }
        if ((r.tool || r.reasoning) && !r.expanded && !r.ended) {
            // Keep textSyncPending = true while collapsed; block_end or ToggleRow will sync.
            continue;
        }
        if (!r.label) {
            r.textSyncPending = false;
            continue;
        }
        if (block->unknownKind) {
            const std::string txt = UnknownKindText(*block);
            if (r.label->GetText() != txt) {
                r.label->SetText(txt);
                r.layoutDirty = true;
            }
        } else if (r.isAssistant && !r.hasMarkdown && !r.ended) {
            SyncStreamingAssistantText(r, block->text);
        } else {
            if (r.label->GetText() != block->text) {
                r.label->SetText(block->text);
                r.layoutDirty = true;
            }
        }
        r.textSyncPending = false;
    }
    m_sess->dirtyTextRows.clear();
}

void HarnessApp::FlushLiveUi() {
    if (!m_liveUiDirty && !m_liveStructuralDirty &&
        (!m_sess || m_sess->dirtyTextRows.empty())) {
        return;
    }
    m_liveUiDirty = false;
    m_liveStructuralDirty = false;
    m_lastLiveUiFlush = std::chrono::steady_clock::now();
    // ★★ 2026-11-22：必须在 Relayout() 改变 SetContentExtent 之前采样贴底态——
    //   否则单次新增 >60px 的展开 ask 提案卡或大块输出会把 maxY 瞬间拉大，
    //   导致 Relayout 后的 FollowTailIfPinned 拿旧 offset 判新 maxY 误判为“未贴底”。
    const bool wasPinned = IsPinnedToTail();
    FlushDirtyStreamText();
    FlushPendingFolding();
    Relayout();
    FollowTailIfPinned(wasPinned);
    CacheEvalMetrics();
    RefreshHud();
    RequestRepaint();
}

void HarnessApp::FlushPendingFolding() {
    if (!m_foldDirty || !m_sess) return;
    m_foldDirty = false;
    std::vector<size_t> slotsBefore;
    for (size_t k = 0; k < m_sess->timeline.size(); ++k) {
        if (m_sess->timeline[k].kind == TimelineEntry::Kind::Fold ||
            m_sess->timeline[k].kind == TimelineEntry::Kind::StepFold) {
            slotsBefore.push_back(k);
        }
    }
    SyncRowViewState();
    if (!RetagTurns()) return;
    std::vector<size_t> slotsAfter;
    for (size_t k = 0; k < m_sess->timeline.size(); ++k) {
        if (m_sess->timeline[k].kind == TimelineEntry::Kind::Fold ||
            m_sess->timeline[k].kind == TimelineEntry::Kind::StepFold) {
            slotsAfter.push_back(k);
        }
    }
    if (slotsBefore != slotsAfter) {
        RebuildTranscriptView(nullptr, false);
    } else {
        ApplyFoldVisibility();
        for (RowRec& r : m_sess->rows) {
            if ((r.foldBar || r.stepFoldBar) && r.headerBtn && r.timelineIdx < m_sess->timeline.size()) {
                const TimelineEntry& te = m_sess->timeline[r.timelineIdx];
                r.headerBtn->SetText(te.foldSummary);
                if (r.stepFoldBar) {
                    r.stepRunning = te.stepRunning;
                    r.headerBtn->SetTextColor(
                        te.stepRunning
                            ? harness::internal::Pick(m_options.probeContrast, kDarkAccent,
                                                      harness::internal::kProbeInk)
                            : harness::internal::Pick(m_options.probeContrast, kDarkMuted,
                                                      harness::internal::kProbeInk));
                }
            }
        }
    }
}

void HarnessApp::HandleLine(const std::string& line) {
    std::string notice;
    const bool ok = m_sess->transcript.OnLine(line, notice);
    if (m_sess->transcript.LastSeq() > m_sess->meta.lastSeq) {
        m_sess->meta.lastSeq = m_sess->transcript.LastSeq();
    }
    if (!notice.empty()) AddNoticeRow(notice, kErrorDark);   // I4 / I5 等显式提示
    if (ok) RouteLastMessage();
}

void HarnessApp::RouteLastMessage() {
    const json::Value& msg = m_sess->transcript.LastMessage();
    const std::string t = msg.GetString("t");

    if (t == "block_start") {
        if (const Block* block = m_sess->transcript.FindBlock(msg.GetString("id"))) {
            if (block->kind == "user" && !block->clientId.empty()) {
                const std::string clientId = block->clientId;
                for (auto it = m_pendingPromptViews.begin(); it != m_pendingPromptViews.end(); ++it) {
                    if (it->clientId == clientId) {
                        if (m_content && it->row.panel) {
                            HideTooltipIfInSubtree(it->row.panel);
                            m_content->RemoveChild(it->row.panel);
                        }
                        m_pendingPromptViews.erase(it);
                        break;
                    }
                }
                auto& pending = m_sess->pendingPrompts;
                pending.erase(std::remove_if(pending.begin(), pending.end(),
                    [&](const PendingPrompt& p) { return p.clientId == clientId; }), pending.end());
            }
            CreateBlockRow(*block);
            m_foldDirty = true;
            m_liveStructuralDirty = true;
            m_liveUiDirty = true;
        }
        return;
    }
    if (t == "delta") {
        const std::string id = msg.GetString("id");
        const auto it = m_sess->blockRows.find(id);
        if (it == m_sess->blockRows.end() || it->second >= m_sess->rows.size()) {
            return;
        }
        const size_t rowIdx = it->second;
        RowRec& row = m_sess->rows[rowIdx];
        if (!row.label) {
            return;
        }
        if ((row.tool || row.reasoning) && !row.expanded) {
            row.textSyncPending = true;
            return;
        }
        if (!row.textSyncPending) {
            row.textSyncPending = true;
            m_sess->dirtyTextRows.push_back(rowIdx);
        }
        m_liveUiDirty = true;
        return;
    }
    if (t == "block_end") {
        const std::string id = msg.GetString("id");
        const Block* block = m_sess->transcript.FindBlock(id);
        RowRec* const row = FindBlockRow(id);      // 索引句柄，见 delta 分支的说明
        if (!row) {
            return;
        }
        row->ended = true;
        row->layoutDirty = true;
        m_foldDirty = true;
        m_liveStructuralDirty = true;
        m_liveUiDirty = true;

        // ★★ 富内容 B+（2026-11-08）：流式结束升级判据从「含 Table」推广为
        //   「含任何块级构造」。与重建期 `AppTranscript.cpp` 的入口开关**同源**
        //   ——两处都调 `HasMarkdownBlocks`，避免二期那种「两个地方各写一份找 Table」
        //   的形态，加一种块级时漏改一处就静默不渲染。
        if (block && block->kind == "assistant" && !row->hasMarkdown) {
            auto segs = ParseMarkdownSegments(block->text);
            if (HasMarkdownBlocks(segs)) {
                UpgradeAssistantRowToMarkdown(*row, *block, segs);
            } else if (!row->streamChunks.empty()) {
                CollapseStreamingChunksToSingleLabel(*row, *block);
            } else if (row->label) {
                ApplyInlineText(*row->label, block->text);
            }
            row->textSyncPending = false;
        } else if (block && (row->tool || row->reasoning) && row->textSyncPending && row->label) {
            row->label->SetText(block->unknownKind ? UnknownKindText(*block) : block->text);
            row->syncedTextLen = block->text.size();
            row->textSyncPending = false;
        } else {
            row->textSyncPending = false;
        }

        if (!row->headerBtn) {
            return;
        }
        // ★ 协议 v2 §7：思维链块结束时标题改为「**已完成**」（用户裁决）。
        //   ★ **箭头不变**——箭头只由展开态决定，与是否结束无关。
        //     （我一度连箭头一起换成 `▶`，被截图证明违背用户明确给出的规格，已撤回。）
        //   ★ token 副标也在此刻出现（`tokens` 是 `block_end` 才有的字段）。
        //   ★ 展开态也要更新文案：用户看到的是「已完成」+ `︿`。
        //     （2026-10-18 订正：此处原文写 `▲`，但思维链标题的箭头单一真相源是
        //      `ReasoningTitle()`，用的正是用户指定的钝角 `﹀`/`︿`，不是 `▲`。）
        if (row->reasoning && block) {
            row->ended = true;
            if (row->headerBtn) {
                row->headerBtn->SetText(
                    ReasoningTitle(*block, row->expanded));
            }
            RequestRepaint();
            return;
        }
        // ★ REQ-02（2026-10-13）：`tool_call` 的 `summary` 此前被吞——原条件只认
        //   `tool_result`，而假 core 在 **`tool_call` 的 `block_end`** 里就发了
        //   `summary:"已发起"`（协议 §3.5 允许），于是那条摘要无处落地。
        //   修正为两类都更新标题：`tool_call` 用自身 name，`tool_result` 用 forId 引用的工具名。
        const bool isResult = (block && block->kind == "tool_result");
        const bool isCall = (block && block->kind == "tool_call");
        if (isResult) {
            // hi-fi：结果行标题 = 工具名（来自 forId 引用的 call 块）+ ok/失败摘要
            // ★ 2026-10-18：`▸`(U+25B8) 在两个主题的 face 里**没有字形**
            //   （`.scratch/symcand.py` 两轮实测：GDI 靠字体链接偷画、GL 直接空白）
            //   ⇒ 换成 `›`(U+203A)，同为右向尖括号，两主题都真有。
            std::string title = "› ";
            if (const Block* call = m_sess->transcript.FindBlock(block->forId)) {
                title += call->name.empty() ? "tool" : call->name;
            } else {
                title += "tool";
            }
            if (!block->summary.empty()) {
                title += " · ";
                title += block->summary;
            } else if (!block->ok) {
                title += " · 失败";
            }
            row->headerBtn->SetText(title);
            if (!block->ok) {
                row->headerBtn->SetTextColor(kErrorDark);
                if (row->spinner) row->spinner->SetLeadingColor(kErrorDark);
            }
        } else if (isCall) {
            // 工具调用：标题 = 工具名（+ 可选摘要）——此前 summary 在此被丢弃
            // ★ 2026-10-18：`▸` → `›`（字形可用性实测，见上方 isResult 分支注释）
            //
            // ★★ 2026-12-05（待办清单）：`todo_write` 的标题是**进度**，不是
            //   工具名 + summary。这一支曾把 `BuildTodoRow` 刚建好的「› 待办 1/3」
            //   覆盖成「› todo_write · 已执行」——`block_end` 与 `block_start`
            //   在同一 tick 到达，所以首建永远留不下标题。
            std::string title;
            if (block->name == "todo_write") {
                title = TodoHeaderText(*block);
                ApplyTodoVisibility();
                RefreshDockedTodoBar();
            } else {
                title = "› " + (block->name.empty() ? "tool_call" : block->name);
                if (block->autoAllowed) {
                    title += " · 自动";
                }
                if (!block->summary.empty()) {
                    title += " · ";
                    title += block->summary;
                } else if (!block->ok) {
                    title += " · 失败";
                }
            }
            row->headerBtn->SetText(title);
            if (!block->ok) {
                row->headerBtn->SetTextColor(kErrorDark);
                if (row->spinner) row->spinner->SetLeadingColor(kErrorDark);
            }
        }
        // ★★ 协议 v6（2026-11-05）：工具卡标题刚被 block_end 重算过，后台状态
        //   会被这一刀抹掉 ⇒ 立刻按 jobsByCall 重新贴回去（同一函数，重建亦同）。
        //   ★ 不用 isCall/isResult 分支判断：ApplyJobToRow 只认 call 块 id，
        //     结果行天然 no-op，少一个位置判断就少一处漂移点。
        if (block) ApplyJobToRow(*row, block->id);
        if (isCall && (block->name == "edit_file" || block->name == "write_file")) {
            RebuildChangesCard();
        }
        return;
    }
    if (t == "ask") {
        CreateAskRow(msg);
        m_foldDirty = true;
        m_liveStructuralDirty = true;
        m_liveUiDirty = true;
        return;
    }
    if (t == "checkpoint") {
        HandleCheckpointMessage(msg);
        return;
    }
    if (t == "orchestrator") {
        const std::string phase = msg.GetString("phase");
        if (phase != "plan" && phase != "execute") {
            AddNoticeRow("[orchestrator] 非法阶段: " + phase, kErrorDark);
            return;
        }
        m_sess->orchestratorEnabled = true;
        m_sess->orchestratorPhase = phase;
        const std::string prov = msg.GetString("provider");
        const std::string mod = msg.GetString("model");
        if (!prov.empty()) m_sess->providerId = prov;
        if (!mod.empty()) m_sess->modelName = mod;
        if (const json::Value* c = msg.Find("context"); c && c->IsNumber()) {
            m_sess->ctxCapacity = static_cast<int>(c->number);
            m_sess->contextLimit = static_cast<long long>(c->number);
        }
        if (const json::Value* hc = msg.Find("handoffCount"); hc && hc->IsNumber()) {
            m_sess->orchHandoffCount = static_cast<int>(hc->number);
        }
        const std::string ts = msg.GetString("thinkingStyle");
        const std::string te = msg.GetString("thinkingEffort");
        m_sess->hasActiveThinkingFromCore = true;
        m_sess->activeThinkingStyle = ts;
        m_sess->activeThinkingEffort = te;
        if (phase == "execute") {
            m_sess->orchExecutorThinkingStyle = ts;
            m_sess->orchExecutorThinkingEffort = te;
        } else {
            m_sess->orchPlannerThinkingStyle = ts;
            m_sess->orchPlannerThinkingEffort = te;
        }
        UpdateThinkingChip();
        if (m_thinkingPopupOpen && m_thinkingPopupRole.empty()) {
            m_thinkingPopupDirty = true;
        }
        const std::string reason = msg.GetString("reason");
        std::string notice = (phase == "execute")
            ? "[编排器] 规划 → 实施（" + m_sess->modelName + "）"
            : "[编排器] 实施 → 规划复核（" + m_sess->modelName + "）";
        if (!reason.empty()) {
            notice += "：" + reason;
        }
        AddNoticeRow(notice, kDarkMuted);
        m_liveStructuralDirty = true;
        m_liveUiDirty = true;
        return;
    }
    if (t == "error") {
        const std::string clientId = msg.GetString("client_id");
        const std::string message = msg.GetString("message", "core error");
        const json::Value* fatalField = msg.Find("fatal");
        // ★ 协议 §3.8：`fatal` 缺省 = **false**。缺字段不是「致命」——§9 的宽容原则
        //   （「宽容比拒连更安全」）同样适用于这里：一个漏写字段的 core 不该被判死，
        //   真致命的 core 会自己退出，EOF 仍会兜住。
        const bool fatal = fatalField && fatalField->IsBool() && fatalField->boolean;
        const auto pending = std::find_if(m_sess->pendingPrompts.begin(),
            m_sess->pendingPrompts.end(), [&](const PendingPrompt& p) {
                return p.clientId == clientId && p.status == "sending";
            });
        const bool correlated = !clientId.empty() && pending != m_sess->pendingPrompts.end();
        if (correlated) FailPrompt(clientId, message);
        if (fatal) {
            FailPendingOperations(message);
            AddNoticeRow("[fatal error] " + message, kErrorDark);
        } else if (!correlated) {
            AddNoticeRow("[error] " + message, kErrorDark);
        }
        m_liveStructuralDirty = true;
        m_liveUiDirty = true;
        return;
    }
    if (t == "hello") {
        m_sess->coreInstanceId = msg.GetString("session");
        if (m_sess->sessionId.empty() && SessionStore::IsValidSessionId(m_sess->coreInstanceId)) {
            m_sess->sessionId = m_sess->coreInstanceId;
        }
        m_sess->coreVer = msg.GetString("core");
        const json::Value* protocol = msg.Find("protocol");
        m_sess->protocolVer = protocol && protocol->IsNumber()
            ? static_cast<int>(protocol->number) : 0;
        const json::Value* caps = msg.Find("caps");
        bool capsValid = caps && caps->IsArray();
        bool hasWorkspace = false;
        std::string joined;
        if (capsValid) {
            for (const auto& cap : caps->array) {
                if (!cap.IsString()) {
                    capsValid = false;
                    break;
                }
                if (!joined.empty()) joined += ", ";
                joined += cap.text;
                if (cap.text == "workspace") hasWorkspace = true;
            }
        }
        bool hasModelCap = false;
        bool hasAgentsCap = false;
        bool hasPermissionCap = false;   // ★ v7
        bool hasCheckpointsCap = false;  // ★ v7 增补
        bool hasTimersCap = false;       // ★ v7 增补
        bool hasOrchestratorCap = false; // ★ v7 增补（双模型编排器）
        if (capsValid) {
            for (const auto& cap : caps->array) {
                if (cap.text == "model") hasModelCap = true;
                if (cap.text == "agents") hasAgentsCap = true;
                if (cap.text == "permission") hasPermissionCap = true;
                if (cap.text == "checkpoints") hasCheckpointsCap = true;
                if (cap.text == "timers") hasTimersCap = true;
                if (cap.text == "orchestrator") hasOrchestratorCap = true;
            }
        }
        m_sess->capsStr = capsValid ? joined : std::string();
        m_sess->workspaceCap = capsValid && hasWorkspace;
        m_sess->hasModelCap = capsValid && hasModelCap;
        m_sess->hasAgentsCap = capsValid && hasAgentsCap;   // ★ v5：§3.1 的代理卡门控
        m_sess->hasCheckpointsCap = capsValid && hasCheckpointsCap;
        m_sess->hasTimersCap = capsValid && hasTimersCap;
        m_sess->hasOrchestratorCap = capsValid && hasOrchestratorCap;
        m_sess->checkpoints.clear();
        m_sess->pendingRollbackId.clear();
        m_sess->pendingRollbackTurn = 0;
        m_sess->orchestratorEnabled = false;
        m_sess->orchestratorPhase.clear();
        m_sess->orchestratorApproval.clear();
        m_sess->orchPlannerProvider.clear();
        m_sess->orchPlannerModel.clear();
        m_sess->orchExecutorProvider.clear();
        m_sess->orchExecutorModel.clear();
        m_sess->orchPlannerThinkingStyle.clear();
        m_sess->orchPlannerThinkingEffort.clear();
        m_sess->orchExecutorThinkingStyle.clear();
        m_sess->orchExecutorThinkingEffort.clear();
        m_sess->hasActiveThinkingFromCore = false;
        m_sess->activeThinkingStyle.clear();
        m_sess->activeThinkingEffort.clear();
        m_sess->orchHandoffCount = 0;
        if (const json::Value* orch = msg.Find("orchestrator"); orch && orch->IsObject()) {
            m_sess->orchestratorEnabled = orch->GetBool("enabled", false);
            m_sess->orchestratorPhase = orch->GetString("phase");
            m_sess->orchestratorApproval = orch->GetString("approval");
            if (const json::Value* pl = orch->Find("planner"); pl && pl->IsObject()) {
                m_sess->orchPlannerProvider = pl->GetString("provider");
                m_sess->orchPlannerModel = pl->GetString("model");
                m_sess->orchPlannerThinkingStyle = pl->GetString("thinkingStyle");
                m_sess->orchPlannerThinkingEffort = pl->GetString("thinkingEffort");
            }
            if (const json::Value* ex = orch->Find("executor"); ex && ex->IsObject()) {
                m_sess->orchExecutorProvider = ex->GetString("provider");
                m_sess->orchExecutorModel = ex->GetString("model");
                m_sess->orchExecutorThinkingStyle = ex->GetString("thinkingStyle");
                m_sess->orchExecutorThinkingEffort = ex->GetString("thinkingEffort");
            }
            if (m_sess->orchestratorEnabled) {
                m_sess->hasActiveThinkingFromCore = true;
                if (m_sess->orchestratorPhase == "execute") {
                    m_sess->activeThinkingStyle = m_sess->orchExecutorThinkingStyle;
                    m_sess->activeThinkingEffort = m_sess->orchExecutorThinkingEffort;
                } else {
                    m_sess->activeThinkingStyle = m_sess->orchPlannerThinkingStyle;
                    m_sess->activeThinkingEffort = m_sess->orchPlannerThinkingEffort;
                }
            }
        }
        // ★★ v7（2026-12-05，协议 §3.1 / §3.15）：**cap 门控**的权限模式。
        //   ① 没声明 `permission` ⇒ 控件不显示、不发 `mode`（对它是未知消息，I5）；
        //   ② 声明了但字段缺失/非法 ⇒ 按 ask 处理（不猜更宽松的档）。
        m_sess->hasPermissionCap = capsValid && hasPermissionCap;
        m_sess->permissionMode = "ask";
        if (m_sess->hasPermissionCap) {
            const std::string pm = msg.GetString("permission");
            if (IsValidPermissionMode(pm)) m_sess->permissionMode = pm;
        }
        SyncPermissionControl();
        // spawn 时 GUI 已知道初始提供商（--provider-id 与配置一致）
        if (m_sess->orchestratorEnabled && !m_sess->orchPlannerProvider.empty()) {
            if (m_sess->providerId.empty()) m_sess->providerId = m_sess->orchPlannerProvider;
            if (m_sess->modelName.empty()) m_sess->modelName = m_sess->orchPlannerModel;
        }
        if (m_sess->providerId.empty()) {
            if (const auto* def = m_appConfig.DefaultProvider()) {
                m_sess->providerId = def->id;
            }
        }
        UpdateThinkingChip();
        if (m_sess->protocolVer > kProtocolMaxSupported) {
            // ★★ 协议 §9：只有 core 声明的主版本**高于**本 GUI 上限才拒连（不做降级猜测）。
            //   缺字段按 v1 宽容；**低于**上限从来不是拒绝理由（§9 无此条）。
            char buf[192];
            std::snprintf(buf, sizeof(buf),
                          "[协议不兼容] core 声明 protocol %d，本 GUI 支持到 %d"
                          " —— 按 §9 拒绝连接（不做降级猜测）",
                          m_sess->protocolVer, kProtocolMaxSupported);
            AddNoticeRow(buf, kErrorDark);
            m_sess->protocolIncompatible = true;
            m_sess->disconnected = true;
            m_hudDirty = true;
            if (m_application) m_application->Exit();   // 不进入渲染路径
            return;
        }
        // ★★ 协议 v3 §3.1：caps 缺 `workspace` **不是**拒连条件，而是「GUI 不得显示
        //   工作区选择器」⇒ 隐藏整段工作区交互，但**连接与发送照常**。
        //   ★ 2026-10-20 修正：旧实现把 `!workspaceCap` 也写进上面的拒连条件，
        //     而两份 hostile 夹具的 hello 恰好是 `protocol:3` + caps 无 workspace
        //     ⇒ 它们一行都没被解析（blocks=0/violations=0），I1/I4/I5 的负对照
        //     全部空转。规范从没有「必须声明 workspace 才能连接」这一条。
        if (!m_sess->workspaceCap) {
            m_sess->workspaceStatus = "core 未声明 workspace 能力";
        }
        if (const json::Value* ctx = msg.Find("context");
            ctx && ctx->IsNumber() && ctx->number > 0) {
            m_sess->contextLimit = static_cast<long long>(ctx->number);
            // ★★ P4 H 修复（P3.6 bug #2）：ctxCapacity 的 v4 逐轮分母在此**填充后**
            //   迁移——原实现把迁移放在填充之前（迁进去的恒 0），hello.context
            //   与 usage.context 的覆盖形同虚设（百分比/环一直拿不到分母）。
            if (m_sess->ctxCapacity == 0) {
                m_sess->ctxCapacity = static_cast<int>(ctx->number);
            }
        }
        // ★★ L3（2026-10-28 / 2026-12-14）：记忆文件列表反序列化（唯一权威来源自 core）
        m_sess->memories.clear();
        if (const json::Value* mems = msg.Find("memories"); mems && mems->IsArray()) {
            ApplyMemoryItems(*mems);
        }
        RebuildMemoryList();
        // ★★ 2026-11-06：MCP 启动期状态（协议 §3.1 可选 `mcp`）。
        //   ★ 只有字段在场才置 has=true；缺字段 ≠ 0 个服务（那是"没配/未启用"，
        //     副标与卡片都不该出现）。旧 core 不认这个字段是本仓要支持的形态。
        //   ★ 2026-11-07：解析体抽为 ApplyMcpStatusObject——t:"mcp"（§3.14）的
        //     字段集与这里完全一致，两处各写一份迟早写岔。
        m_sess->mcp = McpStatus{};
        if (const json::Value* m = msg.Find("mcp"); m && m->IsObject()) {
            ApplyMcpStatusObject(*m);
        }
        // ★ 无论字段在不在都重建一次：字段缺席时要能把上一份 hello 的卡片收掉
        //   （同一 Session 重新握手/切 core 时不留陈旧状态）。
        RebuildMcpCard();
        RebuildAgentList();
        RebuildAgentTabBar();
        m_hudDirty = true;
        if (m_devMode) {
            AddNoticeRow("core " + msg.GetString("core") + " · session " +
                             msg.GetString("session") + " · protocol " +
                             std::to_string(m_sess->protocolVer), kDarkMuted);
        }
        // The v3 core starts in idle and does not emit a redundant initial state line.
        m_sess->coreState = "idle";
        m_sess->waitForAnswer = false;
        MaybeStartWorkspaceSync();
        SendPendingModelSwitchIfIdle();
        SendPendingModeSwitchIfIdle();   // ★ v7：排队的权限模式切换在 idle 兑现
        SendPendingMcpReloadIfIdle();
        return;
    }
    if (t == "state") {
        m_sess->coreState = msg.GetString("value");
        m_hudDirty = true;
        if (m_sess->hasAgentsCap && !m_sess->transcript.Agents().empty()) {
            RefreshAgentTabStyles();
        }
        if (m_sess->coreState == "idle") {
            if (m_sess->journalPromoted) {
                SyncSessionMeta(*m_sess);
            }
            MaybeStartWorkspaceSync();
            SendPendingModelSwitchIfIdle();   // ★ P3.6：排队的模型切换在 idle 兑现
            SendPendingModeSwitchIfIdle();    // ★ v7：排队的权限模式切换同理
            SendPendingMcpReloadIfIdle();
            // ★★ 2026-11-06（回合级折叠）：**回答结束**就是这里——core 报 idle，
            //   这一回合的结论已经落地。此刻把过程行收成一条摘要。
            //   ★ 为什么挂 `state:idle` 而不是 `block_end`：一个回合有多个 block，
            //     `block_end` 逐个到；中途每个 `block_end` 都不是"回答完了"，提前折
            //     会把还在跑的那一半藏起来（也把"已完成/耗时"变成假读数）。
            //   ★ 为什么先 `RetagTurns` 再重建：模型重算完，行树必须跟着换
            //     （`Kind::Fold` 所在的那一行是另一棵树，不能就地改）。
            //   ★ 只在**回合边界**才重建：idle 会被多次上报（每轮结束都报），
            //     `RetagTurns` 幂等但重建不免费；用它的返回值当闸门。
            SyncRowViewState();   // 视图→模型：重建会清空 rows
            m_foldDirty = false;
            if (RetagTurns()) {
                RebuildTranscriptView(nullptr, false);
                FollowTailIfPinned();
                RequestRepaint();
            }
            RefreshDockedTodoBar();
        }
        MaybeSendAutoPrompt();
        return;
    }
    if (t == "workspace") {
        const std::string requestId = msg.GetString("request_id");
        const json::Value* requestField = msg.Find("request_id");
        if (!requestField || !requestField->IsString() || requestId.empty()) {
            if (!m_sess->pendingWorkspaceId.empty()) {
                const bool initialSync = m_sess->pendingWorkspaceInitialSync;
                m_sess->pendingWorkspaceId.clear();
                m_sess->pendingWorkspaceInitialSync = false;
                m_sess->workspaceStatus = "工作区确认无效：缺少 request_id";
                if (initialSync && !m_sess->workspaceSyncComplete) {
                    m_sess->workspaceStatus = "初始工作区未确认：" + m_sess->workspaceStatus;
                }
                RefreshHud();
            }
            AddNoticeRow("[workspace ack 缺少 request_id]", kErrorDark);
            return;
        }
        const bool isJournalReplay = (m_sess->originKind == "journal");
        if (!isJournalReplay &&
            (m_sess->pendingWorkspaceId.empty() || requestId != m_sess->pendingWorkspaceId)) {
            AddNoticeRow("[workspace ack 不匹配] " + requestId, kErrorDark);
            return;
        }
        if (requestId.size() > 1 && requestId[0] == 'w') {
            size_t wid = 0;
            bool wok = true;
            for (size_t i = 1; i < requestId.size(); ++i) {
                if (requestId[i] < '0' || requestId[i] > '9') { wok = false; break; }
                wid = wid * 10 + static_cast<size_t>(requestId[i] - '0');
            }
            if (wok && wid >= m_sess->nextWorkspaceRequestId) {
                m_sess->nextWorkspaceRequestId = wid + 1;
            }
        }
        const bool initialSync = m_sess->pendingWorkspaceInitialSync;
        m_sess->pendingWorkspaceId.clear();
        m_sess->pendingWorkspaceInitialSync = false;
        const json::Value* ok = msg.Find("ok");
        if (!ok || !ok->IsBool()) {
            m_sess->workspaceStatus = "工作区确认无效：ok 必须是 boolean";
        } else if (ok->boolean) {
            const json::Value* path = msg.Find("path");
            if (!path || !path->IsString() || path->text.empty()) {
                m_sess->workspaceStatus = "工作区确认无效：缺少实际路径";
            } else {
                const std::string prevWs = m_sess->workspacePath;
                m_sess->workspacePath = path->text;
                if (!prevWs.empty() && prevWs != path->text) {
                    m_sess->checkpoints.clear();
                    m_sess->pendingRollbackId.clear();
                    m_sess->pendingRollbackTurn = 0;
                    m_pendingRollbackConfirmTurn = 0;
                    m_pendingForceRollbackTurn = 0;
                    m_changesCardDirty = true;
                    if (m_previewOpen && m_previewMode == PreviewMode::Diff) {
                        m_previewDiffTurn = 0;
                        m_previewDiffPath.clear();
                        m_previewDiffRebuildDirty = true;
                    }
                }
                m_sess->workspaceSyncComplete = true;
                m_sess->workspaceStatus = "已由 core 确认";
                if (!m_sess->temporary && !m_sess->journalPromoted && !m_sess->firstPromptText.empty()) {
                    PromoteSessionJournal(*m_sess, m_sess->firstPromptText);
                }
                // ★★ 2026-10-20：确认成功 = 「这个会话现在属于这条路径那个工作区」。
                //   ★ 注册只发生在这里（不在请求时）：工作区的路径定义是 **core 回显的
                //     规范化结果**，不是 GUI 自己发出去的那个字符串。在请求时注册就会
                //     把一个未经确认的路径写进注册表，而“注册表里的路径”正是侧栏
                //     告诉用户「这个会话在哪」的唯一依据——那等于自己给自己发证据。
                //   ★ `AcquireWorkspace` 按路径去重：两个会话被确认到同一目录时共享
                //     同一个工作区实体（侧栏不会出现两个同路径的标题行）。
                //   ★ 归属变了 ⇒ 侧栏的**分组结构**也变了，必须重画（不是只刷 HUD 的
                //     两行文字）。`m_sidebarDirty` 只在 tick 顶部被消费（OnReplayTick），
                //     而本分支正好就在 tick 里（HandleLine ← OnReplayTick），不在派发栈上，
                //     置脏是安全的。
                //     漏了这一行的实测症状：新会话的 ack 到达后侧栏**从不重建**，
                //     于是一个已经确认到路径的会话永远挂在“未归属工作区”下面，
                //     而顶部的工作区块却正确地显示着同一个路径——自相矛盾的界面。
                const bool wasKnown = (WorkspaceByPath(path->text) != nullptr);
                AssignSessionWorkspace(*m_sess, AcquireWorkspace(path->text));
                if (!isJournalReplay && !wasKnown && !m_options.HasAnyProbe()) {
                    m_appConfig.AddKnownWorkspace(path->text);
                    std::string cfgErr;
                    m_appConfig.Save(cfgErr);
                    RestoreWorkspaceJournalSessions(path->text);
                }
                m_sidebarDirty = true;
            }
        } else {
            m_sess->workspaceStatus = "切换失败：" + msg.GetString("message", "core 拒绝请求");
        }
        if (initialSync && !m_sess->workspaceSyncComplete) {
            // Initial sync failure leaves the GUI gated until an explicit folder request succeeds.
            m_sess->workspaceStatus = "初始工作区未确认：" + m_sess->workspaceStatus;
        }
        m_hudDirty = true;
        RefreshHud();
        MaybeSendAutoPrompt();
        return;
    }
    if (t == "usage") {
        m_sess->usageTurn = static_cast<int>(msg.GetNumber("turn"));
        m_sess->usageIn = static_cast<long long>(msg.GetNumber("input"));
        m_sess->usageOut = static_cast<long long>(msg.GetNumber("output"));
        // ★ v4 §3.7：可选 context = 当下分母（按轮覆盖 hello.context）。
        if (const json::Value* c = msg.Find("context");
            c && c->IsNumber() && c->number > 0) {
            m_sess->ctxCapacity = static_cast<int>(c->number);
            m_sess->contextLimit = static_cast<long long>(c->number);
        }
        m_hudDirty = true;
        return;
    }
    if (t == "model") {
        // ★ v4 §3.11：model 确认（I10 同族：id 匹配 + ok 布尔 + ok:false 带 message）
        const std::string ackId = msg.GetString("id");
        const bool isJournalReplay = (m_sess->originKind == "journal");
        if (!isJournalReplay &&
            (m_sess->pendingModelId.empty() || ackId != m_sess->pendingModelId)) {
            AddNoticeRow("[model ack 不匹配] " + ackId, kErrorDark);
            return;
        }
        m_sess->pendingModelId.clear();
        const json::Value* ok = msg.Find("ok");
        if (!ok || !ok->IsBool()) {
            AddNoticeRow("[model ack 无效：ok 必须是 boolean]", kErrorDark);
            return;
        }
        if (!ok->boolean) {
            AddNoticeRow("[模型切换失败] " + msg.GetString("message", "（无原因）"),
                         kErrorDark);
        } else {
            const std::string ackRole = msg.GetString("role");
            const std::string ackTs = msg.GetString("thinkingStyle");
            const std::string ackTe = msg.GetString("thinkingEffort");
            if (ackRole == "executor") {
                m_sess->orchExecutorProvider = msg.GetString("provider", m_sess->orchExecutorProvider);
                m_sess->orchExecutorModel = msg.GetString("model", m_sess->orchExecutorModel);
                m_sess->orchExecutorThinkingStyle = ackTs;
                m_sess->orchExecutorThinkingEffort = ackTe;
                if (m_sess->orchestratorPhase == "execute") {
                    m_sess->providerId = m_sess->orchExecutorProvider;
                    m_sess->modelName = m_sess->orchExecutorModel;
                    if (const json::Value* c = msg.Find("context"); c && c->IsNumber()) {
                        m_sess->ctxCapacity = static_cast<int>(c->number);
                        m_sess->contextLimit = static_cast<long long>(c->number);
                    }
                    m_sess->hasActiveThinkingFromCore = true;
                    m_sess->activeThinkingStyle = ackTs;
                    m_sess->activeThinkingEffort = ackTe;
                }
                AddNoticeRow("[已更新执行模型] " + m_sess->orchExecutorProvider + " / " +
                                 m_sess->orchExecutorModel, kDarkMuted);
            } else {
                m_sess->providerId = msg.GetString("provider", m_sess->providerId);
                m_sess->modelName = msg.GetString("model", m_sess->modelName);
                // ★★ 2026-10-27（v4 第三步）：ack 的 `context` **0 也要认**。
                //   v4 起容量跟着模型走，新模型没标容量时 core 会回 context:0（= 未知）
                //   ⇒ 这里必须把它落到 0，否则 GUI 保留上一个模型的分母，显示的百分比
                //   是拿 A 的容量除 B 的用量算出来的（最难发现的一类假读数）。
                //   ★ 只有**字段缺席**才不覆盖（老 core 不发这个字段）。
                if (const json::Value* c = msg.Find("context"); c && c->IsNumber()) {
                    m_sess->ctxCapacity = static_cast<int>(c->number);
                    m_sess->contextLimit = static_cast<long long>(c->number);
                }
                m_sess->hasActiveThinkingFromCore = true;
                m_sess->activeThinkingStyle = ackTs;
                m_sess->activeThinkingEffort = ackTe;
                if (m_sess->orchestratorEnabled) {
                    m_sess->orchPlannerProvider = m_sess->providerId;
                    m_sess->orchPlannerModel = m_sess->modelName;
                    m_sess->orchPlannerThinkingStyle = ackTs;
                    m_sess->orchPlannerThinkingEffort = ackTe;
                    m_sess->orchestratorPhase = "plan";
                }
                AddNoticeRow("[已切换] " + m_sess->providerId + " / " +
                                 msg.GetString("model", "?"), kDarkMuted);
            }
            m_modelListDirty = true;
            UpdateModelChip();   // ★ P4 H：chip 常驻数据跟着切换走
            UpdateThinkingChip();
            if (m_thinkingPopupOpen) {
                m_thinkingPopupDirty = true;
            }
        }
        // ★ 2026-12：FIFO 队列的**链式兑现**。一次保存可能排进 planner + executor
        //   两个角色，而 idle 只触发一次（SendPendingModelSwitchIfIdle 每次只发队首，
        //   且在有在途时不发）⇒ 必须在这里接着发下一条，否则第二条永远留在队列里。
        //   pendingModelId 已在上方 OK/mismatch 分支清空；失败路径也走到这里——
        //   一条切换失败不应把后面的请求一起饿死（每条独立 ok:false）。
        SendPendingModelSwitchIfIdle();
        m_hudDirty = true;
        return;
    }
    if (t == "mode") {
        // ★★ v7 §3.15：权限模式确认（I15 同族：id 匹配 + ok 布尔 + ok:false 带 message）。
        //   ★ `mode` 字段在**成功与失败**时都表示 core 当前实际生效的档：
        //     成功 = 刚采用的；失败 = 仍在生效的。GUI 一律照它对齐，不猜、不沿用请求值。
        //   ★ 回放（没有 writer）也照常吸收：夹具里的 ack 是唯一能自动验证
        //     「确认 → 控件文案翻转」这条链的载体。
        const std::string ackId = msg.GetString("id");
        const std::string askId = msg.GetString("askId");
        const bool planPush = !askId.empty();
        const bool replay = (m_sess->writer == nullptr);
        if (!replay && !planPush && (m_sess->pendingModeId.empty() || ackId != m_sess->pendingModeId)) {
            AddNoticeRow("[mode ack 不匹配] " + ackId, kErrorDark);
            return;
        }
        if (!replay && !planPush) m_sess->pendingModeId.clear();
        const json::Value* ok = msg.Find("ok");
        if (!ok || !ok->IsBool()) {
            AddNoticeRow("[mode ack 无效：ok 必须是 boolean]", kErrorDark);
            return;
        }
        const std::string adopted = msg.GetString("mode");
        if (IsValidPermissionMode(adopted)) m_sess->permissionMode = adopted;
        if (!ok->boolean) {
            AddNoticeRow("[权限模式切换失败] " + msg.GetString("message", "（无原因）"),
                         kErrorDark);
        } else if (planPush && IsValidPermissionMode(adopted)) {
            m_sess->queuedMode.clear();
            AddNoticeRow("[方案已批准：权限模式已切换为 " + adopted + "]", kDarkMuted);
        }
        SyncPermissionControl();
        if (!planPush) SendPendingModeSwitchIfIdle();
        m_hudDirty = true;
        return;
    }
    if (t == "bye") {
        FailPendingOperations("core 已发送 bye");
        AddNoticeRow("会话结束 (" + msg.GetString("reason") + ", code " +
                         std::to_string(static_cast<int>(msg.GetNumber("code"))) + ")",
                     kDarkMuted);
        return;
    }
    if (t == "agent") {
        // ★★ 协议 v5 §3.12（2026-11-04）：子代理生命周期。
        //   ★ 转录侧**已经**在 `Transcript::OnLine` 里吸收了这条（建/补 AgentInfo），
        //     这里只管**视图**：代理数与状态变了 ⇒ 右栏「代理」卡要重投影。
        //   ★ 为什么不在这里再校验一遍 I12：校验的唯一位点是 `Transcript`
        //     （带 I12 记账），两处各判一遍迟早判得不一样，而那时"谁对"无从判定。
        RebuildAgentList();
        RebuildAgentTabBar();
        if (!m_sess->activeAgentTab.empty() && m_sess->activeAgentTab == msg.GetString("id")) {
            m_renderedAgentBannerId.clear();
            Relayout();
            RequestRepaint();
        }
        m_hudDirty = true;   // 顶栏胶囊的「N代理」也要跟着变
        return;
    }
    if (t == "job") {
        // ★★ 协议 v6 §3.13（2026-11-05）：后台作业控制面。视图侧只有「那一张
        //   工具卡」——不新建行、不进 timeline（重建从 jobsByCall 重放，见
        //   MaterializeOne / ApplyJobToRow）。
        HandleJobMessage(msg);
        return;
    }
    if (t == "timer") {
        HandleTimerMessage(msg);
        return;
    }
    if (t == "memories") {
        m_sess->memories.clear();
        if (const json::Value* items = msg.Find("items"); items && items->IsArray()) {
            ApplyMemoryItems(*items);
        }
        RebuildMemoryList();
        m_hudDirty = true;
        RequestRepaint();
        return;
    }
    if (t == "mcp") {
        // ★★ 协议 v6 §3.14（2026-11-07）：MCP 状态权威覆盖（respawn 重注册 /
        //   list_changed 重拉 / 工作区重发现）。语义 = 「当前状态」，以它覆盖
        //   hello.mcp 的快照；空载荷（无任何证据字段）= 现在没有 MCP ⇒ 收卡。
        //   ★ 本消息可能从 hub goroutine 发出、在任何 core 状态到达——只动
        //     MCP 状态面，不触碰转录块状态机（§3.14 线程纪律）。
        const json::Value* svcs = msg.Find("services");
        const json::Value* fails = msg.Find("failed");
        const json::Value* dis = msg.Find("disabled");
        const bool hasEvidence =
            !msg.GetString("source").empty() || !msg.GetString("config").empty() ||
            !msg.GetString("problem").empty() ||
            (svcs && svcs->IsArray() && !svcs->array.empty()) ||
            (fails && fails->IsArray() && !fails->array.empty()) ||
            (dis && dis->IsNumber() && dis->number > 0);
        if (hasEvidence) {
            ApplyMcpStatusObject(msg);
        } else {
            m_sess->mcp = McpStatus{};   // 收卡（has=false ⇒ 副标/卡片整段消失）
        }
        RebuildMcpCard();
        if (m_settingsVisible && m_settingsTab == 2) {
            m_mcpListDirty = true;
        }
        m_hudDirty = true;
        return;
    }
    // state / usage：上移到 HUD，转录不渲染
}

// ★★ 协议 v6 §3.14（2026-11-07）：MCP 状态字段解析（hello.mcp 与 t:"mcp" 共用）。
// 调用方保证 `m` 是对象；这里负责把字段集灌进 `m_sess->mcp` 并置 has=true。
// 与 core 的 emitMCPStatus / hello.mcp 组装是同一份字段表（§3.1）。
void HarnessApp::ApplyMcpStatusObject(const json::Value& m) {
    m_sess->mcp = McpStatus{};
    m_sess->mcp.has = true;
    m_sess->mcp.source = m.GetString("source");
    m_sess->mcp.config = m.GetString("config");
    m_sess->mcp.problem = m.GetString("problem");
    if (const json::Value* d = m.Find("disabled"); d && d->IsNumber()) {
        m_sess->mcp.disabled = static_cast<int>(d->number);
    }
    if (const json::Value* svcs = m.Find("services"); svcs && svcs->IsArray()) {
        for (const auto& item : svcs->array) {
            if (!item.IsObject()) continue;
            McpServiceItem s;
            s.name = item.GetString("name");
            s.transport = item.GetString("transport");
            if (const json::Value* n = item.Find("tools"); n && n->IsNumber()) {
                s.tools = static_cast<int>(n->number);
            }
            if (!s.name.empty()) m_sess->mcp.services.push_back(std::move(s));
        }
    }
    if (const json::Value* fails = m.Find("failed"); fails && fails->IsArray()) {
        for (const auto& item : fails->array) {
            if (!item.IsObject()) continue;
            McpFailureItem f;
            f.name = item.GetString("name");
            f.error = item.GetString("error");
            if (!f.name.empty()) m_sess->mcp.failed.push_back(std::move(f));
        }
    }
}

// ★★ 协议 v6 §3.13（2026-11-05）：后台作业的控制面消息。
//
// 只做三件事：入模型（jobsByCall / jobCalls）→ 找 call 对应的工具行 → 重画那一行。
//   ★ 不建新行：作业卡挂在发起它的 `run_command` tool_call 行上（同一 call 只会
//     有一个作业；core 的 I14 保证 start 先于 output/end、end 只一次）。
//   ★ 行找不到（回放早期/坏行）就只入模型、不建卡——**不编造**一个孤儿卡片。
//   ★ 负向对照靠的正是「没有 job 消息 ⇒ 没有任何行被贴『后台』」：这里不给
//     工具行做任何默认标记，探针 `staleRows==0` 才有区分力。
void HarnessApp::HandleJobMessage(const json::Value& msg) {
    if (!m_sess) return;
    const std::string id = msg.GetString("id");
    const std::string phase = msg.GetString("phase");
    if (id.empty()) {
        AddNoticeRow("[job 消息缺 id]", kErrorDark);
        return;
    }
    if (phase == "start") {
        const std::string call = msg.GetString("call");
        if (call.empty()) {
            AddNoticeRow("[job " + id + " 的 start 缺 call，未挂卡]", kErrorDark);
            return;
        }
        JobView v;
        v.id = id;
        v.call = call;
        v.command = msg.GetString("command");
        v.cwd = msg.GetString("cwd");
        v.transcriptPath = msg.GetString("transcriptPath");
        // 同一 call 重复 start（I14 违规）：以后到者为准但如实提示，不静默覆盖。
        if (m_sess->jobsByCall.count(call)) {
            AddNoticeRow("[job " + id + " 重复 start（call=" + call + "）]", kErrorDark);
        }
        m_sess->jobsByCall[call] = v;
        m_sess->jobCalls[id] = call;
        if (std::find(m_sess->jobOrder.begin(), m_sess->jobOrder.end(), id) == m_sess->jobOrder.end()) {
            m_sess->jobOrder.push_back(id);
        }
    } else {
        auto cit = m_sess->jobCalls.find(id);
        if (cit == m_sess->jobCalls.end()) {
            AddNoticeRow("[job " + id + " 的 " + phase + " 没有 start，已忽略]", kErrorDark);
            return;
        }
        auto it = m_sess->jobsByCall.find(cit->second);
        if (it == m_sess->jobsByCall.end()) return;
        JobView& v = it->second;
        if (phase == "output") {
            v.bytes = static_cast<long long>(msg.GetNumber("bytes"));
            v.dropped = static_cast<long long>(msg.GetNumber("dropped"));
            v.tail += msg.GetString("text");
            // GUI 侧尾窗：协议只保证 ring 窗口，屏幕画最后 64KB 就够；
            // 多了不画，也不假装画了（协议字段 bytes/dropped 仍是真值）。
            if (v.tail.size() > 64 * 1024) v.tail.erase(0, v.tail.size() - 64 * 1024);
        } else if (phase == "end") {
            v.status = msg.GetString("status", "exited");
            v.exitCode = static_cast<long long>(msg.GetNumber("exitCode"));
            const std::string tp = msg.GetString("transcriptPath");
            if (!tp.empty()) v.transcriptPath = tp;
        } else {
            AddNoticeRow("[job " + id + " 未知 phase " + phase + "，已忽略]", kErrorDark);
            return;
        }
    }

    auto cit = m_sess->jobCalls.find(id);
    if (cit != m_sess->jobCalls.end()) {
        if (RowRec* row = FindBlockRow(cit->second)) {
            ApplyJobToRow(*row, cit->second);
            Relayout();
            RequestRepaint();
        }
    }
    if (m_previewOpen && m_previewMode == PreviewMode::JobTranscript && m_previewJobId == id) {
        m_previewJobRebuildDirty = true;
    }
    RebuildBackgroundCard();
    m_hudDirty = true;
}

void HarnessApp::HandleTimerMessage(const json::Value& msg) {
    if (!m_sess) return;
    const std::string id = msg.GetString("id");
    const std::string phase = msg.GetString("phase");
    if (id.empty()) {
        AddNoticeRow("[timer 消息缺 id]", kErrorDark);
        return;
    }
    if (phase == "create") {
        TimerView tv;
        tv.id = id;
        tv.call = msg.GetString("call");
        tv.label = msg.GetString("label");
        tv.prompt = msg.GetString("prompt");
        tv.delaySeconds = static_cast<int>(msg.GetNumber("delaySeconds", 0.0));
        tv.fireAtIso = msg.GetString("fireAt");
        tv.fireAtSteady = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(0, tv.delaySeconds));
        tv.status = "pending";
        m_sess->timersById[id] = std::move(tv);
        if (std::find(m_sess->timerOrder.begin(), m_sess->timerOrder.end(), id) == m_sess->timerOrder.end()) {
            m_sess->timerOrder.push_back(id);
        }
    } else if (phase == "fire") {
        auto it = m_sess->timersById.find(id);
        if (it != m_sess->timersById.end()) {
            it->second.status = "fired";
        }
    } else if (phase == "cancel") {
        auto it = m_sess->timersById.find(id);
        if (it != m_sess->timersById.end()) {
            it->second.status = "canceled";
            it->second.reason = msg.GetString("reason");
        }
    }
    RebuildBackgroundCard();
    m_hudDirty = true;
}

void HarnessApp::HandleLiveJournalLine(Session& session, const std::string& line, bool flush) {
    if (session.originKind != "live") return;
    if (session.journal && session.journal->IsOpen()) {
        std::string err;
        if (!session.journal->AppendLine(line, err, flush)) {
            AddNoticeRow("[转录落盘失败] " + err, kErrorDark);
        }
    } else if (!session.journalPromoted) {
        if (session.prePromotionLines.size() < 64) {
            session.prePromotionLines.push_back(line);
        }
    }
}

void HarnessApp::PromoteSessionJournal(Session& session, const std::string& promptText) {
    if (session.journalPromoted) return;
    if (session.originKind != "live") return;
    if (session.workspacePath.empty()) return;

    // 1. 派生 label：首条 prompt 前 24 字符；若为空则回落「工作区叶子 + 序号」
    if (!promptText.empty()) {
        std::string clean = promptText;
        for (char& c : clean) {
            if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        }
        const size_t start = clean.find_first_not_of(' ');
        if (start != std::string::npos) {
            clean = clean.substr(start);
            if (clean.size() > 24) clean = clean.substr(0, 24);
            session.label = clean;
            m_sidebarDirty = true;
        }
    } else if (session.label.empty() || session.label.rfind(" (live)") != std::string::npos) {
        namespace fs = std::filesystem;
        fs::path p(session.workspacePath);
        std::string leaf = p.filename().string();
        if (leaf.empty()) leaf = "会话";
        session.label = leaf + " #" + std::to_string(m_sessions.size());
        m_sidebarDirty = true;
    }

    // 2. 补齐元数据
    session.meta.id = session.sessionId;
    session.meta.label = session.label;
    session.meta.providerId = session.providerId;
    session.meta.modelName = session.modelName;
    session.meta.contextLimit = session.contextLimit;
    session.meta.lastSeq = session.transcript.LastSeq() >= 0 ? session.transcript.LastSeq() : 0;
    session.meta.lastUsedAt = SessionStore::CurrentUtcTimestamp();

    // 3. 落盘初始 meta.json
    std::string err;
    if (!SessionStore::SaveMetaAtomic(session.workspacePath, session.meta, err)) {
        AddNoticeRow("[会话元数据落盘失败] " + err, kErrorDark);
        return;
    }

    // 4. 打开 journal 文件
    session.journal = std::make_unique<SessionStore::JournalWriter>();
    const auto journalPath = SessionStore::JournalPath(session.workspacePath, session.sessionId);
    if (!session.journal->Open(journalPath, err)) {
        AddNoticeRow("[会话转录日志打开失败] " + err, kErrorDark);
        session.journal.reset();
        return;
    }

    // 5. 补写转正前的初始协议行（hello、state 等）
    for (const auto& line : session.prePromotionLines) {
        if (!session.journal->AppendLine(line, err)) {
            AddNoticeRow("[转录落盘失败] " + err, kErrorDark);
            break;
        }
    }
    session.prePromotionLines.clear();
    session.journalPromoted = true;
    // ★★ 2026-11-07：originPath 指向 journal 文件。它是 sidecar（`.ui.json`）的
    //   定位依据（`UiStatePath`）——不指过去，live 会话的 originPath 就一直是
    //   建会话时赋的 corePath 伪路径，权限门答案永远落不到重启恢复时
    //   `LoadUiState` 会去读的那个文件（`.ecdi/sessions/<id>.jsonl.ui.json`）。
    session.originPath = journalPath;

    // 6. 更新 meta 的 sizeBytes
    session.meta.sizeBytes = session.journal->BytesWritten();
    SessionStore::SaveMetaAtomic(session.workspacePath, session.meta, err);

    // 7. 将工作区纳入 AppConfig 的 knownWorkspaces
    m_appConfig.AddKnownWorkspace(session.workspacePath);
    std::string cfgErr;
    m_appConfig.Save(cfgErr);
}

void HarnessApp::SyncSessionMeta(Session& session) {
    if (!session.journalPromoted || session.workspacePath.empty()) return;
    const long long tSeq = session.transcript.LastSeq() >= 0 ? session.transcript.LastSeq() : 0;
    if (tSeq > session.meta.lastSeq) {
        session.meta.lastSeq = tSeq;
    }
    if (session.journal) {
        session.meta.sizeBytes = static_cast<long long>(session.journal->BytesWritten());
    } else {
        std::error_code ec;
        const auto jPath = SessionStore::JournalPath(session.workspacePath, session.sessionId);
        const auto sz = std::filesystem::file_size(jPath, ec);
        if (!ec) session.meta.sizeBytes = static_cast<long long>(sz);
    }
    session.meta.lastUsedAt = SessionStore::CurrentUtcTimestamp();
    session.meta.contextLimit = session.contextLimit;
    if (!session.providerId.empty()) session.meta.providerId = session.providerId;
    if (!session.modelName.empty()) session.meta.modelName = session.modelName;
    std::string err;
    SessionStore::SaveMetaAtomic(session.workspacePath, session.meta, err);
}

void HarnessApp::ApplyMemoryItems(const json::Value& items) {
    if (!m_sess || !items.IsArray()) return;
    for (const auto& item : items.array) {
        if (!item.IsObject()) continue;
        MemoryFileItem f;
        f.name = item.GetString("name");
        f.relPath = item.GetString("rel_path");
        f.source = item.GetString("source");
        f.kind = item.GetString("kind");
        f.type = item.GetString("type");
        f.summary = item.GetString("summary");
        if (const json::Value* ro = item.Find("readonly"); ro && ro->IsBool()) {
            f.readonly = ro->boolean;
        }
        if (const json::Value* st = item.Find("stale"); st && st->IsBool()) {
            f.stale = st->boolean;
        }
        if (const json::Value* b = item.Find("bytes"); b && b->IsNumber()) {
            f.bytes = static_cast<long long>(b->number);
        }
        if (const json::Value* tk = item.Find("tokens"); tk && tk->IsNumber()) {
            f.tokens = static_cast<int>(tk->number);
        }
        if (const json::Value* sk = item.Find("skipped"); sk && sk->IsBool()) {
            f.skipped = sk->boolean;
        }
        f.skipReason = item.GetString("skip_reason");
        if (!f.name.empty()) {
            m_sess->memories.push_back(std::move(f));
        }
    }
}
