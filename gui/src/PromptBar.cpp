#include "PromptBar.h"

#include "ECDI/Core/Color.h"
// ★★ 2026-10-21：Enter 拦截需要用完整的 `KeyDownEvent` / `KeyCode`。
//   `Widget.h` 里只有 `class KeyDownEvent;` 前置声明（够写引用形参），
//   但这里要读 `GetKeyCode()` / `IsShiftDown()` ⇒ 必须是完整类型。
#include "ECDI/EventSystem/Input/KeyBoard/KeyCode.h"
#include "ECDI/EventSystem/Input/KeyBoard/KeyDownEvent.h"
// ★★ 2026-10-21（REQ-12 收敛后）：`ECDI/Window/Window.h` 已**不再需要** ——
//   它当初只为一个转接函数（`ComposerBox::LineHeightNow` 调
//   `Window::GetTextMeasurer()`）而引入；那个函数与手抄的行高规则一起拆掉了。
//   多行 preferred 现在由 `TextBox::MultilinePreferred` 在框架内部算完。
#include "ECDI/Application/Application.h"
#include "ECDI/Theme/ButtonStyle.h"
#include "ECDI/Theme/PanelStyle.h"
#include "ECDI/Theme/TextBoxStyle.h"
#include "ECDI/Widget/ScrollBar.h"   // ★ 2026-11-04：输入框内建条瘦身（SetStyle + ScrollBarStyleOverride）
#include "ECDI/Window/Window.h"

#include "AppInternal.h"   // harness::internal::kScrollBarThickness（全仓条宽唯一真相源）
#include "Theme.h"
#include "UiKit.h"

#include <algorithm>
#include <cmath>
#include <memory>

namespace {

// ── ★★ Composer 几何（2026-12-02：单行卡片 + 版心对齐）─────────────────────
//   【改前的形状】`barH=85` 的卡片里是**两行**：输入框在上一行、
//     「模型 chip + 思考 chip + 提示 + ＋/停止/发送」在下一行。于是单行态卡
//     片高 77、整条栏高 85，而卡片底边离底栏只剩 **4px**——屏幕底部一大块深色
//     小面板，用户看到的「输入框太靠下、又笨又重」就是这个。
//   【现在】卡片只一行：`[输入框 ……  ＋ 停止 发送]`（原型 C 的
//     `#uxmock .composer .box{display:flex;align-items:flex-end}` 本来就是这个形态）。
//     提示行与 chip 让出卡片（提示 → 卡片外下方一行；chip → 顶栏右侧）。
//   【竖向预算守恒】单行态：4 + (33+12) + 6 + 16 + 14 = **85** = 改前的 barH，
//     多行态同样逐位相等（两边都是 `want + 52`）⇒ `--grow-probe` 的
//     `inputH/barH` 读数不动，动的只有 `hintY`（它现在在卡片下面）。
//   【底部留白 36 = 16 + 6 + 14】预算拆成三段而不是一个数：
//     · `kHintH` 16 + `kHintGap` 6 ⇒ 提示行的位置由它俩定（卡片外一行灰字）；
//     · `kBarBottomPad` 14 ⇒ 提示行到栏底；
//     ⇒ 卡片底边离底栏 = 36px（改前 4px）。要更飘就只调 `kBarBottomPad`。
constexpr int kBarSideInset = 12;    // 卡片到栏左右边的留白（窄栏时的唯一约束）
constexpr int kBarTopGap = 4;        // 栏顶 → 卡片顶
constexpr int kCardPadX = 6;         // 卡片内左右内缩
constexpr int kCardPadY = 6;         // 卡片内上下内缩
constexpr int kInputPadX = 10;       // 卡片内 → 输入框左缘（历史值：22 = 12+10 不变）
constexpr int kHintGap = 6;          // 卡片底 → 提示行
constexpr int kHintH = 16;
constexpr int kBarBottomPad = 14;    // 提示行 → 栏底
constexpr int kBtnW = 64;
constexpr int kSendBtnW = 32;
constexpr int kImportW = 28;
constexpr int kBtnH = 28;
constexpr int kBtnGap = 6;
constexpr int kChipAreaH = 30;       // 附件胶囊行（24 高 + 6 底距；只在暂存时占）
constexpr int kImageStripH = 56;     // 图片缩略图条（48 高 + 8 底距；只在暂存图片时占）
constexpr int kHintTextMaxW = 340;
constexpr int kHintShortFloor = 210; // 可用宽低于它 ⇒ 用短文案
constexpr int kHintHideFloor = 90;   // 可用宽低于它 ⇒ 整行隐藏
// ★ v7（2026-12-05）：权限档位控件。宽**固定** ⇒ 两档文案切换不重排（不抖动）。
constexpr int kPermW = 116;
constexpr int kPermH = 22;
constexpr int kPermGap = 8;

// ── 输入框：把 ECDI 默认的「点线焦点框」换成「实线描边随焦点变色」──────
// 为什么要换（实测取证，`.scratch/shot-b/v8-composer-zoom.png`）：
//   ECDI `TextBox::OnPaint` 有**两套**边框（`TextBox.cpp:1229-1265`）：
//     ① `borderWidth/borderColor` ⇒ 实心圆角描边环（我们设了 1px 浅灰）；
//     ② `HasFocus() && ShowFocusRect()` ⇒ `DrawFocusRect` **点线框**，颜色取
//        `TextBoxStyle.border`（默认品牌蓝）。
//   本项目的输入框**启动即获焦**（`App.cpp:325` `win.SetFocusedWidget(m_promptBar->input())`，
//   验收 A2「打开即可打字」），⇒ ②**永远**盖在①上 ⇒ 常态就是一圈蓝色虚线。
//   variant-c 的 `.composer` 是实线 1px 描边，两者形态冲突。
// 换法：关掉②，改让①的颜色表达焦点——
//   失焦 `kInputBorder`（浅灰）/ 获焦 `kDarkAccent`（品牌蓝）。
// ★ 为何不是直接 `SetShowFocusRect(false)` 了事：那样焦点**完全不可见**，
//   是拿可访问性换观感。实线描边换色既消掉虚线，焦点指示还比点线框**对比更高**。
// ★★ 2026-10-21：**Enter 发送 / Shift+Enter 换行**（用户「UI 完善」第 5 项）。
//
// 【改前是什么样】`LayoutChildren` 里那句注释是诚实的：*"Keep the editor
//   single-line until Enter/newline behavior is implemented explicitly"*。
//   于是聊天框**只能点按钮发**——提示行写着「点击发送提交」，那是对缺陷的描述，
//   不是设计。聊天界面里按 Enter 没反应，是"看起来能聊天、其实不能"的典型。
//
// 【为什么在 TextBox 子类里拦，而不是在 App 层收 KeyDown】
//   ECDI 的键盘是**单收件人**语义（`Application.cpp` 的注释：不冒泡），按键
//   直接派给焦点控件。要拦 Enter 就必须站在那个收件人位置上——也就是输入框
//   自己的 `OnKeyDown`。在 App 层挂 handler 拿不到这个事件。
//
// 【IME 安全吗】安全，而且是**结构上**安全（查源码确认，不是推断）：
//   · `TextBox::OnCharInput` 丢弃控制字符（`cp < 0x20`）⇒ Enter 的 WM_CHAR
//     通道永远进不了文本；
//   · 中文输入法"上屏"走 `TextBox::CommitComposition`，它只做
//     `ReplaceTextRange` + 清组合态，**全程不派发 KeyDownEvent** ⇒ 输入法
//     选词时按的 Enter 不会走到这里。
//   ★ `m_isComposing` 是 TextBox 私有且无访问器，这里**拿不到**它——但上面
//     两条已经说明不需要：本 override 只在"真有 KeyDown(Enter)"时被调用。
class ComposerBox : public ECDI::TextBox {
public:
    ComposerBox() {
        SetShowFocusRect(false);   // Widget.h:274；焦点改由 borderColor 表达
        // ★★ 2026-10-31（REQ-15）：开启自动软折行（Word Wrap）。
        //   ECDI Phase 38 已兑现编辑器内视觉行缓存（WrapRequested() == IsWordWrap() && !m_singleLine）。
        SetWordWrap(true);
        // ★★ 2026-10-21：**显式钉死字体**。此前本类从未调过 `SetFont`，
        //   于是输入框拿的是 ECDI 默认 `Font{14.0, family=""}`（`Core/Font.h`）
        //   = **SimSun 14**，而旁边 10.5px 的提示行与两个按钮都是 `SansFont()`。
        //   FONT-UNIFIED（同日）刚刚统一了主题字体，输入框是唯一被漏掉的那个。
        //   ★ 这不只是观感：自动长高的行高正是由字体算出来的（见 `PromptBar::
        //     DesiredInputHeight`）——字体未钉死时，长高量测的是一个与用户所见不同的 face。
        SetFont(PromptBar::InputFont());   // ★ 2026-11-03：输入框是长文正文档（UI 默认 700，正文显式 400）
        // ★★ 2026-10-27：文字色从未 Set ⇒ ECDI TextStyle 缺省黑；叠加下方 ApplyBorder
        //   的 kPanel2 深灰底后黑字不可读。输入框文字与 Label 同族，吃 kDarkInk
        //   （深色≈白字，浅色仍是深墨）。SetTextColor 内部走 TextStyleOverride，
        //   与 ApplyBorder 的 TextBoxStyleOverride 是两个互不干扰的覆盖通路。
        SetTextColor(harness::kDarkInk);
        // ★★ 2026-11-04：内建垂直滚动条瘦身（水平宽度 12 → 4，即默认的 1/3）。
        //   全仓 `ScrollView` 2026-10-27 起统一 `kScrollBarThickness`（4）；
        //   输入框的条是 `TextBox` 内建组合件（不走 ScrollView 那条路），是最后一个
        //   仍是默认 12 的——同屏两种条宽比"4px"本身更显眼（当初瘦身的同一裁决）。
        //   TextBox 只有垂直条（水平滚动跟手、无条）⇒ 只设这一条。
        //   ★ 入口：`GetVerticalScrollBar()` 名义上是观察入口，但 ECDI D7 契约：
        //     `SetStyle` 标记 overridden 后，后续 `ApplyTheme` 不回写 ⇒ 构造期设
        //     一次永久生效（换主题重建走本构造，同样覆盖）。
        //   ★ 时序：此刻 0×0 尚未布局，首次 `SetSize` → `LayoutScrollBar` 自然按
        //     4px 摆条；范围/偏移由 `SyncScrollBar` 每帧带守卫下发——无需手动重排
        //     （不同于 `ApplyCompactScrollBars` 末尾补 `SetSize`：那是运行期改
        //     样式的自救，这里是建树期设置）。
        if (ECDI::ScrollBar* vbar = GetVerticalScrollBar())
            vbar->SetStyle(ECDI::ScrollBarStyleOverride{
                .thickness = harness::internal::kScrollBarThickness});
        ApplyBorder(false);
    }

    // 按键上报目标（非拥有）。`PromptBar` 构造时注入自己。
    void SetEnterSink(PromptBar* sink) { m_enterSink = sink; }

    void SetPlaceholder(std::string text) {
        if (m_placeholder == text) return;
        m_placeholder = std::move(text);
        if (GetText().empty()) Invalidate();
    }
    [[nodiscard]] const std::string& placeholder() const noexcept { return m_placeholder; }

    // ── ★★ 2026-10-21（最终形态）：内容高**不再需要本类的任何辅助函数** ──
    //
    //   历史：K4 挂账期间这里手抄过 `\n` 计数、`LineHeight(font)`、`padding×2`
    //   三条规则，并且要 `GetWindow()->GetTextMeasurer()` 才拿得到测量器。
    //   ECDI 采纳 REQ-12 的 ⓐ 订正语义后，`TextBox::GetPreferredSize()` 自己
    //   给出 `{当前宽, ceil(行数 × 行高 + padding×2)}`，于是：
    //     · 那三条规则**还给框架**；
    //     · `ContentHeight()` 与 `LineHeightNow()` 两个转接函数**一并删掉**
    //       （它们只剩"调一次虚函数"的作用，留着会被下一个读者当成真相源）；
    //     · 本文件不再手抄内容测量规则；`Window.h` 仅用于读取 root 高度的 UI 上限。
    //   ★ 这正是当初登记 REQ 的意义：抄的规则要还得回去，连给绕过用的脚手架一起拆。
    //   ★ 顺带消失的三处隐患：`max(0,·)` 陷阱、取整方向、`ceil` 归属。
    //   ★ 产品侧唯一剩下的判断是 clamp 到 [下限, MaxInputHeight()]——那是 UI 策略，
    //     不是内容测量，本来就该住在 `PromptBar` 里（见 `.cpp` 的 `DesiredInputHeight`）。

protected:
    void OnPaint(ECDI::PaintContext& ctx, int x, int y) override {
        ECDI::TextBox::OnPaint(ctx, x, y);
        if (!IsReadOnly() && GetText().empty() && !m_placeholder.empty()) {
            const ECDI::Font font = PromptBar::InputFont();
            const float lineH = ctx.LineHeight(font);
            // Right-offset by 2px past padding so the 1px blinking caret never overlaps the first glyph.
            const float px = static_cast<float>(x) + m_style.padding.value + 2.0f;
            const float py = static_cast<float>(y) +
                             std::max(0.0f, (static_cast<float>(GetHeight()) - lineH) / 2.0f);
            ctx.DrawText(ECDI::Point{px, py}, m_placeholder, harness::kDarkMuted, font);
        }
    }

    void OnFocusGained() override {
        ECDI::TextBox::OnFocusGained();
        ApplyBorder(true);
        if (m_enterSink) m_enterSink->SetCardFocused(true);
    }
    void OnFocusLost() override {
        ECDI::TextBox::OnFocusLost();
        ApplyBorder(false);
        if (m_enterSink) m_enterSink->SetCardFocused(false);
    }

    // ★★ 2026-10-21：编辑导致的文本变化 → 立即上报（自动长高的**键盘路径**）。
    //   ★ 为什么 override `OnTextChanged` 而不是用 `SetOnTextChanged` 回调：
    //     后者是**覆盖式**的单一槽位（`TextBox.h:96` "覆盖式：传空 = 解除注册"），
    //     `App` 将来若要挂自己的监听会被本类**静默顶掉**。虚方法没有这个问题。
    //   ★ 只覆盖**编辑操作**（`RaiseTextChanged` 的六个调用点：插入/删除/粘贴/IME 提交/Undo）。
    //     `SetText` **不走**这里（D7 契约，`TextBox.cpp:121-141`）——那三个程序侧入口
    //     由 `PromptBar` 显式调 `SyncInputHeight()`，见其注释。
    void OnTextChanged(const std::string& text) override {
        ECDI::TextBox::OnTextChanged(text);
        if (m_enterSink) m_enterSink->SyncInputHeight();
    }

    void OnKeyDown(const ECDI::KeyDownEvent& event) override {
        if (IsReadOnly()) {
            return;
        }
        if (event.GetKeyCode() == ECDI::KeyCode::V &&
            event.IsCtrlDown() && !event.IsAltDown() && !event.IsShiftDown()) {
            if (m_enterSink && m_enterSink->TryPasteFromClipboard()) {
                return;
            }
        }
        // ★ 只拦 Enter（含小键盘 Enter），其余按键**原样**交给基类。
        //   绝不能"先自己处理再调基类"——那会把方向键/Backspace 等编辑键
        //   吃成两次。
        if (event.GetKeyCode() == ECDI::KeyCode::Enter ||
            event.GetKeyCode() == ECDI::KeyCode::NumpadEnter) {
            if (event.IsShiftDown()) {
                // Shift+Enter = 换行。★ 必须走基类：多行插入由
                //   `TextBox::OnKeyDown` 的 `InsertText("\n")` 负责，它同时维护
                //   行缓存 / 滚动 / 光标可见；自己塞 `\n` 会绕过这些。
                ECDI::TextBox::OnKeyDown(event);
                return;
            }
            // 无 Shift ⇒ 发送。★ **消费**这个按键（不调基类）：多行模式下基类
            //   会插入一个换行，发送完框里就多一个空行。
            if (m_enterSink) m_enterSink->NotifyEnterPressed();
            return;
        }
        ECDI::TextBox::OnKeyDown(event);
    }

private:
    void ApplyBorder(bool /*focused*/) {
        SetStyle(ECDI::TextBoxStyleOverride{
            // ★ 2026-11-02：与外层大圆角卡片一体化——输入框本身透明无独立边框，
            //   卡片外框负责统一的圆角、底色（kPanel2）与获焦高亮描边。
            .background = ECDI::Color(0, 0, 0, 0),   // 外层 OnPaint 已画卡片底；不透明会盖住 R=18 圆角弧
            .caretColor = harness::kInputCaret,
            .padding = 6.0f,
            .cornerRadius = 0.0f,
            .borderWidth = 0.0f,
            .borderColor = ECDI::Color(0, 0, 0, 0),
            // ★ REQ-14（ECDI Phase 37 verticalAlign）：单行内容垂直居中。
            .verticalAlign = ECDI::VerticalAlignment::Center});
    }

    PromptBar* m_enterSink = nullptr;   // 非拥有
    std::string m_placeholder = "输入问题或指令…";
};

}  // namespace

ECDI::Font PromptBar::InputFont() {
    return harness::SansFont(harness::kFontBody, 400);
}

void PromptBar::SetPlaceholder(const std::string& text) {
    if (auto* box = dynamic_cast<ComposerBox*>(m_input)) {
        box->SetPlaceholder(text);
    }
}

std::string PromptBar::placeholder() const {
    if (const auto* box = dynamic_cast<const ComposerBox*>(m_input)) {
        return box->placeholder();
    }
    return {};
}

PromptBar::PromptBar() {
    // ★★ 2026-12-02：底栏通栏色 + 顶部分割线**取消**。
    //   卡片现在自己就是浮在内容区上的一块（居中、宽度受版心约束、底部 36px 留白），
    //   再叠一层通栏底色会把它读成「窗口底边上的一条栏」而不是卡片；
    //   用户抱怨的「撑满中栏」有一半来自这个通栏底（卡片窄了，底下仍是一条满宽色带）。
    //   ⇒ 本面板自己透明无边，屏幕上只剩 OnPaint 画的那张卡片。
    SetStyle(ECDI::PanelStyleOverride{
        .background = ECDI::Color(0, 0, 0, 0),
        .borderWidth = 0.0f,
        .borderColor = ECDI::Color(0, 0, 0, 0)});

    auto input = std::make_unique<ComposerBox>();
    m_input = input.get();
    input->SetEnterSink(this);          // ★ Enter 上报回 PromptBar（唯一发送入口）
    // ★★ 2026-10-21：改为**多行**（Shift+Enter 才能换行）。
    //   改前是 `SetSingleLine(true)`：Enter 被基类当 no-op 吞掉，Shift+Enter
    //   也一样（单行模式下 `InsertText("\n")` 根本不执行）⇒ 换行这条路是死的。
    //   ★ 多行的代价：`GetPreferredSize` 对含 `\n` 的文本返回**当前尺寸**
    //     （ECDI §3.4 明确「多行高度 v1 手工 SetSize，不参与 AutoSize」）
    //     ⇒ 高度由 `LayoutChildren` 固定给 44px，内容超出时 TextBox 自己滚动
    //     （`EnsureCaretVisible` + 内部滚动条）。这是**已知边界**，不是缺陷。
    m_input->SetSingleLine(false);
    // ★★ 2026-10-31（REQ-15）：开启自动软折行（ECDI Phase 38 兑现 O2 视觉行缓存）。
    m_input->SetWordWrap(true);
    // ★★ 2026-10-26（首帧压扁的**正解**，订正同日更早的一版）：
    //   症状是真的——`TextBox` 默认高 20，而 `LayoutChildren` 把提示行/按钮的 Y
    //   全部**由输入框高推导**（`hintY = 8 + inputH + 6`），⇒ 没量过之前它们悬在 y=34，
    //   输入框下半截空出 30px。
    //   ★ 但**修法不能是手抄一个常数**。此前那版写 `SetSize(400, 36)`，36 是估的：
    //     框架实测单行 = **29**（`TextBox::GetPreferredSize` 单行分支 =
    //     行高 17 + padding 6×2，`--grow-probe` 的 baseline 相读数
    //     `inputH=29 / barH=81 / hintY=43` 可复核），于是 36 比真值高 7px，
    //     第一次键入 / 第一次 resize 触发 `SyncInputHeight()` 时会**当场缩回 29**
    //     ——那就是"首帧对齐"改成"首次按键跳一下"，缺陷只是搬了个时刻。
    //     （本仓纪律 14：凡是「常数 × 逐单位度量 ⇒ 像素」的预算都必须实测，不许手抄。）
    //   ⇒ 常数删掉，高度交给**唯一入口** `SyncInputHeight()`：调用点在
    //     `AppUiChrome.cpp` 的 `BuildUi` 收尾（`root.Arrange()` 之后——宽度要到那一刻
    //     才有值），首帧即由测量给出，且首建/换主题重建两条路共用同一处。
    //   ★ 构造期不能调：那会儿还没有窗口/测量器，`GetPreferredSize()` 会退回当前尺寸
    //     （= 默认 20），量了等于没量。这就是常数曾经存在的唯一理由。
    // Phase 30 caretColor：深底输入框可用（光标 = accent），hi-fi 时代的"浅井"退役。
    // ★ 样式（含焦点描边色）已由 ComposerBox 自管，此处不再 SetStyle。
    AddChild(std::move(input));

    // ★ 2026-10-21：提示行如实写出手册（改前写「点击发送提交」，只描述了当时
    //   唯一的发送方式，等于把缺陷当说明）。
    auto hint = std::make_unique<ECDI::Label>(m_fullHintText);
    m_hint = hint.get();
    m_hint->SetTextColor(harness::kDarkMuted);
    m_hint->SetFont(harness::SansFont(12.5f));
    // ★ 必须给尺寸：`Label` 默认 0×0 且不参与布局（`PromptBar` 是裸 `Panel`，
    //   没有 Layout）⇒ 不给就是**可见但零尺寸**的静默消失
    //   （正是 `uikit::WarnZeroSized` 在巡检的那类缺陷）。
    m_hint->SetSize(340, 16);
    AddChild(std::move(hint));

    // ★ v7（2026-12-05，协议 §3.15）：权限档位控件。
    //   ★ **只在 core 声明 `caps.permission` 时显示**（`SetPermissionIndicator` 由
    //     HarnessApp 投影）——隐藏时提示行几何与 v6 逐位相同，旧夹具零漂移。
    //   ★ 放在提示行最左：它管的是「接下来写文件会不会弹窗」，离输入框最近。
    //   ★ 背景/边框/hover 全透明且钉死：Button 的主题缺省会带来底色与 200ms 背景动画，
    //     那会污染 paints/invalidations 读数（同顶栏 `≡` 的处理）。
    auto perm = std::make_unique<uikit::IconTextButton>(
        uikit::Icon::Shield, "写入：需确认",
        "切换权限模式（ask / edit / plan / auto）",
        [this](uikit::TipButton* tb) {
            if (m_onImportEnter) m_onImportEnter(tb);
        },
        [this](uikit::TipButton* tb) {
            if (m_onImportLeave) m_onImportLeave(tb);
        },
        0.78f, 5.0f, 8.0f);
    m_permBtn = perm.get();
    m_permBtn->SetTextColor(harness::kWarn);
    m_permBtn->SetFont(harness::SansFont(12.5f));
    m_permBtn->SetStyle(ECDI::ButtonStyleOverride{
        .background = harness::kAskBg,
        .border = harness::kAskBorder,
        .borderWidth = 1.0f,
        .cornerRadius = 7.0f,
        .pressedBackground = harness::kAskBorder,
        .hoverBackground = harness::kAskBorder,
        .textAlignment = ECDI::TextAlignment::Center});
    m_permBtn->SetSize(kPermW, kPermH);
    m_permBtn->SetVisible(false);
    m_permBtn->SetOnClick([this] { if (m_onPermissionToggle) m_onPermissionToggle(); });
    AddChild(std::move(perm));

    auto send = std::make_unique<uikit::IconButton>(
        uikit::Icon::Send, "发送（Enter）",
        [this](uikit::TipButton* tb) {
            if (m_onImportEnter) m_onImportEnter(tb);
        },
        [this](uikit::TipButton* tb) {
            if (m_onImportLeave) m_onImportLeave(tb);
        });
    m_send = send.get();
    send->SetIconColors(harness::kBtnPrimaryInk, harness::kBtnPrimaryInk);
    m_send->SetStyle(ECDI::ButtonStyleOverride{
        .background = harness::kBtnPrimary,
        .cornerRadius = 8.0f,
        .pressedBackground = harness::kBtnPrimaryPressed,
        .hoverBackground = harness::kBtnPrimaryHover});
    m_send->SetOnClick([this] { Submit(); });
    AddChild(std::move(send));

    auto stop = std::make_unique<uikit::IconButton>(
        uikit::Icon::Stop, "停止生成",
        [this](uikit::TipButton* tb) {
            if (m_onImportEnter) m_onImportEnter(tb);
        },
        [this](uikit::TipButton* tb) {
            if (m_onImportLeave) m_onImportLeave(tb);
        });
    m_stop = stop.get();
    stop->SetIconColors(harness::kBtnPrimaryInk, harness::kBtnPrimaryInk);
    m_stop->SetStyle(ECDI::ButtonStyleOverride{
        .background = harness::kErrorDark,
        .border = harness::kErrorDark,
        .borderWidth = 0.0f,
        .cornerRadius = 8.0f,
        .hoverBackground = harness::kErrorDark});
    m_stop->SetOnClick([this] {
        if (m_onStop) m_onStop(std::string());
    });
    m_stop->SetVisible(false);   // 空闲首帧与发送钮共享右侧主槽，仅运行态显形
    AddChild(std::move(stop));

    // ★ 富内容 §C：文件导入按钮（紧凑矢量 "+" + tooltip）
    auto imp = std::make_unique<uikit::IconButton>(
        uikit::Icon::Plus, "导入文件到工作区（最大 10MB）",
        [this](uikit::TipButton* tb) {
            if (m_onImportEnter) m_onImportEnter(tb);
        },
        [this](uikit::TipButton* tb) {
            if (m_onImportLeave) m_onImportLeave(tb);
        });
    m_import = imp.get();
    m_import->SetTextColor(harness::kDarkMuted);
    m_import->SetFont(harness::SansFont(14.0f));
    m_import->SetStyle(ECDI::ButtonStyleOverride{
        .background = harness::kInspBg,
        .border = harness::kLine,
        .borderWidth = 1.0f,
        .cornerRadius = 8.0f,
        .hoverBackground = harness::kPanel2});
    m_import->SetOnClick([this] {
        if (m_onImport) m_onImport();
    });
    AddChild(std::move(imp));

    // ★ 富内容 §C：文件胶囊卡片（独立 Panel 避开 TextBox::background 限制）
    auto chip = std::make_unique<ECDI::Panel>();
    m_chipPanel = chip.get();
    m_chipPanel->SetStyle(ECDI::PanelStyleOverride{
        .background = harness::kPanel2,
        .cornerRadius = 4.0f,
        .borderWidth = 1.0f,
        .borderColor = harness::kLine});
    m_chipPanel->SetVisible(false);

    auto icon = std::make_unique<uikit::FileBadge>();
    m_chipIcon = icon.get();
    m_chipIcon->SetPosition(6, 3);
    m_chipPanel->AddChild(std::move(icon));

    auto label = std::make_unique<ECDI::Label>("");
    m_chipLabel = label.get();
    m_chipLabel->SetTextColor(harness::kDarkInk);
    m_chipLabel->SetFont(harness::SansFont(12.0f));
    m_chipLabel->SetSize(200, 18);
    m_chipLabel->SetPosition(26, 3);
    m_chipPanel->AddChild(std::move(label));

    auto removeBtn = std::make_unique<ECDI::Button>("✕");
    m_chipRemoveBtn = removeBtn.get();
    m_chipRemoveBtn->SetTextColor(harness::kDarkMuted);
    m_chipRemoveBtn->SetFont(harness::SansFont(11.0f));
    m_chipRemoveBtn->SetStyle(ECDI::ButtonStyleOverride{
        .background = ECDI::Color(0, 0, 0, 0),
        .cornerRadius = 3.0f,
        .hoverBackground = harness::kLine});
    m_chipRemoveBtn->SetSize(18, 18);
    m_chipRemoveBtn->SetOnClick([this] {
        ClearAttachment();
    });
    m_chipPanel->AddChild(std::move(removeBtn));

    AddChild(std::move(chip));

    auto imgStrip = std::make_unique<ECDI::Panel>();
    m_imageStripPanel = imgStrip.get();
    m_imageStripPanel->SetStyle(ECDI::PanelStyleOverride{
        .background = ECDI::Color(0, 0, 0, 0),
        .borderWidth = 0.0f,
        .borderColor = ECDI::Color(0, 0, 0, 0)});
    m_imageStripPanel->SetVisible(false);
    AddChild(std::move(imgStrip));

    auto cont = std::make_unique<ECDI::Button>("继续");
    m_continue = cont.get();
    m_continue->SetTextColor(harness::kBtnPrimaryInk);
    m_continue->SetFont(harness::SansFont(14.0f));
    m_continue->SetStyle(ECDI::ButtonStyleOverride{
        .background = harness::kBtnPrimary,
        .cornerRadius = 14.0f,
        .pressedBackground = harness::kBtnPrimaryPressed,
        .hoverBackground = harness::kBtnPrimaryHover});
    m_continue->SetOnClick([this] {
        if (m_onContinue) m_onContinue();
    });
    m_continue->SetVisible(false);
    AddChild(std::move(cont));
}

void PromptBar::SetAttachment(const std::string& displayName, const std::string& relativePath, long long sizeBytes) {
    m_attachment = StagedAttachment{displayName, relativePath, sizeBytes};
    if (m_chipLabel) {
        m_chipLabel->SetText(displayName + " (" + harness::internal::JobHumanBytes(sizeBytes) + ")");
    }
    if (m_chipPanel) {
        m_chipPanel->SetVisible(true);
    }
    SyncInputHeight();
}

void PromptBar::ClearAttachment() {
    if (!m_attachment.has_value()) return;
    m_attachment.reset();
    if (m_chipPanel) {
        m_chipPanel->SetVisible(false);
    }
    SyncInputHeight();
}

bool PromptBar::TryPasteFromClipboard() {
    if (m_isReadOnly) return false;
    if (m_onPasteImage) return m_onPasteImage();
    return false;
}

bool PromptBar::AddImageAttachment(StagedImage img) {
    if (m_images.size() >= kMaxStagedImages) return false;
    m_images.push_back(std::move(img));
    RebuildImageStrip();
    SyncInputHeight();
    return true;
}

void PromptBar::RemoveImageAttachment(size_t index) {
    if (index >= m_images.size()) return;
    m_images.erase(m_images.begin() + static_cast<std::ptrdiff_t>(index));
    RebuildImageStrip();
    SyncInputHeight();
}

void PromptBar::ClearImageAttachments() {
    if (m_images.empty()) return;
    m_images.clear();
    RebuildImageStrip();
    SyncInputHeight();
}

void PromptBar::RebuildImageStrip() {
    if (!m_imageStripPanel) return;
    if (m_imageStripPanel->GetChildCount() > 0 && m_onImportLeave) {
        m_onImportLeave(nullptr);
    }
    while (m_imageStripPanel->GetChildCount() > 0) {
        m_imageStripPanel->RemoveChild(m_imageStripPanel->GetChildAt(0));
    }
    if (m_images.empty() || m_isReadOnly) {
        m_imageStripPanel->SetVisible(false);
        return;
    }
    m_imageStripPanel->SetVisible(true);
    constexpr int kThumbSize = 48;
    constexpr int kThumbGap = 8;
    for (size_t i = 0; i < m_images.size(); ++i) {
        const StagedImage& si = m_images[i];
        const int tx = static_cast<int>(i) * (kThumbSize + kThumbGap);
        std::string tip = si.displayName;
        if (si.width > 0 && si.height > 0) {
            tip += " (" + std::to_string(si.width) + "×" + std::to_string(si.height) + ")";
        }
        auto thumb = std::make_unique<uikit::ImageThumbWidget>(
            si.thumb, tip, m_onImportEnter, m_onImportLeave, 6.0f, 2.0f);
        thumb->SetPosition(tx, 0);
        thumb->SetSize(kThumbSize, kThumbSize);
        m_imageStripPanel->AddChild(std::move(thumb));

        auto rm = std::make_unique<ECDI::Button>("✕");
        rm->SetTextColor(harness::kDarkInk);
        rm->SetFont(harness::SansFont(10.0f));
        rm->SetStyle(ECDI::ButtonStyleOverride{
            .background = harness::kPanel2,
            .border = harness::kLine,
            .borderWidth = 1.0f,
            .cornerRadius = 8.0f,
            .hoverBackground = harness::kErrorDark});
        rm->SetSize(16, 16);
        rm->SetPosition(tx + kThumbSize - 16, 0);
        const size_t removeIdx = i;
        std::shared_ptr<bool> alive = m_alive;
        rm->SetOnClick([this, removeIdx, alive] {
            if (ECDI::Window* win = GetWindow()) {
                win->GetApplication().PostToUi([this, removeIdx, alive] {
                    if (!*alive) return;
                    RemoveImageAttachment(removeIdx);
                });
            } else {
                RemoveImageAttachment(removeIdx);
            }
        });
        m_imageStripPanel->AddChild(std::move(rm));
    }
}

void PromptBar::SetCardFocused(bool focused) {
    if (m_cardFocused != focused) {
        m_cardFocused = focused;
        Invalidate();
    }
}

void PromptBar::SetMaxCardWidth(int w) {
    const int clamped = std::max(0, w);
    if (clamped == m_maxCardWidth) return;   // 同值守卫：避免每帧重排
    m_maxCardWidth = clamped;
    LayoutChildren();
    Invalidate();
}

// 卡片几何的**唯一**算式（OnPaint / LayoutChildren / 探针共用）。
//   ★ 改前这里有两份：OnPaint 用 `padX=12 / cardY=y+4 / cardH=H-8`，
//     LayoutChildren 另写一套 `inputY=8 / hintY=inputY+inputH+6`——两份算式，
//     漂一个就出现「画的框和摆的控件不是同一个」。现在只有 `CardRect()` 与
//     LayoutChildren 里的行偏移，且后者从本函数取值。
ECDI::Rect PromptBar::CardRect() const {
    // 横向：栏内可用宽减留白，再夹到版心上限（0 = 不夹），**居中**。
    //   ★ 为什么居中而不是靠左：窄窗口下 `cardW == avail`，居中退化成 x=12（与改前
    //     的 padX 逐位相同）；宽窗口下余量左右平分，与转录正文的版心居中对齐。
    const int avail = std::max(0, GetWidth() - 2 * kBarSideInset);
    const int cardW = (m_maxCardWidth > 0) ? std::min(avail, m_maxCardWidth) : avail;
    const int cardX = std::max(0, (GetWidth() - cardW) / 2);

    // 纵向：图片缩略图条 + 胶囊区（仅暂存时）+ 内容行（输入框与按钮取高者）+ 上下内缩。
    const int imageAreaH = (!m_images.empty() && !m_isReadOnly) ? kImageStripH : 0;
    const int chipAreaH = (m_attachment.has_value() && !m_isReadOnly) ? kChipAreaH : 0;
    const int rowH = std::max(m_input ? m_input->GetHeight() : 0, kBtnH);
    int cardH = imageAreaH + chipAreaH + rowH + 2 * kCardPadY;
    // 夹到本栏高：`SetSize` 只由 `SyncInputHeight` 写高，两者是同一条预算；
    //   这里夹一次是防「有人把 SetSize 高改小」时卡片画出栏外（探针会直接读 CardRect）。
    const int fixedBands = kBarTopGap + kHintGap + kHintH + kBarBottomPad;
    if (GetHeight() > fixedBands) cardH = std::min(cardH, GetHeight() - fixedBands);
    return ECDI::Rect{static_cast<float>(cardX), static_cast<float>(kBarTopGap),
                      static_cast<float>(cardW), static_cast<float>(cardH)};
}

void PromptBar::OnPaint(ECDI::PaintContext& ctx, int x, int y) {
    // 面板自己是透明的（构造期已设），这里只画那张一体化卡片。
    ECDI::Panel::OnPaint(ctx, x, y);

    const ECDI::Rect card = CardRect();
    if (card.width <= 0.0f || card.height <= 0.0f) return;

    const float radius = 14.0f;
    const float bw = 1.0f;
    const ECDI::Color& borderColor = m_cardFocused ? harness::kDarkAccent : harness::kInputBorder;
    const ECDI::Color& cardBg = harness::kPanel2;

    // 外层边框 + 内层底色（双矩形描边环：ECDI 无描边原语，靠 1px 差画环）
    ctx.DrawRoundedRect(ECDI::Rect{static_cast<float>(x) + card.x,
                                  static_cast<float>(y) + card.y,
                                  card.width, card.height},
                        radius, borderColor);
    const float innerRadius = std::max(0.0f, radius - bw);
    ctx.DrawRoundedRect(ECDI::Rect{static_cast<float>(x) + card.x + bw,
                                  static_cast<float>(y) + card.y + bw,
                                  card.width - 2 * bw, card.height - 2 * bw},
                        innerRadius, cardBg);
}

void PromptBar::SetSize(int w, int h) {
    ECDI::Panel::SetSize(w, h);
    // ★ 高度由 `SyncInputHeight` 主导：`SetSize` 只认宽度。
    //   ★★ 否则会形成一个**自激励循环**：`SyncInputHeight` → `SetSize` →
    //     `LayoutChildren` → 若这里再来一次"按内容改高"，两者会互相触发
    //     （每帧一次 `parent->Arrange()`，`TextBox::SetSize` 里的 `Invalidate`
    //      再加上 `VerticalLayout` 的重复分配 = 帧率塌方，且读数上看不出原因）。
    //   故此处只按**当前**输入框高重排子控件，不再改高。
    LayoutChildren();
}

// ★★ 2026-10-21：**发送的唯一入口**（点按钮 / 按 Enter 都走这里）。
//
//   ★ 空输入**不发送**：聊天界面里对空框按 Enter 不该产生一条空消息，而
//     "空消息"在协议里是一块 `texk:""` 的 user 块——core 会如实回显一个空气泡，
//     屏幕上凭空多一行。这条与"取消不是事件"同族：**没有内容是用户没做这件事**。
//   ★ 空白（只有空格/换行）也算空：用户敲了 Shift+Enter 再回删，留下的是
//     "\n"，那不是一条消息。判据用"存在非空白字符"，而不是 `!text.empty()`。
//   ★ 清空输入框**不在这里做**：`App` 的 `SetOnSend` 回调负责（与点按钮同一份
//     副作用）。在这里再清一次会形成两处写入，将来改一处就漂移。
void PromptBar::Submit() {
    if (m_isReadOnly) return;
    if (!m_input) return;
    const std::string text = m_input->GetText();
    bool hasContent = false;
    for (unsigned char c : text) {
        // 只把空白当"无内容"：空格 / 制表 / 回车 / 换行。
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            hasContent = true;
            break;
        }
    }

    // ★ 富内容 §C：随文字一起发送附件；若用户没打字则生成引导 prompt
    std::vector<std::string> imagePaths;
    if (!m_images.empty()) {
        imagePaths.reserve(m_images.size());
        for (const auto& si : m_images) {
            imagePaths.push_back(si.relativePath);
        }
    }

    if (m_attachment.has_value() || !imagePaths.empty()) {
        std::string finalPrompt;
        if (!hasContent) {
            if (m_attachment.has_value()) {
                finalPrompt = "请查看已导入的文件：" + m_attachment->relativePath;
            } else {
                finalPrompt = "请查看附带的图片";
            }
        } else {
            finalPrompt = text;
            if (m_attachment.has_value()) {
                finalPrompt += "\n\n[附件: " + m_attachment->relativePath + "]";
            }
        }
        ClearAttachment();
        ClearImageAttachments();
        if (m_onSendEx) {
            m_onSendEx(finalPrompt, imagePaths);
        } else if (m_onSend) {
            m_onSend(finalPrompt);
        }
        return;
    }

    if (!hasContent) return;
    if (m_onSendEx) {
        m_onSendEx(text, {});
    } else if (m_onSend) {
        m_onSend(text);
    }
}

// ── ★ REQ-04：state 驱动的使能与灰化 ─────────────────────────────
// 协议 §6：「发送 / 停止按钮**只由 `state` 驱动**（不要自己推测）」。
// ECDI 侧能力早已具备（`Widget::SetEnabled` 自 Phase 3；`HitTest` 已门控），
// 此前缺的只是本类不暴露按钮 + 未做灰化 ⇒ 判据 A5 结构上不可达。

void PromptBar::ApplySendStyle(bool enabled) {
    if (!m_send) return;
    const ECDI::Color& ink = enabled ? harness::kBtnPrimaryInk : harness::kBtnDisabledInk;
    if (auto* ib = dynamic_cast<uikit::IconButton*>(m_send)) {
        ib->SetIconColors(ink, ink);
    }
    m_send->SetStyle(ECDI::ButtonStyleOverride{
        .background = enabled ? harness::kBtnPrimary : harness::kBtnDisabledBg,
        .cornerRadius = 8.0f,
        .pressedBackground = enabled ? harness::kBtnPrimaryPressed : harness::kBtnDisabledBg,
        .hoverBackground = enabled ? harness::kBtnPrimaryHover : harness::kBtnDisabledBg});
}

void PromptBar::ApplyStopStyle(bool enabled) {
    if (!m_stop) return;
    const ECDI::Color& ink = enabled ? harness::kBtnPrimaryInk : harness::kBtnDisabledInk;
    if (auto* ib = dynamic_cast<uikit::IconButton*>(m_stop)) {
        ib->SetIconColors(ink, ink);
    }
    m_stop->SetStyle(ECDI::ButtonStyleOverride{
        .background = enabled ? harness::kErrorDark : harness::kBtnDisabledBg,
        .border = enabled ? harness::kErrorDark : harness::kBtnDisabledLine,
        .borderWidth = enabled ? 0.0f : 1.0f,
        .cornerRadius = 8.0f,
        .pressedBackground = enabled ? harness::kErrorDark : harness::kBtnDisabledBg,
        .hoverBackground = enabled ? harness::kErrorDark : harness::kBtnDisabledBg});
}

void PromptBar::ApplyImportStyle(bool enabled) {
    if (!m_import) return;
    m_import->SetTextColor(enabled ? harness::kDarkInk : harness::kBtnDisabledInk);
    m_import->SetStyle(ECDI::ButtonStyleOverride{
        .background = harness::kInspBg,
        .border = enabled ? harness::kLine : harness::kBtnDisabledLine,
        .borderWidth = 1.0f,
        .cornerRadius = 8.0f,
        .hoverBackground = enabled ? harness::kPanel2 : harness::kInspBg});
}

void PromptBar::SyncActionVisibility() {
    const bool showContinue = m_isReadOnly;
    const bool showStop = !m_isReadOnly && m_lastStopEnabled && !m_lastSendEnabled;
    const bool showSend = !m_isReadOnly && !showStop;
    if (m_continue) m_continue->SetVisible(showContinue);
    if (m_stop) m_stop->SetVisible(showStop);
    if (m_send) m_send->SetVisible(showSend);
    if (m_import) m_import->SetVisible(!m_isReadOnly);
}

void PromptBar::SetStateDrivenEnabled(bool enabled) {
    SetButtonStates(enabled, !enabled);
}

void PromptBar::SetButtonStates(bool sendEnabled, bool stopEnabled) {
    if (m_buttonStatesInit && m_lastSendEnabled == sendEnabled && m_lastStopEnabled == stopEnabled) {
        return;
    }
    m_buttonStatesInit = true;
    m_lastSendEnabled = sendEnabled;
    m_lastStopEnabled = stopEnabled;
    // 行为与视觉分开驱动：workspace pending 禁用 Send，但不得启用 Stop。
    if (m_send) m_send->SetEnabled(sendEnabled);
    if (m_stop) m_stop->SetEnabled(stopEnabled);
    if (m_import) m_import->SetEnabled(sendEnabled);
    ApplySendStyle(sendEnabled);
    ApplyStopStyle(stopEnabled);
    ApplyImportStyle(sendEnabled);
    SyncActionVisibility();
}

void PromptBar::SetReadOnlyMode(bool readOnly) {
    if (m_readOnlyInit && m_isReadOnly == readOnly) {
        return;
    }
    m_readOnlyInit = true;
    m_isReadOnly = readOnly;
    SyncActionVisibility();
    if (m_chipPanel) m_chipPanel->SetVisible(!readOnly && m_attachment.has_value());
    if (m_imageStripPanel) m_imageStripPanel->SetVisible(!readOnly && !m_images.empty());
    if (m_input) {
        m_input->SetReadOnly(readOnly);
        m_input->SetEnabled(!readOnly);
    }
    LayoutChildren();
}

void PromptBar::SetHint(const std::string& text, const ECDI::Color& color) {
    if (!m_hint) {
        m_fullHintText = text;
        return;
    }
    if (m_hintInit && m_fullHintText == text && m_hint->GetTextColor() == color) {
        return;
    }
    m_hintInit = true;
    m_fullHintText = text;
    // ★★ 缺口 4 闭合：SetTextColor 底层调 SetStyle，会无条件 Invalidate；
    //   加同值守卫避免 RefreshHud 每 tick 触发无谓重绘。
    if (m_hint->GetTextColor() != color) {
        m_hint->SetTextColor(color);
    }
    LayoutChildren();
}

int PromptBar::MaxInputHeight() {
    if (ECDI::Window* win = GetWindow()) {
        const int rootH = win->GetRootWidget().GetHeight();
        if (rootH > 0) {
            // 700px 高度下恰为 132（既有基准）；窗口拉伸时按比例扩展/收缩。
            const float scaled = static_cast<float>(rootH) * (kInputMaxH / 700.0f);
            return std::clamp(static_cast<int>(std::round(scaled)), 46, 260);
        }
    }
    return kInputMaxH;
}

// ── ★★ 2026-10-21（收口）：多行自动长高 ──────────────────────
//
// 【改前的形状】ECDI 对**多行** `TextBox` 的 `GetPreferredSize` 返回当前尺寸
// （K4 挂账）⇒ `AutoSize()` 结构性 no-op，而同一框架的 wrap 分支返回
// `{GetWidth(), 行数×行高}` ⇒ 气泡能长高、输入框不能。**一个虚函数两个答案**。
// 本仓先做组合实现绕过（手抄两条规则），并把它登记成 REQ-12。
//
// 【现在】ECDI 采纳 ⓐ 订正了语义 ⇒ 本类不再手算，只调 `GetPreferredSize()`。
// 取整（`ceil`）、`max(0,·)` 陷阱、`ceil` 归属这些**全部回到框架内部**，
// 调用方只剩"clamp 到 [单行高, 上限]"这一件真正属于 UI 策略的事。
// ★ `--grow-probe` 同时验证内容高度和窗口高度变化下的 clamp 策略；
//   内容测量仍由框架负责，本类只应用当前窗口的 UI 上限。
int PromptBar::DesiredInputHeight() {
    const int maxH = MaxInputHeight();
    if (!m_input) return maxH;

    // ① 期望 = 框架给出的内容高（多行 = ceil(行数 × 行高 + padding×2)；
    //    单行 = 内容测量 + padding×2；无窗口/无测量器 ⇒ 当前尺寸）。
    //    ★ 不再需要 `dynamic_cast<ComposerBox*>`：`GetPreferredSize()` 是 `Widget` 的虚函数。
    int want = static_cast<int>(std::ceil(m_input->GetPreferredSize().height));

    // ② 下限 = 单行时的真实高度。**直接从框架问**，不在这里重算行高与 padding：
    //    把输入框临时当成"没有换行"是做不到的（那要改文本），所以用一条
    //    更稳的等价判据——`preferred.height` 在**单行**文本下就是这个值。
    //    ★ 这里保留一个最小兜底（>0），防"测量器缺失 ⇒ 返回当前尺寸 ⇒ 当前恰为 0"
    //      的退化路径把框压成 0 高。
    if (want <= 0) want = m_input->GetHeight();

    // ③ 上限：超出交给 `TextBox` 自己的内部滚动条（既有能力，`SyncScrollBar` 按需显示）
    if (want > maxH) want = maxH;
    if (want <= 0) want = 1;
    return want;
}

bool PromptBar::SyncInputHeight() {
    if (!m_input) return false;
    const int want = DesiredInputHeight();
    const int imageAreaH = (!m_images.empty() && !m_isReadOnly) ? kImageStripH : 0;
    const int chipAreaH = (m_attachment.has_value() && !m_isReadOnly) ? kChipAreaH : 0;
    // ★ 竖向预算（单点）：栏高 = 上留白 + 卡片(图片条 + 胶囊区 + 内容行 + 上下内缩) + 提示行 + 栏底留白。
    //   ★ 内容行取 `max(输入框, 按钮)`：单行态按钮 28 < 输入框 33 ⇒ 恒等于输入框高，
    //     于是 barH = want + 52（与改前逐位相等，`--grow-probe` 的 barH 读数不动）。
    const int cardH = imageAreaH + chipAreaH + std::max(want, kBtnH) + 2 * kCardPadY;
    const int expectedBarH = kBarTopGap + cardH + kHintGap + kHintH + kBarBottomPad;

    // ★ 同值守卫：输入框高与总高度均未变时防重排自激励
    if (want == m_input->GetHeight() && expectedBarH == GetHeight()) return false;

    // 高度由本函数写：`LayoutChildren` 不再碰输入框的高（否则两处各写一份会漂移）。
    m_input->SetSize(m_input->GetWidth(), want);
    SetSize(GetWidth(), expectedBarH);
    LayoutChildren();

    // ★★ 必须重排父节点：`counting` 是 `VerticalLayout`、`scroll` 是 `stretch=1`，
    //   只改自己的尺寸**不会**让转录视口收缩 —— `VerticalLayout::Arrange` 才是读者
    //   （`VerticalLayout.cpp:53` 用父高减去 fixedTotal 分配剩余空间）。
    //   ★ 顺序：先自己摆好子控件，再让父布局按新高度重新分配。
    if (ECDI::Widget* parent = GetParent()) {
        parent->Arrange();
    }
    Invalidate();
    return true;
}

// ★★ 2026-12-02：提示行**出卡片**，落到卡片下方一行。
//   改前它和按钮同行（`hintY = 8 + inputH + 6`），所以卡片必须为两行留高——
//   那是「输入框又高又笨」的一半来源。现在第三参从 `buttonsLeft` 变成
//   `availW`：提示行独占一行，只需知道自己有多宽，不必再给按钮让位。
//   ★ 三档语义原样保留（实测最窄 880 窗口下中栏 444 ⇒ 卡片 420 ⇒ availW 400，
//     恒为「全文 + 340 上限」档；两档窄档只在探针合成的极端宽度下可达）。
void PromptBar::UpdateHintLayout(int hintX, int hintY, int availW) {
    if (!m_hint) return;
    if (availW < kHintHideFloor) {
        if (m_hint->IsVisible()) m_hint->SetVisible(false);
        return;
    }
    if (!m_hint->IsVisible()) m_hint->SetVisible(true);
    m_hint->SetPosition(hintX, hintY);
    m_hint->SetSize(std::min(kHintTextMaxW, availW), kHintH);
    static constexpr const char* kDefaultHint = "Enter 发送 · Shift+Enter 换行";
    const std::string shown = (availW < kHintShortFloor && m_fullHintText == kDefaultHint)
                                  ? std::string("Enter 发送")
                                  : m_fullHintText;
    if (m_hint->GetText() != shown) {
        m_hint->SetText(shown);
    }
}

void PromptBar::SetPermissionIndicator(bool visible, const std::string& mode) {
    if (!m_permBtn) return;
    const bool wasVisible = m_permBtn->IsVisible();
    if (wasVisible != visible) m_permBtn->SetVisible(visible);
    if (!m_permStyleInit || m_permMode != mode) {
        std::string text = "写入：需确认";
        ECDI::Color color = harness::kWarn;
        ECDI::Color bg = harness::kAskBg;
        ECDI::Color border = harness::kAskBorder;
        if (mode == "plan") {
            text = "模式：规划";
            color = harness::kOkDark;
            bg = harness::kOkSoft;
            border = harness::kOkBorder;
        } else if (mode == "edit") {
            text = "写入：自动";
            color = harness::kAccentInk;
            bg = harness::kAccentSoft;
            border = harness::kAccentBorder;
        } else if (mode == "auto") {
            text = "模式：全自动";
            color = harness::kErrorDark;
            bg = harness::kErrSoft;
            border = harness::kErrBorder;
        }
        if (m_permBtn->GetText() != text) m_permBtn->SetText(text);
        m_permBtn->SetTextColor(color);
        m_permBtn->SetStyle(ECDI::ButtonStyleOverride{
            .background = bg,
            .border = border,
            .borderWidth = 1.0f,
            .cornerRadius = 7.0f,
            .pressedBackground = border,
            .hoverBackground = border,
            .textAlignment = ECDI::TextAlignment::Center});
        m_permMode = mode;
        m_permStyleInit = true;
    }
    // 显隐变化会挪提示行起点 ⇒ 必须重排一次；仅换文案时宽度固定，不重排。
    if (wasVisible != visible) LayoutChildren();
    Invalidate();
}

void PromptBar::LayoutChildren() {
    if (!m_input) return;
    // ★★ 2026-12-02：**单行卡片**——`[输入框 …… ＋ 停止 发送]`。
    //   ★ 为什么按钮底对齐（而不是垂直居中）：输入框多行长高时，按钮跟着底边走，
    //     与正文最后一行齐平（原型 C 的 `align-items:flex-end` 也是这个语义）。
    //     单行态两者都贴卡片内底：33 高的输入框 vs 28 高的按钮 ⇒ 5px 差由它吸收。
    const ECDI::Rect card = CardRect();
    const bool hasImages = (!m_images.empty() && !m_isReadOnly);
    const int imageAreaH = hasImages ? kImageStripH : 0;
    const bool hasChip = (m_attachment.has_value() && !m_isReadOnly);
    const int chipAreaH = hasChip ? kChipAreaH : 0;

    const int rowTop = static_cast<int>(card.y) + kCardPadY + imageAreaH + chipAreaH;
    const int rowH = std::max(m_input->GetHeight(), kBtnH);
    const int btnY = rowTop + (rowH - kBtnH);   // 底对齐
    const int cardLeft = static_cast<int>(card.x);
    const int cardRight = cardLeft + static_cast<int>(card.width);

    // 右侧操作区自右向左：发送/停止/继续共用右侧主槽 + 导入钮
    const int actionW = m_isReadOnly ? kBtnW : kSendBtnW;
    const int actionX = cardRight - kCardPadX - actionW;
    const int importX = actionX - kBtnGap - kImportW;

    // 图片缩略图条：卡片顶部第一行（仅暂存图片时出现；占高即 kImageStripH）
    if (m_imageStripPanel) {
        if (hasImages) {
            m_imageStripPanel->SetVisible(true);
            const int stripW = std::max(120, static_cast<int>(card.width) - 2 * kCardPadX - 20);
            m_imageStripPanel->SetPosition(cardLeft + kInputPadX, static_cast<int>(card.y) + kCardPadY);
            m_imageStripPanel->SetSize(stripW, 48);
        } else {
            m_imageStripPanel->SetVisible(false);
            m_imageStripPanel->SetPosition(cardLeft + kInputPadX, btnY + kBtnH + 30);
        }
    }

    // 附件胶囊：卡片顶部一行（仅暂存时出现；占高即 kChipAreaH）
    if (m_chipPanel) {
        if (hasChip) {
            m_chipPanel->SetVisible(true);
            const int chipW = std::max(120, static_cast<int>(card.width) - 2 * kCardPadX - 20);
            m_chipPanel->SetPosition(cardLeft + kInputPadX, static_cast<int>(card.y) + kCardPadY + imageAreaH);
            m_chipPanel->SetSize(chipW, 24);
            if (m_chipIcon) m_chipIcon->SetPosition(6, 3);
            if (m_chipRemoveBtn) m_chipRemoveBtn->SetPosition(chipW - 22, 3);
            if (m_chipLabel) {
                m_chipLabel->SetPosition(26, 3);
                m_chipLabel->SetSize(std::max(10, chipW - 26 - 26), 18);
            }
        } else {
            m_chipPanel->SetVisible(false);
            m_chipPanel->SetPosition(cardLeft + kInputPadX, btnY + kBtnH + 30);
        }
    }

    // 输入框：从卡片左内缩起，右缘让出操作区（8px 间隙）
    const int inputX = cardLeft + kInputPadX;
    const int inputW = std::max(40, importX - 8 - inputX);
    m_input->SetSize(inputW, m_input->GetHeight());
    m_input->SetPosition(inputX, rowTop);

    // 提示行：卡片下方一行（**在卡片外**，不参与卡片高度）
    {
        int hintX = cardLeft + kInputPadX;
        const int hintY = static_cast<int>(card.y) + static_cast<int>(card.height) + kHintGap;
        int availW = std::max(0, static_cast<int>(card.width) - 2 * kInputPadX);
        // ★ v7：档位控件占提示行最左；隐藏时 hintX/availW 与 v6 逐位相同。
        if (m_permBtn && m_permBtn->IsVisible()) {
            m_permBtn->SetPosition(hintX, hintY - 3);
            m_permBtn->SetSize(kPermW, kPermH);
            hintX += kPermW + kPermGap;
            availW = std::max(0, availW - (kPermW + kPermGap));
        }
        UpdateHintLayout(hintX, hintY, availW);
    }

    if (m_send) {
        m_send->SetSize(kSendBtnW, kBtnH);
        m_send->SetPosition(actionX, btnY);
    }
    if (m_continue) {
        m_continue->SetSize(kBtnW, kBtnH);
        m_continue->SetPosition(actionX, btnY);
    }
    if (m_stop) {
        m_stop->SetSize(kSendBtnW, kBtnH);
        m_stop->SetPosition(actionX, btnY);
    }
    if (m_import) {
        m_import->SetSize(kImportW, kBtnH);
        m_import->SetPosition(importX, btnY);
    }
}
