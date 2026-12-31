#pragma once

#include "lemon/jobs/job_types.h"
#include "lemon/utils/json_utils.h"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace lemon {
namespace jobs {

inline constexpr int kMaxExpressionNesting = 64;

inline constexpr size_t kMaxReferencedBytes = 64u * 1024u * 1024u;

class SizeBudget {
public:
    // A short value takes far more memory than its text.
    static constexpr size_t kValueBytes = 64;

    explicit SizeBudget(size_t bytes) : left_(bytes) {}

    bool take(const json& value, bool escaped = false) {
        if (!take_one(value, escaped)) return false;
        // Recursion could exhaust the stack on a deep value.
        std::vector<const json*> pending;
        if (value.is_structured()) pending.push_back(&value);
        while (!pending.empty()) {
            const json& parent = *pending.back();
            pending.pop_back();
            for (auto it = parent.begin(); it != parent.end(); ++it) {
                if (parent.is_object() && !take_text(it.key(), escaped)) return false;
                if (!take_one(*it, escaped)) return false;
                if (it->is_structured()) pending.push_back(&*it);
            }
        }
        return true;
    }

    size_t left() const { return left_; }

private:
    bool take_one(const json& value, bool escaped) {
        if (value.is_string()) return take_text(value.get_ref<const std::string&>(), escaped);
        return take_bytes(kValueBytes);
    }
    bool take_text(const std::string& text, bool escaped) {
        if (!take_bytes(kValueBytes) || !take_bytes(text.size())) return false;
        for (size_t i = 0; escaped && i < text.size(); ++i) {
            const char c = text[i];
            if (c == '"' || c == '\\' || (c >= '\b' && c <= '\r' && c != '\v')) {
                if (!take_bytes(1)) return false;
            } else if ((unsigned char)c < 0x20 && !take_bytes(5)) {
                return false;
            }
        }
        return true;
    }
    bool take_bytes(size_t bytes) {
        if (bytes > left_) {
            left_ = 0;
            return false;
        }
        left_ -= bytes;
        return true;
    }

    size_t left_;
};

namespace expr_detail {

inline const json& resolve_ref_path(const std::string& path, const json& ctx) {
    const json* cur = &ctx;
    size_t start = 0;
    while (start <= path.size()) {
        size_t dot = path.find('.', start);
        std::string seg = path.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        const auto found = cur->is_object() ? cur->find(seg) : cur->end();
        if (found != cur->end()) {
            cur = &*found;
        } else if (cur->is_array()) {
            char* end = nullptr;
            long idx = std::strtol(seg.c_str(), &end, 10);
            if (end == seg.c_str() || *end != '\0' || idx < 0 || (size_t)idx >= cur->size())
                throw JobError(400, "unknown reference: ${" + path + "}");
            cur = &(*cur)[(size_t)idx];
        } else {
            throw JobError(400, "unknown reference: ${" + path + "}");
        }
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return *cur;
}

inline std::string stringify(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    if (v.is_number()) return std::to_string(v.get<double>());
    if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
    if (v.is_null()) return "";
    return v.dump();
}

inline bool nests_deeper(const json& value, int levels) {
    if (!value.is_structured()) return false;
    if (levels == 0) return true;
    for (const auto& e : value)
        if (nests_deeper(e, levels - 1)) return true;
    return false;
}

inline const json& resolve_ref(const std::string& path, const json& ctx, SizeBudget& budget,
                               bool in_text = false) {
    const json& value = resolve_ref_path(path, ctx);
    const bool fits = in_text && value.is_number()
                          ? budget.take(stringify(value))
                          : budget.take(value, in_text && value.is_structured());
    if (!fits)
        throw JobError(400, "the references of a step must not put in more than "
                                + std::to_string(kMaxReferencedBytes / (1024 * 1024)) + " MiB");
    if (nests_deeper(value, utils::JsonUtils::kMaxNesting))
        throw JobError(400, "a referenced value must not nest deeper than "
                                + std::to_string(utils::JsonUtils::kMaxNesting) + " levels");
    return value;
}

inline bool truthy(const json& v) {
    if (v.is_boolean()) return v.get<bool>();
    if (v.is_number()) return v.get<double>() != 0.0;
    if (v.is_string()) return !v.get<std::string>().empty();
    if (v.is_null()) return false;
    return !v.empty();
}

enum class Tok { Num, Str, Ref, True, False, Null, Op, End };

struct Token {
    Tok kind;
    std::string text;
    double num = 0;
};

inline Token next_token(const std::string& s, size_t& i) {
    while (i < s.size() && std::isspace((unsigned char)s[i])) i++;
    if (i >= s.size()) return {Tok::End, "", 0};
    auto starts = [&](const char* op) {
        return s.compare(i, std::char_traits<char>::length(op), op) == 0;
    };
    const char c = s[i];
    if (starts("${")) {
        const size_t open = i + 2;
        const size_t close = s.find('}', open);
        if (close == std::string::npos) throw JobError(400, "unterminated ${ in expression");
        i = close + 1;
        return {Tok::Ref, s.substr(open, close - open), 0};
    }
    if (c == '"' || c == '\'') {
        size_t j = i + 1;
        std::string lit;
        while (j < s.size() && s[j] != c) {
            if (s[j] == '\\' && j + 1 < s.size()) { lit.push_back(s[j + 1]); j += 2; }
            else lit.push_back(s[j++]);
        }
        if (j >= s.size()) throw JobError(400, "unterminated string in expression");
        i = j + 1;
        return {Tok::Str, std::move(lit), 0};
    }
    if (std::isdigit((unsigned char)c) || (c == '.' && i + 1 < s.size() && std::isdigit((unsigned char)s[i + 1]))) {
        char* end = nullptr;
        const double v = std::strtod(s.c_str() + i, &end);
        i = end - s.c_str();
        return {Tok::Num, "", v};
    }
    if (std::isalpha((unsigned char)c)) {
        size_t j = i;
        while (j < s.size() && (std::isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
        std::string word = s.substr(i, j - i);
        i = j;
        if (word == "true") return {Tok::True, word, 0};
        if (word == "false") return {Tok::False, word, 0};
        if (word == "null") return {Tok::Null, word, 0};
        throw JobError(400, "unexpected identifier '" + word + "' in expression");
    }
    for (const char* op : {"&&", "||", "==", "!=", "<=", ">="}) {
        if (starts(op)) { i += 2; return {Tok::Op, op, 0}; }
    }
    if (std::string("!<>+-*/()").find(c) != std::string::npos) {
        i++;
        return {Tok::Op, std::string(1, c), 0};
    }
    if ((unsigned char)c >= 0x80)
        throw JobError(400, "unexpected character outside ASCII in expression");
    throw JobError(400, std::string("unexpected character '") + c + "' in expression");
}

class Parser {
public:
    Parser(const std::string& expr, const json& ctx, SizeBudget& budget)
        : expr_(expr), ctx_(ctx), budget_(budget), token_(next_token(expr_, pos_)) {}

    json parse() {
        json v = parse_or();
        if (peek().kind != Tok::End) throw JobError(400, "trailing tokens in expression");
        return v;
    }

    void set_syntax_only() { syntax_only_ = true; }

private:
    class Level {
    public:
        explicit Level(int& depth) : depth_(depth) {
            if (depth_ >= kMaxExpressionNesting)
                throw JobError(400, "expression must not nest deeper than "
                                        + std::to_string(kMaxExpressionNesting) + " levels");
            ++depth_;
        }
        ~Level() { --depth_; }
        Level(const Level&) = delete;
        Level& operator=(const Level&) = delete;

    private:
        int& depth_;
    };

    const Token& peek() const { return token_; }
    Token advance() { return std::exchange(token_, next_token(expr_, pos_)); }
    bool accept_op(const char* op) {
        if (peek().kind == Tok::Op && peek().text == op) { advance(); return true; }
        return false;
    }

    double num(const json& v, const char* ctx) const {
        if (!v.is_number()) {
            if (syntax_only_) return 0.0;
            throw JobError(400, std::string("expected a number for ") + ctx);
        }
        return v.get<double>();
    }

    json parse_or() {
        json l = parse_and();
        while (accept_op("||")) { json r = parse_and(); l = truthy(l) || truthy(r); }
        return l;
    }
    json parse_and() {
        json l = parse_not();
        while (accept_op("&&")) { json r = parse_not(); l = truthy(l) && truthy(r); }
        return l;
    }
    json parse_not() {
        if (accept_op("!")) {
            Level level(depth_);
            return !truthy(parse_not());
        }
        return parse_cmp();
    }
    json parse_cmp() {
        json l = parse_add();
        for (const char* op : {"==", "!=", "<=", ">=", "<", ">"}) {
            if (peek().kind == Tok::Op && peek().text == op) {
                advance();
                json r = parse_add();
                return compare(op, l, r);
            }
        }
        return l;
    }
    json parse_add() {
        json l = parse_mul();
        while (peek().kind == Tok::Op && (peek().text == "+" || peek().text == "-")) {
            std::string op = advance().text;
            json r = parse_mul();
            l = op == "+" ? num(l, "+") + num(r, "+") : num(l, "-") - num(r, "-");
        }
        return l;
    }
    json parse_mul() {
        json l = parse_unary();
        while (peek().kind == Tok::Op && (peek().text == "*" || peek().text == "/")) {
            std::string op = advance().text;
            json r = parse_unary();
            if (op == "*") l = num(l, "*") * num(r, "*");
            else {
                double d = num(r, "/");
                if (d == 0.0) {
                    if (syntax_only_) { l = 0.0; continue; }
                    throw JobError(400, "division by zero in expression");
                }
                l = num(l, "/") / d;
            }
        }
        return l;
    }
    json parse_unary() {
        if (accept_op("-")) {
            Level level(depth_);
            return -num(parse_unary(), "unary -");
        }
        return parse_primary();
    }
    json parse_primary() {
        switch (peek().kind) {
            case Tok::Num: return advance().num;
            case Tok::Str: return advance().text;
            case Tok::True: advance(); return true;
            case Tok::False: advance(); return false;
            case Tok::Null: advance(); return json(nullptr);
            case Tok::Ref: {
                const std::string path = advance().text;
                if (syntax_only_) return json(nullptr);
                return resolve_ref(path, ctx_, budget_);
            }
            case Tok::Op:
                if (accept_op("(")) {
                    Level level(depth_);
                    json v = parse_or();
                    if (!accept_op(")")) throw JobError(400, "missing ) in expression");
                    return v;
                }
                break;
            default: break;
        }
        throw JobError(400, "unexpected token in expression");
    }

    json compare(const std::string& op, const json& l, const json& r) const {
        if (op == "==") return l == r;
        if (op == "!=") return l != r;
        if (l.is_number() && r.is_number()) {
            double a = l.get<double>(), b = r.get<double>();
            if (op == "<") return a < b;
            if (op == "<=") return a <= b;
            if (op == ">") return a > b;
            return a >= b;
        }
        if (l.is_string() && r.is_string()) {
            const auto& a = l.get_ref<const std::string&>();
            const auto& b = r.get_ref<const std::string&>();
            if (op == "<") return a < b;
            if (op == "<=") return a <= b;
            if (op == ">") return a > b;
            return a >= b;
        }
        if (syntax_only_) return false;
        throw JobError(400, "cannot order-compare these operand types");
    }

    const std::string& expr_;
    const json& ctx_;
    SizeBudget& budget_;
    size_t pos_ = 0;
    Token token_;
    int depth_ = 0;
    bool syntax_only_ = false;
};

inline void check_nesting(const json& value, int levels) {
    if (nests_deeper(value, levels))
        throw JobError(400, "params must not nest deeper than "
                                + std::to_string(utils::JsonUtils::kMaxNesting)
                                + " levels, including the values of their references");
}

}

inline json resolve_refs(const json& value, const json& ctx, SizeBudget& budget,
                         int levels = utils::JsonUtils::kMaxNesting) {
    if (levels == 0) expr_detail::check_nesting(value, levels);
    if (value.is_object()) {
        json out = json::object();
        for (auto it = value.begin(); it != value.end(); ++it)
            out[it.key()] = resolve_refs(it.value(), ctx, budget, levels - 1);
        return out;
    }
    if (value.is_array()) {
        json out = json::array();
        for (const auto& e : value) out.push_back(resolve_refs(e, ctx, budget, levels - 1));
        return out;
    }
    if (!value.is_string()) return value;

    const std::string& s = value.get_ref<const std::string&>();
    const size_t open = s.find("${");
    if (open == std::string::npos) return value;
    const size_t close = s.find('}', open + 2);
    if (close == std::string::npos) return value;

    if (open == 0 && close == s.size() - 1 && s.find("${", 2) == std::string::npos) {
        const json& referenced = expr_detail::resolve_ref(s.substr(2, close - 2), ctx, budget);
        expr_detail::check_nesting(referenced, levels);
        return referenced;
    }

    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        size_t o = s.find("${", i);
        if (o == std::string::npos) { out += s.substr(i); break; }
        out += s.substr(i, o - i);
        size_t c = s.find('}', o + 2);
        if (c == std::string::npos) { out += s.substr(o); break; }
        out += expr_detail::stringify(
            expr_detail::resolve_ref(s.substr(o + 2, c - (o + 2)), ctx, budget, true));
        i = c + 1;
    }
    return out;
}

inline json resolve_refs(const json& value, const json& ctx) {
    SizeBudget budget(kMaxReferencedBytes);
    return resolve_refs(value, ctx, budget);
}

inline bool eval_condition(const std::string& expr, const json& ctx, SizeBudget& budget) {
    if (expr.empty()) return true;
    return expr_detail::truthy(
        expr_detail::Parser(expr, ctx, budget).parse());
}

inline bool eval_condition(const std::string& expr, const json& ctx) {
    SizeBudget budget(kMaxReferencedBytes);
    return eval_condition(expr, ctx, budget);
}

inline std::string check_expression_syntax(const std::string& expr) {
    if (expr.empty()) return "";
    static const json placeholder = json(nullptr);
    try {
        SizeBudget budget(kMaxReferencedBytes);
        expr_detail::Parser parser(expr, placeholder, budget);
        parser.set_syntax_only();
        parser.parse();
    } catch (const JobError& e) {
        return e.what();
    }
    return "";
}

}
}
