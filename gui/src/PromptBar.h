#pragma once
// 底部输入行（hi-fi .composer：输入框 + 提示行 + 发送/停止；已收进中栏）。
// v1 仅 UI：点击只记录并请求重绘，不产生 gui→core 消息。
// ★ ECDI TextBox 多行/滚动已随 Phase 8.5.2 落地——v1 Composer 形态仍取单行
//   （聊天惯例：回车发送）。
//   ★★ 2026-10-21 兑现：**Enter 发送 / Shift+Enter 换行**已落地（见 `ComposerBox`）。
//     此前 `LayoutChildren` 里那句注释是诚实的：*"Keep the editor single-line until
//     Enter/newline behavior is implemented explicitly"* —— 现在它被实现了，
//     注释也一并改掉，不留"说没做、其实做了"的旧话。
// ★ 输入框深底时自画光标不可见（ECDI TextBox.cpp:1338 光标硬编码黑）——
//   caretColor 样式化落地前输入框保持浅底"浅井"。
// 子控件所有权归 Widget 树（AddChild 转移），成员只存非拥有指针。

#include "ECDI/Core/Font.h"
#include "ECDI/Core/Image.h"
#include "ECDI/Render/PaintContext.h"
#include "ECDI/Widget/Button.h"
#include "ECDI/Widget/Label.h"
#include "ECDI/Widget/Panel.h"
#include "ECDI/Widget/TextBox.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

/// 暂存附件信息（富内容 §C：文件导入）
struct StagedAttachment {
    std::string displayName;      // 原始文件名，如 "data.csv"
    std::string relativePath;     // 工作区相对路径，如 ".ecdi/imports/data-20261110-160129.csv"
    long long   fileSizeBytes = 0;
};

/// 暂存图片附件信息（多模态截图/图片输入）
struct StagedImage {
    std::string displayName;
    std::string relativePath;
    long long   fileSizeBytes = 0;
    int         width = 0;
    int         height = 0;
    ECDI::Image thumb;            // 已缩放至 <=96x96 的 32bpp premultiplied BGRA 缩略图
};

namespace uikit {
class TipButton;
}

class PromptBar : public ECDI::Panel {
public:
    using Action = std::function<void(const std::string&)>;
    using SendExAction = std::function<void(const std::string&, const std::vector<std::string>&)>;
    using PasteImageAction = std::function<bool()>;
    using ContinueAction = std::function<void()>;
    using ImportAction = std::function<void()>;
    using ImportTipFn = std::function<void(uikit::TipButton*)>;

    static constexpr size_t kMaxStagedImages = 4;

    PromptBar();
    ~PromptBar() override { *m_alive = false; }

    void SetOnSend(Action action) { m_onSend = std::move(action); m_onSendEx = nullptr; }
    void SetOnSendEx(SendExAction action) { m_onSendEx = std::move(action); }
    void SetOnPasteImage(PasteImageAction action) { m_onPasteImage = std::move(action); }
    void SetOnStop(Action action) { m_onStop = std::move(action); }
    void SetOnContinue(ContinueAction action) { m_onContinue = std::move(action); }
    void SetOnImport(ImportAction action) { m_onImport = std::move(action); }
    void SetOnImportTip(ImportTipFn onEnter, ImportTipFn onLeave) {
        m_onImportEnter = std::move(onEnter);
        m_onImportLeave = std::move(onLeave);
    }

    ECDI::TextBox* input() const { return m_input; }
    static ECDI::Font InputFont();
    void SetPlaceholder(const std::string& text);
    [[nodiscard]] std::string placeholder() const;
    ECDI::Label* hintLabel() const { return m_hint; }
    // ★ v7（协议 §3.15）：权限档位控件（非拥有）。cap 缺失时整件隐藏。
    ECDI::Button* permissionButton() const { return m_permBtn; }
    void SetPermissionIndicator(bool visible, const std::string& mode);
    void SetOnPermissionToggle(std::function<void()> fn) { m_onPermissionToggle = std::move(fn); }
    void TriggerPermissionToggle() { if (m_onPermissionToggle) m_onPermissionToggle(); }
    ECDI::Button* continueButton() const { return m_continue; }
    ECDI::Button* importButton() const { return m_import; }
    ECDI::Panel* chipPanel() const { return m_chipPanel; }
    ECDI::Button* chipRemoveButton() const { return m_chipRemoveBtn; }
    ECDI::Panel* imageStripPanel() const { return m_imageStripPanel; }

    // ── 附件胶囊接口（富内容 §C）────────────────────────────────
    void SetAttachment(const std::string& displayName, const std::string& relativePath, long long sizeBytes);
    void ClearAttachment();
    [[nodiscard]] bool HasAttachment() const { return m_attachment.has_value(); }
    [[nodiscard]] const std::optional<StagedAttachment>& GetAttachment() const { return m_attachment; }

    // ── 图片缩略图条接口（多模态输入）────────────────────────────
    bool AddImageAttachment(StagedImage img);
    void RemoveImageAttachment(size_t index);
    void ClearImageAttachments();
    [[nodiscard]] bool HasImageAttachments() const { return !m_images.empty(); }
    [[nodiscard]] const std::vector<StagedImage>& GetImageAttachments() const { return m_images; }
    bool TryPasteFromClipboard();

    // ★★ 2026-12-02（用户反馈「输入框撑满中栏难看」）：卡片宽度上限 = **转录版心宽**。
    //   为什么要有这一条：转录正文有分级 max-width 模型（`TranscriptLayoutWidth()`：
    //   窄窗占满 / 中段 72% 渐宽 / 宽屏钉 1080 并居中），而 Composer 卡片此前是
    //   `GetWidth() - 24` ——**两把尺子**。窄窗口下侥幸接近，窗口一宽就出现
    //   「正文居中留白、输入框横撑到栏边」的错位。订阅版心后两处同宽。
    //   ★ 0 = 不设上限（占满栏宽减两侧留白），窄窗口下即此档，行为与改前逐位相同。
    void SetMaxCardWidth(int w);
    [[nodiscard]] int MaxCardWidth() const { return m_maxCardWidth; }

    // 卡片几何（**栏内坐标**，不含窗口偏移）。OnPaint / LayoutChildren / 探针共用一处，
    //   ★ 改前 OnPaint 与 LayoutChildren 各写一遍 padX=12 / cardY=+4 / cardH=H-8，
    //     两份算式必然漂移（`REQ-14` 那轮就是靠截图才看出 6 vs 9 的差）。
    [[nodiscard]] ECDI::Rect CardRect() const;

    void SetReadOnlyMode(bool readOnly);
    [[nodiscard]] bool IsReadOnlyMode() const { return m_isReadOnly; }

    // ★ REQ-04（2026-10-13）：暴露两个按钮，供 App 按 core 的 `state` 驱动使能。
    //   协议 §6 是硬要求：「发送 / 停止按钮**只由 `state` 驱动**（不要自己推测）」。
    //   此前 `m_send` / `m_stop` 私有且无访问器 ⇒ `App` 拿不到 `Button*`，
    //   判据 A5「state 驱动使能」**结构上不可达**（只登记、未兑现）。
    //   ★ ECDI 侧能力早已具备：`Widget::SetEnabled` 自 Phase 3 即在
    //   （`Widget.h:150-152`），且 `HitTest` 已按 `IsEnabled` 门控（`Widget.cpp:114-128`）
    //   ⇒ **纯 harness 侧缺口**，不需要 ECDI 任何改动。
    //   ★ 返回非拥有指针（所有权仍在 Widget 树），调用方不得 delete。
    ECDI::Button* sendButton() const { return m_send; }
    ECDI::Button* stopButton() const { return m_stop; }

    // 宽度变化时重排子控件（输入框铺满剩余宽，按钮固定）
    void SetSize(int w, int h) override;
    void RefreshLayout() { LayoutChildren(); }

    // ★ REQ-04：按 core 的 `state` 驱动两个按钮（协议 §6 的唯一真相源）。
    //   `enabled` 语义 = 「当前处于可发送的 idle 态」：
    //     · true  ⇒ 发送可点、停止置灰
    //     · false ⇒ 反之（running / waiting 都不可再发；waiting = ask 未答）
    //   ★ 同时做**视觉**降级：ECDI **有意不做** disabled 绘制（YAGNI——
    //   `modelprobe-p1-preliminary-design.md:130`「disabled 视觉灰化：demo 层处理」）,
    //   ⇒ 「变灰」是**调用方责任**，本方法显式替换禁用态配色。
    void SetStateDrivenEnabled(bool enabled);
    // v3 workspace handshake can disable Send without falsely enabling Stop.
    void SetButtonStates(bool sendEnabled, bool stopEnabled);
    // 用户模式下更新底部提示文案与颜色（如等待授权时提示先点击允许/拒绝）。
    void SetHint(const std::string& text, const ECDI::Color& color);

    // 一体化大圆角卡片获焦状态同步（由 ComposerBox 在获焦/失焦时驱动外框高亮）
    void SetCardFocused(bool focused);
    [[nodiscard]] bool IsCardFocused() const { return m_cardFocused; }

    // ★★ 2026-10-21：**Enter 发送的单一入口**（按钮点击与按键最终都走这里）。
    //   ★ 为什么不把 `m_onSend` 直接交给 `ComposerBox`：那会让"按 Enter"与
    //     "点发送"成为两条各自生长的路径，而 `App` 侧 `SetOnSend` 里那次
    //     "清空输入框"的副作用就会只挂在其中一条上（另一条忘清 ⇒ 发出去的文字
    //     还留在框里）。收敛成一个函数，副作用只有一份。
    //   ★ 空输入**不发送**（见 `.cpp` 的实现与注释）：聊天界面里对空框按 Enter
    //     不该产生一条空消息。
    void Submit();
    // 供 `ComposerBox` 回报"用户按了 Enter"（它不拥有发送语义，只上报）。
    void NotifyEnterPressed() { Submit(); }

    // ★★ 2026-10-21（REQ-12 闭合后）：**多行自动长高**——内容高问框架，本类只管 clamp。
    //
    //   【曾经的缺陷】ECDI 对多行 `TextBox` 的 `GetPreferredSize` 返回**当前尺寸**
    //   （旧 `TextBox.cpp:166-174`「多行高度 v1 手工 SetSize，不参与 AutoSize」，
    //   挂账 K4 / `phase9.8-...-detailed-design.md:110`）⇒ `AutoSize()` 结构性 no-op。
    //   而同一条虚函数在 `TextWidget` 的 wrap 分支返回 `{GetWidth(), 行数×行高}`
    //   （`TextWidget.cpp:428-436`，需求稿 D29-B）⇒ 气泡能长高、输入框不能。
    //   **一个虚函数对同一个问题给了两个答案**，这是缺陷，不是两类控件的分野。
    //
    //   【处理过程】本仓先做组合实现（手抄「`\n` 数 + 1」「`LineHeight(font)」
    //   「padding×2」三条规则）让功能可用，同时按铁律把它登记为
    //   `docs/ecdi-capability-requests.md` 的 REQ-12。ECDI 采纳了 ⓐ 方案
    //   （订正 `GetPreferredSize` 语义，而非新增 `GetContentHeight()`），
    //   当日发布新库；本仓随即收敛：**三条规则还给框架**，
    //   `ContentHeight()` / `LineHeightNow()` 两个绕过用的脚手架一并删除。
    //
    //   【现在这个函数只做两件事】
    //     ① 问框架要内容高：`m_input->GetPreferredSize().height`
    //        （多行 = `ceil(行数 × 行高 + padding×2)`，取整已在框架内完成）
    //     ② clamp 到 [单行时的真实高度, `MaxInputHeight()`]——这是 UI 策略，不是内容测量
    //
    //   【为什么不用 `GetMaxScrollOffset() + GetTextAreaHeight()`】那正是
    //   `SyncScrollBar` 算 `contentExtent` 的式子（`TextBox.cpp:541`），它带 `max(0, ...)`
    //   ⇒ **不溢出时等于视口高**（拿它当内容高会导致"只会变高、永远缩不回去"）。
    //   ★ 这条陷阱是本设计里最容易踩的一个，故 `--grow-probe` 的 `shrink` 相专门盯它，
    //     负对照 `M5-monotonic-never-shrinks` 注入的正是这个错误形态。
    [[nodiscard]] int DesiredInputHeight();

    // 把 `DesiredInputHeight()` 应用到位（含 `PromptBar` 自身高度 + 父布局重排）。
    //   ★ 返回 true = 高度真的变了（调用方可据此决定是否请求重绘）。
    bool SyncInputHeight();

    // 输入框当前高度（探针读数用——避免探针自己再算一遍而与产品路径漂移）。
    [[nodiscard]] int inputHeight() const { return m_input ? m_input->GetHeight() : 0; }

    // 输入框高度上限。探针独立计算期望值，并同时记录这个产品策略值。
    //   · `kInputMaxH` 是 700px root 高度下的基准上限（132px，约 6 行）；
    //   · 有窗口时按 root 高度比例缩放，并夹在 [46, 260]；无窗口时回退基准值。
    //   · 内容超限交给 `TextBox` 内部滚动条（既有能力，`SyncScrollBar` 按需显示）。
    static constexpr int kInputMaxH = 132;
    [[nodiscard]] int MaxInputHeight();

protected:
    void OnPaint(ECDI::PaintContext& ctx, int x, int y) override;

private:
    void LayoutChildren();
    // 提示行布局：x/y 与**可用宽**。改前第三参是 `buttonsLeft`（提示行与按钮同行，
    //   要从右侧让开按钮）；单行卡片之后提示行落在卡片**下方**、独占一行宽，
    //   于是参数退回成「我有多宽」这一件事。
    void UpdateHintLayout(int hintX, int hintY, int availW);

    // 禁用/启用态配色切换（灰化由应用侧自备——框架不提供 disabled 绘制）
    void ApplySendStyle(bool enabled);
    void ApplyStopStyle(bool enabled);
    void ApplyImportStyle(bool enabled);
    void SyncActionVisibility();
    void RebuildImageStrip();

    ECDI::TextBox* m_input = nullptr;   // 非拥有——树所有
    ECDI::Label* m_hint = nullptr;      // 非拥有——"Enter 发送 · Shift+Enter 换行"
    ECDI::Button* m_permBtn = nullptr;  // 非拥有——"写入：需确认 / 写入：自动"
    std::function<void()> m_onPermissionToggle;
    std::string m_permMode = "ask";
    bool m_permStyleInit = false;
    ECDI::Button* m_send = nullptr;     // 非拥有
    ECDI::Button* m_stop = nullptr;     // 非拥有
    ECDI::Button* m_continue = nullptr; // 非拥有——只读会话继续按钮
    ECDI::Button* m_import = nullptr;   // 非拥有——紧凑矢量 "+" 导入按钮
    // ★★ 模型 / 思考 chip 已迁出 Composer（2026-12-02）：单行卡片只留输入框与四个操作钮，
    //   chip 回到**顶栏右侧**（见 `AppUiChrome.cpp` BuildTopBar 的注释：这是对
    //   2026-11-18「chip 进 composer 左下角」那次 Codex 风格决定的部分回退，
    //   理由是它占掉了卡片的第二行——而第二行正是「输入框撑得又高又笨」的来源）。
    int m_maxCardWidth = 0;             // 0 = 占满栏宽减留白
    ECDI::Panel* m_chipPanel = nullptr; // 非拥有——附件胶囊卡片
    ECDI::Widget* m_chipIcon = nullptr; // 非拥有——矢量文档徽标
    ECDI::Label* m_chipLabel = nullptr; // 非拥有——文件名与大小
    ECDI::Button* m_chipRemoveBtn = nullptr; // 非拥有——移除按钮 "✕"
    ECDI::Panel* m_imageStripPanel = nullptr; // 非拥有——图片缩略图条
    Action m_onSend;
    SendExAction m_onSendEx;
    PasteImageAction m_onPasteImage;
    Action m_onStop;
    ContinueAction m_onContinue;
    ImportAction m_onImport;
    ImportTipFn m_onImportEnter;
    ImportTipFn m_onImportLeave;
    std::string m_fullHintText = "Enter 发送 · Shift+Enter 换行";
    bool m_hintInit = false;
    bool m_buttonStatesInit = false;
    bool m_lastSendEnabled = true;
    bool m_lastStopEnabled = false;
    bool m_readOnlyInit = false;
    std::optional<StagedAttachment> m_attachment;
    std::vector<StagedImage> m_images;
    bool m_isReadOnly = false;
    bool m_cardFocused = false;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};
