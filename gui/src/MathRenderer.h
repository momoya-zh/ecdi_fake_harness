#pragma once

#include "ECDI/Core/Color.h"
#include "ECDI/Core/Font.h"
#include "ECDI/Core/Size.h"
#include "ECDI/Render/PaintContext.h"
#include "ECDI/Render/TextMeasurer.h"
#include "ECDI/Widget/Panel.h"

#include <memory>
#include <string>
#include <vector>

namespace harness::math {

enum class MathNodeKind {
    Row,
    Symbol,
    Space,
    Frac,
    Sqrt,
    Script,
    BigOp,
    Delimited,
    Accent,
    Matrix
};

struct MathNode {
    MathNodeKind kind = MathNodeKind::Row;
    std::string text;
    bool italic = false;
    bool bold = false;
    bool isTextFont = false;
    bool isOpSpacing = false;
    bool drawBar = true;
    bool limitsAboveBelow = false;
    std::string leftDelim;
    std::string rightDelim;
    float spaceEm = 0.0f;
    std::vector<MathNode> children;
    std::vector<std::vector<MathNode>> rows;
};

[[nodiscard]] bool ContainsCjkCodepoint(const std::string& utf8);
[[nodiscard]] MathNode ParseMathAst(const std::string& latex);
[[nodiscard]] std::string RenderMathToUnicode(const std::string& latex);

class MathFormulaWidget : public ECDI::Panel {
public:
    struct LayoutBox;
    MathFormulaWidget(const std::string& latex, const ECDI::Color& ink, float baseFontSize = 17.0f);
    ~MathFormulaWidget() override;

    [[nodiscard]] ECDI::Size MeasureFormula(ECDI::TextMeasurer& measurer);
    [[nodiscard]] const std::string& Latex() const noexcept { return m_latex; }

protected:
    void OnPaint(ECDI::PaintContext& ctx, int x, int y) override;

private:
    void EnsureLayout(ECDI::TextMeasurer& measurer);

    std::string m_latex;
    ECDI::Color m_ink;
    float m_baseFontSize = 17.0f;
    MathNode m_ast;
    std::shared_ptr<LayoutBox> m_rootBox;
    bool m_layoutValid = false;
    float m_padX = 14.0f;
    float m_padY = 10.0f;
};

}  // namespace harness::math
