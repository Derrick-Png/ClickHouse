/// Ported from VictoriaMetrics `metricsql` v0.87.6 `utils.go` and `regexp_cache.go` (Apache-2.0),
/// github.com/VictoriaMetrics/metricsql.

#include <Parsers/MetricsQL/Utils.h>

#include <Common/Exception.h>
#include <Common/checkStackSize.h>
#include <Parsers/MetricsQL/FunctionNames.h>
#include <Parsers/MetricsQL/Parser.h>

#include <Common/re2.h>


namespace DB
{

namespace ErrorCodes
{
    extern const int CANNOT_COMPILE_REGEXP;
}

namespace MetricsQL
{

namespace
{

/// RE2 accepts `\C` (any byte), which Go's `regexp` rejects. Returns whether `re` has it outside `\Q...\E`.
bool hasAnyByteEscape(std::string_view re)
{
    for (size_t i = 0; i + 1 < re.size(); ++i)
    {
        if (re[i] != '\\')
            continue;
        if (re[i + 1] == 'C')
            return true;
        if (re[i + 1] == 'Q')
        {
            size_t end = re.find("\\E", i + 2);
            if (end == std::string_view::npos)
                return false;
            i = end;
        }
        ++i;
    }
    return false;
}

std::shared_ptr<const re2::RE2> compileAnchored(std::string_view re)
{
    String re_anchored = "^(?:";
    re_anchored += re;
    re_anchored += ")$";
    re2::RE2::Options options;
    options.set_log_errors(false);
    return std::make_shared<const re2::RE2>(re_anchored, options);
}

}


void visitAll(Expr & e, const std::function<void(Expr &)> & f)
{
    checkStackSize();
    switch (e.getType())
    {
        case ExprType::BinaryOp:
        {
            auto & t = static_cast<BinaryOpExpr &>(e);
            visitAll(*t.left, f);
            visitAll(*t.right, f);
            visitAll(t.group_modifier, f);
            visitAll(t.join_modifier, f);
            if (t.join_modifier_prefix)
                visitAll(*t.join_modifier_prefix, f);
            break;
        }
        case ExprType::Func:
        {
            auto & t = static_cast<FuncExpr &>(e);
            for (const auto & arg : t.args)
                visitAll(*arg, f);
            break;
        }
        case ExprType::AggrFunc:
        {
            auto & t = static_cast<AggrFuncExpr &>(e);
            for (const auto & arg : t.args)
                visitAll(*arg, f);
            visitAll(t.modifier, f);
            break;
        }
        case ExprType::Rollup:
        {
            auto & t = static_cast<RollupExpr &>(e);
            visitAll(*t.expr, f);
            if (t.window)
                visitAll(*t.window, f);
            if (t.step)
                visitAll(*t.step, f);
            if (t.offset)
                visitAll(*t.offset, f);
            if (t.at)
                visitAll(*t.at, f);
            break;
        }
        default:
            break;
    }
    f(e);
}

bool isLikelyInvalid(Expr & e)
{
    bool has_implicit_conversion = false;
    visitAll(e, [&](Expr & expr)
    {
        if (has_implicit_conversion)
            return;
        if (const auto * re = expr.as<RollupExpr>())
        {
            /// Prometheus allows the lookbehind window only for series selectors, such as `foo[5m]`.
            /// It requires the explicit `q[d:]` or `q[d:step]` form for everything else,
            /// while MetricsQL accepts `q[d]` there and turns it into a subquery.
            /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/6752
            if (re->window != nullptr && !re->forSubquery() && !re->expr->as<MetricExpr>())
                has_implicit_conversion = true;
            return;
        }
        const auto * fe = expr.as<FuncExpr>();
        if (!fe)
            return;
        if (fe->name == "timestamp")
        {
            /// In Prometheus, timestamp is a transform function on instant vectors, but VictoriaMetrics defines it as
            /// a rollup function. To remain consistent with Prometheus, timestamp(sum(foo)) isn't treated as an implicit
            /// conversion. See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/9527#issuecomment-3191439447
            return;
        }

        int idx = getRollupArgIdx(*fe);
        if (idx < 0 || static_cast<size_t>(idx) >= fe->args.size())
            return;
        const auto & arg = fe->args[idx];
        const auto * re = arg->as<RollupExpr>();
        if (!re)
        {
            if (!arg->as<MetricExpr>())
                has_implicit_conversion = true;
            return;
        }
        if (re->expr->as<MetricExpr>())
            return;
        if (re->window == nullptr)
            has_implicit_conversion = true;
    });
    return has_implicit_conversion;
}

String expandWithExprs(std::string_view q, bool use_fma)
{
    return parse(q, use_fma)->toString();
}

std::shared_ptr<const re2::RE2> compileRegexpAnchored(std::string_view re)
{
    if (hasAnyByteEscape(re))
        throw Exception(ErrorCodes::CANNOT_COMPILE_REGEXP, "error parsing regexp: invalid escape sequence: `\\C`");
    auto res = compileAnchored(re);
    if (!res->ok())
        throw Exception(ErrorCodes::CANNOT_COMPILE_REGEXP, "error parsing regexp: {}", res->error());
    return res;
}

String checkRegexpAnchored(std::string_view re)
{
    if (hasAnyByteEscape(re))
        return "error parsing regexp: invalid escape sequence: `\\C`";
    auto res = compileAnchored(re);
    if (res->ok())
        return "";
    return "error parsing regexp: " + res->error();
}

}

}
