// ============================================================
// 工作区协商与提示词提交（协议 §7 / §8）
// ------------------------------------------------------------
// 为什么单独一个文件：工作区是**协议状态机**的一段——core 请求 → 用户选目录
//   → 回 workspace → 拿到 workspaceCap 才允许写盘。它与「谁在建控件」无关，
//   只做状态迁移与消息投递；把这段留在 App.cpp 里，改 tick 时要跨过它。
// ★ 纪律：这里的每个函数都**不碰控件树**（唯一的例外是 ChooseWorkspaceFolder
//   弹系统对话框）。建行/建控件属于 1d 的转录与 HUD。
// ★ 2026-10-25：从 App.cpp 切出（Stage 1c）。函数体逐字节相同。
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "ChildSource.h"
#include "ThemeUsing.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <ShlObj.h>     // SHBrowseForFolderW（选工作区目录）
#include <objbase.h>
#ifdef DrawText
#undef DrawText
#endif

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

// 跨 TU 共享符号（定义见 PathUtil.cpp）
using harness::internal::PathToUtf8;
using harness::internal::Utf8FromWidePath;

namespace harness {
namespace internal {

FolderPickResult BrowseForFolderPath(const wchar_t* title, std::string& outPath) {
    BROWSEINFOW browse{};
    browse.lpszTitle = title;
    browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST item = SHBrowseForFolderW(&browse);
    if (!item) return FolderPickResult::Cancelled;
    wchar_t selected[MAX_PATH]{};
    const bool ok = SHGetPathFromIDListW(item, selected) != FALSE;
    CoTaskMemFree(item);
    if (!ok) return FolderPickResult::Failed;
    std::string path = Utf8FromWidePath(selected);
    if (path.empty()) return FolderPickResult::Failed;
    outPath = path;
    return FolderPickResult::Ok;
}

}  // namespace internal
}  // namespace harness

// P1.5：发送路径（发送按钮与 --auto-prompt 共用）
bool HarnessApp::SendPrompt(const std::string& text, const std::vector<std::string>& images) {
    const std::string owned = text;
    const std::vector<std::string> ownedImages = images;
    // ★ --hit-probe：探针合成点击时只计数、零副作用，保持旧读数。
    if (m_probeState.hitProbeActive) {
        ++m_probeState.hitProbeSendCalls;
        return true;
    }
    // ★★ L2 持久化：拦截只读会话发送
    if (m_sess && m_sess->originKind == "journal") {
        AddNoticeRow("[只读会话不可发送消息，请点击「继续」开启新对话]", kWarn);
        Relayout();
        RequestRepaint();
        return false;
    }
    if (m_sess->writer) {
        return !PostPrompt(owned, false, ownedImages).empty();
    }
    std::string notice = "[prompt 仅记录] " + owned;
    if (!ownedImages.empty()) {
        notice += " (" + std::to_string(ownedImages.size()) + " 张图片)";
    }
    AddNoticeRow(notice, kDarkMuted);   // 回放：只记录
    Relayout();
    RequestRepaint();
    return true;
}

std::string HarnessApp::PostPrompt(const std::string& text, bool allowBusyForProbe,
                                   const std::vector<std::string>& images) {
    if (!m_sess || !m_sess->writer || m_sess->disconnected ||
        m_sess->protocolIncompatible || m_sess->protocolVer < 3 ||
        (m_sess->workspaceCap && !m_sess->workspaceSyncComplete) ||
        !m_sess->pendingWorkspaceId.empty()) {
        return {};
    }
    if (allowBusyForProbe) {
        if (m_sess->coreState != "running" || HasUnconfirmedPrompt()) return {};
    } else if (m_sess->coreState != "idle" || HasUnconfirmedPrompt()) {
        return {};
    }

    const std::string clientId = "p" + std::to_string(m_sess->nextClientId++);
    // ★★ m09443：发了 prompt ⇒ 临时会话转正。
    m_sess->temporary = false;
    if (m_sess->firstPromptText.empty()) {
        m_sess->firstPromptText = text;
    }
    if (!m_sess->journalPromoted && !m_sess->workspacePath.empty()) {
        PromoteSessionJournal(*m_sess, text);
    }
    if (!m_sess->activeAgentTab.empty()) {
        SelectAgentTab("");
    }
    PendingPrompt pending;
    pending.clientId = clientId;
    pending.text = text;
    pending.images = images;
    m_sess->pendingPrompts.push_back(std::move(pending));

    // Materialize and paint the optimistic row before touching the reverse-channel pipe.
    MaterializePendingPrompts();
    Relayout();
    FollowTailIfPinned();
    RefreshHud();
    RequestRepaint();

    if (!m_sess->writer->Prompt(text, clientId, images)) {
        FailPendingOperations("prompt 写入失败，连接未确认");
    }
    return clientId;
}

bool HarnessApp::HasUnconfirmedPrompt() const {
    if (!m_sess) return false;
    return std::any_of(m_sess->pendingPrompts.begin(), m_sess->pendingPrompts.end(),
                       [](const PendingPrompt& p) { return p.status == "sending"; });
}

void HarnessApp::FailPrompt(const std::string& clientId, const std::string& reason) {
    if (!m_sess || clientId.empty()) return;
    for (PendingPrompt& pending : m_sess->pendingPrompts) {
        if (pending.clientId != clientId || pending.status != "sending") continue;
        pending.status = "failed";
        pending.failure = reason.empty() ? "core 未确认" : reason;
        MaterializePendingPrompts();
        Relayout();
        FollowTailIfPinned();
        RefreshHud();
        RequestRepaint();
        return;
    }
}

void HarnessApp::FailPendingOperations(const std::string& reason) {
    if (!m_sess) return;
    m_sess->disconnected = true;
    const std::string detail = reason.empty() ? "连接已断开" : reason;
    for (PendingPrompt& pending : m_sess->pendingPrompts) {
        if (pending.status == "sending") {
            pending.status = "failed";
            pending.failure = detail;
        }
    }
    if (!m_sess->pendingWorkspaceId.empty()) {
        m_sess->pendingWorkspaceId.clear();
        m_sess->pendingWorkspaceInitialSync = false;
        m_sess->workspaceStatus = "工作区未确认：" + detail;
    }
    m_sess->pendingModeId.clear();
    m_sess->pendingRollbackId.clear();
    m_sess->pendingRollbackTurn = 0;
    m_pendingForceRollbackTurn = 0;
    m_sess->queuedMode.clear();
    MaterializePendingPrompts();
    Relayout();
    RefreshHud();
    RequestRepaint();
}

bool HarnessApp::RequestWorkspace(const std::string& path, bool initialSync) {
    if (!m_sess || !m_sess->writer || m_sess->protocolVer < 3 ||
        !m_sess->workspaceCap || m_sess->protocolIncompatible || m_sess->disconnected ||
        path.empty() || m_sess->coreState != "idle" ||
        !m_sess->pendingWorkspaceId.empty()) {
        return false;
    }
    if (initialSync && m_sess->workspaceSyncStarted) return false;
    if (initialSync) m_sess->workspaceSyncStarted = true;

    const std::string requestId = "w" + std::to_string(m_sess->nextWorkspaceRequestId++);
    m_sess->pendingWorkspaceId = requestId;
    m_sess->pendingWorkspaceInitialSync = initialSync;
    m_sess->workspaceStatus = "等待 core 确认…";
    RefreshHud();
    if (!m_sess->writer->Workspace(requestId, path)) {
        m_sess->pendingWorkspaceId.clear();
        m_sess->pendingWorkspaceInitialSync = false;
        m_sess->workspaceStatus = "工作区请求发送失败";
        FailPendingOperations("workspace 写入失败，连接未确认");
        return false;
    }
    return true;
}

// ── ★★ 2026-10-20：工作区注册表（模型侧实现）────────────────────────────
// 三条不变量都在这里维护（设计注见 `App.h` 的 `struct Workspace`）：
//   ① **只追加**：`m_workspaces` 的下标即创建序，永不删除、永不重排 ⇒
//      「创建序固定」这条用户裁决不需要额外排序字段，下标本身就是证据；
//   ② **按路径去重**：同一目录的第二个会话复用同一个实体（否则侧栏会画出
//      两个同路径的标题行，而用户看到的会是"我的会话莫名其妙分成两组"）；
//   ③ **只由 core 确认过的路径创建**：`AcquireWorkspace` 的唯一调用点在 workspace
//      ack 的 `ok:true` 分支 ⇒ 注册表里不存在"GUI 自己猜的路径"。
HarnessApp::Workspace* HarnessApp::WorkspaceById(const std::string& id) {
    if (id.empty()) return nullptr;
    for (const auto& ws : m_workspaces) {
        if (ws && ws->id == id) return ws.get();
    }
    return nullptr;
}

const HarnessApp::Workspace* HarnessApp::WorkspaceById(const std::string& id) const {
    if (id.empty()) return nullptr;
    for (const auto& ws : m_workspaces) {
        if (ws && ws->id == id) return ws.get();
    }
    return nullptr;
}

HarnessApp::Workspace* HarnessApp::WorkspaceByPath(const std::string& path) {
    if (path.empty()) return nullptr;
    // ★ 字符串完全相等，不用 `std::filesystem::equivalent()`：入参已经是 core 回显的
    //   规范化路径（§3.9：绝对、`/` 分隔、无尾随 `/`、无 `.`/`..`）。用 equivalent
    //   会把 `D:/a` 与 `d:/A` 判成同一处——那是替 core 改写它自己的规范化结果。
    for (const auto& ws : m_workspaces) {
        if (ws && ws->path == path) return ws.get();
    }
    return nullptr;
}

HarnessApp::Workspace* HarnessApp::AcquireWorkspace(const std::string& path) {
    if (path.empty()) return nullptr;
    if (Workspace* existing = WorkspaceByPath(path)) return existing;
    auto ws = std::make_unique<Workspace>();
    // ★ ID 形如 `w1`/`w2`…，与协议侧的 `request_id`（`w1`/`w2`…）**同名但不同域**：
    //   前者是 GUI 模型里的工作区实体，后者是单次请求的关联键。两者都由自增计数器
    //   产生、都从 1 开始，所以一个会话的 `pendingWorkspaceId` 常与它即将获得的
    //   `workspaceId` 字形相似——这不是缺陷（探针读的是 `Workspace::path`），
    //   但**别在代码里把两者互相当作判据**。
    ws->id = "w" + std::to_string(m_nextWorkspaceId++);
    ws->path = path;
    ws->requestedPath = path;
    m_workspaces.push_back(std::move(ws));
    return m_workspaces.back().get();
}

void HarnessApp::AssignSessionWorkspace(Session& session, Workspace* workspace) {
    session.workspaceId = workspace ? workspace->id : std::string();
}

void HarnessApp::ToggleWorkspaceCollapsed(const std::string& workspaceId) {
    Workspace* ws = WorkspaceById(workspaceId);
    if (!ws) return;
    ws->collapsed = !ws->collapsed;
    m_sidebarDirty = true;
    RequestRepaint();
}

bool HarnessApp::RemoveWorkspace(const std::string& workspaceId) {
    Workspace* ws = WorkspaceById(workspaceId);
    if (!ws) return false;
    const std::string wsPath = ws->path;

    // 1. 先同步并释放该工作区下全部会话的落盘句柄与子进程（保留磁盘 .ecdi 目录及其中文件）
    for (auto& s : m_sessions) {
        if (!s || s->workspaceId != workspaceId) continue;
        if (s->journalPromoted) {
            SyncSessionMeta(*s);
        }
        if (s->journal) {
            s->journal->Close();
        }
        if (s->child) {
            s->child->Stop();
        }
        s->temporary = false;
    }

    // 2. 从工作区注册表中移除（在可能新建兜底会话前摘除，避免继承已删工作区）
    // ★ 若默认工作区正是被移除的这个目录，先清空配置值（在兜底会话创建之前）：
    //   否则兜底会话会立刻按旧默认值重新把它注册回侧栏。
    if (harness::internal::PathsEquivalent(m_appConfig.defaultWorkspace, wsPath)) {
        m_appConfig.defaultWorkspace.clear();
    }
    m_workspaces.erase(
        std::remove_if(m_workspaces.begin(), m_workspaces.end(),
                       [&workspaceId](const std::unique_ptr<Workspace>& w) {
                           return w && w->id == workspaceId;
                       }),
        m_workspaces.end());

    // 3. 若当前活动会话属于被移除的工作区，或移除后将无剩余会话，先切换到其他会话或新建兜底会话
    size_t survivorIdx = static_cast<size_t>(-1);
    for (size_t i = 0; i < m_sessions.size(); ++i) {
        if (m_sessions[i] && m_sessions[i]->workspaceId != workspaceId && !m_sessions[i]->archived) {
            survivorIdx = i;
            break;
        }
    }
    if (survivorIdx == static_cast<size_t>(-1)) {
        for (size_t i = 0; i < m_sessions.size(); ++i) {
            if (m_sessions[i] && m_sessions[i]->workspaceId != workspaceId) {
                m_sessions[i]->archived = false;
                survivorIdx = i;
                break;
            }
        }
    }

    if (survivorIdx != static_cast<size_t>(-1)) {
        if (!m_sess || m_sess->workspaceId == workspaceId) {
            SwitchToSession(survivorIdx);
        }
    } else {
        if (!m_options.corePath.empty() && !m_workspaces.empty()) {
            NewTemporarySession(m_workspaces.back()->id);
        } else if (!m_options.corePath.empty()) {
            Session* fb = CreateSessionFromOptions();
            if (fb) {
                fb->label = "会话 1";
                // 最后一个工作区被用户主动移除：没有可用默认工作区时阻止自动把
                // GUI cwd 重新注册为工作区；若另有已初始化的默认工作区，则让首次
                // 同步按它确认（兜底会话的子 core 也按同一路径启动）。
                if (StartupWorkspacePath().empty()) {
                    fb->workspaceSyncStarted = true;
                    fb->workspaceStatus = "未选择工作区";
                }
                SwitchToSession(m_sessions.size() - 1);
                if (fb->writer) fb->writer->Hello("0.0.1");
                if (m_options.timed) fb->timedAnchor = std::chrono::steady_clock::now();
            }
        }
        if (!m_sess || m_sess->workspaceId == workspaceId) {
            auto emptySess = std::make_unique<Session>();
            emptySess->label = "会话 1";
            emptySess->originKind = "new";
            m_sessions.push_back(std::move(emptySess));
            SwitchToSession(m_sessions.size() - 1);
        }
    }

    // 4. 从内存会话列表中移除属于该工作区的全部会话（不删磁盘 .ecdi）
    m_sessions.erase(
        std::remove_if(m_sessions.begin(), m_sessions.end(),
                       [&workspaceId](const std::unique_ptr<Session>& s) {
                           return s && s->workspaceId == workspaceId;
                       }),
        m_sessions.end());

    for (size_t i = 0; i < m_sessions.size(); ++i) {
        if (m_sessions[i].get() == m_sess) {
            m_activeIndex = i;
            break;
        }
    }

    // 5. 从已知工作区配置中移除并保存（保留工作区目录下的 .ecdi）
    if (!wsPath.empty()) {
        m_appConfig.RemoveKnownWorkspace(wsPath);
        if (!m_options.HasAnyProbe()) {
            std::string cfgErr;
            m_appConfig.Save(cfgErr);
        }
    }

    m_sidebarDirty = true;
    m_hudDirty = true;
    RefreshHud();
    RebuildMemoryList();
    RequestRepaint();
    return true;
}

std::string HarnessApp::InheritedWorkspacePath() const {
    if (!m_sess) return {};
    const Workspace* ws = WorkspaceById(m_sess->workspaceId);
    if (!ws) return {};
    // ★ 只读 `Workspace::path`（已确认路径），不读 `Session::workspacePath`：
    //   后者在"已发请求、等 ack"的窗口里可能还留着旧值，而在"确认失败"之后
    //   会保留失败前的值——两种情况都不是"这个会话现在在哪"的可靠答案。
    return ws->path;
}

void HarnessApp::NewTemporarySession(const std::string& workspaceId) {
    // 只允许 live 模式（有 core 才能"执行任务"）。
    if (m_options.corePath.empty()) return;
    const Workspace* ws = WorkspaceById(workspaceId);
    if (!ws) return;

    Session* created = CreateSessionFromOptions(ws->path);
    if (!created) {
        AddNoticeRow("[新建会话失败：core 启动失败，见日志]", kErrorDark);
        Relayout();
        RequestRepaint();
        return;
    }
    created->label = "会话 " + std::to_string(m_sessions.size());
    created->temporary = true;
    // 外键在创建时就设好——被点的工作区路径早已由 core 确认过（注册表里只存在
    // core 回显过的路径），而新 core 就是用**这个路径**起的（`--workspace`，
    // 见 `CreateSessionFromOptions` 的调用点注释），所以不必再等一次 ack 才敢认。
    // ★★ 2026-11-02 修缺陷：这里以前只置 `workspaceSyncComplete`，**漏了
    //   `workspaceSyncStarted`** ⇒ 新 core 的 hello 一回来，`MaybeStartWorkspaceSync`
    //   的守卫（它只卡 `workspaceSyncStarted`）就把这个临时会话当成"还没同步过的
    //   首会话"放行，用 GUI 进程 cwd 发出一次多余的 workspace 请求；其 ack 在
    //   `AppStream.cpp` 的 workspace 分支里执行 `AssignSessionWorkspace(...)`，
    //   **反过来把这里刚设对的外键覆盖成 GUI cwd 那个工作区** ⇒ 新建会话落进
    //   错的组，且 core 被切到 GUI cwd 里干活。
    //   ⇒ 两个标志必须一起置，语义是"初始工作区同步已完成，别再发请求"。
    //     与 `ResumeSession` 里 `--workspace` 之后那两行同构（同族先例）。
    created->workspaceId = workspaceId;
    created->workspacePath = ws->path;
    created->workspaceSyncStarted = true;
    created->workspaceSyncComplete = true;
    created->workspaceStatus = "已由 core 确认";

    const size_t idx = m_sessions.size() - 1;
    SwitchToSession(idx);
    // ★★ 2026-10-27：用 `created` 而不是 `m_sessions[idx]`。上一个活动会话若是
    //   没发过 prompt 的临时会话，`SwitchToSession` 里的 `MaybeDeleteTemporarySession`
    //   会把它摘掉 ⇒ 表短一格 ⇒ `m_sessions[idx]` 越界（实测 0xC0000005：
    //   删掉最后一个非临时会话后再点工作区「＋」）。`created` 是新建的那个对象，
    //   被摘掉的是**旧**活动会话，两者不可能是同一个 ⇒ 指针一定有效。
    Session& s = *created;
    if (s.writer) s.writer->Hello("0.0.1");
    if (m_options.timed) s.timedAnchor = std::chrono::steady_clock::now();
    m_sidebarDirty = true;
}

void HarnessApp::MaybeDeleteTemporarySession() {
    if (!m_sess || !m_sess->temporary) return;
    // ★ 只删"没发过 prompt"的临时会话：发过 prompt 的已经转正（`PostPrompt`
    //   里把 `temporary` 清掉了）。
    //   ★ 用 `m_activeIndex` 定位：此时 `m_sess` 还指着旧会话（`SwitchToSession`
    //     在改 `m_activeIndex` 之前调用本函数）。
    const size_t idx = m_activeIndex;
    if (idx >= m_sessions.size()) return;
    // 与 `DeleteSessionAt` 同一条纪律：禁删到零会话。
    if (m_sessions.size() <= 1) return;
    // 删除前不需要先切邻居——`SwitchToSession` 马上就会改 `m_activeIndex`。
    m_sessions.erase(m_sessions.begin() + static_cast<std::ptrdiff_t>(idx));
    // 修正活动下标（与 `DeleteSessionAt` 同逻辑）。
    if (m_activeIndex > idx) --m_activeIndex;
    if (m_activeIndex >= m_sessions.size()) m_activeIndex = m_sessions.size() - 1;
    m_sess = m_sessions[m_activeIndex].get();
    m_sidebarDirty = true;
    m_hudDirty = true;
}

void HarnessApp::MaybeStartWorkspaceSync() {
    if (!m_sess || !m_sess->writer || m_sess->protocolVer < 3 ||
        !m_sess->workspaceCap || m_sess->workspaceSyncStarted ||
        m_sess->disconnected || m_sess->coreState != "idle") {
        return;
    }
    std::error_code ec;
    // ★★ 2026-10-20（用户裁决 m08553）：新会话**继承活动会话的工作区**。
    //   改动前这里恒用 `std::filesystem::current_path()`，即 GUI 进程的 cwd；
    //   而 `ChildSource::Start` 的 `CreateProcessW` 又不传 `lpCurrentDirectory`
    //   （子进程也继承 GUI cwd）⇒ 用户在会话 A 里把工作区切到 `D:/Project` 之后
    //   点「＋ 新建会话」，会话 B 会**静默**回到启动 GUI 的那个目录。屏幕上看不出
    //   这件事（两行会话长得一样、工作区段显示的是活动会话的值），只有对照
    //   core 的 stderr 才能发现——所以这条不是"体验优化"，是**纠错**。
    std::string initialPath = m_sess->workspaceInheritedPath;
    if (initialPath.empty()) {
        // ★ 默认工作区（2026-12-15）：普通启动（无 --replay/--core）不再回落到 GUI
        //   进程 cwd（双击 exe 时就是 exe 所在目录）。必须用首次打开时初始化的默认
        //   工作区；没有就停在未设置状态、如实上屏，而不是悄悄猜一个目录。
        //   CLI/探针路径（sourceFromCli）保持旧的 cwd 行为，既有探针基线不变。
        if (!m_options.sourceFromCli) {
            initialPath = StartupWorkspacePath();
            if (initialPath.empty()) {
                m_sess->workspaceSyncStarted = true;
                m_sess->workspaceStatus = "未设置默认工作区";
                RefreshHud();
                return;
            }
        } else {
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            if (ec) {
                m_sess->workspaceSyncStarted = true;
                m_sess->workspaceStatus = "无法读取启动工作目录：" + ec.message();
                RefreshHud();
                return;
            }
            initialPath = PathToUtf8(cwd);
        }
    }
    // ★ 继承路径只消费一次：若这次请求被 core 拒绝，**不**自动改用 cwd 重试。
    //   被拒不等于"路径不存在"（core 可能因自己的原因拒），而擅自换一个目录重问
    //   会让屏幕上的路径与用户以为的那个不同——那正是 §3.9 要避免的"GUI 猜"。
    m_sess->workspaceInheritedPath.clear();
    if (!RequestWorkspace(initialPath, true)) {
        if (!m_sess->disconnected) {
            m_sess->workspaceSyncStarted = true;
            m_sess->workspaceStatus = "启动工作区请求未能发送";
            RefreshHud();
        }
    }
}

void HarnessApp::MaybeSendAutoPrompt() {
    if (!m_sess || m_options.autoPrompt.empty() || m_sess->autoPromptSent ||
        m_options.workspaceProbe) {
        return;
    }
    if (!m_sess->writer) {
        m_sess->autoPromptSent = true;
        SendPrompt(m_options.autoPrompt);
        return;
    }
    if (m_sess->protocolVer < 3 ||
        (m_sess->workspaceCap && !m_sess->workspaceSyncComplete) ||
        m_sess->coreState != "idle" || !m_sess->pendingWorkspaceId.empty() ||
        m_sess->disconnected) {
        return;
    }
    m_sess->autoPromptSent = true;
    (void)PostPrompt(m_options.autoPrompt);
}

void HarnessApp::ChooseWorkspaceFolder() {
    if (!m_sess || !m_sess->writer || !m_sess->workspaceCap ||
        m_sess->protocolVer < 3 || m_sess->disconnected ||
        m_sess->coreState != "idle" || !m_sess->pendingWorkspaceId.empty()) {
        // ★★ P4 修复（实测反馈「直接进去选择文件夹不能选择」）：
        //   ① 首启空壳会话（无 live）此前整段**静默 return**——按钮看起来是死的。
        //     现在如实说原因（同 RequestModelSwitch 的「不是 live」风格）。
        //   ② `protocolVer != 3` 是 P3.6 升 v4 后没更新的拦路守卫——v4 core 的
        //     live 会话同样被静默拦死。workspace 能力 v3 引入、v4 保留 ⇒ 改 `< 3`。
        if (m_sess && !m_sess->writer) {
            AddNoticeRow("[选择工作区需要已连接的 live 会话——先在设置里连接提供商]",
                         kDarkMuted);
            Relayout();
            RequestRepaint();
        }
        return;
    }
    std::string path;
    const auto picked = harness::internal::BrowseForFolderPath(L"选择工作区文件夹", path);
    if (picked == harness::internal::FolderPickResult::Cancelled) return;
    if (picked != harness::internal::FolderPickResult::Ok) {
        m_sess->workspaceStatus = "无法读取所选文件夹";
        RefreshHud();
        return;
    }
    if (path.empty() || !RequestWorkspace(path, false)) {
        if (!m_sess->disconnected) {
            m_sess->workspaceStatus = "工作区请求未能发送";
            RefreshHud();
        }
    }
}
