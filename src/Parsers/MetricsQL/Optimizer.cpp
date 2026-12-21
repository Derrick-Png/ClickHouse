/// Ported from VictoriaMetrics `metricsql` v0.87.6 `optimizer.go` (Apache-2.0), github.com/VictoriaMetrics/metricsql.

#include <Parsers/MetricsQL/Optimizer.h>

#include <Common/Exception.h>
#include <Common/checkStackSize.h>
#include <Parsers/MetricsQL/GoCompat/Sort.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/FunctionNames.h>
#include <Parsers/MetricsQL/Parser.h>

#include <unordered_set>


namespace DB
{

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
}

namespace MetricsQL
{

using GoCompat::toLower;

namespace
{

using Exprs = std::vector<ExprPtr>;
using LabelFilterKeys = std::unordered_set<String>;

bool canOptimize(const Expr * e)
{
    checkStackSize();
    if (e == nullptr)
        return false;
    switch (e->getType())
    {
        case ExprType::Rollup:
        {
            const auto & t = static_cast<const RollupExpr &>(*e);
            return canOptimize(t.expr.get()) || canOptimize(t.at.get());
        }
        case ExprType::Func:
            for (const auto & arg : static_cast<const FuncExpr &>(*e).args)
                if (canOptimize(arg.get()))
                    return true;
            return false;
        case ExprType::AggrFunc:
            for (const auto & arg : static_cast<const AggrFuncExpr &>(*e).args)
                if (canOptimize(arg.get()))
                    return true;
            return false;
        case ExprType::BinaryOp:
        {
            const auto & t = static_cast<const BinaryOpExpr &>(*e);
            if (t.fill_left != nullptr && t.fill_right != nullptr)
                return canOptimize(t.left.get()) || canOptimize(t.right.get());
            return true;
        }
        default:
            return false;
    }
}

LabelFilterKeys getLabelFiltersMap(const LabelFilters & lfs)
{
    LabelFilterKeys m;
    for (const auto & lf : lfs)
        m.insert(lf.toString());
    return m;
}

LabelFilters intersectLabelFilters(const LabelFilters & lfs_a, const LabelFilters & lfs_b)
{
    if (lfs_a.empty() || lfs_b.empty())
        return {};
    auto m = getLabelFiltersMap(lfs_a);
    LabelFilters lfs;
    for (const auto & lf : lfs_b)
        if (m.contains(lf.toString()))
            lfs.push_back(lf);
    return lfs;
}

LabelFilters unionLabelFilters(const LabelFilters & lfs_a, const LabelFilters & lfs_b)
{
    if (lfs_a.empty())
        return lfs_b;
    if (lfs_b.empty())
        return lfs_a;
    auto m = getLabelFiltersMap(lfs_a);
    LabelFilters lfs = lfs_a;
    for (const auto & lf : lfs_b)
        if (!m.contains(lf.toString()))
            lfs.push_back(lf);
    return lfs;
}

void sortLabelFilters(LabelFilters & lfs)
{
    /// Make sure the first label filter is __name__ (if any)
    auto begin = lfs.begin();
    if (!lfs.empty() && lfs[0].isMetricNameFilter())
        ++begin;
    GoCompat::sortSlice(begin, lfs.end(), [](const LabelFilter & a, const LabelFilter & b)
    {
        if (a.label != b.label)
            return a.label < b.label;
        return a.value < b.value;
    });
}

LabelFilters filterLabelFiltersOn(const LabelFilters & lfs, const std::vector<String> & args)
{
    if (args.empty())
        return {};
    std::unordered_set<String> m(args.begin(), args.end());
    LabelFilters lfs_new;
    for (const auto & lf : lfs)
        if (m.contains(lf.label))
            lfs_new.push_back(lf);
    return lfs_new;
}

LabelFilters filterLabelFiltersIgnoring(const LabelFilters & lfs, const std::vector<String> & args)
{
    if (args.empty())
        return lfs;
    std::unordered_set<String> m(args.begin(), args.end());
    LabelFilters lfs_new;
    for (const auto & lf : lfs)
        if (!m.contains(lf.label))
            lfs_new.push_back(lf);
    return lfs_new;
}

LabelFilters keepLabelFiltersForLabelNames(const LabelFilters & lfs, std::span<const ExprPtr> label_names)
{
    std::unordered_set<String> m;
    for (const auto & label_name : label_names)
    {
        const auto * se = label_name->as<StringExpr>();
        if (!se)
            return {};
        m.insert(se->s);
    }
    LabelFilters lfs_dst;
    for (const auto & lf : lfs)
        if (m.contains(lf.label))
            lfs_dst.push_back(lf);
    return lfs_dst;
}

LabelFilters dropLabelFiltersForLabelName(const LabelFilters & lfs, const Expr & label_name)
{
    const auto * se = label_name.as<StringExpr>();
    if (!se)
        return {};
    LabelFilters lfs_dst;
    for (const auto & lf : lfs)
        if (lf.label != se->s)
            lfs_dst.push_back(lf);
    return lfs_dst;
}

LabelFilters dropLabelFiltersForLabelNames(LabelFilters lfs, std::span<const ExprPtr> label_names)
{
    for (const auto & label_name : label_names)
        lfs = dropLabelFiltersForLabelName(lfs, *label_name);
    return lfs;
}

LabelFilters trimFiltersByAggrModifier(const LabelFilters & lfs, const AggrFuncExpr & afe)
{
    String op = toLower(afe.modifier.op);
    if (op == "by")
        return filterLabelFiltersOn(lfs, afe.modifier.args);
    if (op == "without")
        return filterLabelFiltersIgnoring(lfs, afe.modifier.args);
    return {};
}

LabelFilters trimFiltersByJoinModifier(const LabelFilters & lfs, const BinaryOpExpr & be)
{
    const auto & args = be.join_modifier.args;
    if (args.empty())
        return lfs;

    std::unordered_set<String> skip_tags;
    if (GoCompat::equalFold(be.group_modifier.op, "on"))
        skip_tags.insert(be.group_modifier.args.begin(), be.group_modifier.args.end());

    String prefix;
    if (be.join_modifier_prefix)
        prefix = be.join_modifier_prefix->s;

    /// group_left(*) / group_right(*) copy all labels except labels from on(...).
    if (args.size() == 1 && args[0] == "*")
    {
        LabelFilters lfs_new;
        for (const auto & lf : lfs)
        {
            if (prefix.empty())
            {
                /// Without prefix, every copied label may overwrite the destination label. Labels from on(...) aren't copied.
                if (!skip_tags.contains(lf.label))
                    continue;
            }
            else if (lf.label.size() > prefix.size() && lf.label.starts_with(prefix))
            {
                /// With prefix, src label "a" may overwrite dst label "<prefix>a", unless "a" belongs to on(...).
                if (!skip_tags.contains(lf.label.substr(prefix.size())))
                    continue;
            }
            lfs_new.push_back(lf);
        }
        return lfs_new;
    }

    std::vector<String> overwritten_labels;
    for (const auto & arg : args)
    {
        if (skip_tags.contains(arg))
            continue;
        /// The destination label isn't guaranteed to preserve its original value after the join. It may be overwritten,
        /// or removed when the source label is absent.
        overwritten_labels.push_back(arg);
        /// With a prefix, the copied source label is exposed under the prefixed name, so that destination label may also
        /// be overwritten.
        if (!prefix.empty())
            overwritten_labels.push_back(prefix + arg);
    }
    return filterLabelFiltersIgnoring(lfs, overwritten_labels);
}

LabelFilters getLabelFiltersWithoutMetricName(const LabelFilters & lfs)
{
    LabelFilters lfs_new;
    for (const auto & lf : lfs)
        if (lf.label != "__name__")
            lfs_new.push_back(lf);
    return lfs_new;
}

LabelFilters getCommonLabelFiltersWithoutMetricName(const std::vector<LabelFilters> & lfss)
{
    if (lfss.empty())
        return {};
    LabelFilters lfs_a = getLabelFiltersWithoutMetricName(lfss[0]);
    for (size_t i = 1; i < lfss.size(); ++i)
    {
        if (lfs_a.empty())
            return {};
        lfs_a = intersectLabelFilters(lfs_a, getLabelFiltersWithoutMetricName(lfss[i]));
    }
    return lfs_a;
}

bool canAcceptMultipleArgsForAggrFunc(std::string_view func_name)
{
    static const std::unordered_set<std::string_view> names = {
        "any", "avg", "count", "distinct", "geomean", "group", "histogram", "mad", "max",
        "median", "min", "mode", "share", "stddev", "stdvar", "sum", "sum2", "zscore"};
    return names.contains(toLower(func_name));
}

int getAggrArgIdxForOptimization(std::string_view func_name_orig, const Exprs & args)
{
    String func_name = toLower(func_name_orig);
    static const std::unordered_set<std::string_view> second_arg = {
        "bottomk", "bottomk_avg", "bottomk_max", "bottomk_median", "bottomk_last", "bottomk_min",
        "limitk", "outliers_mad", "outliersk", "quantile",
        "topk", "topk_avg", "topk_max", "topk_median", "topk_last", "topk_min"};
    if (second_arg.contains(func_name))
        return 1;
    if (func_name == "quantiles")
        return static_cast<int>(args.size()) - 1;
    if (func_name == "count_values" || canAcceptMultipleArgsForAggrFunc(func_name))
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: {} must be already handled", func_name);
    return 0;
}

int getRollupArgIdxForOptimization(std::string_view func_name_orig, const Exprs & args)
{
    /// This must be kept in sync with `getRollupArgIdx`
    String func_name = toLower(func_name_orig);
    if (func_name == "count_values_over_time")
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: count_values_over_time must be already handled");
    if (func_name == "absent_over_time")
        return -1;
    if (func_name == "quantile_over_time" || func_name == "aggr_over_time" || func_name == "hoeffding_bound_lower"
        || func_name == "hoeffding_bound_upper")
        return 1;
    if (func_name == "quantiles_over_time")
        return static_cast<int>(args.size()) - 1;
    return 0;
}

int getTransformArgIdxForOptimization(std::string_view func_name_orig, const Exprs & args)
{
    String func_name = toLower(func_name_orig);
    static const std::unordered_set<std::string_view> handled = {
        "label_copy", "label_del", "label_join", "label_keep", "label_lowercase", "label_map",
        "label_match", "label_mismatch", "label_move", "label_replace", "label_set", "label_transform",
        "label_uppercase", "labels_equal", "range_normalize", "", "union"};
    if (handled.contains(func_name))
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: {} must be already handled", func_name);
    static const std::unordered_set<std::string_view> no_arg = {
        "drop_common_labels", "absent", "scalar", "end", "now", "pi", "ru", "start", "step", "time"};
    if (no_arg.contains(func_name))
        return -1;
    if (func_name == "limit_offset" || func_name == "histogram_fraction")
        return 2;
    static const std::unordered_set<std::string_view> second_arg = {
        "buckets_limit", "histogram_quantile", "histogram_share", "range_quantile",
        "range_trim_outliers", "range_trim_spikes", "range_trim_zscore"};
    if (second_arg.contains(func_name))
        return 1;
    if (func_name == "histogram_quantiles")
        return static_cast<int>(args.size()) - 1;
    return 0;
}

int getFuncArgIdxForOptimization(std::string_view func_name, const Exprs & args)
{
    String name = toLower(func_name);
    if (isRollupFunc(name))
        return getRollupArgIdxForOptimization(name, args);
    if (isTransformFunc(name))
        return getTransformArgIdxForOptimization(name, args);
    if (isAggrFunc(name))
        return getAggrArgIdxForOptimization(name, args);
    return -1;
}

Expr * getFuncArgForOptimization(std::string_view func_name, const Exprs & args)
{
    int idx = getFuncArgIdxForOptimization(func_name, args);
    if (idx < 0 || static_cast<size_t>(idx) >= args.size())
        return nullptr;
    return args[idx].get();
}

LabelFilters intersectLabelFiltersForAllArgs(const Exprs & args)
{
    if (args.empty())
        return {};
    LabelFilters lfs = getCommonLabelFilters(*args[0]);
    for (size_t i = 1; i < args.size(); ++i)
        lfs = intersectLabelFilters(lfs, getCommonLabelFilters(*args[i]));
    return lfs;
}

LabelFilters getCommonLabelFiltersForCountValuesOverTime(const Exprs & args)
{
    if (args.size() != 2)
        return {};
    return dropLabelFiltersForLabelName(getCommonLabelFilters(*args[1]), *args[0]);
}

LabelFilters getCommonLabelFiltersForLabelKeep(const Exprs & args)
{
    if (args.empty())
        return {};
    return keepLabelFiltersForLabelNames(getCommonLabelFilters(*args[0]), std::span(args).subspan(1));
}

LabelFilters getCommonLabelFiltersForLabelDel(const Exprs & args)
{
    if (args.empty())
        return {};
    return dropLabelFiltersForLabelNames(getCommonLabelFilters(*args[0]), std::span(args).subspan(1));
}

LabelFilters getCommonLabelFiltersForLabelCopy(const Exprs & args_all)
{
    if (args_all.empty())
        return {};
    LabelFilters lfs = getCommonLabelFilters(*args_all[0]);
    auto args = std::span(args_all).subspan(1);
    Exprs label_names;
    for (size_t i = 0; i < args.size(); i += 2)
    {
        if (i + 1 >= args.size())
            return {};
        label_names.push_back(args[i + 1]);
    }
    return dropLabelFiltersForLabelNames(lfs, label_names);
}

LabelFilters getCommonLabelFiltersForLabelReplace(const Exprs & args)
{
    if (args.size() < 2)
        return {};
    return dropLabelFiltersForLabelName(getCommonLabelFilters(*args[0]), *args[1]);
}

LabelFilters getCommonLabelFiltersForLabelSet(const Exprs & args_all)
{
    if (args_all.empty())
        return {};
    LabelFilters lfs = getCommonLabelFilters(*args_all[0]);
    auto args = std::span(args_all).subspan(1);
    for (size_t i = 0; i < args.size(); i += 2)
    {
        const auto & label_name = args[i];
        if (i + 1 >= args.size())
            return {};
        const auto & label_value = args[i + 1];

        const auto * se_label_name = label_name->as<StringExpr>();
        if (!se_label_name)
            return {};
        const auto * se_label_value = label_value->as<StringExpr>();
        if (!se_label_value)
            return {};

        if (se_label_name->s == "__name__")
            continue;

        lfs = dropLabelFiltersForLabelName(lfs, *label_name);
        LabelFilter lf;
        lf.label = se_label_name->s;
        lf.value = se_label_value->s;
        lfs.push_back(std::move(lf));
    }
    return lfs;
}

void pushdownBinaryOpFiltersInplace(const LabelFilters & lfs, Expr * e);

void pushdownLabelFiltersForAllArgs(const LabelFilters & lfs, const Exprs & args)
{
    for (const auto & arg : args)
        pushdownBinaryOpFiltersInplace(lfs, arg.get());
}

void pushdownLabelFiltersForCountValuesOverTime(const LabelFilters & lfs, const Exprs & args)
{
    if (args.size() != 2)
        return;
    pushdownBinaryOpFiltersInplace(dropLabelFiltersForLabelName(lfs, *args[0]), args[1].get());
}

void pushdownLabelFiltersForLabelKeep(const LabelFilters & lfs, const Exprs & args)
{
    if (args.empty())
        return;
    pushdownBinaryOpFiltersInplace(keepLabelFiltersForLabelNames(lfs, std::span(args).subspan(1)), args[0].get());
}

void pushdownLabelFiltersForLabelDel(const LabelFilters & lfs, const Exprs & args)
{
    if (args.empty())
        return;
    pushdownBinaryOpFiltersInplace(dropLabelFiltersForLabelNames(lfs, std::span(args).subspan(1)), args[0].get());
}

void pushdownLabelFiltersForLabelCopy(const LabelFilters & lfs, const Exprs & args_all)
{
    if (args_all.empty())
        return;
    Expr * arg = args_all[0].get();
    auto args = std::span(args_all).subspan(1);
    Exprs label_names;
    for (size_t i = 0; i < args.size(); i += 2)
    {
        if (i + 1 >= args.size())
            return;
        label_names.push_back(args[i + 1]);
    }
    pushdownBinaryOpFiltersInplace(dropLabelFiltersForLabelNames(lfs, label_names), arg);
}

void pushdownLabelFiltersForLabelReplace(const LabelFilters & lfs, const Exprs & args)
{
    if (args.size() < 2)
        return;
    pushdownBinaryOpFiltersInplace(dropLabelFiltersForLabelName(lfs, *args[1]), args[0].get());
}

void pushdownLabelFiltersForLabelSet(const LabelFilters & lfs, const Exprs & args_all)
{
    if (args_all.empty())
        return;
    Expr * arg = args_all[0].get();
    auto args = std::span(args_all).subspan(1);
    Exprs label_names;
    for (size_t i = 0; i < args.size(); i += 2)
        label_names.push_back(args[i]);
    pushdownBinaryOpFiltersInplace(dropLabelFiltersForLabelNames(lfs, label_names), arg);
}

void pushdownBinaryOpFiltersInplace(const LabelFilters & lfs, Expr * e)
{
    checkStackSize();
    if (lfs.empty() || e == nullptr)
        return;
    switch (e->getType())
    {
        case ExprType::Metric:
        {
            auto & t = static_cast<MetricExpr &>(*e);
            for (auto & lfs_local : t.label_filterss)
            {
                lfs_local = unionLabelFilters(lfs_local, lfs);
                sortLabelFilters(lfs_local);
            }
            return;
        }
        case ExprType::Rollup:
            pushdownBinaryOpFiltersInplace(lfs, static_cast<RollupExpr &>(*e).expr.get());
            return;
        case ExprType::Func:
        {
            auto & t = static_cast<FuncExpr &>(*e);
            const auto & args = t.args;
            String name = toLower(t.name);
            if (name == "label_set")
                pushdownLabelFiltersForLabelSet(lfs, args);
            else if (name == "label_replace" || name == "label_join" || name == "label_map" || name == "label_match"
                || name == "label_mismatch" || name == "label_transform")
                pushdownLabelFiltersForLabelReplace(lfs, args);
            else if (name == "label_copy" || name == "label_move")
                pushdownLabelFiltersForLabelCopy(lfs, args);
            else if (name == "label_del" || name == "label_uppercase" || name == "label_lowercase" || name == "labels_equal")
                pushdownLabelFiltersForLabelDel(lfs, args);
            else if (name == "label_keep")
                pushdownLabelFiltersForLabelKeep(lfs, args);
            else if (name == "count_values_over_time")
                pushdownLabelFiltersForCountValuesOverTime(lfs, args);
            else if (name == "range_normalize" || name == "union" || name.empty())
                pushdownLabelFiltersForAllArgs(lfs, args);
            else if (Expr * arg = getFuncArgForOptimization(t.name, args))
                pushdownBinaryOpFiltersInplace(lfs, arg);
            return;
        }
        case ExprType::AggrFunc:
        {
            auto & t = static_cast<AggrFuncExpr &>(*e);
            LabelFilters trimmed = trimFiltersByAggrModifier(lfs, t);
            const auto & args = t.args;
            if (toLower(t.name) == "count_values")
            {
                if (args.size() == 2)
                    pushdownBinaryOpFiltersInplace(dropLabelFiltersForLabelName(trimmed, *args[0]), args[1].get());
            }
            else if (canAcceptMultipleArgsForAggrFunc(t.name))
                pushdownLabelFiltersForAllArgs(trimmed, args);
            else if (Expr * arg = getFuncArgForOptimization(t.name, args))
                pushdownBinaryOpFiltersInplace(trimmed, arg);
            return;
        }
        case ExprType::BinaryOp:
        {
            auto & t = static_cast<BinaryOpExpr &>(*e);
            LabelFilters trimmed = trimFiltersByGroupModifier(lfs, t);
            pushdownBinaryOpFiltersInplace(trimmed, t.left.get());
            pushdownBinaryOpFiltersInplace(trimmed, t.right.get());
            return;
        }
        default:
            return;
    }
}

void optimizeInplace(Expr * e);

void optimizeArgsInplace(const Exprs & args)
{
    for (const auto & arg : args)
        optimizeInplace(arg.get());
}

void optimizeInplace(Expr * e)
{
    checkStackSize();
    if (e == nullptr)
        return;
    switch (e->getType())
    {
        case ExprType::Rollup:
        {
            auto & t = static_cast<RollupExpr &>(*e);
            optimizeInplace(t.expr.get());
            optimizeInplace(t.at.get());
            return;
        }
        case ExprType::Func:
            optimizeArgsInplace(static_cast<FuncExpr &>(*e).args);
            return;
        case ExprType::AggrFunc:
            optimizeArgsInplace(static_cast<AggrFuncExpr &>(*e).args);
            return;
        case ExprType::BinaryOp:
        {
            auto & t = static_cast<BinaryOpExpr &>(*e);
            optimizeInplace(t.left.get());
            optimizeInplace(t.right.get());
            if (t.fill_left != nullptr && t.fill_right != nullptr)
            {
                /// for two-sided fill, no cross-side pushdown.
            }
            else if (t.fill_left != nullptr)
            {
                /// for fill_left(), only propagate filters from right to left.
                LabelFilters lfs = trimFiltersByGroupModifier(getCommonLabelFilters(*t.right), t);
                pushdownBinaryOpFiltersInplace(lfs, t.left.get());
            }
            else if (t.fill_right != nullptr)
            {
                /// for fill_right(), only propagate filters from left to right.
                LabelFilters lfs = trimFiltersByGroupModifier(getCommonLabelFilters(*t.left), t);
                pushdownBinaryOpFiltersInplace(lfs, t.right.get());
            }
            else
                pushdownBinaryOpFiltersInplace(getCommonLabelFilters(t), &t);
            return;
        }
        default:
            return;
    }
}

}


LabelFilters getCommonLabelFilters(const Expr & e)
{
    checkStackSize();
    switch (e.getType())
    {
        case ExprType::Metric:
            return getCommonLabelFiltersWithoutMetricName(static_cast<const MetricExpr &>(e).label_filterss);
        case ExprType::Rollup:
            return getCommonLabelFilters(*static_cast<const RollupExpr &>(e).expr);
        case ExprType::Func:
        {
            const auto & t = static_cast<const FuncExpr &>(e);
            const auto & args = t.args;
            String name = toLower(t.name);
            if (name == "label_set")
                return getCommonLabelFiltersForLabelSet(args);
            if (name == "label_replace" || name == "label_join" || name == "label_map" || name == "label_match"
                || name == "label_mismatch" || name == "label_transform")
                return getCommonLabelFiltersForLabelReplace(args);
            if (name == "label_copy" || name == "label_move")
                return getCommonLabelFiltersForLabelCopy(args);
            if (name == "label_del" || name == "label_uppercase" || name == "label_lowercase" || name == "labels_equal")
                return getCommonLabelFiltersForLabelDel(args);
            if (name == "label_keep")
                return getCommonLabelFiltersForLabelKeep(args);
            if (name == "count_values_over_time")
                return getCommonLabelFiltersForCountValuesOverTime(args);
            if (name == "range_normalize" || name == "union" || name.empty())
                return intersectLabelFiltersForAllArgs(args);
            const Expr * arg = getFuncArgForOptimization(t.name, args);
            if (arg == nullptr)
                return {};
            return getCommonLabelFilters(*arg);
        }
        case ExprType::AggrFunc:
        {
            const auto & t = static_cast<const AggrFuncExpr &>(e);
            const auto & args = t.args;
            if (toLower(t.name) == "count_values")
            {
                if (args.size() != 2)
                    return {};
                LabelFilters lfs = dropLabelFiltersForLabelName(getCommonLabelFilters(*args[1]), *args[0]);
                return trimFiltersByAggrModifier(lfs, t);
            }
            if (canAcceptMultipleArgsForAggrFunc(t.name))
                return trimFiltersByAggrModifier(intersectLabelFiltersForAllArgs(args), t);
            const Expr * arg = getFuncArgForOptimization(t.name, args);
            if (arg == nullptr)
                return {};
            return trimFiltersByAggrModifier(getCommonLabelFilters(*arg), t);
        }
        case ExprType::BinaryOp:
        {
            const auto & t = static_cast<const BinaryOpExpr &>(e);
            LabelFilters lfs_left = getCommonLabelFilters(*t.left);
            LabelFilters lfs_right = getCommonLabelFilters(*t.right);
            String op = toLower(t.op);
            if (op == "or")
            {
                /// {fCommon, f1} or {fCommon, f2} -> {fCommon}
                /// {fCommon, f1} or on() {fCommon, f2} -> {}
                /// {fCommon, f1} or on(fCommon) {fCommon, f2} -> {fCommon}
                /// {fCommon, f1} or on(f1) {fCommon, f2} -> {}
                /// {fCommon, f1} or on(f2) {fCommon, f2} -> {}
                /// {fCommon, f1} or on(f3) {fCommon, f2} -> {}
                return trimFiltersByGroupModifier(intersectLabelFilters(lfs_left, lfs_right), t);
            }
            if (op == "unless")
            {
                /// {f1} unless {f2} -> {f1}
                /// {f1} unless on() {f2} -> {}
                /// {f1} unless on(f1) {f2} -> {f1}
                /// {f1} unless on(f2) {f2} -> {}
                /// {f1} unless on(f1, f2) {f2} -> {f1}
                /// {f1} unless on(f3) {f2} -> {}
                return trimFiltersByGroupModifier(lfs_left, t);
            }
            if (op == "ifnot")
            {
                /// remove right from left, so filter in left can be pushed down to right.
                /// {f1} ifnot `any` -> {f1}
                /// see https://github.com/VictoriaMetrics/VictoriaMetrics/issues/8435
                return trimFiltersByGroupModifier(lfs_left, t);
            }
            String join_op = toLower(t.join_modifier.op);
            if (join_op == "group_left")
            {
                /// {f1} * group_left() {f2} -> {f1, f2}
                /// {f1} * on() group_left() {f2} -> {f1}
                /// {f1} * on(f1) group_left() {f2} -> {f1}
                /// {f1} * on(f2) group_left() {f2} -> {f1, f2}
                /// {f1} * on(f1, f2) group_left() {f2} -> {f1, f2}
                /// {f1} * on(f3) group_left() {f2} -> {f1}
                lfs_left = trimFiltersByJoinModifier(lfs_left, t);
                lfs_right = trimFiltersByGroupModifier(lfs_right, t);
                return unionLabelFilters(lfs_left, lfs_right);
            }
            if (join_op == "group_right")
            {
                /// {f1} * group_right() {f2} -> {f1, f2}
                /// {f1} * on() group_right() {f2} -> {f2}
                /// {f1} * on(f1) group_right() {f2} -> {f1, f2}
                /// {f1} * on(f2) group_right() {f2} -> {f2}
                /// {f1} * on(f1, f2) group_right() {f2} -> {f1, f2}
                /// {f1} * on(f3) group_right() {f2} -> {f2}
                lfs_left = trimFiltersByGroupModifier(lfs_left, t);
                lfs_right = trimFiltersByJoinModifier(lfs_right, t);
                return unionLabelFilters(lfs_left, lfs_right);
            }
            /// {f1} * {f2} -> {f1, f2}
            /// {f1} * on() {f2} -> {}
            /// {f1} * on(f1) {f2} -> {f1}
            /// {f1} * on(f2) {f2} -> {f2}
            /// {f1} * on(f1, f2) {f2} -> {f2}
            /// {f1} * on(f3} {f2} -> {}
            return trimFiltersByGroupModifier(unionLabelFilters(lfs_left, lfs_right), t);
        }
        default:
            return {};
    }
}

LabelFilters trimFiltersByGroupModifier(const LabelFilters & lfs, const BinaryOpExpr & be)
{
    String op = toLower(be.group_modifier.op);
    if (op == "on")
        return filterLabelFiltersOn(lfs, be.group_modifier.args);
    if (op == "ignoring")
        return filterLabelFiltersIgnoring(lfs, be.group_modifier.args);
    return lfs;
}

ExprPtr clone(const Expr & e, bool use_fma)
{
    /// Go panics if the canonical form doesn't parse; here the parse error rejects the query.
    return parse(e.toString(), use_fma);
}

ExprPtr optimize(const ExprPtr & e, bool use_fma)
{
    if (!canOptimize(e.get()))
        return e;
    ExprPtr e_copy = clone(*e, use_fma);
    optimizeInplace(e_copy.get());
    return e_copy;
}

ExprPtr pushdownBinaryOpFilters(const ExprPtr & e, const LabelFilters & common_filters, bool use_fma)
{
    if (common_filters.empty())
    {
        /// Fast path - nothing to push down.
        return e;
    }
    ExprPtr e_copy = clone(*e, use_fma);
    pushdownBinaryOpFiltersInplace(common_filters, e_copy.get());
    return e_copy;
}

}

}
