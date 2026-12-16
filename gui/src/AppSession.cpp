// ============================================================
// 会话生命周期与侧栏会话列表（新建 / 切换 / 删除 / 归档 / 分组建行）
// ------------------------------------------------------------
// 为什么单独一个文件：会话是**唯一有"生命周期"的状态**——core 子进程、
//   协议写入端、工作区归属、转录行集合都挂在它上面。切换会话要拆掉一棵树
//   再建另一棵，这段逻辑以前和 tick 混在 5400 行里，改任何一处都得先确认
//   "这是会话的还是流式的"。
// ★ 纪律：本文件**只碰侧栏会话列表**（`m_sessionList`）这一棵子树；
//   中栏转录树归 AppTranscript.cpp。两棵树的可见性投影都在 Relayout（AppHud）。
// ★ 2026-10-25：从 App.cpp 切出（Stage 1d）。函数体逐字节相同。
// ============================================================

#include "App.h"
#include "AppConfig.h"
#include "AppInternal.h"
#include "ChildSource.h"
#include "ThemeUsing.h"
#include "UiKit.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#ifdef DrawText
#undef DrawText
#endif

#include "ECDI/Core/Logger.h"
#include "ECDI/Core/UTF8.h"   // ByteOffsetToCodepointIndex（中间省略按码点算）
// ★ 2026-10-25（Stage 3 刀③）：App.h 不再传递包含控件头，用到就自己包。
#include "ECDI/Widget/ScrollView.h"

#include <cmath>   // std::floor（ElideBudgetCp 预算算术）
#include <string>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

// 跨 TU 共享符号（定义见 AppInternal.h / PathUtil.cpp）
using harness::internal::PathToUtf8;
using harness::internal::SidebarRowW;
using harness::internal::kScrollBarThickness;
using harness::internal::kSidebarGroupGap;
using harness::internal::kSidebarGroupH;
using harness::internal::kSidebarListW;
using harness::internal::kSidebarMaxRows;
using harness::internal::kSidebarRowGap;
using harness::internal::kSidebarRowH;
using harness::internal::kSidebarRowW;

// ★★ 2026-10-20：路径的**中间**省略（保留头与尾）。
//   为什么必须保留尾部：`ECDI::Label` 对超宽文本是**尾部丢弃**（单行 DrawText 裁剪），
//     而两个工作区的区别几乎总在叶子段（`.../proj` vs `.../other`）——尾部一丢，
//     两个分组标题在屏幕上就是同一行，“按工作区区分”退化成“按前缀区分”。
//   为什么这里**不**逐行测量：本函数在 `RebuildSessionList` 的建树路径上，任何
//     `MeasureText` 都会进 `m_evalMeasureCalls`（评估仪器）⇒ 每次侧栏重建都会
//     污染 measure/paints 读数（既有基线里就有 measureCalls/measureChars）。
//     ⇒ 改用**一次性校准 + 码点预算**（分组标题恒为等宽字体，ASCII 每码点同宽）：
//     首次建行时量一次参考串求出单码点宽与省略号宽（`ElideBudgetCp()`，走
//     `m_window->GetTextMeasurer()`，仅 +2 次调用且在 cull-probe 读数快照处补偿），
//     之后每行的省略都是纯算术。`--sidebar-probe` 侧的实测（MeasureText 后比对
//     可用宽）仍是设计中的验证器——2026-10-26 它第一次真正咬住了东西：固定预算
//     `22 码点` 在 125% 缩放下量出 134.4px > 128px（详见 App.h 修法 D 注释）。

std::string ElideMiddleByCodepoints(const std::string& text, size_t maxCp) {
    if (text.empty()) return text;
    const size_t total = ECDI::ByteOffsetToCodepointIndex(text, text.size());
    if (total <= maxCp) return text;   // 放得下就**原样**返回（零改动即零回归）
    if (maxCp < 4) {
        // 退化：连 `X…Y` 都放不下，只能留尾部（尾部是唯一有信息量的一端）
        return text.substr(ECDI::CodepointIndexToByteOffset(text, total - maxCp));
    }
    // 头 1/4、尾 3/4 的**修正版**（2026-10-26）：头部封顶 3 码点 = 盘根 "D:/"。
    //   原因：修法 D 让预算随真实度量收缩（125% 缩放下 128px 宽 → 19），固定 1/4
    //   会把尾部压到 14 < 15（`workspace-alpha` 的长度）⇒ 叶子段被切——而「尾部
    //   至少保留叶子段」是中间省略的**存在理由**（见上方 ★★ 注释），不是可牺牲项。
    //   封顶 3 后：19 预算 → tail 15（叶子恰好整体存活）；100% 的 24 预算 →
    //   tail 20（比旧规则还多留）。尾部信息更密（末级目录 + 叶子段），多偏尾合理。
    // ★★ 2026-11-01（字号 +2 的连带修复）：**末级段优先**。
    //   原规则「头 3 尾余」在 13px 等宽 + 200px 侧栏（探针跑法，labelW=130 ⇒ 18 码点）
    //   下装不下 `workspace-alpha`（15）+ 头 3 + 省略号 1 = 19 ⇒ 尾部还是被削成
    //   `orkspace-alpha`，`--sidebar-probe` 的 grouping 相当场翻红。
    //   ⇒ 先保住末级段（这是中间省略的**存在理由**），头部按剩余预算让到 3→1→0。
    size_t segCp = 0;
    for (size_t i = total; i > 0; --i) {
        const char c = text[ECDI::CodepointIndexToByteOffset(text, i - 1)];
        if (c == '/' || c == '\\') break;
        ++segCp;
    }
    size_t headCp = std::min<size_t>(3, maxCp / 4);
    if (segCp + headCp + 1 > maxCp) {
        headCp = (maxCp >= segCp + 2) ? (maxCp - segCp - 1) : 0;
    }
    const size_t tailCp = maxCp - headCp - 1;   // 减 1 = 省略号本身占一个码点
    const std::string head =
        text.substr(0, ECDI::CodepointIndexToByteOffset(text, headCp));
    const std::string tail =
        text.substr(ECDI::CodepointIndexToByteOffset(text, total - tailCp));
    return head + "\xe2\x80\xa6" + tail;   // U+2026 HORIZONTAL ELLIPSIS
}

// 侧栏标题的省略预算（码点数）——修法 D 的落点（背景见 App.h 成员注释）。
//   预算推导：shown = (cp−1) 个等宽字符 + 1 个省略号，约束 (cp−1)·w + w… ≤ labelW
//   ⇒ cp = floor((labelW − w…) / w) + 1。再留 1px 安全余量吸收浮点/GDI 取整误差
//   （125% 实测正好压线 128.0，不余量就会被 0.1px 级误差翻红——探针已验证过一次）。
size_t HarnessApp::ElideBudgetCp(int labelW) {
    if (m_elideCharW < 0.0f) {   // 惰性校准：整个进程生命周期只走一次
        if (m_window) {
            ECDI::TextMeasurer& measurer = m_window->GetTextMeasurer();
            const ECDI::Font font = harness::MonoFont(harness::kFontMicro);
            const size_t before = m_measureProbe ? m_measureProbe->MeasureCalls() : 0;
            const float w10 = measurer.MeasureText(font, "MMMMMMMMMM").width;
            m_elideEllipsisW = measurer.MeasureText(font, "\xe2\x80\xa6").width;
            const size_t after = m_measureProbe ? m_measureProbe->MeasureCalls() : 0;
            m_elideMeasureOverhead = after - before;
            if (w10 > 0.0f) m_elideCharW = w10 / 10.0f;   // 量 10 个求均值，抗单字取整
        }
        if (m_elideCharW <= 0.0f) m_elideCharW = 0.0f;   // 校准失败 ⇒ 走兜底常数
    }
    if (m_elideCharW <= 0.0f) {
        // 兜底（量不到测量器，理论不可达）：回到旧固定预算，宁多省不溢出。
        return labelW >= 150 ? 22 : 21;
    }
    const float budget =
        std::floor((static_cast<float>(labelW) - m_elideEllipsisW - 1.0f) / m_elideCharW) + 1.0f;
    return budget < 4.0f ? 4 : static_cast<size_t>(budget);   // 4 = ElideMiddle 的 X…Y 下限
}

// 按当前 CLI 选项建一个会话，push 进 m_sessions 并返回（**不**激活）。
//   ★ 这段就是原构造函数体：--core ⇒ 拉起子进程（真 live），否则夹具回放。
//   抽成方法是为了让 `NewSession()` 能复用同一套源创建逻辑。
//   ★ 返回 nullptr = live 启动失败（不 push 坏会话）；调用方必须判空。
//   ★★ 2026-11-02：`workspacePath` 非空 ⇒ 子 core 带 `--workspace "<path>"` 启动。
HarnessApp::Session* HarnessApp::CreateSessionFromOptions(const std::string& workspacePath) {
    auto session = std::make_unique<Session>();
    Session& s = *session;
    s.liveStepFold = m_appConfig.liveStepFold;

    // ★★ L1 持久化：预先分配全局稳定 ID，非 CLI 指定源时透传 --session <id> 让 core 与 GUI 同号
    s.sessionId = SessionStore::GenerateSessionId();

    // ── 源选择（P1.5）：--core <exe> ⇒ 子进程真路径；否则夹具回放 ──
    if (!m_options.corePath.empty()) {
        auto child = std::make_unique<ChildSource>();
        std::string error;
        // ★ P3.5 D5 实施版：key 走**启动环境层**——GUI 进程
        //   SetEnvironmentVariableW("ECDI_CORE_KEY", …)，子进程经 lpEnvironment =
        //   nullptr 的标准继承拿到。不经协议、不经命令行、不经配置文件；
        //   与 dsh 的 launching-environment 层同构（调研记录见当日工作日志）。
        //   ★ 手搓环境块（父环境复制 + 覆盖 + CreateProcessW 显式传入）实测在
        //     当前启动环境下恒报 87（ERROR_INVALID_PARAMETER），已废弃——偏差与
        //     未决问题记在规格 §8.5.4 R-5。
        //   ★ 保留不"用完即清"：每个新会话（＋按钮/临时会话）都要再拉一个 core。
        //     key 留在 GUI 进程内存属可接受形态（同一信任域，positioning §4）；
        //     纪律是**绝不**进日志/摘要/转录。
        // ★ P3.6：为**每一家**提供商注入 ECDI_PROVIDER_<SAN>_{ID,URL,KEY,MODEL}
        //   （core 按同一 sanitize 规则对齐；model 切换按 id 寻址）。
        //   ECDI_CORE_KEY 仍指向初始提供商（独立调试兼容）。
        // ★ 2026-10-27：补 `_MODEL`。缺了它，core 注册表里除初始提供商之外
        //   每条的模型名都是空串 ⇒ 热切换过去后请求体 `"model": ""` 端点必报错。
        //   这是「一个端点一个密钥带多个模型」在协议层能成立的前提。
        CacheProviderKeys();
        for (const auto& pc : m_appConfig.providers) {
            const auto keyIt = m_providerKeys.find(pc.id);
            if (keyIt == m_providerKeys.end()) continue;
            const std::string san = EnvSanitizeProviderId(pc.id);
            SetEnvironmentVariableW(
                ECDI::UTF8ToWide("ECDI_PROVIDER_" + san + "_ID").c_str(),
                ECDI::UTF8ToWide(pc.id).c_str());
            SetEnvironmentVariableW(
                ECDI::UTF8ToWide("ECDI_PROVIDER_" + san + "_URL").c_str(),
                ECDI::UTF8ToWide(pc.baseUrl).c_str());
            SetEnvironmentVariableW(
                ECDI::UTF8ToWide("ECDI_PROVIDER_" + san + "_API_FORMAT").c_str(),
                ECDI::UTF8ToWide(IsValidApiFormat(pc.apiFormat) ? pc.apiFormat : std::string("openai-chat")).c_str());
            SetEnvironmentVariableW(
                ECDI::UTF8ToWide("ECDI_PROVIDER_" + san + "_KEY").c_str(),
                ECDI::UTF8ToWide(keyIt->second).c_str());
            // 传空串 = 删除变量（Win32 语义），正好表达「这家没有模型名」。
            // ★ v4：注入的是**激活模型**——core 的注册表仍是「一 provider 一个
            //   模型名」，多模型切换靠 `model` 消息的 `model` 字段覆盖。
            SetEnvironmentVariableW(
                ECDI::UTF8ToWide("ECDI_PROVIDER_" + san + "_MODEL").c_str(),
                ECDI::UTF8ToWide(pc.ActiveModelName()).c_str());
        }
        if (!m_coreApiKey.empty()) {
            SetEnvironmentVariableW(L"ECDI_CORE_KEY", ECDI::UTF8ToWide(m_coreApiKey).c_str());
        }
        std::string startArgs = m_options.coreArgs;
        if (!m_options.sourceFromCli && startArgs.find("--session") == std::string::npos) {
            if (!startArgs.empty()) startArgs += " ";
            startArgs += "--session " + s.sessionId;
        }
        // ★★ 2026-11-02（修「工作区分组＋新建会话挂错组」）：
        //   临时会话必须让 core **出生就在被点的工作区**里。缺这一段时的实测链条：
        //     ① 子 core 的 cwd = GUI 进程 cwd（`ChildSource::Start` 的 `CreateProcessW`
        //        不传 `lpCurrentDirectory`，子进程继承父进程 cwd）；
        //     ② `NewTemporarySession` 只置了 `workspaceSyncComplete`、漏了
        //        `workspaceSyncStarted` ⇒ 新 core 的 hello 一回来，`MaybeStartWorkspaceSync`
        //        的守卫就放行；
        //     ③ 临时会话没有 `workspaceInheritedPath` ⇒ 回落 `current_path()`（= GUI cwd）
        //        ⇒ GUI 主动**要求** core 切到 GUI cwd；
        //     ④ core chdir 后 ack，`AssignSessionWorkspace` 把建会话时设对的外键覆盖掉。
        //   ⇒ 会话落进错的组，且 core 真的在错的目录里跑工具（后者更严重）。
        //   ★ 与 `ResumeSession`（本文件下方 `--workspace` 那段）同一条手法：路径交给
        //     core 自己在启动时 Normalize + chdir，**任一侧失败都不静默留在错目录**——
        //     真 core 直接 exit(2)。fake core 的 `--workspace` 是宽松的（Normalize 失败
        //     就回落自己的 cwd），故本参数只是必要条件的下限，不是充分保证。
        //   ★ 与 `m_options.coreArgs` 里可能已有的 `--workspace` 共存：Go 的 `flag`
        //     对同一 flag 的后一次出现覆盖前一次 ⇒ 这里追加的（用户点的那一个）生效。
        // ★ 普通启动（非 CLI 来源）且调用方未显式给工作区：优先继承活动会话工作区，
        //   否则用配置里的默认工作区（首次打开初始化设置的那个）——不再让子 core
        //   继承 GUI 进程 cwd（双击 exe 时 = exe 所在目录）。CLI/探针保持旧行为。
        std::string spawnWorkspace = workspacePath;
        if (spawnWorkspace.empty() && !m_options.sourceFromCli) {
            spawnWorkspace = InheritedWorkspacePath();
            if (spawnWorkspace.empty()) spawnWorkspace = StartupWorkspacePath();
        }
        if (!spawnWorkspace.empty()) {
            if (!startArgs.empty()) startArgs += " ";
            startArgs += "--workspace \"" + spawnWorkspace + "\"";
        }
        if (!child->Start(m_options.corePath, startArgs, error)) {
            ECDI::Logger::Log(ECDI::LogLevel::Error,
                              ECDI::UTF8ToWide("ChildSource: " + error));
            // 源启动失败 ⇒ 不 push（避免留下一个拉不动的会话），如实返回 nullptr
            return nullptr;
        }
        s.child = child.get();
        s.source = std::move(child);
        s.writer = std::make_unique<ProtocolWriter>(*s.source);
        s.label = m_options.corePath.filename().generic_string() + " (live)";
        // ★ Step 5：来源必须是**显式字段**，不能再靠"corePath 空不空"推断——
        //   同一个进程里此后可以同时有 live / 启动 replay / 历史 replay。
        s.originKind = "live";
        s.originPath = m_options.corePath;
        // ★ P4 H：模型名预填（hello 不带 model 字段；ack 到达前 chip 显示它）。
        if (m_appConfig.orchestratorEnabled && !m_appConfig.plannerProviderId.empty() &&
            !m_appConfig.plannerModel.empty()) {
            s.providerId = m_appConfig.plannerProviderId;
            s.modelName = m_appConfig.plannerModel;
        } else if (const ProviderConfig* def = m_appConfig.DefaultProvider()) {
            s.modelName = def->ActiveModelName();
        }
        if (m_sessions.empty()) {
            // 首个 live 会话：把 fixtureName 也定下来（窗口标题 / 摘要用）
            m_options.fixtureName = s.label;
        }
    } else {
        auto replay = std::make_unique<ReplaySource>();
        const bool emptyFirstRun = (m_options.firstRun && m_options.replayPath.empty());
        if (!emptyFirstRun) {
            std::string error;
            if (!replay->Load(m_options.replayPath, error)) {
                ECDI::Logger::Log(ECDI::LogLevel::Error,
                                  ECDI::UTF8ToWide("ReplaySource: " + error));
                // ★★ 2026-11-21：**不再降级成空会话**。以前这里只打一行日志就继续，
                //   于是 `--replay 打错的路径` 会建出一个 blocks=0 的空会话，而所有探针
                //   照样在它上面跑完、照样出读数 —— 一扇门在「什么都没有」上假跑，
                //   比红门难发现得多（实测：一次拼错路径让我把「门不可复现」当成结论）。
                //   ⇒ 与 live 启动失败同一条口径：如实返回 nullptr，由 `Run()` 报错并以
                //   非 0 退出（探针跑法下这就是判据要的答案：rc≠0 + 无 --out）。
                return nullptr;
            }
            // ★ 探针跑法下「夹具是空文件」与「加载失败」同样致命：0 行夹具 = 0 块，
            //   任何 `blocks==0` 的判据都会静默变真。用户手写空夹具不属于跑批场景，
            //   故只在探针跑法拦。
            if (m_options.HasAnyProbe() && replay->Total() == 0) {
                ECDI::Logger::Log(ECDI::LogLevel::Error,
                                  ECDI::UTF8ToWide("ReplaySource: fixture has no lines: " +
                                                   m_options.replayPath.generic_string()));
                return nullptr;
            }
        }
        s.pendingTruncated = replay->TruncatedError();
        s.replay = replay.get();
        s.source = std::move(replay);
        s.label = m_options.fixtureName;
        // ★ Step 5：`--replay` 启动的会话与"点开的历史"是两种来源。
        //   区分它们有实际后果：只有后者会在打开时读 sidecar（前者是用户
        //   显式指定的夹具，跑批基线必须可复现，不能被历史状态污染）。
        s.originKind = "replay";
        s.originPath = m_options.replayPath;
    }

    // 会话名：首个用 fixtureName；后续在 NewSession 里改成"会话 N"。
    if (s.label.empty()) s.label = "会话 " + std::to_string(m_sessions.size() + 1);

    // ★★ L1 持久化：GUI 分配全局稳定 ID 与初始元数据
    if (s.sessionId.empty()) {
        s.sessionId = SessionStore::GenerateSessionId();
    }
    s.meta.id = s.sessionId;
    s.meta.createdAt = SessionStore::CurrentUtcTimestamp();
    s.meta.lastUsedAt = s.meta.createdAt;
    s.meta.label = s.label;
    s.meta.providerId = s.providerId;
    s.meta.modelName = s.modelName;
    s.meta.contextLimit = s.contextLimit;

    m_sessions.push_back(std::move(session));
    // ★★ REQ-03：运行期新建的 live 会话也要接上唤醒。构造期 `m_application` 还是空
    //   ⇒ 本调用在那里是 no-op，由 `Run()` 的 `InstallWakeHandlers()` 统一补装。
    InstallWakeHandler(*m_sessions.back());
    return m_sessions.back().get();
}

// ＋ 新建会话的真实行为（0d）。
//   ★ live 模式：再拉起一个 core 子进程 —— 这才是"真的新建一个会话"。
//   ★ 回放模式：没有 core 会对着一个空会话说话，回放夹具是一次性的。硬塞一个
//     假回复就是伪造读数（本仓最守不住的线）。故如实建一个**空会话**并说明情况——
//     "能点、有状态、切得过去"，但绝不假装 core 回了话。
void HarnessApp::NewSession() {
    // 先把当前活动会话的 timed 时钟冻结（否则它被切走后还在按墙上时间"到期"）
    PauseActiveTimedClock();

    const bool live = !m_options.corePath.empty();
    Session* created = nullptr;   // ★ 要活到 SwitchToSession **之后**再用（见下面的越界说明）
    if (live) {
        // 真新建：拉一个新 core。创建失败（nullptr）⇒ 如实提示，活动会话不变。
        created = CreateSessionFromOptions();
        if (!created) {
            AddNoticeRow("[新建会话失败：core 启动失败，见日志]", kErrorDark);
            Relayout();
            RequestRepaint();
            ResumeSessionTimedClock(*m_sess);
            return;
        }
        created->label = "会话 " + std::to_string(m_sessions.size());
        // ★★ 2026-10-20（用户裁决 m08553）：继承**活动会话**的工作区。
        //   ★ 必须在 `SwitchToSession(idx)` 之前抓：那之后 `m_sess` 已经指向新会话，
        //     `InheritedWorkspacePath()` 会去读新建会话自己的（空）外键，永远继承不到东西。
        //   ★ 也必须在此刻抓（而不是等 hello 回来时现查）：hello 是异步到达的，
        //     到那时活动会话可能已被用户又切走了——继承口径必须钉在"点新建的那一刻"。
        created->workspaceInheritedPath = InheritedWorkspacePath();
    } else {
        // 回放模式：建一个空会话（无 source ⇒ 不拉取；OnReplayTick 见空 source 直接返回）
        auto session = std::make_unique<Session>();
        session->label = "会话 " + std::to_string(m_sessions.size() + 1);
        // ★ Step 5：空会话是**第四类来源**。它没有 originPath ⇒ 没有 sidecar。
        session->originKind = "new";
        m_sessions.push_back(std::move(session));
    }

    const size_t idx = m_sessions.size() - 1;
    SwitchToSession(idx);

    if (live) {
        // ★ 协议 §4：GUI 在收到 core 的 hello 之后回 hello（seq 0）。首会话在 Run() 里发；
        //   运行期新建的会话必须在这里补发，否则新 core 永远等不到握手。
        // ★★ 2026-10-27：**不能**沿用上面那个 `idx`。`SwitchToSession` 内部会调
        //   `MaybeDeleteTemporarySession`——若切走的活动会话是临时会话，表会短一格，
        //   `m_sessions[idx]` 正好越界（与 `NewTemporarySession` 同族缺陷，
        //   实测 0xC0000005）。`created` 是刚建的那个对象，被摘掉的是**旧**活动会话，
        //   所以这个指针一定还有效。
        Session& s = *created;
        if (s.writer) s.writer->Hello("0.0.1");
        if (m_options.timed) s.timedAnchor = std::chrono::steady_clock::now();
    } else {
        // 回放空会话：给一条诚实提示（不伪造 core 回复）
        AddNoticeRow("[新建会话：回放模式无 core，空会话——切回上一个会话看历史]", kDarkMuted);
        Relayout();
        RequestRepaint();
    }
    // ★ Step 1：会话数变了 ⇒ 列表必须重建（新行 + 每行的 `×` 可用性都可能变）。
    //   只置脏：本函数可能由「＋ 新建会话」按钮的点击回调进来（派发栈上，不能拆树）。
    m_sidebarDirty = true;
}

void HarnessApp::ContinueCurrentSession() {
    if (!m_sess) return;

    // ★★ L2 持久化：若当前会话为已恢复的 journal 只读会话，且指定了 corePath，并且不在 persistProbe 模式下，
    // 原位续接（Resume）历史会话
    if (m_sess->originKind == "journal" && !m_options.corePath.empty() && !m_options.persistProbe) {
        if (ResumeSession(*m_sess)) {
            return;
        }
    }

    const std::string wsPath = m_sess->workspacePath;
    const std::string provId = m_sess->meta.providerId;
    const std::string model = m_sess->meta.modelName;

    // 1. 获取工作区实体
    Workspace* ws = nullptr;
    if (!wsPath.empty()) {
        ws = AcquireWorkspace(wsPath);
    }
    const std::string wsId = ws ? ws->id : std::string();

    // 2. 新建会话（live 下优先按工作区拉起新会话）
    if (!m_options.corePath.empty() && !wsId.empty()) {
        NewTemporarySession(wsId);
    } else {
        NewSession();
        if (ws && m_sess) {
            AssignSessionWorkspace(*m_sess, ws);
            m_sess->workspacePath = ws->path;
        }
    }

    // 3. 继承提供商与模型（若模型仍在配置中）
    if (!provId.empty() && !model.empty() && m_sess) {
        const ProviderConfig* pc = m_appConfig.Find(provId);
        bool found = false;
        if (pc) {
            for (const auto& m : pc->models) {
                if (m.name == model) {
                    found = true;
                    break;
                }
            }
        }
        if (found) {
            if (m_sess->writer && m_sess->protocolVer >= 4 &&
                m_sess->coreState == "idle" && m_sess->pendingWorkspaceId.empty() &&
                m_sess->pendingModelId.empty()) {
                SendModelSwitch(provId, model);
            } else {
                EnqueueModelSwitch(Session::QueuedModelSwitch{provId, model});
                m_sess->providerId = provId;
                m_sess->modelName = model;
            }
        }
    }

    // 4. 输入框获焦
    if (m_window && m_promptBar && m_promptBar->input()) {
        m_window->SetFocusedWidget(m_promptBar->input());
    }
    m_sidebarDirty = true;
    m_hudDirty = true;
    RefreshHud();
    RebuildMemoryList();
    RebuildChangesCard();
    RebuildAgentList();   // ★ v5：代理表随转录一起换（卡片按模型重投影，不retain旧会话的行）
    RebuildBackgroundCard();
    RebuildAgentTabBar();
    SyncPermissionControl();   // ★ v7：档位控件随会话换（cap/档位都是会话级状态）
    RefreshDockedTodoBar();
    RequestRepaint();
}

bool HarnessApp::ResumeSession(Session& s) {
    if (m_options.corePath.empty() || s.sessionId.empty()) return false;
    PauseActiveTimedClock();

    // ★ 启动子进程前先将当前内存中的真实 lastSeq 同步落盘至 .meta.json，
    //   避免上次异常中断导致磁盘 meta.lastSeq 滞后而引发 [I4] seq gap。
    s.journalPromoted = true;
    SyncSessionMeta(s);

    auto child = std::make_unique<ChildSource>();
    std::string error;

    CacheProviderKeys();
    for (const auto& pc : m_appConfig.providers) {
        const auto keyIt = m_providerKeys.find(pc.id);
        if (keyIt == m_providerKeys.end()) continue;
        const std::string san = EnvSanitizeProviderId(pc.id);
        SetEnvironmentVariableW(
            ECDI::UTF8ToWide("ECDI_PROVIDER_" + san + "_ID").c_str(),
            ECDI::UTF8ToWide(pc.id).c_str());
        SetEnvironmentVariableW(
            ECDI::UTF8ToWide("ECDI_PROVIDER_" + san + "_URL").c_str(),
            ECDI::UTF8ToWide(pc.baseUrl).c_str());
        SetEnvironmentVariableW(
            ECDI::UTF8ToWide("ECDI_PROVIDER_" + san + "_API_FORMAT").c_str(),
            ECDI::UTF8ToWide(IsValidApiFormat(pc.apiFormat) ? pc.apiFormat : std::string("openai-chat")).c_str());
        SetEnvironmentVariableW(
            ECDI::UTF8ToWide("ECDI_PROVIDER_" + san + "_KEY").c_str(),
            ECDI::UTF8ToWide(keyIt->second).c_str());
        SetEnvironmentVariableW(
            ECDI::UTF8ToWide("ECDI_PROVIDER_" + san + "_MODEL").c_str(),
            ECDI::UTF8ToWide(pc.ActiveModelName()).c_str());
    }
    if (!m_coreApiKey.empty()) {
        SetEnvironmentVariableW(L"ECDI_CORE_KEY", ECDI::UTF8ToWide(m_coreApiKey).c_str());
    }

    std::string args = m_options.coreArgs;
    if (!m_options.sourceFromCli && m_appConfig.orchestratorEnabled) {
        std::string resolvedArgs;
        std::string resolvedKey;
        std::string resolvedDisplay;
        std::string initProvId;
        std::string initModel;
        if (ResolveCoreLaunchConfig(resolvedArgs, resolvedKey, resolvedDisplay,
                                    &initProvId, &initModel)) {
            SetEnvironmentVariableW(L"ECDI_CORE_KEY", ECDI::UTF8ToWide(resolvedKey).c_str());
            args = resolvedArgs;
            s.providerId = initProvId;
            s.modelName = initModel;
            if (const ProviderConfig* pc = m_appConfig.Find(initProvId)) {
                for (const auto& m : pc->models) {
                    if (m.name == initModel) {
                        s.ctxCapacity = m.context;
                        s.contextLimit = m.context;
                        break;
                    }
                }
            }
        }
    } else if (!m_options.sourceFromCli && !s.meta.providerId.empty() && !s.meta.modelName.empty()) {
        if (const ProviderConfig* pc = m_appConfig.Find(s.meta.providerId)) {
            const auto keyIt = m_providerKeys.find(pc->id);
            const ModelConfig* matchedModel = nullptr;
            for (const auto& m : pc->models) {
                if (m.name == s.meta.modelName) {
                    matchedModel = &m;
                    break;
                }
            }
            if (matchedModel && keyIt != m_providerKeys.end()) {
                SetEnvironmentVariableW(L"ECDI_CORE_KEY", ECDI::UTF8ToWide(keyIt->second).c_str());
                args = "--base-url=" + pc->baseUrl +
                       " --api-format=" + (IsValidApiFormat(pc->apiFormat) ? pc->apiFormat : std::string("openai-chat")) +
                       " --model=" + matchedModel->name +
                       " --provider-id=" + pc->id;
                if (matchedModel->context > 0) {
                    args += " --context=" + std::to_string(matchedModel->context);
                }
                if (matchedModel->maxOutput > 0) {
                    args += " --max-output=" + std::to_string(matchedModel->maxOutput);
                }
                if (!matchedModel->thinkingStyle.empty()) {
                    args += " --thinking-style=" + matchedModel->thinkingStyle;
                }
                if (!matchedModel->thinkingEffort.empty()) {
                    args += " --thinking-effort=" + matchedModel->thinkingEffort;
                }
                s.providerId = pc->id;
                s.modelName = matchedModel->name;
                s.ctxCapacity = matchedModel->context;
                s.contextLimit = matchedModel->context;
            }
        }
    }
    // ★ v7：恢复会话时也带上默认权限模式与只读命令开关（必须在 matchedModel 重写 args 之后补齐）。
    if (args.find("--permission-mode=") == std::string::npos) {
        args += " --permission-mode=" + m_appConfig.permissionMode;
    }
    if (m_appConfig.allowReadOnlyCmds && args.find("--allow-readonly-commands") == std::string::npos) {
        args += " --allow-readonly-commands";
    }
    if (args.find("--orchestrator") == std::string::npos) {
        AppendOrchestratorArgs(args);
    }
    if (!args.empty()) args += " ";
    args += "--resume " + s.sessionId;
    if (!s.workspacePath.empty()) {
        args += " --workspace \"" + s.workspacePath + "\"";
    }

    if (!child->Start(m_options.corePath, args, error)) {
        ECDI::Logger::Log(ECDI::LogLevel::Error,
                          ECDI::UTF8ToWide("ResumeSession Start failed: " + error));
        return false;
    }

    s.child = child.get();
    s.source = std::move(child);
    s.writer = std::make_unique<ProtocolWriter>(*s.source);
    s.originKind = "live";
    s.disconnected = false;
    s.liveEof = false;
    s.protocolIncompatible = false;
    s.waitForAnswer = false;
    s.coreState = "idle";
    s.pendingWorkspaceId.clear();
    s.pendingWorkspaceInitialSync = false;
    s.pendingModelId.clear();
    s.pendingModeId.clear();
    s.queuedMode.clear();
    s.pendingRollbackId.clear();
    s.pendingRollbackTurn = 0;
    s.liveStepFold = m_appConfig.liveStepFold;
    s.nextClientId = std::max(s.nextClientId, s.transcript.MaxClientIdIndex() + 1);
    if (!s.workspacePath.empty()) {
        s.workspaceSyncStarted = true;
        s.workspaceSyncComplete = true;
        s.workspaceStatus = "已由 core 确认";
    }

    if (!s.journal || !s.journal->IsOpen()) {
        s.journal = std::make_unique<SessionStore::JournalWriter>();
        std::string jerr;
        s.journal->Open(SessionStore::JournalPath(s.workspacePath, s.sessionId), jerr);
    }

    InstallWakeHandler(s);
    if (s.child) s.child->RearmWake();
    if (s.writer) s.writer->Hello("0.0.1");
    if (m_options.timed) s.timedAnchor = std::chrono::steady_clock::now();
    if (m_promptBar) {
        m_promptBar->SetReadOnlyMode(false);
    }
    if (m_hud.continueBtn) {
        m_hud.continueBtn->SetVisible(false);
    }
    if (m_window && m_promptBar && m_promptBar->input()) {
        m_window->SetFocusedWidget(m_promptBar->input());
    }
    m_sidebarDirty = true;
    m_hudDirty = true;
    RefreshHud();
    RebuildMemoryList();
    RebuildChangesCard();
    RebuildAgentList();   // ★ v5：代理表随转录一起换（卡片按模型重投影，不retain旧会话的行）
    RebuildBackgroundCard();
    RebuildAgentTabBar();
    SyncPermissionControl();
    RefreshDockedTodoBar();
    RequestRepaint();
    return true;
}

// 切换活动会话（0d）：拆当前视图 → 指向目标会话 → 按目标会话模型重建。
void HarnessApp::SwitchToSession(size_t index) {
    if (index >= m_sessions.size()) return;
    if (index == m_activeIndex && m_sess == m_sessions[index].get()) return;   // 已在该会话

    // ★★ 2026-10-20：临时会话在切走时消失（用户裁决 m09443）。
    //   必须在改 `m_activeIndex` **之前**：此时 `m_sess` 还指着旧会话，
    //   才能判断"旧会话是不是临时的"。
    // ★★ 2026-10-27：但那次摘除会让传进来的 `index` **漂**（它后面的元素整体前移；
    //   若目标本来就是最后一项，`index` 直接越界）。所以先抓住目标对象的指针，
    //   摘完之后按身份重解下标——不再假设 `index` 还有效。
    Session* want = m_sessions[index].get();

    MaybeDeleteTemporarySession();

    // ① 冻结当前活动会话的 timed 时钟（切走 ⇒ 它不该继续"到期"）
    PauseActiveTimedClock();
    // ①b ★ 在**还指着旧会话**时把视图状态同步进旧会话的模型。
    //    顺序要点：RebuildTranscriptView 内部也会 SyncRowViewState，但那时 m_sess
    //    已指向新会话——同步的是新会话的旧行，旧会话的状态就没人管了。眼下不出事
    //    只是因为 ToggleRow/MarkAnswered 每次点击都已写回模型；把正确性押在
    //    "别处恰好也写了"上是本仓最反对的形状，故在这里显式补上。
    SyncRowViewState();
    if (m_sess && m_sess->journalPromoted) {
        SyncSessionMeta(*m_sess);
    }
    // ★★ TODO-06/07：切走前清空旧会话的视图行与句柄——后续 RebuildTranscriptView 会拆掉
    //    m_content 子树，若不清掉旧会话的 rows，非活动会话就会长期滞留悬垂控件指针。
    if (m_sess) {
        ClearSessionView(*m_sess);
    }

    // ② 切换活动指针。m_sess 是全部 200+ 处调用点的"当前会话"锚，
    //    改这一个指针，OnReplayTick/RefreshHud/… 立即指向新会话。
    //    `want` 不是旧 `m_sess`（`index != m_activeIndex`，否则上面已经早返回），
    //    所以它一定没被 MaybeDeleteTemporarySession 摘掉 ⇒ 必然能在表里找到。
    const auto wantIt = std::find_if(
        m_sessions.begin(), m_sessions.end(),
        [want](const std::unique_ptr<Session>& p) { return p.get() == want; });
    if (wantIt == m_sessions.end()) return;
    m_activeIndex = static_cast<size_t>(wantIt - m_sessions.begin());
    m_sess = want;

    // ③ 按新会话的模型重建转录视图（复用 0c 的 RebuildTranscriptView）。
    //    ★ 这正是 0c 存在的全部理由：没有"从模型重建"，切会话就无处安放视图。
    //    传 nullptr ⇒ 按 timeline 正向重建（不是负对照）。
    //    ★ 顺带清掉与旧会话绑定的渲染缓存：环色档位（否则新会话首帧可能不重绘）。
    m_ctxRingLevel = -1;
    m_inspectorLayoutDirty = true;
    m_lastModelChipMaxW = -1;
    RebuildTranscriptView();

    // ④ 恢复新会话的 timed 时钟（补偿它被冻结的墙上时间）
    ResumeSessionTimedClock(*m_sess);

    // ⑤ HUD / 进度 / 使能全部跟着新会话刷新
    // ★ Step 1：活动项变了 ⇒ 侧栏的选中态也变了。同样只置脏、不在这里重建
    //   （本函数可能从行点击的回调里进来，那时拆列表 = 拆掉正在执行回调的那个 Button）。
    m_focusedAgentId.clear();
    m_focusedAgentPulse = 0;
    m_pendingRollbackConfirmTurn = 0;
    m_pendingForceRollbackTurn = 0;
    if (m_previewOpen && (m_previewMode == PreviewMode::Diff || m_previewMode == PreviewMode::JobTranscript)) {
        SetPreviewVisible(false);
    }
    m_sidebarDirty = true;
    m_hudDirty = true;
    RefreshHud();
    RebuildMemoryList();
    RebuildChangesCard();
    RebuildAgentList();   // ★ v5：代理表随转录一起换（卡片按模型重投影，不retain旧会话的行）
    RebuildBackgroundCard();
    RebuildAgentTabBar();
    SyncPermissionControl();
    RefreshDockedTodoBar();
    RequestRepaint();
}

std::unique_ptr<ECDI::Widget> HarnessApp::BuildSessionRow(size_t index, bool active) {
    // ★ 纯函数：只读 m_sessions[index] 与传入的 active，不写任何成员。
    auto row = std::make_unique<ECDI::Button>();
    const Session* session = m_sessions[index].get();
    // ★★ 2026-10-20：归档。非归档行有「↓」(归档) + 「×」(删除)；
    //   归档行有「↩」(恢复) + 「×」(删除，若 canDelete)。
    const bool canDelete = (m_sessions.size() > 1) || (!m_workspaces.empty() && !m_options.sidebarProbe);
    const bool isArchived = session->archived;

    // 选中态 = 三种视觉同时变（底色/圆点/文字色），但**只有文字色可读回**：
    //   ECDI 的 Button/Panel 都没有 style getter（`Button::SetStyle` 只写不读），
    //   所以探针要靠 `Label::GetTextColor()` 判"这一行是不是选中项"。
    //   ⇒ 文字色不是纯装饰，它同时承担**读数**职责，改配色时别把它改没了。
    const int curRowW = m_hud.sessList ? SidebarRowW(m_hud.sessList->GetWidth()) : kSidebarRowW;
    row->SetSize(curRowW, kSidebarRowH);
    row->SetStyle(ECDI::ButtonStyleOverride{
        .background = active ? kUserBg : kPanel2,
        .border = active ? kUserBorder : kLine,
        .borderWidth = 1.0f,
        .cornerRadius = 8.0f,
        .textAlignment = ECDI::TextAlignment::Left,   // 行根不带文字，显式给值防依赖零值
        .foreground = active ? kAccentInk : kDarkInk});

    if (active) {
        // Fluent 2 侧栏选中态 3px 强调竖条（docs/design-system.md §8 Step 2）
        // 禁用命中，避免抢走整行 Button 的 hover/click。
        auto indicator = std::make_unique<ECDI::Panel>();
        constexpr int kIndicatorW = 3;
        constexpr int kIndicatorH = 18;
        indicator->SetSize(kIndicatorW, kIndicatorH);
        indicator->SetPosition(2, (kSidebarRowH - kIndicatorH) / 2);
        indicator->SetStyle(ECDI::PanelStyleOverride{
            .background = harness::kDarkAccent,
            .cornerRadius = 1.5f,
            .borderWidth = 0.0f});
        indicator->SetEnabled(false);
        row->AddChild(std::move(indicator));
    }

    auto dot = uikit::Dot(7, active ? harness::kDarkAccent : kLine);
    // ★ 2026-11-01：与 `uikit::DotCell` 同一条规则——按行居中后再下移
    //   `kTextInkDy`（行盒中线比墨迹中线高 2px，实测）。
    dot->SetPosition(10, (kSidebarRowH - 7) / 2 + uikit::kTextInkDy);
    row->AddChild(std::move(dot));

    // 名称 = `Session::label`（「会话 N」/ 夹具名 /「xxx (live)」）。
    // ★ 不做截断：文本原样进控件，探针才能拿它跟模型逐字比对（A==B 判据）；
    //   装不下的部分由渲染层的控件矩形裁剪（视觉上是截断，数据上没有）。
    // ★ 宽度随「有没有 ×」变：`×` 占 18 + 右边距 6 ⇒ 有删除钮时名称只能到 104，
    //   没有时（只剩一个会话）可以一直铺到行右边距。写死 104 会让单会话下的
    //   `demo-session.jsonl` 尾部被裁掉一个字符——**探针读文字读不到这件事**
    //   （`GetText()` 返回完整文本，裁剪发生在绘制层），只能靠截图发现。
    // ★ 宽度随「有没有按钮」变：两个按钮占 20+18+6=44 ⇒ 名称到 90；
    //   一个按钮占 18+6=24 ⇒ 名称到 110；无按钮 ⇒ 铺到行右边距。
    const int nameW = (canDelete || isArchived)
        ? ((canDelete && !isArchived) || (isArchived && canDelete) ? (curRowW - 69) : (curRowW - 49))
        : (curRowW - 25);
    std::string rowLabel = session->label.empty() ? "会话" : session->label;
    if (session->originKind == "journal") {
        rowLabel += " [只读]";
    }
    auto name = uikit::Label(rowLabel,
                             nameW, 16,
                             active ? kAccentInk : (session->originKind == "journal" ? kDarkMuted : kDarkInk),
                             harness::kFontSmall);
    // ★ 2026-11-01：居中按行盒高算（同 AppHistory）——否则与行首圆点错位 2px。
    name->SetPosition(23, (kSidebarRowH - uikit::LineBox(harness::kFontSmall)) / 2);
    // ★ 名称标签禁用 ⇒ 它**不参与命中**（`Widget::HitTest` 的 `!IsEnabled()` 早退，
    //   `Widget.cpp:321`），鼠标落点直接归行根 Button。两个后果都是想要的：
    //   ① 行根的 hover/press 视觉真的会亮（若 Label 抢了命中，`UpdateHoverState`
    //      只通知 Label，祖先收不到 `OnMouseEnter` ⇒ 整行点上去毫无反馈）；
    //   ② 探针/自动化点"行中心"时命中的一定是行根，读数不依赖文本是否恰好被点中。
    //   ★ `IsEnabled` 全库只 gate 命中 / 焦点收集 / 键派发，**无任何绘制消费者**
    //     （`Widget.h:197`）⇒ 禁用不会让文字变灰，视觉零变化。
    name->SetEnabled(false);
    row->AddChild(std::move(name));

    // ★★ 2026-10-20：归档行的按钮布局。
    //   非归档 + canDelete：「↓」(归档) 在 x=114，「×」(删除) 在 x=134。
    //   归档 + canDelete：「↩」(恢复) 在 x=114，「×」(删除) 在 x=134。
    //   归档 + !canDelete：「↩」(恢复) 在 x=134（唯一按钮）。
    if (isArchived) {
        auto restore = std::make_unique<ECDI::Button>("↩");
        restore->SetSize(18, 18);
        const int restoreX = canDelete ? (curRowW - 44) : (curRowW - 24);
        restore->SetPosition(restoreX, (kSidebarRowH - 18) / 2);
        restore->SetFont(harness::SansFont(harness::kFontSmall));
        restore->SetStyle(ECDI::ButtonStyleOverride{
            .background = ECDI::Color::FromRGBA8(0, 0, 0, 0),
            .borderWidth = 0.0f,
            .cornerRadius = 4.0f,
            .pressedBackground = kLine,
            .hoverBackground = kLine,
            .textAlignment = ECDI::TextAlignment::Center,
            .foreground = kDarkMuted});
        restore->SetOnClick([this, session] {
            for (size_t i = 0; i < m_sessions.size(); ++i) {
                if (m_sessions[i].get() == session) {
                    RestoreSessionAt(i);
                    break;
                }
            }
        });
        row->AddChild(std::move(restore));
    } else if (canDelete) {
        auto archive = std::make_unique<ECDI::Button>("↓");
        archive->SetSize(18, 18);
        archive->SetPosition(curRowW - 44, (kSidebarRowH - 18) / 2);
        archive->SetFont(harness::SansFont(harness::kFontSmall));
        archive->SetStyle(ECDI::ButtonStyleOverride{
            .background = ECDI::Color::FromRGBA8(0, 0, 0, 0),
            .borderWidth = 0.0f,
            .cornerRadius = 4.0f,
            .pressedBackground = kLine,
            .hoverBackground = kLine,
            .textAlignment = ECDI::TextAlignment::Center,
            .foreground = kDarkMuted});
        archive->SetOnClick([this, session] {
            for (size_t i = 0; i < m_sessions.size(); ++i) {
                if (m_sessions[i].get() == session) {
                    ArchiveSessionAt(i);
                    break;
                }
            }
        });
        row->AddChild(std::move(archive));
    }

    if (canDelete) {
        // ★ `×`(U+00D7) 是 symcand 实测两主题都有字形的少数符号之一
        //   （`✕`(U+2715)/`✖` 在浅色 YaHei 缺字形 ⇒ 会画成空白）。
        auto del = std::make_unique<ECDI::Button>("×");
        del->SetSize(18, 18);
        del->SetPosition(curRowW - 24, (kSidebarRowH - 18) / 2);
        del->SetFont(harness::SansFont(harness::kFontSmall));
        del->SetStyle(ECDI::ButtonStyleOverride{
            .background = ECDI::Color::FromRGBA8(0, 0, 0, 0),
            .borderWidth = 0.0f,
            .cornerRadius = 4.0f,
            .pressedBackground = kLine,
            .hoverBackground = kLine,
            .textAlignment = ECDI::TextAlignment::Center,
            .foreground = kDarkMuted});
        // ★ 捕获的是**会话身份**（Session*），不是 index：删除会让下标整体前移，
        //   捕获下标的行会"点了第 2 行却删掉第 3 个会话"。指针由 unique_ptr 持有、
        //   从不搬动 ⇒ 点击时现查下标才是对的（查不到就什么都不做，见下）。
        del->SetOnClick([this, session] {
            for (size_t i = 0; i < m_sessions.size(); ++i) {
                if (m_sessions[i].get() == session) {
                    DeleteSessionAt(i);
                    break;
                }
            }
        });
        row->AddChild(std::move(del));
    }

    // 整行点击 = 切到该会话（非归档）或恢复（归档）。先按身份查表再解引用，避免删除后悬垂读。
    row->SetOnClick([this, session] {
        for (size_t i = 0; i < m_sessions.size(); ++i) {
            if (m_sessions[i].get() == session) {
                if (m_sessions[i]->archived) {
                    RestoreSessionAt(i);
                } else {
                    SwitchToSession(i);
                }
                break;
            }
        }
    });
    return row;
}

// ★★ 2026-10-20：工作区分组标题行。
//   两种行长得不一样，但**只差在尺寸与颜色**，不需新控件类型：
//   `SnapshotSessionList` 靠“行根是不是 Button”区分两类行（第 5 段 `kind`）。
std::unique_ptr<ECDI::Widget> HarnessApp::BuildSessionGroupRow(const std::string& title,
                                                               const std::string& workspaceId) {
    const int curRowW = m_hud.sessList ? SidebarRowW(m_hud.sessList->GetWidth()) : kSidebarRowW;
    auto row = std::make_unique<ECDI::Panel>();
    row->SetSize(curRowW, kSidebarGroupH);
    // 透明底 + 无边框：标题是分隔，不是按钮。透明度用 alpha=0（与 `×` 子钮同一手法）。
    row->SetStyle(ECDI::PanelStyleOverride{.background = ECDI::Color::FromRGBA8(0, 0, 0, 0),
                                           .cornerRadius = 0.0f,
                                           .borderWidth = 0.0f});

    // 标题文字 = 工作区路径（= core 回显的规范化结果，不是 GUI 自己拼的）。
    //   ★ 用 Mono 字体：路径里的 `l/1/I`、`O/0` 必须一眼可分，否则两个相似路径的
    //     工作区分组在屏幕上就等于同一行（这正是“按工作区区分”要解决的那个问题）。
    //   ★★ 必须**自己**做中间省略（`ElideMiddleByCodepoints`）：`ECDI::Label` 对超宽
    //     文本是**尾部丢弃**——截图实测 `D:/Project/ECDI_fake_harness` 被画成
    //     `D:/Project/ECDI_fake_harn`（少了 3 个字），而两个工作区的差异几乎总在叶子段。
    //     尾部一丢，“按工作区区分”就退化成“按前缀区分”：两个都在 `D:/Project/` 下的
    //     工作区在屏幕上会是同一行。把省略放在中间，尾部至少保留叶子段。
    if (!workspaceId.empty()) {
        const Workspace* ws = WorkspaceById(workspaceId);
        const bool collapsed = ws && ws->collapsed;
        auto toggle = std::make_unique<ECDI::Button>(
            collapsed ? "\xE2\x80\xBA" : "\xEF\xB9\x80");
        toggle->SetSize(curRowW - 30, kSidebarGroupH);
        toggle->SetPosition(0, 0);
        toggle->SetFont(harness::SansFont(harness::kFontMicro));
        toggle->SetStyle(ECDI::ButtonStyleOverride{
            .background = ECDI::Color::FromRGBA8(0, 0, 0, 0),
            .borderWidth = 0.0f,
            .cornerRadius = 4.0f,
            .pressedBackground = kLine,
            .hoverBackground = kLine,
            .textAlignment = ECDI::TextAlignment::Left,
            .foreground = kDarkMuted});
        toggle->SetOnClick([this, workspaceId] {
            ToggleWorkspaceCollapsed(workspaceId);
        });
        row->AddChild(std::move(toggle));
    }

    // ★ 有工作区按钮时标题宽度让出右侧「＋」「×」两钮（30px）与左侧折叠箭头（10px）。
    const int labelW = workspaceId.empty() ? (curRowW - 8) : (curRowW - 40);
    // ★★ 省略预算 = 实测校准（修法 D，DPI 可移植）：预算天然跟着 labelW 走——
    //   有按钮时可用宽自动收缩，不再需要手工 −1 补丁。
    const size_t elideCp = ElideBudgetCp(labelW);
    const std::string shown = ElideMiddleByCodepoints(title, elideCp);
    auto label = uikit::Label(shown, labelW, kSidebarGroupH - 4, kDarkMuted,
                              harness::kFontMicro, true);
    label->SetPosition(workspaceId.empty() ? 8 : 10, 2);
    // 禁用：标题不参与命中（点击文字区域直接穿透到底下的折叠切换 Button）。
    label->SetEnabled(false);
    row->AddChild(std::move(label));

    // ★★ 「＋」按钮（拉起该工作区的临时会话，m09443）与「×」按钮（移除该工作区，保留 .ecdi）。
    //   行根是 Panel（`ContainsPoint` 恒 false）⇒ 子 Button 各自独立命中。
    //   回调捕获 workspaceId（稳定字符串），不捕获下标。
    if (!workspaceId.empty()) {
        auto plus = std::make_unique<ECDI::Button>();
        plus->SetText("＋");
        plus->SetSize(15, 16);
        plus->SetPosition(curRowW - 30, (kSidebarGroupH - 16) / 2);
        plus->SetFont(harness::SansFont(harness::kFontSmall));
        plus->SetStyle(ECDI::ButtonStyleOverride{
            .background = ECDI::Color::FromRGBA8(0, 0, 0, 0),
            .borderWidth = 0.0f,
            .cornerRadius = 4.0f,
            .pressedBackground = kLine,
            .hoverBackground = kLine,
            .textAlignment = ECDI::TextAlignment::Center,
            .foreground = kDarkMuted});
        plus->SetOnClick([this, workspaceId] {
            NewTemporarySession(workspaceId);
        });
        row->AddChild(std::move(plus));

        auto delWs = std::make_unique<ECDI::Button>();
        delWs->SetText("×");
        delWs->SetSize(15, 16);
        delWs->SetPosition(curRowW - 15, (kSidebarGroupH - 16) / 2);
        delWs->SetFont(harness::SansFont(harness::kFontSmall));
        delWs->SetStyle(ECDI::ButtonStyleOverride{
            .background = ECDI::Color::FromRGBA8(0, 0, 0, 0),
            .borderWidth = 0.0f,
            .cornerRadius = 4.0f,
            .pressedBackground = kLine,
            .hoverBackground = kLine,
            .textAlignment = ECDI::TextAlignment::Center,
            .foreground = kDarkMuted});
        delWs->SetOnClick([this, workspaceId] {
            RemoveWorkspace(workspaceId);
        });
        row->AddChild(std::move(delWs));
    }
    return row;
}

std::vector<size_t> HarnessApp::GroupTitlesForDisplay() const {
    std::vector<size_t> order;
    order.reserve(m_workspaces.size());
    // 创建序 = `m_workspaces` 下标序（只追加、不删、不重排）；显示序 = 它的逆序。
    //   `rbegin/rend` 而不是 `std::sort`：排序需要一个键，而这里根本没有键——
    //   唯一的规则就是“后建在上”，那就是逆序本身。
    for (auto it = m_workspaces.rbegin(); it != m_workspaces.rend(); ++it) {
        order.push_back(static_cast<size_t>(m_workspaces.rend() - it - 1));
    }
    return order;
}

void HarnessApp::RebuildSessionList(const std::vector<size_t>* orderOverride) {
    if (!m_hud.sessList) return;
    ECDI::Widget& content = m_hud.sessList->GetContentView();

    // ★ 与 RebuildTranscriptView 同一条纪律：拆干净再装，不做增量比对。
    //   `RemoveChild` 会先 `ForgetSubtree` 注销焦点/捕获/hover 再交回所有权
    //   （`Widget.cpp` RemoveChild），故这里不需要手工清理状态。
    while (content.GetChildCount() > 0) {
        content.RemoveChild(content.GetChildAt(0));
    }

    const size_t n = m_sessions.size();
    // ★★ 2026-10-20：行高不再统一（分组标题 `kSidebarGroupH`=18、会话行 `kSidebarRowH`=28）
    //   ⇒ 位置只能逐行累加。再用「下标 × 步进」会把标题按会话行高排，越往下偏得越多。
    int y = 0;
    int lastGap = 0;
    auto place = [&](std::unique_ptr<ECDI::Widget> row, int h) {
        row->SetPosition(0, y);
        content.AddChild(std::move(row));
        y += h + kSidebarRowGap;
        lastGap = kSidebarRowGap;
    };
    // ★ 2026-11-03：分组标题 = 段界 ⇒ 标题前压一段 `kSidebarGroupGap`（首行除外，
    //   列表顶不留空）。收起态的"标题连排"与展开态的"组尾会话 → 下一组标题"
    //   都吃这一段；"标题 → 自己第一个会话"仍是 6px——同组紧、分组松，层级才对。
    auto placeGroup = [&](std::unique_ptr<ECDI::Widget> row) {
        if (y > 0) y += kSidebarGroupGap;
        place(std::move(row), kSidebarGroupH);
    };

    if (m_workspaces.empty()) {
        // ★ 一个工作区都没有 ⇒ **平铺**，与分组功能出现之前逐字节同形。
        //   为什么不画一个“未归属工作区”标题凑数：没有工作区实体时那行标题只是
        //   在给“什么都没有”起名字，纯装饰；何况回放会话**永远不会**有工作区
        //   （`MaybeStartWorkspaceSync` 首行 `!writer` 就 return），给它们编一个
        //   “未归属”分组等于在界面上宣告一个不存在的关系。
        for (size_t i = 0; i < n; ++i) {
            size_t idx = i;
            if (orderOverride) {
                if (orderOverride->size() != n) break;   // 形状不对就不画（探针会给同长度）
                idx = (*orderOverride)[i];
                if (idx >= n) break;
            }
            if (m_sessions[idx]->archived) continue;  // ★★ 归档会话不进主列表
            const bool active = (idx == m_activeIndex);
            place(BuildSessionRow(idx, active), kSidebarRowH);
        }
    } else {
        // ★ 分组：标题按**创建序逆序**（后建在上，用户裁决 m08553），组内会话按
        //   `m_sessions` 序（创建序正序）。两个方向都是固定的，不按“最近使用”重排——
        //   任何动态排序都会让同一个工作区在两次刷新之间换位置，用户会以为它是两个。
        //   ★ 分组模式下 `orderOverride` **不生效**：它表达的是“会话次序”，
        //     而分组结构下会话次序由“属于哪个组”决定。分组模式的负对照改用
        //     “换工作区路径”（见 `RunSidebarProbe` ⑬），只改一个自变量。
        std::vector<bool> shown(n, false);
        for (size_t wi : GroupTitlesForDisplay()) {
            const Workspace& ws = *m_workspaces[wi];
            const std::string title = ws.unavailable ? (ws.path + " [不可用]") : ws.path;
            placeGroup(BuildSessionGroupRow(title, ws.id));
            for (size_t i = 0; i < n; ++i) {
                if (m_sessions[i]->workspaceId != ws.id) continue;
                shown[i] = true;
                if (m_sessions[i]->archived || ws.collapsed) continue;  // ★★ 归档或分组收起时不显示会话行
                place(BuildSessionRow(i, i == m_activeIndex), kSidebarRowH);
            }
        }
        bool anyOrphan = false;
        for (size_t i = 0; i < n; ++i) {
            if (!shown[i] && !m_sessions[i]->archived) { anyOrphan = true; break; }
        }
        if (anyOrphan) {
            // ★ 外键指向一个不存在的工作区也落在这里（`WorkspaceById` 返回 nullptr 时
            //   就是这么处理的，两处口径一致）：宁可显示“未归属”，也不能把它悄悄
            //   塞进第一个工作区——那会把归错桶伪装成正常。
            placeGroup(BuildSessionGroupRow("未归属工作区", std::string()));
            for (size_t i = 0; i < n; ++i) {
                if (shown[i] || m_sessions[i]->archived) continue;
                place(BuildSessionRow(i, i == m_activeIndex), kSidebarRowH);
            }
        }
    }

    // ★★ 2026-10-20：「归档」区。有归档会话时才画标题 + 行。
    //   归档会话留在 m_sessions 原位（下标不动），只是从主列表隐藏、移到这里。
    //   行用 BuildSessionRow（archived=true 分支画「↩」+「×」）。
    {
        bool anyArchived = false;
        for (size_t i = 0; i < n; ++i) {
            if (m_sessions[i]->archived) { anyArchived = true; break; }
        }
        if (anyArchived) {
            placeGroup(BuildSessionGroupRow("归档", std::string()));
            for (size_t i = 0; i < n; ++i) {
                if (!m_sessions[i]->archived) continue;
                place(BuildSessionRow(i, false), kSidebarRowH);
            }
        }
    }
    const int totalH = y > 0 ? y - lastGap : 0;
    // 高度上限按"会话行"折算成像素：分组标题不算一行（它是分隔，不是条目），
    //   否则两个工作区就会把可见区吃掉一半。
    // ★★ 2026-11-03（用户反馈「侧栏紧凑」）：可见行数从固定 4 改**按窗口高度分级**
    //   （4 → 10）。下限仍是 `kSidebarMaxRows`（客户区 ≤700 时逐位不变）。
    //   ★ 预算来源（Theme.h `kSidebarPad` 实测）：客户区 700 时底部 spring 只剩 30px，
    //     且 slack 随高度增长率 ≈ 0.91 px/px ⇒ 每多显示一行需要 ≈stride/0.91 的
    //     额外客户区高，30px 底线才不会被吃掉。台阶随 stride 走：36px 时取 40；
    //     2026-11-03 行高加到 34（stride 40）⇒ 台阶 40/0.91 ≈ 44px。
    //   ★ 只在**重建时**结算（本函数）：纯拖高窗口不立即加行（列表高由 SetSize 定），
    //     下一次重建（切会话 / 新建删除 / 换主题 / 拖侧栏宽 / 切模式）即重算。
    //   ★ 探针零扰动：`--sidebar-probe`/`--sidebarGeom` 断的是「建了哪些行 + 行高 +
    //     行宽」，不钉视口高度；且探针跑在固定窗口高下，读数确定。
    const int rootH = m_window ? static_cast<int>(m_window->GetRootWidget().GetHeight()) : 0;
    int maxRows = std::min(10, kSidebarMaxRows + std::max(0, (rootH - 700) / 44));
    if (rootH > 0 && rootH < 540) {
        maxRows = 1;
    } else if (rootH > 0 && rootH < 640) {
        maxRows = std::min(maxRows, 2);
    }
    const int visibleH = std::min(totalH, maxRows * (kSidebarRowH + kSidebarRowGap)
                                              - kSidebarRowGap);
    // ★ 先 SetSize（决定 viewport）再 SetContentExtent（决定要不要出条）：
    //   反过来的话第一帧会按旧 viewport 判一次"不需要滚动条"，出条后行宽被挤。
    const int listW = m_hud.sessList ? std::max(kSidebarListW, m_hud.sessList->GetWidth()) : kSidebarListW;
    const int curRowW = SidebarRowW(listW);
    m_hud.sessList->SetSize(listW, std::max(visibleH, kSidebarRowH));
    m_hud.sessList->SetContentExtent(curRowW, std::max(totalH, kSidebarRowH));
    m_hud.sessList->SetContentOffset(0, m_hud.sessList->GetScrollOffsetY());

    // 列表高度是**变**的（会话越多越高，到 4 行封顶）⇒ 侧栏那条 VerticalLayout
    // 必须重排一次，否则下面的「项目」段还停在旧位置。
    if (ECDI::Widget* parent = m_hud.sessList->GetParent()) parent->Arrange();
}

std::vector<std::string> HarnessApp::SnapshotSessionList() const {
    std::vector<std::string> out;
    if (!m_hud.sessList) return out;
    const ECDI::Widget& content = m_hud.sessList->GetContentView();
    for (size_t i = 0; i < content.GetChildCount(); ++i) {
        const ECDI::Widget* row = content.GetChildAt(i);
        if (row == nullptr) continue;
        std::string name;
        std::string selected = "0";
        size_t buttons = 0;
        for (size_t c = 0; c < row->GetChildCount(); ++c) {
            const ECDI::Widget* child = row->GetChildAt(c);
            if (dynamic_cast<const ECDI::Button*>(child)) ++buttons;
            if (const auto* lbl = dynamic_cast<const ECDI::Label*>(child)) {
                // 第一个 Label 就是名称（圆点是 Panel、`×` 是 Button，都不满足本分支）
                if (name.empty()) {
                    name = lbl->GetText();
                    selected = (lbl->GetTextColor() == kAccentInk) ? "1" : "0";
                }
            }
        }
        // 字段序：名称 · 选中 · 行内按钮数（×）· 行矩形 · ★行类（kind）。
        // 行矩形也算视图的一部分：「画了几行」和「画在哪」都能被抓出来。
        // ★★ 2026-10-20：`kind` **只能追加在尾部**。若插在中间，所有历史读数会在
        //   字段位上静默串味（旧日志把 geometry 当 kind 读，不报错但全错）。
        //   判据来源 = 行根类型：会话行是 Button（`Panel::ContainsPoint` 恒 false，
        //   可点行的根只能是 Button），分组标题行是 Panel。这就是两类行在视图层的
        //   唯一区别，不靠尺寸（尺寸会随主题变）。
        char geo[64];
        std::snprintf(geo, sizeof(geo), "%d,%d,%d,%d", row->GetX(), row->GetY(),
                      row->GetWidth(), row->GetHeight());
        const char* kind = dynamic_cast<const ECDI::Button*>(row) ? "session" : "group";
        out.push_back(name + '\x1f' + selected + '\x1f' + std::to_string(buttons) + '\x1f'
                      + geo + '\x1f' + kind);
    }
    return out;
}

HarnessApp::SidebarCompare HarnessApp::CompareSessionList(
    const std::vector<std::string>& before, const std::vector<std::string>& after) const {
    static const char* kFieldName[] = {"name", "selected", "buttons", "geometry", "kind"};
    SidebarCompare cmp;
    if (before.size() != after.size()) {
        cmp.matched = false;
        cmp.firstDivergence = "rowCount " + std::to_string(before.size()) + " -> "
                              + std::to_string(after.size());
        return cmp;
    }
    for (size_t i = 0; i < before.size(); ++i) {
        if (before[i] == after[i]) continue;
        cmp.matched = false;
        // 逐字段定位第一处差异（与转录区 CompareRows 同款可读性：别只报"不一样"）
        auto split = [](const std::string& s) {
            std::vector<std::string> parts;
            std::string cur;
            for (char ch : s) {
                if (ch == '\x1f') { parts.push_back(cur); cur.clear(); }
                else cur.push_back(ch);
            }
            parts.push_back(cur);
            return parts;
        };
        const std::vector<std::string> a = split(before[i]);
        const std::vector<std::string> b = split(after[i]);
        std::string detail = "row " + std::to_string(i);
        // 段落数必须与 `kFieldName` 同长：写死 4 会让新增的 `kind` 永远不参与比对，
        //   跟“没加”一样（而且不报错）。
        constexpr size_t kFieldCount = sizeof(kFieldName) / sizeof(kFieldName[0]);
        for (size_t f = 0; f < a.size() && f < b.size() && f < kFieldCount; ++f) {
            if (a[f] == b[f]) continue;
            detail += std::string(" ") + kFieldName[f] + " [" + a[f] + "] -> [" + b[f] + "]";
            break;
        }
        cmp.firstDivergence = detail;
        return cmp;
    }
    return cmp;
}

bool HarnessApp::SwitchToSessionByPtr(const Session* target) {
    if (target == nullptr) return false;
    for (size_t i = 0; i < m_sessions.size(); ++i) {
        // ★ 只比地址、不解引用：这一行可能在会话刚被删掉、列表还没重建的那一帧里
        //   被点到（时序见 RebuildSessionList 头注的 UAF 段），此时 target 已悬垂，
        //   任何解引用都是 UB；比地址是安全的，查不到就什么都不做。
        if (m_sessions[i].get() == target) {
            SwitchToSession(i);
            return true;
        }
    }
    return false;
}

bool HarnessApp::DeleteSessionAt(size_t index) {
    if (index >= m_sessions.size()) return false;
    // ★ 禁止删到零会话：`m_sess` 变空指针会让全仓 200+ 处 `m_sess->` 解引用崩溃。
    //   无工作区或回放探针（single-session 判据）下仅 1 个会话时直接拒绝；
    //   有工作区的实际使用下，若删的是最后 1 个会话，先拉起一个新会话顶替再删它。
    if (m_sessions.size() <= 1) {
        if (m_workspaces.empty() || m_options.sidebarProbe) return false;
    }

    Session* target = m_sessions[index].get();
    if (!m_forceCloseConfirmed && !m_options.HasAnyProbe() && DescribeSessionBusy(*target).IsBusy()) {
        OpenCloseConfirmOverlay(CloseConfirmKind::Session, target);
        return false;
    }
    m_forceCloseConfirmed = false;
    const std::string targetWsId = target->workspaceId;
    std::string targetWsPath = target->workspacePath;
    if (targetWsPath.empty() && !targetWsId.empty()) {
        if (const Workspace* ws = WorkspaceById(targetWsId)) {
            targetWsPath = ws->path;
        }
    }
    const std::string targetSessionId = target->sessionId;

    if (m_sessions.size() == 1) {
        target->temporary = false;
        if (!m_options.corePath.empty() && !targetWsId.empty()) {
            NewTemporarySession(targetWsId);
        } else {
            NewSession();
        }
        if (m_sessions.size() <= 1) {
            auto fallback = std::make_unique<Session>();
            fallback->label = "会话 1";
            fallback->originKind = "new";
            if (Workspace* ws = WorkspaceById(targetWsId)) {
                AssignSessionWorkspace(*fallback, ws);
                fallback->workspacePath = ws->path;
            }
            m_sessions.push_back(std::move(fallback));
            SwitchToSession(m_sessions.size() - 1);
        }
    } else if (index == m_activeIndex) {
        // ★★ 顺序不能换：先把活动指针挪到邻居（SwitchToSession 内部会
        //    SyncRowViewState → 重建转录区 → 完成切换），**之后**才 erase。
        //    反过来的话，`SwitchToSession` 会在旧 Session 已被销毁的情况下
        //    去读它的 rows/timeline（那里存的是裸指针）⇒ UAF。
        const size_t neighbor = (index + 1 < m_sessions.size()) ? index + 1 : index - 1;
        SwitchToSession(neighbor);
    }

    // ★★ 2026-10-27：删的是「当前活动的**临时**会话」时，上面那次 SwitchToSession
    //   里的 MaybeDeleteTemporarySession 已经把 `target` 自己摘掉了（临时会话切走即消失）
    //   ⇒ 进来时的 `index` 这时指向的是**另一个会话**（表短了 1）或干脆是 `end()`。
    //   按下标继续 erase 会删错一个会话；表被清空后 `size() - 1` 下溢成 SIZE_MAX，
    //   下一行 `m_sessions[SIZE_MAX]` 就是 0xC0000005。⇒ 一律按**对象身份**找，
    //   找不到就说明已经删过了，什么都不做（用户点的 × 已经生效，不该再动别人）。
    //   取证：`.scratch/_repro_tempdel3.py` 七条 live 序列，修前 5 条 0xC0000005，修后 0 条。
    const auto it = std::find_if(m_sessions.begin(), m_sessions.end(),
                                 [target](const std::unique_ptr<Session>& p) { return p.get() == target; });
    if (it != m_sessions.end()) {
        // ★★ 先关闭日志写入流与子进程并析构 Session，释放 Windows 文件句柄后再删磁盘四件套
        if ((*it)->journal) (*it)->journal->Close();
        if ((*it)->child) (*it)->child->Stop();
        m_sessions.erase(it);
    }
    if (!targetWsPath.empty() && !targetSessionId.empty()) {
        std::string delErr;
        SessionStore::DeleteSession(targetWsPath, targetSessionId, delErr);
    }

    // 活动下标同样按身份重取：`m_sess` 一定还在这张表里（切换后指向邻居，或者本来就没切），
    // 而 erase + MaybeDelete 一共可能前移一次，±1 算术扛不住两次变动。
    for (size_t i = 0; i < m_sessions.size(); ++i) {
        if (m_sessions[i].get() == m_sess) {
            m_activeIndex = i;
            break;
        }
    }

    // ★ 不在事件派发栈上拆树（见本段头注的 UAF 段）：只置脏，重建交给下一个 tick。
    m_sidebarDirty = true;
    m_hudDirty = true;
    RequestRepaint();
    return true;
}

// ★★ 2026-10-20：归档 / 恢复（m00001 第 6 步残留）。
//   归档 = 「不活动但可打开且不占资源」。会话留在 m_sessions 原位（下标不动），
//   只是从侧栏主列表隐藏、移到「归档」区。
bool HarnessApp::ArchiveSessionAt(size_t index) {
    if (index >= m_sessions.size()) return false;
    Session* target = m_sessions[index].get();
    if (target->archived) return false;  // 已归档，不重复操作

    const bool archivingActive = (index == m_activeIndex);
    if (archivingActive) {
        // ★ 归档活动会话 ⇒ 先切到邻居（同 DeleteSessionAt 的纪律）。
        //   邻居必须是**非归档**的：切到一个归档会话会让活动指针指向
        //   一个不在主列表里的会话，HUD 会显示用户看不到的东西。
        size_t neighbor = static_cast<size_t>(-1);
        for (size_t i = index + 1; i < m_sessions.size(); ++i) {
            if (!m_sessions[i]->archived) { neighbor = i; break; }
        }
        if (neighbor == static_cast<size_t>(-1)) {
            for (size_t i = 0; i < index; ++i) {
                if (!m_sessions[i]->archived) { neighbor = i; break; }
            }
        }
        if (neighbor == static_cast<size_t>(-1)) {
            // ★ 所有其他会话都已归档 ⇒ 不能归档最后一个可见会话。
            //   理由同「禁删到零会话」：活动指针必须指向一个用户能看见的会话。
            return false;
        }
        // ★ 若被归档的是临时会话，先取消临时标志：否则 SwitchToSession 里的
        //   MaybeDeleteTemporarySession 会把它**删掉**而不是归档。
        target->temporary = false;
        SwitchToSession(neighbor);
    }

    target->archived = true;
    target->meta.archived = true;
    SyncSessionMeta(*target);
    m_sidebarDirty = true;
    m_hudDirty = true;
    RequestRepaint();
    return true;
}

bool HarnessApp::RestoreSessionAt(size_t index) {
    if (index >= m_sessions.size()) return false;
    Session* target = m_sessions[index].get();
    if (!target->archived) return false;  // 未归档，不重复操作

    target->archived = false;
    target->meta.archived = false;
    SyncSessionMeta(*target);
    // ★ 恢复 = 取消归档 + 切到它（用户点「↩」的心智模型是「打开它」）。
    SwitchToSession(index);
    m_sidebarDirty = true;
    m_hudDirty = true;
    RequestRepaint();
    return true;
}
