// ============================================================
// 待办清单行（`todo_write`，2026-12-05）
// ------------------------------------------------------------
// 为什么要单独一个文件：清单行的**内容生成**（解析 args → 多行文本 + spans）
//   是一件纯函数，而它要处理三态、截断、码点索引三件容易写错的事；
//   把它和建行/合并混在 AppTranscript.cpp 里，改一次清单样式要滚过 300 行
//   与它无关的协议分支。
//
// ★ 协议零改动：清单就是一件普通工具（`tool_call.name = "todo_write"`），
//   这里只是**显示层**的解读。旧 GUI 不认识这个名字 ⇒ 走兜底分支渲染成
//   普通工具行，不崩、不误读（`AppTranscript.cpp` 的 else 分支已如此）。
//
// ★ 合并语义（这条最容易搞错）：`todo_write` 每次是**整表覆盖**，但转录是
//   append-only ⇒ 一次多步任务会留下 10 条 call + 10 条 result。界面上必须
//   只保留**最后一条**，否则「进度」就散成了十张互相矛盾的快照。
//   `ApplyTodoVisibility` 是这件事的**唯一**实现：它只做「额外隐藏」，
//   绝不 SetVisible(true)——折叠（ApplyFoldVisibility）是更外层的可见性，
//   两者若各自赋值就会互相把对方的行翻出来。
// ============================================================

#include "App.h"
#include "AppInternal.h"
#include "Json.h"
#include "ThemeUsing.h"
#include "Transcript.h"
#include "UiKit.h"

#include "ECDI/Theme/PanelStyle.h"
#include "ECDI/Widget/CollapsiblePanel.h"
#include "ECDI/Widget/Label.h"
#include "ECDI/Widget/ScrollView.h"
#include "ECDI/Widget/TextSpan.h"

#include <algorithm>
#include <string>
#include <vector>

using harness::internal::Pick;
using harness::internal::kProbeInk;

namespace {

constexpr size_t kTodoShowMax = 12;   // 清单卡最多显示多少项（更多就只报个数）
constexpr size_t kTodoMaxItems = 50;  // 与 core todo.go todoMaxItems 一致

std::string TrimTodoAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

struct TodoViewItem {
    std::string content;
    std::string status;
};

// CodepointCount：UTF-8 码点数。`Transcript.cpp` 里有一份同名逻辑，但那在
//   匿名命名空间内（跨 TU 不可见）；这里只需计数，不值得为它新开一个公共头。
size_t CodepointCount(const std::string& utf8) {
    size_t cps = 0;
    for (size_t i = 0; i < utf8.size();) {
        const unsigned char c = static_cast<unsigned char>(utf8[i]);
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (i + len > utf8.size()) len = utf8.size() - i;
        ++cps;
        i += len;
    }
    return cps;
}

bool IsTodoStatus(const std::string& s) {
    return s == "pending" || s == "in_progress" || s == "completed";
}

// ParseTodoArgs：`argsPretty`（core 原样下发的 args）→ 清单项。
//
// ★ 与 core 的 `parseTodos` 是**独立的两份实现**，这是刻意的：
//   core 的那份决定「准不准写」（fail-closed，回 ok:false），
//   这里的这份决定「怎么显示」。GUI 不因为 core 的校验通过就信任字段——
//   回放夹具也可能来自别处。任何一处不合法 ⇒ 整体放弃解析（回 false），
//   由调用方退回普通工具行显示（那是最诚实的降级：原文还在，只是没有清单）。
bool ParseTodoArgs(const std::string& argsPretty, std::vector<TodoViewItem>& out) {
    out.clear();
    json::Value root;
    std::string err;
    if (!json::Parse(argsPretty, root, err)) return false;
    if (!root.IsObject()) return false;
    const json::Value* todos = root.Find("todos");
    if (!todos || !todos->IsArray()) return false;
    if (todos->array.size() > kTodoMaxItems) return false;
    for (const json::Value& v : todos->array) {
        if (!v.IsObject()) return false;
        const std::string content = TrimTodoAscii(v.GetString("content"));
        const std::string status = TrimTodoAscii(v.GetString("status"));
        if (content.empty() || !IsTodoStatus(status)) return false;
        out.push_back({content, status});
    }
    return true;
}

bool ParseTodoBlock(const Block& block, std::vector<TodoViewItem>& out) {
    if (block.ended && !block.ok) {
        out.clear();
        return false;
    }
    return ParseTodoArgs(block.argsPretty, out);
}

// CountTodo：完成 / 进行中 / 待办。
void CountTodo(const std::vector<TodoViewItem>& items, int& done, int& doing) {
    done = doing = 0;
    for (const auto& it : items) {
        if (it.status == "completed") ++done;
        else if (it.status == "in_progress") ++doing;
    }
}

// todoGlyph：勾选框用 **ASCII 方括号**而不是 ✓ / ▸ / ○。
//   ★ 理由是可对齐性：等宽字体里 `[x]` / `[~]` / `[ ]` 宽度恒等，而 ✓(U+2713)
//     与 ○(U+25CB) 会走字体链接、宽度不一 ⇒ 三行缩进参差。清单的重点是
//     「一眼看出还剩几项」，不是装饰。
const char* TodoGlyph(const std::string& status) {
    if (status == "completed") return "[x]";
    if (status == "in_progress") return "[~]";
    return "[ ]";
}

// BuildTodoBody：多行正文 + 逐行 span（完成项删除线 + 置灰，进行中项 accent）。
//   ★ span 的坐标是**码点**（TextSpan.h:38），换行符也占一个码点，必须计入，
//     否则第二条之后的所有制样式都会整体错位一格。
std::string BuildTodoBody(const std::vector<TodoViewItem>& items,
                          const ECDI::Color& ink, const ECDI::Color& muted,
                          const ECDI::Color& accent,
                          std::vector<ECDI::TextSpan>& spans) {
    std::string body;
    size_t cp = 0;
    const size_t shown = items.size() < kTodoShowMax ? items.size() : kTodoShowMax;
    for (size_t i = 0; i < shown; ++i) {
        const TodoViewItem& it = items[i];
        std::string line = std::string(TodoGlyph(it.status)) + " " + it.content;
        ECDI::TextSpan span;
        span.startCp = cp;
        span.cpCount = CodepointCount(line);
        if (it.status == "completed") {
            span.style.foreground = muted;
            span.style.strikethrough = true;
        } else if (it.status == "in_progress") {
            span.style.foreground = accent;
        } else {
            span.style.foreground = ink;
        }
        spans.push_back(span);
        cp += span.cpCount;
        body += line;
        if (i + 1 < shown) {
            body += "\n";
            ++cp;   // 换行符也是码点
        }
    }
    if (items.size() > shown) {
        const std::string more = "\n… 余 " + std::to_string(items.size() - shown) + " 项";
        ECDI::TextSpan span;
        span.startCp = cp + 1;   // 跳过前导换行
        span.cpCount = CodepointCount(more) - 1;
        span.style.foreground = muted;
        spans.push_back(span);
        body += more;
    }
    return body;
}

}   // namespace

// BuildTodoRow：把一条 `todo_write` 的 **tool_call** 块建成清单卡。
//
// ★ 结构**与工具行逐字同构**（标题按钮 + CollapsiblePanel + 展开体 Label）：
//   Relayout / ToggleRow / BindCollapsible / 滚动 / 命中测试全部沿用既有那套
//   （它们已被 40 个探针覆盖）。差异只在两处：正文来自清单而不是 args，
//   默认展开（见 CreateBlockRow）。
std::unique_ptr<ECDI::Widget> HarnessApp::BuildTodoRow(const Block& block, RowRec& rec) {
    const ECDI::Color bg = Pick(m_options.probeContrast, kContentBg, harness::internal::kProbeBg);
    const ECDI::Color ink = Pick(m_options.probeContrast, kDarkInk, kProbeInk);
    const ECDI::Color muted = Pick(m_options.probeContrast, kDarkMuted, kProbeInk);
    const ECDI::Color accent = Pick(m_options.probeContrast, kDarkAccent, kProbeInk);

    auto panel = std::make_unique<ECDI::Panel>();
    rec.tool = true;
    rec.blockId = block.id;
    rec.ended = block.ended;
    rec.baseBorderW = 0.0f;
    rec.baseBorderColor = bg;
    panel->SetStyle(ECDI::PanelStyleOverride{
        .background = bg, .cornerRadius = 0.0f, .borderWidth = 0.0f, .borderColor = bg});

    auto header = std::make_unique<uikit::SpinnerButton>(
        TodoHeaderText(block), "点击展开 / 收起",
        [this](uikit::TipButton* b) { ShowTooltipFor(b, b->tip()); },
        [this](uikit::TipButton*) { HideTooltip(); });
    rec.headerBtn = header.get();
    rec.spinner = header.get();
    header->SetTextColor((block.ended && !block.ok) ? kErrorDark : accent);
    {
        ECDI::Font f = harness::SansFont(14.0f);
        header->SetFont(f);
        header->SetSpinFont(f);
    }
    header->SetStyle(ECDI::ButtonStyleOverride{
        .background = bg,
        .border = bg,
        .borderWidth = 0.0f,
        .cornerRadius = 0.0f,
        .pressedBackground = Pick(m_options.probeContrast, kToolHeaderPressed, harness::internal::kProbeBg),
        .hoverBackground = Pick(m_options.probeContrast, kToolHeaderHover, harness::internal::kProbeBg),
        .textAlignment = ECDI::TextAlignment::Left});
    panel->AddChild(std::move(header));

    auto body = std::make_unique<ECDI::CollapsiblePanel>();
    rec.body = body.get();
    body->SetExpandDirection(ECDI::ExpandDirection::Down);
    body->SetStyle(ECDI::PanelStyleOverride{
        .background = bg, .cornerRadius = 0.0f, .borderWidth = 0.0f, .borderColor = bg});

    std::vector<TodoViewItem> items;
    std::vector<ECDI::TextSpan> spans;
    std::string text;
    if (ParseTodoBlock(block, items)) {
        text = BuildTodoBody(items, ink, muted, accent, spans);
    } else {
        // 参数不合法（core 已回 ok:false 的那种）：**照原样贴出 args**。
        //   不编一份「空清单」——那会让用户以为模型确实什么都没写。
        text = "（清单参数无法解析，原始参数如下）\n" + block.argsPretty;
        spans.clear();
    }

    auto label = std::make_unique<ECDI::Label>();
    rec.label = label.get();
    if (spans.empty()) {
        label->SetText(text);
    } else {
        label->SetStyledText(text, spans);
    }
    label->SetTextColor(ink);
    label->SetWordWrap(true);
    label->SetFont(harness::MonoFont(14.0f));
    body->GetContent()->AddChild(std::move(label));
    if (rec.expanded) body->SetExpanded(true);   // 未挂树时瞬时生效（无动画）

    panel->AddChild(std::move(body));
    return panel;
}

// TodoHeaderText：`› 待办 1/3`。失败（block_end ok=false）由调用方转错误色。
//
// ★ 不用 `ToolTitle`：那个口回的是工具名 + summary，而清单的摘要对用户
//   没有意义（「待办清单已更新：3 项…」是给模型看的）。进度才是标题该说的。
std::string HarnessApp::TodoHeaderText(const Block& block) {
    std::vector<TodoViewItem> items;
    if (!ParseTodoBlock(block, items)) return "› 待办（参数无效）";
    if (items.empty()) return "› 待办（已清空）";
    int done = 0, doing = 0;
    CountTodo(items, done, doing);
    return "› 待办 " + std::to_string(done) + "/" + std::to_string(items.size());
}

// TodoOwnerCallId：一个块归属哪个 `todo_write` call（空 = 与本功能无关）。
//   ★ `tool_result` 靠 `forId` 回溯；I7 保证它指向已存在的块，但这里仍做空判。
std::string HarnessApp::TodoOwnerCallId(const Block& block) const {
    if (block.kind == "tool_call" && block.name == "todo_write") return block.id;
    if (block.kind == "tool_result") {
        if (!m_sess) return std::string();
        if (const Block* call = m_sess->transcript.FindBlock(block.forId)) {
            if (call->kind == "tool_call" && call->name == "todo_write") return call->id;
        }
    }
    return std::string();
}

// TodoRowIsList：这次调用能否解析成清单（false ⇒ 界面按「参数无效」显示）。
bool HarnessApp::TodoRowIsList(const std::string& callId) const {
    if (!m_sess || callId.empty()) return false;
    const Block* call = m_sess->transcript.FindBlock(callId);
    if (!call) return false;
    std::vector<TodoViewItem> items;
    return ParseTodoBlock(*call, items);
}

// ApplyTodoVisibility：T2 模式下，所有**合法** `todo_write` 调用与结果行都从转录中隐藏
// （由上方浮动待办条 `dockedTodoBar` 唯一承接），只把**非法**调用（参数无效）留在转录里。
void HarnessApp::ApplyTodoVisibility() {
    if (!m_sess) return;

    for (RowRec& r : m_sess->rows) {
        if (r.blockId.empty() || !r.panel) continue;
        const Block* b = m_sess->transcript.FindBlock(r.blockId);
        if (!b) continue;
        const std::string owner = TodoOwnerCallId(*b);
        if (owner.empty()) continue;
        // 合法 todo_write（call + result）一律隐去，避免在转录中刷屏；
        // 非法调用保留可见（错误现场必须看得见）。
        const bool hide = TodoRowIsList(owner);
        if (r.todoHidden == hide) continue;
        r.todoHidden = hide;
        r.layoutDirty = true;
        if (hide && r.panel) {
            r.panel->SetVisible(false);
            r.panel->Invalidate();
        }
    }
}

void HarnessApp::LayoutDockedTodoBar() {
    if (!m_hud.dockedTodoBar || !m_hud.dockedTodoCard || !m_hud.dockedTodoBar->IsVisible()) return;
    const int barW = m_hud.dockedTodoBar->GetWidth() > 0
                         ? m_hud.dockedTodoBar->GetWidth()
                         : (m_counting ? m_counting->GetWidth() : 600);
    constexpr int padX = 12;
    constexpr int headerH = 30;
    constexpr int dismissW = 24;
    const int availW = std::max(0, barW - 2 * padX);
    const int cardW = std::max(260, std::min(availW, TranscriptLayoutWidth()));
    const int cardX = std::max(0, (barW - cardW) / 2);

    const bool expanded = m_sess && m_sess->todoBarExpanded &&
                          m_hud.dockedTodoScroll && m_hud.dockedTodoBody;
    int bodyH = 0;
    if (expanded) {
        const int wrapW = std::max(120, cardW - 24);
        m_hud.dockedTodoBody->SetWordWrap(true);
        m_hud.dockedTodoBody->SetSize(wrapW, m_hud.dockedTodoBody->GetHeight());
        m_hud.dockedTodoBody->AutoSize();
        const int contentH = std::max(18, m_hud.dockedTodoBody->GetHeight());
        bodyH = std::min(180, contentH);
        m_hud.dockedTodoScroll->SetVisible(true);
        m_hud.dockedTodoScroll->SetPosition(12, headerH + 2);
        m_hud.dockedTodoScroll->SetSize(cardW - 24, bodyH);
        m_hud.dockedTodoScroll->SetContentExtent(wrapW, contentH);
    } else if (m_hud.dockedTodoScroll) {
        m_hud.dockedTodoScroll->SetVisible(false);
    }

    const int cardH = expanded ? (headerH + 4 + bodyH + 6) : headerH;
    const int barH = cardH + 6;
    if (m_hud.dockedTodoBar->GetHeight() != barH) {
        m_hud.dockedTodoBar->SetSize(barW, barH);
        if (ECDI::Widget* p = m_hud.dockedTodoBar->GetParent()) p->Arrange();
    }
    m_hud.dockedTodoCard->SetPosition(cardX, 0);
    m_hud.dockedTodoCard->SetSize(cardW, cardH);

    if (m_hud.dockedTodoDismiss) {
        m_hud.dockedTodoDismiss->SetPosition(cardW - dismissW - 4, 3);
        m_hud.dockedTodoDismiss->SetSize(dismissW, 24);
    }
    if (m_hud.dockedTodoHeader) {
        m_hud.dockedTodoHeader->SetPosition(4, 2);
        m_hud.dockedTodoHeader->SetSize(std::max(80, cardW - dismissW - 12), 26);
    }
}

void HarnessApp::RefreshDockedTodoBar() {
    if (!m_hud.dockedTodoBar) return;

    std::string lastCallId;
    std::vector<TodoViewItem> items;
    size_t lastIdx = 0;
    bool userAfter = false;
    if (m_sess) {
        for (size_t i = 0; i < m_sess->timeline.size(); ++i) {
            const TimelineEntry& e = m_sess->timeline[i];
            if (e.kind != TimelineEntry::Kind::Block || e.id.empty()) continue;
            const Block* b = m_sess->transcript.FindBlock(e.id);
            if (!b) continue;
            if (b->kind == "user" && !lastCallId.empty() && i > lastIdx) {
                userAfter = true;
            }
            if (b->kind == "tool_call" && b->name == "todo_write") {
                std::vector<TodoViewItem> parsed;
                if (ParseTodoBlock(*b, parsed)) {
                    lastCallId = b->id;
                    items = std::move(parsed);
                    lastIdx = i;
                    userAfter = false;
                }
            }
        }
        if (!lastCallId.empty() && lastCallId != m_sess->todoBarLastCallId) {
            m_sess->todoBarLastCallId = lastCallId;
            m_sess->todoBarDismissed = false;
        }
    }

    int done = 0, doing = 0;
    CountTodo(items, done, doing);
    const bool allDone = !items.empty() && (done == static_cast<int>(items.size()));
    const bool shouldShow = m_sess && !lastCallId.empty() && !items.empty() &&
                            !m_sess->todoBarDismissed && !(allDone && userAfter);

    const bool wasVisible = m_hud.dockedTodoBar->IsVisible();
    if (!shouldShow) {
        if (wasVisible) {
            m_hud.dockedTodoBar->SetVisible(false);
            if (ECDI::Widget* p = m_hud.dockedTodoBar->GetParent()) p->Arrange();
        }
        return;
    }

    // 标题摘要：展开时只报进度；收起时附带当前进行中/下一项任务
    std::string headerText = (m_sess->todoBarExpanded ? "\xE2\x96\xBE " : "\xE2\x80\xBA ") +
                             std::string("待办 ") + std::to_string(done) + "/" +
                             std::to_string(items.size());
    if (!m_sess->todoBarExpanded) {
        std::string focus;
        for (const auto& it : items) {
            if (it.status == "in_progress") {
                focus = it.content;
                break;
            }
        }
        if (focus.empty()) {
            for (const auto& it : items) {
                if (it.status == "pending") {
                    focus = it.content;
                    break;
                }
            }
        }
        if (allDone) {
            headerText += " · 全部完成";
        } else if (!focus.empty()) {
            headerText += " · " + focus;
        }
    }
    if (m_hud.dockedTodoHeader && m_hud.dockedTodoHeader->GetText() != headerText) {
        m_hud.dockedTodoHeader->SetText(headerText);
    }

    if (m_hud.dockedTodoBody) {
        const ECDI::Color ink = Pick(m_options.probeContrast, kDarkInk, kProbeInk);
        const ECDI::Color muted = Pick(m_options.probeContrast, kDarkMuted, kProbeInk);
        const ECDI::Color accent = Pick(m_options.probeContrast, kDarkAccent, kProbeInk);
        std::vector<ECDI::TextSpan> spans;
        const std::string body = BuildTodoBody(items, ink, muted, accent, spans);
        if (spans.empty()) {
            m_hud.dockedTodoBody->SetText(body);
        } else {
            m_hud.dockedTodoBody->SetStyledText(body, spans);
        }
    }

    if (!wasVisible) {
        m_hud.dockedTodoBar->SetVisible(true);
        if (ECDI::Widget* p = m_hud.dockedTodoBar->GetParent()) p->Arrange();
    }
    LayoutDockedTodoBar();
}
