#pragma once
// harness 视觉令牌 —— 唯一颜色真相源（App.cpp / PromptBar.cpp / Transcript.cpp 都从这里取色，
// 禁止就地写 RGBA）。
//
// ── 2026-10-18 v7：从「编译期常量」改为「运行期可切换的两套令牌」─────────────
// 背景：用户拿 DSH GUI 的浅色/深色两套主题做对照，指出浅色版才是他想要的方向；
//       `docs/prototype/harness-hifi-variant-c.html` 已按浅色做出来。
//       要在真 GUI 上验证浅色能不能落地，令牌必须是运行期数据，不能是 constexpr。
//
// ★ 设计要点（为什么不改成 `theme().ink` 那种访问器）：
//   全仓有 ~200 处按名字引用令牌（`kSidebarBg` / `kDarkInk` …）。若改成成员访问，
//   每一处都要动，改动面大且容易漏。这里改成**引用别名**：
//       struct Theme { ... };  inline Theme g_theme = MakeDark();
//       inline const ECDI::Color& kSidebarBg = g_theme.sidebarBg;
//   引用绑定的地址不变，`SwitchTheme()` 只改 `g_theme` 的内容 ⇒ **调用点零改动**。
//   ★ 静态初始化顺序：同一 TU 内按声明顺序初始化，`g_theme` 声明在所有别名之前 ⇒
//     别名绑定时 `g_theme` 已就绪（`inline` 变量全程序唯一，不会重复初始化）。
//
// ★ 只允许在 **构建 UI 之前** 调 `SwitchTheme()`。令牌是引用，UI 一旦建好就
//   把当时的颜色值拷进了各自的 `PanelStyle` / `ButtonStyle`，之后再切不会重绘。

#include "ECDI/Core/Color.h"
#include "ECDI/Core/Font.h"

namespace harness {

// ── 令牌集合 ──────────────────────────────────────────────────
// 字段名 = 旧常量名去掉 `k` 前缀并改驼峰（`kDarkTopBg` → `darkTopBg`）。
struct Theme {
    // 框架面
    ECDI::Color darkTopBg;    // 顶栏/状态栏
    ECDI::Color sidebarBg;    // 左栏
    ECDI::Color inspBg;       // 右栏/Composer
    ECDI::Color contentBg;    // 转录画布（窗口兜底）
    ECDI::Color panel2;       // chip / 卡片 / 工具卡头 / 输入框底（2026-10-27 起输入框统一用它，
                              //   原 inputBg 令牌深色下是纯白一块 ⇒ 白字落不上去，已删）
    ECDI::Color line;         // 描边

    // 文字
    ECDI::Color darkInk;      // 正文
    ECDI::Color darkMuted;    // 次要
    ECDI::Color darkAccent;   // 强调（蓝）
    ECDI::Color accentInk;    // accent 面上的字

    // 状态
    ECDI::Color okDark;
    ECDI::Color runDark;
    ECDI::Color errorDark;
    ECDI::Color warn;
    ECDI::Color warnInk;

    // 转录卡片
    ECDI::Color cardBg;
    ECDI::Color cardBorder;
    ECDI::Color userBg;
    ECDI::Color userBorder;
    ECDI::Color userInk;
    ECDI::Color toolBg;
    ECDI::Color toolBorder;
    ECDI::Color toolHeaderBg;
    ECDI::Color toolHeaderHover;
    ECDI::Color toolHeaderPressed;
    ECDI::Color toolHeaderBorder;

    // 思维链卡（协议 v2 §7）——设计意图：次要内容，整体比工具卡更弱
    ECDI::Color reasoningBg;
    ECDI::Color reasoningBorder;
    ECDI::Color reasoningHeaderBg;
    ECDI::Color reasoningHover;
    ECDI::Color reasoningPressed;   // ★ 2026-11-03 C 批：按下档（与 toolHeaderPressed 同一梯级）
    ECDI::Color reasoningInk;

    // 权限门（ask）
    ECDI::Color askBg;
    ECDI::Color askBorder;
    ECDI::Color askQInk;
    ECDI::Color denyInk;
    ECDI::Color denyHover;
    ECDI::Color allowHover;   // 「允许」钮 hover（原先就地写死 240,183,92，浅色下白字不可读）

    // 按钮
    ECDI::Color btnPrimary;
    ECDI::Color btnPrimaryHover;
    ECDI::Color btnPrimaryPressed;
    ECDI::Color btnPrimaryInk;
    ECDI::Color btnNeutralBg;
    ECDI::Color btnNeutralBorder;
    ECDI::Color btnDenyBg;
    ECDI::Color btnDisabledBg;
    ECDI::Color btnDisabledInk;
    ECDI::Color btnDisabledLine;

    // 进度条 / 小控件 / 输入框
    ECDI::Color trackBg;
    ECDI::Color ringTrack;    // 环形进度条的轨道色（★ 不能复用 line：浅色下 line 压在白卡上会消失）
    ECDI::Color darkPillBg;
    ECDI::Color inputBorder;
    ECDI::Color inputCaret;

    // ★ 自绘标题栏（系统 CaptionBar 的替代色）────────────────────────
    //   ECDI 的 CaptionBar 把底色 (38,40,45) / 标题 (235,236,240) 写死在
    //   `CaptionBar.cpp:31/37`，CaptionButton 的 glyph/hover 同理（`CaptionButton.cpp:14-27`），
    //   框架没有 caption 样式令牌 ⇒ 由本仓 `ThemedCaptionBar.h` 派生类自行覆盖。
    //   值取「与顶栏同一层级」：深色贴近原生深色标题栏，浅色贴 kDarkTopBg。
    ECDI::Color captionBg;
    ECDI::Color captionInk;
    ECDI::Color captionGlyph;
    ECDI::Color captionGlyphHot;
    ECDI::Color captionHover;
    ECDI::Color captionPressed;
    ECDI::Color captionCloseHover;
    ECDI::Color captionClosePressed;

    // 风格 1（Slate + Indigo）语义浅底与描边令牌
    ECDI::Color accentSoft;
    ECDI::Color accentBorder;
    ECDI::Color okSoft;
    ECDI::Color okBorder;
    ECDI::Color errSoft;
    ECDI::Color errBorder;

    // 代码语法高亮令牌
    ECDI::Color synKw;
    ECDI::Color synType;
    ECDI::Color synStr;
    ECDI::Color synNum;
    ECDI::Color synCmt;

    // ★ 中文正文族名。空串 = ECDI 默认 face（实测两链都是 SimSun）。
    //   见 `docs/variant-c-ecdi-mapping.md` §3.1：浅色下换成雅黑观感更接近原型，
    //   但行高会 +17~21%，由 `LineHeight()` 动态算高度的调用点吸收。
    const char* sansFamily;
};

// ── 深色（v6，2026-10-06 按 harness-hifi-variant-a.html 逐值对齐）──────────
// 这是**既有交付外观**，一个字节都不改——浅色是新增的，深色是回归基线。
inline Theme MakeDark() {
    Theme t{};
    // 框架面（Style 1 Slate + Indigo）
    t.darkTopBg  = ECDI::Color::FromRGBA8(22, 25, 34, 255);
    t.sidebarBg  = ECDI::Color::FromRGBA8(22, 25, 34, 255);
    t.inspBg     = ECDI::Color::FromRGBA8(22, 25, 34, 255);
    t.contentBg  = ECDI::Color::FromRGBA8(17, 19, 24, 255);
    t.panel2     = ECDI::Color::FromRGBA8(30, 34, 46, 255);
    t.line       = ECDI::Color::FromRGBA8(41, 47, 63, 255);
    // 文字
    t.darkInk    = ECDI::Color::FromRGBA8(232, 236, 244, 255);
    t.darkMuted  = ECDI::Color::FromRGBA8(139, 147, 167, 255);
    t.darkAccent = ECDI::Color::FromRGBA8(109, 132, 255, 255);
    t.accentInk  = ECDI::Color::FromRGBA8(183, 197, 255, 255);
    // 状态
    t.okDark     = ECDI::Color::FromRGBA8(62, 201, 135, 255);
    t.runDark    = ECDI::Color::FromRGBA8(109, 132, 255, 255);
    t.errorDark  = ECDI::Color::FromRGBA8(238, 107, 107, 255);
    t.warn       = ECDI::Color::FromRGBA8(229, 169, 59, 255);
    t.warnInk    = ECDI::Color::FromRGBA8(34, 26, 12, 255);
    // 卡片
    t.cardBg       = ECDI::Color::FromRGBA8(21, 24, 33, 255);
    t.cardBorder   = ECDI::Color::FromRGBA8(41, 47, 63, 255);
    t.userBg       = ECDI::Color::FromRGBA8(27, 34, 56, 255);
    t.userBorder   = ECDI::Color::FromRGBA8(45, 57, 97, 255);
    t.userInk      = ECDI::Color::FromRGBA8(232, 236, 244, 255);
    t.toolBg       = ECDI::Color::FromRGBA8(22, 25, 34, 255);
    t.toolBorder   = ECDI::Color::FromRGBA8(41, 47, 63, 255);
    t.toolHeaderBg      = ECDI::Color::FromRGBA8(28, 32, 43, 255);
    t.toolHeaderHover   = ECDI::Color::FromRGBA8(36, 42, 56, 255);
    t.toolHeaderPressed = ECDI::Color::FromRGBA8(45, 52, 70, 255);
    t.toolHeaderBorder  = ECDI::Color::FromRGBA8(41, 47, 63, 255);
    // 思维链
    t.reasoningBg       = ECDI::Color::FromRGBA8(34, 28, 54, 255);
    t.reasoningBorder   = ECDI::Color::FromRGBA8(62, 49, 104, 255);
    t.reasoningHeaderBg = ECDI::Color::FromRGBA8(34, 28, 54, 255);
    t.reasoningHover    = ECDI::Color::FromRGBA8(42, 35, 68, 255);
    t.reasoningPressed  = ECDI::Color::FromRGBA8(52, 43, 84, 255);
    t.reasoningInk      = ECDI::Color::FromRGBA8(166, 139, 255, 255);
    // ask
    t.askBg     = ECDI::Color::FromRGBA8(40, 32, 18, 255);
    t.askBorder = ECDI::Color::FromRGBA8(110, 84, 35, 255);
    t.askQInk   = ECDI::Color::FromRGBA8(245, 213, 148, 255);
    t.denyInk   = ECDI::Color::FromRGBA8(245, 213, 148, 255);
    t.denyHover = ECDI::Color::FromRGBA8(62, 49, 28, 255);
    t.allowHover = ECDI::Color::FromRGBA8(130, 150, 255, 255);
    // 按钮
    t.btnPrimary        = ECDI::Color::FromRGBA8(109, 132, 255, 255);
    t.btnPrimaryHover   = ECDI::Color::FromRGBA8(130, 150, 255, 255);
    t.btnPrimaryPressed = ECDI::Color::FromRGBA8(88, 110, 232, 255);
    t.btnPrimaryInk     = ECDI::Color::FromRGBA8(255, 255, 255, 255);
    t.btnNeutralBg      = ECDI::Color::FromRGBA8(30, 34, 46, 255);
    t.btnNeutralBorder  = ECDI::Color::FromRGBA8(41, 47, 63, 255);
    t.btnDenyBg         = ECDI::Color::FromRGBA8(40, 32, 18, 255);
    t.btnDisabledBg     = ECDI::Color::FromRGBA8(30, 34, 46, 255);
    t.btnDisabledInk    = ECDI::Color::FromRGBA8(94, 102, 122, 255);
    t.btnDisabledLine   = ECDI::Color::FromRGBA8(41, 47, 63, 255);
    // 进度条 / 输入框
    t.trackBg     = ECDI::Color::FromRGBA8(30, 34, 46, 255);
    t.ringTrack   = ECDI::Color::FromRGBA8(46, 53, 72, 255);
    t.darkPillBg  = ECDI::Color::FromRGBA8(30, 34, 46, 255);
    t.inputBorder = ECDI::Color::FromRGBA8(55, 64, 86, 255);
    t.inputCaret  = ECDI::Color::FromRGBA8(109, 132, 255, 255);
    // 语义浅底与描边
    t.accentSoft   = ECDI::Color::FromRGBA8(29, 37, 66, 255);
    t.accentBorder = ECDI::Color::FromRGBA8(50, 65, 120, 255);
    t.okSoft       = ECDI::Color::FromRGBA8(20, 43, 34, 255);
    t.okBorder     = ECDI::Color::FromRGBA8(36, 87, 65, 255);
    t.errSoft      = ECDI::Color::FromRGBA8(45, 24, 26, 255);
    t.errBorder    = ECDI::Color::FromRGBA8(99, 45, 50, 255);
    t.synKw        = ECDI::Color::FromRGBA8(130, 150, 255, 255);
    t.synType      = ECDI::Color::FromRGBA8(182, 158, 255, 255);
    t.synStr       = ECDI::Color::FromRGBA8(90, 212, 155, 255);
    t.synNum       = ECDI::Color::FromRGBA8(229, 169, 59, 255);
    t.synCmt       = ECDI::Color::FromRGBA8(102, 111, 133, 255);
    t.sansFamily  = "Noto Sans SC";
    // 自绘标题栏
    t.captionBg            = ECDI::Color::FromRGBA8(22, 25, 34, 255);
    t.captionInk           = ECDI::Color::FromRGBA8(232, 236, 244, 255);
    t.captionGlyph         = ECDI::Color::FromRGBA8(155, 163, 182, 255);
    t.captionGlyphHot      = ECDI::Color::FromRGBA8(232, 236, 244, 255);
    t.captionHover         = ECDI::Color::FromRGBA8(255, 255, 255, 26);
    t.captionPressed       = ECDI::Color::FromRGBA8(255, 255, 255, 45);
    t.captionCloseHover    = ECDI::Color::FromRGBA8(196, 43, 28, 255);
    t.captionClosePressed  = ECDI::Color::FromRGBA8(160, 32, 20, 255);
    return t;
}

// ── 浅色（v7，2026-10-18 按 harness-hifi-variant-c.html 的 :root 映射）──────
// 映射依据见 `docs/variant-c-ecdi-mapping.md`；括号内是原型的 CSS 变量。
// ★ 对比度按用户口径调整过（他明确说浅色不必按深色标准苛求），但正文仍压到
//   `#23262e`/白 = **15.13:1**，次要 `#6b7078`/白 = **4.98:1**——
//   比原型的 8.20 / 2.68 高一档，不牺牲柔和观感。
inline Theme MakeLight() {
    Theme t{};
    // 框架面（Style 1 Slate + Indigo）
    t.darkTopBg  = ECDI::Color::FromRGBA8(246, 247, 250, 255);
    t.sidebarBg  = ECDI::Color::FromRGBA8(246, 247, 250, 255);
    t.inspBg     = ECDI::Color::FromRGBA8(246, 247, 250, 255);
    t.contentBg  = ECDI::Color::FromRGBA8(255, 255, 255, 255);
    t.panel2     = ECDI::Color::FromRGBA8(237, 240, 247, 255);
    t.line       = ECDI::Color::FromRGBA8(226, 230, 240, 255);
    // 文字与强调色
    t.darkInk    = ECDI::Color::FromRGBA8(26, 29, 38, 255);
    t.darkMuted  = ECDI::Color::FromRGBA8(100, 107, 125, 255);
    t.darkAccent = ECDI::Color::FromRGBA8(79, 99, 231, 255);
    t.accentInk  = ECDI::Color::FromRGBA8(59, 76, 192, 255);
    // 状态
    t.okDark     = ECDI::Color::FromRGBA8(30, 142, 90, 255);
    t.runDark    = ECDI::Color::FromRGBA8(79, 99, 231, 255);
    t.errorDark  = ECDI::Color::FromRGBA8(214, 69, 69, 255);
    t.warn       = ECDI::Color::FromRGBA8(183, 121, 31, 255);
    t.warnInk    = ECDI::Color::FromRGBA8(255, 255, 255, 255);
    // 卡片
    t.cardBg       = ECDI::Color::FromRGBA8(249, 250, 252, 255);
    t.cardBorder   = ECDI::Color::FromRGBA8(226, 230, 240, 255);
    t.userBg       = ECDI::Color::FromRGBA8(241, 243, 255, 255);
    t.userBorder   = ECDI::Color::FromRGBA8(221, 226, 251, 255);
    t.userInk      = ECDI::Color::FromRGBA8(26, 29, 38, 255);
    t.toolBg       = ECDI::Color::FromRGBA8(246, 247, 250, 255);
    t.toolBorder   = ECDI::Color::FromRGBA8(226, 230, 240, 255);
    t.toolHeaderBg      = ECDI::Color::FromRGBA8(241, 243, 248, 255);
    t.toolHeaderHover   = ECDI::Color::FromRGBA8(232, 236, 245, 255);
    t.toolHeaderPressed = ECDI::Color::FromRGBA8(222, 227, 240, 255);
    t.toolHeaderBorder  = ECDI::Color::FromRGBA8(226, 230, 240, 255);
    // 思维链
    t.reasoningBg       = ECDI::Color::FromRGBA8(243, 240, 255, 255);
    t.reasoningBorder   = ECDI::Color::FromRGBA8(223, 214, 254, 255);
    t.reasoningHeaderBg = ECDI::Color::FromRGBA8(243, 240, 255, 255);
    t.reasoningHover    = ECDI::Color::FromRGBA8(236, 231, 255, 255);
    t.reasoningPressed  = ECDI::Color::FromRGBA8(226, 219, 254, 255);
    t.reasoningInk      = ECDI::Color::FromRGBA8(124, 92, 219, 255);
    // ask
    t.askBg     = ECDI::Color::FromRGBA8(255, 249, 235, 255);
    t.askBorder = ECDI::Color::FromRGBA8(235, 212, 156, 255);
    t.askQInk   = ECDI::Color::FromRGBA8(107, 71, 18, 255);
    t.denyInk   = ECDI::Color::FromRGBA8(107, 71, 18, 255);
    t.denyHover = ECDI::Color::FromRGBA8(248, 238, 214, 255);
    t.allowHover = ECDI::Color::FromRGBA8(63, 82, 214, 255);
    // 按钮
    t.btnPrimary        = ECDI::Color::FromRGBA8(79, 99, 231, 255);
    t.btnPrimaryHover   = ECDI::Color::FromRGBA8(63, 82, 214, 255);
    t.btnPrimaryPressed = ECDI::Color::FromRGBA8(50, 67, 194, 255);
    t.btnPrimaryInk     = ECDI::Color::FromRGBA8(255, 255, 255, 255);
    t.btnNeutralBg      = ECDI::Color::FromRGBA8(237, 240, 247, 255);
    t.btnNeutralBorder  = ECDI::Color::FromRGBA8(226, 230, 240, 255);
    t.btnDenyBg         = ECDI::Color::FromRGBA8(255, 249, 235, 255);
    t.btnDisabledBg     = ECDI::Color::FromRGBA8(237, 240, 247, 255);
    t.btnDisabledInk    = ECDI::Color::FromRGBA8(165, 172, 188, 255);
    t.btnDisabledLine   = ECDI::Color::FromRGBA8(226, 230, 240, 255);
    // 进度条 / 输入框
    t.trackBg     = ECDI::Color::FromRGBA8(232, 236, 245, 255);
    t.ringTrack   = ECDI::Color::FromRGBA8(214, 220, 234, 255);
    t.darkPillBg  = ECDI::Color::FromRGBA8(237, 240, 247, 255);
    t.inputBorder = ECDI::Color::FromRGBA8(207, 214, 230, 255);
    t.inputCaret  = ECDI::Color::FromRGBA8(79, 99, 231, 255);
    // 语义浅底与描边
    t.accentSoft   = ECDI::Color::FromRGBA8(238, 240, 255, 255);
    t.accentBorder = ECDI::Color::FromRGBA8(212, 218, 255, 255);
    t.okSoft       = ECDI::Color::FromRGBA8(234, 247, 240, 255);
    t.okBorder     = ECDI::Color::FromRGBA8(188, 227, 206, 255);
    t.errSoft      = ECDI::Color::FromRGBA8(253, 240, 240, 255);
    t.errBorder    = ECDI::Color::FromRGBA8(242, 196, 196, 255);
    t.synKw        = ECDI::Color::FromRGBA8(79, 99, 231, 255);
    t.synType      = ECDI::Color::FromRGBA8(124, 92, 219, 255);
    t.synStr       = ECDI::Color::FromRGBA8(30, 142, 90, 255);
    t.synNum       = ECDI::Color::FromRGBA8(183, 121, 31, 255);
    t.synCmt       = ECDI::Color::FromRGBA8(135, 144, 163, 255);
    t.sansFamily  = "Noto Sans SC";
    // 自绘标题栏
    t.captionBg            = ECDI::Color::FromRGBA8(246, 247, 250, 255);
    t.captionInk           = ECDI::Color::FromRGBA8(26, 29, 38, 255);
    t.captionGlyph         = ECDI::Color::FromRGBA8(100, 107, 125, 255);
    t.captionGlyphHot      = ECDI::Color::FromRGBA8(26, 29, 38, 255);
    t.captionHover         = ECDI::Color::FromRGBA8(0, 0, 0, 26);
    t.captionPressed       = ECDI::Color::FromRGBA8(0, 0, 0, 45);
    t.captionCloseHover    = ECDI::Color::FromRGBA8(196, 43, 28, 255);
    t.captionClosePressed  = ECDI::Color::FromRGBA8(160, 32, 20, 255);
    return t;
}

// ── 当前生效的令牌（全程序唯一）────────────────────────────────
inline Theme g_theme = MakeDark();
inline bool g_themeLight = false;

/// 切换主题。★ 必须在 `BuildUi()` 之前调用（见文件头说明）。
inline void SwitchTheme(bool light) {
    g_theme = light ? MakeLight() : MakeDark();
    g_themeLight = light;
}

// ── 引用别名（调用点零改动）────────────────────────────────────
inline const ECDI::Color& kDarkTopBg  = g_theme.darkTopBg;
inline const ECDI::Color& kSidebarBg  = g_theme.sidebarBg;
inline const ECDI::Color& kInspBg     = g_theme.inspBg;
inline const ECDI::Color& kContentBg  = g_theme.contentBg;
inline const ECDI::Color& kPanel2     = g_theme.panel2;
inline const ECDI::Color& kLine       = g_theme.line;

inline const ECDI::Color& kDarkInk    = g_theme.darkInk;
inline const ECDI::Color& kDarkMuted  = g_theme.darkMuted;
inline const ECDI::Color& kDarkAccent = g_theme.darkAccent;
inline const ECDI::Color& kAccentInk  = g_theme.accentInk;

inline const ECDI::Color& kOkDark     = g_theme.okDark;
inline const ECDI::Color& kRunDark    = g_theme.runDark;
inline const ECDI::Color& kErrorDark  = g_theme.errorDark;
inline const ECDI::Color& kWarn       = g_theme.warn;
inline const ECDI::Color& kWarnInk    = g_theme.warnInk;

inline const ECDI::Color& kCardBg       = g_theme.cardBg;
inline const ECDI::Color& kCardBorder   = g_theme.cardBorder;
inline const ECDI::Color& kUserBg       = g_theme.userBg;
inline const ECDI::Color& kUserBorder   = g_theme.userBorder;
inline const ECDI::Color& kUserInk      = g_theme.userInk;
inline const ECDI::Color& kToolBg       = g_theme.toolBg;
inline const ECDI::Color& kToolBorder   = g_theme.toolBorder;
inline const ECDI::Color& kToolHeaderBg      = g_theme.toolHeaderBg;
inline const ECDI::Color& kToolHeaderHover   = g_theme.toolHeaderHover;
inline const ECDI::Color& kToolHeaderPressed = g_theme.toolHeaderPressed;
inline const ECDI::Color& kToolHeaderBorder  = g_theme.toolHeaderBorder;

inline const ECDI::Color& kReasoningBg       = g_theme.reasoningBg;
inline const ECDI::Color& kReasoningBorder   = g_theme.reasoningBorder;
inline const ECDI::Color& kReasoningHeaderBg = g_theme.reasoningHeaderBg;
inline const ECDI::Color& kReasoningHover    = g_theme.reasoningHover;
inline const ECDI::Color& kReasoningPressed  = g_theme.reasoningPressed;
inline const ECDI::Color& kReasoningInk      = g_theme.reasoningInk;

inline const ECDI::Color& kAskBg        = g_theme.askBg;
inline const ECDI::Color& kAskBorder    = g_theme.askBorder;
inline const ECDI::Color& kAskQInk      = g_theme.askQInk;
inline const ECDI::Color& kDenyInk      = g_theme.denyInk;
inline const ECDI::Color& kDenyHover    = g_theme.denyHover;
inline const ECDI::Color& kAllowHover   = g_theme.allowHover;

inline const ECDI::Color& kBtnPrimary        = g_theme.btnPrimary;
inline const ECDI::Color& kBtnPrimaryHover   = g_theme.btnPrimaryHover;
inline const ECDI::Color& kBtnPrimaryPressed = g_theme.btnPrimaryPressed;
inline const ECDI::Color& kBtnPrimaryInk     = g_theme.btnPrimaryInk;
inline const ECDI::Color& kBtnNeutralBg      = g_theme.btnNeutralBg;
inline const ECDI::Color& kBtnNeutralBorder  = g_theme.btnNeutralBorder;
inline const ECDI::Color& kBtnDenyBg         = g_theme.btnDenyBg;
inline const ECDI::Color& kBtnDisabledBg     = g_theme.btnDisabledBg;
inline const ECDI::Color& kBtnDisabledInk    = g_theme.btnDisabledInk;
inline const ECDI::Color& kBtnDisabledLine   = g_theme.btnDisabledLine;

inline const ECDI::Color& kTrackBg     = g_theme.trackBg;
inline const ECDI::Color& kRingTrack   = g_theme.ringTrack;
inline const ECDI::Color& kDarkPillBg  = g_theme.darkPillBg;
inline const ECDI::Color& kInputBorder = g_theme.inputBorder;
inline const ECDI::Color& kInputCaret  = g_theme.inputCaret;

// ── 自绘标题栏（ThemedCaptionBar.h 消费；别名区按字段声明顺序，勿前移）──────
inline const ECDI::Color& kCaptionBg            = g_theme.captionBg;
inline const ECDI::Color& kCaptionInk           = g_theme.captionInk;
inline const ECDI::Color& kCaptionGlyph         = g_theme.captionGlyph;
inline const ECDI::Color& kCaptionGlyphHot      = g_theme.captionGlyphHot;
inline const ECDI::Color& kCaptionHover         = g_theme.captionHover;
inline const ECDI::Color& kCaptionPressed       = g_theme.captionPressed;
inline const ECDI::Color& kCaptionCloseHover    = g_theme.captionCloseHover;
inline const ECDI::Color& kCaptionClosePressed  = g_theme.captionClosePressed;

inline const ECDI::Color& kAccentSoft   = g_theme.accentSoft;
inline const ECDI::Color& kAccentBorder = g_theme.accentBorder;
inline const ECDI::Color& kOkSoft       = g_theme.okSoft;
inline const ECDI::Color& kOkBorder     = g_theme.okBorder;
inline const ECDI::Color& kErrSoft      = g_theme.errSoft;
inline const ECDI::Color& kErrBorder    = g_theme.errBorder;

inline const ECDI::Color& kSynKw        = g_theme.synKw;
inline const ECDI::Color& kSynType      = g_theme.synType;
inline const ECDI::Color& kSynStr       = g_theme.synStr;
inline const ECDI::Color& kSynNum       = g_theme.synNum;
inline const ECDI::Color& kSynCmt       = g_theme.synCmt;

// ── 圆角（与主题无关，仍是编译期常量）────────────────────────
inline constexpr float kRadiusCard  = 12.0f;   // 消息气泡
inline constexpr float kRadiusTool  = 10.0f;   // 工具卡 / 权限门（2026-10-27 去卡片化后仅留作回退）
inline constexpr float kRadiusCard2 = 8.0f;    // 检查器小卡
inline constexpr float kRadiusBtn   = 7.0f;    // 按钮
inline constexpr float kRadiusInput = 9.0f;    // 输入框
inline constexpr float kRadiusPill  = 10.0f;   // chip（≈全圆）

inline const char* kMonoFamily = "Consolas";   // hi-fi --app-mono（Cascadia 不保证在，退 Consolas）

// ── 版式档位（原型 C 的节奏，2026-10-18）──────────────────────────
// 原型 C 的字号阶梯：分区标签 10px/700 · 会话条目 12px · 正文 13–14px ·
//   卡片标题 11px · 品牌字 15px。现状是「几乎全 11–13px 单字重」，
//   没有层级（`docs/variant-c-ecdi-mapping.md` §3.3 警告 10–11px CJK 会糊）。
// ★ 判据：**中文不进 10px**（雅黑/SimSun 在 10px 下笔画糊成一团，§3.3 实测），
//   所以「分区标签」这一档用 **11px + kDarkMuted + 不加空格**实现
//   （现状的 `"会 话"` 是手撒空格伪装 letter-spacing，在等宽观感下反而散）。
// ★★ 2026-11-01（用户实测反馈「字太小」）：**五档集体 +2px**（11/12/13/14/15 → 13/14/15/16/17）。
//   为什么不各档单独调：这五档的价值在**相对关系**（分区 < 条目 < 正文 < 标题 < 品牌），
//   只抬其中一档会把层级压平。连带规则：`harness::SansFont()/MonoFont()` 的**所有
//   字面量实参**同步 +2（29 处），`uikit::Label/Centered/Right` 的默认字号 12 → 14——
//   否则"抬了令牌没抬默认"，两条路径出来的字号又分叉。
//   ★ 下面这几行注释里的原型尺寸（10/12/13/14/11/15）是**原型 C 的原始值**，
//     不是当前值，别拿它当读数。
inline constexpr float kFontMicro  = 13.0f;   // 分区标签 / 卡片标题 / 底栏
inline constexpr float kFontSmall  = 14.0f;   // 会话条目 / chip / 元信息
inline constexpr float kFontBody   = 15.0f;   // 正文（气泡 / 工具标题）
inline constexpr float kFontTitle  = 16.0f;   // 会话头标题 / 主按钮
inline constexpr float kFontBrand  = 17.0f;   // 品牌字（顶栏 harness）

// ── 间距档位（原型 C：画布留白 22px、消息间距 23px、气泡内边距 10-12px）──
inline constexpr int kPadFrame    = 14;   // 三栏容器内边距
inline constexpr int kGapSection  = 18;   // 分区之间
// ★ 2026-11-03（用户反馈「左侧栏过于紧凑」）：6 → 7。**不再往上加**——见下条
//   `kSidebarPad` 的竖向预算说明：侧栏的留白要压在**段界**，条目之间只松一档，
//   否则 18 个兄弟各加 1px 就要吃掉近 20px 的竖向预算。
inline constexpr int kRowGapSide  = 7;    // 侧栏条目之间
inline constexpr int kPadCard     = 10;   // 卡片内边距

// ★★ 2026-11-03：侧栏内边距**独立**成令牌，不再共用 `kPadFrame`。
//   为什么必须拆：`kPadFrame` 同时喂着中栏会话头（`AppUiMain.cpp` 的 `head`）、
//   右栏检查器（`insp`）与 `AppHud.cpp` 的「头部按钮溢出」预算——为了让侧栏
//   多 2px 而动那三处，等于把一次纯视觉调整偷渡成三栏联动，判据也分不清是谁动的。
//   侧栏是**唯一**没有横向拉伸语义的窄列（定宽 + 竖向堆叠），它的呼吸量本就该单独调。
// ★ 竖向预算（实测，1.25 DPI，开发者模式，260 宽侧栏）：底部那个 `spring`
//   在**客户区 744 / 700** 下分别还剩 **70 / 30 DIP**（`.scratch/_z_after800.png`
//   `_z_after700.png` 逐行扫出来的）。侧栏没有滚动语义（`VerticalLayout` 是硬
//   inset，空间不足就直接溢出、底部身份行被裁）⇒ **700 客户区是这一版的底线**。
//   所以 `kRowGapSide` 只松 1px、段距只放两处：再往上加一档，短窗口就要出事。
//   （行高 2026-11-03 二次加到 34/24 后 stride 36→40，`maxRows` 台阶同步 40→44，
//   见 `RebuildSessionList`；700 客户区 spring 约 −16~20px，仍正。）
inline constexpr int kSidebarPad  = 16;   // 侧栏容器内边距（原共用 14）

// ── 字体工厂（2026-10-18；2026-11-03 加 weight 分档）────────────────
// 全仓构造 `ECDI::Font` 都该走这里，理由：
//   · **中文正文族名要能随主题变**（现两主题同为 Noto Sans SC，见各自 init 注释）；
//   · 漏写 `family` 的子控件会各自拿到"空 = SimSun"，**同一界面里两种中文字形**——
//     这是 2026-10-18 之前实际存在的情况（只有 Consolas 被显式指定过）。
// ★ 等宽（代码/工具体）**不受主题影响**，恒 Consolas。
//
// ★★ 2026-11-03（用户反馈「文字太细」）：`weight` 分档约定——
//   · **UI 文字默认 700**（侧栏 / chips / 按钮 / 卡头 / 分区标签 / 标题 / HUD）；
//   · **长文正文显式传 400**（气泡 / 思维链体 / ask 问句 / 表格数据 / 输入框）——
//     Bold 大段落累眼，正文保持常规。
//   ★ 2026-11-03 换 Noto Sans SC 后字面余量变宽：VF 有 7 个命名字重实例
//     （100 Thin / 300 Light / 350 DemiLight / 400 Regular / 500 Medium /
//      700 Bold / 900 Black，GDI 实探 400/700 均取到真字面）⇒「稍粗半档」
//     **现在有了**（weight 500 = Medium）；嫌 700 太重可改这里或逐点传 500。
//   ★ 旧约束「CJK 加粗两链无公共解」只堵**族名内嵌样式**（`"... Bold"` 走 GDI
//     会回落宋体，实测 `"Source Han Sans CN"` 亦回落宋体）；weight 字段走字体
//     映射器正路 ⇒ 两链拿真 Bold，无合成分歧（C36-4 不触发）。
inline ECDI::Font SansFont(float size, std::uint16_t weight = 700) {
    ECDI::Font f;
    f.size = size;
    f.family = g_theme.sansFamily;
    f.weight = weight;
    return f;
}

inline ECDI::Font MonoFont(float size) {
    ECDI::Font f;
    f.size = size;
    f.family = kMonoFamily;
    return f;
}

// ── 拉丁字重出口（2026-10-18，原型 C 的排版层级）──────────────────
// 背景：原型 C 的品牌字/卡片标题/会话名选中态都是 600–700 字重，而 `ECDI::Font`
//       只有 `size` + `family`（`ECDI/Core/Font.h:17-18`），**没有字重字段**；
//       GDI 后端 `GetOrCreateFont` 的缓存键 `std::make_tuple(font.size, font.family,
//       effectiveDpi)`（`D:\Project\ECDI\ECDI\src\Render\GDIBackend.cpp:1372`）里
//       也没有字重，`lfWeight` 在 `:1384` 硬编码 `FW_NORMAL` ⇒ 结构上不可达，
//       除非改 ECDI（`docs/ecdi-capability-requests.md` REQ-10，候选 ⓐ 给 Font 加
//       `uint16_t weight = 400`，GDI 两处各一行即可消费，两链同解）。
//
// ★ 过渡手段（本仓现在就能用）：**族名写样式变体名**。`Win32FontSource` 的注册表
//   反查强度 2 就是「`<family> ` 前缀 = 样式变体」（`Win32FontSource.cpp:244-264`），
//   本机有 `Segoe UI Semibold (TrueType) : seguisb.ttf` ⇒ **拉丁文两链都解析到
//   同名 face**（GDI `GetTextFaceW` 命中 + FT 强度 3 命中 `seguisb.ttf`），
//   墨迹量 GDI 1.20× / GL 1.21×（`docs/variant-c-ecdi-mapping.md` §2.2）。
//
// ★★ 硬约束：**只许给纯拉丁串用**。中文加粗两链无公共解 ——
//   `Microsoft YaHei Bold` 在 GDI 链 `GetTextFaceW` **回落宋体**（与 SimSun 同宽），
//   FT 链却解析到 `msyhbd.ttc` ⇒ 两链落到不同 face，观感直接分裂；
//   而 GL 链 `Win32FontSource` **无字体回退**，缺字码点直接消失。
//   所以含 CJK 的标签一律走 `SansFont()`，靠**字号 + 颜色 + 留白**代偿字重层级
//   （§3.1 已定论）。给混合串用 SemiFont = 中文在 GL 后端整段空白。
inline const char* kSemiFamily = "Segoe UI Semibold";   // 拉丁 Semibold（两链同解）

inline ECDI::Font SemiFont(float size) {
    ECDI::Font f;
    f.size = size;
    f.family = kSemiFamily;
    return f;
}

} // namespace harness
