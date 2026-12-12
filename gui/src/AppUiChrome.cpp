// ============================================================
// UI 外壳：建树入口（BuildUi / RebuildUi）、顶栏、底栏、root 布局
// ------------------------------------------------------------
// 为什么单独一个文件：这里回答的是「窗口由哪几块组成、每块多高」——是**结构**，
//   不是内容。中栏里具体长什么样归 AppUiMain.cpp，摆位归 AppHud.cpp。
//   三者的修改理由完全不同：加一块区域改这里，改一个气泡改 Main，改像素位置改 Hud。
// ★★ 2026-10-30（浮层迁移，docs/overlay-migration-plan.md §3）：本文件里那个
//   `HarnessRootLayout`（逐位复刻 VerticalLayout(0,true) 只为给浮层开 Exempt 豁免）
//   已**整类删除**。根因是浮层不再是 root 的子节点——设置/预览的遮罩与 sheet 改挂
//   `Window::GetOverlayRoot()`（ECDI Phase 42），于是原版 `VerticalLayout` 又变得可用，
//   「可见浮层被当固定尺寸子统计 ⇒ 主区挤成 0×0」这个前提消失了。
//   连带删掉的还有 BuildUi 尾部那段「从 m_scroll 搬到 root 末尾」的转移挂载。
// ★ 2026-10-25：从 App.cpp 切出（Stage 1e）。
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "ThemeUsing.h"
#include "ThemedCaptionBar.h"
#include "UiKit.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#ifdef DrawText
#undef DrawText
#endif

#include "ECDI/Layout/HorizontalLayout.h"
#include "ECDI/Layout/VerticalLayout.h"
#include "ECDI/Theme/PanelStyle.h"
#include "ECDI/Widget/Label.h"
#include "ECDI/Widget/Panel.h"
// ★ 2026-10-25（Stage 3 刀③）：App.h 不再传递包含控件头，用到就自己包。
#include "ECDI/Widget/ScrollView.h"
#include "ECDI/Widget/TextBox.h"
#include "ECDI/Window/CaptionBar.h"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// 跨 TU 共享符号（定义见 AppInternal.h / UiCommon.cpp）
using harness::internal::AddLine;
using harness::internal::ContentWidth;
using harness::internal::ConversationSubtitle;
using harness::internal::ConversationTitle;
using harness::internal::kCanvasPadX;
using harness::internal::kHeaderH;
using harness::internal::kProbeCanvas;
using harness::internal::kSidebarGroupH;
using harness::internal::kSidebarListW;
using harness::internal::kSidebarRowH;

void HarnessApp::BuildUi(ECDI::Window& window) {
    ResetHudCaches();
    ECDI::Widget& root = window.GetRootWidget();
    // ★★ 2026-10-30（浮层迁移）：root 布局回到**原版** `VerticalLayout(0,true)`。
    //   P4 F 当时换 `HarnessRootLayout` 的唯一理由是「可见浮层被当固定尺寸子统计
    //   ⇒ 一开设置主区就被挤成 0×0」，而浮层现在是 overlayRoot 的子节点、
    //   根本不在 root 的子表里 ⇒ 那个前提消失，豁免机制随之作废。
    root.SetLayout(std::make_unique<ECDI::VerticalLayout>(0, true));

    // CaptionBar 是 root 的直接子项：保持贴边全宽，空白区可拖动，按钮由 harness 自绘
    // （ECDI 原生 CaptionBar 把颜色写死，跟不了主题 —— 见 ThemedCaptionBar.h 头注）。
    auto caption = std::make_unique<harness::ThemedCaptionBar>(
        window, "ECDI harness - " + m_options.fixtureName);
    m_caption = caption.get();
    // ★★ 2026-10-21：宽度不再写死 1120 —— 取当前客户区宽度。
    //   写死的后果：窗口一拉伸，标题栏（它自己画最小化/最大化/关闭三个钮）就停在
    //   1120 宽的位置，右侧留一条同色空白、三个钮不在窗口右上角。
    //   ★ 这里读的是**构造时**的真实宽度；运行期变化由 `OnWindowResized` 接手。
    caption->SetSize(std::max(320, window.GetRootWidget().GetWidth()),
                     ECDI::CaptionBar::kDefaultHeight);
    root.AddChild(std::move(caption));

    BuildTopBar(root);
    BuildMainArea(root);
    BuildBottom(root);
    // ★★ 2026-11-03（P0）：`RebuildSessionList` / `RebuildHistoryList` /
    //   `RebuildProjectList` **移到了 `root.Arrange()` 之后**，见下方调用点。
    //   原先它们在这里（Arrange 之前）：那时 `sessList->GetWidth()` 还是
    //   `SetSize(kSidebarListW)` 的 172，而行的宽度正是从它算出来的
    //   （`AppSession.cpp` 的 `curRowW`）⇒ 会话行被永久建成 160 宽；
    //   Arrange 之后 ScrollView 被 `fillCrossAxis` 拉到栏宽，**行不会跟着拉**
    //   （行是绝对定位子控件），于是同一栏里"会话行 160 / 历史行 302−12"
    //   （用户实测截图逐像素量到）。历史区之所以看起来是对的，是因为它启动后
    //   还会被别的路径置脏重建一次——两个列表同形不同命，纯粹是时序巧合。
    // ★★ 2026-10-30（浮层迁移）：这里原本有 18 行「从 m_scroll 搬到 root 末尾 + 注册
    //   Exempt」的转移挂载——随 `HarnessRootLayout` 一起删除。遮罩与 sheet 现在由
    //   `BuildTranscriptViewport` 直接交给 harness 持有（`m_settings*Owned` /
    //   `m_preview*Owned`），首次显示时挂到 `Window::GetOverlayRoot()`（见
    //   `MountSettingsOverlay`）。于是「盖过顶栏/侧栏/检查器」由浮层根保证，
    //   不再依赖 root 的子节点顺序。
    // ★★ 2026-10-26（按模式分流）：首帧与重建都在 root.Arrange() 之前把
    //   `m_devMode` 投影到所有开发者专属控件上——在开发者模式下所有控件本身已是
    //   可见的，同值守卫下零额外 Arrange、零额外 Invalidate。
    m_sidebarCompactVert = false;
    ApplyDevModeVisibility();
    root.Arrange();
    SyncResponsiveColumns();

    // ★★ 2026-11-03（P0）：列表在**布局跑完之后**才建。
    //   行的宽度是从 ScrollView 的**实际**宽度算出来的（`curRowW = f(GetWidth())`），
    //   而宽度只有 `root.Arrange()` 之后才成立（`fillCrossAxis` 把栏宽下放到三个栏）。
    //   ⇒ 顺序错了不是"差几个像素"，是行宽被永久钉在 `SetSize` 的旧值上。
    //   ★ `Rebuild*` 内部都会 `parent->Arrange()` 一次（列表高度是变的），
    //     所以这里三条连着调不会互相留住旧几何。
    //   ★ 三者的顺序无关：会话列表与历史列表互不读写，目录列表读的是 `m_sess`。
    RebuildSessionList();
    RebuildHistoryList();

    // ★★ 2026-10-26：输入框高度在这里**由测量**定下，不留手抄常数。
    //   ★ 为什么必须在这个位置（三条都不可换）：
    //     ① 构造期不行——`PromptBar::~` 之前没有窗口 ⇒ `GetPreferredSize()` 退回
    //        当前尺寸（默认 20），量了等于没量；
    //     ② `root.Arrange()` 之前不行——`LayoutChildren` 用 `PromptBar` 的**实际宽度**
    //        摆子控件，宽度要到父布局分完才有值；
    //     ③ `Show()` 之后不行——首帧已经画出去了，用户会看见压扁的那一瞬。
    //   ★ 为什么放在 `BuildUi` 而不是 `Run()` 里建窗之后：换主题走 `RebuildUi` →
    //     `BuildUi` 同一条路，两条路径共用一处入口（`RebuildUi` ⑧ 的调用只负责
    //     **草稿**的多行高度，与这里的单行初值不冲突：先本函数定单行，再恢复草稿长高）。
    //   实测口径：单行 29（行高 17 + padding 6×2），见 `--grow-probe` 的 baseline 相
    //   `inputH=29 / barH=81 / hintY=43`。
    if (m_promptBar) m_promptBar->SyncInputHeight();
}

// ★★ Step 4 / 0e（2026-10-19）：整树重建——运行期切主题的唯一可行路径。
//   【为什么非拆不可】`Theme.h` 的令牌是引用别名（`inline const Color& kSidebarBg =
//   g_theme.sidebarBg;`），而 ECDI 的 `PanelStyle`/`ButtonStyle` 是**值语义**：
//   `BuildUi` 那一刻把颜色拷进每个控件的 style，之后改 `g_theme` 不会让任何已存在
//   的控件换色（`Theme.h:19-20` 记的正是这条，`Run()` 里那句"必须在 BuildUi 之前"
//   是它的直接后果）。⇒ 要让树换色，只能让树按新令牌重新长一遍。
//   【为什么这是四步里唯一动仪器的】树的子节点之一就是 `CountingPanel`——`paints`
//   与 `frameCount` 的**唯一**来源。拆树会析构它，新面板从 0 开始数 ⇒ 不续接
//   计数器，一次主题切换就把"重绘 22 次"变成"重绘 3 次"，评估基线当场失效。
//   `CountingPanel::SeedCounters` 就是为此存在（它不做例外式的"永不重建"——
//   那会让判据退化成"除了那棵树都行"）。
void HarnessApp::InvalidateViewHandles() {
    for (auto& s : m_sessions) {
        if (s) ClearSessionView(*s);
    }
    m_pendingPromptViews.clear();
    m_agentTabBtns.clear();
    m_renderedAgentBannerId.clear();
    m_modelPopupEntries.clear();
    m_modelPopupSelIdx = -1;
    m_hud = Hud{};
    m_counting = nullptr;
    m_scroll = nullptr;
    m_content = nullptr;
    m_caption = nullptr;
    m_promptBar = nullptr;
    m_usageBarIn = nullptr;
    m_usageBarOut = nullptr;
    m_ctxRing = nullptr;
    m_replayBar = nullptr;
}

void HarnessApp::RebuildUi() {
    if (!m_window) return;

    // ⓪ ★★ 2026-10-30（浮层迁移）：先把 tooltip 收掉。
    //   它是 overlayRoot 上的浮层（不在 root 下 ⇒ 下面的拆树碰不到它），而
    //   `m_tooltipAnchor` 指向的按钮**马上就会被拆掉**——定时器若在飞，
    //   `OnTooltipFire` 会拿一个已析构的锚点算坐标（悬空读）。这里一次性
    //   把「定时器 + 锚点 + 浮层」全部收干净，顺带解决这条历史隐患。
    HideTooltip();

    // ⓪b ★★ 2026-10-31（审计整改批 A 复核）：模型下拉**同样**必须先收。
    //   它是 `ShowOverlay` 注册的浮层（挂 Normal 层），**不在 root 子树里** ⇒
    //   下面的拆树碰不到它。不收的两个后果：
    //     ① 旧下拉留在屏幕上，且仍是**旧令牌**——与设置面板那条「两套同屏、
    //        切主题后配色不跟着变」同族（④ 的注释记的正是这个缺陷形状）；
    //     ② 更硬的一条：`OverlayOptions::exemptWidget` 指向 `modelChip`，而 chip
    //        属于 root 子树、马上被析构。框架的条目里于是留下一个**悬垂指针**，
    //        `Application::OnMouseButtonDown` 的 `IsWithinSubtree(hit, exemptWidget)`
    //        会沿父链上溯 ⇒ 下一次点外就是一次 UAF 读。
    //        ★ ECDI 审计整改批 A 只注销 `anchorWidget` / `previousFocus`，
    //          `exemptWidget` 是同一族的第 5 个、仍未覆盖（已回报，见方案 §11.2）。
    //          本仓先自保：重建前把它收掉，让条目随 `HideOverlay` 一起消失。
    //   ★ 模型位要**先存后还**：`HideOverlay` 会经 `onClosed` 把 `m_modelPopupOpen`
    //     清掉，而重建后的投影（`BuildUi` 末尾 `SetModelPopupOpen(m_modelPopupOpen)`）
    //     读的正是它。不还回去 = 切一次主题就把用户开着的下拉静默吞掉。
    const bool modelPopupWasOpen = m_modelPopupOpen;
    SetModelPopupOpen(false);
    //   ★★ 2026-11-21：思考浮窗**同族第 6 个**，理由逐条同上（`exemptWidget` 指向
    //     `thinkingChip`，同属 root 子树）。漏掉它 = 切一次主题就留一张旧令牌的浮窗
    //     + 一个悬垂 `exemptWidget`（下一次点外 = UAF 读）。
    //     判据由 `--overlay-probe` 的 `thinking-rebuild` 相守着。
    const bool thinkingPopupWasOpen = m_thinkingPopupOpen;
    SetThinkingPopupOpen(false);
    const bool permissionPopupWasOpen = m_permissionPopupOpen;
    SetPermissionPopupOpen(false);
    const bool moreMenuWasOpen = m_moreMenuOpen;
    SetMoreMenuOpen(false);

    // ① 视图侧的用户状态先写回模型。`RebuildTranscriptView` 内部也会调一次，
    //    但这里动的是**整棵树**（连 `m_scroll` 都要换），必须在拆之前再保一次，
    //    否则行的展开/已答会跟着旧控件一起消失（0c 的 `buildTitle` 就是这类回退）。
    SyncRowViewState();
    m_pendingPromptViews.clear();  // old UI widgets are about to be destroyed; Session models survive.

    // ② 评估计数器快照。**必须在拆树之前**读——旧面板一析构就读不到了。
    const size_t paints = m_counting ? m_counting->PaintCount() : 0;
    std::vector<uint64_t> frameUs;
    if (m_counting) frameUs = m_counting->FrameDurationsUs();

    // ③ 用户输入与焦点。输入文本是**唯一无法从模型重建**的界面状态
    //    （`TimelineEntry` 只描述已发生的转录，不描述还没发出去的草稿）。
    //    ★ 光标位置无公开写入点（`TextBox` 只有 `MoveCaret`/`MoveCaretToEnd`，
    //      没有 `SetCaret(size_t)`）⇒ 只能恢复到"末尾"，这是本步的**已知损失**。
    const std::string draft = (m_promptBar && m_promptBar->input())
                                  ? m_promptBar->input()->GetText()
                                  : std::string();

    // ④ 拆掉 root 的全部子节点。`RemoveChild` 走 `Window::ForgetSubtree`
    //    （焦点/捕获/hover 一并注销）⇒ 拆完窗口处于"无焦点"状态，这正是
    //    `Application::OnTimer` 会在下一个 tick 直接 return 的原因
    //    （定时器只派给焦点控件，`Application.cpp:303-339`）——**所以后面必须重设焦点**，
    //    否则回放 tick 停摆、探针再也跑不动。这是本步的头号结构性风险。
    // ★★ 2026-10-30（浮层迁移）：模态浮层**不在 root 下**（挂 overlayRoot）⇒ 上面这个
    //   循环拆不到它们。必须先显式收回，否则 `BuildUi` 会把新 sheet 赋给
    //   `m_settings*Owned`，而旧的那套还挂在浮层树上——**两套同屏**，且旧的仍是旧令牌
    //   （切主题后设置面板配色不跟着变，而「面板还在不在」类判据全绿）。
    //   ★ 收回安全：本函数由 `OnReplayTick` 在派发栈之外调用（`m_uiRebuildPending`），
    //     `RemoveChild` 不会命中「派发中摘自己」那条路径。
    UnmountSettingsOverlay();
    UnmountPreviewOverlay();
    InvalidateViewHandles();
    ECDI::Widget& root = m_window->GetRootWidget();
    while (root.GetChildCount() > 0) {
        root.RemoveChild(root.GetChildAt(0));
    }

    // ⑤ 让 `g_theme` 与 `g_themeLight` 重新对齐（`SwitchTheme` 只是重新赋值，
    //    幂等），然后按新令牌把整棵树建出来。
    harness::SwitchTheme(harness::g_themeLight);
    m_window->SetBackgroundColor(m_options.probeContrast ? kProbeCanvas : harness::kContentBg);
    // ★ ⓪b 的模型位在这里还回去：`BuildUi` 末尾的投影据此用**新令牌**重建下拉。
    //   必须写在 `BuildUi` **之前**——那一行投影就是这条状态的唯一消费者。
    m_modelPopupOpen = modelPopupWasOpen;
    m_thinkingPopupOpen = thinkingPopupWasOpen;
    m_permissionPopupOpen = permissionPopupWasOpen;
    m_moreMenuOpen = moreMenuWasOpen;
    BuildUi(*m_window);

    // ⑥ 续接计数器。`BuildUi` 刚建出的新面板计数为 0；把 ①② 的快照写回去，
    //    于是"重建"在评估读数上是**透明的**（paints 一位不变）。
    if (m_counting) {
        m_counting->SeedCounters(paints, std::move(frameUs));
    }

    // ⑦ 转录区从模型重建。`BuildUi` 只建了空容器（启动时转录本来就是空的），
    //    运行期重建必须自己把 `timeline` 铺回去——`RebuildTranscriptView` 做的就是
    //    这件事（它同时把滚动位置保持在原处）。
    RebuildTranscriptView();
    RebuildChangesCard();
    RebuildAgentList();
    RebuildAgentTabBar();
    if (m_previewOpen) {
        RebuildPreviewContent();
        LayoutPreviewOverlay();
    }

    // ⑧ 恢复草稿。`SetText` 不触发 `RaiseTextChanged`（`TextBox.cpp:121-141`），
    //    故不会误触发任何发送逻辑；`MoveCaretToEnd` 是唯一可用的光标落点。
    if (m_promptBar && m_promptBar->input()) {
        if (!draft.empty()) {
            m_promptBar->input()->SetText(draft);
            m_promptBar->input()->MoveCaretToEnd();
        }
    //   ★★ 2026-10-21：草稿恢复**必须显式重算高度**。
    //     `SetText` 不走 `RaiseTextChanged`（D7 契约），而 `ComposerBox` 的自动长高
    //     挂在 `OnTextChanged` 上 ⇒ 这里若不同步，一个 3 行的草稿会在重建后
    //     被塞回单行高（垂直压扁、光标跑到框外）——而 `CompareUi` 的
    //     `inputText` 通道**读的是文本，看不见高度**，所以这个缺陷在整树重建
    //     探针里是全绿的。这正是"读文本看不见几何"那条老账。
    m_promptBar->SyncInputHeight();
        // ⑨ 焦点交还输入框：既恢复 caret 闪烁（证明焦点真的回来了），
        //    也让 `Application::OnTimer` 重新有派发目标（否则 tick 停摆）。
        m_window->SetFocusedWidget(m_promptBar->input());
    }

    // ⑩ 侧栏显隐是**模型侧状态**（`m_sidebarVisible`），新树默认全可见 ⇒ 按它恢复。
    if (!m_sidebarVisible && m_hud.sidebar) {
        m_hud.sidebar->SetVisible(false);
        if (ECDI::Widget* parent = m_hud.sidebar->GetParent()) parent->Arrange();
    }
    // ⑩c P3.5：设置面板显隐同为模型侧状态 ⇒ 走唯一的投影路径对齐。
    ApplySettingsVisibility();

    // ⑪ 收尾：环进度条的颜色级别缓存要作废（新控件 + 新令牌），HUD 全量刷一次。
    SyncResponsiveColumns(true);
    m_ctxRingLevel = -1;
    ++m_uiRebuilds;
    Relayout();
    FollowTailIfPinned();
    // ★ v7：档位控件是模型侧状态（`m_sess->permissionMode`）的投影，重建后必须重投影。
    SyncPermissionControl();
    RefreshDockedTodoBar();
    m_hudDirty = true;
    RefreshHud();
    RequestRepaint();
}

// 顶栏 HUD（hi-fi .titlebar）：≡ | harness | 会话 chip | 后端 chip | … | 行模式 chip | 圆点+状态
void HarnessApp::BuildTopBar(ECDI::Widget& root) {
    auto bar = std::make_unique<uikit::EdgePanel>(kLine, uikit::EdgePanel::Edges{.bottom = true});
    bar->SetSize(1000, 36);
    bar->SetStyle(ECDI::PanelStyleOverride{
        .background = harness::kDarkTopBg,
        .borderWidth = 0.0f});
    bar->SetLayout(std::make_unique<ECDI::HorizontalLayout>(10, true, 8));

    // ★★ Step 2（2026-10-19）：`≡` 原本是 `Label`——**点不到**（Label 没有
    //   OnMouseButtonUp，基类 `Widget` 的所有鼠标回调都是空实现，
    //   `Widget.cpp:405-421`）。改成 Button 才有回调。
    //   ★ 视觉必须与原来的 Label 一致：22×20、kDarkMuted、SansFont(14)。
    //     `Label` 基线是"水平左对齐+垂直居中"（`TextWidget::CalculateTextPosition`
    //     的默认），而 Button 的水平位置由 `ButtonStyle.textAlignment` 驱动、主题
    //     缺省是 **Center**（ButtonStyle.h:36 的 C30-3）——所以这里显式写 Left，
    //     否则字形会从 22px 宽的左边缘挪到中间，与改前的截图对不上。
    auto menu = std::make_unique<uikit::IconButton>(
        uikit::Icon::Hamburger, "侧栏显隐（Ctrl+B）",
        [this](uikit::TipButton* b) { ShowTooltipFor(b, b->tip()); },
        [this](uikit::TipButton*) { HideTooltip(); });
    menu->SetTextColor(kDarkMuted);
    // ★ 不调 SetFont：原 `Label("≡")` 用的是**主题默认字体**（TextWidget 的
    //   TextStyle 缺省），Button 的 `ApplyTheme` 同样先走 `TextWidget::ApplyTheme`
    //   ⇒ 不覆盖就与改前同源。这里曾经多写了一行 `SansFont(16.0f)`，截图逐像素
    //   比对时发现字形整体下移 2px、笔画变短（y=14/17/20 → 16/19/22）——
    //   `SansFont` 注入的是 `g_theme.sansFamily`，与主题缺省 family 不是同一个字体。
    menu->SetStyle(ECDI::ButtonStyleOverride{
        .background = harness::kDarkTopBg,   // 与顶栏同色 ⇒ 看起来仍是裸字形
        .border = harness::kDarkTopBg,
        .borderWidth = 0.0f,
        .cornerRadius = 0.0f,
        // ★ hover/pressed 必须显式钉成与 background 同色：不写就落回主题缺省，
        //   鼠标掠过左上角会闪一块与顶栏不同的色，还会触发 200ms 背景动画
        //   （`Button::AnimateBackgroundTo` 只在目标 != 当前时启动 ⇒ 同色即零动画、
        //   零额外重绘；这条直接决定 paints/invalidations 读数是否被污染）。
        .pressedBackground = harness::kDarkTopBg,
        .hoverBackground = harness::kDarkTopBg,
        .textAlignment = ECDI::TextAlignment::Left});
    menu->SetSize(22, 20);
    m_hud.sidebarToggle = menu.get();
    // ★ 点完把焦点还给输入框：`Button::CanFocus() == true` ⇒ 派发链里
    //   `Application::OnMouseButtonDown` 已经 `SetFocusedWidget(target)`，
    //   于是输入框失焦 ⇒ **caret 停闪、边框从聚焦色变回常态色**。
    //   截图逐像素比对抓到的正是这条（展开态 vs 再展开态差 1480 px，全部落在
    //   输入框上下边框那一行 `#e86d59` → `#e9e3e0`）。
    //   `≡` 是**窗体级开关**，不接收文本输入，没有理由拿走键盘焦点。
    menu->SetOnClick([this] {
        SetSidebarVisible(!m_sidebarVisible);
        if (m_window && m_promptBar) {
            m_window->SetFocusedWidget(m_promptBar->input());
        }
    });
    bar->AddChild(std::move(menu));

    auto brandBox = std::make_unique<ECDI::Panel>();
    brandBox->SetSize(94, 22);
    brandBox->SetStyle(ECDI::PanelStyleOverride{
        .background = harness::kDarkTopBg,
        .cornerRadius = 0.0f,
        .borderWidth = 0.0f});
    auto emblem = std::make_unique<uikit::IconBadge>(
        uikit::Icon::Brand, 20, harness::kDarkAccent, harness::kDarkAccent,
        harness::kBtnPrimaryInk, 6.0f, 0.85f);
    emblem->SetPosition(0, 1);
    brandBox->AddChild(std::move(emblem));

    auto title = std::make_unique<ECDI::Label>("harness");
    m_hud.title = title.get();
    title->SetTextColor(kDarkInk);
    {
        // ★ 2026-10-18 原型 C：品牌字 15px/700。**"harness" 是纯拉丁** ⇒ 这是
        //   `SemiFont`（`Segoe UI Semibold`）唯一合法的用处——中文串绝不能用
        //   （GDI 回落宋体 / GL 解析 msyhbd.ttc ⇒ 两链不同 face，见 Theme.h）。
        title->SetFont(harness::SemiFont(harness::kFontBrand));
    }
    title->SetPosition(26, 1);
    title->SetSize(68, 20);
    brandBox->AddChild(std::move(title));
    bar->AddChild(std::move(brandBox));

    // ★ 2026-11-18（Codex 风格）：顶栏调试胶囊去边框、去底色，退化为安静的内联元信息标签。
    auto makeChip = [](std::unique_ptr<ECDI::Label> label, int width, bool /*accent*/) {
        auto pill = std::make_unique<ECDI::Panel>();
        pill->SetSize(width, 20);
        pill->SetStyle(ECDI::PanelStyleOverride{
            .background = harness::kDarkTopBg,
            .cornerRadius = 0.0f,
            .borderWidth = 0.0f,
            .borderColor = harness::kDarkTopBg});
        pill->AddChild(std::move(label));
        return pill;
    };
    // ★ 用 `uikit::Centered`（`CenteredLabel`）而非裸 `Label`（2026-10-16 用户反馈
    //   「s-cot-12 / replay 这几个在胶囊内的字位置不对，贴左了，应该居中」）。
    //   根因：`ECDI::Label` **不** override `CalculateTextPosition` ⇒ 基类默认**左对齐**
    //   （`Label.h` 只声明 `OnPaint`；全库只有 `Button` 做水平对齐）。
    //   胶囊是定宽容器 ⇒ 文字必须居中才不显偏。
    auto chipLabel = [](const std::string& text, const ECDI::Color& color, int width) {
        return uikit::Centered(text, width, 22, color, 13.0f, /*mono=*/true);
    };

    auto sessChipLabel = chipLabel("s-____", kDarkMuted, 92);
    m_hud.sessChip = sessChipLabel.get();
    {
        auto pill = makeChip(std::move(sessChipLabel), 92, true);
        m_hud.sessChipPill = pill.get();
        bar->AddChild(std::move(pill));
    }
    {
        auto modeChipLabel = chipLabel("replay", kDarkMuted, 64);
        m_hud.modeChip = modeChipLabel.get();
        auto pill = makeChip(std::move(modeChipLabel), 64, false);
        m_hud.modeChipPill = pill.get();
        bar->AddChild(std::move(pill));
    }

    auto grow = std::make_unique<ECDI::Panel>();
    grow->SetStretch(1);
    grow->SetSize(10, 10);
    bar->AddChild(std::move(grow));

    // ★ 同为胶囊 ⇒ 同样居中（见上方 `chipLabel` 注释）
    auto rowLabel = uikit::Centered("autosize", 80, 20, kDarkMuted, 11.0f, /*mono=*/false);
    m_hud.rowChip = rowLabel.get();
    {
        auto pill = makeChip(std::move(rowLabel), 80, false);
        m_hud.rowChipPill = pill.get();
        bar->AddChild(std::move(pill));
    }

    // ★★ 2026-10-21：后端读数胶囊（`gdi` / `gl`）。
    //
    //   【改前是什么样】`Hud::backendChip` **只被读过、从没被写过**：`RefreshHud`
    //     里有 `if (m_hud.backendChip) { ...SetText(m_backendName + " ▽") }`，
    //     而建树处**根本没有这个控件** ⇒ 那个分支永远不成立，屏幕上从来没有它。
    //     也就是说：一个"看起来存在的读数"实际上不存在，而代码里读得若有其事。
    //     这与 `sessSession` / `sessCore` 是同一类（读了但永不写），
    //     故一并处理，并且把这一类做成了可机检的判据（`--hud-probe`）。
    //
    //   【为什么**不**画 `▽`】原代码拼的是 `m_backendName + " ▽"`，`▽` 是个
    //     "可以点开选"的暗示。但后端**在 `Create` 时就定死了**（`--gl` /
    //     `--backend`，运行期没有任何切换路径：全仓只有一处给 `m_backendName`
    //     赋值，就在 GL 就绪检查之后），切后端要重建整个 `PlatformWindow`。
    //     ⇒ 画一个下拉箭头等于承诺一个不存在的菜单——这正是本步要清掉的那类
    //     "看着能点、其实不能"。所以这里**只显示名字**，不带箭头。
    //   ★ 也不做成 Button：它没有动作可做。做成按钮就是把人引到一条死路上。
    //   ★ **必须**把句柄存进 `Hud`：否则 `RefreshHud` 里那个 `if` 又变成死分支
    //     ——那正是它改前的状态。建树时赋值是这条链唯一的写入点。
    {
        auto backendLabel = chipLabel(m_backendName, kDarkMuted, 52);
        m_hud.backendChip = backendLabel.get();
        auto pill = makeChip(std::move(backendLabel), 52, false);
        m_hud.backendChipPill = pill.get();
        bar->AddChild(std::move(pill));
    }

    bar->AddChild(uikit::DotCell(8, kOkDark, 20, &m_hud.statusDot));

    auto state = std::make_unique<ECDI::Label>("idle");
    m_hud.stateChip = state.get();
    state->SetTextColor(kDarkMuted);
    {
        state->SetFont(harness::SansFont(14.0f));
    }
    // ★ 2026-11-04：60 → 104（协议 v5）。并行时文本形如「思考中… 2代理」，
    //   60px 会把「代理」两个字裁掉（Label 单行裁剪）——而裁掉的恰好是
    //   **唯一新信息**。加宽的 44px 由顶栏中段的 stretch 吸收，右侧只用
    //   平移不改序（顶栏最窄窗口下仍有余量）。
    //   预留「N后台」并显时的宽度（与 RefreshHud 的 stateChip 后缀配套）。
    state->SetSize(116, 20);
    bar->AddChild(std::move(state));

    // ★★ 2026-12-02（Composer 单行化）：模型 / 思考 chip **回到顶栏**，排在主题钮左边。
    //   为什么必须离开 Composer：单行卡片的高度预算只够「输入框 + 按钮」一行，chip
    //   原本和提示行一起占掉卡片的第二行（77px），是真·单行的唯一障碍。
    //   ★ 这是对 2026-11-18「Codex 风格：chip 进 Composer 左下角」的**部分回退**，
    //     不是忘了。侧栏/会话头的三个 icon 按钮在最小窗口（中栏 444）已经吃满，
    //     再挂两个 chip 会溢出；顶栏是全窗宽，只有 880px 最小窗才需要代价。
    //   ★ 数据/点击/Ctrl+M/工具提示全部沿用原句柄（`m_hud.modelChip` / `m_hud.thinkingChip`），
    //     唯一的行为变更是**弹窗方向**：chip 从卡片底边到了窗口顶边，弹窗必须向下展开
    //     （见 `RepositionModelPopup` / `RepositionThinkingPopup` 的头注）。
    {
        auto modelChip = std::make_unique<uikit::TipButton>(
            "— ﹀", "模型切换（Ctrl+M）——仅 idle 发出，运行中自动排队",
            [this](uikit::TipButton* b) { ShowTooltipFor(b, b->tip()); },
            [this](uikit::TipButton*) { HideTooltip(); });
        m_hud.modelChip = modelChip.get();
        modelChip->SetTextColor(kDarkMuted);
        modelChip->SetFont(harness::SansFont(harness::kFontSmall));
        modelChip->SetStyle(ECDI::ButtonStyleOverride{
            .background = ECDI::Color(0, 0, 0, 0),   // 幽灵按钮：无底无框，悬停才显形
            .borderWidth = 0.0f,
            .cornerRadius = 11.0f,
            .pressedBackground = kToolHeaderPressed,
            .hoverBackground = kToolHeaderHover});
        modelChip->SetSize((m_window && m_window->GetRootWidget().GetWidth() < 960) ? 130 : 150, 22);
        modelChip->SetOnClick([this] { SetModelPopupOpen(!m_modelPopupOpen); });
        bar->AddChild(std::move(modelChip));
    }
    {
        auto thinkingChip = std::make_unique<uikit::TipButton>(
            "思考: 默认 \xEF\xB9\x80", "思考开关 / 强度设置（按模型配置发送）",
            [this](uikit::TipButton* b) { ShowTooltipFor(b, b->tip()); },
            [this](uikit::TipButton*) { HideTooltip(); });
        m_hud.thinkingChip = thinkingChip.get();
        thinkingChip->SetTextColor(kDarkMuted);
        thinkingChip->SetFont(harness::SansFont(harness::kFontSmall));
        thinkingChip->SetStyle(ECDI::ButtonStyleOverride{
            .background = ECDI::Color(0, 0, 0, 0),
            .borderWidth = 0.0f,
            .cornerRadius = 11.0f,
            .pressedBackground = kToolHeaderPressed,
            .hoverBackground = kToolHeaderHover});
        thinkingChip->SetSize(84, 22);
        thinkingChip->SetOnClick([this] { SetThinkingPopupOpen(!m_thinkingPopupOpen); });
        // ★ 最小窗口（880）顶栏固定宽预算 822 + 思考 chip 100 会溢出 ⇒ 窄窗让它让位。
        //   不是死路：思考样式/强度在设置面板里逐模型可改（`settingsThinking*`）。
        thinkingChip->SetVisible(!m_window || m_window->GetRootWidget().GetWidth() >= 1000);
        bar->AddChild(std::move(thinkingChip));
    }

    // ★★ Step 4 / 0e（2026-10-19）：运行期主题切换控件。
    //   【为什么必须放在顶栏】它是**全局**状态的中枢，不是某个面板的属性；
    //   侧栏是会话的容器、检查器是读数的容器，都不该承载"整个程序长什么样"。
    //   【为什么是 Button】切换的唯一正确路径是"点一下 → 回调 → `RebuildUi`"。
    //   若做成 Label 加别处的热键，就没法用合成点击验证它——`RunThemeProbe` 的
    //   `toggle` 相走的正是 `SynthesizeClickAt` → 真实派发链 → `RaiseClick`。
    //   【为什么这里可以调 SetFont 而 `≡` 不行】`≡` 的 bug 是"用了与主题缺省不同
    //   的 family 导致字形漂移"；本钮显式指定 `SansFont`，两侧（深/浅）都按同一
    //   规则现算，不存在"和谁不一样"的问题。
    const uikit::Icon themeIcon = harness::g_themeLight ? uikit::Icon::Moon : uikit::Icon::Sun;
    const std::string themeTip = harness::g_themeLight ? "切换到深色主题" : "切换到浅色主题";
    auto themeBtn = std::make_unique<uikit::IconButton>(
        themeIcon, themeTip,
        [this](uikit::TipButton* b) { ShowTooltipFor(b, b->tip()); },
        [this](uikit::TipButton*) { HideTooltip(); });
    m_hud.themeToggle = themeBtn.get();
    themeBtn->SetTextColor(kDarkMuted);
    themeBtn->SetStyle(ECDI::ButtonStyleOverride{
        .background = ECDI::Color(0, 0, 0, 0),
        .borderWidth = 0.0f,
        .cornerRadius = 11.0f,
        .pressedBackground = kToolHeaderPressed,
        .hoverBackground = kToolHeaderHover});
    themeBtn->SetSize(28, 22);
    themeBtn->SetOnClick([this] {
        // 真翻转在回调里做（只改 `g_theme` 与 `g_themeLight`，不碰任何控件）。
        harness::SwitchTheme(!harness::g_themeLight);
        // ★ **绝不在回调里重建**：这个 lambda 正在 `Button::RaiseClick` 的栈上执行，
        //   而重建会 `root.RemoveChild` 掉**当前这个按钮**——那就是拿正在执行的
        //   对象去析构它自己（与 Step 1 的 `m_sidebarDirty` 完全同族，见其头注）。
        //   ECDI Phase 35 的 `RequestRemove` 延迟析构只保护走它那条路径的调用；
        //   `RemoveChild` 是同步析构，必须由我们保证不在派发栈上调用。
        m_uiRebuildPending = true;
    });
    bar->AddChild(std::move(themeBtn));

    root.AddChild(std::move(bar));
}

// 状态栏（hi-fi .statusbar）：圆点+状态 | 消息数 | tokens | 重绘（Composer 已收进中栏）
void HarnessApp::BuildBottom(ECDI::Widget& root) {
    auto status = std::make_unique<uikit::EdgePanel>(kLine, uikit::EdgePanel::Edges{.top = true});
    m_hud.statusBar = status.get();
    status->SetSize(1000, 26);
    status->SetStyle(ECDI::PanelStyleOverride{
        .background = harness::kDarkTopBg,
        .borderWidth = 0.0f});
    status->SetLayout(std::make_unique<ECDI::HorizontalLayout>(14, true, 6));

    status->AddChild(uikit::DotCell(7, kOkDark, 14, &m_hud.sbDot));

    auto stState = std::make_unique<ECDI::Label>("idle");
    m_hud.stState = stState.get();
    stState->SetTextColor(kDarkMuted);
    stState->SetStretch(1);
    stState->SetSize(200, 16);
    status->AddChild(std::move(stState));

    auto monoLine = [](const std::string& text, int width) {
        auto lbl = std::make_unique<ECDI::Label>(text);
        lbl->SetTextColor(kDarkMuted);
        ECDI::Font f = harness::MonoFont(13.0f);
        lbl->SetFont(f);
        lbl->SetSize(width, 16);
        return lbl;
    };
    m_hud.stMsgs = AddLine(*status, "0 / 0 msg", kDarkMuted, false, 120, harness::kFontMicro);
    m_hud.stTokens = AddLine(*status, "tokens —", kDarkMuted, false, 150, harness::kFontMicro);
    m_hud.stPaint = AddLine(*status, "paints —", kDarkMuted, false, 210, harness::kFontMicro);
    root.AddChild(std::move(status));
}
