/// Ported from VictoriaMetrics `app/vmselect/promql/exec.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes (#11330).

#include <Storages/TimeSeries/MetricsQL/Exec.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Sort.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/AST.h>
#include <Parsers/MetricsQL/FunctionNames.h>
#include <Parsers/MetricsQL/Optimizer.h>
#include <Parsers/MetricsQL/Parser.h>
#include <Parsers/MetricsQL/Utils.h>
#include <Storages/TimeSeries/MetricsQL/Decimal.h>

#include <unordered_set>


namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int TOO_MANY_ROWS;
}

namespace MetricsQL
{

namespace
{

template <typename T>
T * as(const ExprPtr & e)
{
    return e->as<T>();
}

bool isNumberExpr(const ExprPtr & e)
{
    return as<NumberExpr>(e) != nullptr;
}

bool isScalarExpr(const ExprPtr & e)
{
    if (isNumberExpr(e))
        return true;
    if (const auto * fe = as<FuncExpr>(e))
    {
        /// time() returns scalar in PromQL - see https://prometheus.io/docs/prometheus/latest/querying/functions/#time
        return GoCompat::toLower(fe->name) == "time";
    }
    return false;
}

String getReverseCmpOp(const String & op)
{
    if (op == ">")
        return "<";
    if (op == "<")
        return ">";
    if (op == ">=")
        return "<=";
    if (op == "<=")
        return ">=";
    /// There is no need in changing `==` and `!=`.
    return op;
}

ExprPtr adjustCmpOps(const ExprPtr & e)
{
    visitAll(*e, [](Expr & expr)
    {
        auto * be = expr.as<BinaryOpExpr>();
        if (!be)
            return;
        if (!isBinaryOpCmp(be->op))
            return;
        if (isNumberExpr(be->right) || !isScalarExpr(be->left))
            return;
        /// Convert 'num cmpOp query' expression to `query reverseCmpOp num` expression like Prometheus does.
        /// For instance, `0.5 < foo` must be converted to `foo > 0.5` in order to return valid values for `foo`
        /// that are bigger than 0.5.
        std::swap(be->left, be->right);
        be->op = getReverseCmpOp(be->op);
    });
    return e;
}

String escapeDots(const String & s)
{
    if (s.find('.') == String::npos)
        return s;
    String result;
    result.reserve(s.size() + 4);
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] == '.' && (i == 0 || s[i - 1] != '\\') && (i + 1 == s.size() || (s[i + 1] != '*' && s[i + 1] != '+' && s[i + 1] != '{')))
        {
            /// Escape a dot if the following conditions are met:
            /// - if it isn't escaped already, i.e. if there is no `\` char before the dot.
            /// - if there is no regexp modifiers such as '+', '*' or '{' after the dot.
            result += "\\.";
        }
        else
        {
            result += s[i];
        }
    }
    return result;
}

ExprPtr escapeDotsInRegexpLabelFilters(const ExprPtr & e)
{
    visitAll(*e, [](Expr & expr)
    {
        auto * me = expr.as<MetricExpr>();
        if (!me)
            return;
        for (auto & lfs : me->label_filterss)
        {
            for (auto & f : lfs)
            {
                if (f.is_regexp)
                    f.value = escapeDots(f.value);
            }
        }
    });
    return e;
}

std::vector<Result> timeseriesToResult(TimeseriesList tss, bool may_sort)
{
    tss = removeEmptySeries(std::move(tss));
    if (may_sort)
        sortSeriesByMetricName(tss);

    std::vector<Result> result(tss.size());
    std::unordered_set<String> m;
    for (size_t i = 0; i < tss.size(); ++i)
    {
        auto & ts = *tss[i];
        /// Sorts the tags of the series by key, as `marshalMetricNameSorted` does in Go.
        if (!m.insert(marshalMetricNameSorted(ts.metric_name)).second)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "duplicate output timeseries: {}", stringMetricName(ts.metric_name));
        auto & rs = result[i];
        rs.metric_name = std::move(ts.metric_name);
        rs.values = std::move(ts.values);
        rs.timestamps = ts.getTimestamps();
    }
    return result;
}

}


ExprPtr parseQuery(std::string_view query, const EvalSettings & settings)
{
    ExprPtr e = parse(query, settings.exp_with_fma);
    e = optimize(e, settings.exp_with_fma);
    e = adjustCmpOps(e);
    if (settings.treat_dots_as_is_in_regexps)
        e = escapeDotsInRegexpLabelFilters(e);
    return e;
}

bool maySortResults(const Expr & e)
{
    if (const auto * fe = dynamic_cast<const FuncExpr *>(&e))
    {
        String name = GoCompat::toLower(fe->name);
        if (name == "sort" || name == "sort_desc" || name == "limit_offset" || name == "sort_by_label" || name == "sort_by_label_desc"
            || name == "sort_by_label_numeric" || name == "sort_by_label_numeric_desc")
        {
            /// Results already sorted.
            return false;
        }
    }
    else if (const auto * ae = dynamic_cast<const AggrFuncExpr *>(&e))
    {
        String name = GoCompat::toLower(ae->name);
        if (name == "topk" || name == "bottomk" || name == "outliersk" || name == "topk_max" || name == "topk_min" || name == "topk_avg"
            || name == "topk_median" || name == "topk_last" || name == "bottomk_max" || name == "bottomk_min" || name == "bottomk_avg"
            || name == "bottomk_median" || name == "bottomk_last")
        {
            /// Results already sorted.
            return false;
        }
    }
    else if (const auto * be = dynamic_cast<const BinaryOpExpr *>(&e))
    {
        /// Do not sort results for `a or b` in the same way as Prometheus does.
        /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/4763
        if (GoCompat::equalFold(be->op, "or"))
            return false;
    }
    return true;
}

std::vector<Result> exec(const EvalConfigPtr & ec, std::string_view query, bool is_first_point_only)
{
    ec->validate();
    const auto & settings = *ec->settings;

    ExprPtr e = parseQuery(query, settings);

    if (settings.disable_implicit_conversion && isLikelyInvalid(*e))
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "query requires implicit conversion and is rejected according to -search.disableImplicitConversion command-line flag. "
            "See https://docs.victoriametrics.com/victoriametrics/metricsql/#implicit-query-conversions for details");

    auto rv = evalExpr(*ec, e);
    if (is_first_point_only)
    {
        /// Remove all the points except the first one from every time series.
        for (auto & ts : rv)
        {
            ts->values.resize(std::min<size_t>(ts->values.size(), 1));
            auto first = std::make_shared<Timestamps>(ts->timestamps->begin(), ts->timestamps->begin() + std::min<size_t>(ts->timestamps->size(), 1));
            ts->timestamps = std::move(first);
        }
    }
    auto result = timeseriesToResult(std::move(rv), maySortResults(*e));
    if (settings.max_response_series > 0 && static_cast<Int64>(result.size()) > settings.max_response_series)
        throw Exception(
            ErrorCodes::TOO_MANY_ROWS,
            "the response contains more than -search.maxResponseSeries={} time series: {} series; either increase "
            "-search.maxResponseSeries or change the query in order to return smaller number of series",
            settings.max_response_series,
            result.size());
    if (int n = ec->round_digits; n < 100)
    {
        for (auto & r : result)
        {
            for (auto & v : r.values)
                v = Decimal::roundToDecimalDigits(v, n);
        }
    }
    return result;
}

TimeseriesList removeEmptySeries(TimeseriesList tss)
{
    std::erase_if(tss, [](const TimeseriesPtr & ts)
    {
        for (Float64 v : ts->values)
        {
            if (!std::isnan(v))
                return false;
        }
        /// Skip timeseries with all NaNs.
        return true;
    });
    return tss;
}

void sortSeriesByMetricName(TimeseriesList & tss)
{
    GoCompat::sortSlice(
        tss.begin(), tss.end(), [](const TimeseriesPtr & a, const TimeseriesPtr & b) { return metricNameLess(a->metric_name, b->metric_name); });
}

}

}
