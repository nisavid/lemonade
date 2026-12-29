#include "lemon/jobs/job_expr.h"

#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>
#include <string>
#include <vector>

using namespace lemon::jobs;

static size_t g_max_allocation = std::numeric_limits<size_t>::max();

void* operator new(size_t bytes) {
    void* memory = bytes <= g_max_allocation ? std::malloc(bytes ? bytes : 1) : nullptr;
    if (!memory) throw std::bad_alloc();
    return memory;
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, size_t) noexcept { std::free(memory); }

static int g_failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

static bool threw(const std::string& expr, const json& ctx) {
    try {
        eval_condition(expr, ctx);
        return false;
    } catch (const JobError&) {
        return true;
    }
}

static void test_reference_resolution() {
    json ctx = {{"model", "Agents-A1"},
                {"run_v", {{"tps", 73.3}, {"ttft", 120.0}}},
                {"list", {10, 20, 30}},
                {"cfg", {{"nested", {{"deep", 5}}}}}};

    json m = resolve_refs("${model}", ctx);
    check("ref: whole-string keeps string", m.is_string() && m == "Agents-A1");
    json tps = resolve_refs("${run_v.tps}", ctx);
    check("ref: whole-string keeps number", tps.is_number() && tps.get<double>() == 73.3);
    json idx = resolve_refs("${list.1}", ctx);
    check("ref: array index", idx.is_number() && idx.get<int>() == 20);
    json deep = resolve_refs("${cfg.nested.deep}", ctx);
    check("ref: deep path", deep.get<int>() == 5);

    json interp = resolve_refs("model=${model} tps=${run_v.tps}", ctx);
    check("ref: embedded interpolates",
          interp.is_string() && interp.get<std::string>().find("model=Agents-A1") == 0
              && interp.get<std::string>().find("tps=73.3") != std::string::npos);

    json params = {{"a", "${model}"}, {"b", {{"c", "${run_v.tps}"}}}, {"d", {1, "${list.0}"}}};
    json out = resolve_refs(params, ctx);
    check("ref: recurses objects/arrays",
          out["a"] == "Agents-A1" && out["b"]["c"].get<double>() == 73.3
              && out["d"][1].get<int>() == 10);

    check("ref: missing path throws", threw("${nope.missing}", ctx));
    bool caught = false;
    try { resolve_refs("${also.missing}", ctx); } catch (const JobError&) { caught = true; }
    check("ref: resolve_refs throws on missing", caught);
}

static void test_arithmetic_and_precedence() {
    json c = json::object();
    check("expr: add", eval_condition("2 + 3 == 5", c));
    check("expr: mul before add", eval_condition("2 + 3 * 4 == 14", c));
    check("expr: parens", eval_condition("(2 + 3) * 4 == 20", c));
    check("expr: division", eval_condition("10 / 4 == 2.5", c));
    check("expr: unary minus", eval_condition("-3 + 5 == 2", c));
    check("expr: div by zero throws", threw("1 / 0", c));
    check("expr: ratio gate", eval_condition("898.8 / 813.4 > 1.05", c));
}

static void test_comparison_and_boolean() {
    json c = {{"a", 73.3}, {"b", 55.8}, {"backend", "vulkan"}, {"ok", true}, {"empty", ""}};
    check("cmp: numeric >", eval_condition("${a} > ${b}", c));
    check("cmp: numeric >= equal", eval_condition("5 >= 5", c));
    check("cmp: string ==", eval_condition("${backend} == 'vulkan'", c));
    check("cmp: string !=", eval_condition("${backend} != 'rocm'", c));
    check("cmp: string lexicographic", eval_condition("'abc' < 'abd'", c));
    check("bool: and", eval_condition("${a} > ${b} && ${ok}", c));
    check("bool: or short of false", eval_condition("${a} < ${b} || ${backend} == 'vulkan'", c));
    check("bool: not", eval_condition("!(${a} < ${b})", c));
    check("bool: precedence and over or", eval_condition("true || false && false", c));
    check("cmp: order-compare mismatched types throws", threw("${backend} < 5", c));
}

static void test_truthiness_and_edges() {
    json c = {{"zero", 0}, {"nonzero", 3}, {"emptystr", ""}, {"str", "x"},
              {"t", true}, {"f", false}, {"nul", nullptr}, {"arr", json::array()},
              {"arr2", {1}}};
    check("truthy: number 0 false", !eval_condition("${zero}", c));
    check("truthy: number nonzero true", eval_condition("${nonzero}", c));
    check("truthy: empty string false", !eval_condition("${emptystr}", c));
    check("truthy: string true", eval_condition("${str}", c));
    check("truthy: null false", !eval_condition("${nul}", c));
    check("truthy: empty array false", !eval_condition("${arr}", c));
    check("truthy: nonempty array true", eval_condition("${arr2}", c));
    check("edge: empty expression is true", eval_condition("", c));
    check("edge: trailing tokens throw", threw("1 2", c));
    check("edge: unexpected char throws", threw("1 @ 2", c));
    check("edge: unterminated ref throws", threw("${a", c));
}

static void test_syntax_check() {
    check("syntax: valid passes", check_expression_syntax("${a} > 1 && ${b} == 'x'").empty());
    check("syntax: unresolved ref deferred", check_expression_syntax("${x.y.z} + 1").empty());
    check("syntax: type mismatch deferred", check_expression_syntax("${backend} < 5").empty());
    check("syntax: incomplete rejected", !check_expression_syntax("1 +").empty());
    check("syntax: unmatched paren rejected", !check_expression_syntax("(true").empty());
    check("syntax: chained comparison rejected", !check_expression_syntax("1 < 2 < 3").empty());
    check("syntax: trailing tokens rejected", !check_expression_syntax("1 2").empty());
    check("syntax: bad char rejected", !check_expression_syntax("1 @ 2").empty());
    check("syntax: empty ok", check_expression_syntax("").empty());
}

static void test_character_outside_ascii() {
    check("syntax: a character outside ASCII is named",
          check_expression_syntax("1 \xC3\x97 2") == "unexpected character outside ASCII in expression");
    check("syntax: a string may hold any character",
          eval_condition("'\xC3\x97' == '\xC3\x97'", json::object()));
}

static std::string repeat(const std::string& text, int times) {
    std::string out;
    for (int i = 0; i < times; ++i) out += text;
    return out;
}

static void test_expression_nesting() {
    const std::string limit = "expression must not nest deeper than 64 levels";
    const json c = json::object();
    const auto check_limit = [&](const std::string& path, const std::string& open,
                                 const std::string& operand, const std::string& close) {
        const auto nested = [&](int levels) {
            return repeat(open, levels) + operand + repeat(close, levels);
        };
        check(("nesting: " + path + ", 64 levels pass").c_str(),
              check_expression_syntax(nested(64)).empty() && eval_condition(nested(64), c));
        check(("nesting: " + path + ", 65 levels rejected").c_str(),
              check_expression_syntax(nested(65)) == limit);
        check(("nesting: " + path + ", 65 levels throw").c_str(), threw(nested(65), c));
    };
    check_limit("(", "(", "true", ")");
    check_limit("!", "!", "true", "");
    check_limit("unary -", "-", "1", "");

    const std::string mixed = repeat("!(-(", 16) + "1" + repeat("))", 16);
    check("nesting: mixed, 64 levels pass", check_expression_syntax(mixed).empty());
    check("nesting: mixed, 65 levels rejected", check_expression_syntax("(" + mixed + ")") == limit);
    check("nesting: levels end with their operand",
          eval_condition("true" + repeat(" && !(-1 > 0)", 100), c));
}

static void test_long_expression() {
    const std::string sum = repeat("1+", 10'000'000) + "1";
    const std::string open(20'000'000, '(');
    g_max_allocation = 1024 * 1024;
    const bool valid = check_expression_syntax(sum).empty();
    const std::string error = check_expression_syntax(open);
    g_max_allocation = std::numeric_limits<size_t>::max();
    check("syntax: a condition of 20 MB passes", valid);
    check("syntax: a condition of 20 MB that nests too deep is rejected",
          error == "expression must not nest deeper than 64 levels");
}

static json arrays(int levels, const json& innermost = json::array()) {
    json out = innermost;
    for (int i = 1; i < levels; ++i) out = json::array({out});
    return out;
}

static void test_params_nesting() {
    const auto rejected = [](const json& params, const json& ctx) {
        try {
            resolve_refs(params, ctx);
            return false;
        } catch (const JobError& e) {
            return std::string(e.what()).find("deeper than 256 levels") != std::string::npos;
        }
    };
    const json params = {{"a", {{"b", "${value}"}}}};
    check("nesting: params with 256 levels pass",
          resolve_refs(params, {{"value", arrays(254)}})["a"]["b"] == arrays(254));
    check("nesting: params with 257 levels rejected", rejected(params, {{"value", arrays(255)}}));
    check("nesting: 256 levels without a reference pass",
          resolve_refs(arrays(256), json::object()) == arrays(256));
    check("nesting: a scalar at the last level passes",
          resolve_refs(arrays(256, {"${value}"}), {{"value", 1}}) == arrays(256, {1}));
    check("nesting: 257 levels without a reference rejected",
          rejected(arrays(257), json::object()));
    check("nesting: a reference inside text passes",
          resolve_refs("x ${value}", {{"value", arrays(256)}}).is_string());
    check("nesting: a value with 257 levels inside text rejected",
          rejected("x ${value}", {{"value", arrays(257)}}));
    const auto condition_rejected = [](int levels) {
        try {
            return !eval_condition("${value} != 1", {{"value", arrays(levels)}});
        } catch (const JobError& e) {
            return std::string(e.what()) == "a referenced value must not nest deeper than 256 levels";
        }
    };
    check("nesting: a value with 256 levels in a condition passes", !condition_rejected(256));
    check("nesting: a value with 257 levels in a condition rejected", condition_rejected(257));
}

static void test_size_budget() {
    const auto takes = [](const json& value, size_t bytes, bool escaped = false) {
        return SizeBudget(bytes).take(value, escaped) && !SizeBudget(bytes - 1).take(value, escaped);
    };
    check("size: a string counts its text and 64 bytes", takes("abc", 67));
    check("size: a number counts 64 bytes", takes(1, 64));
    check("size: every element counts", takes({1, "abc", json::array()}, 64 + 64 + 67 + 64));
    check("size: nested values count",
          takes(json::array({json::array({"abc"}), 1}), 64 + 64 + 67 + 64));
    check("size: every key counts", takes({{"key", 1}}, 64 + 67 + 64));
    check("size: escapes count in JSON text", takes({{"\"", "\n\\\x01"}}, 64 + 66 + 74, true));
}

static void test_reference_size() {
    const json ctx = {{"value", std::string(1024 * 1024 - SizeBudget::kValueBytes, 'x')},
                      {"list", {1, 2}},
                      {"number", -1e308},
                      {"lines", json::array({std::string(1024 * 1024, '\n')})}};
    const auto rejected = [](const auto& run) {
        try {
            run();
            return false;
        } catch (const JobError& e) {
            return std::string(e.what()) == "the references of a step must not put in more than 64 MiB";
        }
    };
    const auto check_limit = [&](const std::string& path, const auto& run) {
        check(("size: " + path + ", 64 MiB pass").c_str(), run(64));
        check(("size: " + path + ", more rejected").c_str(), rejected([&] { run(65); }));
    };
    check_limit("whole values", [&](int count) {
        return resolve_refs(json(std::vector<std::string>(count, "${value}")), ctx).back() == ctx["value"];
    });
    check_limit("inside text", [&](int count) {
        return resolve_refs(repeat("${value}", count) + ".", ctx).is_string();
    });
    check_limit("in a condition", [&](int count) {
        return eval_condition(repeat("${value} == 'x' || ", count) + "true", ctx);
    });
    check_limit("params and conditions together", [&](int count) {
        SizeBudget budget(kMaxReferencedBytes);
        eval_condition(repeat("${value} == 'x' || ", 32) + "true", ctx, budget);
        return resolve_refs(repeat("${value}", count - 32) + ".", ctx, budget).is_string();
    });
    check("size: numbers inside text count their text", rejected([&] {
        resolve_refs(repeat("${number}", 200'000) + ".", ctx);
    }));
    check("size: escapes inside text count", rejected([&] {
        resolve_refs(repeat("${lines}", 32) + ".", ctx);
    }));
    check("size: text with quotes and newlines passes",
          resolve_refs("x ${v}", {{"v", {"\"a\"\n"}}}) == "x [\"\\\"a\\\"\\n\"]");
    check("size: arrays inside text count", [&] {
        SizeBudget budget(3 * SizeBudget::kValueBytes);
        resolve_refs("x ${list}", ctx, budget);
        return !budget.take(nullptr);
    }());
}

int main() {
    test_reference_resolution();
    test_arithmetic_and_precedence();
    test_comparison_and_boolean();
    test_truthiness_and_edges();
    test_syntax_check();
    test_character_outside_ascii();
    test_expression_nesting();
    test_long_expression();
    test_params_nesting();
    test_size_budget();
    test_reference_size();
    if (g_failures) {
        std::printf("%d FAILURE(S)\n", g_failures);
        return 1;
    }
    std::printf("ALL PASS (0 failures)\n");
    return 0;
}
