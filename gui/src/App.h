#pragma once
// 应用组装（规格 §3）：三栏工作台（低保真原型变体 A）。
// 顶栏 HUD · 左栏（会话/回放进度）· 中栏转录 · 右栏检查器（协议健康/评估读数/用量）
// · Composer · 状态栏；~30Hz 定时器拉取回放行、合并 delta；退出时输出评估摘要（§6.3）。

#include "ChildSource.h"
#include "CountingPanel.h"
#include "MeasureProbe.h"
#include "PaintProbe.h"
#include "PromptBar.h"
#include "ProtocolWriter.h"
#include "ReplaySource.h"
#include "Transcript.h"
#include "AppConfig.h"
#include "McpConfig.h"
#include "SessionStore.h"

#include "ECDI/Application/Application.h"
#include "ECDI/Core/Color.h"
#include "ECDI/Core/Image.h"
#include "ECDI/EventSystem/Window/DropFilesEvent.h"
// ★★ 2026-10-21：`OnWindowResized` 的 override 签名需要完整类型。
//   `Application.h` 里只有前置声明（`class WindowResizedEvent;`）——
//   前置声明够写引用形参，但 override 检查要在派生类里比对基类签名，
//   完整定义更稳妥（且 `event.GetWidth()` 必须有定义）。
#include "ECDI/EventSystem/Window/WindowResizedEvent.h"
// ★★ 2026-10-21：`SynthesizeKey(ECDI::KeyCode, bool)` 的形参需要完整枚举，
//   而按值传参**不能**用前置声明（枚举无法前置声明）⇒ 必须包这个头。
#include "ECDI/EventSystem/Input/KeyBoard/KeyCode.h"
// ★ P4 Phase B：SynthesizeKey 第三参（KeyModifier 按值）与 HandleGlobalKeyDown
//   的形参都需要完整枚举定义。
#include "ECDI/EventSystem/Input/KeyBoard/KeyModifier.h"
// ★★ 2026-10-25（Stage 3 刀③）：控件类型一律前置声明，不包 `ECDI/Widget/*.h`。
//   判据（改前实测）：`ECDI::Label*` / `Button*` / `Panel*` / `ScrollView*` / `TextBox*`
//   在 App.h 里共 72 处，**全是指针**；仅有的两处引用形参（`BuildSidebar(ECDI::Panel&)` /
//   `BuildInspector(ECDI::Panel&)`）也不需要完整类型；App.h 里没有一处内联函数体
//   （只有 2 处单行内联）⇒ 不存在「内联用到完整类型因而不能降级」的阻碍。
//   ★ 收益是**重编半径**不是行数：App.h 被 19 个 TU 包含，改一个控件头现在只重编
//     真正使用它的那些 TU。这条债是 Stage 1 拆分放大的（见交接文档 §7.4）。
//   ★ 例外，别顺手改：`WindowResizedEvent` / `KeyCode` / `KeyModifier`（上方三条注释已写明）；
//     `ECDI::Color` 在 `Notice` 里是**值成员**，`Color.h` 必须留。
//   ★ `ECDI::Widget` 不用在这里声明——`Application.h` 已经前置声明了它。
namespace ECDI {
class Button;
class CollapsiblePanel;
class Label;
class Panel;
class ProgressBar;
class RingProgressBar;
class ScrollView;
class TextBox;
}  // namespace ECDI

// ★ 2026-11-04：spinner 的**具体类型**只在建行（AppTranscript）与 tick
//   （AppHud）两处用到，故沿用本头"控件类型一律前置声明"的规矩。
namespace uikit {
class SpinnerButton;
}

class SplitterBar;

#include <chrono>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

// ★ 2026-10-25（Stage 3 刀①）：命令行选项已搬到 `CliOptions.h`（逐字节未改）。
#include "CliOptions.h"
#include "ProbeTypes.h"
#include "ProbeState.h"

class HarnessApp;   // 前置（HarnessApplication 转发用）

// Application 子类：只把本应用的三个定时器路由进 HarnessApp，
// 其余（光标闪烁 / 动画 tick）转发基类——与 ECDI ModelProbe 同款先例。
//
// ★★ 2026-10-21：新增 `OnWindowResized` 转发（窗口可拉伸）。
//   为什么**必须**在 Application 层接，而不是在某个 Widget 上接：
//   `WindowResizedEvent` 不是坐标事件（没有 HitTest 目标），框架把它交给
//   `Application::OnWindowResized`。而基类那一份**只**同步 `RootWidget` 的尺寸——
//   它不知道转录行是「按内容宽度测出来」的，也不知道 caption 是定宽的。
//   ⇒ 基类做完它那一步之后，我们还必须再走一遍**我们自己的**重排链。
//   ★ 调用 `ECDI::Application::OnWindowResized(event)` 在前：基类负责 root 尺寸，
//     我们的重排依赖它已经生效（漏掉就是按旧宽度重排一次，白跑）。
class HarnessApplication : public ECDI::Application {
public:
    void SetOwner(HarnessApp* owner) { m_owner = owner; }

protected:
    void OnTimer(const ECDI::TimerEvent& event) override;
    void OnWindowResized(const ECDI::WindowResizedEvent& event) override;
    void OnWindowCloseRequested(const ECDI::WindowCloseRequestedEvent& event) override;
    // ★★ P4 Phase A（2026-10-25）：滚轮/键盘在基类派发**之后**刷新「跳到最新」
    //   （顺序 = 滚动先真发生，再读 offset 算显隐）。
    // ★★ P4 Phase B：OnKeyDown 在转基类**之前**先判全局快捷键（基类是派发器，
    //   单收件人语义下焦点控件会先吃掉 Ctrl 组合）——命中即 SetHandled 返回，
    //   不再派给焦点控件；未命中原样转基类再做 Phase A 的导航键刷新。
    void OnMouseWheel(const ECDI::MouseWheelEvent& event) override;
    void OnKeyDown(const ECDI::KeyDownEvent& event) override;
    void OnDropFiles(const ECDI::DropFilesEvent& event) override;

private:
    HarnessApp* m_owner = nullptr;
};

class HarnessApp {
public:
    explicit HarnessApp(CliOptions options);
    ~HarnessApp();

    int Run();   // 进入消息循环；退出后写评估摘要

    // HarnessApplication 回调
    void OnReplayTick();
    void ExpireCopiedButtons();   // 「已复制」1.5s 后还原为「复制」
    void OnAutoClose();
    void OnSweepTick();
    // ★★ 2026-10-21：窗口客户区变了（用户拉伸窗口）。
    //   契约（与 `RebuildUi` 同一族，但**不**重建树）：
    //     ① 基类先把 root 尺寸同步好（由 `HarnessApplication` 保证顺序）；
    //     ② caption 是**定宽**创建的（`SetSize(1120, ...)`），必须跟着改宽；
    //     ③ 转录行宽度是按 `ContentWidth(m_scroll)` 量出来的 ⇒ 必须 `Relayout()`
    //        重测，否则大窗口里文字仍按 1120 时的宽度折行、只用到左侧一条；
    //     ④ `FollowTailIfPinned()`：用户在底部时，重排后要保持贴底（否则一拉伸
    //        就被甩到上面去）。
    //   ★ 不做 `RebuildTranscriptView`：尺寸变化不动模型，重建是白花的测量成本，
    //     而且会把滚动位置和展开态再跑一遍（`Relayout` 已足够）。
    void OnWindowResized(int width, int height);
    bool ShouldAllowWindowClose();
    bool SendPrompt(const std::string& text, const std::vector<std::string>& images = {}); // P1.5：发送路径（按钮与自动发共用）
    void HandleDroppedFiles(const std::vector<std::string>& paths);
    // ★★ P4 Phase A（2026-10-25）：「跳到最新」按钮刷新（HarnessApplication 的
    //   滚轮/键盘 override 在基类派发完之后调）。全部只读查询 + 同值守卫的
    //   SetVisible（M9：同值不 Invalidate）⇒ 高频调用零重绘代价。
    void RefreshJumpButton();
    // tick 脏检查：offset 与缓存不等才真正刷新（拖滚动条滑块没有事件回调，
    //   靠 caret 闪烁定时器的节拍兜底——禁止无条件刷新，CountingPanel 读数纪律）。
    void DirtyRefreshJumpButton();
    // ★★ P4 Phase B（2026-10-25）：全局快捷键分派（HarnessApplication::OnKeyDown
    //   在转基类**之前**调用）。命中返回 true ⇒ 调用方 SetHandled 且不派给焦点控件。
    //   表：Ctrl+B 侧栏 · Ctrl+I 检视栏 · Ctrl+, 设置 · Ctrl+N 新建会话 ·
    //   Esc 按 设置 > ···菜单 优先级逐层关（模型浮窗 Phase H 接入后插中间层）。
    //   ★ 刻意不拦 Ctrl+A/C/X/V/Z（TextBox 编辑语义）与 Enter（PromptBar 发送）。
    bool HandleGlobalKeyDown(const ECDI::KeyDownEvent& event);
    // ★★ P4 Phase B：检视栏显隐的唯一入口（中栏头 `≡` 按钮与 Ctrl+I 共用；
    //   抽出前逻辑内联在按钮回调里，全局键没有可复用的路径）。
    void ToggleInspector();
    // ★★ 2026-10-27：检视栏可见性的**唯一落地口**（`ToggleInspector` /
    //   `SetDevMode` 两条路径共用）。
    void ApplyInspectorVisibility();
    // ★★ 2026-10-27：版心**可视带宽**的唯一计算口（下面两个几何函数都读它）。
    //   = 视口宽 − 滚动条厚。★ **恒扣条厚**，不看条是否可见——条可见性 ← 内容高
    //   ← 换行结果 ← 版心宽 ← 条可见性 是一个回环，取"可见才扣"就有两个自洽解
    //   （`--resize-probe` roundtrip 实测：同一尺寸下通栏行 626 → 622）。
    //   ★ 为什么不用 `ContentWidth()`：它扣的 40 全在**右侧**（条 + 右边距），
    //     左留白 16、右留白 24 ⇒ 最小尺寸下右侧明显比左侧宽（实测反馈）。
    [[nodiscard]] int TranscriptAvailWidth() const;
    // ★★ 2026-10-27：转录列**版心宽**的唯一计算口（`Relayout` / 「跳到最新」/ 空态卡共用）。
    //   模型 = 参考载体的**分级** max-width（2026-11-03）：
    //     `min(可用宽, clamp(可用宽 × 72%, kTranscriptWMin, kTranscriptWMax))`。
    //     · 窗口窄 ⇒ 内容列**占满**（只留画布边）；
    //     · 中段 ⇒ 72% 渐宽；宽屏 ⇒ 钉在硬顶，余量由 `TranscriptCanvasX()` **左右平分**。
    //   ★ 别再退回"扣掉检视栏宽"那版：那会让小窗口里也永远窄一条（实测：观感像布局坏了）。
    //   ★ 代价必须知道：检视栏开合会改变可用宽 ⇒ 在"版心未顶到硬顶"的窗口里版心会真的
    //     变化 ⇒ 换行缓存失效 ⇒ 一次全文档重测。可用宽 ≥ 硬顶（1080）才免疫。
    [[nodiscard]] int TranscriptLayoutWidth() const;
    // ★★ 2026-10-27：版心在视口内的**左偏移**（唯一计算口）。
    //   为什么要有它：检视栏收起后视口比版心宽 230px，这段余量**必须左右平分**——
    //   只放右侧就是"内容贴左边、右边空一大口"，视觉上明显失衡（实测反馈）。
    //   公式 `(scrollW − 行宽)/2`，行宽 = 版心宽 − 2×kCanvasPadX。
    //   ★★ 二改：上一版是 `(可用宽 − 版心宽)/2 + kCanvasPadX`，而**行宽 = 版心宽 −
    //     2×pad** ⇒ 行在版心里右贴 2×pad、左贴 0 ⇒ 实测左 16 / 右 48（差 32）。
    //     注释写"两侧严格相等"、算式却不是——这类"算式与注释不符"只能靠探针抓。
    //   现在按**行宽**居中，左右恒等（占满档 18/18，封顶档两侧相等）。
    [[nodiscard]] int TranscriptCanvasX() const;
    // ★★ 2026-12-02（Composer 单行化 + 版心对齐）：把版心宽下发给 Composer。
    //   `Relayout` 开头调；`PromptBar::SetMaxCardWidth` 带同值守卫 ⇒ 重复调用零成本。
    void SyncComposerWidth();
    // ★★ P4 Phase E：tooltip 单例浮层。ShowTooltipFor 记锚点 + 起 400ms 定时器
    //   （kTooltipTimer 到点才显示——TipButton::OnMouseEnter 调）；leave/点击
    //   即 HideTooltip。
    // ★★ 2026-10-30（浮层迁移）：改走 `Window::ShowOverlay` 的 **Tooltip 层**，
    //   不再挂 m_scroll。于是「不被视口裁剪」「点穿」「单例」三件事都由框架保证，
    //   `m_hud.tooltip` / `m_hud.tooltipText` 只在**显示期间**有效（关闭即销毁）。
    void ShowTooltipFor(const ECDI::Widget* anchor, const std::string& text);
    void HideTooltip();
    void HideTooltipIfInSubtree(const ECDI::Widget* subtree);
    // 关掉当前显示中的 tooltip 并把两个句柄置空（`HideOverlay` 帧末才析构，
    //   置空必须在同一处完成，否则中间态是悬空指针）。`HideTooltip` 会调它。
    void HideTooltipOverlay();
    // kTooltipTimer 到点：若锚点仍在（未 leave），定位并显示浮层。
    void OnTooltipFire();

    static constexpr int kReplayTimer = 100;   // ~30Hz（33ms）
    static constexpr int kCloseTimer = 101;    // --auto-close
    static constexpr int kSweepTimer = 102;   // --scroll-sweep 步进
    static constexpr int kTooltipTimer = 103; // ★ P4 E：tooltip 400ms 延迟

private:
    // 顶栏 / 侧栏 / 检查器 / 状态栏里的动态文本（非拥有——Widget 树所有）
    struct Hud {
        ECDI::Label* title = nullptr;        // 顶栏：harness — fixture
        ECDI::Label* rowChip = nullptr;      // 顶栏：autosize | listlayout
        ECDI::Label* backendChip = nullptr;  // 顶栏：gdi / gl
        ECDI::Label* sessChip = nullptr;     // 顶栏：会话 id chip
        ECDI::Label* modeChip = nullptr;     // 顶栏：replay / live / empty（修硬编码 "replay"）
        // ★★ 2026-10-26（按模式分流）：开发者专属控件/容器的句柄。
        //   ★ 为什么在用户模式下仍然把所有 HUD 控件**建出来**、只用 `SetVisible(false)` 隐藏：
        //     ① `--hud-probe` 的 `HudUnbuilt()` 断言 `RefreshHud` 摸过的每一个 `m_hud.X`
        //        都非空；若建树时跳过，切换到用户模式或探针下会触发死分支报红；
        //     ② 运行期按 `Ctrl+Shift+D` 或点 `···` 菜单切换模式时，只需调一次
        //        `ApplyDevModeVisibility()` + 父容器 `Arrange()`，无需整树拆建。
        ECDI::Panel* sessChipPill = nullptr;     // 顶栏会话 id 药丸壳
        ECDI::Panel* modeChipPill = nullptr;     // 顶栏来源模式药丸壳
        ECDI::Panel* rowChipPill = nullptr;      // 顶栏行模式药丸壳
        ECDI::Panel* backendChipPill = nullptr;  // 顶栏后端药丸壳
        ECDI::Panel* statusBar = nullptr;        // 底栏（26px 评估状态栏）
        ECDI::Panel* sessProgressRow = nullptr;  // 左栏：回放进度计数行容器
        ECDI::Panel* workspaceCard = nullptr;    // 左栏：工作区卡片容器
        ECDI::Label* historyHeader = nullptr;    // 左栏：「历史」分区标题
        ECDI::Panel* inspProbeCard = nullptr;    // 右栏：「渲染探针」卡片
        ECDI::Panel* inspHealthCard = nullptr;   // 右栏：「协议健康」卡片
        ECDI::Button* devModeMenuBtn = nullptr;  // ··· 菜单：「开发者视图 / 简洁视图」切换钮
        ECDI::Panel* statusDot = nullptr;    // 顶栏状态圆点（ok/dim 随 state 翻色）
        ECDI::Panel* sbDot = nullptr;        // 状态栏圆点
        // ★★ P3.5（2026-10-24）：设置面板（首启引导 / `···` 菜单「设置」入口）。
        //   面板占中栏 scroll 的槽位；显隐是模型侧状态 `m_settingsVisible`
        //   （重建后按它恢复——与 `m_sidebarVisible` 同一条纪律）。
        ECDI::Panel* settingsPanel = nullptr;    // 设置 sheet（P4 F 起挂 m_scroll 浮层）
        // ★★ P4 Phase F（2026-10-25）：模态遮罩（Button 铺满转录视口）。
        //   Button 而非 Panel：Panel::ContainsPoint 恒 false（输入透传）挡不住
        //   点击；Button 可命中 + 点击被消费（空回调）= 点击拦截。半透明色
        //   = ECDI #71/REQ-11 的首个半透明消费者（DrawRect 路径经 BlendAlphaSolid
        //   消费；双后端实证，见方案 §8 评审定案）。
        ECDI::Button* settingsMask = nullptr;    // 遮罩（点击吞掉；关闭走 Esc/Ctrl+,）
        // ★★ P4 F 修复（实测反馈）：字段区 ScrollView 句柄——浮层面板 Arrange
        //   递归摆字段后，还需 UpdateContentExtent 重算内容范围（否则 extent=0，
        //   字段区不可见/不可滚）。
        ECDI::ScrollView* settingsSv = nullptr;  // 设置面板内部滚动区
        // ★★ P4 Phase I（2026-10-26）：文件预览 sheet（模态浮层，与设置同款机制，
        //   贴右不居中）。显隐是模型侧状态 `m_previewOpen`（重建后按它恢复）。
        ECDI::Button* previewMask = nullptr;     // 遮罩（点击吞掉；关闭走 Esc/×）
        ECDI::Panel* previewPanel = nullptr;     // 预览 sheet
        ECDI::ScrollView* previewSv = nullptr;   // 预览体滚动区
        ECDI::Label* previewBadge = nullptr;     // 预览头徽标（[只读] / [Diff]）
        ECDI::Label* previewTitle = nullptr;     // 文件名行
        ECDI::Panel* previewDiffBar = nullptr;   // Diff 模式顶部回合/文件条
        ECDI::ScrollView* previewDiffTurns = nullptr; // Diff 模式回合胶囊行
        ECDI::ScrollView* previewDiffFiles = nullptr; // Diff 模式文件胶囊行
        ECDI::Button* previewRollbackBtn = nullptr; // Diff 模式一键撤销钮
        ECDI::Widget* previewBody = nullptr;     // 行容器（GetContentView，OpenPreview 后重建）
        ECDI::Button* previewRawBtn = nullptr;   // 预览底栏：「查看原文」
        ECDI::Button* previewRevealBtn = nullptr;// 预览底栏：「在资源管理器中显示」
        ECDI::Button* previewCopyBtn = nullptr;  // 预览底栏：「复制路径」按钮（1.5s 复位用）
        ECDI::Button* previewCopyDiffBtn = nullptr; // 预览底栏：「复制 Diff」按钮（1.5s 复位用）
        ECDI::Button* previewCopyTranscriptBtn = nullptr; // 预览底栏：「复制转录」按钮
        ECDI::Button* previewKillJobBtn = nullptr;        // 预览底栏：「终止任务」按钮
        ECDI::Panel* inspBgCard = nullptr;                // 右栏：「后台与定时」卡片
        ECDI::Panel* bgList = nullptr;                    // 右栏：「后台与定时」列表容器
        ECDI::Button* closeConfirmMask = nullptr;         // 关闭二次提醒遮罩
        ECDI::Panel* closeConfirmPanel = nullptr;         // 关闭二次提醒浮层
        ECDI::Label* closeConfirmTitle = nullptr;
        ECDI::Panel* closeConfirmBody = nullptr;
        ECDI::Button* closeConfirmCancelBtn = nullptr;
        ECDI::Button* closeConfirmForceBtn = nullptr;
        // ★★ §9.5（2026-10-27）：识别名 / 显示名两个字段（原来只有 BaseURL 派生）。
        ECDI::TextBox* settingsProviderId = nullptr;    // 识别名（机器键，唯一）
        ECDI::TextBox* settingsProviderName = nullptr;  // 显示名（可重复，空 ⇒ 回落 id）
        ECDI::TextBox* settingsBase = nullptr;   // BaseURL（单行）
        ECDI::TextBox* settingsApiFormat = nullptr; // 协议格式（openai-chat / openai-responses / anthropic）
        ECDI::TextBox* settingsKey = nullptr;    // API Key（单行 + Password 掩码）
        ECDI::TextBox* settingsModel = nullptr;  // 模型名（单行）
        // ★ P3.6：容量挡位（上下文 200K/500K/1M；输出 4K/8K/16K/32K/64K）+ 提供商列表。
        ECDI::TextBox* settingsContext = nullptr;  // 上下文容量（token，数字）
        ECDI::TextBox* settingsMaxOut = nullptr;   // 输出上限 max_tokens（数字）
        ECDI::TextBox* settingsThinkingStyle = nullptr;  // 思考协议风格（reasoning_effort / thinking / enable_thinking）
        ECDI::TextBox* settingsPermissionMode = nullptr; // v6：默认权限模式（plan / ask / edit / auto）
        ECDI::TextBox* settingsAllowReadOnlyCmds = nullptr; // v6：只读 git 命令自动放行（off / on）
        ECDI::TextBox* settingsLiveStepFold = nullptr;      // v6：运行中次级折叠（b1 / b2）
        ECDI::TextBox* settingsWorkspace = nullptr;         // v7：默认工作区（首次使用必填）
        ECDI::Button* settingsWorkspaceBrowse = nullptr;    // v7：默认工作区「浏览…」
        ECDI::Panel* settingsTabBar = nullptr;
        ECDI::Button* settingsTabConn = nullptr;
        ECDI::Button* settingsTabOrch = nullptr;
        ECDI::Button* settingsTabMcp = nullptr;
        ECDI::ScrollView* settingsOrchSv = nullptr;
        ECDI::ScrollView* settingsMcpSv = nullptr;
        ECDI::Button* mcpScopeWorkspaceBtn = nullptr;
        ECDI::Button* mcpScopeGlobalBtn = nullptr;
        ECDI::Button* mcpReloadOnlyBtn = nullptr;
        ECDI::Label* mcpScopePathLabel = nullptr;
        ECDI::Panel* mcpServerList = nullptr;
        ECDI::Button* mcpNewBtn = nullptr;
        ECDI::Button* mcpImportToggleBtn = nullptr;
        ECDI::Panel* mcpImportPanel = nullptr;
        ECDI::TextBox* mcpImportBox = nullptr;
        ECDI::Button* mcpImportApplyBtn = nullptr;
        ECDI::TextBox* mcpNameBox = nullptr;
        ECDI::Button* mcpTransportStdioBtn = nullptr;
        ECDI::Button* mcpTransportHttpBtn = nullptr;
        ECDI::Button* mcpTransportSseBtn = nullptr;
        ECDI::Button* mcpDisabledBtn = nullptr;
        ECDI::TextBox* mcpTimeoutBox = nullptr;
        ECDI::Panel* mcpStdioGroup = nullptr;
        ECDI::TextBox* mcpCommandBox = nullptr;
        ECDI::TextBox* mcpArgsBox = nullptr;
        ECDI::TextBox* mcpEnvBox = nullptr;
        ECDI::Panel* mcpRemoteGroup = nullptr;
        ECDI::TextBox* mcpUrlBox = nullptr;
        ECDI::TextBox* mcpHeadersBox = nullptr;
        ECDI::Button* orchEnableOffBtn = nullptr;
        ECDI::Button* orchEnableOnBtn = nullptr;
        ECDI::Button* orchApprovalAutoBtn = nullptr;
        ECDI::Button* orchApprovalAskBtn = nullptr;
        ECDI::Label* orchPlannerSummary = nullptr;
        ECDI::Label* orchExecutorSummary = nullptr;
        std::vector<ECDI::Button*> orchPlannerEffortBtns;
        std::vector<ECDI::Button*> orchExecutorEffortBtns;
        ECDI::Panel* orchModelList = nullptr;
        ECDI::TextBox* settingsThinkingEffort = nullptr; // 默认思考开关/强度（off / on / low / medium / high）
        ECDI::Panel* settingsProviderList = nullptr; // 提供商行容器（RebuildSettingsProviderList）
        // ★★ v4 第三步（2026-10-27）：编辑目标那一家的**模型子列表**容器。
        //   为什么需要它：v4 起「一条 provider = 1—N 个模型」，而字段区一次只能编
        //   一个模型 ⇒ 没有这张表，用户既看不出这家挂了几个模型，也无从删掉其中某个
        //   （拆层前"一个 provider 一个模型"时，删提供商就是删模型，不需要它）。
        ECDI::Panel* settingsModelList = nullptr;    // 模型行容器（RebuildSettingsModelList）
        ECDI::Label* settingsHint = nullptr;     // 状态/错误行（非敏感：不含 key）
        ECDI::Button* settingsSave = nullptr;    // 保存并连接
        // ★ P3.6：检查器「模型」卡片（提供商列表 + 切换）。
        ECDI::Panel* modelList = nullptr;        // 行容器（children 由 RebuildModelList 重建）
        // ── L3 记忆文件卡片（docs/session-persistence-decisions.md §8）──
        ECDI::Panel* inspMemoryCard = nullptr;   // 右栏：「记忆」卡片
        ECDI::Panel* memoryList = nullptr;       // 记忆文件列表容器
        // ★★ 协议 v5（2026-11-04）：右栏「代理」卡片（`ProbeAgents.cpp` 之外，
        //   这是**产品面**的卡——探针读数和它读同一份模型，但用途不同）。
        //   ★ 默认隐藏（同记忆卡）：没有委派时不占纵向空间，否则每次启动都白扔
        //     130px 给一张空卡。
        ECDI::Panel* inspAgentCard = nullptr;
        ECDI::Panel* agentList = nullptr;
        // ★★ 2026-11-06：右栏「MCP」卡片（hello.mcp）。默认隐藏，有 MCP 状态时
        //   显形；行内容由 RebuildMcpCard 从 core 快照重建。
        ECDI::Panel* inspMcpCard = nullptr;
        ECDI::Panel* mcpList = nullptr;
        ECDI::Button* inspMcpManageBtn = nullptr;
        ECDI::Panel* inspChangesCard = nullptr;
        ECDI::Panel* changesList = nullptr;
        ECDI::Button* changesReviewBtn = nullptr;
        ECDI::Button* changesRollbackBtn = nullptr;
        ECDI::Button* convDiffChip = nullptr;
        // ★★ P4 Phase H（2026-10-25）：顶栏模型 chip + 下拉浮窗。
        ECDI::Button* modelChip = nullptr;       // 顶栏：`提供商 › 模型 · N% ▾`
        ECDI::Button* thinkingChip = nullptr;    // 输入卡片左下角：思考开关/强度 chip
        ECDI::Panel* modelPopup = nullptr;       // 浮窗壳（挂 m_scroll，顶部下拉）
        ECDI::TextBox* modelSearch = nullptr;    // 浮窗顶部搜索框
        ECDI::Panel* modelPopupList = nullptr;   // 行容器（按搜索词重建）
        ECDI::Label* modelPopupFoot = nullptr;   // 底注（仅 idle 发出 · 运行中排队）
        ECDI::Panel* thinkingPopup = nullptr;    // 思考开关/强度浮窗
        ECDI::Panel* thinkingPopupList = nullptr;
        ECDI::Panel* permissionPopup = nullptr;  // v7：权限模式 4 档浮窗
        ECDI::Panel* permissionPopupList = nullptr;
        ECDI::Label* stateChip = nullptr;    // 顶栏：running / idle
        ECDI::Label* sessProgress = nullptr; // 左栏：回放进度 n/N
        ECDI::Label* convTitle = nullptr;    // 中栏会话头：标题（原型 C .conversation-head）
        ECDI::Label* convSub = nullptr;      // 中栏会话头：元信息副标
        ECDI::Button* continueBtn = nullptr; // 中栏会话头：「继续」操作按钮（只读会话专享）
        ECDI::Label* healthSeq = nullptr;    // 右栏：seq 连续性（I4）
        ECDI::Label* healthViol = nullptr;   // 右栏：违规 · 未知
        ECDI::Label* healthKind = nullptr;   // ★ 右栏：未知 kind 计数（2026-10-13，协议空白）
        ECDI::Label* evalPaints = nullptr;   // 右栏：重绘读数
        ECDI::Label* probeCmds = nullptr;    // 右栏：命令/帧 avg
        ECDI::Label* probeExec = nullptr;    // 右栏：执行 avg us
        ECDI::Label* usageInV = nullptr;     // 右栏：输入 tokens 值
        ECDI::Label* usageOutV = nullptr;    // 右栏：输出 tokens 值
        // ★★ 协议 v2 §3.1（2026-10-14）：上下文占用百分比（用户要求）。
        //   ★ 2026-10-16 更新：环形进度条**已可做**——ECDI Phase 33 提供了 `DrawArc`
        //     （`RenderingBackend.h:110`）与 `RingProgressBar`，`m_ctxRing` 即其消费点。
        //     （此前这里写「当前做不了」，那是 Phase 33 之前的真实状态，现已失效。）
        ECDI::Label* ctxPct = nullptr;       // 右栏：上下文占用 `42%` / `—`（环内不叠字，故仍需本标签）
        ECDI::Label* histChip[3] = {nullptr, nullptr, nullptr};  // 权限历史 allow/deny
        ECDI::Label* histWhat[3] = {nullptr, nullptr, nullptr};
        ECDI::Label* stState = nullptr;      // 状态栏：state
        ECDI::Label* stMsgs = nullptr;       // 状态栏：N msg
        ECDI::Label* stTokens = nullptr;     // 状态栏：tokens
        ECDI::Label* stPaint = nullptr;      // 状态栏：paints · 上次帧时
        // ★★ Step 1（2026-10-19）：侧栏会话列表的三个句柄。
        //   ★ 为什么必须进 Hud：`RefreshHud` 的入口判据是 `if (!m_hud.title) return;`
        //     ——窗口级控件句柄只有挂在这里，才在"UI 还没建完"时被正确跳过。
        //   ★ 列表内容视图被整段重建时，这三个指针**不需要**重新指向——
        //     `sessList`（ScrollView）与 `sessCount`（Label）在重建中**存活**，
        //     只有列表**内容**（ScrollContent 的子控件）被拆掉重来。
        ECDI::ScrollView* sessList = nullptr;   // 左栏：会话列表滚动容器
        ECDI::Label* sessCount = nullptr;       // 左栏：会话计数 `2 个会话`
        // ★★ Step 2（2026-10-19）：侧栏本体与顶栏 `≡` 切换钮。
        //   ★ 侧栏句柄必须在这里而不是只在 `BuildMainArea` 的局部变量里：
        //     `SetSidebarVisible` 要在任意时刻把 `SetVisible` 打到侧栏上，
        //     而那次调用可能来自顶栏按钮回调（局部变量早没了）。
        ECDI::Panel* sidebar = nullptr;         // 左栏容器（收起 = SetVisible(false)）
        SplitterBar* leftSplitter = nullptr;   // 左分割条（跟随侧栏显隐）
        ECDI::Button* sidebarToggle = nullptr;  // 顶栏 `≡`：侧栏显隐（Step 2 前是死的 Label）
        // ★★ Step 4（2026-10-19）：主题切换钮。**必须是 Button**——这是本步唯一
        //   让用户能触发"整树重建"的入口，而重建的唯一正确触发方式就是一次真实点击
        //   （走 `Button::RaiseClick` → 回调 → `RebuildUi`）。
        //   ★ 句柄进 Hud 的理由同 `sidebarToggle`：重建后要能被探针摸到并合成点击。
        ECDI::Button* themeToggle = nullptr;    // 顶栏：深色/浅色切换
        ECDI::Panel* inspector = nullptr;       // 右栏检查器容器（可切换显隐）
        ECDI::ScrollView* inspectorSv = nullptr; // 右栏检查器内部滚动区
        SplitterBar* rightSplitter = nullptr;  // 右分割条（跟随检查器显隐）
        // ★★ 2026-10-20：中栏头 `≡` = 检查器显隐钮。此前它是**无判据**的装饰回调：
        //   一旦 `parent->Arrange()` 漏掉，屏幕会把检查器留在原位而探针全绿。
        //   句柄进 Hud 才能被合成点击（同 `sidebarToggle`/`themeToggle`）。
        ECDI::Button* inspectorToggle = nullptr;
        // ★★ 2026-10-20：中栏头 `↗`（导出转录）与 `···`（菜单开关）两个钮。
        //   此前 `↗`/`···` 都是**空回调**（`mkAct` 里 `(void)tip; return;`）——
        //   点得下去但什么也不发生，是纯粹装饰。这里给它们真实接上。
        //   ★ 句柄进 Hud 的理由同 `inspectorToggle`：探针要能合成点击。
        ECDI::Button* exportToggle = nullptr;    // 中栏头 `↗`：导出转录到文件
        ECDI::Button* moreToggle = nullptr;      // 中栏头 `···`：菜单显隐
        // ★★ 2026-10-20：`···` 的菜单条。
        //   ★ 为什么是「内联下拉条」而不是浮层：ECDI **没有**菜单/弹出层控件，
        //     也**没有**「跳过布局」机制（`grep IgnoreLayout|absolute` 零命中），
        //     而 `counting` 是 `VerticalLayout` ⇒ 挂上去的子控件必被布局接管。
        //     浮层只能挂在 root 上再在每次 `Arrange` 后手动重定位，那要跟整树重建、
        //     主题切换、侧栏收起三条路径同时对齐——一个漏了就错位。
        //     内联条让布局**自己**处理位置：菜单是 `counting` 的第 2 个子控件，
        //     藏在 `head` 与 `scroll` 之间，显隐只影响自己占不占槽。
        ECDI::Panel* moreMenu = nullptr;         // 菜单条容器（显隐切换）
        // ★★ 中栏子代理动态选项卡条（默认隐藏，有子代理且 caps.agents 时显形）
        ECDI::Panel* agentTabBar = nullptr;
        ECDI::ScrollView* agentTabScroll = nullptr;
        ECDI::Panel* agentTaskBanner = nullptr;   // 子代理视图顶部的任务与状态卡（m_content 子节点）
        ECDI::Label* agentTaskTitle = nullptr;
        ECDI::Label* agentTaskBody = nullptr;
        // ★★ 2026-12-05（T2）：输入框上方停靠的待办清单条（默认隐藏，仅当模型调用 todo_write 且有有效清单时显形）
        ECDI::Panel* dockedTodoBar = nullptr;
        ECDI::Panel* dockedTodoCard = nullptr;
        ECDI::Button* dockedTodoHeader = nullptr;
        ECDI::Button* dockedTodoDismiss = nullptr;
        ECDI::ScrollView* dockedTodoScroll = nullptr;
        ECDI::Label* dockedTodoBody = nullptr;
        // ★★ 2026-11-22（方案 B）：输入框上方停靠的待确认权限条（默认隐藏，有未答 ask 且在交互态时显形）
        ECDI::Panel* dockedAskBar = nullptr;
        ECDI::Panel* dockedAskCard = nullptr;
        ECDI::Panel* dockedAskBadge = nullptr;
        ECDI::Label* dockedAskBadgeLbl = nullptr;
        ECDI::Label* dockedAskTitle = nullptr;
        ECDI::Label* dockedAskSummary = nullptr;
        ECDI::Button* dockedAskLocate = nullptr;
        ECDI::Button* dockedAskAllow = nullptr;
        ECDI::Button* dockedAskDeny = nullptr;
        ECDI::Label* workspacePath = nullptr;   // 左栏：仅显示 core 确认的路径
        ECDI::Label* workspaceStatus = nullptr;// 左栏：workspace 请求状态
        ECDI::Button* workspacePick = nullptr;  // 左栏：目录选择器
        // ★★ Step 5（2026-10-19）：侧栏「历史会话」区。
        //   ★ 这里是**磁盘上的文件**变成会话的入口：点一行 = 新建一个 replay 会话
        //     并直接跳到末尾。历史行与 `sessList` 里的会话行是两种东西：
        //     前者是"可打开的文件"，后者是"已打开的会话"，前者点完会多出一行后者。
        //   ★ `historyList` 是 ScrollView 而不是直接往 side 里塞：历史文件数无上限，
        //     而侧栏是定宽定高的列（同 `sessList` 的理由）。
        ECDI::ScrollView* historyList = nullptr;  // 左栏：历史会话列表滚动容器
        ECDI::Label* historyCount = nullptr;      // 左栏：历史计数 `3 个历史文件`
        // ★★ P4 Phase A（2026-10-25）：「↓ 跳到最新」浮层按钮。
        //   ★ 挂在 **ScrollView 的直接子节点**（不是 ScrollContent）：ScrollView.h
        //     树结构注释明写「装饰与交互子节点必须待在偏移层之外」——滚动条就是
        //     这么挂的（固定视口、不随内容滚）。ScrollView 不接管 Arrange、
        //     ApplyLayout 只定位条与内容节点 ⇒ 没有布局会动它；HitTest 逆序
        //     遍历子节点 ⇒ 后加的它在最上层、优先命中。
        //   ★ 不挂 CountingPanel：counting 是 VerticalLayout，挂上去会被布局
        //     接管成占槽兄弟（设置面板/菜单条是「槽位」不是「浮层」——见上方
        //     moreMenu 的注释，那里记了为什么不能用浮层）。ScrollView 内部
        //     恰好是「无布局、手动定位」的口子，正好承载浮层。
        ECDI::Button* jumpLatest = nullptr;   // 视口右下角浮层（显隐 = 离开贴底态）
        // ★★ P4 Phase E（2026-10-25）：tooltip 单例浮层（ECDI 无 Tooltip 原语，
        //   harness 拼——见 UiKit::TipButton）。
        // ★★ 2026-10-30（浮层迁移）：**不再是常驻控件**——每次显示时新建并经
        //   `Window::ShowOverlay` 挂 Tooltip 层，关闭即销毁 ⇒ 这两个句柄只在
        //   「显示中」有效（`OnTooltipFire` 写、`HideTooltipOverlay` 清）。
        ECDI::Panel* tooltip = nullptr;           // 浮层壳（显示期间有效）
        ECDI::Label* tooltipText = nullptr;       // 提示文本（显示期间有效）
        // ★★ P4 Phase C（2026-10-25）：空状态引导卡（挂 m_content 顶部）。
        //   ★ 空转录（rows 0 且无 pending 气泡）⇒ 显示；任何行/pending 到达即拆。
        //   ★ 修的死胡同：首启（firstRun）关掉设置面板后屏幕全空（App.cpp 原注释
        //     记录过该场景）——现在引导卡给出「打开设置」出口。
        ECDI::Panel* emptyGuide = nullptr;    // 空状态引导卡（m_content 子节点）
        // ★★ 2026-10-21：`sessSession` / `sessCore` **已删除**（原注释说"待办：下一步
        //   清理时连同注释一起删"——这就是那一步）。
        //   删的理由不是"它俩占两行"，而是：它们属于"**读了但永不写**"这一类，
        //   而这类字段会让读者以为界面某处有一行会话 id/meta，实际没有。
        //   同一个家族的 `backendChip` 也已处理，并且加了一条**机检**
        //   （`--hud-probe` 的 `hud-built` 相）：凡是 `RefreshHud` 会写、
        //   而建树时从不赋值的 `Hud` 指针，都会被列出来并判红。
    };

    void BuildUi(ECDI::Window& window);
    void BuildTopBar(ECDI::Widget& root);
    void BuildMainArea(ECDI::Widget& root);
    void BuildBottom(ECDI::Widget& root);

    // ★★ Stage 2（2026-10-25）：`BuildMainArea` 原来 980 行一个函数，按现有分节
    //   注释切成 7 个 builder。**装配顺序是契约**（见 BuildMainArea 的注释）。
    //   ★ 参数取舍：
    //     · `main` 是 BuildMainArea 的局部容器（不进 m_hud），传引用比造假成员诚实；
    //     · 中栏句柄用 `m_counting`（它本来就是这个对象），不额外传参；
    //     · `BuildSettingsSheet` 返回所有权——设置面板要"先建后挂"（建时视口还没建）。
    void BuildSidebar(ECDI::Panel& main);
    void BuildConversationHead();
    std::unique_ptr<ECDI::Widget> BuildMoreMenuPopup();
    void RepositionMoreMenuPopup();
    void CloseMoreMenuPopup();
    void BuildAgentTabBar();
    std::unique_ptr<ECDI::Widget> BuildSettingsSheet();
    void BuildTranscriptViewport(std::unique_ptr<ECDI::Widget> settingsSheet,
                                 std::unique_ptr<ECDI::Widget> previewSheet);
    void BuildDockedTodoBar();
    void LayoutDockedTodoBar();
    void RefreshDockedTodoBar();
    void BuildDockedAskBar();
    void LayoutDockedAskBar();
    void RefreshDockedAskBar();
    void BuildComposer();
    void BuildInspector(ECDI::Panel& main);
    // ★★ 2026-10-21：**HUD 覆盖自检**——`Hud` 里被 `RefreshHud` 读的指针，
    //   建树时必须全部被赋值，否则那个 `if` 永远是死分支。
    //
    //   为什么要这条：`backendChip`（只读从不写，屏幕上从来没有这个胶囊）、
    //   `sessSession` / `sessCore`（Step 1 之后不再建，但字段与 if 都留着）
    //   是同一类缺陷的**三个实例**，而且它们在**任何**既有读数里都不可见——
    //   `RefreshHud` 写得若有其事，`if (ptr)` 的条件求值成功，只是永远为假。
    //   光靠"下次注意"修三个实例没有意义，要把它变成一个**会自己变红**的判据。
    //
    //   做法：在 `RefreshHud` 的**每个** `if (m_hud.X)` 上挂一条记录（`Touch`），
    //   收尾时把所有"碰过但从未赋值"的名字报出来。赋值在 `BuildUi` 期间发生，
    //   而 `RefreshHud` 在 `BuildUi` 之后才第一次跑 ⇒ 这个顺序使判据成立。
    //   ★ 只在 `--hud-probe` 下启用记录（`m_probeState.hudAudit`），默认零开销、零行为变化。
    void HudTouch(const char* name);          // RefreshHud 里每个 if 调一次
    // 返回"被读过但建树时从未赋值"的字段名列表（空 = 覆盖完整）。
    std::vector<std::string> HudUnbuilt() const;
    bool DrainInstant();
    bool DrainTimed();
    void HandleLine(const std::string& line);
    void RouteLastMessage();
    void FlushDirtyStreamText();
    void FlushLiveUi();
    // ★★ 协议 v5（2026-11-05）：ask 的**结构化提案**（§3.6 可选 `detail`）。
    //   问句是一行摘要，审批要看的结构化数据在这里：write/edit 的 unified diff、
    //   run/task 的作用域字段。**渲染数据，不是不变量对象**——字段缺失/`tool`
    //   未知时 `has=false`，整行走 v4 的问句路径（GUI 兼容义务，PROTOCOL §3.6）。
    struct AskOption {
        std::string key;
        std::string label;
        std::string description;
    };

    struct AskDetail {
        bool has = false;
        std::string tool;                    // write_file / edit_file / run_command / task / mcp / web_fetch
        std::string url;                     // web_fetch：请求 URL
        std::string path;                    // write/edit：目标文件
        std::string diff;                    // write/edit：unified diff 文本（\n 分行）
        bool replaceAll = false;             // edit（core 只在 true 时发）
        std::string command;                 // run：完整命令（不截断）
        std::string cwd;                     // run：实际工作区根
        int timeoutSeconds = 0;              // run/task：生效超时
        std::string note;                    // run：沙盒/环境说明（core 已分好行）
        std::string task;                    // task：任务全文
        std::string name;                    // task：子代理显示名
        std::vector<std::string> tools;      // task：授权只读工具集
        // ★ mcp（2026-11-06 增补，判别值 "mcp"）：服务名与**真实工具名**（core 经
        //   hub.Lookup 还原，压缩名 `git_status` 是给模型的）；argsKv 是参数的显示
        //   友好形态——键排序、值已 JSON 文本化（core 备好行，GUI 不猜语义）。
        std::string server;                  // mcp：配置里的服务名
        std::string toolName;                // mcp：配置里的真实工具名
        std::vector<std::pair<std::string, std::string>> argsKv;  // mcp：参数键值行
    };

    // ★★ 协议 v6（2026-11-05）：后台作业的**渲染模型**（§3.13 `t:"job"`）。
    //   ★ 只收渲染要用的字段；协议字段（command/cwd/call）按原样留，不推导。
    //   ★ `tail` 是 GUI 侧尾窗（≤64KB）：协议给的是绝对偏移与累计量，屏幕只画
    //     最后一段；需要全文看会话日志/journal，不在卡片里假装"全都有"。
    struct JobView {
        std::string id;                  // j1 …
        std::string command;             // start.command
        std::string call;                // start.call（tool_call 块 id）
        std::string status = "running";  // running / exited / failed / killed / timeout
        long long bytes = 0;             // 累计产出（协议 bytes，真值）
        long long dropped = 0;           // 尾部窗口丢弃量（协议 dropped，真值）
        long long exitCode = 0;
        std::string tail;                // 渲染尾窗（本 GUI 自截，不是协议字段）
        std::string transcriptPath;      // 工作区相对路径（.ecdi/jobs/<session>/<id>.log）
        std::string cwd;
    };

    struct TimerView {
        std::string id;
        std::string call;
        std::string label;
        std::string prompt;
        int delaySeconds = 0;
        std::string fireAtIso;
        std::chrono::steady_clock::time_point fireAtSteady{};
        std::string status = "pending";  // pending / fired / canceled
        std::string reason;
    };

    // ★★ 0c（2026-10-19）：**转录时间线**——「该被看见的一行」的模型侧描述。
    //   为什么必须有它：在此之前「屏幕上有什么行」这件事**只存在于控件树里**
    //   （`rows` 里全是控件指针）。于是任何"把视图重新建一遍"的诉求都无法成立：
    //     · 块按什么次序排？——只能去遍历 `Transcript::m_blocks`，
    //       而那是 **id 字典序**（0a 实测 cot/realistic/scale 分别错 42/218/1998 处）；
    //     · 通知行（协议健康、hello/bye、截断报错）**根本不在块表里** ⇒ 重建即全丢；
    //     · `ask` 行的问句只存在于那条 json 消息里 ⇒ 重建即丢失；
    //     · 展开/已答是**用户状态**，却只挂在 `RowRec` 上 ⇒ 重建即回退。
    //   本结构逐条解决这四点：一行一条，**顺序即屏幕顺序**，状态也在条目里。
    //   ★ 与 `rows` 的**不变量**：两表**等长且同序**（`rows[i].timelineIdx == i`）。
    //     这条不变量可机检，构建期由 `AddRow` 保证，重建期由 `MaterializeRows` 保证。
    struct TimelineEntry {
        enum class Kind { Block, Notice, Ask, Fold, StepFold };
        Kind kind = Kind::Block;
        // Block ⇒ 块 id（delta/block_end 回查）；Ask ⇒ 协议 ask 的 id（answer 回执用）；
        // Notice ⇒ 空（通知没有标识——它本来就不是协议对象）。
        std::string id;
        std::string text;              // Notice ⇒ 通知文本；Ask ⇒ 问句（`question`）
        ECDI::Color color;             // Notice ⇒ 文本色（其余不用）
        bool expanded = false;         // Block(tool/reasoning) ⇒ 用户展开态
        bool answered = false;         // Ask ⇒ 已答（重建时**只回填状态，不重发 answer**）
        // ★★ Step 3（2026-10-19）：ask 的**答案内容**（"allow" / "deny"）。
        //   ★ 为什么 `answered` 不够：它只说"答过了"，不说"答的是什么"。于是任何重建
        //     （切会话 / 换主题 / 展开别的卡）都会把权限门画成"两个钮都置灰、看不出
        //     当时允许还是拒绝"——**历史会话里的授权决定会凭空变成"未知"**。
        //     这正是"打开历史会话"（下一步）的前置：不补这一位，重建出来的历史是残的。
        //   ★ 为何是本地字段、不进协议：协议里 `answer {id, choice}` 是**发出去**的
        //     回执，GUI 是它的**作者**；这里记的是作者自己的决定，属 GUI 侧状态。
        //     补协议字段会让"GUI 不产生转录块"（PROTOCOL.md:244）这条边界含糊化。
        //   ★ 空串 = 未答（与 `answered` 同义），故 `answered` 保留而不被这个字段取代：
        //     两者一起才构成合法状态（answered=true 而 answer 为空 = 模型不一致，
        //     由 `MarkAnswered` 的单一写入点保证不会出现）。
        std::string answer;
        // ★★ P4 Phase D（2026-10-25）：answer 的**时刻**（"HH:MM"，本地时）。
        //   与 answer 同族：GUI 侧决策记录，不进协议（answer 回执是一次性的，
        //   这里的时刻是「用户何时做的决定」——审计信息，作者仍是 GUI）。
        //   sidecar 经 answerTimes 键往返；旧 sidecar 无此键 ⇒ 空 ⇒ 重建不显
        //   时刻（如实呈现「来自旧状态文件」，不编造）。
        std::string answerAt;
        std::string askKind = "permission";
        std::string askPlan;
        std::vector<AskOption> askOptions;
        bool askMultiSelect = false;
        bool askAllowCustom = true;
        std::vector<std::string> answerChoices;
        std::string answerText;
        std::vector<std::string> clarifyDraftSelected;
        std::string clarifyDraftText;
        // ★★ 协议 v5（2026-11-05）：ask 的结构化提案。进模型（timeline）是
        //   重建同构的**前提**：MaterializeOne 用同一份 BuildAskRow(entry, rec)
        //   重画——detail 若只活在控件里，换主题/切会话一次提案卡就退化成裸问句。
        AskDetail askDetail;
        // ═══════════════════════════════════════════════════════════════════
        // ★★ 2026-11-06：**回合级折叠**（回合 = 一条 user 行之后、下一条 user 行之前）。
        //
        //   需求原话：「read_file / grep 这类都是打印出来的……最后回答出来后能把前面的
        //   这类都收起来，不然上下翻太费时间」。**单行**折叠早有（工具行默认收起），
        //   缺的是**把一整段过程收成一条**——`realistic` 一个回合最多 9 行。
        //
        //   ★ 状态为什么必须放在这里（而不是只活在 `RowRec`）：与 `expanded` /
        //     `answered` 同一条理由——重建只重放 `timeline`，状态只挂控件就等于
        //     "换一次主题，整个回合又摊开了"。
        //   ★ 为什么**不**把过程行从 `timeline` 里删掉：那样"折叠"会丢失内容，
        //     而重建（切会话/换主题/探针）是要把同一份模型**逐条重画**的。折叠是
        //     **可见性问题，不是存在性问题** ⇒ 条目全留着，只翻 `foldHidden`。
        //   ★★ 摘要条落位：**插入**一条 `Kind::Fold` 条目的到 `user` 行之后
        //     （`user` 行不变，"先看到这回合干了多少，再看到结论"）。
        //   ★ 为什么插入是可接受的、而"删掉过程行"不可接受：插入会移动其后条目的
        //     下标 ⇒ 必须**插入后立刻整表重建**，让 `rows[i].timelineIdx == i`
        //     重新成立（`timeline` 只在 `RetagTurns` 里改序，其余路径一律只追加）。
        //     "删掉过程行"则是丢内容：展开回来时条目已不存在，没法逐条重画。
        //   ★ 为什么折叠/展开时条目数**不变**：摘要条在两种状态下都存在（展开时
        //     它是"收起"的把手），所以切换只翻 `foldHidden`，不增删条目。
        bool foldable = false;         // 属于回合过程（折叠时会被隐藏）
        bool foldHidden = false;
        // 以下仅 `user` / `Kind::Fold` / `Kind::StepFold` 条目使用：
        bool turnCollapsed = true;     // user 条目：这个回合现在是折叠的
        std::string foldSummary;       // Fold / StepFold 条目：摘要条文案（算好的结果，不在渲染时现算）
        // ★★ 2026-12-05：次级折叠（Agent Step）
        bool stepFoldable = false;     // 属于某个可次级折叠的步骤
        bool stepFoldHidden = false;   // 当前因所在步骤折叠而隐藏
        bool stepCollapsed = true;     // 锚点条目（步内第一条真实条目）：该步骤是否折叠
        bool stepUserToggled = false;  // 锚点条目：用户手动点过，不再由 B1/B2 自动改写
        bool stepRunning = false;      // StepFold 条目：本步仍在运行（B2 下转 spinner）
    };


    // 行记录：m_rows 用 deque（push_back 不失效指针——回调捕获依赖这一点）
    // ★★ 2026-11-01（账本 `TODO-07` 第一步）：**非拥有控件指针的失效规则**
    //   下面的 `panel / label / headerBtn / body / allowBtn / denyBtn / conclusion`
    //   全是**非拥有**指针，只在「建出这一行的那一代控件树」里有效——
    //   `RebuildTranscriptView` 拆树（`rows.clear()` + `RemoveChild`）即**全部失效**。
    //   ① **不得跨重建持有** `RowRec*` 或这些控件指针。原先 `blockRows` 存的就是这种
    //      裸指针（靠「deque 的 push_back 不失效 + 与 `rows.clear()` 成对清空」保命）；
    //      2026-11-01 已改成**下标句柄** + `FindBlockRow()` 越界检查，那条隐式不变量
    //      随之作废——新代码别再引入「指向容器元素的裸指针」。
    //   ② 需要跨重建的标识一律用 `timelineIdx` / `askId` / `blockId`，**不要**用指针
    //      （`RunAnswerProbe` 记 `askTimeline` 而不是 `RowRec*`，就是这条的样板）。
    //   ③ 快照类消费点（`SnapshotRows`）已加**存活校验**：指针不在当刻活动控件树里时
    //      拼成 `<dead:字段名>` 并往 stderr 打 `[snapshot] DEAD row ref`，
    //      把一个静默悬垂读变成可读的读数差异。
    //   ★ 背景：`TODO-06` 的崩溃只在本仓部分构建上复现（布局敏感），静态排查无定论，
    //     故先立规则 + 装绊线，而不是猜一处改一处。
    struct RowRec {
        ECDI::Widget* panel = nullptr;            // 行根（Panel），非拥有
        // ★★ P4 G（2026-10-25）：Label → TextWidget*（Label 与 TextBox 的共同
        //   基类）——尖峰：--selectable-rows 下 assistant 正文行用只读 TextBox
        //   （可选区/复制），其余行仍是 Label。GetText/SetText/SetWordWrap/
        //   AutoSize/SetTextColor 全在共同基类面。
        ECDI::TextWidget* label = nullptr;        // 主文本；tool 行 = 展开体文本，非拥有
        ECDI::Button* headerBtn = nullptr;        // tool 卡片标题按钮，非拥有
        ECDI::Button* jobTranscriptBtn = nullptr; // 后台作业「转录」按钮，非拥有
        // ★★ 2026-11-04：reasoning header 的 spinner 句柄（仅思维链行非空）。
        //   ★ 与 `headerBtn` 是同一个控件的两个类型视图（SpinnerButton 派生自
        //     TipButton → Button）：`headerBtn` 继续供既有的 SetText / 点击绑定使用，
        //     本字段只给 tick 推进相位用——不去 dynamic_cast，也不让既有代码改类型。
        uikit::SpinnerButton* spinner = nullptr;
        ECDI::CollapsiblePanel* body = nullptr;   // tool 卡片展开体，非拥有
        ECDI::Panel* accentRail = nullptr;        // 思维链/工具行左侧 2px 语义竖轨，非拥有
        ECDI::Button* allowBtn = nullptr;         // ask 行按钮，非拥有
        ECDI::Button* denyBtn = nullptr;
        bool askClarify = false;
        bool askPlanCard = false;
        bool askMultiSelect = false;
        bool askAllowCustom = true;
        std::vector<ECDI::Button*> clarifyOptionBtns;
        std::vector<ECDI::Label*> clarifyOptionDescs;
        ECDI::TextBox* clarifyInput = nullptr;
        ECDI::Button* clarifySubmitBtn = nullptr;
        ECDI::Button* clarifyDismissBtn = nullptr;
        ECDI::ScrollView* planBodySv = nullptr;
        ECDI::Label* planBodyLabel = nullptr;
        std::vector<ECDI::Widget*> userImageThumbs;
        ECDI::Button* copyBtn = nullptr;          // 智能体回答末尾的轮次复制按钮，非拥有
        // ★★ P4 Phase D：已答结论行（● 已允许/已拒绝 · 时刻）。BuildAskRow 预建
        //   （隐藏），ApplyAnsweredLook 填文本/色并显示——首答与重建同一函数 ⇒ 同形。
        ECDI::Label* conclusion = nullptr;
        // ★★ Step 3：已答的**结论**（"allow" / "deny"），视图侧的回填。
        //   ★ 为何在视图侧也留一份：`SnapshotRows` 的纪律是"只读 RowRec 上已有的东西"。
        //     若两侧都回查模型，比对就恒等（同义反复）；存在这里，重建时若模型里的
        //     answer 没被搬上控件，B 侧就是空串 ⇒ 差异可见。这正是本步的判据来源。
        std::string answer;
        bool tool = false;
        bool expanded = false;
        bool wrapped = false;                     // Phase 29：气泡文本是否已开断行（防 SetWordWrap 抖动）
        int lastWrapW = 0;                        // 上次下发的 wrap 宽度（宽度不变不 SetSize——保住 C29-10 布局缓存）
        bool alignRight = false;                  // user 行右对齐
        bool ask = false;
        bool answered = false;
        // ★★ 协议 v2 §7（2026-10-14）：思维链卡。
        //   与 `tool` **分开记**而非复用：两者虽然共用 `CollapsiblePanel` 机制，
        //   但标题语义、配色、`block_end` 后的行为都不同（工具卡改标题为「名 · 摘要」，
        //   思维链卡只把箭头从 ▼ 换成 ▶）。混用一个 bool 会让分支里到处是
        //   「是工具卡还是思维链」的二次判断。
        bool reasoning = false;
        bool ended = false;                       // 该块是否已 `block_end`（标题两态用）
        // ★★ 2026-11-06：回合折叠的**视图侧**镜像。
        //   `foldHidden` = 本行被所属回合折叠掉了（`Relayout` 跳过它，不占高度）。
        //   `foldBar`    = 本行**就是**那条回合摘要条（`Kind::Fold`）。
        //   ★ 为什么不直接读 `timeline[idx].foldHidden`：`SnapshotRows` 的纪律是
        //     "只读 RowRec 上已有的东西"（见上方 answer 字段的长注释）——两侧都回查
        //     模型会让 A==B 恒等，折叠这类"该可见的行没显示"的缺陷就再也测不出来了。
        bool foldable = false;                    // 本行属于回合过程（可被折叠）
        bool foldHidden = false;
        bool stepFoldable = false;                // 本行属于次级步骤（可被步骤折叠）
        bool stepFoldHidden = false;
        bool stepFoldBar = false;                 // 本行就是次级步骤摘要条（Kind::StepFold）
        bool stepRunning = false;                 // 次级步骤摘要条是否正在运行中
        bool tabHidden = false;                   // 当前子代理选项卡过滤隐藏（与 foldHidden 正交）
        // ★ 2026-12-05（待办清单）：本行因「不是最后一条 todo_write」而隐藏。
        //   ★ 必须是**行级标志**而不是只 SetVisible(false)：`Relayout` 的
        //     autosize 分支会对未折叠行下发 `SetVisible(true)`，只藏控件的话
        //     下一次重排就把它翻出来了（list 分支同理）。
        bool todoHidden = false;
        bool foldBar = false;
        // ★★ 2026-11-08（富内容 B+，rich-content-plan §G.1）：
        //   原 `hasTable` 是二期的字段名，语义是「本行走了复合 markdown 渲染」。
        //   块级全套落地后这个**名字变成负债**：标题/列表/引用的行同样走复合渲染，
        //   但它们一个表格都没有——读 `hasTable == false` 会得出「没走复合渲染」的
        //   **错误结论**（AppStream 的升级判据就正是这么读的）。
        //   ⇒ 正名 `hasMarkdown`；`hasTable` 保留为**只读别名函数**，让 9 个既有
        //     引用点（含 --table-probe 的 2 处回读）无需同时改判据即可编译。
        //     ★ 别名不给赋值：写路径只有 `hasMarkdown` 一个，避免两份状态各自漂移。
        bool hasMarkdown = false;                 // 本行是否走了复合 markdown 渲染
        [[nodiscard]] bool hasTable() const noexcept { return hasMarkdown; }
        bool focusHighlight = false;              // 代理卡定位高亮态（Clear 时据此精确还原描边）
        bool gutterHighlight = false;             // 归属竖线当前是否已涂成强调色（避免 Relayout 重复 SetStyle）
        float baseBorderW = 0.0f;
        ECDI::Color baseBorderColor{};
        std::vector<ECDI::Widget*> segments;      // 富内容段落/表格控件列表（非拥有）
        // ★★ 2026-11-08（富内容 B+）：**段元数据**（与 `segments` 一一对应）。
        //   ★ 为什么必须有：`Relayout` 原来的段间距是写死的（段落 +10、表格 +12），
        //     而块级要的是「h1 下方 10 / h2 下方 8 / 代码块前后 12 / 列表项行间 3」。
        //     间距若不留元数据，整个版心只能一律 10px，§G 要的标题层级根本做不出来。
        //   ★ 为什么独立于 `segments`：`segments` 是**非拥有指针**，探针要按段种逐段
        //     断言。若把段种塞进控件（`SetTag` 之类）则探针必须穿过控件读，而控件
        //     dynamic_cast 已经分不清「两种都是 Label 的段种」（h3 与列表项同族）。
        struct SegMeta {
            MarkdownSegmentKind kind = MarkdownSegmentKind::Paragraph;
            int level = 0;      // Heading
            int depth = 0;      // ListItem
            bool ordered = false;
            int marker = 0;
            bool lastOfList = false;   // 列表末项（下方间距更大，收束整体）
            bool firstOfFootnote = false;
            bool lastOfFootnote = false;
            bool codeMeasured = false;
            int cachedCodeMaxLineW = 0;
            int cachedCodeTextH = 0;
            bool mathMeasured = false;
            int cachedMathW = 0;
            int cachedMathH = 0;
        };
        std::vector<SegMeta> segMeta;
        // ★★ 富内容二期第二轮（2026-11-01，T1+T2 裁决）：表格内部布局的**可重跑**元数据。
        //   列宽依赖版心宽（Relayout 期才可知）⇒ 建表期只建控件 + 量自然宽；
        //   折行 / 行高 / 列线几何全由 `LayoutTableInterior` 在 Relayout 期定稿
        //   （控件已挂窗 ⇒ `AutoSize` 在 wrap 下「宽钉死、高求解」可用）。
        struct TableRec {
            ECDI::ScrollView* sv = nullptr;
            ECDI::Panel* card = nullptr;
            ECDI::Panel* headerBar = nullptr;
            ECDI::Panel* headerLine = nullptr;
            std::vector<ECDI::Label*> headerLabels;              // [col]，非拥有（树内节点）
            std::vector<std::vector<ECDI::Label*>> cellLabels;   // [row][col]，非拥有
            std::vector<ECDI::Panel*> zebra;                     // [row]，偶数行为 nullptr
            std::vector<ECDI::Panel*> rowLines;                  // [row]，末行为 nullptr
            std::vector<ECDI::Panel*> colLines;                  // [列界]，numCols-1 条
            std::vector<MarkdownAlign> alignments;
            std::vector<int> naturalW;                           // 建表期自然列宽（含双侧 padding）
            int colPadX = 14;
            int padY = 7;
            int lineH = 16;
            int lastAvailW = 0;                                  // 宽不变不重排（同 lastWrapW 纪律）
        };
        std::vector<TableRec> tables;
        std::string blockId;                      // 点开展开时回查块（标题重算用）
        std::string askId;                        // P1.5：协议 ask 的 id（answer 回执用）
        // ★★ 协议 v5（2026-11-05）：提案卡展开体的**可重跑**元数据。
        //   与 TableRec 同一手法：控件指针是同代非拥有句柄（重建随行重建），
        //   行数/配色统计在**建行期**定死（行的内容不随宽度变），宽度相关
        //   的 SetSize 在 Relayout 期按 lastWrapW 门闸统一下发。
        struct ProposalRec {
            ECDI::ScrollView* sv = nullptr;       // 提案行横向滚动容器（长 diff 行不裁切），非拥有
            std::vector<ECDI::Label*> lines;      // 折叠体内容行（问句行之后），非拥有
            int maxCols = 0;                      // 最长提案行的显示列宽（ASCII=1，多字节=2，建行期定死）
            int diffLines = 0;                    // detail.diff 派生的行（含 @@/头/上下文）
            int plus = 0;                         // '+' 行数（建行期统计）
            int minus = 0;                        // '-' 行数
            int kvLines = 0;                      // run/task 键值行（不进 diff 判据）
        };
        ProposalRec proposal;
        int bodyH = 0;                            // 展开体高度缓存（autosize 布局用）
        // ★ A-2 曾拟在此加 `bodyHDirty`（按需重测），**已复核否决**（2026-10-13 晚）：
        //   把 `chars` 分解为 `a(一次性) + b(每帧)·frames` 后实测 ⇒ b 与文本长度**无关**
        //   （body 4000 与 40 的 b 分别为 504 / 502，比 1.00×）⇒ 折叠态**没有**逐帧
        //   重测长文本；长文本的成本是**一次性**的布局建立（C29-10 缓存按文档生效）。
        //   故 `Relayout` 保持无条件 `AutoSize()`。取证：`.scratch/probe_a2_decompose.py`。
        int lastBodyW = 0;                        // 上次下发给 body 的基准尺寸——
        int lastBodyH = 0;                        // 未变则不重发（动画期间重入会钉死动画）
        std::chrono::steady_clock::time_point bodyAnimUntil{};
        // ★★ 0c：本行对应的时间线条目下标。与 `Session::timeline` **双向**对应关系的一半
        //   （另一半是 `timeline[i]` 的顺序）。它的用处是把**视图侧**的临场状态
        //   （展开/已答）写回**模型侧**——否则重建会把用户的操作回退掉。
        //   ★ 只增不改序：条目一旦建好，下标永不变（时间线只追加）。
        size_t timelineIdx = 0;

        // ★★ 协议 v5（2026-11-04）：子代理缩进。
        //   `indent` = 本行左边界相对根行的横移（px）；`agentTag` = 归属的子代理 id。
        //   ★ 只影响**宽度与横坐标**，不碰行高：`Relayout` 的 y 累加一字不动
        //     ⇒ 复杂度仍是 O(行数)；换行缓存的指纹含宽度，故只在 indent 变化时
        //     失效一次（indent 由 block 决定，建成后就是常量）。
        int indent = 0;
        std::string agentTag;
        // ★ v5：本行在内容坐标系里的 y（`Relayout` 写入）。唯一消费者是
        //   「代理」卡的点击定位——它要跳到"某个子代理的第一行"，而行的 y
        //   只有布局过程知道。★ 存**结果**不存推算：拿行高累加去反推会在
        //   AutoSize 之后和真实值分叉（这正是本轮之前 `Relayout` 注释里
        //   「未变则不重发」那段防范的同一类错）。
        struct StreamChunk {
            ECDI::TextWidget* widget = nullptr;
            size_t startOffset = 0;
            size_t endOffset = 0;
            char sepBefore = '\0';
            bool frozen = false;
            bool dirty = true;
            bool wrapped = false;
            int lastWrapW = -1;
            int cachedW = 0;
            int cachedH = 0;
        };
        std::vector<StreamChunk> streamChunks;
        size_t syncedTextLen = 0;
        bool isAssistant = false;
        bool textSyncPending = false;
        bool layoutDirty = true;
        int lastLayoutW = -1;
        int cachedRowH = 0;
        int cachedBubbleW = 0;

        int y = 0;
        // 归属竖线（`indent > 0` 的行才有）。几何在 Relayout 里定——行高要到
        // 测量之后才知道，建行期给不出高度。
        ECDI::Panel* gutter = nullptr;
    };

    struct PendingPrompt {
        std::string clientId;
        std::string text;
        std::vector<std::string> images;
        std::string status = "sending";  // sending / failed；确认后转入规范时间线并移除
        std::string failure;
    };

    struct PendingPromptView {
        std::string clientId;
        RowRec row;                         // 只属于临时视图，不进入 Session::rows/timeline
    };

    // ★★ 0b（2026-10-18）：**逐会话**状态收进一个可整体替换的对象。
    //   为什么需要这样一层：下面这些字段此前和窗口/控件指针平铺在同一个类里，等于
    //   断言「一个应用 = 一个会话」。于是"新建会话"**无处落脚**——新会话的转录、
    //   用量、行表该存到哪？没有容器，连暂存的地方都不存在。
    //   ★ 本步是**纯搬运**：仍只有一个会话，回放读数必须逐位不变才算过（0a 立的规矩）。
    //     真正的切换逻辑在 0c，UI 重建在 0d。
    //   ★ 判据不是"字段搬了家"，而是"同一时刻只有一份东西能叫**当前**会话"。
    //   ★ 不变量（0c 依赖；**2026-11-01 改写**）：`blockRows` 存的是 **`rows` 的下标**，
    //     不再是裸指针。`rows` 用 deque 且全仓只 `push_back` / `clear`（无 erase/pop）
    //     ⇒ 下标在「两次重建之间」稳定；重建时 `blockRows` 与 `rows` **成对清空**。
    //     取行一律走 `FindBlockRow()`（越界即返回 nullptr），别再直接 find 后解引用。
    //   ★ 仍然成立的那半条：Session 一旦建立就**不得被搬动/拷贝**（0c 用 unique_ptr
    //     持有正是为了这条）；下标化消掉的是「指向元素的指针跨操作存活」，不是这条。

    // ═══════════════════════════════════════════════════════════════════════
    // ★★ 2026-10-20：**工作区是实体，不是会话上的一根字符串**。
    //
    //   改动前的模型：`Session::workspacePath` 一个字符串，每次成功 ack 就地覆盖。
    //   它能回答「**现在**在哪个目录」，但回答不了「这个会话**属于**哪个工作区」——
    //   因为覆盖之后，它过去待过哪儿一点痕迹都没留下。而「按工作区分会话」这个
    //   需求恰恰问的是归属，不是当前值。
    //
    //   ⇒ 工作是独立一等公民：有稳定 ID、有创建序、有自己的一条路径。
    //     会话只持有 `workspaceId` 这个**外键**。三条随之而来的性质：
    //     ① 归属与「当前路径」解耦：会话在 A 里，A 之后改了路径，归属不变；
    //     ② 会话显式切换工作区 = 改外键（真的搬家），而不是悄悄改写 A 自己；
    //     ③ 两个会话若在同一个目录，**共享**同一个工作区实体（按路径去重），
    //        而不是各自持有一份同值的字符串副本。
    //
    //   ★ 排序口径（用户 2026-10-20 裁决）：**创建序固定**，后建的显示在上。
    //     不因切换会话/新建会话而重排。故 `m_workspaces` 只追加（按创建序存），
    //     显示顺序在渲染时取逆序——**索引即创建序**，这是判据能比对的前提。
    struct Workspace {
        std::string id;           // 稳定 ID：`w1` / `w2` …（不是下标，删不掉、不随重排变）
        std::string path;         // core 回显并确认过的实际路径（未确认时为空）
        std::string requestedPath;// 最近一次请求的路径（含未确认/失败的那次，诊断用）
        bool unavailable = false; // ★★ 2026-10-28：路径不存在或不可访问（侧栏标「不可用」，不删记录）
        bool collapsed = false;   // 侧栏该工作区分组是否收起旗下会话列表
    };

    struct MemoryFileItem {
        std::string name;
        std::string relPath;      // 相对工作区路径（用于点击打开预览）
        std::string source;       // "repo" 或 "workspace"
        std::string kind;         // "repo" | "index" | "legacy" | "topic"
        std::string type;         // preference | decision | pitfall | project_fact
        std::string summary;
        bool readonly = false;
        bool stale = false;
        long long bytes = 0;
        int tokens = 0;
        bool skipped = false;
        std::string skipReason;
    };

    // ── ★★ 2026-11-06：MCP 启动期状态（hello.mcp，产品面可见性）──
    //   core 是唯一权威：GUI 不扫 mcp.json、不猜服务名。字段与协议 §3.1 一一对应；
    //   `has` 为 false ⇒ 本次会话没有 MCP 状态（不显示副标/卡片，不是"0 个服务"）。
    struct McpServiceItem {
        std::string name;
        int tools = 0;
        std::string transport;   // stdio / http / sse（core 未给则空）
    };
    struct McpFailureItem {
        std::string name;
        std::string error;
    };
    struct McpStatus {
        bool has = false;
        std::string source;       // explicit / workspace / global
        std::string config;       // 实际读取的配置路径
        std::vector<McpServiceItem> services;
        std::vector<McpFailureItem> failed;
        int disabled = 0;
        std::string problem;      // 配置层错误（解析失败 / 显式路径不存在）
    };

    struct Session {
        // ── 消息源 / 反向通道 ──
        std::unique_ptr<MessageSource> source;    // 多态持有（Next/Send/IsLive）
        ReplaySource* replay = nullptr;            // 非拥有；仅回放模式下非空（进度 n/N 用）
        ChildSource* child = nullptr;              // 非拥有；仅 --core 模式下非空
        std::unique_ptr<ProtocolWriter> writer;    // 反向通道（仅 live 模式构造）
        size_t liveLines = 0;                      // live 模式：已消费行数（无"总量"概念）
        Transcript transcript;

        // ── 转录行表（行的视图状态也在这里：折叠/已答属于会话，不属于窗口）──
        // ★★ 0c：`timeline` 是**模型侧**（该看见什么），`rows` 是**视图侧**（控件指针）。
        //   两表等长同序，`rows[i].timelineIdx == i`。重建 = 清 `rows` 清控件树，
        //   按 `timeline` 逐条重放构造函数再回填状态。
        std::vector<TimelineEntry> timeline;
        std::deque<RowRec> rows;
        std::map<std::string, size_t> blockRows;  // block id → rows 下标（delta 流式追加用）
        std::vector<size_t> dirtyTextRows;        // Live/delta pending text sync row indices
        uint64_t rowGeneration = 0;               // 每次清空/重建 rows 递增，防回调持有陈旧下标

        // ★★ 协议 v6（2026-11-05）：后台作业。三张表各司其职：
        //   jobsByCall：run_command 的 tool_call 块 id → 作业视图（卡片挂在这张工具卡上）；
        //   jobCalls  ：job id → call 块 id（output/end 只有 job id，反查才找得到行）；
        //   ★ 为什么放 Session 而不是 RowRec：重建走 MaterializeRows，视图状态必须
        //     能从模型重放——只活在控件里，换主题/切会话一次就丢（0c 的老教训）。
        std::map<std::string, JobView> jobsByCall;
        std::map<std::string, std::string> jobCalls;
        std::vector<std::string> jobOrder;
        bool hasTimersCap = false;
        std::map<std::string, TimerView> timersById;
        std::vector<std::string> timerOrder;

        // ── hello / 协议协商 ──
        std::string coreState;
        // ★★ 2026-10-28：会话全局稳定 ID（GUI 分配 s-<utc>-<4hex>；回放为 hello 值）；
        //   core 的 hello.session 降级为 coreInstanceId（运行实例 ID）。
        std::string sessionId;
        std::string coreInstanceId;
        std::string coreVer;
        std::string capsStr;
        int protocolVer = 0;
        // ★ 协议 §9：core 声明的版本高于本 GUI 上限 ⇒ 已拒绝连接（2026-10-14）。
        //   用途：摘要里如实记下"这次运行是被拒的"，避免读到一个空摘要却以为跑成功了。
        bool protocolIncompatible = false;

        // ── v3 workspace / optimistic prompt state (transient prompts never enter timeline) ──
        bool workspaceCap = false;
        bool workspaceSyncStarted = false;
        bool workspaceSyncComplete = false;
        bool disconnected = false;
        bool autoPromptSent = false;
        size_t nextClientId = 1;
        size_t nextWorkspaceRequestId = 1;
        std::string workspacePath;          // 最后一次成功 ack 的 core 实际路径
        // ★★ 2026-10-20：归属外键。空 = 这个会话不属于任何工作区
        //   （replay / replay-history / new 三类没有 core，也就永远不会有工作区）。
        //   ★ 为什么与 `workspacePath` 并存：后者是「当前已确认的路径」（会被覆盖），
        //     前者是「属于哪一个实体」。两者在 live 会话上通常一致，但语义不同：
        //     `workspaceId` 为空而 `workspacePath` 非空是不可能的（路径只能由某个
        //     工作区确认得来），反之 `workspaceId` 非空而 `workspacePath` 为空则是
        //     “工作区存在但尚未确认”。
        std::string workspaceId;
        // ★ 继承口径（用户 2026-10-20 裁决）：新建 live 会话**继承活动会话的工作区**，
        //   而不是从 GUI 进程 cwd 重新开始。理由是 cwd 是进程属性、不是用户的意图；
        //   用户在 A 里选了 D:/Project 之后点「＋新建」，他的心智模型是“在同一处再开一个”，
        //   而不是“回到我刚启动图形界面的那个目录”。
        //   ⇒ 这两个字段只在“拿到 hello、还没发 workspace 请求”之间被读一次：
        //     `workspaceInheritedPath` = 要继承的路径（空 = 不继承，回落到 cwd）。
        std::string workspaceInheritedPath;
        // ★★ 2026-10-20：临时会话标志（用户裁决 m09443）。
        //   从工作区标题行的「＋」按钮拉起的会话是**临时**的：它还没有执行过任何
        //   任务（没发过 prompt）。一旦用户切走（`SwitchToSession` 到另一个会话），
        //   临时会话就被删除——因为它的存在理由（"在这个工作区开一个空会话"）
        //   已经被放弃。一旦发了 prompt（`PostPrompt` 成功），它转为正式会话。
        //   ★ 为什么不用「有没有消息」判断：`PostPrompt` 是唯一的"开始对话"入口，
        //     用它当转正条件最精确；而"有没有消息"会被 notice 行污染（新建会话时
        //     可能先收到 hello 通知）。
        bool temporary = false;
        // ★★ 2026-10-20：归档标志（m00001 第 6 步残留）。
        //   归档 = 「不活动但可打开且不占资源」。会话仍留在 m_sessions 里（模型完整），
        //   只是从侧栏主列表隐藏，移到「归档」区。点「↩」恢复 = 取消归档 + 切到它。
        //   ★ 为什么不用独立列表：m_sessions 的下标是会话身份的一部分（探针按
        //     下标断言），搬出去会让所有下标漂移；留在原位只改一个 bool 最安全。
        bool archived = false;
        std::string workspaceStatus = "等待 core 确认";
        std::string pendingWorkspaceId;
        bool pendingWorkspaceInitialSync = false;
        std::vector<PendingPrompt> pendingPrompts;

        // ── usage / 上下文容量 ──
        int usageTurn = -1;                        // usage 捕获（HUD 右栏/状态栏）
        long long usageIn = -1;
        long long usageOut = -1;
        // ★★ 协议 v2 §3.1（2026-10-14）：上下文窗口容量 = 「上下文占用百分比」的**分母**。
        //   ★ 来源**只有** `hello.context` 一处；缺字段 ⇒ 保持 0 ⇒ 百分比显示 `—`。
        //   ★ **不得**猜测容量、也**不得**按 0 当分母（分母未知 ⇒ 百分比无定义）。
        //   ★ 这正是本轮之前那两根用量条的问题：分母取 `max(input, output)`，
        //     即**拿输入跟输出比**——两个不同量纲的东西相除，读数无意义。
        long long contextLimit = 0;
        // ★ P3.6（协议 v4）：提供商/模型热切换。
        std::string providerId;          // 当前提供商（spawn 的 --provider-id；model ack 更新）
        // ★★ P4 H：当前模型名（hello 不带——live 会话创建时从 config 预填，model
        //   ack 更新；回放会话为 "?"，chip 如实显示）。
        std::string modelName;
        bool hasModelCap = false;        // hello.caps 声明了 "model"
        // ★★ v5（2026-11-04）：hello.caps 声明了 "agents"。
        //   为什么要它：协议 §3.1 明写「未声明 ⇒ GUI **不得**显示代理卡」。
        //   只靠"没声明就不会有 agent 消息"是**巧合**而不是契约——不合规的 core
        //   完全可以发 agent 消息却不声明能力，那时把卡显示出来就是 GUI 违约。
        bool hasAgentsCap = false;
        // ── v7（2026-12-05，协议 §3.15）：权限模式 ──
        //   ★ cap 门控：`hello.caps` 没声明 "permission" ⇒ 不显示档位控件、不发 `mode`。
        //   ★ `permissionMode` **只信 core 的 `mode` 确认**（成功=已采用，失败=当前仍在生效）：
        //     乐观更新会让界面在失败后显示一个 core 并没采用的档，
        //     而「显示自动、实际还在问」只是多点一次；反过来（显示需确认、实际自动写）
        //     才是真正危险的方向——所以宁可滞后，不猜。
        bool hasPermissionCap = false;
        std::string permissionMode = "ask";
        std::string pendingModeId;    // 已发出未确认的切换请求 id（I15 在途）
        std::string queuedMode;       // running/waiting 时排队；state 回 idle 后发出

        struct CheckpointFileDiff {
            std::string path;
            std::string status; // "modified" | "created"
            std::string diff;
            int added = 0;
            int removed = 0;
            bool binary = false;
        };
        struct CheckpointSkippedFile {
            std::string path;
            std::string reason;
        };
        struct TurnCheckpoint {
            int turn = 0;
            std::string label;
            bool reverted = false;
            std::vector<CheckpointFileDiff> files;
            std::vector<CheckpointSkippedFile> skipped;
        };
        bool hasCheckpointsCap = false;
        std::vector<TurnCheckpoint> checkpoints;
        std::string pendingRollbackId;
        int pendingRollbackTurn = 0;

        // ── 双模型编排器（协议 v7 §3.17）──
        bool hasOrchestratorCap = false;
        bool orchestratorEnabled = false;
        std::string orchestratorPhase;     // "plan" | "execute"
        std::string orchestratorApproval;  // "auto" | "ask"
        std::string orchPlannerProvider;
        std::string orchPlannerModel;
        std::string orchExecutorProvider;
        std::string orchExecutorModel;
        std::string orchPlannerThinkingStyle;
        std::string orchPlannerThinkingEffort;
        std::string orchExecutorThinkingStyle;
        std::string orchExecutorThinkingEffort;
        bool hasActiveThinkingFromCore = false;
        std::string activeThinkingStyle;
        std::string activeThinkingEffort;
        int orchHandoffCount = 0;
        std::string liveStepFold = "b1";   // 次级折叠模式：b1（当前步展开）/ b2（连当前步也收起）
        bool todoBarExpanded = false;      // T2：浮动待办条是否展开完整清单
        bool todoBarDismissed = false;     // T2：用户手动收起/关闭当前清单，新清单到达时复位
        std::string todoBarLastCallId;     // T2：最近一次已生效的 todo_write id
        int ctxCapacity = 0;             // 当下分母：hello.context ⇒ usage.context ⇒ model ack 逐级覆盖
        std::string pendingModelId;      // 已发出未确认的切换请求 id（I11 在途）
        // ★ 2026-12：排队槽改 **FIFO 队列**（原先是 6 个标量 = 单槽）。
        //   为什么要队列：编排器下一次保存可能同时影响 planner 与 executor 两个
        //   角色（两份独立配置），单槽只能记住最后一个，前一个请求会丢。
        //   ★ 每一项都要带**目标模型名**（v4 拆层）：只存 provider 的话，同一家下
        //     连点两个模型，后一次会覆盖前一次的 provider 而丢掉模型名。
        struct QueuedModelSwitch {
            std::string provider, model;
            std::string role;                  // "" / "planner" / "executor"
            bool hasThinkingOverride = false;  // true ⇒ 用下面两个字段覆盖模型默认
            std::string thinkingStyle;
            std::string thinkingEffort;
        };
        std::deque<QueuedModelSwitch> queuedModelSwitches;  // running/waiting 时排队；idle + 无在途时发

        // ── 权限询问历史（右栏三行）──
        std::deque<std::pair<std::string, std::string>> askHist;   // {choice, question}

        // ── 拉取节拍（各会话各自走到哪一步，互相独立）──
        bool waitForAnswer = false;                // timed 模式：ask 未答，暂停拉取
        bool instantDone = false;
        bool replaySettled = false;                // 夹具拉取完毕（停止制造重绘）
        std::string pendingTruncated;              // ReplaySource 的 EOF 截断提示（延后展示）
        bool liveEof = false;                      // live 模式：源已 EOF（停止空转刷 HUD）

        // ── ★★ 0d：会话身份与各自的 timed 节奏 ──
        //   为什么 `timedAnchor` 必须**逐会话**：它是"这个会话从什么时候开始按 ts 播"的
        //   锚点。若留在窗口级，新建/切回的会话会拿**别人的**锚点算 elapsedMs ⇒
        //   一上来就把整条夹具判成"早已到期"并瞬间抽干（读数全错，而且错得很安静）。
        std::string label;                         // 会话显示名（侧栏 / 会话头）
        // ★★ Step 5（2026-10-19）：**这个会话是从哪来的**。
        //   ★ 为什么必须记：在此之前"来源"是**隐式**的——`m_options.corePath` 空不空
        //     就决定了整个进程是 live 还是 replay，而所有会话共享同一份 options。
        //     一旦"打开历史会话"出现，同一个进程里可以同时有
        //     live / 启动时的 replay / 从磁盘点开的历史 replay 三种会话，
        //     而它们的 `source` 长得一样（都是 Source 指针）⇒ 无法区分。
        //   ★ `originKind` 取值：`"live"` / `"replay"`（启动时 `--replay`）/
        //     `"replay-history"`（Step 5 点开的历史）/ `"journal"`（L2 持久化：
        //     启动恢复 + 侧栏点开的 journal 会话）/ `"new"`（回放模式下新建的空会话）。
        //     空串 = 未分类（理论上不该出现；探针会把它当失败报出来）。
        //   ★ `originPath` 是**磁盘路径**：replay 类指向夹具/历史文件，journal 指向
        //     journal 文件，**转正后的 live 也指向 journal 文件**（PromoteSessionJournal
        //     赋值，2026-11-07）——它是 sidecar 状态文件的定位依据（见 `UiStatePath()`）。
        //     未转正的 live 仍是建会话时赋的 corePath 伪路径（AppSession.cpp），仅
        //     导出头的「# 来源」文本会带它；此时 sidecar 门槛（CanSaveUiState）关闭。
        //   ★ 为什么不用 `replay != nullptr` 判来源：空的新建会话
        //     `replay == nullptr` 且 `source == nullptr`，但历史会话两者都非空——
        //     这确实分得开，可分不出"启动时 --replay"与"点开的历史"，
        //     而这两者的 sidecar 行为不同（前者是用户显式指定的夹具，后者才需要读状态）。
        std::string originKind;
        std::filesystem::path originPath;
        std::chrono::steady_clock::time_point timedAnchor;
        // ★ 暂停补偿：会话被切走时记下时刻，切回来把锚点整体后移同一段墙上时间。
        //   没有这一步，"切走 30 秒再切回"会让 timed 会话凭空快进 30 秒。
        bool timedPaused = false;
        std::chrono::steady_clock::time_point timedPausedAt;

        // ── ★★ 2026-10-28：L1 会话持久化 ──
        SessionMeta meta;                                   // 内存中的元数据副本
        std::unique_ptr<SessionStore::JournalWriter> journal; // live 模式追加写流（转正后激活）
        bool journalPromoted = false;                       // 是否已转正开写
        std::vector<std::string> prePromotionLines;         // 转正前暂存的 live 行（hello、state 等）
        std::string firstPromptText;                        // 首条 prompt 文本（用于派生会话名与转正）

        // ── ★★ 2026-10-28：L3 记忆文件（从 hello.memories 提取）──
        std::vector<MemoryFileItem> memories;

        // ── ★★ 2026-11-06：MCP 启动期状态（从 hello.mcp 提取）──
        //   ★ 和 memories 同一纪律：信息**只来自 core**，GUI 不扫配置推断；
        //     没有 `mcp` 字段 ⇒ has=false ⇒ 副标/卡片都不出现（不发 0 服务）。
        McpStatus mcp;
        bool queuedMcpReload = false;

        // ── 子代理视图切换（空串 = 主对话；非空 = 对应子代理 id）──
        std::string activeAgentTab;
        std::set<std::string> closedAgentTabs;
        int rootScrollY = 0;
    };

    // ── L1 会话持久化辅助 ──
    void HandleLiveJournalLine(Session& session, const std::string& line, bool flush = true);
    void PromoteSessionJournal(Session& session, const std::string& promptText);
    void SyncSessionMeta(Session& session);

    // timelineIdx = 本行对应的时间线条目下标（**由调用方显式给出**——
    //   重建时若有条目建不出行，两者会错位，而下标错位会把 A 的展开态写到 B 上）
    void AddRow(std::unique_ptr<ECDI::Widget> row, const RowRec& rec,
                const std::string& blockId, size_t timelineIdx);
    // ★★ 2026-11-01（TODO-07 第二步）：按 block id 取行——`blockRows` 存**下标**，
    //   这里做越界检查。行表被重建过（句柄失效）时返回 nullptr，调用方必须判空。
    RowRec* FindBlockRow(const std::string& blockId);
    void CreateBlockRow(const Block& block);
    void CreateAskRow(const json::Value& msg);
    void MarkAnswered(RowRec& rec, const std::string& choice);
    void AddNoticeRow(const std::string& text, const ECDI::Color& color);
    std::string PostPrompt(const std::string& text, bool allowBusyForProbe = false,
                           const std::vector<std::string>& images = {});
    bool RequestWorkspace(const std::string& path, bool initialSync = false);
    void ChooseWorkspaceFolder();
    void MaybeStartWorkspaceSync();

    // ── ★★ 2026-10-20：临时会话（用户裁决 m09443）──────────────────────
    // 从工作区标题行的「＋」按钮拉起的会话是临时的：还没执行过任何任务。
    // 一旦切走就被删除；一旦发了 prompt 就转为正式。
    //   ★ `workspaceId` 参数：新会话直接归属该工作区（外键在创建时就设好，
    //     不等 ack——因为路径已经确认过了，工作区实体已经存在）。
    void NewTemporarySession(const std::string& workspaceId);
    // 切换会话时调用：如果当前活动会话是临时的且没发过 prompt，删除它。
    //   ★ 必须在 `SwitchToSession` 改 `m_activeIndex` **之前**调用（否则
    //     “当前活动会话”已经变成新会话了）。
    void MaybeDeleteTemporarySession();

    // ── ★★ 2026-10-20：工作区注册表（模型侧）────────────────────────────
    // `WorkspaceById()`：空 id 或查不到 ⇒ nullptr。
    //   ★ 查不到不抛也不修：调用方必须能区分“不属于任何工作区”与“属于一个
    //     已经不存在的 id”这两种情况；后者目前不可能（不提供删工作区），
    //     但一旦把 nullptr 当成“就在第一个工作区”，缺陷会安静地变成“归错桶”。
    Workspace* WorkspaceById(const std::string& id);
    const Workspace* WorkspaceById(const std::string& id) const;
    // `WorkspaceByPath()`：按路径查（用于去重）。匹配是**字符串完全相等**，
    //   因为入参已经是 core 回显的规范化路径（§3.9：绝对、`/` 分隔、无尾随 `/`）。
    //   不做 `equivalent()` 判等：那会把 `D:/a` 与 `d:/A` 当成同一处，而 core
    //   说的路径是它自己的规范化结果——GUI 没有资格替它改写大小写。
    Workspace* WorkspaceByPath(const std::string& path);
    // `AcquireWorkspace()`：按路径拿一个工作区，没有就**新建**（追加到表尾
    //   ⇒ 创建序即下标序）。返回非拥有指针，永不为空（path 为空时返回 nullptr）。
    //   ★ 这是唯一的创建入口：只有“core 真的确认了某条路径”时才调用它。
    Workspace* AcquireWorkspace(const std::string& path);
    // 把会话挂到指定工作区（外键赋值；不改路径、不发协议）。
    void AssignSessionWorkspace(Session& session, Workspace* workspace);
    // 切换工作区分组在侧栏中的展开/收起状态。
    void ToggleWorkspaceCollapsed(const std::string& workspaceId);
    // 从侧栏与已知工作区配置中移除指定工作区及其内存会话（保留磁盘 .ecdi 目录）。
    bool RemoveWorkspace(const std::string& workspaceId);
    // 新会话应当继承的路径（活动会话所属工作区的**已确认**路径；无可继承 ⇒ 空）。
    //   ★ 只读活动会话的 `workspaceId`，不读 `workspacePath`：后者可能属于
    //     一个尚未确认的请求（“等待 core 确认…”），继承一个未确认路径等于
    //     把不确定性复制给新会话。
    std::string InheritedWorkspacePath() const;
    void MaybeSendAutoPrompt();
    bool HasUnconfirmedPrompt() const;
    void FailPrompt(const std::string& clientId, const std::string& reason);
    void FailPendingOperations(const std::string& reason);
    void MaterializePendingPrompts();
    // ★★ Step 3：把"已答"连同**答的是什么**一起画出来。
    //   ★ 为什么必须抽成函数：首答（`MarkAnswered`）与重建（`MaterializeOne`）必须
    //     走**同一条**视觉路径。若重建分支只写 `SetEnabled(false)`，同一条目在
    //     "刚答完"与"重建后"就长得不一样，而 A==B 只比文字与 expand/answered 位，
    //     看不见配色差异 ⇒ 又是一次"比对全等但屏幕不一样"（同 0c 的 buildTitle）。
    //   ★ 做法：**选中的那个钮保持常态色，另一个灰化**（ECDI 不做 disabled 绘制，
    //     灰化是调用方责任 —— 先例 `PromptBar::ApplySendStyle`）。于是"当时允许还是
    //     拒绝"变成**像素**，不用新增控件、不动布局，且能被探针经 `GetTextColor()`
    //     读回（ECDI 无 style getter，文字色是唯一可读回的标记 —— 同侧栏选中态）。
    //   ★ 幂等：重建期对已答条目再跑一次无副作用。
    //   ★★ P4 Phase D（2026-10-25）：两钮**隐藏** + 行内结论标记（● 已允许/已拒绝
    //   + 时刻，绿/红）——替代原「选中者留色、另一个灰化」。理由：权限决定是
    //   审计事实，置灰两钮的形态既说不出结论也占着两个死按钮的位置。
    //   `when`（"HH:MM"）空 = 来自旧 sidecar 的重建——如实不带时刻段。
    void ApplyAnsweredLook(RowRec& rec, const std::string& choice,
                           const std::string& when);

    // ── ★★ 0d：多会话生命周期 ──────────────────────────────────────────
    // `CreateSessionFromOptions()`：按当前 CLI 建一个会话并 push 进 `m_sessions`，
    //   **返回**它（live 子进程启动失败 ⇒ 返回 nullptr 且不 push）。
    //   ★ 只"创建"不"激活"——激活（含视图重建）由调用方经 `SwitchToSession` 做。
    //     若创建时就改 `m_sess`，`SwitchToSession` 会因"已在该会话"早退而不重建视图。
    //   ★★ 2026-11-02：`workspacePath` 非空 ⇒ 子 core 用 `--workspace "<path>"` 起，
    //     **出生就在那个目录里**（与 `ResumeSession` 同一条手法）。空 = 沿用历史
    //     行为（子进程继承 GUI 进程 cwd）。为什么这个参数必须由调用方给：只有
    //     「工作区分组标题行的＋」知道用户点的是哪个工作区；首会话 / `NewSession()`
    //     走的是协议侧的 workspace 继承，不该在命令行上抢答。
    Session* CreateSessionFromOptions(const std::string& workspacePath = std::string());
    // `NewSession()`：`＋ 新建会话` 的真实行为。live 模式拉起新 core（真新会话）；
    //   回放模式建一个空会话并如实提示（没有 core 会说话，不伪造转录）。
    void NewSession();
    // ★★ L2 持久化：从只读历史会话开启新 live 对话（继承工作区与模型）
    void ContinueCurrentSession();
    bool ResumeSession(Session& s);
    // `SwitchToSession(i)`：切换活动会话——拆当前视图、指向新会话、按新会话模型重建。
    //   ★ 复用 0c 的 `RebuildTranscriptView`：这正是 0c 存在的全部理由。
    void SwitchToSession(size_t index);
    // 切换/新建前，把**当前**活动会话的 timed 锚点冻结（记下暂停时刻）。
    void PauseActiveTimedClock();
    // 切到某会话后，把它的 timed 锚点按"被冻结了多久"整体后移（补偿暂停）。
    void ResumeSessionTimedClock(Session& s);

    // ── ★★ 0c：模型 → 视图（重建路径）────────────────────────────────
    // 为什么要「重建」而不是就地改：`Theme.h:19-20` 写明令牌是**引用别名**，UI 一旦建好
    // 就把当时的颜色值拷进了各自的 PanelStyle/ButtonStyle ⇒ 事后 SwitchTheme 不会重绘。
    // 故换主题/换会话的唯一可靠手段是**拆掉重来**。而拆掉重来的前提正是本组函数：
    // 模型足够把视图原样再生出来（0c 的探针就是拿它自证的）。
    //
    // `MaterializeRows()`：按 `timeline` 逐条重放行构造，并把条目上的状态回填到控件
    //   （展开态 ⇒ `CollapsiblePanel::SetExpanded`；已答 ⇒ 静默置灰**不重发 answer**）。
    //   ★ 不复用 `RouteLastMessage`——那是**增量**路由（依赖"刚才那一行消息"），
    //     重建是**全量**重放，两者不能混（混用就会重复 AddNoticeRow 之类）。
    void MaterializeRows();
    // `RebuildTranscriptView()`：拆掉 `m_content` 的全部子控件并按模型重建（Level 1）。
    //   ★ 只碰转录区，**不碰**窗口/侧栏/检查器 ⇒ `CountingPanel` 与 HUD 指针全部存活，
    //     评估读数不中断（Level 2 的整树重建才需要续接计数器，留给 0e）。
    //   ★ `orderOverride` **只供负对照**：给一组块 id 就按那组次序重建（探针用字典序
    //     喂进来，看它能不能被抓出来）。非空时**只建块行**、不建通知/问句行——
    //     那正是"只照块表重建"这个错误实现会有的样子，损失必须被看见。
    void RebuildTranscriptView(const std::vector<std::string>* orderOverride = nullptr,
                               bool syncViewState = true);
    // `SyncRowViewState()`：把视图侧的临场状态写回模型（重建前必须调用）。
    //   ★ 方向是 视图→模型（用户点了展开，模型要记下）；`MaterializeRows` 是模型→视图。
    void SyncRowViewState();
    // 把一条时间线条目落成行（三种 Kind 的分派点；重建期专用）。
    //   ★ 构建期各走 `CreateBlockRow`/`CreateAskRow`/`AddNoticeRow`（它们带**副作用**：
    //     登记条目、自动应答）。重建期走本函数，**纯渲染、零副作用**——
    //     否则重建一次就等于把用户做过的决策重放一次。
    void MaterializeOne(size_t idx, const TimelineEntry& entry);
    // ── ★★ 2026-11-06 回合级折叠 ─────────────────────────────────────────
    // 把 `timeline` 重切成"回合"并算出每条过程行的 `foldable`/`foldHidden`，以及
    // 摘要条（`Kind::Fold`）的位置。**唯一**写 `Kind::Fold` 条目的地方。
    //   ★ 幂等、可从 `timeline` 完全重算 ⇒ 重建前后不会漂移（这是它敢写进模型的前提）。
    //   ★ 只在 `state → idle` / 展开切换 / 回放收尾这几个时刻调用；**不**逐帧跑。
    //   ★ 返回 `true` = 有可见变化（有条目改了 Kind 或 foldHidden），调用方据此
    //     决定要不要付一次整表重建。`state:idle` 每回合都会到，重建不免费，
    //     所以"没变化"必须能被区分出来（而不是由调用方再算一遍）。
    bool RetagTurns();
    // 把摘要条插到对应 `user` 行之后（`RetagTurns` 的唯一改序点）。
    //   ★ 单列的理由：`timeline` 的下标是 `rows[i].timelineIdx` 的另一半，
    //     "按下标改序"只能有一处实现。
    bool ApplyTurnInserts(const std::vector<TimelineEntry>& inserts);
    // `timeline[i]` 是不是一个回合的开头（user 行）。
    bool IsUserEntry(const TimelineEntry& entry) const;
    // 把 `timeline[*].foldHidden` 落到 `rows[*].foldHidden` + 控件可见性上。
    //   ★ 单个同步点，两个调用者：`RebuildTranscriptView`（重建后）与 `ToggleTurn`
    //     （点击后）。**不**放进 `Relayout`——那会让布局函数写模型，而 `Relayout`
    //     也被 resize/换主题等"没有新模型"的路径调用。
    void ApplyFoldVisibility();
    // 一个回合的摘要文案（"› 已完成 · 12 步 · 3.4s"）。**纯函数**，可单测。
    std::string TurnSummary(size_t begin, size_t end) const;
    // 折叠/展开展开一个回合（点击摘要条与探针共用的**唯一**入口）。
    void ToggleTurn(size_t foldIdx);
    // 摘要条的控件构造（`Kind::Fold` 的渲染）。
    std::unique_ptr<ECDI::Widget> BuildFoldRow(const TimelineEntry& entry, RowRec& rec);
    // ★★ 2026-12-05：次级折叠（Agent Step）——按「思考/中间回复 + 工具调用波次」切分
    std::string StepSummary(const std::vector<size_t>& members, int stepNo, bool running) const;
    void ToggleStep(size_t stepFoldIdx);
    std::unique_ptr<ECDI::Widget> BuildStepFoldRow(const TimelineEntry& entry, RowRec& rec);
    void FlushPendingFolding();
    // 可折叠行的点击回调绑定（构建期与重建期共用；含「写回条目」这一步）。
    //   ★★ 2026-10-27：形参从 `(const Block&, RowRec&)` 收成 `(RowRec&)`——
    //     `Block` 那一版只被 `(void)` 掉，而权限门行没有 Block（来自
    //     `TimelineEntry::Kind::Ask`），带着它就没法让 ask 行走同一条绑定路径。
    void ClearSessionView(Session& s);
    void InvalidateViewHandles();
    RowRec* FindRowByGeneration(size_t rowIdx, uint64_t rowGen);
    void BindCollapsible(size_t rowIdx);
    void BindAskButtons(size_t rowIdx);
    // 展开/收起一行的**唯一入口**（点击与探针共用）。
    //   ★ 为什么抽出来：0c 的重建探针要造"已展开"的前置状态，而它不能合成点击
    //     （要造状态的行可能在视口外、HitTest 命不中）；若探针自己再写一遍
    //     "改标志 + 翻箭头 + 重排"，那就是**第二份实现**——测的是它自己。
    void ToggleRow(RowRec& stored, bool reasoning);
    // 行构造的**纯函数**部分：只建控件、不追加时间线、不发副作用（重建可重放）。
    std::unique_ptr<ECDI::Widget> BuildBlockRow(const Block& block, RowRec& rec);
    // ★ 2026-12-05（`todo_write`，协议零改动）：清单行的建行 / 标题 / 合并可见性。
    //   实现全在 TodoRow.cpp；这里只是三个入口。
    std::unique_ptr<ECDI::Widget> BuildTodoRow(const Block& block, RowRec& rec);
    std::string TodoHeaderText(const Block& block);
    void ApplyTodoVisibility();
    // ★ 供合并与探针**共用**的两个只读判定（实现唯一在 TodoRow.cpp）。
    //   ★ 为什么要导出来：探针若自己重写一遍「归属哪个 call / 能否解析」，
    //     它测的就是它自己那份实现，而不是界面真正用的那份（本仓反复踩过）。
    std::string TodoOwnerCallId(const Block& block) const;
    bool TodoRowIsList(const std::string& callId) const;
    std::unique_ptr<ECDI::Widget> BuildAskRow(const TimelineEntry& entry, RowRec& rec);
    // ★★ 协议 v5（2026-11-05）：提案卡展开体的行构造（BuildAskRow 的 detail 分支调；
    //   重建走同一份 ⇒ 同构）。行数/+−统计写 `rec.proposal`，Relayout 只做乘法。
    void AppendProposalLines(const AskDetail& d, ECDI::Widget& content, RowRec::ProposalRec& out);
    // `ask.detail` → AskDetail（CreateAskRow 调）。缺失/非对象/tool 为空 ⇒ has=false。
    // ★ static 成员而非自由函数：AskDetail 是 private 嵌套类型。
    static AskDetail ParseAskDetail(const json::Value& msg);
    std::unique_ptr<ECDI::Widget> BuildNoticeRow(const std::string& text,
                                                 const ECDI::Color& color, RowRec& rec);
    void BuildAssistantMarkdownWidgets(ECDI::Panel& panel, RowRec& rec,
                                       const std::vector<MarkdownSegment>& segs);
    std::unique_ptr<ECDI::Widget> BuildTableWidget(const MarkdownTable& table,
                                                   RowRec::TableRec& out);
    // ★★ 2026-11-08（富内容 B+）：块级全套的控件装配。
    //   ★ 每个都返回**独立可摆放**的控件（宽由 Relayout 按版心下发改，高由自身内容定），
    //     与表格「建树期只建、布局期定稿」同形；不在建树期算宽，因为版心宽此时未知。
    std::unique_ptr<ECDI::Widget> BuildCodeBlockWidget(const MarkdownSegment& seg);
    std::unique_ptr<ECDI::Widget> BuildListItemWidget(const std::string& marker,
                                                      const std::string& text, int depth);
    std::unique_ptr<ECDI::Widget> BuildQuoteWidget(const std::string& text);
    std::unique_ptr<ECDI::Widget> BuildHrWidget();
    std::unique_ptr<ECDI::Widget> BuildFootnoteWidget(const std::string& id,
                                                      const std::string& text,
                                                      bool showDivider);
    std::unique_ptr<ECDI::Widget> BuildMathBlockWidget(const MarkdownSegment& seg);
    // ★★ 2026-11-09（富内容 §H）：段内内联样式接入的**唯一入口**。
    //   ★ 为什么是成员函数而不是文件内静态 helper：正文控件在三条路径上被建起来
    //     （复合渲染的段控件 / 无块级构造时的只读 TextBox / 同位置的 Label），
    //     三条都要「解析 → 有样式 SetStyledText，没样式 SetText」。而**行内 code 的
    //     颜色取决于 `m_options.probeContrast`**（高对比探针模式下必须退化成正文色，
    //     否则一种中间亮度会污染对比度读数）——那是个成员状态，静态函数拿不到。
    //   ★ 判据仍收在 `Transcript.cpp`（`ParseInlineRuns` / `HasInlineStyles`），
    //     本函数只做「解析结果 → 控件」这一步，不含任何解析规则。
    void ApplyInlineText(ECDI::TextWidget& widget, const std::string& text);
    void HandleSpanClick(const ECDI::SpanHit& hit);
    std::unique_ptr<ECDI::Widget> MakeAssistantTextWidget(const std::string& text,
                                                          const ECDI::Font& font,
                                                          const ECDI::Color& color,
                                                          const ECDI::Color& bg);
    void LayoutTableInterior(RowRec::TableRec& t, int availW);
    std::unique_ptr<ECDI::Widget> MakeStreamingChunkWidget(const std::string& text);
    void SyncStreamingAssistantText(RowRec& rec, const std::string& text);
    void CollapseStreamingChunksToSingleLabel(RowRec& rec, const Block& block);
    void UpgradeAssistantRowToMarkdown(RowRec& rec, const Block& block,
                                       const std::vector<MarkdownSegment>& segs);

    // ── ★★ Step 1（2026-10-19）：侧栏会话列表 —— 第二条「模型 → 视图」通道 ────
    // 为什么侧栏也要能被重建：0c 只让**转录区**可重建，理由写在 `RebuildTranscriptView`
    //   的注释里（令牌是别名，事后换不了色）。而侧栏的会话条目是**从 m_sessions 派生的**
    //   ——会话增删/切换后它必然要跟着变。若它只能"就地改一改"，就会出现"列表说 2 个
    //   会话、点下去却切到第 1 个"这种**视图与模型分叉**，而现有仪器（`SnapshotRows`
    //   只走 `m_sess->rows`）完全看不见。故这里把同一条纪律搬到侧栏：
    //   列表是**纯函数** `m_sessions → 控件树`，任何变化都靠重建收敛。
    //
    // `BuildSessionRow()`：建**一行**会话条目（纯函数，不改任何状态）。
    //   ★ 行根是 `Button`（不是 Panel）：`Panel::ContainsPoint` 恒 false
    //     （`Panel.cpp:34-40`），而"可点"要求节点自身命中。用 Button 还有一个
    //     非预期的收益——ECDI Phase 35 起 Button 在 Down/Up 两个阶段都 `SetHandled()`
    //     （`Button.cpp:126-181`），所以行内那个"×"子按钮点下去**不会**再触发行本身的
    //     切换回调（父按钮收不到 Up）。这条依赖是**框架契约**，不是巧合：
    //     `EventConsumptionTests.cpp` 里有嵌套点击的回归用例。
    //   ★ `index` 只是**建行时**的下标，回调里**不捕获它**——删除会让下标整体前移，
    //     捕获下标就会"点了第 2 行却切到第 3 个会话"。回调捕获的是 `Session*`（稳定，
    //     `unique_ptr` 持有），点击时再线性查一次它的当前下标（见 `SwitchToSessionByPtr`）。
    // ★★ P4 修法 D（2026-10-26）：侧栏标题省略预算 = **实测校准**，不是固定码点数。
    //   固定预算（旧 kSidebarGroupTitleCp=22）是「校准环境」的产物：码点→像素要过
    //   GDI 度量，系数随 DPI/缩放漂移（125% 下 21 码点 = 134.4px > 128px 可用宽，
    //   `--sidebar-probe` 的 group-title-fit 稳定红；100% 外接屏全绿）——与 REQ-06
    //   同族（度量口径依赖环境）。修法 = 首次建行时量一次参考串求单码点宽 +
    //   省略号宽，预算=纯算术；之后每行零测量，不碰评估仪器。
    [[nodiscard]] size_t ElideBudgetCp(int labelW);
    float m_elideCharW = -1.0f;            // <0 = 未校准（惰性，首次 ElideBudgetCp 时校准）
    float m_elideEllipsisW = 0.0f;         // U+2026 的实测宽（同字体同字号）
    size_t m_elideMeasureOverhead = 0;     // 校准消耗的 MeasureCalls（仅 cull-probe 下非零，
                                           //   读数快照处补偿，见 AppHud.cpp RefreshHud）

    std::unique_ptr<ECDI::Widget> BuildSessionRow(size_t index, bool active);
    // `BuildSessionGroupRow()`：建**一个工作区分组标题行**（纯函数，不改状态）。
    //   ★ 行根是 `Panel` 而不是 `Button`——这正是“标题行点不动”的**结构性**保证：
    //     `Panel::ContainsPoint` 恒 false（`Panel.cpp:34-40`），故它从不参与命中。
    //     若改用 `Button` + `SetEnabled(false)`，“不可点”就会变成一个可以被后人
    //     取消的开关，而 Disabled 同时会 gate 焦点收集，语义比这里需要的更多。
    //   ★ 它**不承载**任何会话模型：标题行不是会话，探针按行的 `kind` 区分两类
    //     （见 `SnapshotSessionList` 的第 5 段），否则“分组标题”会被当成“会话行”
    //     参与 selected 判定，读数全是假的。
    std::unique_ptr<ECDI::Widget> BuildSessionGroupRow(const std::string& title,
                                                       const std::string& workspaceId = std::string());
    // `GroupTitlesForDisplay()`：算出分组标题的**显示序**（返回 `m_workspaces` 的下标）。
    //   ★ 用户裁决（m08553）：工作区列表序固定为**创建序**，且后创建的排在上面
    //     （A 先建 ⇒ A 在 B 下面），不因切换会话或新建会话而改变。
    //     `m_workspaces` 只追加 ⇒ 下标即创建序 ⇒ 显示时取逆序。这里不排序、不按
    //     “最近使用”重排：任何动态排序都会让同一个工作区在两次刷新之间换位置。
    std::vector<size_t> GroupTitlesForDisplay() const;
    // `RebuildSessionList()`：拆掉列表内容视图的全部子控件，按 `m_sessions` 重建。
    //   ★ 只碰列表那一个 Panel，**不碰**侧栏其余部分、更不碰转录区/检查器
    //     ⇒ CountingPanel 与 HUD 指针全部存活，评估读数不中断。
    //   ★ `orderOverride` **只供负对照**：给一组下标就按那组次序建（探针喂逆序进来，
    //     看它能不能被抓出来）。**只改次序这一个自变量**——选中态仍按真实活动会话
    //     判定。若这里顺手把选中态也造没了，负对照报出的差异就混着两种原因，
    //     分不清探针抓到的是次序错还是选中错（单变量纪律；REQ-01/03/04 曾因
    //     违反它被误判后反转为 harness 侧）。
    void RebuildSessionList(const std::vector<size_t>* orderOverride = nullptr);
    // `SnapshotSessionList()` / `CompareSessionList()`：侧栏的 A==B 判据。
    //   ★ 与转录区的 `SnapshotRows` 同款形状（字段用 '\x1f' 分隔、逐字段报第一处差异），
    //     但**独立一套**：两者比对的对象不同、失败语义也不同（转录错 = 重建丢状态；
    //     侧栏错 = 视图与模型的**对应关系**错了）。混用一套会把两类缺陷压成一个数字。
    std::vector<std::string> SnapshotSessionList() const;
    // ★ 比对结果单独成结构（而不是像转录区那样直接写日志）：
    //   负对照这条**要求"不匹配"**，若比对函数自己往日志里塞 matched，调用点就分不清
    //   "这次不匹配是失败还是预期"。返回结构 + 由调用点决定怎么记账，判据才可读。
    struct SidebarCompare {
        bool matched = true;
        std::string firstDivergence;   // 第一处差异（匹配时为空）
    };
    SidebarCompare CompareSessionList(const std::vector<std::string>& before,
                                      const std::vector<std::string>& after) const;
    // `DeleteSessionAt()`：删一个会话（**唯一入口**，点击与探针共用）。
    //   ★ 三条不可换序的规矩：
    //     ① **先**把要删的会话从"活动指针"上摘下来（若删的就是活动的），再动容器；
    //        否则 `m_sess` 会在 `erase` 之后短暂悬垂。
    //     ② 删活动会话 ⇒ 先切到邻居（`SwitchToSession` 内部会重建转录区），
    //        切换**完成之后**才允许容器 `erase`——旧 Session 在切换期间必须活着。
    //     ③ 删完若 `m_activeIndex` 变了，必须修正（erase 会把后面的元素整体前移）。
    //   ★ **禁止删最后一个会话**：会话数是 1 时直接返回 false。理由不是"实现麻烦"——
    //     而是空会话列表会让 `m_sess == nullptr`，而全仓 200+ 处调用点都假定它非空
    //     （`OnReplayTick` 首行就解引用它）。要支持"零会话"是一个**独立的**架构决定
    //     （所有 `m_sess->` 都要加判空），不该被"加个删除按钮"顺手带进来。
    //   ★ 回放模式下被删会话的 `ReplaySource` 随 `unique_ptr` 析构；live 模式下
    //     `ChildSource::~ChildSource()` 会 `Stop()` 收尸（`ChildSource.cpp:26`）。
    //     **不在这里**手工 Stop——那会变成第二份收尸逻辑。
    bool DeleteSessionAt(size_t index);
    // `ArchiveSessionAt()` / `RestoreSessionAt()`：归档 / 恢复（**唯一入口**，点击与探针共用）。
    //   ★ 归档 = 置 `Session::archived = true`，会话留在 m_sessions 原位（下标不动），
    //     只是从侧栏主列表隐藏、移到「归档」区。
    //   ★ 归档活动会话 ⇒ 先切到邻居（同 DeleteSessionAt 的纪律），否则活动指针
    //     指向一个不在主列表里的会话，HUD 会显示一个用户看不到的会话。
    //   ★ 恢复 = 置 archived=false + SwitchToSession（用户点「↩」的心智模型是
    //     「打开它」，不是「取消归档但留在原地」）。
    bool ArchiveSessionAt(size_t index);
    bool RestoreSessionAt(size_t index);
    // `SetSidebarVisible()`：侧栏显隐（**唯一入口**，顶栏按钮与探针共用）。
    //   ★ 三条纪律：
    //     ① 瞬时切换：只用 `SetVisible(false)` + 父容器 `Arrange()`，
    //        **不要**套 `CollapsiblePanel` 的 200ms 动画——中间帧会让
    //        paints/frameCount 多出与被测功能无关的抖动（仪器污染实验，条 57③）。
    //        `Widget::SetVisible` 自身只在**值变化**时 Invalidate（Widget.cpp:427-446，
    //        同值守卫是防 TextBox 每帧自激励重绘的正确性要求），故一次切换 = 一次重绘。
    //     ② 必须重排**父容器**：布局跳过隐藏子（C-VIS-1）并把它们停泊到负区，
    //        但"跳过"只在 Arrange 时发生 ⇒ 不 Arrange 的话中栏不会吃到那 200px。
    //     ③ 必须接着 `Relayout()`：中栏变宽 ⇒ 转录行宽变 ⇒ 自动换行要重算。
    //        否则文字按旧宽度折行、留在更宽的气泡里（看着像内容变短了）。
    void SetSidebarVisible(bool visible);
    // `SwitchToSessionByPtr()`：按**会话身份**切换（侧栏点击用）。
    //   ★ 为什么不能直接传下标进来：行是建列表那一刻生成的，下标会因删除而失效。
    //     指针是稳定的（`unique_ptr` 持有、从不搬动），点击时现查下标才是对的。
    bool SwitchToSessionByPtr(const Session* target);

    // ── ★★ 2026-10-20：中栏头两个钮（`↗` 导出 / `···` 菜单）─────────────
    // 这两件此前都是 `mkAct` 里的**空回调**：按钮有 hover/pressed 反馈，点下去
    //   什么也不发生。它们比其它「空回调」更难被发现——`↗`/`···` 看起来像真功能。
    //
    // `ExportTranscript()`：把活动会话的转录写成文本文件（弹出保存对话框）。
    //   ★ 导出的对象是 **`m_sess->timeline`**（视图看到的那一份），不是
    //     `Transcript::m_blocks`——后者不含通知行/问句行，导出会悄悄丢掉
    //     `[error]`/`[协议不兼容]` 这些「这次运行可不可信」的读数。
    //   ★ 导出是**只读投影**：不碰模型、不碰协议、不改 seq。回放会话也能导。
    //   ★ 返回 false = 用户取消或写入失败（取消不写通知行：取消不是事件）。
    bool ExportTranscript();
    // ★★ 2026-10-21：导出拆三段的产物（理由见 `.cpp` 里的头注）。
    //   `BuildTranscriptExportText()` 是**纯函数**：同样的模型出同样的文本，
    //   不碰控件、不碰文件、不弹对话框 ⇒ 探针可以直接读它，无需合成点击。
    //   `WriteTranscriptExport()` 只负责落盘；失败时把原因写进 `*error`。
    std::string BuildTranscriptExportText() const;
    bool WriteTranscriptExport(const std::filesystem::path& path, std::string* error);
    // 复制相关（按轮次合并复制智能体回答，跳过用户消息、工具调用/结果、思维链与权限门）
    void SyncTurnCopyButtons();
    std::string GetTurnCopyText(const std::string& blockId) const;
    std::string BuildAllAssistantCopyText() const;
    void CopyTurnTextByBlockId(const std::string& blockId, ECDI::Button* btn = nullptr);
    void CopyAllTranscriptText();
    std::vector<std::pair<ECDI::Button*, std::chrono::steady_clock::time_point>> m_copiedBtns;
    // 探针专用：非空 ⇒ `ExportTranscript()` 跳过保存对话框，直接写这个路径。
    //   ★ 唯一的存在理由：`GetSaveFileNameW` 是模态循环，探针点上去会挂死。
    //     默认空 ⇒ 产品路径零行为变化。
    // `ToggleMoreMenu()`：`···` 菜单条显隐（**唯一入口**，按钮与探针共用）。
    //   ★ 纪律同 `SetSidebarVisible`：瞬时切换 + 重排**父容器**，不用动画。
    //     `counting` 是 `VerticalLayout`，隐藏子不占槽 ⇒ 不 Arrange 的话
    //     菜单条消失的位置会留着一条 34px 空洞。
    void ToggleMoreMenu();
    void SetMoreMenuOpen(bool open);
    // ★★ 2026-10-26（按模式分流）：用户模式 vs 开发者模式。
    //   `SetDevMode(bool)` 切换模型态 `m_devMode`，同步 `m_inspectorVisible`
    //   （切入用户模式默认收起检视栏，切入开发者模式默认展开），并调用唯一的投影入口
    //   `ApplyDevModeVisibility()` + 重排 + 刷 HUD。
    void SetDevMode(bool dev);
    void ApplyDevModeVisibility();
    // 用户模式下默认允许选中复制转录正文；显式 `--selectable-rows` 亦启用，
    // 开发者模式 / 回放 / 探针基线默认保持 Label 路径不变。
    [[nodiscard]] bool SelectableRowsEnabled() const noexcept {
        return m_options.selectableRows || (!m_devMode && !m_options.HasAnyProbe());
    }

    // ── ★★ P3.5（2026-10-24）：设置面板 / 无参启动 / 凭据注入（规格 §8.5）──
    // 显隐切换 = 瞬时 SetVisible + 父容器 Arrange（无动画，理由同 SetSidebarVisible）；
    // 显隐**同时**作用于 scroll 与 composer（设置面板占满中栏，二者腾槽）。
    void SetSettingsVisible(bool visible);
    // 把模型侧显隐投到控件上（BuildUi 首帧与 RebuildUi 重建共用同一条路径——
    // 「投影只存在于一条路径」正是 2026-10-21 起始幻影 34px 空洞的教训）。
    void ApplySettingsVisibility();
    // ★★ 2026-10-30：模态浮层的挂载/收回（挂载点 = overlayRoot，见成员注释）。
    //   挂是**幂等**的（已挂 ⇒ 指针为空 ⇒ 直接返回）；收回只在 `RebuildUi` 用。
    void MountSettingsOverlay();
    void UnmountSettingsOverlay();
    // ★★ P4 F：遮罩 + 居中 sheet 的几何（sheet = clamp(视口-80, 280..620 ×
    //   240..560)）。浮层无父布局 ⇒ SetSize 后自己 Arrange（内部 stretch 生效）。
    void LayoutSettingsOverlay();
    // 设置面板「保存并连接」：校验 → CredWriteW → Save 配置 → 拉起 live 会话。
    // 失败 ⇒ settingsHint 显示**非敏感**原因（不含 key），面板保持打开。
    void OnSettingsSave();
    // 解析 ecdi-core.exe：config.corePath 覆盖 → cwd 相对 core/bin → exe 目录变体。
    bool ResolveCoreExecutable(std::filesystem::path& out) const;
    // 无参启动：配置 + 凭据都可用 ⇒ 填 options.corePath/coreArgs + m_coreApiKey
    // 返回 true（构造函数随后照常建 live 会话）；否则 false + 面板打开。
    bool TryAutoConnectFromConfig();
    // ★ v7：默认工作区是否已配置且目录可用；StartupWorkspacePath 在普通启动且有效时
    //   返回归一化路径，否则空（CLI/探针路径恒空，保留旧 cwd 行为）。
    bool HasValidDefaultWorkspace() const;
    std::string StartupWorkspacePath() const;
    void RunSettingsProbe();
    // ── P4 Phase I 探针（--preview-probe）：预览链的相判据在 RunPreviewProbe 内 ──
    void RunPreviewProbe();
    // ── 会话持久化与启动恢复探针（--persist-probe）──
    void RunPersistProbe();
    // ── ★★ P4 Phase I（2026-10-26）：文件路径可点 + 只读预览 ─────────
    //   规格住在 docs/P4-gui-usability-plan.md §11；入口形态经评审修订：
    //   标题按钮点击已被折叠占用（BindCollapsible）⇒ 入口 = 标题旁小按钮
    //   （仅当标题文本匹配路径形态时出现）。
    // 从文本里抽第一个路径形态匹配（正则常量与判据说明在 AppPreview.cpp）。
    // 探针与卡片头构建共用这一个函数——「判据只有一份实现」同 ToggleRow 纪律。
    static std::string PreviewPathFromText(const std::string& text);
    // 打开预览：IO 纪律全过 ⇒ 填 m_previewLines + 开面板；任何一步不过 ⇒
    // m_previewError 落因，面板**仍然打开**（体内显示 notice——不静默）。
    bool OpenPreview(const std::string& rawPath);
    std::unique_ptr<ECDI::Widget> BuildPreviewSheet();   // 所有权交 BuildTranscriptViewport
    // ★★ 2026-10-30：模型下拉的**建**（每次打开现建，挂/收归 SetModelPopupOpen）。
    //   建的时候就把 `m_hud.modelPopup/modelPopupList/modelSearch/modelPopupFoot`
    //   全部重设 —— 句柄只在「打开期间」有效。
    std::unique_ptr<ECDI::Widget> BuildModelPopup();
    void ApplyPreviewVisibility();   // 唯一投影路径（BuildUi 首帧 + RebuildUi 共用）
    void MountPreviewOverlay();      // ★ 2026-10-30：挂到 overlayRoot（幂等，同设置）
    void UnmountPreviewOverlay();    // ★ 2026-10-30：只在 RebuildUi 收回
    void LayoutPreviewOverlay();     // 贴右几何（无父布局 ⇒ 自己 Arrange）
    void SetPreviewVisible(bool visible);
    void RebuildPreviewContent();    // 按模型态（path/lines/error）重建体内行
    // ── ★★ P3.6（协议 v4）：模型热切换 ─────────────────────────
    void RebuildModelList();            // 检查器模型卡片行重建（tick 执行）
    void RebuildMemoryList();           // 检查器记忆卡片行重建（L3 记忆文件）
    void ApplyMemoryItems(const json::Value& items); // 解析 hello.memories / t:"memories" 列表
    void RebuildSettingsProviderList(); // 设置面板提供商行重建（编辑目标选择）
    void RebuildSettingsModelList();    // 设置面板模型子列表重建（编辑目标那一家）
    void OnSettingsDeleteModel();       // 删除 m_editingModelName 那个模型（至少留一个）
    // ★ v4 第三步：面板的**唯一**打开入口（预填字段 + 开浮层）。两个入口
    //   （更多菜单 / 空态引导卡）都必须走它，否则两边行为不一致。
    void OpenSettingsPanel();
    // ★ 2026-10-27（v4）：切换粒度是 **(provider, model)**，不是 provider。
    //   早退判断必须比两个字段——只比 provider 的话，同一家换模型会被判
    //   「已是当前模型」而静默拦掉（拆层前的遗留缺陷）。
    // ★ v7：权限模式（协议 §3.15）。Request = 排队或发送；Sync = 把模型投影到控件。
    void RequestPermissionMode(const std::string& target);
    void SendPermissionMode(const std::string& target);
    void SendPendingModeSwitchIfIdle();
    void SyncPermissionControl();
    std::unique_ptr<ECDI::Widget> BuildPermissionPopup();
    void SetPermissionPopupOpen(bool open);
    void ClosePermissionPopup();
    void RepositionPermissionPopup();
    void RequestModelSwitch(const std::string& providerId, const std::string& modelName);
    void SendModelSwitch(const std::string& providerId, const std::string& modelName = "",
                         const std::string& role = "",
                         bool hasThinkingOverride = false,
                         const std::string& thinkingStyleOverride = "",
                         const std::string& thinkingEffortOverride = "");
    void SendPendingModelSwitchIfIdle();                   // state=idle 时的排队兑现点
    // ★ 2026-12：唯一入队口（FIFO + 同 (provider, model, role) 去重合并）。
    //   "同键替换"而不是"整体追加"：连点/连存同一个目标时，参数以最新一次为准，
    //   且不会因为排了 N 个相同请求而在 idle 后连发 N 次。
    void EnqueueModelSwitch(const Session::QueuedModelSwitch& item);
    void CacheProviderKeys();           // 凭据库 → m_providerKeys（全部提供商；env 兜底见下）
    // ── ★★ §9.5（2026-10-27）：识别名（id）/ 显示名（name）分离 ──────────
    // 界面**唯一**的取名入口：name 空 ⇒ 回落 id（规格 9.5.2「不引入无名状态」）。
    // 五处显示点（设置列表 / 模型弹窗分组 / 模型芯片 / 检查器卡片 / HUD 副标题）
    // 全走它——分散写 `name.empty() ? id : name` 必然漏一处。
    static std::string ProviderDisplayName(const ProviderConfig& pc);
    // 同一件事的「按 id 查」版本（显示点手上只有 `Session::providerId`）。
    // id 不在配置里（历史会话、未连上）⇒ 原样返回 id——绝不返回空，那会让
    // 副标题变成「 › model」这种半截话。
    std::string ProviderDisplayLabel(const std::string& providerId) const;
    // 识别名合法性（规格 9.5.2）：字符集 `[A-Za-z0-9._-]`、非空、≤64。
    // why 是给 hint 的**后缀**（调用方拼「识别名…」），不带标点。
    static bool ValidateProviderId(const std::string& id, std::string& why);
    static std::string EnvSanitizeProviderId(const std::string& id);
    // ── ★★ §8.5.6（2026-10-27）：环境变量作为 key 的**兜底来源**（不是存储）
    //   凭据库缺失时才看它；优先级恒为「凭据库 > 环境变量」（见规格 §8.5.6）。
    static std::string ProviderKeyEnvName(const std::string& providerId);
    static bool ReadEnvProviderKey(const std::string& providerId, std::string& out);
    // ── ★★ P4 Phase H（2026-10-25）：顶栏 chip + 模型下拉浮窗 ─────────────
    //   显隐 = m_modelPopupOpen 模型侧状态。
    // ★★ 2026-10-30（浮层迁移）：下拉改走 `Window::ShowOverlay`（Normal 层）——
    //   每次打开现建、关闭即销毁 ⇒ `m_hud.modelPopup/modelPopupList/modelSearch/
    //   modelPopupFoot` **只在打开期间有效**（关闭由 `CloseModelPopup` 统一置空）。
    void SetModelPopupOpen(bool open);   // 唯一入口（chip 点击 / Ctrl+M / 行点击关）
    void CloseModelPopup();              // 关 + 四个句柄置空（销毁在帧末，置空必须同步）
    void RepositionModelPopup();         // 锚顶栏 chip：右缘对齐 + 下沿 6px（Relayout 里跟随）
    void RebuildModelPopupList();        // 按搜索词重建行（开窗 + 搜索变化时）
    void UpdateModelPopupSelection(int newIdx);
    void UpdateModelChip();              // chip 文本（提供商 › 模型 · N% ▾）
    std::unique_ptr<ECDI::Widget> BuildThinkingPopup();
    void SetThinkingPopupOpen(bool open);
    void CloseThinkingPopup();
    void RepositionThinkingPopup();
    void UpdateThinkingChip();
    void ApplyThinkingEffort(const std::string& effort, const std::string& role = "");
    std::string EffectiveRoleThinkingEffort(const std::string& role, const ModelConfig* model) const;

    // ── ★★ Step 5（2026-10-19）：打开历史会话 ────────────────────────────
    // 历史 = 磁盘上的 `protocol/fixtures/**/*.jsonl`。点开 = **新建一个 replay 会话**
    //   并立刻抽干到末尾（用户点开历史想看的是"那次对话长什么样"，不是从头再播一遍）。
    // ★ 为什么是"回放 + 跳到末尾"，而不是"一次读到底、GUI 自己造 Block 塞 timeline"：
    //   后者会让 GUI 变成**第二个转录作者**，与 `PROTOCOL.md:244`「GUI 不产生转录块，
    //   唯一作者是 core」直接冲突；而且会顺手吞掉坏文件的读数（`seqGaps`/`unknownKinds`/
    //   `protocolIncompatible` 全都在**消费路径**上产生，绕开消费就没有读数）。
    //   跳到末尾只是**速度**参数，协议契约一个字没动。
    // ★ 为什么要点：`protocol/fixtures/` 下每个文件都有 sha256 基线 ⇒ 历史区**只列不删**。
    //   一旦 UI 能删它们，所有回归基线就都开口子了。
    std::filesystem::path HistoryRoot() const;
    // 递归扫 `HistoryRoot()` 下的 `*.jsonl`（跳过 `__pycache__`），按相对路径排序。
    std::vector<std::filesystem::path> FindHistoryFiles() const;
    // 建一行历史条目（纯函数）。行根同样是 Button（Panel 点不到）。
    //   ★ 回调**只置脏**（`m_historyOpenPending` + `m_historyDirty`），不在这里打开：
    //     ① 打开会 `RemoveChild` 掉侧栏会话列表与转录区，而本按钮正在被派发链持有；
    //     ② 抽干 2000 行夹具是**重活**，不能让消息循环在鼠标抬起里卡住。
    std::unique_ptr<ECDI::Widget> BuildHistoryRow(const std::filesystem::path& file);
    void RebuildHistoryList();
    // 打开一个历史文件：建会话 → 切过去 → 抽干 → 读 sidecar → 重建视图。
    //   ★ 失败必须如实说（回放源加载失败就 AddNoticeRow），不建半好会话。
    bool OpenHistorySession(const std::filesystem::path& file);
    // ★★ 2026-10-28：L1 启动发现与持久化会话恢复
    void DiscoverAndRestoreJournalSessions();
    void RestoreWorkspaceJournalSessions(const std::string& wsPath);
    bool RestoreSingleJournalSession(const std::string& wsPath, const SessionMeta& meta,
                                     const std::filesystem::path& journalPath);
    // sidecar：`<fixture>.jsonl.ui.json`，与夹具同目录。
    //   ★ 为什么不写进 jsonl 本身：那会改掉夹具字节，sha256 基线与 `validate.py` 全部失效；
    //     协议也没有"GUI 往会话文件里写"的方向。
    //   ★ 为什么不用 `evals/` 里那种 `<x>.jsonl.json`：那是**评估摘要**（旧产物），
    //     与本状态文件语义完全不同，同名会让两者互相覆盖。
    std::filesystem::path UiStatePath(const Session& s) const;
    // 读/写 GUI 侧状态（answers / expanded）。**协议一行不动**：这些是视图决定，
    //   不是转录内容。缺失 ⇒ 返回 false，调用方必须如实提示"此会话没有决策记录"。
    bool LoadUiState(Session& s);
    void SaveUiState(const Session& s);
    // ★★ 2026-11-07：sidecar **写盘门槛的唯一判定**（ToggleRow / MarkAnswered 共用）。
    //   · `replay-history` / `journal`：原有语义（点开的历史、启动恢复的 journal）。
    //   · `live && journalPromoted`（新增）：journal 转正的续聊会话。此前 live 一律
    //     被挡 ⇒ 答过的权限门重启后回到"允许/拒绝"两钮的未答样式（丢结论）。
    //     转正时 originPath 已指向 journal ⇒ sidecar 落到恢复读点收敛的同一文件。
    //   · `replay`（--replay 跑批基线）与**未转正** live（originPath 还是 corePath
    //     伪路径、journal 尚不存在）明确排除；`new` 空会话无 originPath，
    //     `SaveUiState` 自然 no-op。
    bool CanSaveUiState() const;
    // 把 sidecar 写进模型之后，还要把同一批状态写进**当前视图行**——
    //   `RebuildTranscriptView` 的第一步是 `SyncRowViewState`（视图→模型），
    //   若视图行还全是 false，它会立刻把刚读进来的展开态/已答态覆盖掉。
    void ApplyUiStateToView(Session& s);

    void Relayout();
    void SyncInspectorLayout(bool force = true);
    bool IsPinnedToTail() const;
    void FollowTailIfPinned();
    void FollowTailIfPinned(bool wasPinned);
    // ★★ P4 Phase C（2026-10-25）：空状态引导。RefreshEmptyGuide 幂等——
    //   空且无 → 建；非空且有 → 拆（RemoveChild 丢弃所有权）；空且有 → 宽度跟随。
    //   刷新点：MaterializePendingPrompts 尾部（覆盖全部行到达 + pending 变化）、
    //   Relayout 尾部（宽度跟随）；RebuildTranscriptView 拆树后指针置空。
    bool TranscriptIsEmpty() const;
    void RefreshEmptyGuide();
    void RequestRepaint();
    void CacheEvalMetrics();
    void RefreshHud();
    void ResetHudCaches();
    // ★★ 2026-11-04（用户裁决 A+C）：思考中 spinner 的唯一推进点。
    //   放在 `OnReplayTick` 里（33ms 节拍），**不**新开定时器、**不**走
    //   `AnimationManager`——后者的 Invalidate 绕过 `RequestRepaint()`，会让
    //   `invalidations` 与 `paints` 两个评估读数脱钩。
    //   状态源 = 行自身（`reasoning && !ended`）⇒ 重建/切会话/block_end 自然收敛。
    void AdvanceThinkingSpinners();
    // ★★ 2026-10-27：中栏会话头「标题区」宽度的**唯一**计算口。
    //   病因（实测复现：窗口 1000 宽 + 详情开）：`head` 是 HorizontalLayout，
    //   `titles` 固定 480、三钮各 44 + 间距 ⇒ 总需 ≈ 700，而中栏只剩 570
    //   ⇒ 后两个钮被排到父边界之外（布局**不压缩**、Panel **不裁子**），
    //   屏幕上就是「点详情后那三个键没了」。
    //   ⇒ titles 改为**吃剩余宽**：head 宽 − padding − 三钮 − 间距 − grow 最小宽；
    //   上限仍是原来的 480（窗口 ≥1120 时逐位零变化），下限 120。
    //   ★ 不额外做文本省略：`ECDI::Label` 单行超宽是 DrawText **尾部裁剪**
    //     （AppSession.cpp:52 同款事实），只要 Label 宽一起收到预算宽，
    //     文字就不会越过 titles 边界——本次的观感问题正是「Label 宽仍是自然宽」。
    //   ★ 自己 Arrange（变化时才）：调用方不必记得补，同值守卫保证稳态零成本。
    void SyncHeadTitlesWidth();
    void SyncResponsiveColumns(bool allowListRebuild = false);
    void WriteSummary();

    // ★ 2026-10-25（Stage 4）：摘要各段搬进对应的 Probe*.cpp。
    //   守卫留在这里 —— 本函数就是摘要格式的**目录**，顺序即契约（有 84 份 evals 基线依赖）。
    void AppendStateProbeSummary(std::string& json);   // AppHud.cpp
    void AppendHitProbeSummary(std::string& json);   // ProbeTranscript.cpp
    void AppendReasoningProbeSummary(std::string& json);   // ProbeTranscript.cpp
    void AppendOrderProbeSummary(std::string& json);   // ProbeTranscript.cpp
    void AppendRebuildProbeSummary(std::string& json);   // ProbeTranscript.cpp
    void AppendSessionProbeSummary(std::string& json);   // ProbeSidebar.cpp
    void AppendSidebarProbeSummary(std::string& json);   // ProbeSidebar.cpp
    void AppendAgentProbeSummary(std::string& json);     // ProbeAgents.cpp（v5）
    void AppendProposalProbeSummary(std::string& json);  // ProbeProposal.cpp（v5 提案卡）
    void AppendMcpProbeSummary(std::string& json);       // ProbeMcp.cpp（2026-11-06）
    void AppendFoldProbeSummary(std::string& json);      // ProbeFold.cpp（回合级折叠）
    void AppendJobProbeSummary(std::string& json);       // ProbeJob.cpp（v6 后台作业）
    void AppendTimerProbeSummary(std::string& json);     // ProbeTimer.cpp（v7 定时器）
    void AppendCloseGuardProbeSummary(std::string& json); // ProbeTimer.cpp（关闭二次提醒）
    void AppendAnswerProbeSummary(std::string& json);   // ProbeTranscript.cpp
    void AppendMenuProbeSummary(std::string& json);   // ProbeChrome.cpp
    void AppendJumpProbeSummary(std::string& json);   // ProbeFlow.cpp
    void AppendKeyProbeSummary(std::string& json);   // ProbeFlow.cpp
    void AppendEmptyProbeSummary(std::string& json);   // ProbeChrome.cpp
    void AppendModelProbeSummary(std::string& json);   // ProbeChrome.cpp
    void AppendSelectProbeSummary(std::string& json);   // ProbeTranscript.cpp
    void AppendCopyProbeSummary(std::string& json);     // ProbeTranscript.cpp
    void AppendDelProvProbeSummary(std::string& json);   // ProbeTranscript.cpp
    void AppendPreviewProbeSummary(std::string& json);   // ProbePreview.cpp
    void AppendPersistProbeSummary(std::string& json);   // ProbePersist.cpp
    void AppendHudProbeSummary(std::string& json);   // ProbeChrome.cpp
    void AppendSettingsProbeSummary(std::string& json);   // ProbeSettings.cpp
    void AppendEnterProbeSummary(std::string& json);   // ProbeFlow.cpp
    void AppendGrowProbeSummary(std::string& json);   // ProbeFlow.cpp
    void AppendValignProbeSummary(std::string& json);   // ProbeFlow.cpp
    void AppendResizeProbeSummary(std::string& json);   // ProbeChrome.cpp
    void AppendThemeProbeSummary(std::string& json);   // ProbeSidebar.cpp
    void AppendHistoryProbeSummary(std::string& json);   // ProbeSidebar.cpp
    void AppendWorkspaceProbeSummary(std::string& json);   // ProbeSettings.cpp
    void AppendAsyncProbeSummary(std::string& json);   // ProbeSupport.cpp
    void AppendOverlayProbeSummary(std::string& json);   // ProbeOverlay.cpp

    // ★★ Step 4 / 0e（2026-10-19）：**整树重建**——运行期切主题的唯一可行路径。
    //   ★ 为什么必须整树：`Theme.h:19-20` 的令牌是引用别名，颜色值在 `BuildUi`
    //     时就拷进了每个控件的 `PanelStyle`/`ButtonStyle`（ECDI 的 StyleField 是
    //     值语义、没有"重新 ApplyTheme"的公开入口）⇒ 改 `g_theme` 不会让任何
    //     已存在的控件换色。**唯一能换色的办法是让树按新令牌重新长一遍。**
    //   ★ 六件事一件都不能少（顺序即下面函数体的顺序）：
    //     ① `SyncRowViewState()` —— 视图侧的展开/已答先写回模型，否则重建即回退
    //        （0c 踩过的坑；`RebuildTranscriptView` 内部也调，但这里动的是整棵树，
    //         连 `m_scroll` 都要换，必须在外层再保一次）；
    //     ② 快照评估计数器（`CountingPanel::PaintCount/FrameDurationsUs`）——
    //        重建会析构旧面板、新面板从 0 数。不续接 ⇒ 一次主题切换让 paints 归零，
    //        "仪器被实验打坏"；
    //     ③ 记住输入框文本与焦点对象（重建后按文本恢复；焦点只能重新指向新控件）；
    //     ④ 拆 root 的全部子节点（`RemoveChild` 会经 `Window::ForgetSubtree` 清掉
    //        焦点/捕获/hover —— 这正是必须重设焦点的原因）；
    //     ⑤ `SwitchTheme` + `BuildUi`（`BuildUi` 内部会重设 layout、重建 CaptionBar
    //        与三段、填首帧会话列表、`Arrange`）；
    //     ⑥ 把计数器写回新面板、恢复输入框文本、把焦点交给新输入框，
    //        `m_uiRebuilds` 自增，`m_hudDirty = true`，`RequestRepaint()`。
    //   ★ **不做**的例外：不保留旧 `CountingPanel`（那会让判据退化成"除了那棵树都行"）。
    void RebuildUi();
    // Step 4 探针入口（`--theme-probe`）。
    void RunThemeProbe();
    void RunWorkspaceProbe();
    // ★★ 2026-10-30（浮层迁移）：浮层拓扑取证入口（`--overlay-probe`，ProbeOverlay.cpp）。
    //   同步探针：全部相在**一次派发**里跑完（`HideOverlay` 立刻摘树，只是析构延后），
    //   收尾复原状态后 Exit。判据清单见 `CliOptions::overlayProbe` 的注释。
    void RunOverlayProbe();

    CliOptions m_options;

    // ★★ 0d（2026-10-19）：**多会话**。0b 把逐会话状态收进 `Session`，0c 让视图能从
    //   模型重建，0d 就是把"一个应用 = 一个会话"这条断言拆掉：
    //     · `m_sessions` = 全部会话（`unique_ptr` 持有 ⇒ Session 对象地址稳定，
    //       满足 0b 记的不变量：`blockRows` 的裸指针不得因容器增长而失效）；
    //     · `m_sess` = **活动会话**的裸指针。保留这个名字是有意的——186 处调用点
    //       只从 `m_sess.` 变成 `m_sess->`，语义仍是"当前会话"，不必逐处理解。
    //   ★ 线划在这里：**N 个会话，同时只有一个活动**。活动的那个才接 tick、才拉取；
    //     其余是冻结的只读历史。不做并行多 core——那会把这一步长成进程管理器（P3 的活）。
    //   ★ 新建会话：`--core` 模式**真的拉起一个新 core 子进程**（真新会话）；
    //     回放模式是**空会话**（没有 core 会说话），如实提示而不伪造转录。
    std::vector<std::unique_ptr<Session>> m_sessions;
    Session* m_sess = nullptr;                     // 活动会话（非拥有；指向 m_sessions 里的元素）

    // ★★ 2026-10-20：工作区注册表。`m_workspaces` 只追加 ⇒ **下标即创建序**
    //   （用户裁决：显示顺序固定为创建序，后建在上；不因切会话/新建而变）。
    //   ★ 为什么不放 `Session` 里：同一目录下的两个会话应当**共享**一个工作区，
    //     否则侧栏会画出两个同路径的标题行。去重口径 = 路径完全相等（规范化后）。
    //   ★ 与 `m_sessions` 同一条不变量：`unique_ptr` 持有 ⇒ 地址稳定；
    //     `Session::workspaceId` 存的是**字符串 ID**而不是裸指针，因为工作区
    //     永远不会被删（不提供删除 UI），但也正因为不会搬动，字符串 ID 就够用且
    //     不怕悬垂——这是比裸指针更弱的耦合，换来的是“模型可以单独 dump 出来比对”。
    std::vector<std::unique_ptr<Workspace>> m_workspaces;
    size_t m_nextWorkspaceId = 1;                  // `w1` / `w2` …（单调递增，不复用）

    // 活动会话在 m_sessions 里的下标（会话头 / 侧栏显示用；-1 = 尚无会话）
    size_t m_activeIndex = static_cast<size_t>(-1);

    HarnessApplication* m_application = nullptr;   // Run() 栈上对象，非拥有
    ECDI::Window* m_window = nullptr;              // Application 所有，非拥有
    CountingPanel* m_counting = nullptr;           // Widget 树所有，非拥有
    ECDI::PaintProbe* m_probe = nullptr;           // --cull-probe 时非拥有（Run 栈上 services 所有）
    ECDI::MeasureProbe* m_measureProbe = nullptr;  // 同上（测量链探针）
    ECDI::ScrollView* m_scroll = nullptr;          // 非拥有
    ECDI::Widget* m_content = nullptr;             // ScrollContent，非拥有
    // ★★ 2026-10-21：自绘标题栏的句柄（窗口可拉伸后必须跟着改宽）。
    //   为什么必须留句柄：它是按 `SetSize(1120, ...)` **定宽**创建的，而
    //   `VerticalLayout` 的跨轴填充要 `fillCrossAxis=true`——`root` 的布局是
    //   `VerticalLayout(0, true)`，理论上会把它拉到全宽；但 `ThemedCaptionBar`
    //   自己内部还按 `GetWidth()` 排三个系统钮，**排过一次就不会再排**
    //   （没有 SetSize 触发），所以宽变了必须显式 `SetSize` 一次。
    ECDI::Widget* m_caption = nullptr;             // 非拥有
    std::vector<PendingPromptView> m_pendingPromptViews; // 当前活动会话的 UI-only 气泡视图
    bool m_inspectorVisible = true;
    // ★★ 缺口 5 闭合：两套模式各自独立记忆检视栏可见性偏好，
    //   避免 SetDevMode 无条件覆盖用户在对应视图下的手动开关。
    bool m_devInspectorVisible = true;
    bool m_userInspectorVisible = false;
    // ★★ 2026-10-26（按模式分流）：开发者视图开关（模型侧状态，重建后按它恢复）。
    //   · true  = 开发者模式（`--replay` / `--core` / 任一探针 / `--dev` 启动时的默认）；
    //   · false = 用户模式（无参启动时的默认：收起评估噪音，展示人类友好文案）。
    bool m_devMode = true;
    // ★★ 2026-10-20：`···` 菜单条的开合状态。
    //   ★ 为什么这个 bool 必须住在模型侧而不是控件里：`RebuildUi()`（主题切换）
    //     会把整棵树拆掉重建。若开合态只活在 `ecdi::Panel::IsVisible()` 上，
    //     一次换主题就会把用户刚拉开的菜单**静默合上**——正是 0c/Step 2 踩过的
    //     「重建即丢状态」同一坑。`RebuildUi()` 第⑩步会按它重新投影。
    struct AgentTabBtn {
        std::string agentId;
        ECDI::Button* btn = nullptr;
        ECDI::Label* label = nullptr;
        ECDI::Button* closeBtn = nullptr;
        bool ended = false;
        bool ok = false;
    };
    std::vector<AgentTabBtn> m_agentTabBtns;
    bool m_agentTabBarDirty = false;
    std::string m_renderedAgentBannerId;
    bool m_renderedAgentBannerEnded = false;
    bool m_renderedAgentBannerHasRows = false;
    bool m_moreMenuOpen = false;
    bool m_windowShown = false;
    std::string m_dockedAskId;
    PromptBar* m_promptBar = nullptr;              // 非拥有
    ECDI::ProgressBar* m_usageBarIn = nullptr;     // 右栏用量条（非拥有）
    ECDI::ProgressBar* m_usageBarOut = nullptr;
    // ★★ 上下文占用环（协议 v2 §3.1 + Phase 33）：分母 = `hello.context`（**不是** max(in,out)）。
    //   ★ 2026-10-16 由「百分比条」改为「环形进度条」——ECDI Phase 33 落地了框架首个
    //     曲线原语 `DrawArc`（纯虚，`RenderingBackend.h:110`）与其首个消费者
    //     `RingProgressBar`，本项目正是账本 `REQ-08` 登记的**首个真实消费者**，
    //     挂账前提（"无消费者不动"）由此改变 ⇒ 本条兑现。
    //   ★ 保留 `ProgressBar` 头：输入/输出两行仍用细条（用户裁决：不换）。
    ECDI::RingProgressBar* m_ctxRing = nullptr;
    // ★ 环色档位记忆（-1 = 尚未设置；0 = 绿 · 1 = 琥珀 · 2 = 红）。
    //   为何要记：`RingProgressBar::SetStyle` 的头**未**声明「覆盖后 Invalidate」
    //   （对比 `Panel.h:39` 明确写了），实现又在 lib 里 ⇒ 不能假定它内建重绘。
    //   但若**每 tick** 都补一次 `RequestRepaint()`，`invalidations`/`paints`
    //   会被凭空刷高（cot instant 20s ≈ 600 ticks ⇒ 16 变 ~616），而这两个数
    //   正是本项目的**评估读数**（与 p32 基线逐位对比）⇒ 那是「自己的仪器污染
    //   实验」（条 57③）。故只在**档位翻转**时补一次重绘。
    int m_ctxRingLevel = -1;
    ECDI::ProgressBar* m_replayBar = nullptr;      // 左栏回放进度条（非拥有）
    Hud m_hud;

    // ── 窗口级运行状态（与会话无关：它们描述的是"这一次进程跑了什么"）──
    bool m_sweepStarted = false;                   // --scroll-sweep 已启动（仅一次）
    bool m_sweepDone = false;                      // --scroll-sweep 扫到底（退出）
    bool m_hudDirty = true;                        // HUD 有新数据待刷新
    // ★★ Step 1（2026-10-19）：侧栏列表待重建。
    //   为什么需要这个**延迟标志**（而不是点完立刻重建）：删除/切换的回调是在
    //   `Application` 的**事件派发栈**上执行的，而重建会 `RemoveChild` 拆掉整棵列表
    //   —— 其中就包含**正在执行回调的那个 Button**（点「×」时它是行的子节点，
    //   点行本身时它是行根）。回调返回后 `RaiseClick()` 还要读 `this`（`m_onClick` 刚
    //   执行完，栈帧仍持有成员）⇒ 在回调里同步拆树 = UAF。
    //   框架的 `RequestRemove()` 只保护你调它的那一个节点，护不住"我顺手重建了整个列表"。
    //   ⇒ 规矩：回调**只改模型 + 置脏**，重建留到 `OnReplayTick`（timer 回调不在派发栈上）。
    //   ★ 这条规矩在结构上不给"同步重建"留位置，比"记得用 RequestRemove"更抗腐化。
    bool m_sidebarDirty = false;
    // ★ Step 2：侧栏显隐的**模型侧**状态。
    //   ★ 为什么必须是一个成员而不是"读控件"：`RebuildSessionList`/重建类操作会
    //     重排控件树，若显隐只存在于控件上（`IsVisible()`），任何一次重建都可能
    //     把用户的收起状态丢掉——这正是 0c 踩过的坑（视图状态只存在控件里，
    //     重建即丢失）。模型侧留一份，重建后按它恢复。
    bool m_sidebarVisible = true;
    int m_sidebarWidth = 260;                    // 侧栏模型宽度（默认 260，支持拖拽调整与记忆；★ 2026-11-03 与 AppConfig 默认对齐——原 200/220 两个默认值互相打架）
    int m_inspectorWidth = 230;                  // 检查器模型宽度（默认 kInspW=230，支持拖拽调整与记忆）
    // ★★ P3.5（2026-10-24）：设置面板显隐是**模型侧状态**（与 m_sidebarVisible
    //   同一条纪律：只存在于控件上的显隐会被任何重建丢掉）。首启无配置 ⇒ true。
    bool m_settingsVisible = false;
    // ★ 首启/缺默认工作区：面板在构造期标记打开，字段等建树后由 OpenSettingsPanel 预填。
    bool m_prefillSettingsOnBuild = false;
    // ★★ P4 Phase I（2026-10-26）：预览 sheet 的模型侧状态（与 m_settingsVisible
    //   同一条纪律——只活在控件上的显隐会被任何重建丢掉）。内容（lines/error）
    //   也在模型侧：OpenPreview 时读一次盘，重建按它重新投影，**重建不读盘**。
    bool m_previewOpen = false;
    enum class PreviewMode { File, Diff, JobTranscript };
    PreviewMode m_previewMode = PreviewMode::File;
    std::string m_previewJobId;
    bool m_previewJobRebuildDirty = false;
    int m_previewDiffTurn = 0;                    // Diff 模式当前选中回合（0 = 全部/最新活跃）
    std::string m_previewDiffPath;                // Diff 模式当前选中文件相对路径
    std::string m_previewDiffRawText;             // Diff 模式当前展示的原始 Unified Diff
    int m_pendingRollbackConfirmTurn = 0;         // 二次确认撤销的目标回合（0 = 未待确认）
    int m_pendingForceRollbackTurn = 0;           // 漂移后待强制覆盖的目标回合（0 = 无）
    bool m_changesCardDirty = false;              // tick 延迟重建变更文件卡（防派发栈 UAF）
    bool m_previewDiffRebuildDirty = false;       // tick 延迟重建 Diff 抽屉（防派发栈 UAF）
    std::string m_previewPath;                    // 打开时解析过的绝对路径（显示/复制用）
    std::vector<std::string> m_previewLines;      // 打开时一次读入的行（≤512KB 上限内）
    bool m_previewTruncated = false;              // 超 512KB ⇒ true（体内截断 notice）
    std::string m_previewError;                   // 非空 = 体内显示错误 notice（面板仍开）
    bool m_previewIsImage = false;
    ECDI::Image m_previewImage;
    int m_previewImageOrigW = 0;
    int m_previewImageOrigH = 0;
    std::unordered_map<std::string, ECDI::Image> m_thumbCache;
    const ECDI::Image* LoadCachedThumb(const std::string& relOrAbsPath, int maxW, int maxH);
    // ★★ 2026-10-30（浮层迁移，docs/overlay-migration-plan.md §3）：模态浮层的**所有权**
    //   归 harness，挂载点 = `Window::GetOverlayRoot()`（ECDI Phase 42）。
    //   ★ 为什么模态**不**走 `Window::ShowOverlay`：它移交所有权、`HideOverlay` 帧末销毁
    //     ⇒ 常驻句柄（`m_hud.settings*` 那 12 个，被 5 个探针读、被保存链写）会当场悬空。
    //     模态因此走「托管挂载」：挂 = `AddChild` 把所有权交给 overlayRoot；收 = `RemoveChild`
    //     拿回来。拿到的是同一套浮层根能力（越界不裁 / 不被布局挤 / 恒在顶层）。
    //   ★ **唯一真相就是这两个指针**：非空 ⇔ 未挂载（挂着时所有权在 overlayRoot）。
    //     不另设 bool —— 两处状态必然漂移（「视图状态只存在控件里」那条教训的同族）。
    //   ★ 正常路径**只挂不收**：关闭只是 `SetVisible(false)`（挂在树上但不可见 ⇒ 不绘制、
    //     不参与命中）。收回只在 `RebuildUi` 里做（那里要换新令牌重建它们），且不在派发栈上。
    std::unique_ptr<ECDI::Widget> m_settingsMaskOwned;
    std::unique_ptr<ECDI::Widget> m_settingsSheetOwned;
    std::unique_ptr<ECDI::Widget> m_previewMaskOwned;
    std::unique_ptr<ECDI::Widget> m_previewSheetOwned;
    // 注入 core 的 API key（env block 通道，规格 §8.5 D5）。
    // ★ 不"用完即清"：每个新会话（＋按钮/临时会话）都要再拉一个 core，
    //   env 注入是每次 spawn 都走同一条路。key 留在 GUI 进程内存属可接受形态
    //   （同一信任域，positioning §4）；纪律是**绝不**进日志/摘要/转录。
    std::string m_coreApiKey;
    // 应用配置（非秘密 + 凭据目标名引用；文件在 %APPDATA%，结构上无密钥字段）。
    AppConfig m_appConfig;
    // 提供商 id → key（凭据库的本次进程缓存；spawn 注入 env 用。绝不进日志/摘要）。
    std::map<std::string, std::string> m_providerKeys;
    bool m_modelListDirty = false;   // 检查器模型列表重建（tick 执行，同 m_sidebarDirty 族）
    // ★★ 2026-11-05：设置面板「切换编辑目标」后的两张列表重建（provider + model）。
    //   必须在 tick 里做：OnClick 回调里 RemoveChild 会在 Down/Up 之间摘掉被点击的
    //   Button 自己，ForgetSubtree 连清焦点/捕获/hover ⇒ 光标卡 SIZEWE、拖拽不跟手。
    bool m_settingsListDirty = false;
    int m_settingsTab = 0;                 // 0=连接与模型, 1=双模型编排, 2=MCP 服务
    bool m_orchListDirty = false;
    bool m_mcpListDirty = false;
    mcpcfg::McpScope m_mcpScope = mcpcfg::McpScope::Workspace;
    mcpcfg::McpConfigDoc m_mcpDoc;
    bool m_mcpFileExists = false;
    std::string m_mcpLoadError;
    std::string m_editingMcpName;
    std::string m_draftMcpTransport = "stdio";
    bool m_draftMcpDisabled = false;
    bool m_mcpImportOpen = false;
    bool m_draftOrchEnabled = false;
    std::string m_draftOrchApproval = "auto";
    std::string m_draftPlannerProvider;
    std::string m_draftPlannerModel;
    std::string m_draftExecutorProvider;
    std::string m_draftExecutorModel;
    std::string m_draftPlannerThinkingEffort;
    std::string m_draftExecutorThinkingEffort;
    // ★★ P4 H：模型浮窗开合（模型侧状态——重建后按它恢复，同 m_moreMenuOpen）。
    bool m_modelPopupOpen = false;
    bool m_thinkingPopupOpen = false;
    std::string m_thinkingPopupRole;        // "" = follow active phase; "planner" | "executor"
    bool m_thinkingPopupDirty = false;      // deferred rebuild in tick (safe outside OnClick stack)
    bool m_permissionPopupOpen = false;
    int m_lastThinkingChipMaxW = 0;
    std::string m_editingProviderId; // 设置面板当前编辑的提供商（空 = 新增）
    // ★★ v4 第三步（2026-10-27）：编辑目标那一家里**正在编辑的模型名**（空 = 新增模型）。
    //   为什么存名字不存下标：Save 会重建 models[]（表单值优先、其余保序），下标在保存
    //   前后不保证指同一个东西；名字既是用户可见的键，也是 models[] 的查找键。
    //   ★ 它同时是「保存时替换谁」的唯一依据——拿表单里的名字当依据的话，
    //     "把 A 改名成 B"会被实现成"留着 A 再加一个 B"（两个模型都活着）。
    std::string m_editingModelName;
    // ★★ §9.5（2026-10-27）：改识别名要用户确认一次（规格 9.5.3 第 1 步）。
    //   形态定为**面板内二次确认**（不是独立弹窗）：仓里没有通用 modal，为一个
    //   低频动作引入一套遮罩/焦点/ESC 机制，代价远大于收益；而「保存」按钮本来
    //   就在手上，第二击即确认。命中条件 = (旧 id, 新 id) 与上次完全相同 ⇒
    //   用户中途改了任一字段就重新问一遍（避免"确认过 A→B，却执行了 A→C"）。
    std::string m_pendingRenameFrom;
    std::string m_pendingRenameTo;
    // ★★ Step 4（2026-10-19）：整树重建待执行。
    //   与 `m_sidebarDirty` 完全同族、同一个理由：顶栏「主题」钮的回调跑在
    //   `Button::RaiseClick` 的栈上，而重建要 `root.RemoveChild` 掉**这个按钮自己**
    //   ⇒ 回调里同步重建 = 析构正在执行的对象。故回调只翻 `g_themeLight` + 置这个标志，
    //   真正的重建留到 `OnReplayTick` 首段（timer 回调不在派发栈上）。
    //   ★ 放在 `m_sidebarDirty` 处理**之后**、`if (!m_sess->source) return;` **之前**：
    //     主题切换不该被"活动会话没有 source"挡住（空会话也要能换主题）。
    bool m_uiRebuildPending = false;
    // ★★ Step 5（2026-10-19）：历史区待重建 / 待打开。
    //   与上面两个标志同族、同一理由：历史行的点击回调跑在派发栈上，而"打开"要
    //   新建会话 + 切会话（`SwitchToSession` → `RebuildTranscriptView` 会拆掉转录区
    //   全部行，侧栏列表也要重画）⇒ 回调里同步做就是析构正在执行的对象。
    //   ★ 与 `m_sidebarDirty` 分成两个标志，而不是一个：重建列表是**纯渲染**，
    //     打开文件是**真副作用**（读盘 + 抽干上千行）。混成一个标志就没法表达
    //     "只刷新列表、别打开任何东西"这个必要状态（探针的 list 相正是它）。
    bool m_historyDirty = false;
    std::filesystem::path m_historyOpenPending;    // 非空 ⇒ 下一 tick 打开它
    bool m_historyScanned = false;                 // 文件清单缓存过一次（避免每 tick 扫盘）
    std::vector<std::filesystem::path> m_historyFiles;
    int m_relayoutPulse = 0;                       // 折叠动画期间的补重排 tick 数（~33ms each）
    // ★★ 2026-11-04（用户裁决 A+C）：思考中 spinner 的相位节拍。
    //   每 `kSpinStepTicks` 个 tick 走一格 ⇒ 12 步一圈 ≈ 3×33ms×12 ≈ 1.2s。
    //   ★ 按 **tick 计数**而不是墙钟：本仓所有动画/流式节拍都以这个 33ms tick
    //     为唯一时基；按墙钟会在掉帧时一次跳好几格（看起来像"卡了一下"）。
    //   ★ 计数器是**全局**的而不是每股 spinner 一个：同屏多条思维链同时流式时
    //     它们同步转 —— 那是期望行为（同一轮思考），也省掉每行一个阈值。
    static constexpr int kSpinStepTicks = 3;
    int m_spinTick = 0;
    std::string m_focusedAgentId;
    int m_focusedAgentPulse = 0;                   // 定位高亮剩余 tick（非探针态倒计时熄灭）
    bool m_sidebarCompactVert = false;             // 左侧栏短窗口竖向紧凑态缓存
    bool m_summaryWritten = false;
    std::string m_backendName = "gdi";             // 实际运行的后端（GL 就绪检查后定；摘要用）
    bool m_liveUiDirty = false;
    bool m_foldDirty = false;
    bool m_liveStructuralDirty = false;
    std::chrono::steady_clock::time_point m_lastLiveUiFlush{};
    int m_lastInspW = -1;
    int m_lastInspH = -1;
    bool m_inspectorLayoutDirty = true;
    int m_lastModelChipMaxW = -1;
    std::string m_hudCachedTitle;
    std::string m_hudCachedRowChip;
    std::string m_hudCachedSessChip;
    std::string m_hudCachedModeChip;
    std::string m_hudCachedBackendChip;
    std::string m_hudCachedConvTitle;
    std::string m_hudCachedConvSub;
    std::string m_hudCachedWsPath;
    std::string m_hudCachedWsStatus;
    int m_hudCachedWsFontDev = -1;
    int m_hudCachedWsPickEnabled = -1;
    std::string m_hudCachedStateChip;
    int m_hudCachedStatusDotState = -1;
    std::string m_hudCachedSessCount;
    std::string m_hudCachedSessProgress;
    float m_hudCachedReplayProg = -1.0f;
    std::string m_hudCachedHealthSeq;
    int m_hudCachedHealthSeqGap = -1;
    std::string m_hudCachedHealthViol;
    std::string m_hudCachedHealthKind;
    int m_hudCachedHealthKindNz = -1;
    std::string m_hudCachedEvalPaints;
    std::string m_hudCachedProbeCmds;
    std::string m_hudCachedProbeExec;
    std::string m_hudCachedUsageIn;
    std::string m_hudCachedUsageOut;
    std::string m_hudCachedCtxPct;
    int m_hudCachedCtxPctLevel = -1;
    float m_hudCachedCtxFrac = -1.0f;
    float m_hudCachedInFrac = -1.0f;
    float m_hudCachedOutFrac = -1.0f;
    std::string m_hudCachedHistChip[3];
    std::string m_hudCachedHistWhat[3];
    std::string m_hudCachedStState;
    std::string m_hudCachedStMsgs;
    std::string m_hudCachedStTokens;
    std::string m_hudCachedStPaint;

    // ★ 2026-10-25（Stage 4）：探针状态整体搬到 `ProbeState.h`（103 个成员），本类只留一条入口。
    //   ⇒ 全仓 `grep -n "m_probeState\."` 就是**仪器状态接触面**的完整清单，
    //     `grep -v` 之后剩下的才是产品状态。这条边界以前只能靠人记。
    //   ★ 判据与「哪些没搬、为什么」写在 `ProbeState.h` 的头注里。
    //   ★ **别再把探针字段加回这个类**——加回去就等于把刚划清的边界重新搅浑。
    //   下面这些「为什么必须有这个探针」的注释**故意留在原处**：它们讲的是判据（行为），
    //   而实现那些判据的 `Run*Probe()` 就紧跟在后，注释跟函数在一起才对。
    ProbeState m_probeState;

    // ★★ REQ-04 探针读数（--state-probe）：每次 RefreshHud 观察到「与上次不同」的
    //   {send 使能, stop 使能, send 标题} 时记一行 ⇒ 摘要里是一份**状态翻转轨迹**。
    //   ★ 只在**变化时**记录（否则 30Hz 下会记几千行相同内容，摘要不可读）。
    //   ★ 与 core 的 `state` 并排输出 ⇒ 可逐行核对「state:X ⇒ 按钮使能应为 Y」。

    // ★★ REQ-04 边界探针（--hit-probe，2026-10-14）
    //   `--state-probe` 回答的是「使能位对不对」；本组回答的是「**禁用后点击到不到**」。
    //   两者是 REQ-04 的**两个不同断言**——前者为真**推不出**后者（命中门控是另一段代码，
    //   `Widget.cpp:188/195`），故必须单独取证。
    //   ★ 每条 = {场景, 坐标, 使能, 命中者是否==发送按钮, 命中者类型, 点击是否达}。

    void RunHitProbe();                       // 跑四组受控对照并写入 m_probeState.hitProbeLog
    void SynthesizeClickAt(int x, int y);     // 合成 Down+Up 走**真实**派发链
    static std::string WidgetKindName(const ECDI::Widget* w);

    // ★★ 协议 v2 §7 思维链折叠行为的机读取证（--reasoning-probe，2026-10-14）
    //   用户口径是**渲染行为**（默认收起 / 点击展开 / 箭头翻转），截图只能证明"像素长这样"，
    //   不能证明"点一下真的翻了、再点一下真的回去了"。故沿用 `--hit-probe` 的做法：
    //   合成点击走真实派发链，把**状态轨迹**写成机读读数。
    //   ★ 每条 = {阶段, 标题文本, 折叠体是否展开, 内容是否可见, 行高}。
    // ★ 跨 tick 推进的状态机（不能在一个 tick 内做完——见 RunReasoningProbe 注释）
    // ★★ 流式态标题必须在**建行时刻**抓，不能事后补（2026-10-14 用户裁决后重新需要）：
    //   标题现在**真的会变**（`▼ 思考中` → `▼ 已完成 · N tokens`），而 `--instant`
    //   在同一 tick 抽干整个夹具 ⇒ 事后回读**永远**是「已完成」，「思考中」采不到。
    //   ★ 与首版同一个坑（那次三条读数全一样），故这次保留该捕获点。
    void RunReasoningProbe();

    // ★★ Step 0c 重建探针（--rebuild-probe，2026-10-19）
    //   断言：**照模型重建视图 ⇒ 视图逐行不变**。为何必须机读：丢一条通知、错一位次序、
    //   丢一个展开态，在屏幕上都像"差不多"——肉眼不是量具。
    //   ★ 三组读数（每组一行快照 + 一次比对）：
    //     ① forward  —— 按 `timeline` 重建 ⇒ 判据 A == B（必须全等）；
    //     ② lexicographic —— **故意**按 `m_blocks`（id 字典序）重建的负对照 ⇒
    //        必须报出次序错（cot 42 / realistic 218 / scale 1998 / demo 0）。
    //        它证明本探针**看得出**顺序错，否则 ① 全等毫无意义。
    //     ③ noticeLoss —— 若模型只存块、不存通知，重建会丢几行（这一项用「模型里实际
    //        记下的通知条数」直接给出，说明第 ② 组之外**还有**一类损失，非零才证明
    //        通知进模型这件事是承重的）。
    // 重建前快照（一行一条，`\x1f` 分隔字段——比对用，不进摘要原文）
    // ★ 点击一次之后标题是否被清空（0c 顺手修的那个 bug 的**专属**读数）。
    //   它必须独立于重建比对：那个 bug 让重建前后标题**同为**空串，A == B 照样成立。
    // ★ 前置条件是否真的成立（展开样本数 / 已答样本数）。若都为 0，则 forward 全等
    //   **证明不了"状态被保住"**——那种全等只说明"两边都是空的"，探针是瞎的。
    // 快照 A 的「只含块行」投影（负对照的比对面——不含通知/问句，正是"只照块表重建"
    // 这个错误实现能产出的全部内容；故两者的差**只**来自次序）
    void RunRebuildProbe();
    // 把当前 `rows` 压成可比较的行快照（探针 A/B 两侧共用**同一个**量具）
    std::vector<std::string> SnapshotRows() const;
    size_t VerifyWidgetInvariants() const;
    static size_t DeadRowRefCount();
    static void ResetDeadRowRefCount();
    // 两侧快照逐字段比对（`before` 为准；长度差也计入 mismatches）
    RebuildProbeRec CompareRows(const char* phase,
                                const std::vector<std::string>& before,
                                const std::vector<std::string>& after,
                                bool blockOnly) const;

    // ★★ Step 0d 会话探针（--session-probe，2026-10-19）
    //   断言：**新建会话真的多出一个、能切走、切回来内容不丢**。
    //   为何必须机读：多会话最容易"看着能用其实没动"——新会话若共享了旧会话的模型，
    //   切过去还是满屏旧转录，肉眼分不出"建了个新的"和"根本没建"。
    //   ★ 轨迹（跨 tick 状态机，与 rebuild/hit 探针同款，避免在一个 tick 里做完）：
    //     ① baseline —— 记下当前会话数与行数；
    //     ② new      —— 触发 `NewSession()`，会话数必须 +1，新会话行数必须 == 0
    //                    （**负对照点**：若新会话不是空的，说明它抄了旧会话的模型）；
    //     ③ back     —— 切回会话 0，行数必须回到 baseline（**往返无损**）。
    //   ★ 只在**回放**模式跑：live 模式新建会话会真拉一个 core 子进程，
    //     探针不该在测量里制造真进程（仪器污染实验，条 57③）。
    void RunSessionProbe();

    // ★★ Step 1（2026-10-19）：侧栏列表的 A==B 探针。
    //   形状照抄 `RunSessionProbe`（同步跑完即 Exit，不跨 tick）——因为侧栏重建
    //   不涉及动画、不涉及折叠，没有"要等 400ms settle"的东西。
    //   ★ 唯一需要等待的是 `NewSession()`：回放模式下它会 `AddNoticeRow` + `Relayout`，
    //     但这些全是同步的，故整条探针可以一轮跑完。
    void RunSidebarProbe();
    // ★★ 2026-11-07：sidebar 探针 live 臂（HUD 脏位门 + TIMER-STARVATION 回归牙）。
    //   多拍状态机，tick 推进点在 AppStream.cpp live 分支；实现与判据见 ProbeSidebar.cpp。
    void RunSidebarProbeLive();

    // ★★ Step 3（2026-10-19）：ask 答案内容（`answer`）进模型的取证。
    //   形状同 `RunSessionProbe`：同步跑完即 Exit，不需要跨 tick（无动画参与）。
    void RunAnswerProbe();

    // ★★ Step 4 / 0e（2026-10-19）：整树重建 + 运行期主题切换的取证（--theme-probe）。
    //   ★ 本探针与前面五个**形状不同**：那些探针测的是"局部重建"，
    //     而这里要测的是"整棵树被拆掉再长出来之后，**所有**用户可见状态还在不在"。
    //     故它的比对面不是行快照，而是**四路并联**：
    //       ① 侧栏列表（`SnapshotSessionList` —— 行数/标签/选中态/几何）；
    //       ② 转录区（`SnapshotRows` —— 行数/展开态/已答/答案/标题/文本）；
    //       ③ 输入框文本（`m_promptBar->input()->GetText()`）；
    //       ④ 状态标记（活动会话下标 / 会话数 / 侧栏可见性 / 主题是否浅色）。
    //     ★ 少任何一路，"重建后状态没丢"这句话就只覆盖了一部分树。
    //   ★ **评估读数不进比对面，它是独立断言**：`paints` 必须**恰好等于**重建前的值。
    //     相等才是对的——重建期间不该有任何重绘（拆树不画、建树不画、只有末尾
    //     `RequestRepaint` 那一帧才画）。若变小 ⇒ 计数器被清零（`SeedCounters` 没接）；
    //     若变大 ⇒ 有东西在测量窗口里偷偷重绘了（比如折叠动画、或 HUD 每 tick 刷）。

    // ★ 整树重建的比对面：一次 snapshot 抓齐四路。结构独立于 `ThemeProbeRec`，
    //   因为 baseline 与每次重建后都要抓，且**同一个量具**两侧共用。
    UiSnapshot SnapshotUi() const;
    // 返回四路比对的合并结果；`firstDivergence` 带**路名前缀**
    //（`sidebar:` / `transcript:` / `input:` / `state:`），失败时一眼看出断在哪。
    SidebarCompare CompareUi(const UiSnapshot& before, const UiSnapshot& after) const;

    // ★ 跨 tick 状态机（与 `m_probeState.rebuildProbeStep` 同款）：`toggle` 相必须走真实点击，
    //   而点击回调只置 `m_uiRebuildPending`，真正的重建发生在**下一个 tick 的开头**
    //   ⇒ 探针不能在一步里做完，必须等重建真的落地再读数。

    // ★ 整树重建的累计计数。**只在 `--theme-probe` 打开时进摘要**（默认 false ⇒
    //   摘要逐字节不变，这是本仓铁律）。计数放在成员而不是 `ThemeProbeRec` 里，
    //   因为 `rebuild` 相要读"重建前后两次"的值。
    size_t m_uiRebuilds = 0;

    // ★★ Step 5（2026-10-19）：打开历史会话的取证（--history-probe）。
    //   形状同 `RunThemeProbe`（跨 tick）：`open` 相要点真实的历史行按钮，
    //   而打开被延迟到下一个 tick（派发栈 UAF），故不能在一步里做完。
    void RunHistoryProbe();
    // 探针专用：直接回放某个文件到末尾并返回读数（**不**动活动会话）。
    //   ★ 用临时 `ReplaySource` + `Transcript`，与 GUI 的消费路径同源——
    //     这是 `content` 相"两条独立路径喂同一文件、读数必须一致"的一半。
    //   ★ 另一半是打开后的活动会话读数：两者都用 `Transcript::OnLine` 消费，
    //     若"打开"这条路径偷偷漏行/重放行，此处立刻不等。
    ReplayDigest DigestReplayFile(const std::filesystem::path& file) const;
    // 跨 tick 状态机的步号与下次允许时刻（同 `RunThemeProbe` 的形状）。
    // 探针点的那一行（记住**文件路径**而不是控件指针：打开后整棵侧栏会被重建）。
    // 探针自己算出的真值（`content` 相的双路比对用）：

    // ★ 当前帧的 §7 读数（snap 时拷入 rec；只用于探针）

    // ★★ 2026-10-21：中栏头 `↗`/`···` 的取证（--menu-probe）。
    //   形状照抄 `RunSidebarProbe`：同步跑完即 Exit（无动画、无跨 tick 等待）。
    void RunMenuProbe();
    // 探针写入的临时文件（收尾会删掉：夹具目录/仓库保持零改动）
    // ★★ 2026-10-21：窗口拉伸探针（--resize-probe）。形状同 `RunMenuProbe`：
    //   同步跑完即 Exit。★ 它**会真的改窗口尺寸**（`SetBounds`），因此必须在
    //   `--out` 落盘之前跑完，且跑完要恢复原尺寸——否则摘要里的 paints/frames
    //   会带上探针自己制造的重排成本。
    void RunResizeProbe();
    // 探针用：把窗口设成给定客户区尺寸（走真正的平台 `SetBounds`）。
    //   ★ 用它而不是直接 `root.SetSize`：后者绕过了 `Window::OnResized`，
    //     会把"事件真的到达了吗"这个命题整个跳过（同"合成点击 vs 直接调函数"）。
    void ProbeResizeClient(int width, int height);
    // ★★ 2026-10-21：窗口缩放的**下限**（客户区，DIP）。
    //   为什么要有：用户可以直接把窗口拖到很小。实测（`.scratch/scan_min_size.py`
    //   逐档扫 + `bound-880.png` / `bound-860.png` 两张截图）：
    //     · 860 宽 —— 中栏头第三个钮 `···` **被裁掉**（中栏 430 < 头部需要的 444）；
    //     · 880 宽 —— 三个钮都在，一切正常。
    //   ⇒ 下限不是"拍脑袋的舒适值"，是从**控件的固定尺寸**反推出来的：
    //       中栏头 = padding 14×2 + 标题 300 + 三个钮 28×3 + 间隙 8×4 = **444**
    //       两翼   = 侧栏 200 + 检查器 230                              = **430**
    //       客户区最小宽 = 444 + 430 = **874**（取整 880，留 6px 余量）
    //   高度同理：顶栏 36 + 会话头 62 + composer 92 + 状态栏 26 = **216** 固定，
    //   转录视口至少留 240（约 5 行）⇒ 客户区最小高 = **456**（取整 460）。
    //
    //   ★★ 2026-10-23（ECDI REQ-13 落地）：**下限由框架落实**，本仓不再自己夹。
    //     · 登记点：`App.cpp` 建窗处 `win.SetMinimumSize(kMinClientW, kMinClientH)`；
    //     · 机制（框架侧）：`WM_GETMINMAXINFO` 的 `ptMinTrackSize` +
    //       `WM_WINDOWPOSCHANGING` 的 `cx/cy` 夹，两者都在**应用尺寸之前**生效
    //       ⇒ 原生拖拽与程序化 `SetBounds` 都被拦住，且**没有回弹**；
    //     · 客户区↔整窗的换算也归框架（`SetMinimumSize` 收的是客户区 DIP，
    //       与 `GetClientSize` 同口径）——本仓原来自己补边框差值的那段已删。
    //   ★ 为什么删掉自夹而**不是**留作双保险：两处都夹 ⇒ 任何一侧失效都会被
    //     另一侧掩盖（`max()` 让"框架没拦住"看起来像"我们在工作"）。单点责任
    //     才可证伪，负对照见 `RunResizeProbe` ⑥（临时清零下限 ⇒ 请求必须真的落下去）。
    //   ★ 常量留在本仓是对的：下限值来自**本仓控件**的固定尺寸，不是框架的知识。
    static constexpr int kMinClientW = 880;
    static constexpr int kMinClientH = 460;

    // ★★ 2026-10-21：`Hud` 覆盖自检的状态（见 `HudTouch` 的声明注释）。
    //   `m_probeState.hudAudit` 默认 **false**：默认零开销、零行为变化（本仓铁律）。
    //   探针打开它之后，`RefreshHud` 里每个读取点登记一次字段名；
    //   收尾时把"登记过、但建树时从未赋值"的字段名报出来。

    // ★★ 2026-10-21：HUD 覆盖探针（--hud-probe）。同步跑完即 Exit。
    void RunHudProbe();

    // ★★ P3.5（--settings-probe）：设置面板 + 凭据/配置/env 注入判据。
    //   相位：first-run 可见 / save（配置+凭据+key 不进配置文件）/
    //   session-live（保存后 live 会话拿到 hello）/ env-check（显式 env block
    //   真把变量带给子进程，用 cmd.exe /c set 直接取证）/ cleanup。

    void RunEnterProbe();
    // 合成一次真实按键：走 `Application::OnEvent`，与系统消息到达后同源。
    //   ★ 与 `SynthesizeClickAt` 同一纪律：不直接调 `PromptBar::Submit()`，
    //     否则"事件真的派给了输入框吗"这个命题被整个绕过。
    void SynthesizeKey(ECDI::KeyCode code, bool shift = false,
                       ECDI::KeyModifier extra = ECDI::KeyModifier::None);

    // ★★ 2026-10-21：输入框自动长高探针（--grow-probe）。
    //
    //   【它要证明什么】`PromptBar::DesiredInputHeight` 那套组合实现**真的接到了事件链上**，
    //   而不是"函数算得对、但没人调用它"（本仓 0c 记下的那个家族：
    //   函数对、按钮没接线）。故每一相都用 `SynthesizeKey` 打**真按键**，
    //   绝不直接调 `SyncInputHeight()`——直接调会把"文本变化真的会触发长高吗"整个绕过。
    //
    //   【为什么必须有一相盯"缩回去"】最容易踩的陷阱是用
    //   `GetMaxScrollOffset() + GetTextAreaHeight()` 当内容高：那个式子带 `max(0, ...)`，
    //   **不溢出时恒等于视口高** ⇒ 框只会变高、永远缩不回来（删掉换行也不变矮）。
    //   这种实现在"长高"相里是**全绿**的，只有在"变矮"相才会红。故 `shrink` 相不是补充，
    //   它是这个功能唯一的负对照方向。
    void RunGrowProbe();

    // ★★ REQ-14（--valign-probe，2026-10-27）：单行 TextBox 垂直居中判据。
    //   形状同 RunGrowProbe：settle 后同步跑完即 Exit。读回仪器 = 公开的
    //   GetCaretClientGeometry()（行箱 Y 原点，Phase 37 △8 同源）；判据见
    //   RunValignProbe 头注与 ValignProbeRec。
    void RunValignProbe();

    // ★★ P4 Phase A（--jump-probe，2026-10-25）：「跳到最新」按钮判据。
    //   形状同 RunGrowProbe：同步跑完即 Exit。
    //   ★ 判据（每条都能变红；不假设"加载完=贴底"——instant 大夹具填满时
    //     FollowTailIfPinned 判非 pinned 不跟随，属既有行为）：
    //     · initial-consistency —— 显隐 == 离开贴底带（不变量，任何初始态）；
    //     · after-click-tail —— 点击 ⇒ offset==max ∧ 隐藏；
    //     · after-wheel-up —— 合成两次上滚（80px > 60 阈值）⇒ 可见 ∧ 离开贴底带
    //       （负对照：滚轮没滚则"可见"是常显假绿）；
    //     · after-click-again —— 再点 ⇒ 回底 ∧ 隐藏（往返闭环）。
    //     · skipped-short-fixture —— 内容装不满视口时如实记跳过（matched=false，
    //       由跑批判据豁免；不许静默绿）。
    void RunJumpProbe();
    // 脏检查缓存：上次刷新时的 offset（DirtyRefreshJumpButton 用）。
    int m_jumpLastOffsetY = -1;

    struct ModelPopupEntry {
        ECDI::Button* btn = nullptr;
        std::string providerId;
        std::string modelName;
        bool isDup = false;
        bool isOrchestrator = false;
    };
    std::vector<ModelPopupEntry> m_modelPopupEntries;
    int m_modelPopupSelIdx = -1;

    // ★★ P4 Phase B（--key-probe，2026-10-25）：全局快捷键判据。
    //   形状同 RunJumpProbe：同步跑完即 Exit。
    //   ★ 判据（每条都能变红）：
    //     · ctrl-b（focused/unfocused 两态）—— 模型位翻转 ∧ 控件 IsVisible 跟随
    //       （A==B）∧ 再按翻回（往返）；
    //     · ctrl-comma / esc-settings —— Ctrl+, 开设置 ⇒ A==B；Esc ⇒ 关（A==B）；
    //     · esc-priority —— 设置+菜单同开 ⇒ 第一次 Esc 只关设置（优先级取证，
    //       负对照：若 Esc 无分层，这一相读数区分不出"全关了"）⇒ 第二次关菜单；
    //     · ctrl-n —— 会话数 +1；
    //     · passthrough —— 焦点在输入框合成 Backspace ⇒ 文本真的少一字符
    //       （负对照：拦截器若吞掉未列键，编辑路径必红）。
    void RunKeyProbe();

    // ★★ P4 Phase C（--empty-probe，2026-10-25）：空状态引导判据。
    //   同一开关按会话形态分流：回放模式只做负对照（加载/Ctrl+N 后不得出现），
    //   firstRun 空壳会话做正对照（关设置 ⇒ 引导出现 + 「打开设置」接线 + notice 拆除）。
    //   ★ 判据：
    //     · replay-loaded / after-new-session —— 引导不存在（负对照；Ctrl+N 的
    //       空会话带 notice ⇒ 按方案「notice 到达即拆」语义也不得出现）；
    //     · firstrun-open —— 首启设置面板开 ∧ 引导已建（可见性由 scroll 决定）；
    //     · closed-settings —— Ctrl+, 关设置 ⇒ scroll 可见 ∧ 引导可见；
    //     · click-reopens —— 合成点击引导上的「打开设置」⇒ 设置重开（接线判据）；
    //     · dismiss-on-notice —— AddNoticeRow（notice 渲染唯一入口；合成协议
    //       notice 需要真 core，firstRun 场景没有）⇒ 引导被拆。
    void RunEmptyProbe();
    // ★★ P4：click-reopens 相的命中者回读（「点不到」的取证读数）。
    // ★★ P4 E：tooltip 延迟态（定时器在飞 = armed；到点显示）。
    const ECDI::Widget* m_tooltipAnchor = nullptr;   // 待显示锚点（TipButton）
    std::string m_tooltipPending;                    // 待显示文案

    // ★★ P4 Phase H（--model-probe，2026-10-25）：模型浮窗 + 用量判据。
    //   回放形态（cot：hello.context=128000 ⇒ 分母上屏走 v4 逐轮覆盖分母）：
    //     · ctx-denominator —— 右栏 ctxPct 文本非 "—"（分母真的上了屏）；
    //     · chip-text —— 顶栏 chip 含 `▾`（接线判据）；
    //     · ctrl-m / esc —— Ctrl+M 开浮窗（可见）⇒ Esc 关（优先级：设置 > 浮窗 > 菜单）；
    //     · search-filter —— 搜索框 SetText 后列表行数变少（负对照：清空恢复）；
    //     · click-row —— 合成点击一行 ⇒ 浮窗关 ∧ 「不是 live」notice（回放会话
    //       writer==null，RequestModelSwitch 如实拒绝——排队语义由 settings-probe
    //       的 switch-ok 相在 live 下验证）。
    void RunModelProbe();

    // ★★ P4 Phase G（--select-probe）：选中复制判据。形状同 RunJumpProbe。
    void RunSelectProbe();
    void RunTableProbe();
    // ★★ 2026-11-08（富内容 B+）：块级全套解析判据（纯函数，不依赖窗口/夹具）。
    void RunMdProbe();
    void RunCopyProbe();
    // ★★ 2026-11-10（富内容 §C）：文件导入与探针（实现全在 AppImport.cpp）。
    void HandleImportFile();
    bool StageImageFromPath(const std::filesystem::path& srcPath);
    bool StageClipboardImageBgra(const uint8_t* bgra, int w, int h);
    bool HandleClipboardPaste();
    void RunImportProbe();
    void AppendImportProbeSummary(std::string& json);
    void RunImageProbe();
    void AppendImageProbeSummary(std::string& json);
    // ★★ 协议 v5（2026-11-04）：右栏「代理」卡（实现全在 `AppAgents.cpp`）。
    //   `BuildAgentCard` 由 `BuildInspector` 末尾一行调用；`RebuildAgentList`
    //   在每次 `agent` 生命周期消息到达时重建列表（代理数是动态的）。
    void BuildAgentCard(ECDI::Widget& insp, int rowH);
    void RebuildAgentList();
    void RebuildAgentTabBar();
    void RefreshAgentTabStyles();
    void SelectAgentTab(const std::string& agentId);
    void CloseAgentTab(const std::string& agentId);
    void SyncAgentTaskBanner(int canvasX, int innerW, int& y);
    bool IsRowHiddenByAgentTab(const RowRec& r) const;
    // ★★ 2026-11-06：右栏「MCP」卡与副标（实现全在 `AppMcp.cpp`）。
    //   状态来源：`hello.mcp`（启动快照）+ `t:"mcp"`（运行期权威覆盖，2026-11-07
    //   §3.14）——两者以最近一次收到的为准；空载荷 ⇒ `RebuildMcpCard` 隐藏卡片、
    //   `McpStatusText` 返回空串（副标不拼 MCP 段）。
    void BuildMcpCard(ECDI::Widget& insp, int rowH);
    void RebuildMcpCard();
    std::string McpStatusText() const;

    struct FileChangeSummary {
        std::string path;
        int added = 0;
        int removed = 0;
        int edits = 0;
        int latestTurn = 0;
        std::string status;
    };
    std::vector<FileChangeSummary> CollectSessionFileChanges() const;
    void BuildChangesCard(ECDI::Widget& insp, int rowH);
    void RebuildChangesCard();
    bool OpenDiffPreview(const std::string& targetPath = "", int targetTurn = 0);
    void RequestCheckpointRollback(int turn, bool force = false);
    void HandleCheckpointMessage(const json::Value& msg);
    std::string SynthesizeFallbackDiff(const std::string& targetPath) const;
    static std::string LangFromFilePath(const std::string& path);
    static std::vector<ECDI::TextSpan> BuildDiffLineSpans(
        const std::string& displayPrefix, const std::string& rawDiffLine,
        const std::string& lang, const CodeSyntaxPalette& pal,
        const ECDI::Color& plusCol, const ECDI::Color& minusCol,
        const ECDI::Color& hunkCol, const ECDI::Color& mutedCol,
        bool probeContrast);
    void RunCheckpointProbe();
    void AppendCheckpointProbeSummary(std::string& json);
    void AppendOrchestratorArgs(std::string& args) const;
    void SetSettingsTab(int tab);
    void OpenSettingsPanelOnTab(int tab);
    void ApplySettingsTab();
    void LoadMcpDraftForScope(mcpcfg::McpScope scope);
    std::filesystem::path ActiveMcpScopePath(std::string* outUnavailableReason = nullptr) const;
    void RefreshMcpControls();
    void RebuildSettingsMcpList();
    void FillMcpFormFromEntry(const mcpcfg::McpServerEntry& entry, const std::string& editingName);
    void ClearMcpForm();
    void ApplyMcpPreset(const std::string& presetId);
    void OnMcpSave();
    void OnMcpImportApply();
    void ToggleMcpServerDisabled(const std::string& name);
    void DeleteMcpServer(const std::string& name);
    void RequestMcpReload();
    void SendMcpReload();
    void SendPendingMcpReloadIfIdle();
    void RunMcpMgrProbe();
    void AppendMcpMgrProbeSummary(std::string& json);
    void SyncOrchDraftFromConfig();
    void RefreshOrchControls();
    void RebuildSettingsOrchModelList();
    void OnOrchestratorSave();
    bool ResolveCoreLaunchConfig(std::string& outArgs, std::string& outApiKey,
                                 std::string& outDisplayModel,
                                 std::string* outInitProvId = nullptr,
                                 std::string* outInitModel = nullptr) const;
    void RunOrchestratorProbe();
    void AppendOrchestratorProbeSummary(std::string& json);
    // ★ 2026-11-07（§3.14）：把承载 MCP 状态字段的对象（hello 的 `mcp` 子对象，
    //   或 t:"mcp" 消息本体）解析进 `m_sess->mcp`（has=true）。字段集与 §3.1 一致。
    void ApplyMcpStatusObject(const json::Value& m);
    // ★★ 2026-11-06：MCP 产品面可见性（--mcp-probe）。判据与负对照见 ProbeMcp.cpp 头注。
    void RunMcpProbe();
    // ★★ 2026-11-06：开发者模式与用户模式分流判据（--mode-probe）。见 ProbeMode.cpp。
    // ★ 2026-12-05：待办清单探针（可见行数 / 标题 / 合并语义 / 重建稳定性）
    void RunTodoProbe();
    void AppendTodoProbeSummary(std::string& json);
    void MarkClarifyAnswered(RowRec& rec, const std::string& choice,
                             const std::vector<std::string>& choices,
                             const std::string& text);
    void ApplyClarifyAnsweredLook(RowRec& rec, const TimelineEntry& entry);
    void RunClarifyProbe();
    void AppendClarifyProbeSummary(std::string& json);
    void RunPlanProbe();
    void AppendPlanProbeSummary(std::string& json);
    static std::vector<AskOption> ParseAskOptions(const json::Value& msg);
    static std::string FormatClarifySummary(const TimelineEntry& entry);
    // ★ v7：权限模式探针（cap 门控 + 确认 → 控件文案）
    void RunPermissionProbe();
    void AppendPermissionProbeSummary(std::string& json);
    void RunModeProbe();
    void AppendModeProbeSummary(std::string& json);
    // 已 start 且未 end 的子代理数（顶栏胶囊的「N代理」与卡片的"进行中"同源）。
    size_t ActiveAgentCount() const;
    // 已 start 且未 end 的后台作业数（顶栏状态胶囊的「N后台」读数来源）。
    size_t ActiveJobCount() const;
    size_t ActiveTimerCount() const;
    bool OpenJobTranscript(const std::string& jobId);
    void HandleTimerMessage(const json::Value& msg);
    void RequestTimerCancel(const std::string& timerId);
    void RequestJobKill(const std::string& jobId);
    void BuildBackgroundCard(ECDI::Widget& insp, int rowH);
    void RebuildBackgroundCard();

    struct SessionBusyInfo {
        std::string label;
        size_t runningJobs = 0;
        size_t pendingTimers = 0;
        size_t runningAgents = 0;
        bool waitingAsk = false;
        bool streamingOrThinking = false;
        bool IsBusy() const {
            return runningJobs > 0 || pendingTimers > 0 || runningAgents > 0 ||
                   waitingAsk || streamingOrThinking;
        }
        std::string Summary() const;
    };
    enum class CloseConfirmKind { None, Window, Session };
    SessionBusyInfo DescribeSessionBusy(const Session& s) const;
    std::vector<SessionBusyInfo> CollectBusySessions() const;
    std::unique_ptr<ECDI::Widget> BuildCloseConfirmSheet();
    void OpenCloseConfirmOverlay(CloseConfirmKind kind, Session* target);
    void CloseCloseConfirmOverlay();
    void LayoutCloseConfirmOverlay();
    void ConfirmForceClose();

    bool m_closeConfirmOpen = false;
    bool m_forceCloseConfirmed = false;
    CloseConfirmKind m_closeConfirmKind = CloseConfirmKind::None;
    Session* m_closeConfirmTargetSession = nullptr;
    std::unique_ptr<ECDI::Widget> m_closeConfirmMaskOwned;
    std::unique_ptr<ECDI::Widget> m_closeConfirmSheetOwned;
    // 把转录滚到某个子代理的第一行（`agentId` 空 = 不做任何事）。
    void FocusAgent(const std::string& agentId);
    // 高亮指定子代理的第一条可见行及其连续归属竖线（点击右栏代理卡跳转时触发）。
    void ApplyFocusedAgentHighlight();
    void ClearFocusedAgentHighlight();
    // ★★ 协议 v5（2026-11-04）：子代理缩进/生命周期。判据与负对照见 ProbeAgents.cpp 头注。
    void RunAgentProbe();
    // ★★ 协议 v5（2026-11-05）：ask 提案卡。判据与负对照见 ProbeProposal.cpp 头注。
    void RunProposalProbe();
    // ★★ 协议 v6（2026-11-05）：后台作业卡片。判据与负对照见 ProbeJob.cpp 头注。
    void RunJobProbe();
    void RunTimerProbe();
    void RunCloseGuardProbe();
    // ★★ 2026-11-06：回合级折叠判据（ProbeFold.cpp）。含展开↔折叠往返，
    //   故会触发一次整表重建——只在探针调用，不在任何热路径上。
    void RunFoldProbe();
    // 侧栏/模型侧：当前可见的过程行条数（ProbeFold 往返判据用）。
    size_t CountVisibleProcRows() const;
    // job 消息的唯一入口（RouteLastMessage 调）：更新 jobsByCall / jobCalls，
    // 再把状态写到对应工具行。**不发协议消息、不建行、不动 timeline**。
    void HandleJobMessage(const json::Value& msg);
    // 把 jobsByCall[callId] 渲染到该 call 的工具行（标题 + 折叠体尾部）。
    // 行/块不存在时静默返回（回放早期消息、坏行都走这条，不编造卡片）。
    void ApplyJobToRow(RowRec& row, const std::string& callId);
    // 工具行标题的唯一出口：ToolTitle + 可选的后台状态后缀。
    // 增量（block_end / 折叠切换）与重建（MaterializeOne）都必须走它，否则
    // 重建后标题少一段——探针 A/B 会当场抓住。
    std::string ToolTitleWithJob(const Block& block) const;
    void AppendTableProbeSummary(std::string& json);
    // ★★ 2026-11-08（富内容 B+）：md 探针结果输出。
    void AppendMdProbeSummary(std::string& json);

    // ★★ P4（--delprov-probe）：删除所选判据。三路：
    //   dedup-load（同 id 8 份 ⇒ Load 去重剩 1）/ delete-one（2 家删所选剩 1，
    //   逐实例语义）/ keep-last（仅 1 家时拒绝删除且不崩）。
    void RunDelProvProbe();

    // ── ★★ REQ-03 探针读数（只在 `--async-probe` 下累加）────────────────
    //  ★ 口径：`m_probeState.apBlockedUs` 只统计**带超时**的那次等待（`NextWithin(..., 8)`），
    //    也就是 UI 线程真正挂在条件变量上的时间。这正是「拉」的代价，也是
    //    「推」要消掉的东西。★ 不统计 `timeoutMs == 0` 的调用——那不等，不是代价。
    // 安装唤醒时**值捕获**的 Application 指针（见 `InstallWakeHandler` 的注释）。
    void InstallWakeHandlers();
    void InstallWakeHandler(Session& session);
    // 唯一 drain 点（tick 兜底与唤醒回调共用；`fromWake` 只影响探针分类）。
    void DrainActiveLive(bool fromWake);
    // core 退出（EOF / bye 收尾）的统一处置——「拉」与「推」两条路径共用一份，
    // 否则两份迟早漂移（而这类漂移不会有任何读数报出来）。
    void MarkLiveEof();

    // 评估读数（每 tick 缓存一份——窗口销毁后 CountingPanel 不可再读）
    size_t m_evalPaints = 0;
    size_t m_evalFrames = 0;
    uint64_t m_evalMaxUs = 0;
    uint64_t m_evalSumUs = 0;
    uint64_t m_evalLastUs = 0;
    size_t m_invalidations = 0;                    // 应用侧 Invalidate() 调用数（§6.2）
    // PaintProbe 读数（--cull-probe 时有效）
    uint64_t m_evalMaxExecUs = 0;                  // 后端执行端帧时（BeginFrame..EndFrame）
    uint64_t m_evalAvgExecUs = 0;
    size_t m_evalMeasureCalls = 0;                 // MeasureProbe 读数（文本测量成本）
    uint64_t m_evalMeasureTotalUs = 0;
    uint64_t m_evalMeasureMaxUs = 0;
    // ★ 0d：`m_timedAnchor` 已下沉到 `Session::timedAnchor`（逐会话）——窗口级不再需要它。
};
