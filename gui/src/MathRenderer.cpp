#include "MathRenderer.h"

#include "Theme.h"
#include "ECDI/Core/UTF8.h"
#include "ECDI/Theme/PanelStyle.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <unordered_map>

namespace harness::math {

bool ContainsCjkCodepoint(const std::string& utf8) {
    size_t i = 0;
    const size_t n = utf8.size();
    while (i < n) {
        char32_t cp = 0;
        size_t len = ECDI::DecodeCodepointAt(utf8.c_str() + i, n - i, cp);
        if (len == 0 || len > n - i) len = 1;
        if (cp >= 0x2E80) return true;
        i += len;
    }
    return false;
}

namespace {

constexpr int kMaxAstDepth = 32;

const std::unordered_map<std::string, std::string>& SymbolMap() {
    static const std::unordered_map<std::string, std::string> kMap = {
        // Lowercase Greek
        {"alpha", "\xCE\xB1"}, {"beta", "\xCE\xB2"}, {"gamma", "\xCE\xB3"},
        {"delta", "\xCE\xB4"}, {"epsilon", "\xCF\xB5"}, {"varepsilon", "\xCE\xB5"},
        {"zeta", "\xCE\xB6"}, {"eta", "\xCE\xB7"}, {"theta", "\xCE\xB8"},
        {"vartheta", "\xCF\x91"}, {"iota", "\xCE\xB9"}, {"kappa", "\xCE\xBA"},
        {"lambda", "\xCE\xBB"}, {"mu", "\xCE\xBC"}, {"nu", "\xCE\xBD"},
        {"xi", "\xCE\xBE"}, {"pi", "\xCF\x80"}, {"varpi", "\xCF\x96"},
        {"rho", "\xCF\x81"}, {"varrho", "\xCF\xB1"}, {"sigma", "\xCF\x83"},
        {"varsigma", "\xCF\x82"}, {"tau", "\xCF\x84"}, {"upsilon", "\xCF\x85"},
        {"phi", "\xCF\x95"}, {"varphi", "\xCF\x86"}, {"chi", "\xCF\x87"},
        {"psi", "\xCF\x88"}, {"omega", "\xCF\x89"},
        // Uppercase Greek
        {"Gamma", "\xCE\x93"}, {"Delta", "\xCE\x94"}, {"Theta", "\xCE\x98"},
        {"Lambda", "\xCE\x9B"}, {"Xi", "\xCE\x9E"}, {"Pi", "\xCE\xA0"},
        {"Sigma", "\xCE\xA3"}, {"Upsilon", "\xCE\xA5"}, {"Phi", "\xCE\xA6"},
        {"Psi", "\xCE\xA8"}, {"Omega", "\xCE\xA9"},
        // Common math symbols & operators
        {"infty", "\xE2\x88\x9E"}, {"pm", "\xC2\xB1"}, {"mp", "\xE2\x88\x93"},
        {"times", "\xC3\x97"}, {"cdot", "\xC2\xB7"}, {"div", "\xC3\xB7"},
        {"le", "\xE2\x89\xA4"}, {"leq", "\xE2\x89\xA4"},
        {"ge", "\xE2\x89\xA5"}, {"geq", "\xE2\x89\xA5"},
        {"ne", "\xE2\x89\xA0"}, {"neq", "\xE2\x89\xA0"},
        {"approx", "\xE2\x89\x88"}, {"equiv", "\xE2\x89\xA1"},
        {"sim", "\xE2\x88\xBC"}, {"simeq", "\xE2\x89\x83"},
        {"cong", "\xE2\x89\x85"}, {"propto", "\xE2\x88\x9D"},
        {"ll", "\xE2\x89\xAA"}, {"gg", "\xE2\x89\xAB"},
        {"to", "\xE2\x86\x92"}, {"rightarrow", "\xE2\x86\x92"},
        {"leftarrow", "\xE2\x86\x90"}, {"leftrightarrow", "\xE2\x86\x94"},
        {"Rightarrow", "\xE2\x87\x92"}, {"Leftarrow", "\xE2\x87\x90"},
        {"Leftrightarrow", "\xE2\x87\x94"}, {"mapsto", "\xE2\x86\xA6"},
        {"partial", "\xE2\x88\x82"}, {"nabla", "\xE2\x88\x87"},
        {"forall", "\xE2\x88\x80"}, {"exists", "\xE2\x88\x83"},
        {"in", "\xE2\x88\x88"}, {"notin", "\xE2\x88\x89"},
        {"subset", "\xE2\x8A\x82"}, {"subseteq", "\xE2\x8A\x86"},
        {"supset", "\xE2\x8A\x83"}, {"supseteq", "\xE2\x8A\x87"},
        {"cup", "\xE2\x88\xAA"}, {"cap", "\xE2\x88\xA9"},
        {"emptyset", "\xE2\x88\x85"}, {"varnothing", "\xE2\x88\x85"},
        {"setminus", "\xE2\x88\x96"}, {"land", "\xE2\x88\xA7"},
        {"lor", "\xE2\x88\xA8"}, {"neg", "\xC2\xAC"},
        {"oplus", "\xE2\x8A\x95"}, {"otimes", "\xE2\x8A\x97"},
        {"perp", "\xE2\x8A\xA5"}, {"parallel", "\xE2\x88\xA5"},
        {"angle", "\xE2\x88\xA0"}, {"triangle", "\xE2\x96\xB3"},
        {"degree", "\xC2\xB0"}, {"prime", "\xE2\x80\xB2"},
        {"dots", "\xE2\x80\xA6"}, {"ldots", "\xE2\x80\xA6"},
        {"cdots", "\xE2\x8B\xAF"}, {"vdots", "\xE2\x8B\xAE"},
        {"ddots", "\xE2\x8B\xB1"}, {"hbar", "\xE2\x84\x8F"},
        {"ell", "\xE2\x84\x93"}, {"Re", "\xE2\x84\x9C"},
        {"Im", "\xE2\x84\x91"}, {"aleph", "\xE2\x84\xB5"},
        {"therefore", "\xE2\x88\xB4"}, {"because", "\xE2\x88\xB5"},
        {"langle", "\xE2\x9F\xA8"}, {"rangle", "\xE2\x9F\xA9"},
        {"|", "\xE2\x80\x96"},
        {"%", "%"}, {"_", "_"}, {"&", "&"}, {"#", "#"}, {"$", "$"},
        {"{", "{"}, {"}", "}"}
    };
    return kMap;
}

bool IsBinaryOpCommand(const std::string& cmd) {
    return cmd == "pm" || cmd == "mp" || cmd == "times" || cmd == "cdot" || cmd == "div" ||
           cmd == "le" || cmd == "leq" || cmd == "ge" || cmd == "geq" ||
           cmd == "ne" || cmd == "neq" || cmd == "approx" || cmd == "equiv" ||
           cmd == "sim" || cmd == "simeq" || cmd == "cong" || cmd == "propto" ||
           cmd == "ll" || cmd == "gg" || cmd == "to" || cmd == "rightarrow" ||
           cmd == "leftarrow" || cmd == "leftrightarrow" || cmd == "Rightarrow" ||
           cmd == "Leftarrow" || cmd == "Leftrightarrow" || cmd == "mapsto" ||
           cmd == "in" || cmd == "notin" || cmd == "subset" || cmd == "subseteq" ||
           cmd == "supset" || cmd == "supseteq" || cmd == "cup" || cmd == "cap" ||
           cmd == "setminus" || cmd == "land" || cmd == "lor" || cmd == "oplus" ||
           cmd == "otimes";
}

bool IsUprightFuncCommand(const std::string& cmd) {
    return cmd == "sin" || cmd == "cos" || cmd == "tan" || cmd == "cot" ||
           cmd == "sec" || cmd == "csc" || cmd == "arcsin" || cmd == "arccos" ||
           cmd == "arctan" || cmd == "sinh" || cmd == "cosh" || cmd == "tanh" ||
           cmd == "log" || cmd == "ln" || cmd == "exp" || cmd == "max" ||
           cmd == "min" || cmd == "sup" || cmd == "inf" || cmd == "det" ||
           cmd == "dim" || cmd == "gcd" || cmd == "arg" || cmd == "deg" ||
           cmd == "ker" || cmd == "Pr" || cmd == "mod";
}

bool IsGreekItalic(const std::string& cmd) {
    // Lowercase Greek letters are italic in TeX; uppercase are upright.
    return !cmd.empty() && std::islower(static_cast<unsigned char>(cmd[0])) != 0;
}

bool IsBigOpCommand(const std::string& cmd, std::string& glyph, bool& defaultLimitsAboveBelow) {
    if (cmd == "int") { glyph = "\xE2\x88\xAB"; defaultLimitsAboveBelow = false; return true; }
    if (cmd == "iint") { glyph = "\xE2\x88\xAC"; defaultLimitsAboveBelow = false; return true; }
    if (cmd == "iiint") { glyph = "\xE2\x88\xAD"; defaultLimitsAboveBelow = false; return true; }
    if (cmd == "oint") { glyph = "\xE2\x88\xAE"; defaultLimitsAboveBelow = false; return true; }
    if (cmd == "sum") { glyph = "\xE2\x88\x91"; defaultLimitsAboveBelow = true; return true; }
    if (cmd == "prod") { glyph = "\xE2\x88\x8F"; defaultLimitsAboveBelow = true; return true; }
    if (cmd == "coprod") { glyph = "\xE2\x88\x90"; defaultLimitsAboveBelow = true; return true; }
    if (cmd == "bigcup") { glyph = "\xE2\x8B\x83"; defaultLimitsAboveBelow = true; return true; }
    if (cmd == "bigcap") { glyph = "\xE2\x8B\x82"; defaultLimitsAboveBelow = true; return true; }
    if (cmd == "lim") { glyph = "lim"; defaultLimitsAboveBelow = true; return true; }
    return false;
}

std::string MapBlackboardBold(const std::string& s) {
    std::string out;
    for (char ch : s) {
        switch (ch) {
            case 'R': out += "\xE2\x84\x9D"; break;
            case 'N': out += "\xE2\x84\x95"; break;
            case 'Z': out += "\xE2\x84\xA4"; break;
            case 'Q': out += "\xE2\x84\x9A"; break;
            case 'C': out += "\xE2\x84\x82"; break;
            case 'H': out += "\xE2\x84\x8D"; break;
            case 'P': out += "\xE2\x84\x99"; break;
            case 'E': out += "\xF0\x9D\x94\xBC"; break;
            default: out.push_back(ch); break;
        }
    }
    return out;
}

class MathParser {
public:
    explicit MathParser(const std::string& src) : m_src(src) {}

    MathNode Parse() {
        return ParseSequence(false, "", 0);
    }

private:
    const std::string& m_src;
    size_t m_pos = 0;

    void SkipWhitespace() {
        while (m_pos < m_src.size() && std::isspace(static_cast<unsigned char>(m_src[m_pos]))) {
            ++m_pos;
        }
    }

    bool StartsWith(const char* lit) const {
        const size_t len = std::char_traits<char>::length(lit);
        return m_pos + len <= m_src.size() && m_src.compare(m_pos, len, lit) == 0;
    }

    std::string ReadCommandName() {
        // Assumes m_src[m_pos] == '\\'
        ++m_pos;
        if (m_pos >= m_src.size()) return "";
        const unsigned char first = static_cast<unsigned char>(m_src[m_pos]);
        if (!std::isalpha(first)) {
            std::string single(1, m_src[m_pos]);
            ++m_pos;
            return single;
        }
        const size_t start = m_pos;
        while (m_pos < m_src.size() && std::isalpha(static_cast<unsigned char>(m_src[m_pos]))) {
            ++m_pos;
        }
        return m_src.substr(start, m_pos - start);
    }

    std::string ReadBracedRaw() {
        SkipWhitespace();
        if (m_pos >= m_src.size()) return "";
        if (m_src[m_pos] != '{') {
            std::string single(1, m_src[m_pos]);
            ++m_pos;
            return single;
        }
        ++m_pos;
        int depth = 1;
        const size_t start = m_pos;
        while (m_pos < m_src.size() && depth > 0) {
            if (m_src[m_pos] == '\\' && m_pos + 1 < m_src.size()) {
                m_pos += 2;
                continue;
            }
            if (m_src[m_pos] == '{') ++depth;
            else if (m_src[m_pos] == '}') --depth;
            if (depth > 0) ++m_pos;
        }
        const std::string inside = m_src.substr(start, m_pos - start);
        if (m_pos < m_src.size() && m_src[m_pos] == '}') ++m_pos;
        return inside;
    }

    std::string ReadDelimiterToken() {
        SkipWhitespace();
        if (m_pos >= m_src.size()) return "";
        char c = m_src[m_pos];
        if (c == '.') {
            ++m_pos;
            return "";
        }
        if (c == '\\') {
            std::string cmd = ReadCommandName();
            if (cmd == "{") return "{";
            if (cmd == "}") return "}";
            if (cmd == "|") return "\xE2\x80\x96";
            if (cmd == "langle") return "\xE2\x9F\xA8";
            if (cmd == "rangle") return "\xE2\x9F\xA9";
            if (cmd == "lfloor") return "\xE2\x8C\x8A";
            if (cmd == "rfloor") return "\xE2\x8C\x8B";
            if (cmd == "lceil") return "\xE2\x8C\x88";
            if (cmd == "rceil") return "\xE2\x8C\x89";
            return cmd;
        }
        ++m_pos;
        return std::string(1, c);
    }

    MathNode ParseGroupOrAtom(int depth) {
        SkipWhitespace();
        if (m_pos >= m_src.size() || depth >= kMaxAstDepth) {
            return MathNode{};
        }
        if (m_src[m_pos] == '{') {
            ++m_pos;
            MathNode inner = ParseSequence(true, "", depth + 1);
            if (m_pos < m_src.size() && m_src[m_pos] == '}') ++m_pos;
            return inner;
        }
        return ParseAtom(depth + 1, true);
    }

    static bool IsUnaryContext(const std::vector<MathNode>& items) {
        if (items.empty()) return true;
        const MathNode& prev = items.back();
        if (prev.kind == MathNodeKind::Space) return false;
        if (prev.kind == MathNodeKind::Symbol) {
            if (prev.isOpSpacing) return true;
            if (prev.text == "(" || prev.text == "[" || prev.text == "{" ||
                prev.text == "," || prev.text == ";" || prev.text == ":" ||
                prev.text == "=") {
                return true;
            }
        }
        return false;
    }

    MathNode ParseAtom(int depth, bool unaryContext) {
        SkipWhitespace();
        if (m_pos >= m_src.size() || depth >= kMaxAstDepth) {
            return MathNode{};
        }

        const unsigned char ch = static_cast<unsigned char>(m_src[m_pos]);

        if (ch == '{') {
            ++m_pos;
            MathNode inner = ParseSequence(true, "", depth + 1);
            if (m_pos < m_src.size() && m_src[m_pos] == '}') ++m_pos;
            return inner;
        }

        if (ch == '\\') {
            const std::string cmd = ReadCommandName();
            if (cmd.empty()) return MathNode{};

            // Spacing
            if (cmd == ",") { MathNode n; n.kind = MathNodeKind::Space; n.spaceEm = 0.18f; return n; }
            if (cmd == ":") { MathNode n; n.kind = MathNodeKind::Space; n.spaceEm = 0.24f; return n; }
            if (cmd == ";") { MathNode n; n.kind = MathNodeKind::Space; n.spaceEm = 0.30f; return n; }
            if (cmd == "!") { MathNode n; n.kind = MathNodeKind::Space; n.spaceEm = -0.12f; return n; }
            if (cmd == " ") { MathNode n; n.kind = MathNodeKind::Space; n.spaceEm = 0.30f; return n; }
            if (cmd == "quad") { MathNode n; n.kind = MathNodeKind::Space; n.spaceEm = 1.0f; return n; }
            if (cmd == "qquad") { MathNode n; n.kind = MathNodeKind::Space; n.spaceEm = 2.0f; return n; }

            // Fractions & Binomials
            if (cmd == "frac" || cmd == "dfrac" || cmd == "tfrac" || cmd == "binom") {
                MathNode n;
                n.kind = MathNodeKind::Frac;
                n.drawBar = (cmd != "binom");
                MathNode num = ParseGroupOrAtom(depth + 1);
                MathNode den = ParseGroupOrAtom(depth + 1);
                n.children.push_back(std::move(num));
                n.children.push_back(std::move(den));
                if (cmd == "binom") {
                    MathNode wrap;
                    wrap.kind = MathNodeKind::Delimited;
                    wrap.leftDelim = "(";
                    wrap.rightDelim = ")";
                    wrap.children.push_back(std::move(n));
                    return wrap;
                }
                return n;
            }

            // Roots
            if (cmd == "sqrt") {
                MathNode n;
                n.kind = MathNodeKind::Sqrt;
                SkipWhitespace();
                MathNode indexNode;
                bool hasIndex = false;
                if (m_pos < m_src.size() && m_src[m_pos] == '[') {
                    ++m_pos;
                    const size_t start = m_pos;
                    while (m_pos < m_src.size() && m_src[m_pos] != ']') ++m_pos;
                    const std::string idxStr = m_src.substr(start, m_pos - start);
                    if (m_pos < m_src.size() && m_src[m_pos] == ']') ++m_pos;
                    indexNode = MathParser(idxStr).Parse();
                    hasIndex = true;
                }
                MathNode body = ParseGroupOrAtom(depth + 1);
                n.children.push_back(std::move(body));
                if (hasIndex) n.children.push_back(std::move(indexNode));
                return n;
            }

            // Delimiters
            if (cmd == "left") {
                MathNode n;
                n.kind = MathNodeKind::Delimited;
                n.leftDelim = ReadDelimiterToken();
                MathNode inner = ParseSequence(false, "\\right", depth + 1);
                if (StartsWith("\\right")) {
                    m_pos += 6;
                    n.rightDelim = ReadDelimiterToken();
                }
                n.children.push_back(std::move(inner));
                return n;
            }

            // Big operators
            std::string bigGlyph;
            bool limitsDefault = false;
            if (IsBigOpCommand(cmd, bigGlyph, limitsDefault)) {
                MathNode n;
                n.kind = MathNodeKind::BigOp;
                n.text = bigGlyph;
                n.limitsAboveBelow = limitsDefault;
                n.isTextFont = (cmd == "lim");
                return n;
            }

            // Accents
            if (cmd == "hat" || cmd == "bar" || cmd == "overline" || cmd == "underline" ||
                cmd == "vec" || cmd == "tilde" || cmd == "dot" || cmd == "ddot") {
                MathNode n;
                n.kind = MathNodeKind::Accent;
                n.text = cmd;
                n.children.push_back(ParseGroupOrAtom(depth + 1));
                return n;
            }

            // Text / font wrappers
            if (cmd == "text" || cmd == "mathrm" || cmd == "operatorname") {
                const std::string raw = ReadBracedRaw();
                MathNode n;
                n.kind = MathNodeKind::Symbol;
                n.text = raw;
                n.italic = false;
                n.isTextFont = (cmd == "text") || ContainsCjkCodepoint(raw);
                return n;
            }
            if (cmd == "mathbf") {
                MathNode inner = ParseGroupOrAtom(depth + 1);
                ApplyStyleRecursive(inner, true, false);
                return inner;
            }
            if (cmd == "mathit") {
                MathNode inner = ParseGroupOrAtom(depth + 1);
                ApplyStyleRecursive(inner, false, true);
                return inner;
            }
            if (cmd == "mathcal") {
                MathNode inner = ParseGroupOrAtom(depth + 1);
                ApplyStyleRecursive(inner, false, true);
                return inner;
            }
            if (cmd == "mathbb") {
                const std::string raw = ReadBracedRaw();
                MathNode n;
                n.kind = MathNodeKind::Symbol;
                n.text = MapBlackboardBold(raw);
                n.italic = false;
                return n;
            }

            // Upright functions
            if (IsUprightFuncCommand(cmd)) {
                MathNode n;
                n.kind = MathNodeKind::Symbol;
                n.text = cmd;
                n.italic = false;
                return n;
            }

            // Environments
            if (cmd == "begin") {
                const std::string env = ReadBracedRaw();
                return ParseEnvironment(env, depth + 1);
            }

            // Symbol table
            const auto& map = SymbolMap();
            auto it = map.find(cmd);
            if (it != map.end()) {
                MathNode n;
                n.kind = MathNodeKind::Symbol;
                n.text = it->second;
                n.italic = IsGreekItalic(cmd) && !IsBinaryOpCommand(cmd);
                n.isOpSpacing = IsBinaryOpCommand(cmd);
                return n;
            }

            // Unknown command fallback: preserve text safely
            MathNode n;
            n.kind = MathNodeKind::Symbol;
            n.text = cmd;
            n.italic = false;
            return n;
        }

        // Non-backslash character: decode UTF-8 codepoint
        char32_t cp = 0;
        size_t len = ECDI::DecodeCodepointAt(m_src.c_str() + m_pos, m_src.size() - m_pos, cp);
        if (len == 0 || len > m_src.size() - m_pos) len = 1;
        std::string token = m_src.substr(m_pos, len);
        m_pos += len;

        MathNode n;
        n.kind = MathNodeKind::Symbol;
        if (token == "-") {
            n.text = "\xE2\x88\x92";  // Unicode minus U+2212
            n.italic = false;
            n.isOpSpacing = !unaryContext;
        } else if (token == "+" || token == "=" || token == "<" || token == ">") {
            n.text = token;
            n.italic = false;
            n.isOpSpacing = !(unaryContext && token == "+");
        } else if (len == 1 && std::isalpha(static_cast<unsigned char>(token[0]))) {
            n.text = token;
            n.italic = true;
        } else if (cp >= 0x2E80) {
            n.text = token;
            n.italic = false;
            n.isTextFont = true;
        } else {
            n.text = token;
            n.italic = false;
        }
        return n;
    }

    static void ApplyStyleRecursive(MathNode& node, bool setBold, bool setItalic) {
        if (node.kind == MathNodeKind::Symbol) {
            if (setBold) node.bold = true;
            if (setItalic) node.italic = true;
            if (setBold && !setItalic) node.italic = false;
        }
        for (auto& c : node.children) ApplyStyleRecursive(c, setBold, setItalic);
        for (auto& r : node.rows) {
            for (auto& cell : r) ApplyStyleRecursive(cell, setBold, setItalic);
        }
    }

    MathNode ParseEnvironment(const std::string& env, int depth) {
        const std::string endMarker = "\\end{" + env + "}";
        const size_t start = m_pos;
        size_t endPos = m_src.find(endMarker, m_pos);
        std::string body;
        if (endPos == std::string::npos) {
            body = m_src.substr(start);
            m_pos = m_src.size();
        } else {
            body = m_src.substr(start, endPos - start);
            m_pos = endPos + endMarker.size();
        }

        MathNode mat;
        mat.kind = MathNodeKind::Matrix;
        if (env == "pmatrix") { mat.leftDelim = "("; mat.rightDelim = ")"; }
        else if (env == "bmatrix") { mat.leftDelim = "["; mat.rightDelim = "]"; }
        else if (env == "vmatrix") { mat.leftDelim = "|"; mat.rightDelim = "|"; }
        else if (env == "Bmatrix") { mat.leftDelim = "{"; mat.rightDelim = "}"; }
        else if (env == "cases") { mat.leftDelim = "{"; mat.rightDelim = ""; }

        // Split by \\ into rows, and by & into columns (respecting braces)
        std::vector<std::string> rawRows;
        {
            int brace = 0;
            size_t rowStart = 0;
            for (size_t i = 0; i < body.size(); ++i) {
                if (body[i] == '{') ++brace;
                else if (body[i] == '}' && brace > 0) --brace;
                else if (brace == 0 && body[i] == '\\' && i + 1 < body.size() && body[i + 1] == '\\') {
                    rawRows.push_back(body.substr(rowStart, i - rowStart));
                    i += 1;
                    rowStart = i + 1;
                }
            }
            rawRows.push_back(body.substr(rowStart));
        }

        for (const auto& rr : rawRows) {
            bool allSpace = true;
            for (char c : rr) {
                if (!std::isspace(static_cast<unsigned char>(c))) { allSpace = false; break; }
            }
            if (allSpace && !rawRows.empty() && mat.rows.size() > 0 && &rr == &rawRows.back()) continue;

            std::vector<MathNode> rowCells;
            int brace = 0;
            size_t colStart = 0;
            for (size_t i = 0; i < rr.size(); ++i) {
                if (rr[i] == '{') ++brace;
                else if (rr[i] == '}' && brace > 0) --brace;
                else if (brace == 0 && rr[i] == '&') {
                    rowCells.push_back(MathParser(rr.substr(colStart, i - colStart)).ParseSequence(false, "", depth + 1));
                    colStart = i + 1;
                }
            }
            rowCells.push_back(MathParser(rr.substr(colStart)).ParseSequence(false, "", depth + 1));
            mat.rows.push_back(std::move(rowCells));
        }
        return mat;
    }

    MathNode ParseSequence(bool stopOnBrace, const std::string& stopCmd, int depth) {
        MathNode row;
        row.kind = MathNodeKind::Row;
        if (depth >= kMaxAstDepth) return row;

        std::vector<MathNode> multilineRows;

        while (m_pos < m_src.size()) {
            SkipWhitespace();
            if (m_pos >= m_src.size()) break;
            if (stopOnBrace && m_src[m_pos] == '}') break;
            if (!stopCmd.empty() && StartsWith(stopCmd.c_str())) break;
            if (StartsWith("\\end{")) break;

            // Top-level line break \\ -> stack as matrix rows
            if (StartsWith("\\\\")) {
                m_pos += 2;
                MathNode lineRow;
                lineRow.kind = MathNodeKind::Row;
                lineRow.children = std::move(row.children);
                row.children.clear();
                multilineRows.push_back(std::move(lineRow));
                continue;
            }

            // Handle \limits / \nolimits modifiers attached to preceding BigOp
            if (StartsWith("\\limits")) {
                m_pos += 7;
                if (!row.children.empty() && row.children.back().kind == MathNodeKind::BigOp) {
                    row.children.back().limitsAboveBelow = true;
                } else if (!row.children.empty() && row.children.back().kind == MathNodeKind::Script &&
                           !row.children.back().children.empty() &&
                           row.children.back().children[0].kind == MathNodeKind::BigOp) {
                    row.children.back().children[0].limitsAboveBelow = true;
                }
                continue;
            }
            if (StartsWith("\\nolimits")) {
                m_pos += 9;
                if (!row.children.empty() && row.children.back().kind == MathNodeKind::BigOp) {
                    row.children.back().limitsAboveBelow = false;
                } else if (!row.children.empty() && row.children.back().kind == MathNodeKind::Script &&
                           !row.children.back().children.empty() &&
                           row.children.back().children[0].kind == MathNodeKind::BigOp) {
                    row.children.back().children[0].limitsAboveBelow = false;
                }
                continue;
            }

            if (m_src[m_pos] == '&') {
                ++m_pos;
                continue;
            }

            MathNode atom;
            if (m_src[m_pos] == '^' || m_src[m_pos] == '_') {
                // Script with empty base
                atom.kind = MathNodeKind::Symbol;
                atom.text = "";
            } else {
                atom = ParseAtom(depth + 1, IsUnaryContext(row.children));
            }

            // Attach trailing ^ and _ in any order
            MathNode subNode;
            MathNode supNode;
            bool hasSub = false;
            bool hasSup = false;
            while (true) {
                SkipWhitespace();
                if (m_pos < m_src.size() && m_src[m_pos] == '^' && !hasSup) {
                    ++m_pos;
                    supNode = ParseGroupOrAtom(depth + 1);
                    hasSup = true;
                } else if (m_pos < m_src.size() && m_src[m_pos] == '_' && !hasSub) {
                    ++m_pos;
                    subNode = ParseGroupOrAtom(depth + 1);
                    hasSub = true;
                } else if (StartsWith("\\limits") && atom.kind == MathNodeKind::BigOp) {
                    m_pos += 7;
                    atom.limitsAboveBelow = true;
                } else if (StartsWith("\\nolimits") && atom.kind == MathNodeKind::BigOp) {
                    m_pos += 9;
                    atom.limitsAboveBelow = false;
                } else {
                    break;
                }
            }

            if (hasSub || hasSup) {
                MathNode script;
                script.kind = MathNodeKind::Script;
                script.children.push_back(std::move(atom));
                script.children.push_back(hasSub ? std::move(subNode) : MathNode{});
                script.children.push_back(hasSup ? std::move(supNode) : MathNode{});
                row.children.push_back(std::move(script));
            } else {
                row.children.push_back(std::move(atom));
            }
        }

        if (!multilineRows.empty()) {
            MathNode lastRow;
            lastRow.kind = MathNodeKind::Row;
            lastRow.children = std::move(row.children);
            multilineRows.push_back(std::move(lastRow));

            MathNode mat;
            mat.kind = MathNodeKind::Matrix;
            for (auto& r : multilineRows) {
                std::vector<MathNode> rowVec;
                rowVec.push_back(std::move(r));
                mat.rows.push_back(std::move(rowVec));
            }
            return mat;
        }

        if (row.children.size() == 1) {
            return std::move(row.children[0]);
        }
        return row;
    }
};

// ── Inline Unicode Math Converter ───────────────────────────────────────────

std::string MapSuperscriptChar(char c) {
    switch (c) {
        case '0': return "\xE2\x81\xB0";
        case '1': return "\xC2\xB9";
        case '2': return "\xC2\xB2";
        case '3': return "\xC2\xB3";
        case '4': return "\xE2\x81\xB4";
        case '5': return "\xE2\x81\xB5";
        case '6': return "\xE2\x81\xB6";
        case '7': return "\xE2\x81\xB7";
        case '8': return "\xE2\x81\xB8";
        case '9': return "\xE2\x81\xB9";
        case '+': return "\xE2\x81\xBA";
        case '-': return "\xE2\x81\xBB";
        case '=': return "\xE2\x81\xBC";
        case '(': return "\xE2\x81\xBD";
        case ')': return "\xE2\x81\xBE";
        case 'n': return "\xE2\x81\xBF";
        case 'i': return "\xE2\x81\xB1";
        default: return "";
    }
}

std::string MapSubscriptChar(char c) {
    switch (c) {
        case '0': return "\xE2\x82\x80";
        case '1': return "\xE2\x82\x81";
        case '2': return "\xE2\x82\x82";
        case '3': return "\xE2\x82\x83";
        case '4': return "\xE2\x82\x84";
        case '5': return "\xE2\x82\x85";
        case '6': return "\xE2\x82\x86";
        case '7': return "\xE2\x82\x87";
        case '8': return "\xE2\x82\x88";
        case '9': return "\xE2\x82\x89";
        case '+': return "\xE2\x82\x8A";
        case '-': return "\xE2\x82\x8B";
        case '=': return "\xE2\x82\x8C";
        case '(': return "\xE2\x82\x8D";
        case ')': return "\xE2\x82\x8E";
        default: return "";
    }
}

bool TryConvertScriptUnicode(const std::string& plain, bool isSuper, std::string& out) {
    if (plain.empty()) return false;
    out.clear();
    // Treat Unicode minus U+2212 as '-'
    for (size_t i = 0; i < plain.size();) {
        if (i + 3 <= plain.size() &&
            static_cast<unsigned char>(plain[i]) == 0xE2 &&
            static_cast<unsigned char>(plain[i + 1]) == 0x88 &&
            static_cast<unsigned char>(plain[i + 2]) == 0x92) {
            out += isSuper ? "\xE2\x81\xBB" : "\xE2\x82\x8B";
            i += 3;
            continue;
        }
        std::string mapped = isSuper ? MapSuperscriptChar(plain[i]) : MapSubscriptChar(plain[i]);
        if (mapped.empty()) return false;
        out += mapped;
        ++i;
    }
    return true;
}

bool IsAtomicInlineNode(const MathNode& n) {
    if (n.kind == MathNodeKind::Symbol) {
        return n.text.size() <= 4;
    }
    return false;
}

std::string NodeToUnicode(const MathNode& n) {
    switch (n.kind) {
        case MathNodeKind::Symbol:
            return n.text;
        case MathNodeKind::Space:
            return (n.spaceEm < 0.0f) ? "" : " ";
        case MathNodeKind::Row: {
            std::string out;
            for (const auto& c : n.children) {
                if (c.kind == MathNodeKind::Symbol && c.isOpSpacing) {
                    if (!out.empty() && out.back() != ' ') out.push_back(' ');
                    out += c.text;
                    out.push_back(' ');
                } else {
                    out += NodeToUnicode(c);
                }
            }
            while (!out.empty() && out.back() == ' ') out.pop_back();
            return out;
        }
        case MathNodeKind::Frac: {
            if (n.children.size() < 2) return "";
            std::string a = NodeToUnicode(n.children[0]);
            std::string b = NodeToUnicode(n.children[1]);
            if (!IsAtomicInlineNode(n.children[0])) a = "(" + a + ")";
            if (!IsAtomicInlineNode(n.children[1])) b = "(" + b + ")";
            return n.drawBar ? (a + "/" + b) : ("C(" + a + ", " + b + ")");
        }
        case MathNodeKind::Sqrt: {
            if (n.children.empty()) return "\xE2\x88\x9A";
            std::string body = NodeToUnicode(n.children[0]);
            std::string rad = IsAtomicInlineNode(n.children[0])
                                  ? ("\xE2\x88\x9A" + body)
                                  : ("\xE2\x88\x9A(" + body + ")");
            if (n.children.size() >= 2) {
                std::string idx = NodeToUnicode(n.children[1]);
                std::string supIdx;
                if (TryConvertScriptUnicode(idx, true, supIdx)) {
                    return supIdx + rad;
                }
                return idx + rad;
            }
            return rad;
        }
        case MathNodeKind::BigOp:
            return n.text;
        case MathNodeKind::Script: {
            if (n.children.size() < 3) return "";
            std::string out = NodeToUnicode(n.children[0]);
            std::string subStr = NodeToUnicode(n.children[1]);
            std::string supStr = NodeToUnicode(n.children[2]);
            if (!subStr.empty()) {
                std::string uni;
                if (TryConvertScriptUnicode(subStr, false, uni)) {
                    out += uni;
                } else {
                    out += "_(" + subStr + ")";
                }
            }
            if (!supStr.empty()) {
                std::string uni;
                if (TryConvertScriptUnicode(supStr, true, uni)) {
                    out += uni;
                } else {
                    out += "^(" + supStr + ")";
                }
            }
            return out;
        }
        case MathNodeKind::Delimited: {
            std::string inner = n.children.empty() ? "" : NodeToUnicode(n.children[0]);
            return n.leftDelim + inner + n.rightDelim;
        }
        case MathNodeKind::Accent: {
            std::string inner = n.children.empty() ? "" : NodeToUnicode(n.children[0]);
            if (n.text == "vec") return inner + "\xE2\x83\x97";
            if (n.text == "hat") return inner + "\xCC\x82";
            if (n.text == "bar" || n.text == "overline") return inner + "\xCC\x84";
            if (n.text == "tilde") return inner + "\xCC\x83";
            if (n.text == "dot") return inner + "\xCC\x87";
            if (n.text == "ddot") return inner + "\xCC\x88";
            return inner;
        }
        case MathNodeKind::Matrix: {
            std::string out = n.leftDelim;
            for (size_t r = 0; r < n.rows.size(); ++r) {
                if (r > 0) out += "; ";
                for (size_t c = 0; c < n.rows[r].size(); ++c) {
                    if (c > 0) out += ", ";
                    out += NodeToUnicode(n.rows[r][c]);
                }
            }
            out += n.rightDelim;
            return out;
        }
    }
    return "";
}

// ── 2D Layout Engine ────────────────────────────────────────────────────────

ECDI::Font MakeMathFont(float size, bool italic, bool bold, bool isTextFont) {
    if (isTextFont) {
        return harness::SansFont(size, bold ? 700 : 400);
    }
    ECDI::Font f;
    f.size = size;
    f.family = "Cambria Math";
    f.weight = bold ? 700 : 400;
    f.italic = italic;
    return f;
}

}  // namespace

struct MathFormulaWidget::LayoutBox {
    enum class Kind {
        Empty,
        Text,
        Group,
        FracBar,
        SqrtRadical,
        Delim,
        Line
    };

    struct ChildPos {
        std::shared_ptr<LayoutBox> box;
        float dx = 0.0f;
        float dy = 0.0f;  // offset from parent baseline to child baseline
    };

    Kind kind = Kind::Empty;
    float width = 0.0f;
    float ascent = 0.0f;
    float descent = 0.0f;

    std::string text;
    ECDI::Font font;
    std::string delimChar;
    float lineThickness = 1.2f;
    float x1 = 0.0f, y1 = 0.0f, x2 = 0.0f, y2 = 0.0f;
    std::vector<ChildPos> children;
};

namespace {

using BoxPtr = std::shared_ptr<MathFormulaWidget::LayoutBox>;
using Box = MathFormulaWidget::LayoutBox;

BoxPtr MakeEmptyBox() {
    return std::make_shared<Box>();
}

BoxPtr LayoutNode(const MathNode& node, ECDI::TextMeasurer& measurer, float fontSize) {
    const float axisOffset = -0.32f * measurer.LineHeight(MakeMathFont(fontSize, false, false, false));

    switch (node.kind) {
        case MathNodeKind::Space: {
            auto b = std::make_shared<Box>();
            b->kind = Box::Kind::Empty;
            b->width = node.spaceEm * fontSize;
            return b;
        }

        case MathNodeKind::Symbol: {
            auto b = std::make_shared<Box>();
            b->kind = Box::Kind::Text;
            b->text = node.text;
            const bool useSans = node.isTextFont || ContainsCjkCodepoint(node.text);
            b->font = MakeMathFont(fontSize, node.italic, node.bold, useSans);
            if (node.text.empty()) {
                b->width = 0.0f;
                b->ascent = measurer.Ascent(b->font);
                b->descent = measurer.Descent(b->font);
                return b;
            }
            const ECDI::Size sz = measurer.MeasureText(b->font, node.text);
            b->width = sz.width;
            b->ascent = std::max(1.0f, measurer.Ascent(b->font));
            b->descent = std::max(0.0f, measurer.Descent(b->font));
            return b;
        }

        case MathNodeKind::Row: {
            auto b = std::make_shared<Box>();
            b->kind = Box::Kind::Group;
            float curX = 0.0f;
            float maxAsc = 0.0f;
            float maxDesc = 0.0f;
            for (const auto& c : node.children) {
                BoxPtr cb = LayoutNode(c, measurer, fontSize);
                float prePad = 0.0f;
                float postPad = 0.0f;
                if (c.kind == MathNodeKind::Symbol && c.isOpSpacing) {
                    prePad = 0.22f * fontSize;
                    postPad = 0.22f * fontSize;
                }
                curX += prePad;
                b->children.push_back({cb, curX, 0.0f});
                curX += cb->width + postPad;
                maxAsc = std::max(maxAsc, cb->ascent);
                maxDesc = std::max(maxDesc, cb->descent);
            }
            b->width = std::max(0.0f, curX);
            b->ascent = maxAsc;
            b->descent = maxDesc;
            return b;
        }

        case MathNodeKind::Frac: {
            const float childSize = std::max(11.5f, fontSize * 0.88f);
            BoxPtr num = node.children.size() > 0 ? LayoutNode(node.children[0], measurer, childSize) : MakeEmptyBox();
            BoxPtr den = node.children.size() > 1 ? LayoutNode(node.children[1], measurer, childSize) : MakeEmptyBox();
            const float padX = 4.0f;
            const float gap = 3.0f;
            const float barW = std::max(num->width, den->width) + 2.0f * padX;

            auto b = std::make_shared<Box>();
            b->kind = Box::Kind::Group;
            b->width = barW;

            const float numBaselineDy = axisOffset - gap - num->descent;
            const float denBaselineDy = axisOffset + gap + den->ascent;
            b->children.push_back({num, (barW - num->width) * 0.5f, numBaselineDy});
            b->children.push_back({den, (barW - den->width) * 0.5f, denBaselineDy});

            if (node.drawBar) {
                auto bar = std::make_shared<Box>();
                bar->kind = Box::Kind::FracBar;
                bar->width = barW;
                bar->lineThickness = 1.2f;
                b->children.push_back({bar, 0.0f, axisOffset});
            }

            b->ascent = std::max(1.0f, -(numBaselineDy - num->ascent));
            b->descent = std::max(0.0f, denBaselineDy + den->descent);
            return b;
        }

        case MathNodeKind::Sqrt: {
            BoxPtr inner = node.children.size() > 0 ? LayoutNode(node.children[0], measurer, fontSize) : MakeEmptyBox();
            const float minH = measurer.LineHeight(MakeMathFont(fontSize, false, false, false));
            const float innerAsc = std::max(inner->ascent, minH * 0.72f);
            const float innerDesc = std::max(inner->descent, minH * 0.22f);
            const float topGap = 3.0f;
            const float hookW = std::max(11.0f, fontSize * 0.65f);
            const float rightPad = 4.0f;

            float indexW = 0.0f;
            BoxPtr idxBox;
            if (node.children.size() > 1) {
                idxBox = LayoutNode(node.children[1], measurer, std::max(10.0f, fontSize * 0.65f));
                indexW = std::max(0.0f, idxBox->width - hookW * 0.45f);
            }

            auto rad = std::make_shared<Box>();
            rad->kind = Box::Kind::SqrtRadical;
            rad->width = hookW + inner->width + rightPad;
            rad->ascent = innerAsc + topGap + 2.0f;
            rad->descent = innerDesc;
            rad->lineThickness = 1.3f;

            auto b = std::make_shared<Box>();
            b->kind = Box::Kind::Group;
            b->width = indexW + rad->width;
            b->children.push_back({rad, indexW, 0.0f});
            b->children.push_back({inner, indexW + hookW, 0.0f});
            b->ascent = rad->ascent;
            b->descent = rad->descent;

            if (idxBox) {
                const float idxDy = -(innerAsc * 0.55f) - idxBox->descent;
                b->children.push_back({idxBox, 0.0f, idxDy});
                b->ascent = std::max(b->ascent, -(idxDy - idxBox->ascent));
            }
            return b;
        }

        case MathNodeKind::BigOp: {
            const float scale = node.isTextFont ? 1.0f : (node.limitsAboveBelow ? 1.45f : 1.75f);
            const float opSize = fontSize * scale;
            ECDI::Font opFont = MakeMathFont(opSize, false, false, node.isTextFont);
            const ECDI::Size sz = measurer.MeasureText(opFont, node.text);
            const float asc = measurer.Ascent(opFont);
            const float desc = measurer.Descent(opFont);
            // Center operator vertically around math axis
            const float midFromBaseline = -(asc - desc) * 0.5f;
            const float opDy = axisOffset - midFromBaseline;

            auto opText = std::make_shared<Box>();
            opText->kind = Box::Kind::Text;
            opText->text = node.text;
            opText->font = opFont;
            opText->width = sz.width;
            opText->ascent = asc;
            opText->descent = desc;

            auto b = std::make_shared<Box>();
            b->kind = Box::Kind::Group;
            b->width = sz.width;
            b->children.push_back({opText, 0.0f, opDy});
            b->ascent = std::max(1.0f, -(opDy - asc));
            b->descent = std::max(0.0f, opDy + desc);
            return b;
        }

        case MathNodeKind::Script: {
            const MathNode& baseNode = node.children.size() > 0 ? node.children[0] : MathNode{};
            const MathNode& subNode = node.children.size() > 1 ? node.children[1] : MathNode{};
            const MathNode& supNode = node.children.size() > 2 ? node.children[2] : MathNode{};

            const bool hasSub = !(subNode.kind == MathNodeKind::Row && subNode.children.empty() && subNode.text.empty());
            const bool hasSup = !(supNode.kind == MathNodeKind::Row && supNode.children.empty() && supNode.text.empty());

            BoxPtr baseBox = LayoutNode(baseNode, measurer, fontSize);
            const float scriptSize = std::max(10.5f, fontSize * 0.72f);
            BoxPtr subBox = hasSub ? LayoutNode(subNode, measurer, scriptSize) : nullptr;
            BoxPtr supBox = hasSup ? LayoutNode(supNode, measurer, scriptSize) : nullptr;

            auto b = std::make_shared<Box>();
            b->kind = Box::Kind::Group;

            if (baseNode.kind == MathNodeKind::BigOp && baseNode.limitsAboveBelow) {
                const float gap = 2.0f;
                float totalW = baseBox->width;
                if (subBox) totalW = std::max(totalW, subBox->width);
                if (supBox) totalW = std::max(totalW, supBox->width);

                b->width = totalW + 2.0f;
                b->children.push_back({baseBox, (b->width - baseBox->width) * 0.5f, 0.0f});
                b->ascent = baseBox->ascent;
                b->descent = baseBox->descent;

                if (supBox) {
                    const float supDy = -baseBox->ascent - gap - supBox->descent;
                    b->children.push_back({supBox, (b->width - supBox->width) * 0.5f, supDy});
                    b->ascent = std::max(b->ascent, -(supDy - supBox->ascent));
                }
                if (subBox) {
                    const float subDy = baseBox->descent + gap + subBox->ascent;
                    b->children.push_back({subBox, (b->width - subBox->width) * 0.5f, subDy});
                    b->descent = std::max(b->descent, subDy + subBox->descent);
                }
                return b;
            }

            // Standard side scripts
            b->children.push_back({baseBox, 0.0f, 0.0f});
            b->ascent = baseBox->ascent;
            b->descent = baseBox->descent;

            float scriptX = baseBox->width + 1.0f;
            float maxScriptW = 0.0f;
            float supDy = 0.0f;
            float subDy = 0.0f;

            if (supBox) {
                supDy = -baseBox->ascent * 0.62f;
                if (baseNode.kind == MathNodeKind::BigOp) {
                    supDy = -baseBox->ascent * 0.78f;
                }
                b->ascent = std::max(b->ascent, -(supDy - supBox->ascent));
                maxScriptW = std::max(maxScriptW, supBox->width);
            }
            if (subBox) {
                subDy = std::max(0.26f * fontSize, baseBox->descent * 0.75f + 0.16f * fontSize);
                if (baseNode.kind == MathNodeKind::BigOp) {
                    subDy = baseBox->descent * 0.85f + 0.18f * fontSize;
                }
                b->descent = std::max(b->descent, subDy + subBox->descent);
                maxScriptW = std::max(maxScriptW, subBox->width);
            }
            if (supBox && subBox) {
                const float supBottom = supDy + supBox->descent;
                const float subTop = subDy - subBox->ascent;
                if (subTop < supBottom + 2.0f) {
                    const float shift = (supBottom + 2.0f - subTop) * 0.5f;
                    supDy -= shift;
                    subDy += shift;
                    b->ascent = std::max(b->ascent, -(supDy - supBox->ascent));
                    b->descent = std::max(b->descent, subDy + subBox->descent);
                }
            }
            if (supBox) b->children.push_back({supBox, scriptX, supDy});
            if (subBox) b->children.push_back({subBox, scriptX, subDy});
            b->width = scriptX + maxScriptW;
            return b;
        }

        case MathNodeKind::Delimited: {
            BoxPtr inner = node.children.empty() ? MakeEmptyBox() : LayoutNode(node.children[0], measurer, fontSize);
            const float h = std::max(inner->ascent + inner->descent, fontSize * 1.1f);
            auto b = std::make_shared<Box>();
            b->kind = Box::Kind::Group;

            float curX = 0.0f;
            if (!node.leftDelim.empty()) {
                auto ld = std::make_shared<Box>();
                ld->kind = Box::Kind::Delim;
                ld->delimChar = node.leftDelim;
                ld->width = std::max(6.0f, std::min(12.0f, h * 0.24f));
                ld->ascent = inner->ascent + 2.0f;
                ld->descent = inner->descent + 2.0f;
                b->children.push_back({ld, curX, 0.0f});
                curX += ld->width + 2.0f;
            }
            b->children.push_back({inner, curX, 0.0f});
            curX += inner->width;
            if (!node.rightDelim.empty()) {
                curX += 2.0f;
                auto rd = std::make_shared<Box>();
                rd->kind = Box::Kind::Delim;
                rd->delimChar = node.rightDelim;
                rd->width = std::max(6.0f, std::min(12.0f, h * 0.24f));
                rd->ascent = inner->ascent + 2.0f;
                rd->descent = inner->descent + 2.0f;
                b->children.push_back({rd, curX, 0.0f});
                curX += rd->width;
            }
            b->width = curX;
            b->ascent = inner->ascent + 2.0f;
            b->descent = inner->descent + 2.0f;
            return b;
        }

        case MathNodeKind::Accent: {
            BoxPtr inner = node.children.empty() ? MakeEmptyBox() : LayoutNode(node.children[0], measurer, fontSize);
            auto b = std::make_shared<Box>();
            b->kind = Box::Kind::Group;
            b->width = inner->width;
            b->children.push_back({inner, 0.0f, 0.0f});
            b->ascent = inner->ascent;
            b->descent = inner->descent;

            if (node.text == "overline" || node.text == "bar") {
                auto ln = std::make_shared<Box>();
                ln->kind = Box::Kind::FracBar;
                ln->width = inner->width;
                ln->lineThickness = 1.1f;
                const float dy = -inner->ascent - 2.5f;
                b->children.push_back({ln, 0.0f, dy});
                b->ascent = inner->ascent + 4.5f;
            } else if (node.text == "underline") {
                auto ln = std::make_shared<Box>();
                ln->kind = Box::Kind::FracBar;
                ln->width = inner->width;
                ln->lineThickness = 1.1f;
                const float dy = inner->descent + 2.5f;
                b->children.push_back({ln, 0.0f, dy});
                b->descent = inner->descent + 4.5f;
            } else {
                std::string sym = "^";
                if (node.text == "tilde") sym = "~";
                else if (node.text == "vec") sym = "\xE2\x86\x92";
                else if (node.text == "dot") sym = "\xCB\x99";
                else if (node.text == "ddot") sym = "\xC2\xA8";
                ECDI::Font accFont = MakeMathFont(std::max(10.0f, fontSize * 0.72f), false, false, false);
                const ECDI::Size sz = measurer.MeasureText(accFont, sym);
                auto acc = std::make_shared<Box>();
                acc->kind = Box::Kind::Text;
                acc->text = sym;
                acc->font = accFont;
                acc->width = sz.width;
                acc->ascent = measurer.Ascent(accFont);
                acc->descent = measurer.Descent(accFont);
                const float dy = -inner->ascent + acc->descent * 0.35f;
                b->children.push_back({acc, (inner->width - sz.width) * 0.5f, dy});
                b->ascent = std::max(b->ascent, -(dy - acc->ascent));
            }
            return b;
        }

        case MathNodeKind::Matrix: {
            const size_t nRows = node.rows.size();
            size_t nCols = 0;
            for (const auto& r : node.rows) nCols = std::max(nCols, r.size());

            std::vector<std::vector<BoxPtr>> grid(nRows);
            std::vector<float> colW(nCols, 0.0f);
            std::vector<float> rowAsc(nRows, 0.0f);
            std::vector<float> rowDesc(nRows, 0.0f);

            const float minRowH = measurer.LineHeight(MakeMathFont(fontSize, false, false, false));
            for (size_t r = 0; r < nRows; ++r) {
                grid[r].resize(nCols);
                rowAsc[r] = minRowH * 0.72f;
                rowDesc[r] = minRowH * 0.25f;
                for (size_t c = 0; c < nCols; ++c) {
                    if (c < node.rows[r].size()) {
                        grid[r][c] = LayoutNode(node.rows[r][c], measurer, fontSize);
                    } else {
                        grid[r][c] = MakeEmptyBox();
                    }
                    colW[c] = std::max(colW[c], grid[r][c]->width);
                    rowAsc[r] = std::max(rowAsc[r], grid[r][c]->ascent);
                    rowDesc[r] = std::max(rowDesc[r], grid[r][c]->descent);
                }
            }

            const float colGap = 14.0f;
            const float rowGap = 6.0f;
            float innerW = 0.0f;
            for (size_t c = 0; c < nCols; ++c) {
                if (c > 0) innerW += colGap;
                innerW += colW[c];
            }
            float totalH = 0.0f;
            for (size_t r = 0; r < nRows; ++r) {
                if (r > 0) totalH += rowGap;
                totalH += rowAsc[r] + rowDesc[r];
            }

            auto inner = std::make_shared<Box>();
            inner->kind = Box::Kind::Group;
            inner->width = innerW;
            inner->ascent = totalH * 0.5f - axisOffset;
            inner->descent = totalH * 0.5f + axisOffset;

            float curY = -inner->ascent;
            for (size_t r = 0; r < nRows; ++r) {
                const float baselineDy = curY + rowAsc[r];
                float curX = 0.0f;
                for (size_t c = 0; c < nCols; ++c) {
                    const BoxPtr& cell = grid[r][c];
                    const float alignX = (nCols > 1 && node.leftDelim != "{")
                                             ? (colW[c] - cell->width) * 0.5f
                                             : 0.0f;
                    inner->children.push_back({cell, curX + alignX, baselineDy});
                    curX += colW[c] + colGap;
                }
                curY += rowAsc[r] + rowDesc[r] + rowGap;
            }

            if (node.leftDelim.empty() && node.rightDelim.empty()) {
                return inner;
            }

            auto b = std::make_shared<Box>();
            b->kind = Box::Kind::Group;
            float curX = 0.0f;
            if (!node.leftDelim.empty()) {
                auto ld = std::make_shared<Box>();
                ld->kind = Box::Kind::Delim;
                ld->delimChar = node.leftDelim;
                ld->width = std::max(7.0f, std::min(13.0f, totalH * 0.2f));
                ld->ascent = inner->ascent + 2.0f;
                ld->descent = inner->descent + 2.0f;
                b->children.push_back({ld, curX, 0.0f});
                curX += ld->width + 3.0f;
            }
            b->children.push_back({inner, curX, 0.0f});
            curX += inner->width;
            if (!node.rightDelim.empty()) {
                curX += 3.0f;
                auto rd = std::make_shared<Box>();
                rd->kind = Box::Kind::Delim;
                rd->delimChar = node.rightDelim;
                rd->width = std::max(7.0f, std::min(13.0f, totalH * 0.2f));
                rd->ascent = inner->ascent + 2.0f;
                rd->descent = inner->descent + 2.0f;
                b->children.push_back({rd, curX, 0.0f});
                curX += rd->width;
            }
            b->width = curX;
            b->ascent = inner->ascent + 2.0f;
            b->descent = inner->descent + 2.0f;
            return b;
        }
    }
    return MakeEmptyBox();
}

void PaintDelim(ECDI::PaintContext& ctx, const std::string& delim,
                float x, float topY, float bottomY, float w, const ECDI::Color& ink) {
    const float h = std::max(4.0f, bottomY - topY);
    const float midY = (topY + bottomY) * 0.5f;
    const float lw = 1.25f;

    if (delim == "|") {
        ctx.DrawLine(ECDI::Point{x + w * 0.5f, topY}, ECDI::Point{x + w * 0.5f, bottomY}, lw, ink);
        return;
    }
    if (delim == "\xE2\x80\x96") {  // ||
        ctx.DrawLine(ECDI::Point{x + w * 0.35f, topY}, ECDI::Point{x + w * 0.35f, bottomY}, lw, ink);
        ctx.DrawLine(ECDI::Point{x + w * 0.70f, topY}, ECDI::Point{x + w * 0.70f, bottomY}, lw, ink);
        return;
    }
    if (delim == "[") {
        const float xR = x + w * 0.85f;
        const float xL = x + w * 0.25f;
        ctx.DrawLine(ECDI::Point{xR, topY}, ECDI::Point{xL, topY}, lw, ink);
        ctx.DrawLine(ECDI::Point{xL, topY}, ECDI::Point{xL, bottomY}, lw, ink);
        ctx.DrawLine(ECDI::Point{xL, bottomY}, ECDI::Point{xR, bottomY}, lw, ink);
        return;
    }
    if (delim == "]") {
        const float xL = x + w * 0.15f;
        const float xR = x + w * 0.75f;
        ctx.DrawLine(ECDI::Point{xL, topY}, ECDI::Point{xR, topY}, lw, ink);
        ctx.DrawLine(ECDI::Point{xR, topY}, ECDI::Point{xR, bottomY}, lw, ink);
        ctx.DrawLine(ECDI::Point{xR, bottomY}, ECDI::Point{xL, bottomY}, lw, ink);
        return;
    }
    if (delim == "(" || delim == ")") {
        const bool isLeft = (delim == "(");
        const float xOuter = isLeft ? (x + w * 0.80f) : (x + w * 0.20f);
        const float xInner = isLeft ? (x + w * 0.22f) : (x + w * 0.78f);
        const int segs = 12;
        for (int s = 0; s < segs; ++s) {
            const float t0 = static_cast<float>(s) / segs;
            const float t1 = static_cast<float>(s + 1) / segs;
            const float u0 = 2.0f * t0 - 1.0f;
            const float u1 = 2.0f * t1 - 1.0f;
            const float px0 = xInner + (xOuter - xInner) * (u0 * u0);
            const float px1 = xInner + (xOuter - xInner) * (u1 * u1);
            ctx.DrawLine(ECDI::Point{px0, topY + t0 * h}, ECDI::Point{px1, topY + t1 * h}, lw, ink);
        }
        return;
    }
    if (delim == "{" || delim == "}") {
        const bool isLeft = (delim == "{");
        const float xTip = isLeft ? (x + w * 0.12f) : (x + w * 0.88f);
        const float xMid = x + w * 0.50f;
        const float xEnd = isLeft ? (x + w * 0.88f) : (x + w * 0.12f);
        const float c = std::min(6.0f, h * 0.15f);
        ctx.DrawLine(ECDI::Point{xEnd, topY}, ECDI::Point{xMid, topY + c}, lw, ink);
        ctx.DrawLine(ECDI::Point{xMid, topY + c}, ECDI::Point{xMid, midY - c}, lw, ink);
        ctx.DrawLine(ECDI::Point{xMid, midY - c}, ECDI::Point{xTip, midY}, lw, ink);
        ctx.DrawLine(ECDI::Point{xTip, midY}, ECDI::Point{xMid, midY + c}, lw, ink);
        ctx.DrawLine(ECDI::Point{xMid, midY + c}, ECDI::Point{xMid, bottomY - c}, lw, ink);
        ctx.DrawLine(ECDI::Point{xMid, bottomY - c}, ECDI::Point{xEnd, bottomY}, lw, ink);
        return;
    }
    if (delim == "\xE2\x9F\xA8") {  // <
        ctx.DrawLine(ECDI::Point{x + w * 0.85f, topY}, ECDI::Point{x + w * 0.15f, midY}, lw, ink);
        ctx.DrawLine(ECDI::Point{x + w * 0.15f, midY}, ECDI::Point{x + w * 0.85f, bottomY}, lw, ink);
        return;
    }
    if (delim == "\xE2\x9F\xA9") {  // >
        ctx.DrawLine(ECDI::Point{x + w * 0.15f, topY}, ECDI::Point{x + w * 0.85f, midY}, lw, ink);
        ctx.DrawLine(ECDI::Point{x + w * 0.85f, midY}, ECDI::Point{x + w * 0.15f, bottomY}, lw, ink);
        return;
    }
    ctx.DrawText(ECDI::Point{x, topY}, delim, ink, MakeMathFont(16.0f, false, false, false));
}

void PaintBox(ECDI::PaintContext& ctx, const BoxPtr& b, float originX, float baselineY, const ECDI::Color& ink) {
    if (!b) return;
    switch (b->kind) {
        case Box::Kind::Empty:
            return;
        case Box::Kind::Text: {
            if (!b->text.empty()) {
                // DrawText takes top-left of the text cell: baselineY - ascent
                ctx.DrawText(ECDI::Point{originX, baselineY - b->ascent}, b->text, ink, b->font);
            }
            return;
        }
        case Box::Kind::FracBar: {
            ctx.DrawRect(ECDI::Rect{originX, baselineY - b->lineThickness * 0.5f, b->width, b->lineThickness}, ink);
            return;
        }
        case Box::Kind::SqrtRadical: {
            const float topY = baselineY - b->ascent + 1.5f;
            const float botY = baselineY + b->descent - 1.0f;
            const float hookW = std::min(12.0f, b->width * 0.35f);
            const float midY = topY + (botY - topY) * 0.58f;
            ctx.DrawLine(ECDI::Point{originX + 1.0f, midY}, ECDI::Point{originX + hookW * 0.35f, midY - 1.5f}, b->lineThickness, ink);
            ctx.DrawLine(ECDI::Point{originX + hookW * 0.35f, midY - 1.5f}, ECDI::Point{originX + hookW * 0.62f, botY}, b->lineThickness, ink);
            ctx.DrawLine(ECDI::Point{originX + hookW * 0.62f, botY}, ECDI::Point{originX + hookW, topY}, b->lineThickness, ink);
            ctx.DrawRect(ECDI::Rect{originX + hookW, topY - b->lineThickness * 0.5f, b->width - hookW, b->lineThickness}, ink);
            return;
        }
        case Box::Kind::Delim: {
            PaintDelim(ctx, b->delimChar, originX, baselineY - b->ascent, baselineY + b->descent, b->width, ink);
            return;
        }
        case Box::Kind::Line: {
            ctx.DrawLine(ECDI::Point{originX + b->x1, baselineY + b->y1},
                         ECDI::Point{originX + b->x2, baselineY + b->y2}, b->lineThickness, ink);
            return;
        }
        case Box::Kind::Group: {
            for (const auto& c : b->children) {
                PaintBox(ctx, c.box, originX + c.dx, baselineY + c.dy, ink);
            }
            return;
        }
    }
}

}  // namespace

MathNode ParseMathAst(const std::string& latex) {
    return MathParser(latex).Parse();
}

std::string RenderMathToUnicode(const std::string& latex) {
    return NodeToUnicode(ParseMathAst(latex));
}

MathFormulaWidget::MathFormulaWidget(const std::string& latex, const ECDI::Color& ink, float baseFontSize)
    : m_latex(latex), m_ink(ink), m_baseFontSize(baseFontSize), m_ast(ParseMathAst(latex)) {
    SetStyle(ECDI::PanelStyleOverride{
        .background = ECDI::Color(0, 0, 0, 0),
        .cornerRadius = 0.0f,
        .borderWidth = 0.0f});
}

MathFormulaWidget::~MathFormulaWidget() = default;

void MathFormulaWidget::EnsureLayout(ECDI::TextMeasurer& measurer) {
    if (!m_layoutValid || !m_rootBox) {
        m_rootBox = LayoutNode(m_ast, measurer, m_baseFontSize);
        m_layoutValid = true;
    }
}

ECDI::Size MathFormulaWidget::MeasureFormula(ECDI::TextMeasurer& measurer) {
    EnsureLayout(measurer);
    const float w = std::ceil(m_rootBox->width) + 2.0f * m_padX;
    const float h = std::ceil(m_rootBox->ascent + m_rootBox->descent) + 2.0f * m_padY;
    return ECDI::Size{std::max(24.0f, w), std::max(24.0f, h)};
}

void MathFormulaWidget::OnPaint(ECDI::PaintContext& ctx, int x, int y) {
    ECDI::Panel::OnPaint(ctx, x, y);
    EnsureLayout(ctx.GetTextMeasurer());
    if (!m_rootBox) return;

    const float boxW = static_cast<float>(GetWidth());
    const float boxH = static_cast<float>(GetHeight());
    const float contentW = m_rootBox->width;
    const float contentH = m_rootBox->ascent + m_rootBox->descent;

    const float startX = static_cast<float>(x) +
                         std::max(m_padX, (boxW - contentW) * 0.5f);
    const float topY = static_cast<float>(y) +
                       std::max(m_padY, (boxH - contentH) * 0.5f);
    const float baselineY = topY + m_rootBox->ascent;

    PaintBox(ctx, m_rootBox, startX, baselineY, m_ink);
}

}  // namespace harness::math
