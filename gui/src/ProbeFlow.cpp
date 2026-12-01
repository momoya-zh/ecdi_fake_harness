// ============================================================
// 交互流探针：Enter 发送 / 输入框长高 / 跳到最新 / 全局快捷键 / 设置面板 / 工作区
// ------------------------------------------------------------
// 判据形态：合成真实事件走完整派发链（SynthesizeKey / OnEvent），再回读模型位与控件位。
// ★ 2026-10-25：从 App.cpp 切出（Stage 1a）。函数体与切出前**逐字节相同**，
//   门 2（tools/split_verify.py）可比；唯一改动是 include 区与文件位置。
// ============================================================

#include "App.h"
#include "Credentials.h"
#include "AppInternal.h"
#include "ThemeUsing.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "ECDI/Core/Color.h"
#include "ECDI/Core/Logger.h"
#include "ECDI/Core/String.h"
#include "ECDI/EventSystem/Input/KeyBoard/KeyDownEvent.h"
#include "ECDI/EventSystem/Input/Mouse/MouseButton.h"
#include "ECDI/EventSystem/Input/Mouse/MouseButtonDownEvent.h"
#include "ECDI/EventSystem/Input/Mouse/MouseButtonUpEvent.h"
#include "ECDI/EventSystem/Input/Mouse/MouseWheelEvent.h"
#include "ECDI/Layout/Layout.h"
#include "ECDI/Platform/PlatformWindow.h"
#include "ECDI/Render/TextMeasurer.h"
#include "ECDI/Theme/PanelStyle.h"
#include "ECDI/Theme/TextBoxStyle.h"
#include "ECDI/Widget/Button.h"
#include "ECDI/Widget/CaretGeometry.h"
#include "ECDI/Widget/Label.h"
#include "ECDI/Widget/ScrollBar.h"
#include "ECDI/Widget/ScrollView.h"
#include "ECDI/Widget/TextBox.h"
#include "ECDI/Window/Window.h"

// 跨 TU 共享符号（定义见 AppInternal.h / PathUtil.cpp）
using harness::internal::kPinThreshold;
using harness::internal::WideFromUtf8Path;
using harness::internal::PathToUtf8;


// ★★ 2026-10-21：**Enter 发送 / Shift+Enter 换行**的取证（--enter-probe）。
//
// 【它要回答什么】改前输入框是单行的（`SetSingleLine(true)`），Enter 被基类当
//   no-op 吞掉，Shift+Enter 同样（单行模式下 `InsertText("\n")` 不执行）
//   ⇒ 聊天框**只能点按钮发**。这条缺陷在任何既有读数里都不可见：`blocks` 只
//   反映"发了几条"，而没有任何探针**按过键**。
//
// 【为什么每一相都要合成真按键】直接调 `PromptBar::Submit()` 会把
//   "这个按键真的派给了输入框吗" 绕过——而那正是本步要证明的东西。
//   同 `--hit-probe` / `--sidebar-probe` 的点击臂纪律。
//
// 【"发出去了"怎么读——这一条我第一版写错了，记在这里】
//   第一版去数 `timeline` 里 `kind=="user"` 的块，断言"发送相要比之前多 1"。
//   实测 `enter-sends` 红了（1 -> 1），而**错的不是实现**：回放模式下
//   `SendPrompt` 走的是 `AddNoticeRow("[prompt 仅记录] …")`——它只追加一条
//   **通知行**，永远不产生 user 块（转录的唯一作者是 core，见 PROTOCOL:244）。
//   ⇒ 判据改成读**它真正做的事**：发送 = `timeline` 里多出一条 Notice。
//   （顺带说明为什么不能用 `timeline.size()` 整体：抑制相若也让它变，就分不清
//     "发了一条"和"多了一行别的"。所以两面都记：sent 相比 Notice 数 +1。）
void HarnessApp::RunEnterProbe() {
    if (!m_sess || !m_promptBar || !m_promptBar->input()) {
        m_probeState.enterProbeDone = true;
        return;
    }
    // ★ 只在回放模式：live 下发送会真的写进子进程管道，探针不该制造真副作用。
    if (!m_sess->replay) { m_probeState.enterProbeDone = true; return; }

    ECDI::TextBox* const input = m_promptBar->input();

    // 数 Notice 条目：回放模式下"发送"的可观测副作用就是这一行。
    //   ★ 不数 `kind=="user"` 的块——回放模式永远不会有新的（transcript 只由
    //     core 产生，GUI 不是作者）。第一版正是错在这里。
    auto noticeCount = [&]() -> size_t {
        size_t n = 0;
        for (const TimelineEntry& e : m_sess->timeline) {
            if (e.kind == TimelineEntry::Kind::Notice) ++n;
        }
        return n;
    };

    auto snap = [&](const char* phase, size_t before, bool sent) {
        EnterProbeRec rec;
        rec.phase = phase;
        rec.promptCount = noticeCount();     // 字段名沿用；语义 = "发送副作用条数"
        rec.inputText = input->GetText();
        rec.noticeRows = rec.promptCount;
        rec.sent = sent;
        // 判据：
        //   · 发送相：Notice 必须 = before+1，且输入框必须空
        //   · 抑制相：Notice 必须 = before
        std::string bad;
        if (sent) {
            if (rec.promptCount != before + 1) {
                bad = "expected one new prompt record (" + std::to_string(before) + " -> " +
                      std::to_string(rec.promptCount) + ")";
            }
            if (!rec.inputText.empty()) {
                if (!bad.empty()) bad += "; ";
                bad += "input was not cleared after sending";
            }
        } else {
            if (rec.promptCount != before) {
                bad = "a prompt was sent although it should not be (" +
                      std::to_string(before) + " -> " +
                      std::to_string(rec.promptCount) + ")";
            }
        }
        rec.matched = bad.empty();
        rec.firstDivergence = bad;
        m_probeState.enterProbeLog.push_back(std::move(rec));
    };

    // 焦点守卫：合成按键之前记下焦点，收尾复原（同 `RunHitProbe` 的收尾纪律）。
    ECDI::Widget* const focusBefore = m_window ? m_window->GetFocusedWidget() : nullptr;

    // ① enter-sends：有文字 ⇒ Enter 必须发出去，且框被清空。
    {
        const size_t before = noticeCount();
        input->SetText("probe-enter-sends");
        input->MoveCaretToEnd();
        if (m_window) m_window->SetFocusedWidget(input);   // 前置：焦点必须在框里
        SynthesizeKey(ECDI::KeyCode::Enter, /*shift=*/false);
        snap("enter-sends", before, /*sent=*/true);
    }

    // ② shift-enter-newline：Shift+Enter 必须**不**发送，且文本真的多一个换行。
    {
        const size_t before = noticeCount();
        input->SetText("line1");
        input->MoveCaretToEnd();
        if (m_window) m_window->SetFocusedWidget(input);
        SynthesizeKey(ECDI::KeyCode::Enter, /*shift=*/true);
        snap("shift-enter-newline", before, /*sent=*/false);
        // ★ 额外判据：换行真的进去了（抑制相只证明"没发"，不证明"换了行"——
        //   一个把 Shift+Enter 整个吞掉的实现同样满足"没发"）。
        EnterProbeRec& rec = m_probeState.enterProbeLog.back();
        if (rec.inputText.find('\n') == std::string::npos) {
            rec.matched = false;
            if (!rec.firstDivergence.empty()) rec.firstDivergence += "; ";
            rec.firstDivergence += "Shift+Enter did not insert a newline (text=" +
                                   rec.inputText + ")";
        }
        input->SetText("");
    }

    // ③ enter-empty：空框按 Enter ⇒ 不发送。
    {
        const size_t before = noticeCount();
        input->SetText("");
        if (m_window) m_window->SetFocusedWidget(input);
        SynthesizeKey(ECDI::KeyCode::Enter, /*shift=*/false);
        snap("enter-empty", before, /*sent=*/false);
    }

    // ④ enter-whitespace：只有空白 ⇒ 不发送。
    //   ★ 这一相比 ③ 强：`!text.empty()` 判不出"看起来有内容"的空白串，
    //     而用户敲了 Shift+Enter 再回删，剩下的正好就是 "\n"。
    {
        const size_t before = noticeCount();
        input->SetText("  \n ");
        if (m_window) m_window->SetFocusedWidget(input);
        SynthesizeKey(ECDI::KeyCode::Enter, /*shift=*/false);
        snap("enter-whitespace", before, /*sent=*/false);
        input->SetText("");
    }

    // ⑤ enter-unfocused：★ 负对照——焦点不在输入框时，同一个合成按键必须**不**发送。
    //   若这一相也发了，说明"发送"根本不取决于事件派给谁 ⇒ 前面四相证明不了什么。
    {
        const size_t before = noticeCount();
        input->SetText("probe-not-focused");
        input->MoveCaretToEnd();
        // 把焦点交给发送按钮（一个 CanFocus 的别的控件）
        if (m_window && m_promptBar->sendButton()) {
            m_window->SetFocusedWidget(m_promptBar->sendButton());
        }
        SynthesizeKey(ECDI::KeyCode::Enter, /*shift=*/false);
        snap("enter-unfocused", before, /*sent=*/false);
        input->SetText("");
    }

    if (m_window) m_window->SetFocusedWidget(focusBefore);
    m_probeState.enterProbeDone = true;
    if (m_application) m_application->Exit();
}

// ★★ 2026-10-21：输入框自动长高探针（--grow-probe）。
//
// 【为什么这条不能只测函数】`PromptBar::DesiredInputHeight` 算得对、
//   `SyncInputHeight` 也写进去了，仍然可能是"没人调用"——0c 记下的那个家族
//   type-newline / send-reset 用 `SynthesizeKey` 验证真实派发；clamp / shrink phases 设置
//   明确文本状态验证尺寸策略。resize-adapt 走 `ProbeResizeClient` 的真实窗口事件链，
//   不手动调用 `SyncInputHeight()`，以验证 resize 回调确实更新了输入框高度。
//
// 【为什么 `shrink` 相是这个功能唯一的负对照】最诱人的错误实现是用
//   `GetMaxScrollOffset() + GetTextAreaHeight()` 当内容高（`TextBox.cpp:541` 的
//   `contentExtent` 式子）。那个式子带 `max(0, ...)` ⇒ **不溢出时恒等于视口高**。
//   用它的实现在所有"变高"相里**全绿**，只有删掉换行时才暴露：
//   框会停在最大高度再也不下来。故 `shrink` 不是补充，它是唯一能打红这个陷阱的方向。
//
// 【为什么还要 `exact-fit` 相】行高是 float（雅黑 13px ≈ 19~20），而
//   `Widget::AutoSize` 是 `static_cast<int>` **截断**（`Widget.cpp`）。
//   若本实现也截断，则"恰好装下"会变成"差一点装下" ⇒ `GetMaxScrollOffset > 0`
//   ⇒ 输入框里冒出一条**不该有的内部滚动条**，且最后一行被切掉零点几像素。
//   判据 = 恰好 N 行时 `GetMaxScrollOffset()` 必须 == 0。
void HarnessApp::RunGrowProbe() {
    if (!m_sess || !m_promptBar || !m_promptBar->input()) {
        m_probeState.growProbeDone = true;
        return;
    }
    // 只在回放模式：live 下发送会真的写进子进程管道，探针不该制造真副作用。
    if (!m_sess->replay) { m_probeState.growProbeDone = true; return; }

    ECDI::TextBox* const input = m_promptBar->input();
    PromptBar* const bar = m_promptBar;

    // 行数 = `\n` 数 + 1（与产品实现同一口径；探针要独立算一遍，否则它只是在读回自己的实现）
    auto linesOf = [](const std::string& text) {
        int n = 1;
        for (char c : text) if (c == '\n') ++n;
        return n;
    };
    // Independent oracle: validate the UI policy rather than reading the product getter back.
    auto expectedMaxForRootHeight = [](int rootH) {
        if (rootH <= 0) return PromptBar::kInputMaxH;
        const float scaled = static_cast<float>(rootH) * (PromptBar::kInputMaxH / 700.0f);
        return std::clamp(static_cast<int>(std::round(scaled)), 46, 260);
    };

    auto snap = [&](const char* phase, const std::string& why) {
        GrowProbeRec rec;
        rec.phase = phase;
        rec.rootH = m_window ? m_window->GetRootWidget().GetHeight() : 0;
        rec.maxInputH = bar->MaxInputHeight();
        rec.inputH = bar->inputHeight();
        rec.barH = bar->GetHeight();
        rec.lines = linesOf(input->GetText());
        // 提示行 / 发送按钮的位置：判"输入框变高后有没有把它们压住"。
        //   ★ 这两个 Y 在本轮之前是硬编码 66 / 58，输入框一变高就会与它重叠——
        //     而那是一次**没有任何读数会报**的重叠（控件都在、只是叠在一起）。
        rec.hintY = -1;
        rec.buttonY = -1;
        if (ECDI::Widget* hint = bar->GetChildAt(0)) {
            // GetChildAt(0) = 输入框；提示行与按钮按 AddChild 顺序排在其后
            (void)hint;
        }
        for (size_t i = 0; i < bar->GetChildCount(); ++i) {
            ECDI::Widget* child = bar->GetChildAt(i);
            if (child == input) continue;
            if (dynamic_cast<ECDI::Button*>(child) && rec.buttonY < 0) {
                rec.buttonY = child->GetY();
            } else if (dynamic_cast<ECDI::Label*>(child)) {
                rec.hintY = child->GetY();
            }
        }
        rec.matched = why.empty();
        rec.firstDivergence = why;
        m_probeState.growProbeLog.push_back(std::move(rec));
    };

    // ★★ 2026-12-02（Composer 单行卡片）：重叠判据随布局换形。
    //   旧形态是「两行卡片」：输入框在上，提示行与按钮在**下面**，所以旧判据
    //   「每个兄弟的 Y ≥ 输入框底边」是一条直的几何约束。
    //   新形态是原型的 `flex; align-items:flex-end`：按钮与输入框**并排**——
    //   y 判据对按钮成了错的类型判断（会恒红）。新判据守住两条真不变量：
    //     ① 提示行仍在卡片**下方**（stacked 的兄弟不许被长高的输入框压住）；
    //     ② 按钮与输入框矩形**不相交**（并排可以，叠住不行——那是文字被盖住）。
    auto tallerInputOverlap = [&](const char* wrapped) -> std::string {
        const ECDI::Rect ir{static_cast<float>(input->GetX()), static_cast<float>(input->GetY()),
                            static_cast<float>(input->GetWidth()), static_cast<float>(input->GetHeight())};
        const int inputBottom = input->GetY() + input->GetHeight();
        for (size_t i = 0; i < bar->GetChildCount(); ++i) {
            ECDI::Widget* child = bar->GetChildAt(i);
            if (child == input || !child->IsVisible()) continue;
            const ECDI::Rect cr{static_cast<float>(child->GetX()), static_cast<float>(child->GetY()),
                                static_cast<float>(child->GetWidth()), static_cast<float>(child->GetHeight())};
            if (dynamic_cast<ECDI::Button*>(child)) {
                if (ECDI::Intersects(ir, cr)) {
                    return std::string("a button is covered by the ") + wrapped +
                           " input (rects intersect: button x=" + std::to_string(child->GetX()) +
                           ", input right=" + std::to_string(input->GetX() + input->GetWidth()) + ")";
                }
                continue;   // 并排：不再要求按钮的 y ≥ 输入框底边
            }
            if (child->GetY() < inputBottom) {
                return std::string("a sibling is overlapped by the ") + wrapped +
                       " input (sibling y=" + std::to_string(child->GetY()) +
                       " < input bottom=" + std::to_string(inputBottom) + ")";
            }
        }
        return {};
    };

    ECDI::Widget* const focusBefore = m_window ? m_window->GetFocusedWidget() : nullptr;

    // 单行基准高：由**产品路径**给出（不是探针自己按行高算的），
    //   这样后面的判据全部相对于它，字体/DPI 变化不会让判据变脆。
    input->SetText("");
    bar->SyncInputHeight();
    const int singleH = bar->inputHeight();
    {
        std::string why;
        if (singleH <= 0) why = "single-line height is not positive";
        snap("baseline", why);
    }

    // ① type-newline：Shift+Enter 打**真按键** ⇒ 必须真的变高。
    //   ★ 这一相考的是"键盘 → 文本变化 → OnTextChanged → SyncInputHeight"整条链。
    {
        input->SetText("line1");
        input->MoveCaretToEnd();
        if (m_window) m_window->SetFocusedWidget(input);
        const int before = bar->inputHeight();
        SynthesizeKey(ECDI::KeyCode::Enter, /*shift=*/true);
        std::string why;
        if (input->GetText().find('\n') == std::string::npos) {
            why = "Shift+Enter did not insert a newline";
        } else if (bar->inputHeight() <= before) {
            why = "the box did not grow after a newline (" + std::to_string(before) + " -> " +
                  std::to_string(bar->inputHeight()) + ")";
        }
        snap("type-newline", why);
    }

    // ② grow：3 行必须比 1 行高，且提示行/按钮**跟着下移**（不是被压住）。
    {
        input->SetText("aa\nbb\ncc");
        bar->SyncInputHeight();
        std::string why;
        const int h3 = bar->inputHeight();
        if (h3 <= singleH) {
            why = "3 lines are not taller than 1 line (" + std::to_string(singleH) + " -> " +
                  std::to_string(h3) + ")";
        }
        // 压住判据：提示行与按钮的 Y 必须 >= 输入框底边
        if (why.empty()) why = tallerInputOverlap("taller");
        snap("grow", why);
    }

    // ③ max-clamp：30 行必须封顶当前 root 高度对应的动态上限。
    const int baseRootH = m_window ? m_window->GetRootWidget().GetHeight() : 0;
    const int expectedBaseMax = expectedMaxForRootHeight(baseRootH);
    {
        std::string many;
        for (int i = 0; i < 30; ++i) {
            if (i) many += '\n';
            many += "x";
        }
        input->SetText(many);
        bar->SyncInputHeight();
        std::string why;
        if (bar->MaxInputHeight() != expectedBaseMax) {
            why = "reported cap at rootH=" + std::to_string(baseRootH) + " is " +
                  std::to_string(bar->MaxInputHeight()) + " (expected " +
                  std::to_string(expectedBaseMax) + ")";
        } else if (bar->inputHeight() != expectedBaseMax) {
            why = "30 lines are not clamped to adaptive max at rootH=" +
                  std::to_string(baseRootH) + " (inputH=" +
                  std::to_string(bar->inputHeight()) + " != " +
                  std::to_string(expectedBaseMax) + ")";
        }
        snap("max-clamp", why);
    }

    // ④ resize-adapt：30 行保持不变，真实改变窗口客户区高度；不手动同步输入框。
    {
        ECDI::Size baseClient{};
        if (m_window) baseClient = m_window->GetPlatformWindow().GetClientSize();
        const int baseClientW = static_cast<int>(baseClient.width);
        const int baseClientH = static_cast<int>(baseClient.height);
        int targetClientH = baseClientH + 140;
        if (expectedMaxForRootHeight(baseRootH + targetClientH - baseClientH) == expectedBaseMax) {
            targetClientH = baseClientH;
            for (int delta = 140; delta <= baseClientH - kMinClientH; delta += 140) {
                const int candidateClientH = baseClientH - delta;
                const int candidateRootH = baseRootH - delta;
                if (expectedMaxForRootHeight(candidateRootH) != expectedBaseMax) {
                    targetClientH = candidateClientH;
                    break;
                }
            }
        }

        std::string why;
        if (!m_window || baseClientW <= 0 || baseClientH <= 0) {
            why = "cannot exercise adaptive cap without a valid platform client size";
            snap("resize-adapt", why);
            snap("resize-return", why);
        } else {
            ProbeResizeClient(baseClientW, targetClientH);
            const int resizedRootH = m_window->GetRootWidget().GetHeight();
            const int expectedResizedMax = expectedMaxForRootHeight(resizedRootH);
            if (resizedRootH == baseRootH) {
                why = "window resize did not change root height (" +
                      std::to_string(baseRootH) + ")";
            } else if (expectedResizedMax == expectedBaseMax) {
                why = "test resize did not cross an adaptive cap step (" +
                      std::to_string(expectedBaseMax) + " -> " +
                      std::to_string(expectedResizedMax) + ")";
            } else if (bar->MaxInputHeight() != expectedResizedMax) {
                why = "reported cap did not follow resized root height (" +
                      std::to_string(bar->MaxInputHeight()) + " != " +
                      std::to_string(expectedResizedMax) + ")";
            } else if (bar->inputHeight() != expectedResizedMax) {
                why = "30-line input did not follow resized cap (" +
                      std::to_string(bar->inputHeight()) + " != " +
                      std::to_string(expectedResizedMax) + ")";
            }
            snap("resize-adapt", why);

            ProbeResizeClient(baseClientW, baseClientH);
            const int returnedRootH = m_window->GetRootWidget().GetHeight();
            const int expectedReturnedMax = expectedMaxForRootHeight(returnedRootH);
            std::string returnWhy;
            if (returnedRootH != baseRootH) {
                returnWhy = "root height did not return after probe resize (" +
                            std::to_string(baseRootH) + " -> " +
                            std::to_string(returnedRootH) + ")";
            } else if (bar->MaxInputHeight() != expectedReturnedMax ||
                       bar->inputHeight() != expectedReturnedMax) {
                returnWhy = "input cap/height did not return with the window (max=" +
                            std::to_string(bar->MaxInputHeight()) + ", input=" +
                            std::to_string(bar->inputHeight()) + ", expected=" +
                            std::to_string(expectedReturnedMax) + ")";
            }
            snap("resize-return", returnWhy);
        }
    }

    // ⑥ send-reset：Enter 发出 ⇒ 高度回到单行。
    //   ★ 这一相考的是 `SetText` 路径：`SetText` 不走 `OnTextChanged`（D7 契约），
    //     所以"发送后清空"这个副作用**必须**在 App 侧显式同步一次。
    //     漏了它的症状：消息发完，框里空了但仍然占着 3 行高，看起来像卡住。
    {
        input->SetText("a\nb\nc");
        bar->SyncInputHeight();
        const int tall = bar->inputHeight();
        input->MoveCaretToEnd();
        if (m_window) m_window->SetFocusedWidget(input);
        SynthesizeKey(ECDI::KeyCode::Enter, /*shift=*/false);
        std::string why;
        if (!input->GetText().empty()) {
            why = "Enter did not send (text is still there)";
        } else if (bar->inputHeight() != singleH) {
            why = "the box did not return to single-line height after sending (" +
                  std::to_string(tall) + " -> " + std::to_string(bar->inputHeight()) +
                  ", expected " + std::to_string(singleH) + ")";
        }
        snap("send-reset", why);
    }

    // ⑦ shrink：删掉换行后必须**变矮**。
    //   ★★ 这是唯一能打红 `max(0, ...)` 陷阱的方向（见本函数头注）。
    {
        input->SetText("aa\nbb\ncc");
        bar->SyncInputHeight();
        const int tall = bar->inputHeight();
        input->SetText("aa");
        bar->SyncInputHeight();
        std::string why;
        if (bar->inputHeight() >= tall) {
            why = "the box did not shrink after the newlines were removed (" +
                  std::to_string(tall) + " -> " + std::to_string(bar->inputHeight()) + ")";
        }
        if (bar->inputHeight() != singleH) {
            if (!why.empty()) why += "; ";
            why += "shrink did not land on the single-line height (" +
                   std::to_string(bar->inputHeight()) + " != " + std::to_string(singleH) + ")";
        }
        snap("shrink", why);
    }

    // ⑧ exact-fit：恰好装下时，`GetMaxScrollOffset()` 必须 == 0。
    //   ★ 取整方向判据（`ceil` vs 截断）。截断实现会在这里多出一条内部滚动条。
    {
        input->SetText("a\nb\nc");
        bar->SyncInputHeight();
        std::string why;
        // GetMaxScrollOffset 是 private；`GetScrollOffsetY`/滚动条可见性是公开观察口。
        //   ★ 用滚动条的可见性做判据：`SyncScrollBar` 的判据正是
        //     `!singleLine && GetMaxScrollOffset() > 0`（`TextBox.cpp:540`），
        //     故"恰好装下 ⇒ 条不可见"与"偏移为 0"是同一件事的两个可观测面。
        if (ECDI::ScrollBar* vbar = input->GetVerticalScrollBar()) {
            if (vbar->IsVisible()) {
                why = "a scrollbar appeared although the content should fit exactly "
                      "(rounding direction is wrong — truncation instead of ceil)";
            }
        }
        if (input->GetScrollOffsetY() != 0.0f) {
            if (!why.empty()) why += "; ";
            why += "scroll offset is not zero (" + std::to_string(input->GetScrollOffsetY()) + ")";
        }
        snap("exact-fit", why);
    }

    // ⑨ wrap-grow（REQ-15）：单行超宽文本（无 \n）自动软折行并撑高输入框。
    //   ★ 核心契约：① 高度必须 > singleH（长成多行）；② 水平偏移 GetScrollOffsetX() == 0（不横滚）；
    //     ③ 兄弟控件（hint/button）未被遮挡。
    const std::string longWrapText =
        "This is an extra long text paragraph without any explicit newline characters "
        "designed specifically to test that TextBox automatically soft-wraps when word-wrap "
        "is enabled, growing the composer box vertically instead of scrolling horizontally.";
    int wrapH = 0;
    {
        input->SetText(longWrapText);
        bar->SyncInputHeight();
        wrapH = bar->inputHeight();
        std::string why;
        if (wrapH <= singleH) {
            why = "soft-wrapped text did not grow the box (" + std::to_string(singleH) +
                  " -> " + std::to_string(wrapH) + ")";
        }
        if (input->GetScrollOffsetX() != 0.0f) {
            if (!why.empty()) why += "; ";
            why += "scroll offset X is not zero (" +
                   std::to_string(input->GetScrollOffsetX()) + ")";
        }
        if (why.empty()) why = tallerInputOverlap("wrapped");
        snap("wrap-grow", why);
    }

    // ⑩ wrap-shrink（REQ-15）：删减软折行文本至不超宽 ⇒ 恢复单行高。
    {
        input->SetText("short text");
        bar->SyncInputHeight();
        std::string why;
        if (bar->inputHeight() >= wrapH) {
            why = "the box did not shrink after deleting wrapped text (" +
                  std::to_string(wrapH) + " -> " + std::to_string(bar->inputHeight()) + ")";
        }
        if (bar->inputHeight() != singleH) {
            if (!why.empty()) why += "; ";
            why += "shrink did not return to single-line height (" +
                   std::to_string(bar->inputHeight()) + " != " + std::to_string(singleH) + ")";
        }
        if (input->GetScrollOffsetX() != 0.0f) {
            if (!why.empty()) why += "; ";
            why += "scroll offset X is not zero (" +
                   std::to_string(input->GetScrollOffsetX()) + ")";
        }
        snap("wrap-shrink", why);
    }

    // ⑪ wrap-resize（REQ-15）：窗口宽度变化时，软折行行数自适应，高度动态跟随重算。
    {
        std::string why;
        ECDI::Size baseClient{};
        if (m_window) baseClient = m_window->GetPlatformWindow().GetClientSize();
        const int baseClientW = static_cast<int>(baseClient.width);
        const int baseClientH = static_cast<int>(baseClient.height);
        if (!m_window || baseClientW <= 0 || baseClientH <= 0) {
            why = "cannot exercise wrap-resize without a valid client size";
            snap("wrap-resize", why);
        } else {
            input->SetText(longWrapText);
            bar->SyncInputHeight();

            // 缩窄窗口宽度（让折行增多，高度更高）
            const int narrowW = std::max(640, baseClientW - 240);
            ProbeResizeClient(narrowW, baseClientH);
            const int narrowH = bar->inputHeight();

            // 拓宽窗口宽度（让折行减少，高度变矮）
            const int wideW = baseClientW + 240;
            ProbeResizeClient(wideW, baseClientH);
            const int wideH = bar->inputHeight();

            if (narrowH <= wideH) {
                why = "narrower window did not produce more visual lines/height than wider window (narrow=" +
                      std::to_string(narrowH) + ", wide=" + std::to_string(wideH) + ")";
            }
            if (input->GetScrollOffsetX() != 0.0f) {
                if (!why.empty()) why += "; ";
                why += "scroll offset X is not zero during wrap-resize (" +
                       std::to_string(input->GetScrollOffsetX()) + ")";
            }

            // 恢复原始窗口尺寸
            ProbeResizeClient(baseClientW, baseClientH);
            snap("wrap-resize", why);
        }
    }

    // 收尾：清干净，恢复焦点（同 `RunHitProbe` / `RunEnterProbe` 的收尾纪律）。
    input->SetText("");
    bar->SyncInputHeight();
    if (m_window) m_window->SetFocusedWidget(focusBefore);

    m_probeState.growProbeDone = true;
    if (m_application) m_application->Exit();
}

// ★★ REQ-14（--valign-probe，2026-10-27）：单行 TextBox 垂直居中的取证。
//
// 【它要回答什么】REQ-14 在框架侧落地（ECDI Phase 37 `verticalAlign`）后，
//   harness 的 7 个单行消费者（composer / 设置 BaseURL+API-key+模型名 /
//   两个挡位框 / 模型浮窗搜索框）改为 Center。本探针证明两件事：
//   ① 交付态**真的居中了**（不只是"样式设了"——那正是 2026-10-26 描边色
//     `borderWidth` 缺伴的教训：设了参数以为它在）；② 读数仪器**有判别力**
//   （Top 强制臂给出剂量对照，而非只有"全绿"一种可能）。
// 【读回仪器】`GetCaretClientGeometry()`——TextBox 的**公开** API，非探针后门：
//   rect.y − 控件绝对 y == `GetTextTopInset()`（Phase 37 △8：Y 恒用 TopInset，
//   与绘制/点击定位同一来源）；rect.h == `GetLineHeight()`（8.5.2 唯一行高来源）。
//   绝对坐标在相减中消去 ⇒ 隐藏浮层里的搜索框同样可读，无需截屏或像素比对
//   （REQ-14 登记里的教训：墨迹包围盒不能判居中，行箱可以——这里读的正是行箱）。
// 【判据】单行框空文本行缓存恒 1 行（RecalculateLines 首行恒 push 0），
//   Center 读数 = p + (H−2p−lineH)/2 = **(H−lineH)/2**——padding 代数消去，
//   判据不需要知道 padding（框架没有公开 GetPadding()，REQ-14 登记的那条
//   缺口就此绕开）。翻转臂 = SetStyle 只覆写对齐一项：Top 读数 = padding；
//   恢复臂要求与首测一致（状态确被还原）。设置框（30/26 高、padding 0）
//   Top=0 < Center=6.5/4.5，判别力直接可读；composer 恰满（29 = 17+6×2）
//   两臂相等——相等本身就是「Top 时也居中」的交付事实，Center 化是把它
//   从巧合钉成契约（将来 padding/行高漂移时不再依赖 29=17+6×2）。
// 【状态纪律】设置面板/模型浮窗用**产品唯一入口**（SetSettingsVisible /
//   SetModelPopupOpen）真开真关；探针在 settle 后同步跑完即 Exit。
void HarnessApp::RunValignProbe() {
    if (!m_sess || !m_sess->replay || !m_window) {
        m_probeState.valignProbeDone = true;
        return;
    }
    auto relCaretY = [](ECDI::TextBox* box) -> int {
        // 只挡空指针：GetWindow() 是 protected，不该（也不能）从这里摸——
        // 窗口在不在由 RunValignProbe 顶部的 m_window 守卫保证。
        if (!box) return -1;
        const ECDI::CaretGeometry g = box->GetCaretClientGeometry();
        const ECDI::Point abs = box->GetAbsolutePosition();
        return static_cast<int>(std::lround(g.rect.y - abs.y));
    };
    auto record = [&](const char* phase, const char* name, ECDI::TextBox* box,
                      const ECDI::Font& font, bool withFlip) {
        ValignProbeRec rec;
        rec.phase = phase;
        rec.box = name;
        std::string bad;
        if (!box) {
            bad = "box pointer is null";
        } else {
            rec.boxH = box->GetHeight();
            rec.relYCenter = relCaretY(box);
            if (rec.relYCenter < 0) {
                bad = "caret geometry unavailable";
            } else {
                ECDI::TextMeasurer& measurer = m_window->GetTextMeasurer();
                const float exactLineH = measurer.LineHeight(font);
                const float overhang = (std::max)(
                    0.0f,
                    measurer.Ascent(font) + measurer.Descent(font) - exactLineH);
                rec.lineH = static_cast<int>(std::lround(
                    box->GetCaretClientGeometry().rect.height));
                // ★ 2026-11-16：对齐 ECDI #92（TextBox::GetTextTopInset）：
                //   框架公式是 `p + max(0, (H - 2p - (lineH + overhang)) / 2)`，
                //   padding 消去后 = `(H - (lineH + overhang)) / 2`（浮点 DIP，不提前把
                //   lineH 舍入再做整数除法，与 GetCaretClientGeometry 一致取 lround）。
                //   GDI 下 Noto Sans SC 存在 3px 下伸溢出（lineH=18, tmHeight=21），
                //   GL 下 overhang=0，两者由同一条 TextMeasurer 公式自动覆盖。
                rec.expectedCenter = static_cast<int>(std::lround(
                    (static_cast<float>(rec.boxH) - (exactLineH + overhang)) / 2.0f));
                if (rec.relYCenter != rec.expectedCenter) {
                    bad = "delivered reading != (H-(lineH+overhang))/2";
                }
            }
            if (withFlip && bad.empty()) {
                box->SetStyle(ECDI::TextBoxStyleOverride{
                    .verticalAlign = ECDI::VerticalAlignment::Top});
                rec.relYTop = relCaretY(box);
                box->SetStyle(ECDI::TextBoxStyleOverride{
                    .verticalAlign = ECDI::VerticalAlignment::Center});
                rec.relYRestored = relCaretY(box);
                if (rec.relYTop < 0 || rec.relYRestored < 0) {
                    bad = "flip-arm caret geometry unavailable";
                } else if (rec.relYRestored != rec.relYCenter) {
                    bad = "restore reading != delivered reading";
                } else if (rec.relYTop > rec.relYCenter) {
                    // Top inset = padding；Center = padding + max(0, 余量/2) ≥ Top。
                    bad = "Top reading exceeds Center reading";
                }
            }
        }
        rec.matched = bad.empty();
        rec.firstDivergence = bad;
        m_probeState.valignProbeLog.push_back(std::move(rec));
    };

    // ① composer：翻转臂（恰满盒子两臂预期相等——相等即居中事实）。
    if (m_promptBar) {
        record("composer-flip", "composer", m_promptBar->input(),
               PromptBar::InputFont(), true);
    }
    // ② 设置面板（产品唯一入口真开真关）：三个字段框（30 高）。
    {
        const bool was = m_hud.settingsPanel && m_hud.settingsPanel->IsVisible();
        SetSettingsVisible(true);
        const ECDI::Font defaultFont{};
        record("settings-fields", "base-url", m_hud.settingsBase, defaultFont, false);
        record("settings-fields", "api-key", m_hud.settingsKey, defaultFont, false);
        record("settings-fields", "model-name", m_hud.settingsModel, defaultFont, false);
        // ③ 挡位框（26 高）：翻转臂放这里——内容不超屏，Top/Center 必然分离，
        //    剂量对照（0 → 4.5）由本相给出。
        record("settings-steppers", "ctx", m_hud.settingsContext, defaultFont, true);
        record("settings-steppers", "max-out", m_hud.settingsMaxOut, defaultFont, false);
        SetSettingsVisible(was);
    }
    // ④ 模型浮窗搜索框（26 高；隐藏态下相对读数同样成立——绝对坐标相消）。
    {
        const bool was = m_hud.modelPopup && m_hud.modelPopup->IsVisible();
        SetModelPopupOpen(true);
        record("model-search", "search", m_hud.modelSearch, ECDI::Font{}, false);
        SetModelPopupOpen(was);
    }

    m_probeState.valignProbeDone = true;
    if (m_application) m_application->Exit();
}

// ★★ P4 Phase A（--jump-probe，2026-10-25）：「跳到最新」按钮判据。
//
// 【它要回答什么】① 按钮显隐与贴底态**恒一致**（不变量）；② 点击**真的回底**；
//   ③ 上翻后按钮**真的出现**（滚轮路径接上了刷新）。
// ★ 全部走**真实派发链**（OnEvent 合成滚轮 / SynthesizeClickAt 合成点击），
//     不直接调 SetContentOffset/RefreshJumpButton——直接调会把"事件真的会触发
//     按钮刷新吗"整个绕过（同 SynthesizeKey 的纪律）。
// 【为什么不假设"加载完 = 贴底"】instant 装载大夹具是**一个 tick 填满全部行**，
//   填之前 offset=0 不在底部 ⇒ FollowTailIfPinned 判非 pinned、不跟随——这是
//   既有行为（也正因如此大夹具加载后停在顶部，需要本按钮"点得回"）。
//   故探针以「点击到尾」为起点造出贴底态，再验上翻/回打的往返闭环。
void HarnessApp::RunJumpProbe() {
    if (!m_sess || !m_sess->replay || !m_scroll || !m_hud.jumpLatest) {
        m_probeState.jumpProbeDone = true;
        return;
    }
    auto snap = [&](const char* phase) {
        JumpProbeRec rec;
        rec.phase = phase;
        rec.offset = m_scroll->GetScrollOffsetY();
        rec.maxOffset = m_scroll->GetMaxOffsetY();
        rec.visible = m_hud.jumpLatest->IsVisible();
        // 不变量：显隐 == 离开贴底带 ∧ 有可滚内容。
        const bool pinned = rec.offset >= rec.maxOffset - kPinThreshold;
        rec.matched = (rec.visible == (!pinned && rec.maxOffset > 0));
        if (!rec.matched) rec.note = "visibility diverges from pinned state";
        m_probeState.jumpProbeLog.push_back(std::move(rec));
        return m_probeState.jumpProbeLog.back().matched;
    };
    auto clickJumpButton = [&]() {
        ECDI::Button* const btn = m_hud.jumpLatest;
        const ECDI::Point bAbs = btn->GetAbsolutePosition();
        SynthesizeClickAt(static_cast<int>(bAbs.x) + btn->GetWidth() / 2,
                          static_cast<int>(bAbs.y) + btn->GetHeight() / 2);
    };
    // 焦点复原同 RunHitProbe 的收尾纪律（点击把焦点挪到按钮 ⇒ caret 闪烁停 ⇒
    // paints 相位扰动）。
    ECDI::Widget* const focusBefore =
        m_window ? m_window->GetFocusedWidget() : nullptr;

    const int maxY0 = m_scroll->GetMaxOffsetY();
    if (maxY0 <= kPinThreshold + 2 * m_scroll->GetScrollStep()) {
        // 夹具内容装不满视口（或差一两滚就没滚动范围）⇒ 往返闭环造不出区分力，
        // 如实记 skipped（不许静默绿——那是"探针没跑"伪装成"判据通过"）。
        JumpProbeRec rec;
        rec.phase = "skipped-short-fixture";
        rec.offset = m_scroll->GetScrollOffsetY();
        rec.maxOffset = maxY0;
        rec.visible = m_hud.jumpLatest->IsVisible();
        rec.matched = false;
        rec.note = "fixture content fits viewport; no scroll range to probe";
        m_probeState.jumpProbeLog.push_back(std::move(rec));
        m_probeState.jumpProbeDone = true;
        if (m_application) m_application->Exit();
        return;
    }

    // ① 初始一致性（无论停在顶部还是尾部，显隐必须与贴底态一致）。
    snap("initial-consistency");

    // ② 点击回底：从任何状态点按钮 ⇒ offset 到底 ∧ 按钮隐藏。
    clickJumpButton();
    if (snap("after-click-tail")) {
        JumpProbeRec& r = m_probeState.jumpProbeLog.back();
        if (r.offset != r.maxOffset) {
            r.matched = false;
            r.note = "click did not jump to tail";
        }
    }

    // ③ 合成两次向上滚轮（各 40px，共 80 > kPinThreshold=60）⇒ 按钮出现 ∧
    //   离开贴底带。滚轮走 OnEvent——HarnessApplication::OnMouseWheel 先让基类
    //   滚、再刷新按钮，这正是被测路径。
    const ECDI::Point abs = m_scroll->GetAbsolutePosition();
    const int cx = static_cast<int>(abs.x) + m_scroll->GetWidth() / 2;
    const int cy = static_cast<int>(abs.y) + m_scroll->GetHeight() / 2;
    for (int i = 0; i < 2; ++i) {
        ECDI::MouseWheelEvent wheel(m_window, cx, cy, +120);
        m_application->OnEvent(wheel);
    }
    // ★★ 2026-11-26：新版 ECDI 的 ScrollView 滚轮走平滑滚动动画（180ms EaseOut）；
    //   探针运行在单次 tick 内，确定性推进动画管理器至终点，再触发与 OnTimer 同源的
    //   脏检查刷新「跳到最新」按钮。
    if (m_window) {
        m_window->GetAnimationManager().Tick(std::chrono::milliseconds(300));
    }
    DirtyRefreshJumpButton();
    if (snap("after-wheel-up")) {
        JumpProbeRec& r = m_probeState.jumpProbeLog.back();
        if (r.offset >= r.maxOffset - kPinThreshold) {
            r.matched = false;
            r.note = "wheel did not move offset away from tail";
        }
    }

    // ④ 再点一次：往返闭环（回底 ∧ 隐藏）。
    clickJumpButton();
    if (snap("after-click-again")) {
        JumpProbeRec& r = m_probeState.jumpProbeLog.back();
        if (r.offset != r.maxOffset) {
            r.matched = false;
            r.note = "click did not jump to tail";
        }
    }

    if (m_window && focusBefore) m_window->SetFocusedWidget(focusBefore);
    m_probeState.jumpProbeDone = true;
    if (m_application) m_application->Exit();
}

// ★★ P4 Phase B（--key-probe，2026-10-25）：全局快捷键判据。
//
// 【它要回答什么】① Ctrl 组合在焦点控件（输入框）手里时**仍然生效**——
//   拦截发生在 Application::OnKeyDown 派发之前；② 模型位与控件位 A==B；
//   ③ Esc 按优先级逐层关；④ 未列入全局表的键照常到达焦点控件（不悬空拦截）。
// ★ 全部走 SynthesizeKey（真实派发链，拦截器在链上被真实穿过）。
void HarnessApp::RunKeyProbe() {
    if (!m_sess || !m_sess->replay) { m_probeState.keyProbeDone = true; return; }
    auto snap = [&](const char* phase) -> KeyProbeRec& {
        KeyProbeRec rec;
        rec.phase = phase;
        rec.sidebarVisible = m_sidebarVisible;
        rec.sidebarShown = m_hud.sidebar ? m_hud.sidebar->IsVisible() : false;
        rec.settingsVisible = m_settingsVisible;
        rec.settingsShown = m_hud.settingsPanel ? m_hud.settingsPanel->IsVisible() : false;
        rec.menuOpen = m_moreMenuOpen;
        rec.menuShown = m_hud.moreMenu ? m_hud.moreMenu->IsVisible() : false;
        rec.sessionCount = m_sessions.size();
        m_probeState.keyProbeLog.push_back(std::move(rec));
        return m_probeState.keyProbeLog.back();
    };

    // 前置：任何按键之前，三对模型位/控件位必须已经一致——否则后面的 A==B 全免谈。
    {
        KeyProbeRec& r = snap("baseline-consistency");
        r.matched = (r.sidebarVisible == r.sidebarShown) &&
                    (r.settingsVisible == r.settingsShown) &&
                    (r.menuOpen == r.menuShown);
        if (!r.matched) r.note = "model/widget visibility diverge before any key";
    }
    const bool sidebarAtStart = m_sidebarVisible;
    const size_t sessionsAtStart = m_sessions.size();
    ECDI::TextBox* const input = m_promptBar ? m_promptBar->input() : nullptr;
    ECDI::Widget* const focusBefore =
        m_window ? m_window->GetFocusedWidget() : nullptr;

    // ① Ctrl+B 两态往返（焦点在输入框 / 在别处）。
    if (m_window && input) m_window->SetFocusedWidget(input);
    SynthesizeKey(ECDI::KeyCode::B, false, ECDI::KeyModifier::Ctrl);
    {
        KeyProbeRec& r = snap("ctrl-b-focused");
        r.matched = (m_sidebarVisible != sidebarAtStart) &&
                    (r.sidebarVisible == r.sidebarShown);
        if (!r.matched) r.note = "sidebar did not toggle (or A!=B) while input focused";
    }
    SynthesizeKey(ECDI::KeyCode::B, false, ECDI::KeyModifier::Ctrl);
    {
        KeyProbeRec& r = snap("ctrl-b-focused-back");
        r.matched = (m_sidebarVisible == sidebarAtStart) &&
                    (r.sidebarVisible == r.sidebarShown);
        if (!r.matched) r.note = "sidebar did not toggle back";
    }
    // 焦点移出输入框（顶栏按钮——Button 可聚焦、且不在转录子树里）。
    if (m_window && m_hud.sidebarToggle) m_window->SetFocusedWidget(m_hud.sidebarToggle);
    SynthesizeKey(ECDI::KeyCode::B, false, ECDI::KeyModifier::Ctrl);
    {
        KeyProbeRec& r = snap("ctrl-b-unfocused");
        r.matched = (m_sidebarVisible != sidebarAtStart) &&
                    (r.sidebarVisible == r.sidebarShown);
        if (!r.matched) r.note = "sidebar did not toggle with focus outside input";
    }
    SynthesizeKey(ECDI::KeyCode::B, false, ECDI::KeyModifier::Ctrl);
    {
        KeyProbeRec& r = snap("ctrl-b-unfocused-back");
        r.matched = (m_sidebarVisible == sidebarAtStart) &&
                    (r.sidebarVisible == r.sidebarShown);
        if (!r.matched) r.note = "sidebar did not toggle back (unfocused)";
    }

    // ② Ctrl+, 开设置 → Esc 关（A==B 双向）。
    SynthesizeKey(ECDI::KeyCode::Comma, false, ECDI::KeyModifier::Ctrl);
    {
        KeyProbeRec& r = snap("ctrl-comma");
        r.matched = m_settingsVisible && (r.settingsVisible == r.settingsShown);
        if (!r.matched) r.note = "Ctrl+Comma did not open settings (or A!=B)";
    }
    SynthesizeKey(ECDI::KeyCode::Escape);
    {
        KeyProbeRec& r = snap("esc-settings");
        r.matched = !m_settingsVisible && (r.settingsVisible == r.settingsShown);
        if (!r.matched) r.note = "Esc did not close settings (or A!=B)";
    }

    // ③ Esc 优先级：设置+菜单同开 ⇒ 第一次 Esc 只关设置（负对照：无分层时
    //   这两相读数区分不出"一次全关"）⇒ 第二次关菜单。
    SynthesizeKey(ECDI::KeyCode::Comma, false, ECDI::KeyModifier::Ctrl);
    SetMoreMenuOpen(true);
    SynthesizeKey(ECDI::KeyCode::Escape);
    {
        KeyProbeRec& r = snap("esc-priority-1");
        r.matched = !m_settingsVisible && m_moreMenuOpen &&
                    (r.menuOpen == r.menuShown);
        if (!r.matched) r.note = "first Esc should close settings but keep menu";
    }
    SynthesizeKey(ECDI::KeyCode::Escape);
    {
        KeyProbeRec& r = snap("esc-priority-2");
        r.matched = !m_moreMenuOpen && !m_settingsVisible &&
                    (r.menuOpen == r.menuShown);
        if (!r.matched) r.note = "second Esc should close menu";
    }

    // ④ Ctrl+N：新建会话（回放模式 = 空会话，不拉真进程）⇒ 会话数 +1。
    SynthesizeKey(ECDI::KeyCode::N, false, ECDI::KeyModifier::Ctrl);
    {
        KeyProbeRec& r = snap("ctrl-n");
        r.matched = (m_sessions.size() == sessionsAtStart + 1);
        if (!r.matched) r.note = "Ctrl+N did not create a session";
    }

    // ⑤ passthrough 负对照：焦点回输入框填字后按 Backspace ⇒ 文本真的少一字符
    //   ——证明未列入全局表的键照常派给焦点控件（拦截器不悬空）。
    if (input) {
        if (m_window) m_window->SetFocusedWidget(input);
        input->SetText("ab");
        input->MoveCaretToEnd();
        SynthesizeKey(ECDI::KeyCode::Backspace);
        KeyProbeRec& r = snap("passthrough");
        r.inputText = input->GetText();
        r.matched = (r.inputText == "a");
        if (!r.matched) r.note = "Backspace did not reach the TextBox";
        input->SetText("");
    }

    // 收尾：还原所有被探针改过的全局态（侧栏/设置/菜单/焦点）。
    SetSettingsVisible(false);
    SetMoreMenuOpen(false);
    SetSidebarVisible(sidebarAtStart);
    if (m_window && focusBefore) m_window->SetFocusedWidget(focusBefore);
    m_probeState.keyProbeDone = true;
    if (m_application) m_application->Exit();
}



// ── 摘要段（Stage 4：从 WriteSummary 搬出，块体逐字未改）──────────────────
void HarnessApp::AppendJumpProbeSummary(std::string& json) {
    json += "  \"jumpProbe\": [";
    for (size_t i = 0; i < m_probeState.jumpProbeLog.size(); ++i) {
        const JumpProbeRec& r = m_probeState.jumpProbeLog[i];
        json += (i ? ", " : "");
        char b[512];
        std::snprintf(b, sizeof(b),
                      "{\"phase\": \"%s\", \"visible\": %s, \"offset\": %d, "
                      "\"maxOffset\": %d, \"matched\": %s, \"note\": \"%s\"}",
                      r.phase.c_str(), r.visible ? "true" : "false",
                      r.offset, r.maxOffset,
                      r.matched ? "true" : "false", r.note.c_str());
        json += b;
    }
    json += "],\n";
}

void HarnessApp::AppendKeyProbeSummary(std::string& json) {
    json += "  \"keyProbe\": [";
    for (size_t i = 0; i < m_probeState.keyProbeLog.size(); ++i) {
        const KeyProbeRec& r = m_probeState.keyProbeLog[i];
        json += (i ? ", " : "");
        char b[640];
        std::snprintf(b, sizeof(b),
                      "{\"phase\": \"%s\", \"sidebarVisible\": %s, "
                      "\"sidebarShown\": %s, \"settingsVisible\": %s, "
                      "\"settingsShown\": %s, \"menuOpen\": %s, "
                      "\"menuShown\": %s, \"sessionCount\": %zu, "
                      "\"inputText\": \"%s\", \"matched\": %s, \"note\": \"%s\"}",
                      r.phase.c_str(),
                      r.sidebarVisible ? "true" : "false",
                      r.sidebarShown ? "true" : "false",
                      r.settingsVisible ? "true" : "false",
                      r.settingsShown ? "true" : "false",
                      r.menuOpen ? "true" : "false",
                      r.menuShown ? "true" : "false",
                      r.sessionCount, r.inputText.c_str(),
                      r.matched ? "true" : "false", r.note.c_str());
        json += b;
    }
    json += "],\n";
}

void HarnessApp::AppendEnterProbeSummary(std::string& json) {
    json += "  \"enterProbe\": [";
    auto escE = [](const std::string& in) {
        std::string out;
        out.reserve(in.size() + 8);
        for (unsigned char c : in) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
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
    for (size_t i = 0; i < m_probeState.enterProbeLog.size(); ++i) {
        const EnterProbeRec& r = m_probeState.enterProbeLog[i];
        json += (i ? ", " : "");
        char b[512];
        std::snprintf(b, sizeof(b),
                      "{\"phase\": \"%s\", \"promptCount\": %zu, "
                      "\"inputText\": \"%s\", \"noticeRows\": %zu, "
                      "\"sent\": %s, \"matched\": %s, \"firstDivergence\": \"%s\"}",
                      r.phase.c_str(), r.promptCount, escE(r.inputText).c_str(),
                      r.noticeRows, r.sent ? "true" : "false",
                      r.matched ? "true" : "false",
                      escE(r.firstDivergence).c_str());
        json += b;
    }
    json += "],\n";
}

void HarnessApp::AppendGrowProbeSummary(std::string& json) {
    json += "  \"growProbe\": [";
    auto escG = [](const std::string& in) {
        std::string out;
        out.reserve(in.size() + 8);
        for (unsigned char c : in) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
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
    for (size_t i = 0; i < m_probeState.growProbeLog.size(); ++i) {
        const GrowProbeRec& r = m_probeState.growProbeLog[i];
        json += (i ? ", " : "");
        char b[512];
        std::snprintf(b, sizeof(b),
                      "{\"phase\": \"%s\", \"rootH\": %d, \"maxInputH\": %d, "
                      "\"inputH\": %d, \"barH\": %d, \"lines\": %d, "
                      "\"hintY\": %d, \"buttonY\": %d, \"matched\": %s, "
                      "\"firstDivergence\": \"%s\"}",
                      r.phase.c_str(), r.rootH, r.maxInputH, r.inputH, r.barH, r.lines,
                      r.hintY, r.buttonY,
                      r.matched ? "true" : "false",
                      escG(r.firstDivergence).c_str());
        json += b;
    }
    json += "],\n";
}

void HarnessApp::AppendValignProbeSummary(std::string& json) {
    json += "  \"valignProbe\": [";
    auto escV = [](const std::string& in) {
        std::string out;
        out.reserve(in.size() + 8);
        for (unsigned char c : in) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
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
    for (size_t i = 0; i < m_probeState.valignProbeLog.size(); ++i) {
        const ValignProbeRec& r = m_probeState.valignProbeLog[i];
        json += (i ? ", " : "");
        char b[512];
        std::snprintf(b, sizeof(b),
                      "{\"phase\": \"%s\", \"box\": \"%s\", \"boxH\": %d, "
                      "\"lineH\": %d, \"relYTop\": %d, \"relYCenter\": %d, "
                      "\"relYRestored\": %d, \"expectedCenter\": %d, "
                      "\"matched\": %s, \"firstDivergence\": \"%s\"}",
                      r.phase.c_str(), r.box.c_str(), r.boxH, r.lineH,
                      r.relYTop, r.relYCenter, r.relYRestored, r.expectedCenter,
                      r.matched ? "true" : "false",
                      escV(r.firstDivergence).c_str());
        json += b;
    }
    json += "],\n";
}

