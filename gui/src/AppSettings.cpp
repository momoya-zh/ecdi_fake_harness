// ============================================================
// 设置面板 / 模型热切换 / 凭据缓存（P3.6 + P4）
// ------------------------------------------------------------
// 为什么单独一个文件：设置链是**唯一会读环境变量、写配置文件、碰凭据库**的
//   产品路径（OnSettingsSave 一处就有 105 行）。它与转录/布局完全无关，
//   却和「模型 chip 显示什么」这种高频 UI 改动相邻——独立出来两边都清爽。
// ★ 纪律：`OnSettingsSave` 的**校验顺序**是用户可见行为（先报哪个错），
//   任何重排都要当作行为变更，走门 4 而不是当重构。
// ★ 2026-10-25：从 App.cpp 切出（Stage 1c）。函数体逐字节相同。
// ============================================================

#include "App.h"
#include "AppConfig.h"
#include "Credentials.h"   // creds::（API key 存取）
#include "AppInternal.h"
#include "ThemeUsing.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#ifdef DrawText
#undef DrawText
#endif

#include "ECDI/Core/Logger.h"
#include "ECDI/Core/String.h"   // ECDI::UTF8ToWide（日志与配置路径）
#include "ECDI/Window/OverlayTypes.h"   // ★ 2026-10-30：模型下拉走浮层根（OverlayOptions）
#include "ECDI/Window/Window.h"         // ★ 同上：ShowOverlay / HideOverlay
#include "ECDI/Platform/PlatformWindow.h"   // ★ 2026-11-01：RepositionModelPopup 的客户区夹取
// ★ 2026-10-25（Stage 3 刀③）：App.h 不再传递包含控件头，用到就自己包。
#include "ECDI/Layout/HorizontalLayout.h"
#include "ECDI/Widget/ScrollView.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

// 去掉首尾空白（含全角空格 U+3000，它的 UTF-8 是 E3 80 80）。
// ★ 为什么需要：识别名/显示名是**用户输入**，`"  deepseek"` 与 `"deepseek"`
//   在用户眼里是同一个名字，在配置里却是两家 ⇒ 保存前必须归一。
std::string TrimCopy(const std::string& s) {
    auto isSpaceAt = [&s](size_t i, size_t& len) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { len = 1; return true; }
        if (c == 0xE3 && i + 2 < s.size() &&
            static_cast<unsigned char>(s[i + 1]) == 0x80 &&
            static_cast<unsigned char>(s[i + 2]) == 0x80) {
            len = 3;
            return true;
        }
        return false;
    };
    size_t begin = 0;
    size_t step = 0;
    while (begin < s.size() && isSpaceAt(begin, step)) begin += step;
    size_t end = s.size();
    while (end > begin) {
        // 从尾部回退一个 UTF-8 码点再判（否则会落在多字节字符中间）
        size_t cpBegin = end - 1;
        while (cpBegin > begin && (static_cast<unsigned char>(s[cpBegin]) & 0xC0) == 0x80) {
            --cpBegin;
        }
        if (!isSpaceAt(cpBegin, step) || cpBegin + step != end) break;
        end = cpBegin;
    }
    return s.substr(begin, end - begin);
}

// 按 UTF-8 **码点**截断并加省略号（不切半个字符）。
// ★ 为什么显示侧要自己截：显示名不限长（规格 9.5.2 只约束 id），而设置列表行
//   只有 500px、GDI 是尾部硬裁 ⇒ 裁在哪不可控，可能切出一个半个汉字。
std::string ClampDisplay(const std::string& s, size_t maxCp) {
    size_t cp = 0;
    size_t i = 0;
    while (i < s.size() && cp < maxCp) {
        ++i;
        while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) ++i;
        ++cp;
    }
    if (i >= s.size()) return s;
    return s.substr(0, i) + "…";
}

}   // namespace

// ★★ 协议 v5（2026-11-04）：core 的子代理开关，**默认开**（用户裁定）。
//
//   为什么默认开：core 的 `--agents` 自身默认是 false（那是 A/B 对照臂的起点，
//   「关闭时逐字节退回 v4」这条纪律要靠它成立）。但 GUI 的目的就是让 agent 真能
//   干活，而"把只读探查分给一两个子代理并行做"是最常见的形态——默认关掉等于
//   从应用里永远点不出这个能力，功能白写。
//
//   为什么不进设置面板（第一版）：开关会影响"每一次对话花多少 token"，但一个
//   只有两档、默认值明确的旋钮，先让默认值跑一段、拿到真实收益再决定要不要
//   露给用户。★ 它**不**进 `--allow-tools`：委派本身每次都过 ask 门（那一次确认
//   就是子代理整个只读工具面的授权），这两件事不要混。
constexpr const char* kCoreAgentArgs = " --agents";

void HarnessApp::RepositionMoreMenuPopup() {
    if (!m_hud.moreMenu) return;
    const int pw = m_hud.moreMenu->GetWidth();
    const int ph = m_hud.moreMenu->GetHeight();
    int x = 0;
    int y = 0;
    if (m_hud.moreToggle) {
        const ECDI::Point anchor = m_hud.moreToggle->GetAbsolutePosition();
        x = static_cast<int>(anchor.x) + m_hud.moreToggle->GetWidth() - pw;
        y = static_cast<int>(anchor.y) + m_hud.moreToggle->GetHeight() +
            harness::internal::kModelPopupDropGap;
    } else if (m_scroll) {
        const ECDI::Point s = m_scroll->GetAbsolutePosition();
        x = static_cast<int>(s.x) + m_scroll->GetWidth() - pw - 12;
        y = static_cast<int>(s.y);
    }
    if (m_window) {
        const ECDI::Size client = m_window->GetPlatformWindow().GetClientSize();
        const int cw = static_cast<int>(client.width);
        const int ch = static_cast<int>(client.height);
        x = std::clamp(x, 8, std::max(8, cw - pw - 8));
        y = std::clamp(y, 0, std::max(0, ch - ph - 8));
    }
    m_hud.moreMenu->SetPosition(x, y);
}

void HarnessApp::CloseMoreMenuPopup() {
    if (m_window && m_hud.moreMenu) {
        m_window->HideOverlay(m_hud.moreMenu);
    }
    m_hud.moreMenu = nullptr;
    m_hud.devModeMenuBtn = nullptr;
}

void HarnessApp::ToggleMoreMenu() { SetMoreMenuOpen(!m_moreMenuOpen); }

void HarnessApp::SetMoreMenuOpen(bool open) {
    const bool shown = (m_hud.moreMenu != nullptr);
    if (m_moreMenuOpen == open && shown == open) {
        return;
    }
    if (!open) {
        m_moreMenuOpen = false;
        CloseMoreMenuPopup();
        RequestRepaint();
        return;
    }
    if (!m_window || !m_scroll) return;
    m_moreMenuOpen = true;
    if (m_modelPopupOpen) SetModelPopupOpen(false);
    if (m_thinkingPopupOpen) SetThinkingPopupOpen(false);
    if (m_permissionPopupOpen) SetPermissionPopupOpen(false);
    auto pop = BuildMoreMenuPopup();
    pop->SetVisible(true);

    ECDI::OverlayOptions options;
    options.layer = ECDI::OverlayLayer::Normal;
    options.lightDismiss = ECDI::LightDismissPolicy::PassThrough;
    options.exemptWidget = m_hud.moreToggle;
    ECDI::Widget* const thisPopup = pop.get();
    options.onClosed = [this, thisPopup] {
        if (m_hud.moreMenu != thisPopup) return;
        m_moreMenuOpen = false;
        m_hud.moreMenu = nullptr;
        m_hud.devModeMenuBtn = nullptr;
    };
    if (!m_window->ShowOverlay(std::move(pop), options)) {
        m_moreMenuOpen = false;
        m_hud.moreMenu = nullptr;
        m_hud.devModeMenuBtn = nullptr;
        return;
    }
    RepositionMoreMenuPopup();
    RequestRepaint();
}


// ── ★★ 2026-10-30（浮层迁移）：模态浮层的挂载 / 收回 ───────────────────────
// 挂载点 = `Window::GetOverlayRoot()`（ECDI Phase 42 的浮层根，几何覆盖全客户区）。
// ★ 为什么**不用** `Window::ShowOverlay`：它 `std::unique_ptr` 收走所有权，而
//   `HideOverlay` 把控件塞进 `m_pendingDestroyOverlays` 帧末销毁 ⇒ 关闭即失去控件。
//   设置面板有 12 个常驻句柄（`m_hud.settings*`），被 `--settings-probe` /
//   `--valign-probe` / `--key-probe` / `--persist-probe` 读、
//   被 `OnSettingsSave` 写 ⇒ 重建式改造的代价远超收益。故模态走「托管挂载」：
//   能力（越界不裁 / 不被布局挤 / 恒在顶层）由浮层根给，所有权仍归 harness。
// ★ 挂载序 = 先遮罩后 sheet：`Widget::Paint` 正序绘制（sheet 盖遮罩）、
//   `Widget::HitTest` 逆序命中（先命中 sheet）——两边都对。
void HarnessApp::MountSettingsOverlay() {
    if (!m_window) return;
    ECDI::Widget& overlayRoot = m_window->GetOverlayRoot();
    // 幂等：已挂 ⇒ 指针已被 `AddChild` 取走 ⇒ 两行都是 no-op。
    if (m_settingsMaskOwned) overlayRoot.AddChild(std::move(m_settingsMaskOwned));
    if (m_settingsSheetOwned) overlayRoot.AddChild(std::move(m_settingsSheetOwned));
}

// 收回：**只给 `RebuildUi` 用**（换令牌重建前必须把旧的摘下来，否则新旧两套同屏）。
//   ★ `RemoveChild` 在「不是直接子节点」时会 Debug 断言 + Release 返回 nullptr，
//     所以先查 `GetParent()` 再摘——不能靠返回值兜底。
void HarnessApp::UnmountSettingsOverlay() {
    if (!m_window) return;
    ECDI::Widget& overlayRoot = m_window->GetOverlayRoot();
    if (m_hud.settingsPanel && m_hud.settingsPanel->GetParent() == &overlayRoot) {
        m_settingsSheetOwned = overlayRoot.RemoveChild(m_hud.settingsPanel);
    }
    if (m_hud.settingsMask && m_hud.settingsMask->GetParent() == &overlayRoot) {
        m_settingsMaskOwned = overlayRoot.RemoveChild(m_hud.settingsMask);
    }
}

void HarnessApp::ApplySettingsVisibility() {
    // 唯一的投影路径：BuildUi 首帧与 RebuildUi 重建都走这里——
    // 「投影只存在于一条路径」是 2026-10-21 起始幻影（34px 空洞）的教训。
    if (!m_hud.settingsPanel) return;
    // ★★ 2026-10-30（浮层迁移）：**先挂再投影**。挂载是幂等的，且只在需要时发生
    //   （首次打开前 `m_settingsSheetOwned` 非空 ⇒ 一次 AddChild）。
    //   ★ 关闭时**不收回**，只 `SetVisible(false)`——两个理由：
    //     ① 收回会让 `RemoveChild` 走 `ForgetSubtree`，把焦点清成 nullptr；
    //        而 `Application::OnTimer` 只派给焦点控件 ⇒ 回放 tick 会**停摆**
    //        （`RebuildUi` 第 ④ 步的注释记的正是这条）。
    //     ② 不可见的浮层既不绘制（`Widget::Paint` 首行 return）也不参与命中
    //        （`Widget::HitTest` 首行 return），留着零代价。
    if (m_settingsVisible) MountSettingsOverlay();
    m_hud.settingsPanel->SetVisible(m_settingsVisible);
    if (m_hud.settingsMask) m_hud.settingsMask->SetVisible(m_settingsVisible);
    // ★★ P4 F（行为变化点）：不再隐藏 scroll/composer——设置是浮在视口上的
    //   模态层，流式输出在半透明遮罩后继续可见/继续滚动（用户验收过原型）。
    //   --settings-probe 的「腾槽」判据已同步迁移为「scroll 必须仍可见」。
    // 三件套互斥（menu/settings）：开设置合菜单——菜单还是槽位控件，两者同开
    //   会一个占槽一个浮层，视觉关系说不清。
    if (m_settingsVisible && m_moreMenuOpen) SetMoreMenuOpen(false);
    // ★ P4 Phase I：开设置合预览（两套模态不同开；反向在 ApplyPreviewVisibility）。
    if (m_settingsVisible && m_previewOpen) SetPreviewVisible(false);
    // ★★ 2026-10-30（浮层迁移，自查补）：开设置必须合**模型下拉**。
    //   迁移前遮罩与下拉同在 root 子树里，靠「最后 AddChild = 最上层」定序，遮罩后挂
    //   ⇒ 遮罩盖住下拉。迁移后两者分居两棵树，而 `Window::HitTestWindow` 的探测序是
    //   [A] Modal 层 → [B] Normal 层 → [C] 浮层根直接子节点（托管挂载走这条）
    //   ⇒ **Normal 层的下拉会先于遮罩被命中**：模态开着时点下拉区域仍能选中模型。
    //   靠框架顺序不可控，这里用互斥把状态收成"不可能同时存在"（与 menu/preview 同族）。
    //   ★ 无递归：`SetModelPopupOpen(false)` 只走 `CloseModelPopup`，不回投影设置。
    if (m_settingsVisible && m_modelPopupOpen) SetModelPopupOpen(false);
    if (m_settingsVisible && m_thinkingPopupOpen) SetThinkingPopupOpen(false);
    if (m_settingsVisible && m_permissionPopupOpen) SetPermissionPopupOpen(false);
    LayoutSettingsOverlay();
}

// ★★ P4 F：遮罩 + 居中 sheet 的几何。★ 修复（实测反馈）：**遮罩盖全窗**
//   （mask+sheet 挂 root 末尾，画过 caption/counting 全部；此前挂 m_scroll
//   只盖转录视口）——sheet 尺寸改按 root 算。浮层无父布局 ⇒ SetSize 后必须
//   自己 Arrange（ArrangeInternal 递归驱动整棵子树布局——字段区由此摆位），
//   **再 UpdateContentExtent**（字段包围盒 → content extent；漏了它 extent=0，
//   字段区不显示——首版实测反馈的根因）。
//   ★ root.Arrange()（HarnessRootLayout）**跳过浮层子**——浮层几何完全归
//   本函数管，布局与浮层互不干扰。
void HarnessApp::LayoutSettingsOverlay() {
    if (!m_hud.settingsPanel || !m_hud.settingsPanel->IsVisible()) return;
    ECDI::Widget& root = m_window->GetRootWidget();
    const int rw = root.GetWidth();
    const int rh = root.GetHeight();
    if (m_hud.settingsMask) {
        m_hud.settingsMask->SetSize(rw, rh);
        m_hud.settingsMask->SetPosition(0, 0);
    }
    // ★★ 2026-10-27（用户反馈「内容贴左、右边空一大片」）：sheet 宽度**跟着内容走**。
    //   原来上限恒 620，而字段列只有 520 ⇒ 左边距 14、右边距 86，整块内容看着
    //   像没对齐（实测截图）。现在上限 = 字段列宽 + 2×面板 padding ⇒ 左右边距
    //   相等，内容天然居中；窗口窄时仍按 `rw - 80` 收窄（字段区本来就能横向滚动）。
    constexpr int kSettingsContentW = 520;   // = BuildSettingsSheet 里各子控件的宽
    constexpr int kSettingsPad = 14;         // = panel 的 VerticalLayout padding
    const int w = std::clamp(rw - 80, 280, kSettingsContentW + 2 * kSettingsPad);
    const int h = std::clamp(rh - 80, 240, 560);
    m_hud.settingsPanel->SetSize(w, h);
    m_hud.settingsPanel->SetPosition((rw - w) / 2, (rh - h) / 2);
    m_hud.settingsPanel->Arrange();
    if (m_hud.settingsSv) {
        m_hud.settingsSv->UpdateContentExtent();   // 字段包围盒 → 滚动范围
    }
    if (m_hud.settingsOrchSv) {
        m_hud.settingsOrchSv->UpdateContentExtent();
    }
    if (m_hud.settingsMcpSv) {
        m_hud.settingsMcpSv->UpdateContentExtent();
    }
}

void HarnessApp::SetSettingsVisible(bool visible) {
    if (m_settingsVisible == visible &&
        (!m_hud.settingsPanel || m_hud.settingsPanel->IsVisible() == visible)) {
        return;   // 幂等（同 SetSidebarVisible）
    }
    m_settingsVisible = visible;   // ① 模型侧先落
    ApplySettingsVisibility();     // ② 再投影
    Relayout();
    RequestRepaint();
}


bool HarnessApp::ResolveCoreExecutable(std::filesystem::path& out) const {
    namespace fs = std::filesystem;
    // ① 配置覆盖（保存时把解析结果写回配置 ⇒ 后续启动不再依赖 cwd）
    if (!m_appConfig.corePath.empty()) {
        if (fs::exists(m_appConfig.corePath)) {
            out = m_appConfig.corePath;
            return true;
        }
        return false;
    }
    // ②③ 从 cwd 与 exe 目录**向上找祖先**：core/bin/ecdi-core.exe。
    //   ★ 为什么必须向上走（2026-10-24 用户实测抓到）：双击 exe 的默认 cwd =
    //     exe 所在目录（gui/build/Release），仓库根布局的 core/bin/ 在**三级之上**
    //     ⇒ 只查 cwd 和 exeDir 两个固定点，双击场景永远找不到 ⇒ 自动连接失败、
    //     首启面板里保存也失败（同一函数）⇒ "会话没有输入框"的死胡同。
    //     祖先上溯（≤6 级）同时覆盖：仓库根跑 / Release 目录双击 / 安装布局平铺。
    auto findUpward = [](const fs::path& start) -> std::filesystem::path {
        fs::path dir = fs::absolute(start);
        for (int i = 0; i < 6 && !dir.empty(); ++i) {
            const fs::path cand = dir / "core" / "bin" / "ecdi-core.exe";
            std::error_code ec;
            if (fs::exists(cand, ec) && !fs::is_directory(cand, ec)) {
                return fs::weakly_canonical(cand, ec);
            }
            const fs::path flat = dir / "ecdi-core.exe";
            if (fs::exists(flat, ec) && !fs::is_directory(flat, ec)) {
                return fs::weakly_canonical(flat, ec);
            }
            const fs::path parent = dir.parent_path();
            if (parent == dir) break;
            dir = parent;
        }
        return {};
    };
    if (std::filesystem::path found = findUpward("."); !found.empty()) {
        out = found;
        return true;
    }
    wchar_t exeDirBuf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exeDirBuf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        if (std::filesystem::path found = findUpward(fs::path(exeDirBuf).parent_path());
            !found.empty()) {
            out = found;
            return true;
        }
    }
    return false;
}

bool HarnessApp::TryAutoConnectFromConfig() {
    std::string error;
    if (!m_appConfig.Load(error)) {
        // 文件不存在 = 干净首启；存在但坏 = 要说清楚（非敏感）
        ECDI::Logger::Log(ECDI::LogLevel::Warning, ECDI::UTF8ToWide("AppConfig: " + error));
        return false;
    }
    CacheProviderKeys();
    // ★ v7（2026-12-15）：自动连接前必须有可用的默认工作区。缺失/失效就停在
    //   首启设置面板要求初始化——不再把 GUI 进程 cwd（双击 exe 时即 exe 所在目录）
    //   当成默认工作区。
    {
        std::string normalizedWorkspace;
        if (!harness::internal::NormalizeExistingDirectory(m_appConfig.defaultWorkspace,
                                                          normalizedWorkspace)) {
            ECDI::Logger::Log(
                ECDI::LogLevel::Warning,
                ECDI::UTF8ToWide("AppConfig: default workspace missing or not a directory; onboarding required"));
            return false;
        }
        m_appConfig.defaultWorkspace = normalizedWorkspace;
    }
    std::string coreArgs;
    std::string apiKey;
    std::string displayModel;
    if (!ResolveCoreLaunchConfig(coreArgs, apiKey, displayModel)) {
        return false;
    }
    std::filesystem::path coreExe;
    if (!ResolveCoreExecutable(coreExe)) {
        ECDI::Logger::Log(ECDI::LogLevel::Warning,
                          ECDI::UTF8ToWide("ecdi-core.exe not found (config/cwd/exe ancestors)"));
        return false;
    }
    // 把解析结果回写配置（下次启动不依赖 cwd）；失败不致命——本次仍可连。
    m_appConfig.corePath = coreExe.generic_string();
    std::string saveError;
    if (!m_appConfig.Save(saveError)) {
        ECDI::Logger::Log(ECDI::LogLevel::Warning, ECDI::UTF8ToWide("AppConfig save: " + saveError));
    }
    m_coreApiKey = apiKey;
    m_options.corePath = coreExe;
    m_options.coreArgs = coreArgs;
    m_options.fixtureName = displayModel + " (live)";
    return true;
}

bool HarnessApp::HasValidDefaultWorkspace() const {
    std::string normalized;
    return harness::internal::NormalizeExistingDirectory(m_appConfig.defaultWorkspace,
                                                        normalized);
}

std::string HarnessApp::StartupWorkspacePath() const {
    if (m_options.sourceFromCli) return {};
    std::string normalized;
    if (!harness::internal::NormalizeExistingDirectory(m_appConfig.defaultWorkspace,
                                                      normalized)) {
        return {};
    }
    return normalized;
}

bool HarnessApp::ResolveCoreLaunchConfig(std::string& outArgs, std::string& outApiKey,
                                         std::string& outDisplayModel,
                                         std::string* outInitProvId,
                                         std::string* outInitModel) const {
    const ProviderConfig* primaryProv = m_appConfig.DefaultProvider();
    const ModelConfig* primaryModel = primaryProv ? primaryProv->Active() : nullptr;

    auto findModel = [](const ProviderConfig* pc, const std::string& name) -> const ModelConfig* {
        if (!pc || name.empty()) return nullptr;
        for (const auto& m : pc->models) {
            if (m.name == name) return &m;
        }
        return nullptr;
    };

    bool useOrch = false;
    const ProviderConfig* execProv = nullptr;
    const ModelConfig* execModel = nullptr;
    if (m_appConfig.orchestratorEnabled &&
        !m_appConfig.executorProviderId.empty() &&
        !m_appConfig.executorModel.empty()) {
        const ProviderConfig* planProv = !m_appConfig.plannerProviderId.empty()
            ? m_appConfig.Find(m_appConfig.plannerProviderId)
            : primaryProv;
        const ModelConfig* planModel = !m_appConfig.plannerModel.empty()
            ? findModel(planProv, m_appConfig.plannerModel)
            : (planProv ? planProv->Active() : nullptr);
        execProv = m_appConfig.Find(m_appConfig.executorProviderId);
        execModel = findModel(execProv, m_appConfig.executorModel);
        if (planProv && planModel && execProv && execModel &&
            m_providerKeys.count(planProv->id) && m_providerKeys.count(execProv->id)) {
            primaryProv = planProv;
            primaryModel = planModel;
            useOrch = true;
        } else {
            ECDI::Logger::Log(ECDI::LogLevel::Warning,
                              ECDI::UTF8ToWide("Orchestrator config incomplete or missing key; falling back to single-model default"));
        }
    }

    if (!primaryProv || !primaryModel) return false;
    auto keyIt = m_providerKeys.find(primaryProv->id);
    if (keyIt == m_providerKeys.end()) {
        ECDI::Logger::Log(ECDI::LogLevel::Warning,
                          ECDI::UTF8ToWide("no credential for provider " + primaryProv->id));
        return false;
    }

    outApiKey = keyIt->second;
    outDisplayModel = primaryModel->name;
    if (outInitProvId) *outInitProvId = primaryProv->id;
    if (outInitModel) *outInitModel = primaryModel->name;

    outArgs = "--base-url=" + primaryProv->baseUrl +
              " --api-format=" + (IsValidApiFormat(primaryProv->apiFormat) ? primaryProv->apiFormat : std::string("openai-chat")) +
              " --model=" + primaryModel->name +
              " --provider-id=" + primaryProv->id;
    if (primaryModel->context > 0) {
        outArgs += " --context=" + std::to_string(primaryModel->context);
    }
    if (primaryModel->maxOutput > 0) {
        outArgs += " --max-output=" + std::to_string(primaryModel->maxOutput);
    }
    if (!primaryModel->thinkingStyle.empty()) {
        outArgs += " --thinking-style=" + primaryModel->thinkingStyle;
    }
    const std::string primaryEffort = useOrch
        ? EffectiveRoleThinkingEffort("planner", primaryModel)
        : primaryModel->thinkingEffort;
    if (!primaryEffort.empty()) {
        outArgs += " --thinking-effort=" + primaryEffort;
    }
    outArgs += kCoreAgentArgs;   // ★ v5：子代理默认开（见 kCoreAgentArgs 注释）
    // ★ v7：默认权限模式随 spawn 下发（会话内切换走 `mode` 请求，不改这里）。
    outArgs += " --permission-mode=" + m_appConfig.permissionMode;
    if (m_appConfig.allowReadOnlyCmds) {
        outArgs += " --allow-readonly-commands";
    }
    if (useOrch && execProv && execModel) {
        outArgs += " --orchestrator --orchestrator-approval=" +
                   ((m_appConfig.orchestratorApproval == "ask") ? std::string("ask") : std::string("auto")) +
                   " --executor-provider-id=" + execProv->id +
                   " --executor-model=" + execModel->name;
        if (execModel->context > 0) {
            outArgs += " --executor-context=" + std::to_string(execModel->context);
        }
        if (execModel->maxOutput > 0) {
            outArgs += " --executor-max-output=" + std::to_string(execModel->maxOutput);
        }
        if (!execModel->thinkingStyle.empty()) {
            outArgs += " --executor-thinking-style=" + execModel->thinkingStyle;
        }
        const std::string execEffort = EffectiveRoleThinkingEffort("executor", execModel);
        if (!execEffort.empty()) {
            outArgs += " --executor-thinking-effort=" + execEffort;
        }
    }
    return true;
}

void HarnessApp::AppendOrchestratorArgs(std::string& args) const {
    if (!m_appConfig.orchestratorEnabled ||
        m_appConfig.executorProviderId.empty() ||
        m_appConfig.executorModel.empty()) {
        return;
    }
    const ProviderConfig* execProv = m_appConfig.Find(m_appConfig.executorProviderId);
    if (!execProv || !m_providerKeys.count(execProv->id)) return;
    const ModelConfig* execModel = nullptr;
    for (const auto& m : execProv->models) {
        if (m.name == m_appConfig.executorModel) {
            execModel = &m;
            break;
        }
    }
    if (!execModel) return;
    if (!args.empty()) args += " ";
    args += "--orchestrator --orchestrator-approval=" +
            ((m_appConfig.orchestratorApproval == "ask") ? std::string("ask") : std::string("auto")) +
            " --executor-provider-id=" + execProv->id +
            " --executor-model=" + m_appConfig.executorModel;
    if (execModel) {
        if (execModel->context > 0) {
            args += " --executor-context=" + std::to_string(execModel->context);
        }
        if (execModel->maxOutput > 0) {
            args += " --executor-max-output=" + std::to_string(execModel->maxOutput);
        }
        if (!execModel->thinkingStyle.empty()) {
            args += " --executor-thinking-style=" + execModel->thinkingStyle;
        }
        const std::string execEffort = EffectiveRoleThinkingEffort("executor", execModel);
        if (!execEffort.empty()) {
            args += " --executor-thinking-effort=" + execEffort;
        }
    }
}

// 打开设置面板（**唯一入口**）：预填非秘密字段 + 打开浮层。
// ★★ 2026-10-27（v4 第三步）：为什么提成函数——面板有两个入口（「更多 → 设置」与
//   空态引导卡上的「打开设置」），原来只有前者预填。后者只 `SetSettingsVisible(true)`，
//   于是从引导卡进面板时字段全空；引入模型子列表后更明显：模型区连"先选提供商"
//   的说明都没有，因为 `m_editingProviderId` 也是空的。
//   ★ key 字段**永不回填**——凭据库里有值时 hint 说明"留空保持不变"。
void HarnessApp::OpenSettingsPanel() {
    // ★ §9.5：每次打开都是一次新的编辑会话 ⇒ 清掉上一次的待确认改名。
    m_pendingRenameFrom.clear();
    m_pendingRenameTo.clear();
    if (m_hud.settingsBase) {
        // 默认工作区是全局值：面板入口每次覆盖成配置里的当前值（空 = 尚未初始化）。
        if (m_hud.settingsWorkspace) {
            m_hud.settingsWorkspace->SetText(m_appConfig.defaultWorkspace);
        }
        const ProviderConfig* edit = m_appConfig.Find(m_editingProviderId);
        if (!edit) edit = m_appConfig.DefaultProvider();
        if (edit) {
            m_editingProviderId = edit->id;
            // ★ §9.5：两个身份字段也要预填。识别名预填的是**当前值**（用户要能
            //   看见自己给它起的名字），显示名空则回落 id——空着让用户填也合法，
            //   但预填 id 能少一次输入。
            if (m_hud.settingsProviderId) m_hud.settingsProviderId->SetText(edit->id);
            if (m_hud.settingsProviderName) {
                m_hud.settingsProviderName->SetText(ProviderDisplayName(*edit));
            }
            m_hud.settingsBase->SetText(edit->baseUrl);
            if (m_hud.settingsApiFormat) {
                m_hud.settingsApiFormat->SetText(
                    IsValidApiFormat(edit->apiFormat) ? edit->apiFormat : std::string("openai-chat"));
            }
            m_hud.settingsModel->SetText(edit->ActiveModelName());
            // ★ v4 第三步：编辑目标是这家的**激活模型**（字段区预填的就是它）。
            m_editingModelName = edit->ActiveModelName();
            if (m_hud.settingsContext) {
                m_hud.settingsContext->SetText(
                    edit->ActiveContext() > 0 ? std::to_string(edit->ActiveContext()) : "");
            }
            if (m_hud.settingsMaxOut) {
                m_hud.settingsMaxOut->SetText(
                    edit->ActiveMaxOutput() > 0 ? std::to_string(edit->ActiveMaxOutput()) : "");
            }
            if (m_hud.settingsThinkingStyle) {
                m_hud.settingsThinkingStyle->SetText(edit->ActiveThinkingStyle());
            }
            if (m_hud.settingsThinkingEffort) {
                m_hud.settingsThinkingEffort->SetText(edit->ActiveThinkingEffort());
            }
            // ★ v7：默认权限模式是**全局**值（不属于某家提供商），但预填点在这里。
            if (m_hud.settingsPermissionMode) {
                m_hud.settingsPermissionMode->SetText(m_appConfig.permissionMode);
            }
            if (m_hud.settingsAllowReadOnlyCmds) {
                m_hud.settingsAllowReadOnlyCmds->SetText(m_appConfig.allowReadOnlyCmds ? "on" : "off");
            }
            if (m_hud.settingsLiveStepFold) {
                m_hud.settingsLiveStepFold->SetText(m_appConfig.liveStepFold);
            }
            RebuildSettingsProviderList();
        }
        // ★ 放在 if(edit) 之外：一家都没有（首启）时也要把模型区刷成空态说明，
        //   否则那里留一块构造期的高 26 空面板。
        RebuildSettingsModelList();
        CacheProviderKeys();
        SyncOrchDraftFromConfig();
        RefreshOrchControls();
        RebuildSettingsOrchModelList();
        SetSettingsTab(0);
        m_hud.settingsKey->SetText("");
        if (!m_options.sourceFromCli && !HasValidDefaultWorkspace()) {
            m_hud.settingsHint->SetText(
                m_appConfig.defaultWorkspace.empty()
                    ? "请先选择默认工作区（必填，新会话从这里开始）"
                    : "默认工作区不存在，请重新选择");
        } else if (m_providerKeys.empty()) {
            m_hud.settingsHint->SetText("填写提供商连接信息，保存后连接");
        } else {
            m_hud.settingsHint->SetText("已保存的密钥不回显——留空则保持不变");
        }
    }
    SetSettingsVisible(true);
}

void HarnessApp::OnSettingsSave() {
    if (!m_hud.settingsBase || !m_hud.settingsKey || !m_hud.settingsModel ||
        !m_hud.settingsHint) {
        return;
    }
    const auto setHint = [this](const std::string& text, const ECDI::Color& color) {
        m_hud.settingsHint->SetText(text);
        m_hud.settingsHint->SetTextColor(color);
        RequestRepaint();
    };
    const std::string baseUrl = m_hud.settingsBase->GetText();
    std::string apiFormat = TrimCopy(
        m_hud.settingsApiFormat ? m_hud.settingsApiFormat->GetText() : std::string());
    if (apiFormat.empty()) apiFormat = "openai-chat";
    if (!IsValidApiFormat(apiFormat)) {
        setHint("协议格式只认 openai-chat / openai-responses / anthropic", kErrorDark);
        return;
    }
    const std::string key = m_hud.settingsKey->GetText();
    const std::string model = m_hud.settingsModel->GetText();
    const std::string contextText = m_hud.settingsContext ? m_hud.settingsContext->GetText() : "";
    const std::string maxOutText = m_hud.settingsMaxOut ? m_hud.settingsMaxOut->GetText() : "";
    const std::string thinkingStyle = TrimCopy(
        m_hud.settingsThinkingStyle ? m_hud.settingsThinkingStyle->GetText() : std::string());
    const std::string thinkingEffort = TrimCopy(
        m_hud.settingsThinkingEffort ? m_hud.settingsThinkingEffort->GetText() : std::string());
    // ★ v7：默认权限模式。只认 plan / ask / edit / auto（空串保持 ask）；其它值报错拒存。
    std::string permissionMode = TrimCopy(
        m_hud.settingsPermissionMode ? m_hud.settingsPermissionMode->GetText() : std::string());
    if (permissionMode.empty()) permissionMode = "ask";
    if (!IsValidPermissionMode(permissionMode)) {
        setHint("默认权限模式只认 plan / ask / edit / auto", kErrorDark);
        return;
    }
    std::string allowReadOnlyText = TrimCopy(
        m_hud.settingsAllowReadOnlyCmds ? m_hud.settingsAllowReadOnlyCmds->GetText() : std::string());
    if (allowReadOnlyText.empty()) allowReadOnlyText = "off";
    if (allowReadOnlyText != "off" && allowReadOnlyText != "on") {
        setHint("只读 git 命令自动放行只认 off 或 on", kErrorDark);
        return;
    }
    std::string liveStepFold = TrimCopy(
        m_hud.settingsLiveStepFold ? m_hud.settingsLiveStepFold->GetText() : std::string());
    if (liveStepFold.empty()) liveStepFold = "b1";
    if (liveStepFold != "b1" && liveStepFold != "b2") {
        setHint("运行中次级折叠只认 b1 或 b2", kErrorDark);
        return;
    }
    // ★ v7：默认工作区。普通启动（非 CLI 来源）必填且必须是已存在目录；
    //   不允许用 GUI cwd / exe 所在目录自动兜底。CLI/探针路径保持旧口径。
    const std::string workspaceText = TrimCopy(
        m_hud.settingsWorkspace ? m_hud.settingsWorkspace->GetText() : std::string());
    std::string workspaceNorm;
    if (!workspaceText.empty()) {
        if (!harness::internal::NormalizeExistingDirectory(workspaceText, workspaceNorm)) {
            setHint("默认工作区不存在或不是目录，请重新选择", kErrorDark);
            return;
        }
    } else if (!m_options.sourceFromCli) {
        setHint("请先选择默认工作区（必填，新会话从这里开始）", kErrorDark);
        return;
    } else {
        workspaceNorm = m_appConfig.defaultWorkspace;
    }
    if (baseUrl.empty() || model.empty()) {
        setHint("BaseURL 和模型名不能为空", kErrorDark);
        return;
    }
    int context = 0;
    if (!contextText.empty()) context = std::atoi(contextText.c_str());
    int maxOutput = 0;
    if (!maxOutText.empty()) maxOutput = std::atoi(maxOutText.c_str());

    // ── ★★ §9.5（2026-10-27）：识别名由用户**声明**，不再从 baseUrl 派生 ──
    //   留空 ⇒ 用 host 兜底（旧派生行为降级为「新增时的初值」，见 AppConfig.h）。
    std::string providerId = TrimCopy(
        m_hud.settingsProviderId ? m_hud.settingsProviderId->GetText() : std::string());
    std::string providerName = TrimCopy(
        m_hud.settingsProviderName ? m_hud.settingsProviderName->GetText() : std::string());
    if (providerId.empty()) providerId = AppConfig::ProviderIdFromBaseUrl(baseUrl);
    std::string idWhy;
    if (!ValidateProviderId(providerId, idWhy)) {
        setHint("识别名" + idWhy, kErrorDark);
        return;
    }
    if (providerName.empty()) providerName = providerId;   // 不引入"无名"状态
    // 唯一性：**sanitize 后大写**相等即冲突（规格 9.5.2）。按原字符串判会放过
    //   `abc`/`ABC`、`a-b`/`a.b` 这两类——它们在环境变量里是**同一个名字**，
    //   用户会看到"保存成功"，而其中一家的 key 被静默顶掉。
    {
        const std::string sanNew = EnvSanitizeProviderId(providerId);
        for (const auto& e : m_appConfig.providers) {
            if (!m_editingProviderId.empty() && e.id == m_editingProviderId) continue;
            if (EnvSanitizeProviderId(e.id) != sanNew) continue;
            setHint("识别名 " + e.id + " 已存在（要改它先在列表选中）", kErrorDark);
            return;
        }
    }

    // ★ 改名判定：编辑目标存在且 id 变了。`m_editingProviderId` 可能指向一份
    //   已经被删掉的配置 ⇒ 用 Find 复核，别拿一个幽灵当改名源（否则会去搬一个
    //   不存在的凭据，并把一条本来正常的保存变成失败）。
    std::string oldId;
    std::string oldTarget;
    if (!m_editingProviderId.empty() && m_editingProviderId != providerId) {
        if (const ProviderConfig* op = m_appConfig.Find(m_editingProviderId)) {
            oldId = m_editingProviderId;
            oldTarget = op->credentialTarget.empty()
                            ? AppConfig::CredentialTargetFor(oldId)
                            : op->credentialTarget;
        }
    }
    // ① 确认（规格 9.5.3 第 1 步）：**面板内二次确认**——第一击只问不做。
    //   形态选面板内而不是独立弹窗：仓里没有通用 modal，为一个低频动作引入
    //   遮罩/焦点/ESC 一整套，代价远大于收益；而「保存」按钮本来就在手上。
    //   命中条件 = (旧 id, 新 id) 与上次**完全一致**：用户中途改了任一处就重新问，
    //   否则会出现"确认过 A→B，实际执行了 A→C"。
    if (!oldId.empty() &&
        (m_pendingRenameFrom != oldId || m_pendingRenameTo != providerId)) {
        m_pendingRenameFrom = oldId;
        m_pendingRenameTo = providerId;
        // ★ 文案预算 520px（hint 是 520×18 单行、不换行、超长直接裁）。
        //   ⇒ **可执行的信息放最前**（"再点保存确认"），两个识别名放中间，
        //   "（迁移凭据）"垫底——真被裁掉时，用户仍知道下一步该做什么。
        //   实测：常态 id 400px；两个 24 字符的长 id 约 504px（刚好压线）。
        setHint("再点保存确认：识别名 " + oldId + "→" + providerId + "（迁移凭据）", kWarn);
        return;
    }

    const std::string target = AppConfig::CredentialTargetFor(providerId);

    // ② 凭据：key 非空 → 覆盖写；key 为空且已有 → 保持不变（轮换语义）；
    //    key 为空且凭据库无 → 环境变量兜底（§8.5.6）。
    //    ★ 顺序即优先级：凭据库永远先于环境变量。反过来的话，用户在面板里填的值
    //      会被一个他自己都忘了的 env 静默盖掉——那是最难诊断的一类失效。
    //    ★ §9.5.3 改名：key 框留空时的「保持不变」指的是**旧目标名下那把**，
    //      所以要先搬到新目标名（否则改名瞬间 = key 丢了）。
    bool keyFromEnv = false;
    bool wroteTarget = false;     // 本次是否往**新**目标名写过（失败回滚用）
    bool migratedKey = false;     // 新目标名的值来自旧目标名
    bool envNameStale = false;    // 改名后仍靠旧名的环境变量供 key（提示用）
    std::string envKey;
    std::string migrated;
    if (!key.empty()) {
        std::string credError;
        if (!creds::Write(ECDI::UTF8ToWide(target), key, credError)) {
            setHint("凭据写入失败：" + credError, kErrorDark);
            return;
        }
        wroteTarget = true;
    } else {
        bool haveValue = false;
        if (!oldTarget.empty()) {
            std::string readError;
            if (creds::Read(ECDI::UTF8ToWide(oldTarget), migrated, readError)) {
                std::string credError;
                if (!creds::Write(ECDI::UTF8ToWide(target), migrated, credError)) {
                    setHint("凭据迁移失败：" + credError, kErrorDark);
                    return;
                }
                wroteTarget = true;
                migratedKey = true;
                haveValue = true;
            }
        }
        if (!haveValue && !creds::Exists(ECDI::UTF8ToWide(target))) {
            if (ReadEnvProviderKey(providerId, envKey)) {
                keyFromEnv = true;
            } else if (!oldId.empty() && ReadEnvProviderKey(oldId, envKey)) {
                // 改名后变量名也变了（`ECDI_PROVIDER_<SAN>_KEY`）。env 是**来源**，
                // 搬不了——只能照旧值用，并明确告诉用户"变量名还是旧的"。
                // 不这么做的话，纯 env 供 key 的提供商一改名就永远保存不了。
                keyFromEnv = true;
                envNameStale = true;
            } else {
                // ★ 文案长度受 `settingsHint` 限制（520×18 单行、不换行、超长直接裁）：
                //   既有提示最长 476px，这里按同一预算写（实测 464px）。把变量名放在
                //   **最前**——它是唯一可执行的信息，被裁掉的必须是后缀。
                //   ★ 报的是**新**变量名：迁移之后用户要配的就是它。
                setHint("缺少环境变量 " + ProviderKeyEnvName(providerId), kErrorDark);
                return;
            }
        }
    }

    // ③ 解析 core 可执行文件（结果写进配置 ⇒ 下次无参启动不依赖 cwd）。
    std::filesystem::path coreExe;
    if (!ResolveCoreExecutable(coreExe)) {
        setHint("找不到 ecdi-core.exe（先构建：go build -o core/bin/ecdi-core.exe ./cmd/ecdi-core）",
                kErrorDark);
        return;
    }

    // ④ 写配置（v4 多提供商 + provider 1—N 模型；结构上无密钥字段）。
    bool providerTransportChanged = false;
    {
        const std::string prevId = !oldId.empty() ? oldId : m_editingProviderId;
        const ProviderConfig* prev = !prevId.empty() ? m_appConfig.Find(prevId) : m_appConfig.Find(providerId);
        if (prev) {
            const std::string prevFmt = IsValidApiFormat(prev->apiFormat) ? prev->apiFormat : std::string("openai-chat");
            providerTransportChanged = (prevFmt != apiFormat || prev->baseUrl != baseUrl);
        }
    }
    ProviderConfig pc;
    pc.id = providerId;
    pc.name = providerName;
    pc.baseUrl = baseUrl;
    pc.apiFormat = apiFormat;
    // ★★ v4（2026-10-27）第三步：合并来源是**正在编辑的那一条**，不是 `oldId`。
    //   `oldId` 只在改名时非空 ⇒ 拿它当合并源的话，普通保存（改个容量、加个模型）
    //   根本不进这段，`pc.models` 就只剩表单这一个，而 Save 走 `Upsert` 整条替换
    //   ⇒ 同家其它模型被静默冲掉（这正是拆层后最容易踩的一脚）。
    //   规则：表单这个模型**顶替**正在编辑的那个（`m_editingModelName`），其余原样保序。
    const std::string mergeFrom = !oldId.empty() ? oldId : m_editingProviderId;
    if (!mergeFrom.empty()) {
        if (const ProviderConfig* e = m_appConfig.Find(mergeFrom)) {
            for (const auto& m : e->models) {
                // ① 正在编辑的那个 ⇒ 让位给表单值（改容量 / 改名都走这里）。
                if (!m_editingModelName.empty() && m.name == m_editingModelName) continue;
                // ② 与表单新名字撞车（把 A 改名成已存在的 B）⇒ 拒绝。放过去的话
                //    models 里会出现两个同名项，而 activeModel/弹窗都按名字找
                //    ⇒ 永远只有第一个能被切到，第二个是删不掉的影子。
                if (m.name == model) {
                    setHint("该提供商下已有模型 " + model + "（换个名字，或先在列表里选它）",
                            kErrorDark);
                    return;
                }
                pc.models.push_back(m);
            }
        }
    }
    pc.models.push_back(ModelConfig{model, context, maxOutput, thinkingStyle, thinkingEffort});
    pc.activeModel = model;
    pc.credentialTarget = target;
    // ★ 改名必须**就地替换**：`Upsert` 按新 id 找不到会追加，旧项会留下来变成
    //   一家"打不通的幽灵"（凭据已被搬走、id 又指向不存在的端点参数）。
    //   就地替换同时保住了「providers 顺序 = 编辑序」。
    ProviderConfig beforeRename;   // 回滚快照（仅在 oldId 非空时有意义）
    const std::string defaultBefore = m_appConfig.defaultProviderId;
    bool renamed = false;
    if (!oldId.empty()) {
        for (auto& e : m_appConfig.providers) {
            if (e.id != oldId) continue;
            beforeRename = e;
            e = pc;
            renamed = true;
            break;
        }
    }
    if (!renamed) m_appConfig.Upsert(pc);
    m_appConfig.defaultProviderId = providerId;
    // ★ 2026-11-18：记录 API Key 是否实际变更。running 中的 core 凭据仅在 spawn 时
    //   从 ECDI_PROVIDER_<SAN>_KEY 注入；若 key 改了还走 RequestModelSwitch 热切换，
    //   既会被"已是当前模型"拦掉，core 进程里也仍是旧 key ⇒ 必须重起会话注入新 key。
    bool keyChanged = false;
    if (!key.empty()) {
        auto prevIt = m_providerKeys.find(providerId);
        keyChanged = (prevIt == m_providerKeys.end() || prevIt->second != key);
        m_providerKeys[providerId] = key;
    } else if (migratedKey) {
        m_providerKeys[providerId] = migrated;
    } else if (keyFromEnv) {
        // env 来的 key 也进缓存：spawn 时要靠它注入 ECDI_CORE_KEY（无 key 的 core 直接
        // exit 2），「切走再切回」也靠它。只在内存，不落任何文件。
        m_providerKeys[providerId] = envKey;
    }
    if (!oldId.empty()) m_providerKeys.erase(oldId);
    const std::string plannerProvBefore = m_appConfig.plannerProviderId;
    const std::string plannerModelBefore = m_appConfig.plannerModel;
    const std::string execProvBefore = m_appConfig.executorProviderId;
    const std::string execModelBefore = m_appConfig.executorModel;
    if (!oldId.empty()) {
        if (m_appConfig.plannerProviderId == oldId) m_appConfig.plannerProviderId = providerId;
        if (m_appConfig.executorProviderId == oldId) m_appConfig.executorProviderId = providerId;
    }
    if (!m_editingModelName.empty() && m_editingModelName != model) {
        if (m_appConfig.plannerProviderId == providerId && m_appConfig.plannerModel == m_editingModelName) {
            m_appConfig.plannerModel = model;
        }
        if (m_appConfig.executorProviderId == providerId && m_appConfig.executorModel == m_editingModelName) {
            m_appConfig.executorModel = model;
        }
    }
    const std::string defaultWorkspaceBefore = m_appConfig.defaultWorkspace;
    m_appConfig.defaultWorkspace = workspaceNorm;
    m_appConfig.permissionMode = permissionMode;
    m_appConfig.allowReadOnlyCmds = (allowReadOnlyText == "on");
    m_appConfig.liveStepFold = liveStepFold;
    if (m_sess) {
        m_sess->liveStepFold = m_appConfig.liveStepFold;
        m_foldDirty = true;
    }
    m_appConfig.corePath = coreExe.generic_string();
    std::string saveError;
    if (!m_appConfig.Save(saveError)) {
        // ★★ 规格 9.5.3「任一步失败 ⇒ 全量回滚，禁止配置文件已改、凭据没迁」。
        //   这里反过来也一样：凭据已搬、配置没落盘 ⇒ 必须把新目标名删掉并还原
        //   内存里的配置项，否则下次启动会按**旧** id 找凭据，而它已经不在了。
        if (wroteTarget) {
            std::string ignored;
            creds::Delete(ECDI::UTF8ToWide(target), ignored);
        }
        if (renamed) {
            for (auto& e : m_appConfig.providers) {
                if (e.id != providerId) continue;
                e = beforeRename;
                break;
            }
        }
        // 默认提供商也还原：它可能指向**别的**一家，不能想当然写成改名源。
        m_appConfig.defaultProviderId = defaultBefore;
        m_appConfig.plannerProviderId = plannerProvBefore;
        m_appConfig.plannerModel = plannerModelBefore;
        m_appConfig.executorProviderId = execProvBefore;
        m_appConfig.executorModel = execModelBefore;
        m_appConfig.defaultWorkspace = defaultWorkspaceBefore;
        setHint("配置写入失败：" + saveError, kErrorDark);
        return;
    }
    m_editingProviderId = providerId;
    // ★ v4 第三步：保存成功后「编辑目标」= 刚保存的这个模型（它就是新的激活项）。
    //   不更新的话，下一次保存会把 m_editingModelName（旧名）当成要替换的目标，
    //   于是"再存一次"变成"加一个同名的新模型"。
    m_editingModelName = model;
    RebuildSettingsModelList();
    SyncOrchDraftFromConfig();
    m_orchListDirty = true;
    m_pendingRenameFrom.clear();
    m_pendingRenameTo.clear();

    // ⑤ 删旧目标名：**放在配置落盘之后**。规格 9.5.3 原文把它排在落盘之前，
    //   这里刻意调换——先删旧再落盘，一旦 Save 失败就是「旧凭据没了、新配置没写」
    //   的双向丢失；而先写新、后删旧，最坏只留一个**孤儿旧目标名**（可诊断、无损）。
    //   删失败不阻断连接：配置与凭据都已正确，孤儿只是卫生问题，但要如实说出来。
    bool orphanOldTarget = false;
    if (!oldId.empty() && !oldTarget.empty()) {
        std::string delError;
        if (!creds::Delete(ECDI::UTF8ToWide(oldTarget), delError)) orphanOldTarget = true;
    }
    // 改名的结果走**通知行**，不写 hint：hint 住在面板里，而成功路径紧接着就
    //   关面板 ⇒ 写进 hint 等于没写（用户看不到）。这也是既有那几条「已保存并
    //   连接…」其实只在探针里可读的原因——它们从来没被画出来过。
    //   ★ 三件事都要能看见：改名本身 / env 变量名没跟着改（否则下次会莫名缺 key）/
    //     旧目标名残留（卫生问题，不影响功能）。
    const auto emitRenameNotice = [&]() {
        if (!renamed) return;
        std::string note = "[已改名：" + oldId + " → " + providerId + "]";
        if (envNameStale) note += " [环境变量仍是旧名 " + ProviderKeyEnvName(oldId) + "]";
        if (orphanOldTarget) note += " [旧凭据未删净]";
        AddNoticeRow(note, kDarkMuted);
    };

    // ⑥ 连接：无 live 会话 ⇒ 新建（env 注入走统一路径）；已有支持热切换的
    //    live 会话 ⇒ 发 model 切换请求（I11：排队语义由 RequestModelSwitch 处理）。
    // ★ 提示语带 key 来源（§8.5.6）：env 兜底是**隐式**来源，不写出来的话，
    //   用户下次打开面板只会看到「key 框是空的」却连得上，无从判断为什么。
    // ★ 文案预算 520px（hint 是 520×18 单行、不换行、超长直接裁；既有最长 476px）。
    //   带来源的三条实测 239 / 490 / 453px —— 已到预算边缘，所以 env 分支连
    //   「/ 模型名」「当前…会话」都省掉；再加修饰词就会被裁。
    auto rebuildCoreArgs = [&]() {
        m_options.coreArgs = "--base-url=" + baseUrl + " --api-format=" + apiFormat +
                             " --model=" + model + " --provider-id=" + providerId;
        if (context > 0) m_options.coreArgs += " --context=" + std::to_string(context);
        if (maxOutput > 0) m_options.coreArgs += " --max-output=" + std::to_string(maxOutput);
        if (!thinkingStyle.empty()) m_options.coreArgs += " --thinking-style=" + thinkingStyle;
        if (!thinkingEffort.empty()) m_options.coreArgs += " --thinking-effort=" + thinkingEffort;
        m_options.coreArgs += kCoreAgentArgs;   // ★ v5：同 `kCoreAgentArgs`（两处装配必须一致）
        m_options.coreArgs += " --permission-mode=" + m_appConfig.permissionMode;   // ★ v7
        if (m_appConfig.allowReadOnlyCmds) {
            m_options.coreArgs += " --allow-readonly-commands";
        }
        AppendOrchestratorArgs(m_options.coreArgs);
    };
    const bool hasLive = m_sess && m_sess->originKind == "live" && m_sess->writer;
    if (m_appConfig.orchestratorEnabled) {
        std::string resolvedArgs;
        std::string resolvedKey;
        std::string resolvedDisplay;
        if (ResolveCoreLaunchConfig(resolvedArgs, resolvedKey, resolvedDisplay)) {
            m_options.corePath = coreExe;
            m_options.coreArgs = resolvedArgs;
            m_coreApiKey = resolvedKey;
        } else {
            rebuildCoreArgs();
        }
        const bool touchesOrchProvider =
            (providerId == m_appConfig.plannerProviderId ||
             providerId == m_appConfig.executorProviderId ||
             (!oldId.empty() && (oldId == m_appConfig.plannerProviderId ||
                                 oldId == m_appConfig.executorProviderId)));
        const bool mustRestart =
            !hasLive || (touchesOrchProvider && (keyChanged || providerTransportChanged || renamed));
        if (mustRestart) {
            Session* live = CreateSessionFromOptions();
            if (!live) {
                setHint("core 启动失败（见 core-stderr 日志）", kErrorDark);
                return;
            }
            SwitchToSessionByPtr(live);
        } else if (m_sess) {
            // ★★ 2026-12：**保存成功但没重启 core** ⇒ 参数改动必须推给运行中的 core。
            //   缺这一段时的实测链条：编排会话里把 executor 的输出上限从 4396 改成
            //   265000 保存 → 配置文件确实变了、`m_options.coreArgs` 也换成新值，
            //   但 live core 的 executorCfg.MaxOutput 还是 4396 ⇒ 继续对话照旧按
            //   4396 截断（「保存成功了却不生效」）。单模型分支下面有
            //   RequestModelSwitch，编排分支原本**没有**任何等价动作。
            //   ★ 走 SendModelSwitch（带 role）而不是 RequestModelSwitch：后者不带
            //     role（永远落到 planner），且会被「已是当前模型」的 (provider, model)
            //     名字比对拦掉——同名改参数（正是本场景）100% 被静默吞掉。
            //   ★ 参数从 m_appConfig 现读（Save 已 Upsert，取到的就是刚保存的新值）；
            //     思考强度按角色取 EffectiveRoleThinkingEffort（与启动装配同一取法）。
            if (!m_sess->hasModelCap) {
                AddNoticeRow(
                    "[当前 core 不支持热切换（cap 未声明），模型参数修改将在重启会话后生效]",
                    kDarkMuted);
            } else {
                // 角色当前 (provider, model) 优先取会话里 core 回显的真值（hello /
                // orchestrator 事件 / model ack），空才回落配置——配置是"用户想要的"，
                // 会话值才是"core 里实际生效的"。
                const std::string plannerProv = !m_sess->orchPlannerProvider.empty()
                    ? m_sess->orchPlannerProvider : m_appConfig.plannerProviderId;
                const std::string plannerModel = !m_sess->orchPlannerModel.empty()
                    ? m_sess->orchPlannerModel : m_appConfig.plannerModel;
                const std::string execProv = !m_sess->orchExecutorProvider.empty()
                    ? m_sess->orchExecutorProvider : m_appConfig.executorProviderId;
                const std::string execModel = !m_sess->orchExecutorModel.empty()
                    ? m_sess->orchExecutorModel : m_appConfig.executorModel;
                const ModelConfig* savedMc = nullptr;
                if (const ProviderConfig* savedPc = m_appConfig.Find(providerId)) {
                    for (const auto& m : savedPc->models) {
                        if (m.name == model) { savedMc = &m; break; }
                    }
                }
                if (!savedMc) {
                    // 理论到不了（上面刚校验过模型非空）；防御：不发请求也别静默。
                    AddNoticeRow("[模型参数未推送：配置里找不到 " + providerId + " / " + model + "]",
                                 kErrorDark);
                } else {
                    const auto tryEnqueueRole = [&](const std::string& role,
                                                    const std::string& roleProv,
                                                    const std::string& roleModel) {
                        if (roleProv != providerId || roleModel != model) return false;
                        EnqueueModelSwitch(Session::QueuedModelSwitch{
                            providerId, model, role, true, savedMc->thinkingStyle,
                            EffectiveRoleThinkingEffort(role, savedMc)});
                        return true;
                    };
                    // 两个角色独立判：planner 与 executor 恰好同一 (provider, model)
                    // 时也要发两条（core 里是两份独立 cfg，role 是唯一的寻址键）。
                    const bool qPlanner = tryEnqueueRole("planner", plannerProv, plannerModel);
                    const bool qExecutor = tryEnqueueRole("executor", execProv, execModel);
                    if (qPlanner || qExecutor) {
                        const bool busyBefore = (m_sess->coreState != "idle" ||
                                                 !m_sess->pendingWorkspaceId.empty());
                        const bool inFlightBefore = !m_sess->pendingModelId.empty();
                        SendPendingModelSwitchIfIdle();
                        if (busyBefore) {
                            AddNoticeRow("[模型参数更新已排队（本轮结束后生效）]", kDarkMuted);
                        } else if (inFlightBefore) {
                            AddNoticeRow("[模型参数更新已排队（等待前一条切换确认）]", kDarkMuted);
                        }
                    }
                    // 本次保存的模型不属于任何编排角色 ⇒ 只落盘、不发请求（正确行为）。
                }
            }
        }
        setHint(keyFromEnv ? "已保存；key 来自环境变量"
                           : "已保存：" + providerId + " / " + model,
                kDarkMuted);
        SetSettingsVisible(false);
        m_modelListDirty = true;
        emitRenameNotice();
        return;
    }
    // ★ 改名后**不能**走热切换：core 的提供商注册表在 spawn 时按 id 建好，
    //   运行中的 core 不认识新 id ⇒ 发过去只会拿到 ok:false。改走重开会话
    //   （新 core 用新 id 起）——规格 9.5.3 第 5 步的「按 cap 决定」在这里
    //   由"改名"直接决定，不看 cap。
    const bool liveOnRenamed = !oldId.empty() && m_sess && m_sess->providerId == oldId;
    if (hasLive && m_sess->hasModelCap && !liveOnRenamed && !keyChanged && !providerTransportChanged) {
        rebuildCoreArgs();
        auto keyIt = m_providerKeys.find(providerId);
        if (keyIt != m_providerKeys.end()) {
            m_coreApiKey = keyIt->second;   // 新 provider 成为默认 ⇒ ECDI_CORE_KEY 跟随
        }
        setHint(keyFromEnv ? "已保存；正在切换到 " + providerId + "（key 来自环境变量）"
                           : "已保存；正在切换到 " + providerId + " / " + model,
                kDarkMuted);
        SetSettingsVisible(false);
        emitRenameNotice();
        if (m_sess->providerId == providerId && m_sess->modelName == model) {
            const bool busyBefore = (m_sess->coreState != "idle" ||
                                     !m_sess->pendingWorkspaceId.empty());
            const bool inFlightBefore = !m_sess->pendingModelId.empty();
            EnqueueModelSwitch(Session::QueuedModelSwitch{providerId, model});
            SendPendingModelSwitchIfIdle();
            if (busyBefore) {
                AddNoticeRow("[模型参数更新已排队（本轮结束后生效）]", kDarkMuted);
            } else if (inFlightBefore) {
                AddNoticeRow("[模型参数更新已排队（等待前一条切换确认）]", kDarkMuted);
            }
        } else {
            // ★ v4：切到刚保存的那个模型（`model` 是表单值，可能不是该家的激活项）。
            RequestModelSwitch(providerId, model);
        }
        return;
    }
    if (hasLive && !m_sess->hasModelCap && !liveOnRenamed && !keyChanged && !providerTransportChanged) {
        rebuildCoreArgs();
        setHint(keyFromEnv
                    ? "已保存；core 不支持热切换，重启后生效（key 来自环境变量）"
                    : "已保存；当前 core 不支持热切换（cap 未声明），重启会话后生效",
                kDarkMuted);
        SetSettingsVisible(false);
        emitRenameNotice();
        return;
    }
    {
        auto keyIt = m_providerKeys.find(providerId);
        if (keyIt != m_providerKeys.end()) m_coreApiKey = keyIt->second;
        m_options.corePath = coreExe;
        rebuildCoreArgs();
        Session* live = CreateSessionFromOptions();
        if (!live) {
            setHint("core 启动失败（见 core-stderr 日志）", kErrorDark);
            return;
        }
        SwitchToSessionByPtr(live);
    }
    setHint(keyFromEnv ? "已保存并连接；key 来自环境变量"
                       : "已保存并连接：" + providerId + " / " + model,
            kDarkMuted);
    SetSettingsVisible(false);
    m_modelListDirty = true;
    // ★ 放在**切到新会话之后**：通知行写的是活动会话的转录，切走前写会落到
    //   用户已经离开的那个会话里（等于没看见）。
    emitRenameNotice();
    if (keyChanged && hasLive) {
        AddNoticeRow("[API Key 已更新，已用新凭据重连：" + providerId + " / " + model + "]",
                     kDarkMuted);
    }
}

std::string HarnessApp::ProviderDisplayName(const ProviderConfig& pc) {
    // 界面**唯一**的取名入口（规格 9.5.2：name 空 ⇒ 回落 id，不引入"无名"状态）。
    return pc.name.empty() ? pc.id : pc.name;
}

std::string HarnessApp::ProviderDisplayLabel(const std::string& providerId) const {
    // ★ 配置里没有这个 id 时原样返回：历史会话、刚被删掉的提供商、回放夹具都会
    //   走到这里。返回空串会让副标题/卡片出现「 › deepseek-chat」这种半截话，
    //   比显示一个裸 id 难读得多。
    if (const ProviderConfig* pc = m_appConfig.Find(providerId)) {
        return ProviderDisplayName(*pc);
    }
    return providerId;
}

bool HarnessApp::ValidateProviderId(const std::string& id, std::string& why) {
    // 规格 9.5.2 的字符集。**不用**更宽松的规则：id 会变成环境变量片段
    // （非字母数字 → '_'），也会进凭据目标名，所以能用的字符越少越好。
    if (id.empty()) {
        why = "不能为空";
        return false;
    }
    if (id.size() > 64) {
        why = "太长（≤64 字节）";
        return false;
    }
    for (char c : id) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) {
            why = "只能含字母数字和 . _ -（无空白/中文/斜杠）";
            return false;
        }
    }
    return true;
}

std::string HarnessApp::EnvSanitizeProviderId(const std::string& id) {
    // 与 core 的 sanitizeProviderID 同一条规则（非字母数字 → '_'，大写）。
    // 两份实现是必须的（环境变量名不能带 '.'），规则只此一条，注释互指。
    std::string out;
    out.reserve(id.size());
    for (char c : id) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9');
        out.push_back(ok ? static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c) : '_');
    }
    return out;
}

std::string HarnessApp::ProviderKeyEnvName(const std::string& providerId) {
    // 与 core 的启动扫描同名（main.go 扫 `ECDI_PROVIDER_*_KEY`）——core 侧零改动。
    // 名字里带 sanitize 后的 id：这就是 §9.5 那条「唯一性要按 sanitize 后判」的同一处约束。
    return "ECDI_PROVIDER_" + EnvSanitizeProviderId(providerId) + "_KEY";
}

bool HarnessApp::ReadEnvProviderKey(const std::string& providerId, std::string& out) {
    // ★ 只读**本进程继承来的**环境变量，不读注册表：用户设了但当前进程没继承到
    //   （setx 之后旧 shell 起的 GUI）时，这里必须返回 false——让上层如实报缺失，
    //   而不是给一个「看起来配好了」的假象（陈旧值陷阱，规格 §8.5.6）。
    // ★ 已知边界：`AppSession` 每次 spawn 也会把这些变量写进**本进程**环境
    //   （R-5 的启动环境层，值取自凭据库）。所以「凭据库里的 key 被外部删掉、
    //   但本进程早先注入过」时，这里仍能读到——值是对的、spawn 也确实会用它，
    //   故判据不受影响；只是「来源」标签描述的是**spawn 时用哪里的值**，
    //   不是这条值最初由谁录入。不做来源追踪是刻意的：那需要启动快照 + 探针钩子，
    //   而收益只覆盖一个自愈场景（重启后该变量自然消失）。
    const std::wstring name = ECDI::UTF8ToWide(ProviderKeyEnvName(providerId));
    wchar_t buf[1024];
    const DWORD n = GetEnvironmentVariableW(name.c_str(), buf, 1024);
    if (n == 0 || n >= 1024) return false;   // 不存在 / 超长（setx 的 1024 截断同源）
    std::string value = ECDI::WideToUTF8(std::wstring(buf, n));
    if (value.empty()) return false;
    out = std::move(value);
    return true;
}

void HarnessApp::CacheProviderKeys() {
    // 凭据库 → m_providerKeys（已有缓存的不覆盖——设置面板刚写入的值更新）。
    // ★ 2026-10-27（§8.5.6）：凭据库没有时回落到环境变量。否则「只用环境变量供 key」
    //   的提供商永远进不了这张表 ⇒ AppSession 不注入它的 URL ⇒ core 注册表里没有它
    //   ⇒ 切过去恒回「未知提供商」。兜底必须在**同一处**发生，不能只修保存路径。
    for (const auto& pc : m_appConfig.providers) {
        if (m_providerKeys.count(pc.id)) continue;
        std::string key;
        std::string err;
        if (creds::Read(ECDI::UTF8ToWide(pc.credentialTarget), key, err)) {
            m_providerKeys[pc.id] = key;
            continue;
        }
        std::string envKey;
        if (ReadEnvProviderKey(pc.id, envKey)) {
            m_providerKeys[pc.id] = envKey;
        }
    }
}

void HarnessApp::RebuildModelList() {
    if (!m_hud.modelList) return;
    while (m_hud.modelList->GetChildCount() > 0) {
        m_hud.modelList->RemoveChild(m_hud.modelList->GetChildAt(0));
    }
    // ★★ P4 H：右栏改**只读卡**（当前 提供商/模型/容量/输出上限）——切换入口
    //   收敛到顶栏 chip 浮窗（P3.6 的逐行切换列表退役；两处入口必然漂移）。
    const Session* s = m_sess;
    auto addRow = [this](const std::string& label, const std::string& value) {
        auto row = std::make_unique<ECDI::Panel>();
        row->SetSize(176, 18);
        row->SetLayout(std::make_unique<ECDI::HorizontalLayout>(2, false, 0));
        auto l = std::make_unique<ECDI::Label>(label);
        l->SetTextColor(kDarkMuted);
        l->SetFont(harness::SansFont(harness::kFontMicro));
        l->SetSize(70, 18);
        row->AddChild(std::move(l));
        auto v = std::make_unique<ECDI::Label>(value);
        v->SetTextColor(kDarkInk);
        v->SetFont(harness::SansFont(harness::kFontMicro));
        v->SetSize(104, 18);
        v->SetStretch(1);
        row->AddChild(std::move(v));
        m_hud.modelList->AddChild(std::move(row));
    };
    addRow("提供商", s && !s->providerId.empty() ? ProviderDisplayLabel(s->providerId) : "—");
    addRow("模型", s && !s->modelName.empty() ? s->modelName : "—");
    if (s && s->ctxCapacity > 0) {
        addRow("容量", std::to_string(s->ctxCapacity) + " tok");
    } else {
        addRow("容量", "—");
    }
    const ProviderConfig* pc =
        s ? m_appConfig.Find(s->providerId) : nullptr;
    addRow("输出上限",
           pc && pc->ActiveMaxOutput() > 0 ? std::to_string(pc->ActiveMaxOutput()) : "—");
    m_inspectorLayoutDirty = true;
    if (ECDI::Widget* parent = m_hud.modelList->GetParent()) parent->Arrange();
    RequestRepaint();
}


// ── ★★ 2026-10-30（浮层迁移，docs/overlay-migration-plan.md §4）：模型下拉改走
//    `Window::ShowOverlay`（Normal 层）——每次打开**现建**，关闭即销毁。
// ★ 为什么下拉可以走全量（而模态不行）：它的内容本来就每次打开重建
//   （`RebuildModelPopupList`），没有需要跨开关存活的句柄；换来的三件事都是白拿：
//   ① 恒在内容之上（不再依赖「最后 AddChild = 最上层」）；
//   ② **点外关闭**（现状点外面什么都不发生，下拉的通用语义是关掉）；
//   ③ 打开时焦点进搜索框（`ShowOverlay` 把焦点交给首个可聚焦控件）——直接能打字过滤。
// ★ `exemptWidget = modelChip`：点 chip 自身走既有 toggle，不能被「点外关闭」抢先
//   关掉再重新打开（那样看起来像点了没反应）。
// ★ 位置**不用**框架的 `anchorWidget`：锚点模式只会把 X 钉在 chip 左缘（本仓要的是
//   **右对齐**——弹窗 340 宽、chip 200 宽，右对齐才不会向右突出到窗口外）。手算，
//   锚 = chip 的**绝对几何**（客户区坐标）。
// ★★ 2026-11-01（用户反馈「点开的位置不对」）：此前锚的是 `m_scroll`——**转录视口**，
//   不是顶栏。于是弹窗落在「中栏转录区的右上角」：实测客户区 x 532..872 / y 142..274，
//   而 chip 在 x 847..1044 / y 8..30 ⇒ 横向偏左 172px、纵向偏下 112px，看上去像
//   "凭空浮在正文中间"。原注释写的是「要『贴视口右上角』」——这句话没错，错在把
//   "视口"理解成了正文视口；下拉的通用语义是锚在**触发它的那个控件**上。
//   ★ 用绝对坐标而不是"父容器内坐标"：chip 在顶栏 HorizontalLayout 里，重排会让它的
//     位置随时变；绝对坐标读的是**已定稿的本帧几何**，resize / 主题切换后重算一次即跟随。
void HarnessApp::RepositionModelPopup() {
    if (!m_hud.modelPopup) return;
    const int pw = m_hud.modelPopup->GetWidth();
    const int ph = m_hud.modelPopup->GetHeight();

    int x = 0;
    int y = 0;
    if (m_hud.modelChip) {
        const ECDI::Point c = m_hud.modelChip->GetAbsolutePosition();
        // ★★ 2026-12-02（chip 回顶栏）：chip 现在在窗口**顶部**，弹窗只能向**下**展开。
        //   改前是「左缘对齐 chip、挂在 chip 上沿」（chip 在 Composer 左下角时唯一定向）。
        //   旧判据（`--overlay-probe` 的「弹窗底 ≤ chip 顶」）也随之翻转为「弹窗顶 ≥ chip 底」。
        //   横向改成**右缘对齐**：chip 就在顶栏最右侧，左对齐会被右边界夹回去
        //   （实测 1120 窗口下左对齐 clamp 到 772，与 chip 左缘 792 差 20px）。
        x = static_cast<int>(c.x) + m_hud.modelChip->GetWidth() - pw;
        y = static_cast<int>(c.y) + m_hud.modelChip->GetHeight() + harness::internal::kModelPopupDropGap;
    } else if (m_scroll) {
        // chip 缺失只可能发生在建树中途；退回旧口径，保底不把弹窗丢到 (0,0)。
        const ECDI::Point s = m_scroll->GetAbsolutePosition();
        x = static_cast<int>(s.x) + std::max(0, m_scroll->GetWidth() - pw - 12);
        y = static_cast<int>(s.y);
    }

    // 客户区夹取：右对齐会向左伸出 140px，窗口收窄时左缘可能进负区；
    //   纵向在矮窗口下（< 300 + chip 底）也要收住，否则底注被顶出可视区。
    if (m_window) {
        const ECDI::Size client = m_window->GetPlatformWindow().GetClientSize();
        const int cw = static_cast<int>(client.width);
        const int ch = static_cast<int>(client.height);
        x = std::clamp(x, 8, std::max(8, cw - pw - 8));
        y = std::clamp(y, 0, std::max(0, ch - ph - 8));
    }
    m_hud.modelPopup->SetPosition(x, y);
}

void HarnessApp::CloseModelPopup() {
    // ★ 句柄必须**同一处**清空：`HideOverlay` 只是把控件移进延迟销毁队列
    //   （帧末才析构），中间态里任何一次读取都是悬空指针。
    if (m_window && m_hud.modelPopup) {
        m_window->HideOverlay(m_hud.modelPopup);
    }
    m_hud.modelPopup = nullptr;
    m_hud.modelPopupList = nullptr;
    m_hud.modelSearch = nullptr;
    m_hud.modelPopupFoot = nullptr;
    m_modelPopupEntries.clear();
    m_modelPopupSelIdx = -1;
}

void HarnessApp::SetModelPopupOpen(bool open) {
    // 幂等：模型位与控件位一致就什么都不做（同 SetSidebarVisible）。
    //   ★ 「控件位」现在 = 句柄非空（浮层存在），不再是 `IsVisible()`。
    const bool shown = (m_hud.modelPopup != nullptr);
    if (m_modelPopupOpen == open && shown == open) {
        return;
    }
    if (!open) {
        m_modelPopupOpen = false;
        CloseModelPopup();
        RequestRepaint();
        return;
    }
    if (!m_window || !m_scroll) return;
    m_modelPopupOpen = true;
    if (m_moreMenuOpen) SetMoreMenuOpen(false);   // 互斥：两处下拉不同开
    if (m_thinkingPopupOpen) SetThinkingPopupOpen(false);
    if (m_permissionPopupOpen) SetPermissionPopupOpen(false);
    auto pop = BuildModelPopup();
    pop->SetVisible(true);
    if (m_hud.modelSearch) m_hud.modelSearch->SetText("");
    RebuildModelPopupList();   // 内容随每次打开重建（行是动态的）

    ECDI::OverlayOptions options;
    options.layer = ECDI::OverlayLayer::Normal;
    options.lightDismiss = ECDI::LightDismissPolicy::PassThrough;
    options.exemptWidget = m_hud.modelChip;
    // ★★ 2026-10-30（`--overlay-probe` 首跑就抓到，`popup-dismiss` 相）：
    //   点外关闭是**框架**做的——`Application::OnMouseButtonDown` 在 Light Dismiss
    //   分支里直接调 `Window::HideOverlay(nullptr)`，**完全绕过** `SetModelPopupOpen(false)`。
    //   后果是模型位与控件位分家：`m_modelPopupOpen` 留在 true，而 `m_hud.modelPopup`
    //   指向的控件已进 `m_pendingDestroyOverlays`（帧末析构）⇒ **悬空指针**。
    //   下一次 `Relayout()` → `RepositionModelPopup()` 就是一次悬空读
    //   （`m_scroll` 每次滚动/尺寸变化都会走到）。
    //   `onClosed` 是框架给的唯一同步出口：在 `HideOverlay` 摘树之后、析构之前回调。
    //   ★ 只清状态、不回调 `CloseModelPopup()`——那会再进 `HideOverlay`，
    //     而此时 entry 已被 erase（返回 false，无害但绕）；清状态是唯一必要动作。
    //   ★★ 2026-11-26：新版 ECDI 默认启用浮层关闭动画（OverlayOptions::animate=true），
    //     `HideOverlay` 播完淡出后才异步回调 `onClosed`。按 `thisPopup` 指针守卫：
    //     若期间已重建/新开弹窗（如 `RebuildUi` 切主题），旧弹窗的延迟 `onClosed` 不得
    //     误清新弹窗的模型位与句柄。
    ECDI::Widget* const thisPopup = pop.get();
    options.onClosed = [this, thisPopup] {
        if (m_hud.modelPopup != thisPopup) return;
        m_modelPopupOpen = false;
        m_hud.modelPopup = nullptr;
        m_hud.modelPopupList = nullptr;
        m_hud.modelSearch = nullptr;
        m_hud.modelPopupFoot = nullptr;
        m_modelPopupEntries.clear();
        m_modelPopupSelIdx = -1;
    };
    if (!m_window->ShowOverlay(std::move(pop), options)) {
        // 失败 ⇒ 状态必须回退，否则模型位说「开着」而屏幕上没有（下一次 ESC 会
        //   走到一个空分支上）。
        m_modelPopupOpen = false;
        m_hud.modelPopup = nullptr;
        m_hud.modelPopupList = nullptr;
        m_hud.modelSearch = nullptr;
        m_hud.modelPopupFoot = nullptr;
        m_modelPopupEntries.clear();
        m_modelPopupSelIdx = -1;
        return;
    }
    RepositionModelPopup();   // ShowOverlay 之后才有真实几何可读
    RequestRepaint();
}


void HarnessApp::UpdateModelPopupSelection(int newIdx) {
    if (m_modelPopupEntries.empty()) {
        m_modelPopupSelIdx = -1;
        return;
    }
    m_modelPopupSelIdx = std::clamp(newIdx, 0, static_cast<int>(m_modelPopupEntries.size()) - 1);
    for (size_t i = 0; i < m_modelPopupEntries.size(); ++i) {
        ECDI::Button* btn = m_modelPopupEntries[i].btn;
        if (!btn) continue;
        const bool sel = (static_cast<int>(i) == m_modelPopupSelIdx);
        btn->SetStyle(ECDI::ButtonStyleOverride{
            .background = sel ? kToolHeaderHover : kPanel2,
            .border = sel ? kDarkAccent : kLine,
            .borderWidth = 1.0f,
            .cornerRadius = kRadiusBtn,
            .pressedBackground = kToolHeaderPressed,
            .hoverBackground = kToolHeaderHover,
            .textAlignment = ECDI::TextAlignment::Left});
    }
    RequestRepaint();
}


void HarnessApp::RebuildModelPopupList() {
    if (!m_hud.modelPopupList) return;
    while (m_hud.modelPopupList->GetChildCount() > 0) {
        m_hud.modelPopupList->RemoveChild(m_hud.modelPopupList->GetChildAt(0));
    }
    m_modelPopupEntries.clear();
    m_modelPopupSelIdx = -1;
    const std::string q = m_hud.modelSearch ? m_hud.modelSearch->GetText() : "";
    // 同名检测：跨**提供商**相同 model 名 ⇒ 标黄 + 「同名×N」（同名跨家切换容易
    // 误点，这是唯一的防呆读数）。
    // ★ v4（2026-10-27）：按 `模型名 → 出现它的 provider 集合` 统计。同一家挂两个
    //   同名模型不该计入——那不会造成跨家误点，标黄反而是假警报。
    std::map<std::string, std::set<std::string>> owners;
    for (const auto& pc : m_appConfig.providers) {
        for (const auto& m : pc.models) owners[m.name].insert(pc.id);
    }
    // ★ §9.5：分组标签是**显示名**，同名两家再补 id 副标（规格 9.5.2）。
    std::map<std::string, int> nameCounts;
    for (const auto& pc : m_appConfig.providers) ++nameCounts[ProviderDisplayName(pc)];
    const std::string activeProv = m_sess ? m_sess->providerId : std::string();
    const std::string activeModel = m_sess ? m_sess->modelName : std::string();
    // ★ 列表区可用高：**不再写死**，取 `AppInternal.h` 的弹窗几何真相源
    //   （弹窗 300 / 标题 10..26 / 搜索 32..58 / 列表 64 起 210 高 / 底注 276）。
    //   ★ 2026-11-01：这里原先是本地 `constexpr 210`，与 `BuildModelPopup()` 里那串
    //     硬编码坐标各算一份——同一个几何被两处共建，标题一加就会对不上。
    //   超出的行不画，由底注说明"还有几项"。**不改弹窗几何**：它是不滚动的固定
    //   浮窗，加滚动等于换一套交互；等"提供商多到装不下"成为真实反馈再说。
    constexpr int kListMaxH = harness::internal::kModelPopupListMaxH;
    int y = 0;
    int rows = 0;
    int hidden = 0;
    int activeIdx = -1;
    const bool orchHit = q.empty() ||
                         std::string("双模型编排 orchestrator").find(q) != std::string::npos;
    if (orchHit && y + 28 <= kListMaxH) {
        std::string orchText;
        if (m_appConfig.orchestratorEnabled && !m_appConfig.plannerModel.empty() &&
            !m_appConfig.executorModel.empty()) {
            orchText = "● 双模型编排 · " + ClampDisplay(m_appConfig.plannerModel, 10) +
                       " → " + ClampDisplay(m_appConfig.executorModel, 10);
        } else if (!m_appConfig.plannerModel.empty() && !m_appConfig.executorModel.empty()) {
            orchText = "  双模型编排（已配置，点击开启）";
        } else {
            orchText = "  双模型编排（点击配置…）";
        }
        auto orchRow = std::make_unique<ECDI::Button>(orchText);
        orchRow->SetTextColor(m_appConfig.orchestratorEnabled ? kAccentInk : kDarkInk);
        orchRow->SetFont(harness::SansFont(harness::kFontSmall));
        orchRow->SetStyle(ECDI::ButtonStyleOverride{
            .background = m_appConfig.orchestratorEnabled ? kUserBg : kPanel2,
            .border = m_appConfig.orchestratorEnabled ? kDarkAccent : kLine,
            .borderWidth = 1.0f,
            .cornerRadius = kRadiusBtn,
            .pressedBackground = kToolHeaderPressed,
            .hoverBackground = kToolHeaderHover,
            .textAlignment = ECDI::TextAlignment::Left});
        orchRow->SetSize(320, 24);
        orchRow->SetPosition(0, y);
        y += 28;
        orchRow->SetOnClick([this] {
            SetModelPopupOpen(false);
            OpenSettingsPanel();
            SetSettingsTab(1);
        });
        if (m_appConfig.orchestratorEnabled && activeIdx < 0) {
            activeIdx = static_cast<int>(m_modelPopupEntries.size());
        }
        m_modelPopupEntries.push_back(ModelPopupEntry{orchRow.get(), "", "", false, true});
        m_hud.modelPopupList->AddChild(std::move(orchRow));
        ++rows;
    }
    for (const auto& pc : m_appConfig.providers) {
        // ★ 搜索命中：provider 的 id/显示名，或**任一**模型名。
        const bool provHit = q.empty() ||
                             pc.id.find(q) != std::string::npos ||
                             pc.name.find(q) != std::string::npos;
        if (y + 22 > kListMaxH) {
            hidden += static_cast<int>(pc.models.size());
            continue;
        }
        const std::string disp = ProviderDisplayName(pc);
        std::string groupText = ClampDisplay(disp, 22);
        if (nameCounts[disp] > 1) groupText += " (" + ClampDisplay(pc.id, 22) + ")";
        auto group = std::make_unique<ECDI::Label>(groupText);
        group->SetTextColor(kDarkMuted);
        group->SetFont(harness::SansFont(harness::kFontMicro));
        group->SetSize(320, 16);
        group->SetPosition(0, y);
        y += 18;
        m_hud.modelPopupList->AddChild(std::move(group));
        // ★ v4：一家 N 行，**每行一个模型**（v3 是一 provider 一行）。
        for (const auto& m : pc.models) {
            if (!provHit && m.name.find(q) == std::string::npos) continue;
            if (y + 28 > kListMaxH) {
                ++hidden;
                continue;
            }
            const bool isActive = (pc.id == activeProv && m.name == activeModel);
            const int dup = static_cast<int>(owners[m.name].size());
            std::string text = (isActive ? "● " : "  ") + m.name;
            if (m.context > 0) text += " · " + std::to_string(m.context / 1000) + "K";
            if (dup > 1) text += "  同名×" + std::to_string(dup);
            auto row = std::make_unique<ECDI::Button>(text);
            row->SetTextColor(dup > 1 ? kWarn : kDarkInk);   // 同名标黄
            row->SetFont(harness::SansFont(harness::kFontSmall));
            row->SetStyle(ECDI::ButtonStyleOverride{
                .background = kPanel2,
                .border = kLine,
                .borderWidth = 1.0f,
                .cornerRadius = kRadiusBtn,
                .pressedBackground = kToolHeaderPressed,
                .hoverBackground = kToolHeaderHover,
                // ★ 2026-11-01（用户裁决「改左对齐」）：列表项左对齐。
                //   `ButtonStyle::textAlignment` 的主题缺省是 **Center**（ButtonStyle.h:32
                //   的 C30-3），不显式给就居中——居中在"工具条按钮"上对，在"可选列表"
                //   上像标题。**必须显式写 Left，不得依赖枚举零值**（缺省恒由主题注入
                //   Center）。同 `AppHistory`/`AppSession` 行根的写法。
                .textAlignment = ECDI::TextAlignment::Left});
            row->SetSize(320, 24);
            row->SetPosition(0, y);
            y += 28;
            row->SetOnClick([this, pid = pc.id, name = m.name] {
                SetModelPopupOpen(false);
                RequestModelSwitch(pid, name);
            });
            if (isActive && activeIdx < 0) activeIdx = static_cast<int>(m_modelPopupEntries.size());
            m_modelPopupEntries.push_back(ModelPopupEntry{row.get(), pc.id, m.name, dup > 1});
            m_hud.modelPopupList->AddChild(std::move(row));
            ++rows;
        }
    }
    if (!m_modelPopupEntries.empty()) {
        UpdateModelPopupSelection(activeIdx >= 0 ? activeIdx : 0);
    }
    // 底注：溢出时说明还剩几项，否则回到常规说明。
    if (m_hud.modelPopupFoot) {
        m_hud.modelPopupFoot->SetText(
            hidden > 0
                ? "另有 " + std::to_string(hidden) + " 项未显示——用搜索缩小范围"
                : "↑↓ 选择 · Enter 切换 · 运行中自动排队");
    }
    if (rows == 0) {
        auto l = std::make_unique<ECDI::Label>("（无匹配——换个关键词，或去设置里加模型）");
        l->SetTextColor(kDarkMuted);
        l->SetFont(harness::SansFont(harness::kFontSmall));
        l->SetSize(320, 20);
        l->SetPosition(0, y);
        m_hud.modelPopupList->AddChild(std::move(l));
    }
    RequestRepaint();
}


void HarnessApp::UpdateModelChip() {
    if (!m_hud.modelChip || !m_sess) return;
    // ★ 2026-11-18（Codex 风格）：优先显示模型名（无模型名回落提供商显示名，去掉「 › ?」）；
    //   配合 ECDI AutoSize() 自适应胶囊宽度，并按窗口宽度上限夹取。
    std::string text;
    if (m_sess->providerId.empty()) {
        text = m_sess->modelName.empty() ? "—" : ClampDisplay(m_sess->modelName, 22);
    } else if (m_sess->modelName.empty()) {
        text = ClampDisplay(ProviderDisplayLabel(m_sess->providerId), 18);
    } else {
        text = ClampDisplay(m_sess->modelName, 22);
    }
    if (m_sess->hasOrchestratorCap && m_sess->orchestratorEnabled && !m_sess->orchestratorPhase.empty()) {
        const std::string prefix = (m_sess->orchestratorPhase == "execute") ? "[实施] " : "[规划] ";
        text = prefix + text;
    }
    // ★ 用量常驻（v4 分母 ctxCapacity——P3.6 只写不读的接线在这里补上）：
    //   分子与右栏百分比同口径（usageIn）。
    if (m_sess->ctxCapacity > 0 && m_sess->usageIn >= 0) {
        const long long pct =
            (m_sess->usageIn * 100 + m_sess->ctxCapacity / 2) / m_sess->ctxCapacity;
        text += " · " + std::to_string(pct) + "%";
    }
    // ★ 用 `﹀`(U+FE40，与思维链卡同款，Microsoft YaHei 有字形，不画 `□` 缺字块)。
    text += " \xEF\xB9\x80";
    const int rootW = m_window ? m_window->GetRootWidget().GetWidth() : 0;
    const int maxChipW = (rootW > 0 && rootW < 960) ? 130 : 220;
    const bool canMeasure = m_windowShown;
    const bool textChanged = (m_hud.modelChip->GetText() != text);
    if (canMeasure && !textChanged && maxChipW == m_lastModelChipMaxW &&
        m_hud.modelChip->GetHeight() == 22) {
        return;
    }
    if (canMeasure) m_lastModelChipMaxW = maxChipW;
    if (textChanged) {
        m_hud.modelChip->SetText(text);
    }
    const int prevW = m_hud.modelChip->GetWidth();
    m_hud.modelChip->AutoSize();
    const int wantW = std::clamp(m_hud.modelChip->GetWidth() + 12, 64, maxChipW);
    if (wantW != m_hud.modelChip->GetWidth() || m_hud.modelChip->GetHeight() != 22) {
        m_hud.modelChip->SetSize(wantW, 22);
    }
    if (wantW != prevW) {
        // ★★ 2026-12-02：chip 已回顶栏 ⇒ 重排的是顶栏，不是 Composer
        //   （旧代码在这里摸 `m_promptBar->RefreshLayout()`，chip 搬走后那是空转）。
        if (ECDI::Widget* parent = m_hud.modelChip->GetParent()) parent->Arrange();
    }
}

void HarnessApp::RebuildSettingsProviderList() {
    if (!m_hud.settingsProviderList) return;
    while (m_hud.settingsProviderList->GetChildCount() > 0) {
        m_hud.settingsProviderList->RemoveChild(m_hud.settingsProviderList->GetChildAt(0));
    }
    const std::string liveId = m_sess ? m_sess->providerId : std::string();
    // ★ §9.5：显示名可重复 ⇒ 同名两家在列表里必须能分辨（规格 9.5.2
    //   「凡出现同名的地方必须带副标」）。同名计数按**显示名**统计。
    std::map<std::string, int> nameCounts;
    for (const auto& pc : m_appConfig.providers) ++nameCounts[ProviderDisplayName(pc)];
    for (const auto& pc : m_appConfig.providers) {
        std::string marker = "○ ";
        if (pc.id == liveId) marker = "● ";   // ★ P4：用守卫式 liveId（原裸解引用 m_sess）
        if (pc.id == m_editingProviderId) marker += "[编辑中] ";
        // 行宽 500px（Button 定宽，GDI 尾部硬裁）⇒ 自己按码点截，别让 GDI 切半个汉字。
        const std::string disp = ProviderDisplayName(pc);
        std::string rowText = marker + ClampDisplay(disp, 22);
        if (nameCounts[disp] > 1) rowText += " (" + ClampDisplay(pc.id, 22) + ")";
        rowText += " · " + ClampDisplay(pc.ActiveModelName(), 24);
        auto row = std::make_unique<ECDI::Button>(rowText);
        row->SetTextColor(kDarkInk);
        row->SetFont(harness::SansFont(harness::kFontSmall));
        row->SetStyle(ECDI::ButtonStyleOverride{
            .background = kPanel2,
            .border = kLine,
            .borderWidth = 1.0f,
            .cornerRadius = kRadiusBtn,
            .pressedBackground = kToolHeaderPressed,
            .hoverBackground = kToolHeaderHover});
        row->SetSize(500, 24);
        const std::string pid = pc.id;
        row->SetOnClick([this, pid] {
            m_editingProviderId = pid;
            // ★ 换编辑目标 = 上一次的待确认改名作废（否则会拿 A→B 的确认去执行 A→C）。
            m_pendingRenameFrom.clear();
            m_pendingRenameTo.clear();
            if (const ProviderConfig* sel = m_appConfig.Find(pid)) {
                // ★ v4 第三步：编辑目标换成这家的**激活模型**——字段区预填的就是它，
                //   模型子列表的「编辑中」标记也落在它上面（两者必须同时改，否则
                //   列表标着 A 而字段里是 B，保存时替换谁就说不清了）。
                m_editingModelName = sel->ActiveModelName();
                if (m_hud.settingsProviderId) m_hud.settingsProviderId->SetText(sel->id);
                if (m_hud.settingsProviderName) {
                    m_hud.settingsProviderName->SetText(ProviderDisplayName(*sel));
                }
                if (m_hud.settingsBase) {
                    m_hud.settingsBase->SetText(sel->baseUrl);
                    if (m_hud.settingsApiFormat) {
                        m_hud.settingsApiFormat->SetText(
                            IsValidApiFormat(sel->apiFormat) ? sel->apiFormat : std::string("openai-chat"));
                    }
                    m_hud.settingsModel->SetText(sel->ActiveModelName());
                    if (m_hud.settingsContext) {
                        m_hud.settingsContext->SetText(
                            sel->ActiveContext() > 0 ? std::to_string(sel->ActiveContext()) : "");
                    }
                    if (m_hud.settingsMaxOut) {
                        m_hud.settingsMaxOut->SetText(
                            sel->ActiveMaxOutput() > 0 ? std::to_string(sel->ActiveMaxOutput())
                                                       : "");
                    }
                    if (m_hud.settingsThinkingStyle) {
                        m_hud.settingsThinkingStyle->SetText(sel->ActiveThinkingStyle());
                    }
                    if (m_hud.settingsThinkingEffort) {
                        m_hud.settingsThinkingEffort->SetText(sel->ActiveThinkingEffort());
                    }
                    if (m_hud.settingsKey) m_hud.settingsKey->SetText("");
                    if (m_hud.settingsHint) {
                        // ★ 2026-10-27（§8.5.6）：把 key 来源写在提示里。凭据库与环境变量
                        //   是两个不同去处，「空输入框但能连上」必须能解释得清；
                        //   「无」也要明说——否则用户看不出保存会失败。
                        // ★ 这里只报**类别**不报变量全名：hint 是 520px 单行，
                        //   带全名会被裁（全名在保存失败的提示里给）。
                        std::string src = "无（保存前需填 key）";
                        if (creds::Exists(ECDI::UTF8ToWide(sel->credentialTarget))) {
                            src = "凭据库";
                        } else {
                            std::string envKey;
                            if (ReadEnvProviderKey(sel->id, envKey)) src = "环境变量";
                        }
                        m_hud.settingsHint->SetText(
                            "编辑 " + pid + "——key 留空保持不变；来源：" + src);
                    }
                }
            }
            // ★★ 2026-11-05：不再在 OnClick 回调里拆树。
            //   RebuildSettingsProviderList() 首步就是 RemoveChild(GetChildAt(0))，
            //   会把**正被点击的 Button 自己**在 Down 与 Up 之间摘掉 ⇒ ForgetSubtree
            //   连清焦点 / 捕获 / hover 三条登记。实测后遗症：光标卡 IDC_SIZEWE、
            //   分割条拖拽不跟手、蓝线常亮，且只在「点过服务商行」之后出现。
            //   改为只置脏，由 OnReplayTick 在派发栈退出后重建（同 m_modelListDirty 族）；
            //   字段区上面的 SetText 仍即时生效，列表标记最多迟一帧（33ms）。
            //   ★ 编辑目标变了 ⇒ 模型子列表也跟着换，两个重建都在 tick 里做。
            m_settingsListDirty = true;
        });
        m_hud.settingsProviderList->AddChild(std::move(row));
    }
    // ★★ 2026-10-25 修复（实测反馈「上面空一大片」）：容器原来恒 108 高，
    //   空配置（首启）时就是一块纯空白——用户第一眼看到的是「设置页顶上
    //   空了一大片」，而不是「这里该有个提供商」。⇒ 空态给一行说明，高度
    //   改按行数收敛（空态 20，每行 24+4，4 行起钳到原 108）。
    if (m_appConfig.providers.empty()) {
        auto tip = std::make_unique<ECDI::Label>(
            "还没有提供商——填写下方字段，保存后出现在这里");
        tip->SetTextColor(kDarkMuted);
        tip->SetFont(harness::SansFont(harness::kFontSmall));
        tip->SetSize(500, 20);
        m_hud.settingsProviderList->AddChild(std::move(tip));
    }
    {
        const int rows = static_cast<int>(m_hud.settingsProviderList->GetChildCount());
        int listH = 20;   // 空态：一行说明
        if (!m_appConfig.providers.empty()) {
            listH = rows * 28 - 4;   // 每行 24 + 间隙 4
            if (listH > 108) listH = 108;   // 4 行起钳到原固定高（不撑破面板）
        }
        m_hud.settingsProviderList->SetSize(500, listH);
    }
    // ★ 顺序：先更新 extent（content 尺寸变了），再 Arrange（按新尺寸摆位）。
    //   反了的话 Arrange 用的是旧 extent，最后一行会被裁在视口外。
    if (m_hud.settingsSv) m_hud.settingsSv->UpdateContentExtent();
    if (ECDI::Widget* parent = m_hud.settingsProviderList->GetParent()) {
        parent->Arrange();
    }
}

// ── ★★ v4 第三步（2026-10-27）：模型子列表 ─────────────────────────────────
//   语义：列出**编辑目标那一家**挂的模型；点一行 = 把它填进下方字段、并记为编辑目标。
//   为什么必须有这张表（而不是"字段里那个就是全部"）：v4 的模型是**表**，字段一次
//   只装得下一个 ⇒ 没有它，用户既看不出这家有几个模型，也无从删掉其中一个。
//   拆层前"一个 provider 一个模型"，删提供商等于删模型，所以那时不需要它。
void HarnessApp::RebuildSettingsModelList() {
    if (!m_hud.settingsModelList) return;
    while (m_hud.settingsModelList->GetChildCount() > 0) {
        m_hud.settingsModelList->RemoveChild(m_hud.settingsModelList->GetChildAt(0));
    }
    const ProviderConfig* pc = m_appConfig.Find(m_editingProviderId);
    if (!pc) {
        auto tip = std::make_unique<ECDI::Label>("先在上方列表选择提供商，这里会列出它挂的模型");
        tip->SetTextColor(kDarkMuted);
        tip->SetFont(harness::SansFont(harness::kFontSmall));
        tip->SetSize(500, 20);
        m_hud.settingsModelList->AddChild(std::move(tip));
    } else if (pc->models.empty()) {
        // 正常路径不会到这（Load/迁移都保证至少一项）；留着是为了让"配置被手工清空"
        //   有个可读的样子，而不是一块空白面板。
        auto tip = std::make_unique<ECDI::Label>("这家还没有模型——填下方模型名，保存后出现在这里");
        tip->SetTextColor(kDarkMuted);
        tip->SetFont(harness::SansFont(harness::kFontSmall));
        tip->SetSize(500, 20);
        m_hud.settingsModelList->AddChild(std::move(tip));
    } else {
        for (const auto& m : pc->models) {
            // ★ 文案预算 500px（Button 定宽，超长由 GDI 尾部硬裁）：
            //   marker≈20 + 名≤22 字符(≈154) + 「[编辑中]」(≈73) + 两段容量(≈170)
            //   ≈ 420px，留得住余量。名按码点截，别让 GDI 切半个汉字。
            std::string text = (m.name == pc->activeModel ? "● " : "○ ");
            text += ClampDisplay(m.name, 22);
            if (m.name == m_editingModelName) text += "  [编辑中]";
            text += " · 上下文 " + (m.context > 0 ? std::to_string(m.context) : std::string("未设"));
            text += " · 输出 " +
                    (m.maxOutput > 0 ? std::to_string(m.maxOutput) : std::string("默认"));
            auto row = std::make_unique<ECDI::Button>(text);
            // 「编辑中」标黄：它决定保存时**替换谁**，看错就是改错模型。
            row->SetTextColor(m.name == m_editingModelName ? kWarn : kDarkInk);
            row->SetFont(harness::SansFont(harness::kFontSmall));
            row->SetStyle(ECDI::ButtonStyleOverride{
                .background = kPanel2,
                .border = kLine,
                .borderWidth = 1.0f,
                .cornerRadius = kRadiusBtn,
                .pressedBackground = kToolHeaderPressed,
                .hoverBackground = kToolHeaderHover});
            row->SetSize(500, 24);
            row->SetOnClick([this, name = m.name] {
                m_editingModelName = name;
                const ProviderConfig* cur = m_appConfig.Find(m_editingProviderId);
                if (!cur) return;
                for (const auto& mm : cur->models) {
                    if (mm.name != name) continue;
                    if (m_hud.settingsModel) m_hud.settingsModel->SetText(mm.name);
                    if (m_hud.settingsContext) {
                        m_hud.settingsContext->SetText(mm.context > 0 ? std::to_string(mm.context)
                                                                     : "");
                    }
                    if (m_hud.settingsMaxOut) {
                        m_hud.settingsMaxOut->SetText(mm.maxOutput > 0
                                                          ? std::to_string(mm.maxOutput)
                                                          : "");
                    }
                    if (m_hud.settingsThinkingStyle) {
                        m_hud.settingsThinkingStyle->SetText(mm.thinkingStyle);
                    }
                    if (m_hud.settingsThinkingEffort) {
                        m_hud.settingsThinkingEffort->SetText(mm.thinkingEffort);
                    }
                    break;
                }
                if (m_hud.settingsHint) {
                    m_hud.settingsHint->SetText("编辑模型 " + name + "——保存后它成为激活模型");
                }
                RebuildSettingsModelList();
            });
            m_hud.settingsModelList->AddChild(std::move(row));
        }
    }
    {
        const int rows = static_cast<int>(m_hud.settingsModelList->GetChildCount());
        int listH = 20;   // 空态/单行提示
        if (pc && !pc->models.empty()) {
            listH = rows * 28 - 4;   // 每行 24 + 间隙 4（与提供商列表同一算式）
            if (listH > 108) listH = 108;   // 3 行起钳住，不撑破面板
        }
        m_hud.settingsModelList->SetSize(500, listH);
    }
    // ★ 顺序同 RebuildSettingsProviderList：先 extent 再 Arrange（反了最后一行会被裁在视口外）。
    if (m_hud.settingsSv) m_hud.settingsSv->UpdateContentExtent();
    if (ECDI::Widget* parent = m_hud.settingsModelList->GetParent()) parent->Arrange();
}

// 删除「正在编辑的模型」。为什么单独一个函数：它要动**已落盘**的配置（Save），
//   而面板里其余按钮都只改内存 ⇒ 失败回滚、至少留一个、激活项改嫁这三件事
//   必须写在一起才看得清顺序。
void HarnessApp::OnSettingsDeleteModel() {
    if (!m_hud.settingsHint) return;
    const auto setHint = [this](const std::string& text, const ECDI::Color& color) {
        m_hud.settingsHint->SetText(text);
        m_hud.settingsHint->SetTextColor(color);
        RequestRepaint();
    };
    if (m_editingProviderId.empty()) {
        setHint("先在列表中选择提供商", kErrorDark);
        return;
    }
    if (m_editingModelName.empty()) {
        setHint("先在模型列表中选择要删除的模型", kErrorDark);
        return;
    }
    ProviderConfig* target = nullptr;
    for (auto& e : m_appConfig.providers) {
        if (e.id == m_editingProviderId) { target = &e; break; }
    }
    if (!target) {
        setHint("编辑目标已不在配置中——重新选一次", kErrorDark);
        return;
    }
    int hit = -1;
    for (size_t i = 0; i < target->models.size(); ++i) {
        if (target->models[i].name == m_editingModelName) { hit = static_cast<int>(i); break; }
    }
    if (hit < 0) {
        setHint("模型 " + m_editingModelName + " 已不在该提供商下", kErrorDark);
        return;
    }
    // ★ 至少留一个：core 侧"provider 没有模型"= 这条路彻底不可用（切过去必 ok:false，
    //   因为拿不到模型名）。要清空请删提供商，那是有明确语义的另一个动作。
    if (target->models.size() <= 1) {
        setHint("每家至少保留一个模型（要清空请删提供商）", kErrorDark);
        return;
    }
    const ProviderConfig before = *target;   // 回滚快照（Save 失败要还原内存）
    const bool orchBefore = m_appConfig.orchestratorEnabled;
    const std::string plannerProvBefore = m_appConfig.plannerProviderId;
    const std::string plannerModelBefore = m_appConfig.plannerModel;
    const std::string execProvBefore = m_appConfig.executorProviderId;
    const std::string execModelBefore = m_appConfig.executorModel;
    const std::string removedName = target->models[static_cast<size_t>(hit)].name;
    target->models.erase(target->models.begin() + hit);
    // 激活项改嫁：删掉的正好是激活模型时不能留着悬空名字（Load 会回落 models[0]，
    //   但那要等下次启动才生效——本次会话仍按旧名显示）。
    if (target->activeModel == removedName) target->activeModel = target->models.front().name;
    if (m_appConfig.plannerProviderId == target->id && m_appConfig.plannerModel == removedName) {
        m_appConfig.plannerProviderId.clear();
        m_appConfig.plannerModel.clear();
        m_appConfig.orchestratorEnabled = false;
    }
    if (m_appConfig.executorProviderId == target->id && m_appConfig.executorModel == removedName) {
        m_appConfig.executorProviderId.clear();
        m_appConfig.executorModel.clear();
        m_appConfig.orchestratorEnabled = false;
    }
    std::string saveError;
    if (!m_appConfig.Save(saveError)) {
        *target = before;
        m_appConfig.orchestratorEnabled = orchBefore;
        m_appConfig.plannerProviderId = plannerProvBefore;
        m_appConfig.plannerModel = plannerModelBefore;
        m_appConfig.executorProviderId = execProvBefore;
        m_appConfig.executorModel = execModelBefore;
        setHint("配置写入失败：" + saveError, kErrorDark);
        return;
    }
    SyncOrchDraftFromConfig();
    m_orchListDirty = true;
    // ★★ 字段必须跟着改嫁到**新的激活模型**，不能留着刚删掉那个名字：
    //   保存的语义是"表单这个模型优先"，留着旧名 ⇒ 用户一次误点「保存并连接」
    //   就把刚删掉的模型原样加回来（删了又回来，最难解释的一类 bug）。
    m_editingModelName = target->activeModel;
    if (m_hud.settingsModel) m_hud.settingsModel->SetText(target->activeModel);
    if (m_hud.settingsContext) {
        m_hud.settingsContext->SetText(target->ActiveContext() > 0
                                           ? std::to_string(target->ActiveContext())
                                           : "");
    }
    if (m_hud.settingsMaxOut) {
        m_hud.settingsMaxOut->SetText(target->ActiveMaxOutput() > 0
                                          ? std::to_string(target->ActiveMaxOutput())
                                          : "");
    }
    if (m_hud.settingsThinkingStyle) {
        m_hud.settingsThinkingStyle->SetText(target->ActiveThinkingStyle());
    }
    if (m_hud.settingsThinkingEffort) {
        m_hud.settingsThinkingEffort->SetText(target->ActiveThinkingEffort());
    }
    RebuildSettingsProviderList();   // 行尾「· 激活模型」可能变了
    RebuildSettingsModelList();
    m_modelListDirty = true;
    setHint("已删除模型 " + removedName + "（当前激活：" + target->activeModel + "）", kDarkMuted);
}

void HarnessApp::RequestModelSwitch(const std::string& providerId, const std::string& modelName) {
    if (!m_sess || !m_sess->writer) {
        AddNoticeRow("[当前会话不是 live——先连接提供商]", kDarkMuted);
        return;
    }
    if (!m_sess->hasModelCap) {
        AddNoticeRow("[当前 core 未声明 model 能力，不能热切换]", kDarkMuted);
        return;
    }
    // ★ v4：比 (provider, model) 两个字段。只比 provider 会让同一家换模型
    //   被判「已是当前模型」而静默拦掉——拆层前就是这条把多模型挡在门外的。
    const ProviderConfig* pc = m_appConfig.Find(providerId);
    const std::string target =
        modelName.empty() ? (pc ? pc->ActiveModelName() : std::string()) : modelName;
    if (m_sess->providerId == providerId && m_sess->modelName == target &&
        m_sess->pendingModelId.empty()) {
        AddNoticeRow("[已是当前模型] " + providerId + " / " + target, kDarkMuted);
        return;
    }
    if (m_sess->coreState != "idle" || !m_sess->pendingWorkspaceId.empty() ||
        !m_sess->pendingModelId.empty()) {
        // ★ I11 排队语义：running/waiting 或已有在途切换时**不发**——排队等兑现。
        EnqueueModelSwitch(Session::QueuedModelSwitch{providerId, target});
        AddNoticeRow("[模型切换已排队：" + providerId + " / " + target + "（本轮结束后生效）]",
                     kDarkMuted);
        return;
    }
    SendModelSwitch(providerId, target);
}

void HarnessApp::SendModelSwitch(const std::string& providerId, const std::string& modelName,
                                 const std::string& role,
                                 bool hasThinkingOverride,
                                 const std::string& thinkingStyleOverride,
                                 const std::string& thinkingEffortOverride) {
    const ProviderConfig* pc = m_appConfig.Find(providerId);
    if (!pc) {
        AddNoticeRow("[切换目标不在配置中] " + providerId, kErrorDark);
        return;
    }
    // ★ v4：模型名与两个容量参数都取**该模型**的，不是"该家激活模型"的。
    //   传空 ⇒ 回落激活项（老调用点 / 探针用）。
    const std::string model = modelName.empty() ? pc->ActiveModelName() : modelName;
    int context = 0;
    int maxOutput = 0;
    std::string thinkingStyle;
    std::string thinkingEffort;
    for (const auto& m : pc->models) {
        if (m.name != model) continue;
        context = m.context;
        maxOutput = m.maxOutput;
        thinkingStyle = m.thinkingStyle;
        thinkingEffort = m.thinkingEffort;
        break;
    }
    if (hasThinkingOverride) {
        thinkingStyle = thinkingStyleOverride;
        thinkingEffort = thinkingEffortOverride;
    }
    const std::string id = "m" + std::to_string(m_sess->writer->LastSeqSent() + 1);
    m_sess->pendingModelId = id;
    if (!m_sess->writer->Model(id, providerId, model, context, maxOutput,
                               thinkingStyle, thinkingEffort, role)) {
        m_sess->pendingModelId.clear();
        AddNoticeRow("[切换请求发送失败]", kErrorDark);
        return;
    }
    if (role == "executor") {
        AddNoticeRow("[执行模型更新请求已发送] " + providerId + " / " + model, kDarkMuted);
    } else {
        AddNoticeRow("[切换请求已发送] " + providerId + " / " + model, kDarkMuted);
    }
}

void HarnessApp::EnqueueModelSwitch(const Session::QueuedModelSwitch& item) {
    if (!m_sess) return;
    // 同键（provider, model, role）已有排队项 ⇒ 用新项覆盖它，保持原队列位置。
    // 为什么不是"追加"：连点/连存同一个目标时参数以**最新一次**为准；追加会让
    // idle 后连发多次无意义请求，且旧参数会先于新参数被采用（短暂的错配置）。
    for (auto& q : m_sess->queuedModelSwitches) {
        if (q.provider == item.provider && q.model == item.model && q.role == item.role) {
            q = item;
            return;
        }
    }
    m_sess->queuedModelSwitches.push_back(item);
}

void HarnessApp::SendPendingModelSwitchIfIdle() {
    if (!m_sess || !m_sess->writer || m_sess->queuedModelSwitches.empty()) return;
    if (m_sess->coreState != "idle" || !m_sess->pendingWorkspaceId.empty()) return;
    // ★ 2026-12：**在途未确认不发下一个**。以前单槽时"排队"与"在途"天然互斥；
    //   改成 FIFO 后一次 idle 可能看到队列里还有 N 项，若全发掉会把 pendingModelId
    //   覆盖成最后一项的 id ⇒ 前面各条的 ack 全被判「ack 不匹配」而红屏。
    //   改为**每次只发队首**，后续靠 model ack 里的链式兑现（AppStream.cpp）。
    if (!m_sess->pendingModelId.empty()) return;
    const Session::QueuedModelSwitch item = m_sess->queuedModelSwitches.front();
    m_sess->queuedModelSwitches.pop_front();
    SendModelSwitch(item.provider, item.model, item.role, item.hasThinkingOverride,
                    item.thinkingStyle, item.thinkingEffort);
}

std::string HarnessApp::EffectiveRoleThinkingEffort(const std::string& role,
                                                    const ModelConfig* model) const {
    const std::string& ov = (role == "executor")
        ? m_appConfig.executorThinkingEffort
        : m_appConfig.plannerThinkingEffort;
    if (ov == "default") return std::string();
    if (!ov.empty()) return ov;
    return model ? model->thinkingEffort : std::string();
}

namespace {

std::string ThinkingEffortLabel(const std::string& effort) {
    if (effort.empty() || effort == "default") return "默认";
    if (effort == "off" || effort == "none" || effort == "disabled") return "关";
    if (effort == "on") return "开";
    if (effort == "low") return "低";
    if (effort == "medium") return "中";
    if (effort == "high") return "高";
    return ClampDisplay(effort, 8);
}

}   // namespace

void HarnessApp::UpdateThinkingChip() {
    if (!m_hud.thinkingChip || !m_sess) return;
    std::string style;
    std::string effort;
    if (m_sess->hasActiveThinkingFromCore) {
        style = m_sess->activeThinkingStyle;
        effort = m_sess->activeThinkingEffort;
    } else {
        const ProviderConfig* pc = !m_sess->providerId.empty()
            ? m_appConfig.Find(m_sess->providerId)
            : m_appConfig.DefaultProvider();
        if (pc) {
            const std::string targetModel =
                m_sess->modelName.empty() ? pc->ActiveModelName() : m_sess->modelName;
            for (const auto& m : pc->models) {
                if (m.name == targetModel) {
                    style = m.thinkingStyle;
                    effort = m_sess->orchestratorEnabled
                        ? EffectiveRoleThinkingEffort(
                              m_sess->orchestratorPhase == "execute" ? "executor" : "planner", &m)
                        : m.thinkingEffort;
                    break;
                }
            }
        }
    }
    // ★★ 2026-11-21：**界面不许撒谎**。`applyThinkingParams` 在 `style` 为空时一个字段都不写
    //   （只有强度没有风格 ⇒ core 不知道该写哪个键），所以那种状态下 chip 若照旧显示
    //   「思考: 高」，用户会以为请求体带着 high——实际什么都没发。这里显式标注。
    std::string text = "思考: " + ThinkingEffortLabel(effort);
    if (style.empty()) text += " · 未启用";
    text += " \xEF\xB9\x80";
    const int rootW = m_window ? m_window->GetRootWidget().GetWidth() : 0;
    const int maxChipW = (rootW > 0 && rootW < 960) ? 120 : 176;
    const bool canMeasure = m_windowShown;
    const bool textChanged = (m_hud.thinkingChip->GetText() != text);
    if (canMeasure && !textChanged && maxChipW == m_lastThinkingChipMaxW &&
        m_hud.thinkingChip->GetHeight() == 22) {
        return;
    }
    if (canMeasure) m_lastThinkingChipMaxW = maxChipW;
    if (textChanged) {
        m_hud.thinkingChip->SetText(text);
    }
    m_hud.thinkingChip->SetTextColor(style.empty() ? kDarkMuted : kDarkInk);
    const int prevW = m_hud.thinkingChip->GetWidth();
    m_hud.thinkingChip->AutoSize();
    const int wantW = std::clamp(m_hud.thinkingChip->GetWidth() + 12, 64, maxChipW);
    if (wantW != m_hud.thinkingChip->GetWidth() || m_hud.thinkingChip->GetHeight() != 22) {
        m_hud.thinkingChip->SetSize(wantW, 22);
    }
    if (wantW != prevW) {
        // ★★ 2026-12-02：同 `UpdateModelChip`——重排顶栏。
        if (ECDI::Widget* parent = m_hud.thinkingChip->GetParent()) parent->Arrange();
    }
}

std::unique_ptr<ECDI::Widget> HarnessApp::BuildThinkingPopup() {
    const int kPopW = 200;
    const int kPadX = 8;
    const int kRowH = 26;
    const int kGapY = 2;

    const bool orchOn = m_sess && m_sess->orchestratorEnabled;
    std::string targetRole;
    if (orchOn) {
        if (m_thinkingPopupRole == "planner" || m_thinkingPopupRole == "executor") {
            targetRole = m_thinkingPopupRole;
        } else {
            targetRole = (m_sess->orchestratorPhase == "execute") ? "executor" : "planner";
        }
    }

    std::string curStyle;
    std::string curEffort;
    if (m_sess) {
        if (orchOn) {
            if (m_sess->hasActiveThinkingFromCore) {
                curStyle = (targetRole == "executor")
                    ? m_sess->orchExecutorThinkingStyle
                    : m_sess->orchPlannerThinkingStyle;
                curEffort = (targetRole == "executor")
                    ? m_sess->orchExecutorThinkingEffort
                    : m_sess->orchPlannerThinkingEffort;
            } else {
                const std::string pid = (targetRole == "executor")
                    ? (!m_sess->orchExecutorProvider.empty() ? m_sess->orchExecutorProvider : m_appConfig.executorProviderId)
                    : (!m_sess->orchPlannerProvider.empty() ? m_sess->orchPlannerProvider : m_appConfig.plannerProviderId);
                const std::string mod = (targetRole == "executor")
                    ? (!m_sess->orchExecutorModel.empty() ? m_sess->orchExecutorModel : m_appConfig.executorModel)
                    : (!m_sess->orchPlannerModel.empty() ? m_sess->orchPlannerModel : m_appConfig.plannerModel);
                if (const ProviderConfig* pc = m_appConfig.Find(pid)) {
                    for (const auto& m : pc->models) {
                        if (m.name == mod) {
                            curStyle = m.thinkingStyle;
                            curEffort = EffectiveRoleThinkingEffort(targetRole, &m);
                            break;
                        }
                    }
                }
            }
        } else if (m_sess->hasActiveThinkingFromCore) {
            curStyle = m_sess->activeThinkingStyle;
            curEffort = m_sess->activeThinkingEffort;
        } else {
            const ProviderConfig* pc = !m_sess->providerId.empty()
                ? m_appConfig.Find(m_sess->providerId)
                : m_appConfig.DefaultProvider();
            if (pc) {
                const std::string targetModel =
                    m_sess->modelName.empty() ? pc->ActiveModelName() : m_sess->modelName;
                for (const auto& m : pc->models) {
                    if (m.name == targetModel) {
                        curStyle = m.thinkingStyle;
                        curEffort = m.thinkingEffort;
                        break;
                    }
                }
            }
        }
    }

    struct Option {
        std::string value;
        std::string label;
    };
    std::vector<Option> opts = {
        {"", "默认（不发送）"},
        {"off", "关（off）"},
        {"on", "开（on）"},
        {"low", "低（low）"},
        {"medium", "中（medium）"},
        {"high", "高（high）"},
    };
    if (!curEffort.empty()) {
        bool found = false;
        for (const auto& o : opts) {
            if (o.value == curEffort) { found = true; break; }
        }
        if (!found) {
            opts.push_back({curEffort, "自定义：" + ClampDisplay(curEffort, 12)});
        }
    }

    const int titleH = 20;
    const int roleRowH = orchOn ? 28 : 0;
    const int listH = static_cast<int>(opts.size()) * (kRowH + kGapY);
    const int footH = curStyle.empty() ? 18 : 0;
    const int popH = 8 + titleH + 4 + roleRowH + listH + (footH > 0 ? footH + 4 : 0) + 6;

    auto pop = std::make_unique<ECDI::Panel>();
    m_hud.thinkingPopup = pop.get();
    pop->SetStyle(ECDI::PanelStyleOverride{
        .background = kCardBg,
        .cornerRadius = kRadiusBtn,
        .borderWidth = 1.0f,
        .borderColor = kCardBorder});

    std::string titleText = curStyle.empty() ? "思考设置" : ("思考 · " + curStyle);
    if (orchOn) {
        titleText = (targetRole == "executor") ? "执行思考" : "规划思考";
        if (!curStyle.empty()) {
            titleText += " · " + ClampDisplay(curStyle, 10);
        }
    }
    auto title = std::make_unique<ECDI::Label>(titleText);
    title->SetTextColor(kDarkInk);
    title->SetFont(harness::SansFont(harness::kFontSmall));
    title->SetSize(kPopW - 2 * kPadX, titleH);
    title->SetPosition(kPadX, 8);
    pop->AddChild(std::move(title));

    if (orchOn) {
        auto roleRow = std::make_unique<ECDI::Panel>();
        roleRow->SetSize(kPopW - 2 * kPadX, 24);
        roleRow->SetPosition(kPadX, 8 + titleH + 4);
        auto makeRoleBtn = [&](const char* rVal, const char* rLabel, int xPos) {
            const bool active = (targetRole == rVal);
            auto b = std::make_unique<ECDI::Button>(rLabel);
            b->SetFont(harness::SansFont(harness::kFontMicro));
            b->SetTextColor(active ? kAccentInk : kDarkMuted);
            b->SetStyle(ECDI::ButtonStyleOverride{
                .background = active ? kUserBg : kPanel2,
                .border = active ? kDarkAccent : kLine,
                .borderWidth = 1.0f,
                .cornerRadius = 6.0f,
                .pressedBackground = active ? kUserBg : kToolHeaderPressed,
                .hoverBackground = active ? kUserBg : kToolHeaderHover,
                .textAlignment = ECDI::TextAlignment::Center});
            b->SetSize(89, 24);
            b->SetPosition(xPos, 0);
            std::string rv(rVal);
            b->SetOnClick([this, rv] {
                m_thinkingPopupRole = rv;
                m_thinkingPopupDirty = true;
                RequestRepaint();
            });
            return b;
        };
        roleRow->AddChild(makeRoleBtn("planner", "规划", 0));
        roleRow->AddChild(makeRoleBtn("executor", "执行", 95));
        pop->AddChild(std::move(roleRow));
    }

    auto list = std::make_unique<ECDI::Panel>();
    m_hud.thinkingPopupList = list.get();
    list->SetSize(kPopW - 2 * kPadX, listH);
    list->SetPosition(kPadX, 8 + titleH + 4 + roleRowH);

    int y = 0;
    for (const auto& o : opts) {
        const bool active = (o.value == curEffort);
        auto btn = std::make_unique<ECDI::Button>(
            (active ? "● " : "   ") + o.label);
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
        btn->SetOnClick([this, val = o.value, targetRole] {
            SetThinkingPopupOpen(false);
            ApplyThinkingEffort(val, targetRole);
        });
        list->AddChild(std::move(btn));
        y += kRowH + kGapY;
    }
    pop->AddChild(std::move(list));

    if (footH > 0) {
        auto foot = std::make_unique<ECDI::Label>("未设协议风格：请在设置中填写");
        foot->SetTextColor(kDarkMuted);
        foot->SetFont(harness::SansFont(harness::kFontMicro));
        foot->SetSize(kPopW - 2 * kPadX, footH);
        foot->SetPosition(kPadX, 8 + titleH + 4 + roleRowH + listH + 2);
        pop->AddChild(std::move(foot));
    }

    pop->SetSize(kPopW, popH);
    return pop;
}

void HarnessApp::RepositionThinkingPopup() {
    if (!m_hud.thinkingPopup) return;
    const int pw = m_hud.thinkingPopup->GetWidth();
    const int ph = m_hud.thinkingPopup->GetHeight();
    int x = 0;
    int y = 0;
    if (m_hud.thinkingChip) {
        const ECDI::Point c = m_hud.thinkingChip->GetAbsolutePosition();
        // ★★ 2026-12-02（chip 回顶栏）：同 `RepositionModelPopup`，改向下展开 + 右缘对齐。
        x = static_cast<int>(c.x) + m_hud.thinkingChip->GetWidth() - pw;
        y = static_cast<int>(c.y) + m_hud.thinkingChip->GetHeight() + harness::internal::kModelPopupDropGap;
    } else if (m_scroll) {
        const ECDI::Point s = m_scroll->GetAbsolutePosition();
        x = static_cast<int>(s.x) + 12;
        y = static_cast<int>(s.y);
    }
    if (m_window) {
        const ECDI::Size client = m_window->GetPlatformWindow().GetClientSize();
        const int cw = static_cast<int>(client.width);
        const int ch = static_cast<int>(client.height);
        x = std::clamp(x, 8, std::max(8, cw - pw - 8));
        y = std::clamp(y, 0, std::max(0, ch - ph - 8));
    }
    m_hud.thinkingPopup->SetPosition(x, y);
}

void HarnessApp::CloseThinkingPopup() {
    if (m_window && m_hud.thinkingPopup) {
        m_window->HideOverlay(m_hud.thinkingPopup);
    }
    m_hud.thinkingPopup = nullptr;
    m_hud.thinkingPopupList = nullptr;
}

void HarnessApp::SetThinkingPopupOpen(bool open) {
    const bool shown = (m_hud.thinkingPopup != nullptr);
    if (m_thinkingPopupOpen == open && shown == open) {
        return;
    }
    if (!open) {
        m_thinkingPopupOpen = false;
        m_thinkingPopupRole.clear();
        CloseThinkingPopup();
        RequestRepaint();
        return;
    }
    if (!m_window || !m_scroll) return;
    m_thinkingPopupOpen = true;
    if (m_moreMenuOpen) SetMoreMenuOpen(false);
    if (m_modelPopupOpen) SetModelPopupOpen(false);
    if (m_permissionPopupOpen) SetPermissionPopupOpen(false);
    auto pop = BuildThinkingPopup();
    pop->SetVisible(true);

    ECDI::OverlayOptions options;
    options.layer = ECDI::OverlayLayer::Normal;
    options.lightDismiss = ECDI::LightDismissPolicy::PassThrough;
    options.exemptWidget = m_hud.thinkingChip;
    ECDI::Widget* const thisPopup = pop.get();
    options.onClosed = [this, thisPopup] {
        if (m_hud.thinkingPopup != thisPopup) return;
        m_thinkingPopupOpen = false;
        m_thinkingPopupRole.clear();
        m_hud.thinkingPopup = nullptr;
        m_hud.thinkingPopupList = nullptr;
    };
    if (!m_window->ShowOverlay(std::move(pop), options)) {
        m_thinkingPopupOpen = false;
        m_hud.thinkingPopup = nullptr;
        m_hud.thinkingPopupList = nullptr;
        return;
    }
    RepositionThinkingPopup();
    RequestRepaint();
}


void HarnessApp::ApplyThinkingEffort(const std::string& effort, const std::string& role) {
    if (!m_sess) return;
    if (m_sess->orchestratorEnabled && (role == "planner" || role == "executor")) {
        const std::string pid = (role == "executor")
            ? (!m_sess->orchExecutorProvider.empty() ? m_sess->orchExecutorProvider : m_appConfig.executorProviderId)
            : (!m_sess->orchPlannerProvider.empty() ? m_sess->orchPlannerProvider : m_appConfig.plannerProviderId);
        const std::string targetModel = (role == "executor")
            ? (!m_sess->orchExecutorModel.empty() ? m_sess->orchExecutorModel : m_appConfig.executorModel)
            : (!m_sess->orchPlannerModel.empty() ? m_sess->orchPlannerModel : m_appConfig.plannerModel);
        const ProviderConfig* pc = m_appConfig.Find(pid);
        const ModelConfig* mc = nullptr;
        if (pc) {
            for (const auto& m : pc->models) {
                if (m.name == targetModel) { mc = &m; break; }
            }
        }
        const std::string cfgVal = (effort.empty() && mc && !mc->thinkingEffort.empty())
            ? std::string("default")
            : effort;
        const std::string oldPlannerEff = m_appConfig.plannerThinkingEffort;
        const std::string oldExecEff = m_appConfig.executorThinkingEffort;
        if (role == "executor") {
            m_appConfig.executorThinkingEffort = cfgVal;
        } else {
            m_appConfig.plannerThinkingEffort = cfgVal;
        }
        std::string saveError;
        if (!m_appConfig.Save(saveError)) {
            m_appConfig.plannerThinkingEffort = oldPlannerEff;
            m_appConfig.executorThinkingEffort = oldExecEff;
            AddNoticeRow("[思考设置保存失败：" + saveError + "]", kErrorDark);
            return;
        }
        const std::string style = mc ? mc->thinkingStyle
            : (role == "executor" ? m_sess->orchExecutorThinkingStyle : m_sess->orchPlannerThinkingStyle);
        if (role == "executor") {
            m_sess->orchExecutorThinkingEffort = effort;
            if (m_sess->orchestratorPhase == "execute") {
                m_sess->hasActiveThinkingFromCore = true;
                m_sess->activeThinkingStyle = style;
                m_sess->activeThinkingEffort = effort;
            }
        } else {
            m_sess->orchPlannerThinkingEffort = effort;
            if (m_sess->orchestratorPhase != "execute") {
                m_sess->hasActiveThinkingFromCore = true;
                m_sess->activeThinkingStyle = style;
                m_sess->activeThinkingEffort = effort;
            }
        }
        UpdateThinkingChip();
        if (m_sess->writer && m_sess->hasModelCap && pc) {
            if (m_sess->coreState != "idle" || !m_sess->pendingWorkspaceId.empty() ||
                !m_sess->pendingModelId.empty()) {
                EnqueueModelSwitch(Session::QueuedModelSwitch{
                    pid, targetModel, role, true, style, effort});
                AddNoticeRow(std::string("[") + (role == "executor" ? "执行" : "规划") +
                                 "思考设置已排队（本轮结束后生效）]",
                             kDarkMuted);
            } else {
                SendModelSwitch(pid, targetModel, role, true, style, effort);
            }
        }
        RequestRepaint();
        return;
    }

    const std::string pid = !m_sess->providerId.empty()
        ? m_sess->providerId
        : (m_appConfig.DefaultProvider() ? m_appConfig.DefaultProvider()->id : std::string());
    ProviderConfig* pc = nullptr;
    for (auto& e : m_appConfig.providers) {
        if (e.id == pid) { pc = &e; break; }
    }
    if (!pc) {
        AddNoticeRow("[思考设置：未找到当前提供商配置]", kDarkMuted);
        return;
    }
    const std::string targetModel =
        m_sess->modelName.empty() ? pc->ActiveModelName() : m_sess->modelName;
    ModelConfig* mc = nullptr;
    for (auto& m : pc->models) {
        if (m.name == targetModel) { mc = &m; break; }
    }
    if (!mc) {
        AddNoticeRow("[思考设置：未找到当前模型配置]", kDarkMuted);
        return;
    }
    const std::string oldEffort = mc->thinkingEffort;
    mc->thinkingEffort = effort;
    std::string saveError;
    if (!m_appConfig.Save(saveError)) {
        mc->thinkingEffort = oldEffort;
        AddNoticeRow("[思考设置保存失败：" + saveError + "]", kErrorDark);
        return;
    }
    m_sess->hasActiveThinkingFromCore = true;
    m_sess->activeThinkingStyle = mc->thinkingStyle;
    m_sess->activeThinkingEffort = effort;
    UpdateThinkingChip();
    if (m_sess->writer && m_sess->hasModelCap) {
        if (m_sess->coreState != "idle" || !m_sess->pendingWorkspaceId.empty() ||
            !m_sess->pendingModelId.empty()) {
            EnqueueModelSwitch(Session::QueuedModelSwitch{pc->id, mc->name});
            AddNoticeRow("[思考设置已排队（本轮结束后生效）]", kDarkMuted);
        } else {
            SendModelSwitch(pc->id, mc->name);
        }
    }
    RequestRepaint();
}

// ── 双模型编排选项卡（独立配置规划模型与执行模型）────────────────────────

void HarnessApp::SyncOrchDraftFromConfig() {
    m_draftOrchEnabled = m_appConfig.orchestratorEnabled;
    m_draftOrchApproval = (m_appConfig.orchestratorApproval == "ask") ? "ask" : "auto";
    m_draftPlannerProvider = m_appConfig.plannerProviderId;
    m_draftPlannerModel = m_appConfig.plannerModel;
    m_draftExecutorProvider = m_appConfig.executorProviderId;
    m_draftExecutorModel = m_appConfig.executorModel;
    m_draftPlannerThinkingEffort = (m_appConfig.plannerThinkingEffort == "default") ? std::string() : m_appConfig.plannerThinkingEffort;
    m_draftExecutorThinkingEffort = (m_appConfig.executorThinkingEffort == "default") ? std::string() : m_appConfig.executorThinkingEffort;
    if (m_draftOrchEnabled && (m_draftPlannerProvider.empty() || m_draftPlannerModel.empty())) {
        if (const ProviderConfig* def = m_appConfig.DefaultProvider()) {
            m_draftPlannerProvider = def->id;
            m_draftPlannerModel = def->ActiveModelName();
        }
    }
}

void HarnessApp::ApplySettingsTab() {
    const auto styleTabBtn = [](ECDI::Button* btn, bool active) {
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
    };
    styleTabBtn(m_hud.settingsTabConn, m_settingsTab == 0);
    styleTabBtn(m_hud.settingsTabOrch, m_settingsTab == 1);
    styleTabBtn(m_hud.settingsTabMcp, m_settingsTab == 2);
    if (m_hud.settingsSv) m_hud.settingsSv->SetVisible(m_settingsTab == 0);
    if (m_hud.settingsOrchSv) m_hud.settingsOrchSv->SetVisible(m_settingsTab == 1);
    if (m_hud.settingsMcpSv) m_hud.settingsMcpSv->SetVisible(m_settingsTab == 2);
    if (m_hud.settingsSave) {
        if (m_settingsTab == 1) m_hud.settingsSave->SetText("保存并应用");
        else if (m_settingsTab == 2) m_hud.settingsSave->SetText("保存并重载");
        else m_hud.settingsSave->SetText("保存并连接");
    }
    if (m_hud.settingsPanel && m_hud.settingsPanel->IsVisible()) {
        LayoutSettingsOverlay();
    } else if (m_hud.settingsPanel) {
        m_hud.settingsPanel->Arrange();
        if (m_hud.settingsSv) m_hud.settingsSv->UpdateContentExtent();
        if (m_hud.settingsOrchSv) m_hud.settingsOrchSv->UpdateContentExtent();
        if (m_hud.settingsMcpSv) m_hud.settingsMcpSv->UpdateContentExtent();
    }
}

void HarnessApp::OpenSettingsPanelOnTab(int tab) {
    OpenSettingsPanel();
    if (tab != 0) {
        SetSettingsTab(tab);
    }
}

void HarnessApp::SetSettingsTab(int tab) {
    m_settingsTab = (tab == 1 || tab == 2) ? tab : 0;
    if (m_settingsTab == 1) {
        CacheProviderKeys();
        RefreshOrchControls();
        RebuildSettingsOrchModelList();
        if (m_hud.settingsHint) {
            m_hud.settingsHint->SetText("选择规划模型与执行模型，保存后生效");
            m_hud.settingsHint->SetTextColor(kDarkMuted);
        }
    } else if (m_settingsTab == 2) {
        std::string unavailable;
        if (m_mcpScope == mcpcfg::McpScope::Workspace &&
            ActiveMcpScopePath(&unavailable).empty()) {
            m_mcpScope = mcpcfg::McpScope::Global;
        }
        LoadMcpDraftForScope(m_mcpScope);
        RefreshMcpControls();
        RebuildSettingsMcpList();
        if (m_hud.settingsHint) {
            if (!m_mcpLoadError.empty()) {
                m_hud.settingsHint->SetText(m_mcpLoadError);
                m_hud.settingsHint->SetTextColor(kErrorDark);
            } else {
                m_hud.settingsHint->SetText("管理工作区或全局 MCP 服务，保存后热重载");
                m_hud.settingsHint->SetTextColor(kDarkMuted);
            }
        }
    } else if (m_hud.settingsHint) {
        m_hud.settingsHint->SetText(m_providerKeys.empty()
                                        ? "填写提供商连接信息，保存后连接"
                                        : "已保存的密钥不回显——留空则保持不变");
        m_hud.settingsHint->SetTextColor(kDarkMuted);
    }
    ApplySettingsTab();
    RequestRepaint();
}

void HarnessApp::RefreshOrchControls() {
    const auto stylePill = [](ECDI::Button* btn, bool active) {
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
    };
    stylePill(m_hud.orchEnableOffBtn, !m_draftOrchEnabled);
    stylePill(m_hud.orchEnableOnBtn, m_draftOrchEnabled);
    const bool isAsk = (m_draftOrchApproval == "ask");
    stylePill(m_hud.orchApprovalAutoBtn, !isAsk);
    stylePill(m_hud.orchApprovalAskBtn, isAsk);

    auto formatTarget = [this](const std::string& pid, const std::string& model) -> std::string {
        if (pid.empty() || model.empty()) return "未选择";
        return ClampDisplay(ProviderDisplayLabel(pid), 18) + " / " + ClampDisplay(model, 24);
    };
    if (m_hud.orchPlannerSummary) {
        m_hud.orchPlannerSummary->SetText("规划模型（Planner）：" +
                                          formatTarget(m_draftPlannerProvider, m_draftPlannerModel));
    }
    if (m_hud.orchExecutorSummary) {
        m_hud.orchExecutorSummary->SetText("执行模型（Executor）：" +
                                           formatTarget(m_draftExecutorProvider, m_draftExecutorModel));
    }
    static constexpr const char* kEffortVals[] = {"", "off", "low", "medium", "high"};
    for (size_t i = 0; i < m_hud.orchPlannerEffortBtns.size() && i < 5; ++i) {
        stylePill(m_hud.orchPlannerEffortBtns[i], m_draftPlannerThinkingEffort == kEffortVals[i]);
    }
    for (size_t i = 0; i < m_hud.orchExecutorEffortBtns.size() && i < 5; ++i) {
        stylePill(m_hud.orchExecutorEffortBtns[i], m_draftExecutorThinkingEffort == kEffortVals[i]);
    }
}

void HarnessApp::RebuildSettingsOrchModelList() {
    if (!m_hud.orchModelList) return;
    while (m_hud.orchModelList->GetChildCount() > 0) {
        m_hud.orchModelList->RemoveChild(m_hud.orchModelList->GetChildAt(0));
    }

    int totalModels = 0;
    for (const auto& pc : m_appConfig.providers) {
        totalModels += static_cast<int>(pc.models.size());
    }
    if (totalModels == 0) {
        auto tip = std::make_unique<ECDI::Label>(
            "还没有已录入的模型——请先切到「连接与模型」录入提供商与模型");
        tip->SetTextColor(kDarkMuted);
        tip->SetFont(harness::SansFont(harness::kFontSmall));
        tip->SetSize(500, 22);
        m_hud.orchModelList->AddChild(std::move(tip));
        m_hud.orchModelList->SetSize(500, 22);
        if (m_hud.settingsOrchSv) m_hud.settingsOrchSv->UpdateContentExtent();
        if (ECDI::Widget* parent = m_hud.orchModelList->GetParent()) parent->Arrange();
        return;
    }

    std::map<std::string, int> nameCounts;
    for (const auto& pc : m_appConfig.providers) ++nameCounts[ProviderDisplayName(pc)];

    constexpr int kGapY = 4;
    int totalH = 0;
    int childCount = 0;
    auto addHeight = [&](int h) {
        if (childCount > 0) totalH += kGapY;
        totalH += h;
        ++childCount;
    };

    const auto styleRoleBtn = [](ECDI::Button* btn, bool active) {
        btn->SetTextColor(active ? kAccentInk : kDarkInk);
        btn->SetStyle(ECDI::ButtonStyleOverride{
            .background = active ? kUserBg : kPanel2,
            .border = active ? kDarkAccent : kLine,
            .borderWidth = 1.0f,
            .cornerRadius = kRadiusBtn,
            .pressedBackground = active ? kUserBg : kToolHeaderPressed,
            .hoverBackground = active ? kUserBg : kToolHeaderHover,
            .textAlignment = ECDI::TextAlignment::Center});
    };

    for (const auto& pc : m_appConfig.providers) {
        if (pc.models.empty()) continue;
        const std::string disp = ProviderDisplayName(pc);
        std::string hdr = ClampDisplay(disp, 22);
        if (nameCounts[disp] > 1) hdr += " (" + ClampDisplay(pc.id, 18) + ")";
        const bool hasKey = (m_providerKeys.count(pc.id) > 0);
        if (!hasKey) hdr += " · 缺少凭据";

        auto group = std::make_unique<ECDI::Label>(hdr);
        group->SetTextColor(hasKey ? kDarkMuted : kWarn);
        group->SetFont(harness::SansFont(harness::kFontMicro));
        group->SetSize(500, 18);
        m_hud.orchModelList->AddChild(std::move(group));
        addHeight(18);

        for (const auto& m : pc.models) {
            auto row = std::make_unique<ECDI::Panel>();
            row->SetSize(500, 30);
            row->SetStyle(ECDI::PanelStyleOverride{
                .background = kPanel2,
                .cornerRadius = kRadiusBtn,
                .borderWidth = 1.0f,
                .borderColor = kLine});
            row->SetLayout(std::make_unique<ECDI::HorizontalLayout>(6, false, 3));

            std::string infoText = ClampDisplay(m.name, 24);
            if (m.context > 0) infoText += " · " + std::to_string(m.context / 1000) + "K";
            auto info = std::make_unique<ECDI::Label>(infoText);
            info->SetTextColor(kDarkInk);
            info->SetFont(harness::SansFont(harness::kFontSmall));
            info->SetSize(1, 24);
            info->SetStretch(1);
            row->AddChild(std::move(info));

            const bool isPlanner = (m_draftPlannerProvider == pc.id && m_draftPlannerModel == m.name);
            auto planBtn = std::make_unique<ECDI::Button>(isPlanner ? "✓ 规划" : "设为规划");
            planBtn->SetFont(harness::SansFont(harness::kFontMicro));
            planBtn->SetSize(78, 24);
            styleRoleBtn(planBtn.get(), isPlanner);
            planBtn->SetOnClick([this, pid = pc.id, name = m.name] {
                m_draftPlannerProvider = pid;
                m_draftPlannerModel = name;
                RefreshOrchControls();
                m_orchListDirty = true;
                RequestRepaint();
            });
            row->AddChild(std::move(planBtn));

            const bool isExecutor = (m_draftExecutorProvider == pc.id && m_draftExecutorModel == m.name);
            auto execBtn = std::make_unique<ECDI::Button>(isExecutor ? "✓ 执行" : "设为执行");
            execBtn->SetFont(harness::SansFont(harness::kFontMicro));
            execBtn->SetSize(78, 24);
            styleRoleBtn(execBtn.get(), isExecutor);
            execBtn->SetOnClick([this, pid = pc.id, name = m.name] {
                m_draftExecutorProvider = pid;
                m_draftExecutorModel = name;
                RefreshOrchControls();
                m_orchListDirty = true;
                RequestRepaint();
            });
            row->AddChild(std::move(execBtn));

            m_hud.orchModelList->AddChild(std::move(row));
            addHeight(30);
        }
    }

    m_hud.orchModelList->SetSize(500, std::max(26, totalH));
    if (m_hud.settingsOrchSv) m_hud.settingsOrchSv->UpdateContentExtent();
    if (ECDI::Widget* parent = m_hud.orchModelList->GetParent()) parent->Arrange();
}

void HarnessApp::OnOrchestratorSave() {
    if (!m_hud.settingsHint) return;
    const auto setHint = [this](const std::string& text, const ECDI::Color& color) {
        m_hud.settingsHint->SetText(text);
        m_hud.settingsHint->SetTextColor(color);
        RequestRepaint();
    };

    const std::string approval = (m_draftOrchApproval == "ask") ? "ask" : "auto";
    auto hasModel = [](const ProviderConfig* pc, const std::string& name) {
        if (!pc || name.empty()) return false;
        for (const auto& m : pc->models) {
            if (m.name == name) return true;
        }
        return false;
    };

    if (m_draftOrchEnabled) {
        if (m_draftPlannerProvider.empty() || m_draftPlannerModel.empty()) {
            setHint("开启双模型编排时必须指定规划模型", kErrorDark);
            return;
        }
        if (m_draftExecutorProvider.empty() || m_draftExecutorModel.empty()) {
            setHint("开启双模型编排时必须指定执行模型", kErrorDark);
            return;
        }
        const ProviderConfig* planProv = m_appConfig.Find(m_draftPlannerProvider);
        if (!planProv || !hasModel(planProv, m_draftPlannerModel)) {
            setHint("所选规划模型不在已录入列表中", kErrorDark);
            return;
        }
        const ProviderConfig* execProv = m_appConfig.Find(m_draftExecutorProvider);
        if (!execProv || !hasModel(execProv, m_draftExecutorModel)) {
            setHint("所选执行模型不在已录入列表中", kErrorDark);
            return;
        }
        CacheProviderKeys();
        if (!m_providerKeys.count(planProv->id)) {
            setHint("规划模型提供商 " + planProv->id + " 缺少凭据", kErrorDark);
            return;
        }
        if (!m_providerKeys.count(execProv->id)) {
            setHint("执行模型提供商 " + execProv->id + " 缺少凭据", kErrorDark);
            return;
        }
    }

    const bool changed =
        (m_appConfig.orchestratorEnabled != m_draftOrchEnabled) ||
        (m_appConfig.orchestratorApproval != approval) ||
        (m_appConfig.plannerProviderId != m_draftPlannerProvider) ||
        (m_appConfig.plannerModel != m_draftPlannerModel) ||
        (m_appConfig.executorProviderId != m_draftExecutorProvider) ||
        (m_appConfig.executorModel != m_draftExecutorModel) ||
        (m_appConfig.plannerThinkingEffort != m_draftPlannerThinkingEffort) ||
        (m_appConfig.executorThinkingEffort != m_draftExecutorThinkingEffort);

    const bool orchBefore = m_appConfig.orchestratorEnabled;
    const std::string appBefore = m_appConfig.orchestratorApproval;
    const std::string ppBefore = m_appConfig.plannerProviderId;
    const std::string pmBefore = m_appConfig.plannerModel;
    const std::string epBefore = m_appConfig.executorProviderId;
    const std::string emBefore = m_appConfig.executorModel;
    const std::string pEffBefore = m_appConfig.plannerThinkingEffort;
    const std::string eEffBefore = m_appConfig.executorThinkingEffort;

    m_appConfig.orchestratorEnabled = m_draftOrchEnabled;
    m_appConfig.orchestratorApproval = approval;
    m_appConfig.plannerProviderId = m_draftPlannerProvider;
    m_appConfig.plannerModel = m_draftPlannerModel;
    m_appConfig.executorProviderId = m_draftExecutorProvider;
    m_appConfig.executorModel = m_draftExecutorModel;
    m_appConfig.plannerThinkingEffort = m_draftPlannerThinkingEffort;
    m_appConfig.executorThinkingEffort = m_draftExecutorThinkingEffort;

    std::string saveError;
    if (!m_appConfig.Save(saveError)) {
        m_appConfig.orchestratorEnabled = orchBefore;
        m_appConfig.orchestratorApproval = appBefore;
        m_appConfig.plannerProviderId = ppBefore;
        m_appConfig.plannerModel = pmBefore;
        m_appConfig.executorProviderId = epBefore;
        m_appConfig.executorModel = emBefore;
        m_appConfig.plannerThinkingEffort = pEffBefore;
        m_appConfig.executorThinkingEffort = eEffBefore;
        setHint("配置写入失败：" + saveError, kErrorDark);
        return;
    }

    const bool hasLive = m_sess && m_sess->originKind == "live" && m_sess->writer;
    if (!changed && hasLive) {
        setHint("编排配置未变更", kDarkMuted);
        SetSettingsVisible(false);
        return;
    }

    std::filesystem::path coreExe;
    if (!ResolveCoreExecutable(coreExe)) {
        setHint("找不到 ecdi-core.exe（先构建：go build -o core/bin/ecdi-core.exe ./cmd/ecdi-core）",
                kErrorDark);
        return;
    }
    std::string coreArgs;
    std::string apiKey;
    std::string displayModel;
    if (!ResolveCoreLaunchConfig(coreArgs, apiKey, displayModel)) {
        setHint("无法解析启动配置（检查提供商与凭据）", kErrorDark);
        return;
    }
    m_options.corePath = coreExe;
    m_options.coreArgs = coreArgs;
    m_coreApiKey = apiKey;

    Session* live = CreateSessionFromOptions();
    if (!live) {
        setHint("core 启动失败（见 core-stderr 日志）", kErrorDark);
        return;
    }
    SwitchToSessionByPtr(live);
    SetSettingsVisible(false);
    m_modelListDirty = true;
    if (m_appConfig.orchestratorEnabled) {
        AddNoticeRow("[双模型编排已启用] 规划：" + m_appConfig.plannerProviderId + "/" +
                         m_appConfig.plannerModel + " → 执行：" +
                         m_appConfig.executorProviderId + "/" + m_appConfig.executorModel,
                     kDarkMuted);
    } else {
        AddNoticeRow("[双模型编排已关闭，已切回单模型会话]", kDarkMuted);
    }
}
