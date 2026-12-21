#pragma once

#include <base/types.h>

#include <memory>
#include <vector>


/// The MetricsQL syntax tree. Each type mirrors the Go type of the same name, with the fields in snake_case, so the
/// evaluator can be ported with `expr->as<MetricExpr>()` where Go has `expr.(*metricsql.MetricExpr)`.
/// `appendString` writes the canonical form of an expression exactly as Go's `AppendString` does.
/// Ported from VictoriaMetrics `metricsql` v0.87.6 `parser.go` (Apache-2.0), github.com/VictoriaMetrics/metricsql.
namespace DB::MetricsQL
{

enum class ExprType : UInt8
{
    Metric,
    Rollup,
    Func,
    AggrFunc,
    BinaryOp,
    String,
    Number,
    Duration,
    Modifier,
    /// `parensExpr` and `withExpr`, which exist only until `parse` expands them.
    Parens,
    With,
};

/// `Expr`.
class Expr
{
public:
    virtual ~Expr() = default;

    ExprType getType() const { return type; }

    /// `AppendString`: appends the canonical form of the expression to `dst`.
    virtual void appendString(String & dst) const = 0;
    String toString() const;

    /// The Go type switch: `as<MetricExpr>()` is `e.(*MetricExpr)`.
    template <typename T>
    T * as()
    {
        return type == T::TYPE ? static_cast<T *>(this) : nullptr;
    }
    template <typename T>
    const T * as() const
    {
        return type == T::TYPE ? static_cast<const T *>(this) : nullptr;
    }

protected:
    explicit Expr(ExprType type_) : type(type_) {}
    Expr(const Expr &) = default;
    Expr & operator=(const Expr &) = default;

private:
    ExprType type;
};

using ExprPtr = std::shared_ptr<Expr>;

/// Destroys `e` without recursion, so destroying a very deep tree can't overflow the stack.
/// The destructors of the types with children call it for each child.
void releaseExpr(ExprPtr & e);

/// `StringExpr`: a string literal.
struct StringExpr final : Expr
{
    static constexpr ExprType TYPE = ExprType::String;
    StringExpr() : Expr(TYPE) {}
    explicit StringExpr(String s_) : Expr(TYPE), s(std::move(s_)) {}

    /// The unquoted value.
    String s;
    /// The tokens of a composite string such as `"a" + "b"` or `"a" + x`, before `parse` expands them into `s`.
    std::vector<String> tokens;

    void appendString(String & dst) const override;
};

/// `NumberExpr`.
struct NumberExpr final : Expr
{
    static constexpr ExprType TYPE = ExprType::Number;
    NumberExpr() : Expr(TYPE) {}
    explicit NumberExpr(Float64 n_) : Expr(TYPE), n(n_) {}

    Float64 n = 0;
    /// The original text of the number, if it came from the query.
    String s;

    void appendString(String & dst) const override;
};

/// `DurationExpr`.
struct DurationExpr final : Expr
{
    static constexpr ExprType TYPE = ExprType::Duration;
    DurationExpr() : Expr(TYPE) {}

    /// The text of the duration. A valid duration unless `needs_parsing`.
    String s;
    /// The text is a `WITH` template name, not expanded yet.
    bool needs_parsing = false;

    void appendString(String & dst) const override;

    /// `Duration`: the duration in milliseconds for the given step.
    Int64 duration(Int64 step) const;
    /// `NonNegativeDuration`: as `duration`, but throws `BAD_ARGUMENTS` for a negative duration.
    Int64 nonNegativeDuration(Int64 step) const;
};

using StringExprPtr = std::shared_ptr<StringExpr>;
using NumberExprPtr = std::shared_ptr<NumberExpr>;
using DurationExprPtr = std::shared_ptr<DurationExpr>;

/// `ModifierExpr`: `on(...)`, `ignoring(...)`, `group_left(...)`, `group_right(...)`, `by(...)` or `without(...)`.
struct ModifierExpr final : Expr
{
    static constexpr ExprType TYPE = ExprType::Modifier;
    ModifierExpr() : Expr(TYPE) {}
    ModifierExpr(const ModifierExpr &) = default;
    ModifierExpr & operator=(const ModifierExpr &) = default;

    /// Empty if there is no modifier.
    String op;
    std::vector<String> args;

    void appendString(String & dst) const override;
};

/// `LabelFilter`: `label="value"`, `!=`, `=~` or `!~`.
struct LabelFilter
{
    String label;
    String value;
    bool is_negative = false;
    bool is_regexp = false;

    void appendString(String & dst) const;
    String toString() const;
    /// `isMetricNameFilter`: `__name__="..."`.
    bool isMetricNameFilter() const;
};

using LabelFilters = std::vector<LabelFilter>;

/// `labelFilterExpr`: a label filter before `parse` expands `WITH` templates in it.
struct LabelFilterExpr
{
    /// The label name or a `WITH` template name.
    String label;
    /// Null if `label` is a `WITH` template reference.
    StringExprPtr value;
    bool is_regexp = false;
    bool is_negative = false;
    bool is_possible_metric_name = false;

    void appendString(String & dst) const;
};

using LabelFilterExprPtr = std::shared_ptr<LabelFilterExpr>;

/// `MetricExpr`: a series selector `foo{...}`, with `or`-delimited groups of filters.
struct MetricExpr final : Expr
{
    static constexpr ExprType TYPE = ExprType::Metric;
    MetricExpr() : Expr(TYPE) {}

    /// `LabelFilterss`: the groups of filters. The metric name filter (`__name__`), if any, is the first one of each group.
    std::vector<LabelFilters> label_filterss;
    /// `labelFilterss`: the groups before `parse` expands them into `label_filterss`.
    std::vector<std::vector<LabelFilterExprPtr>> unexpanded_label_filterss;

    void appendString(String & dst) const override;

    /// `IsEmpty`: the selector is `{}`.
    bool isEmpty() const { return label_filterss.empty(); }
    bool isOnlyMetricName() const;
    /// The metric name all groups select, or an empty string.
    String getMetricName() const;
};

/// `RollupExpr`: an expression with `[window:step]`, `offset` or `@`.
struct RollupExpr final : Expr
{
    static constexpr ExprType TYPE = ExprType::Rollup;
    RollupExpr() : Expr(TYPE) {}
    RollupExpr(const RollupExpr &) = default;
    RollupExpr & operator=(const RollupExpr &) = default;
    ~RollupExpr() override;

    ExprPtr expr;
    DurationExprPtr window;
    DurationExprPtr offset;
    DurationExprPtr step;
    /// `foo[1h:]`.
    bool inherit_step = false;
    /// The expression after `@`, or null.
    ExprPtr at;

    /// `ForSubquery`.
    bool forSubquery() const { return step != nullptr || inherit_step; }

    void appendString(String & dst) const override;

private:
    bool needParens() const;
    void appendModifiers(String & dst) const;
};

/// `FuncExpr`: a function call; the empty name is `union` written as `(a, b)`.
struct FuncExpr final : Expr
{
    static constexpr ExprType TYPE = ExprType::Func;
    FuncExpr() : Expr(TYPE) {}
    FuncExpr(const FuncExpr &) = default;
    FuncExpr & operator=(const FuncExpr &) = default;
    ~FuncExpr() override;

    String name;
    std::vector<ExprPtr> args;
    bool keep_metric_names = false;

    void appendString(String & dst) const override;
};

/// `AggrFuncExpr`: an aggregation such as `sum(...) by (...) limit N`.
struct AggrFuncExpr final : Expr
{
    static constexpr ExprType TYPE = ExprType::AggrFunc;
    AggrFuncExpr() : Expr(TYPE) {}
    AggrFuncExpr(const AggrFuncExpr &) = default;
    AggrFuncExpr & operator=(const AggrFuncExpr &) = default;
    ~AggrFuncExpr() override;

    String name;
    std::vector<ExprPtr> args;
    ModifierExpr modifier;
    /// `limit N`: at most N output series; 0 for no limit.
    Int64 limit = 0;

    void appendString(String & dst) const override;
};

/// `BinaryOpExpr`.
struct BinaryOpExpr final : Expr
{
    static constexpr ExprType TYPE = ExprType::BinaryOp;
    BinaryOpExpr() : Expr(TYPE) {}
    BinaryOpExpr(const BinaryOpExpr &) = default;
    BinaryOpExpr & operator=(const BinaryOpExpr &) = default;
    ~BinaryOpExpr() override;

    /// The operator in lower case.
    String op;
    /// Go's `Bool`: the `bool` modifier, as in `foo >bool bar`.
    bool bool_modifier = false;
    ModifierExpr group_modifier;
    ModifierExpr join_modifier;
    /// `group_left(foo) prefix "abc"`.
    StringExprPtr join_modifier_prefix;
    bool keep_metric_names = false;
    /// `fill_left(...)` and `fill_right(...)`; `fill(...)` sets both to the same object.
    NumberExprPtr fill_left;
    NumberExprPtr fill_right;
    ExprPtr left;
    ExprPtr right;

    void appendString(String & dst) const override;

private:
    void appendStringNoKeepMetricNames(String & dst) const;
    bool needRightParens() const;
    void appendModifiers(String & dst) const;
};

/// `parensExpr`: `(a, b, ...)` before `parse` turns it into its single item or into `union`.
struct ParensExpr final : Expr
{
    static constexpr ExprType TYPE = ExprType::Parens;
    ParensExpr() : Expr(TYPE) {}
    explicit ParensExpr(std::vector<ExprPtr> args_) : Expr(TYPE), args(std::move(args_)) {}
    ParensExpr(const ParensExpr &) = default;
    ParensExpr & operator=(const ParensExpr &) = default;
    ~ParensExpr() override;

    std::vector<ExprPtr> args;

    void appendString(String & dst) const override;
};

/// `withArgExpr`: one template `name(args) = expr` of `WITH (...)`.
struct WithArgExpr
{
    String name;
    std::vector<String> args;
    ExprPtr expr;

    void appendString(String & dst) const;
};

using WithArgExprPtr = std::shared_ptr<WithArgExpr>;

/// `withExpr`: `WITH (...) expr` before `parse` expands it.
struct WithExpr final : Expr
{
    static constexpr ExprType TYPE = ExprType::With;
    WithExpr() : Expr(TYPE) {}
    WithExpr(const WithExpr &) = default;
    WithExpr & operator=(const WithExpr &) = default;
    ~WithExpr() override;

    std::vector<WithArgExprPtr> was;
    ExprPtr expr;

    void appendString(String & dst) const override;
};

/// `appendStringArgListExpr`: `(a, b, ...)`.
void appendStringArgListExpr(String & dst, const std::vector<ExprPtr> & args);

/// `extractStringValue`: the value of a string literal token; `'...'` literals are read as Prometheus does.
/// Throws `SYNTAX_ERROR`.
String extractStringValue(std::string_view token);
/// As `extractStringValue`, but returns false and sets `err` to Go's error message instead of throwing.
bool tryExtractStringValue(std::string_view token, String & res, String & err);

}
