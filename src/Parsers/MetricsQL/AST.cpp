/// Ported from VictoriaMetrics `metricsql` v0.87.6 `parser.go` (Apache-2.0), github.com/VictoriaMetrics/metricsql.

#include <Parsers/MetricsQL/AST.h>

#include <Common/Exception.h>
#include <Common/LockMemoryExceptionInThread.h>
#include <Common/checkStackSize.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>
#include <Parsers/MetricsQL/FunctionNames.h>
#include <Parsers/MetricsQL/Lexer.h>


namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int LOGICAL_ERROR;
    extern const int SYNTAX_ERROR;
}

namespace MetricsQL
{

using GoCompat::appendQuote;
using GoCompat::quote;

namespace
{

void appendLabelFilterOp(String & dst, bool is_negative, bool is_regexp)
{
    if (is_negative)
        dst += is_regexp ? "!~" : "!=";
    else
        dst += is_regexp ? "=~" : "=";
}

void appendArgInParens(String & dst, const Expr & arg)
{
    dst += '(';
    arg.appendString(dst);
    dst += ')';
}

bool needBinaryOpArgParens(const Expr & arg)
{
    if (arg.as<BinaryOpExpr>())
        return true;
    if (const auto * re = arg.as<RollupExpr>())
    {
        if (const auto * be = re->expr->as<BinaryOpExpr>(); be && be->keep_metric_names)
            return true;
        return re->offset != nullptr || re->at != nullptr;
    }
    return false;
}

/// `mustGetMetricName`.
String mustGetMetricName(const std::vector<LabelFilterExprPtr> & lfss)
{
    if (lfss.empty())
        return "";
    const auto & lfs = *lfss[0];
    if (lfs.label != "__name__" || lfs.value == nullptr || lfs.value->tokens.size() != 1 || lfs.is_regexp || lfs.is_negative)
    {
        if (lfs.is_possible_metric_name)
            return lfs.label;
        return "";
    }
    String metric_name;
    String err;
    if (!tryExtractStringValue(lfs.value->tokens[0], metric_name, err))
    {
        /// Go panics here; the panic is reachable from a malformed query, so it becomes a syntax error.
        throw Exception(ErrorCodes::SYNTAX_ERROR, "BUG: cannot obtain metric name: {}", err);
    }
    return metric_name;
}

/// `getMetricNameFromLabelFilterss`.
String getMetricNameFromLabelFilterss(const std::vector<std::vector<LabelFilterExprPtr>> & lfss)
{
    if (lfss.empty())
        return "";
    String metric_name = mustGetMetricName(lfss[0]);
    if (metric_name.empty())
        return "";
    for (size_t i = 1; i < lfss.size(); ++i)
        if (mustGetMetricName(lfss[i]) != metric_name)
            return "";
    return metric_name;
}

/// `isOnlyMetricNameInLabelFilterss`.
bool isOnlyMetricNameInLabelFilterss(const std::vector<std::vector<LabelFilterExprPtr>> & lfss)
{
    if (getMetricNameFromLabelFilterss(lfss).empty())
        return false;
    for (const auto & lfs : lfss)
        if (lfs.size() > 1)
            return false;
    return true;
}

/// `appendLabelFilterss`.
void appendLabelFilterss(String & dst, const std::vector<std::vector<LabelFilterExprPtr>> & lfss)
{
    size_t offset = 0;
    String metric_name = getMetricNameFromLabelFilterss(lfss);
    bool metric_name_has_escaped_chars = hasEscapedChars(metric_name);

    if (!metric_name.empty())
    {
        offset = 1;
        if (!metric_name_has_escaped_chars)
            appendEscapedIdent(dst, metric_name);
        else
        {
            dst += '{';
            appendQuotedIdent(dst, metric_name);
        }
    }
    if (isOnlyMetricNameInLabelFilterss(lfss))
    {
        if (metric_name_has_escaped_chars)
            dst += '}';
        return;
    }
    if (!metric_name_has_escaped_chars)
        dst += '{';
    else
        dst += ", ";
    for (size_t i = 0; i < lfss.size(); ++i)
    {
        const auto & lfs = lfss[i];
        if (lfs.size() <= offset)
            continue;
        for (size_t j = offset; j < lfs.size(); ++j)
        {
            lfs[j]->appendString(dst);
            if (j + 1 < lfs.size())
                dst += ',';
        }
        if (i + 1 < lfss.size() && lfss[i + 1].size() > offset)
            dst += " or ";
    }
    dst += '}';
}

}


namespace
{
    /// The children waiting to be destroyed by the outermost `releaseExpr` call of this thread, or null.
    thread_local std::vector<ExprPtr> * pending_release = nullptr;

    void releaseExprs(std::vector<ExprPtr> & es)
    {
        for (auto & e : es)
            releaseExpr(e);
    }
}

void releaseExpr(ExprPtr & e)
{
    if (!e)
        return;
    if (pending_release)
    {
        pending_release->push_back(std::move(e));
        return;
    }
    /// The outermost call: destroy the nodes one by one; their destructors add their children to `pending`.
    /// This runs in destructors, so the allocations of `pending` must not throw `MEMORY_LIMIT_EXCEEDED`.
    LockMemoryExceptionInThread lock_memory_exception;
    std::vector<ExprPtr> pending;
    pending_release = &pending;
    pending.push_back(std::move(e));
    while (!pending.empty())
    {
        ExprPtr x = std::move(pending.back());
        pending.pop_back();
        x.reset();
    }
    pending_release = nullptr;
}

RollupExpr::~RollupExpr()
{
    releaseExpr(expr);
    releaseExpr(at);
}

FuncExpr::~FuncExpr()
{
    releaseExprs(args);
}

AggrFuncExpr::~AggrFuncExpr()
{
    releaseExprs(args);
}

BinaryOpExpr::~BinaryOpExpr()
{
    releaseExpr(left);
    releaseExpr(right);
}

ParensExpr::~ParensExpr()
{
    releaseExprs(args);
}

WithExpr::~WithExpr()
{
    for (auto & wa : was)
        if (wa && wa.use_count() == 1)
            releaseExpr(wa->expr);
    releaseExpr(expr);
}

String Expr::toString() const
{
    String res;
    appendString(res);
    return res;
}

void StringExpr::appendString(String & dst) const
{
    if (!tokens.empty())
    {
        for (size_t i = 0; i < tokens.size(); ++i)
        {
            dst += tokens[i];
            if (i + 1 < tokens.size())
                dst += '+';
        }
        return;
    }
    appendQuote(dst, s);
}

void NumberExpr::appendString(String & dst) const
{
    if (!s.empty())
    {
        dst += s;
        return;
    }
    GoCompat::appendFloat(dst, n, 'g', -1);
}

void DurationExpr::appendString(String & dst) const
{
    dst += s;
}

Int64 DurationExpr::duration(Int64 step) const
{
    if (needs_parsing)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: duration {} must be already parsed", quote(s));
    return durationValue(s, step);
}

Int64 DurationExpr::nonNegativeDuration(Int64 step) const
{
    Int64 d = duration(step);
    if (d < 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected negative duration {}ms", d);
    return d;
}

void ModifierExpr::appendString(String & dst) const
{
    dst += op;
    dst += '(';
    for (size_t i = 0; i < args.size(); ++i)
    {
        if (args[i] == "*")
            dst += '*';
        else
            appendEscapedIdent(dst, args[i]);
        if (i + 1 < args.size())
            dst += ',';
    }
    dst += ')';
}

void LabelFilter::appendString(String & dst) const
{
    appendEscapedIdent(dst, label);
    appendLabelFilterOp(dst, is_negative, is_regexp);
    appendQuote(dst, value);
}

String LabelFilter::toString() const
{
    String res;
    appendString(res);
    return res;
}

bool LabelFilter::isMetricNameFilter() const
{
    return label == "__name__" && !is_negative && !is_regexp;
}

void LabelFilterExpr::appendString(String & dst) const
{
    ifEscapedCharsAppendQuotedIdent(dst, label);
    if (value == nullptr)
        return;
    appendLabelFilterOp(dst, is_negative, is_regexp);
    const auto & tokens = value->tokens;
    if (tokens.empty())
    {
        appendQuote(dst, value->s);
        return;
    }
    for (size_t i = 0; i < tokens.size(); ++i)
    {
        dst += tokens[i];
        if (i + 1 < tokens.size())
            dst += '+';
    }
}

void MetricExpr::appendString(String & dst) const
{
    if (!unexpanded_label_filterss.empty())
    {
        appendLabelFilterss(dst, unexpanded_label_filterss);
        return;
    }

    const auto & lfss = label_filterss;
    if (lfss.empty())
    {
        dst += "{}";
        return;
    }
    size_t offset = 0;
    String metric_name = getMetricName();
    if (!metric_name.empty())
    {
        offset = 1;
        appendEscapedIdent(dst, metric_name);
    }
    if (isOnlyMetricName())
        return;
    dst += '{';
    for (size_t i = 0; i < lfss.size(); ++i)
    {
        const auto & lfs = lfss[i];
        if (lfs.size() <= offset)
            continue;
        for (size_t j = offset; j < lfs.size(); ++j)
        {
            if (j > offset)
                dst += ',';
            lfs[j].appendString(dst);
        }
        if (i + 1 < lfss.size() && lfss[i + 1].size() > offset)
            dst += " or ";
    }
    dst += '}';
}

bool MetricExpr::isOnlyMetricName() const
{
    if (getMetricName().empty())
        return false;
    for (const auto & lfs : label_filterss)
        if (lfs.size() > 1)
            return false;
    return true;
}

String MetricExpr::getMetricName() const
{
    const auto & lfss = label_filterss;
    if (lfss.empty())
        return "";
    const auto & lfs = lfss[0];
    if (lfs.empty() || !lfs[0].isMetricNameFilter())
        return "";
    const String & metric_name = lfs[0].value;
    for (size_t i = 1; i < lfss.size(); ++i)
        if (lfss[i].empty() || !lfss[i][0].isMetricNameFilter() || lfss[i][0].value != metric_name)
            return "";
    return metric_name;
}

void RollupExpr::appendString(String & dst) const
{
    checkStackSize();
    bool need_parens = needParens();
    if (need_parens)
        dst += '(';
    expr->appendString(dst);
    if (need_parens)
        dst += ')';
    appendModifiers(dst);
}

void RollupExpr::appendModifiers(String & dst) const
{
    if (window != nullptr || inherit_step || step != nullptr)
    {
        dst += '[';
        if (window)
            window->appendString(dst);
        if (step != nullptr)
        {
            dst += ':';
            step->appendString(dst);
        }
        else if (inherit_step)
            dst += ':';
        dst += ']';
    }
    if (offset != nullptr)
    {
        dst += " offset ";
        offset->appendString(dst);
    }
    if (at != nullptr)
    {
        dst += " @ ";
        bool need_at_parens = at->as<BinaryOpExpr>() != nullptr;
        if (need_at_parens)
            dst += '(';
        at->appendString(dst);
        if (need_at_parens)
            dst += ')';
    }
}

bool RollupExpr::needParens() const
{
    if (expr->as<RollupExpr>() || expr->as<BinaryOpExpr>())
        return true;
    if (const auto * ae = expr->as<AggrFuncExpr>())
        return !ae->modifier.op.empty();
    return false;
}

void appendStringArgListExpr(String & dst, const std::vector<ExprPtr> & args)
{
    checkStackSize();
    dst += '(';
    for (size_t i = 0; i < args.size(); ++i)
    {
        args[i]->appendString(dst);
        if (i + 1 < args.size())
            dst += ", ";
    }
    dst += ')';
}

void FuncExpr::appendString(String & dst) const
{
    appendEscapedIdent(dst, name);
    appendStringArgListExpr(dst, args);
    if (keep_metric_names)
        dst += " keep_metric_names";
}

void AggrFuncExpr::appendString(String & dst) const
{
    appendEscapedIdent(dst, name);
    appendStringArgListExpr(dst, args);
    if (!modifier.op.empty())
    {
        dst += ' ';
        modifier.appendString(dst);
    }
    if (limit > 0)
    {
        dst += " limit ";
        GoCompat::appendInt(dst, limit);
    }
}

void BinaryOpExpr::appendString(String & dst) const
{
    checkStackSize();
    if (keep_metric_names)
    {
        dst += '(';
        appendStringNoKeepMetricNames(dst);
        dst += ") keep_metric_names";
    }
    else
        appendStringNoKeepMetricNames(dst);
}

void BinaryOpExpr::appendStringNoKeepMetricNames(String & dst) const
{
    if (needBinaryOpArgParens(*left))
        appendArgInParens(dst, *left);
    else
        left->appendString(dst);
    dst += ' ';
    appendModifiers(dst);
    dst += ' ';
    if (needRightParens())
        appendArgInParens(dst, *right);
    else
        right->appendString(dst);
}

bool BinaryOpExpr::needRightParens() const
{
    if (needBinaryOpArgParens(*right))
        return true;
    if (const auto * me = right->as<MetricExpr>())
        return isReservedBinaryOpIdent(me->getMetricName());
    if (const auto * fe = right->as<FuncExpr>())
    {
        if (isReservedBinaryOpIdent(fe->name))
            return true;
        return fe->keep_metric_names || keep_metric_names;
    }
    return false;
}

void BinaryOpExpr::appendModifiers(String & dst) const
{
    dst += op;
    if (bool_modifier)
        dst += "bool";
    if (!group_modifier.op.empty())
    {
        dst += ' ';
        group_modifier.appendString(dst);
    }
    if (!join_modifier.op.empty())
    {
        dst += ' ';
        join_modifier.appendString(dst);
        if (join_modifier_prefix)
        {
            dst += " prefix ";
            join_modifier_prefix->appendString(dst);
        }
    }
    if (fill_left != nullptr && fill_left == fill_right)
    {
        dst += " fill(";
        fill_left->appendString(dst);
        dst += ')';
    }
    else
    {
        if (fill_left != nullptr)
        {
            dst += " fill_left(";
            fill_left->appendString(dst);
            dst += ')';
        }
        if (fill_right != nullptr)
        {
            dst += " fill_right(";
            fill_right->appendString(dst);
            dst += ')';
        }
    }
}

void ParensExpr::appendString(String & dst) const
{
    appendStringArgListExpr(dst, args);
}

void WithArgExpr::appendString(String & dst) const
{
    appendEscapedIdent(dst, name);
    if (!args.empty())
    {
        dst += '(';
        for (size_t i = 0; i < args.size(); ++i)
        {
            appendEscapedIdent(dst, args[i]);
            if (i + 1 < args.size())
                dst += ',';
        }
        dst += ')';
    }
    dst += " = ";
    expr->appendString(dst);
}

void WithExpr::appendString(String & dst) const
{
    dst += "WITH (";
    for (size_t i = 0; i < was.size(); ++i)
    {
        was[i]->appendString(dst);
        if (i + 1 < was.size())
            dst += ", ";
    }
    dst += ") ";
    expr->appendString(dst);
}

bool tryExtractStringValue(std::string_view token_orig, String & res, String & err)
{
    if (!isStringPrefix(token_orig))
    {
        err = "StringExpr must contain only string literals; got " + quote(token_orig);
        return false;
    }

    String token(token_orig);
    /// See https://prometheus.io/docs/prometheus/latest/querying/basics/#string-literals
    if (token[0] == '\'')
    {
        if (token.size() < 2 || token.back() != '\'')
        {
            err = "string literal contains unexpected trailing char; got " + quote(token);
            return false;
        }
        String body = token.substr(1, token.size() - 2);
        String replaced;
        for (size_t i = 0; i < body.size(); ++i)
        {
            if (body[i] == '\\' && i + 1 < body.size() && body[i + 1] == '\'')
            {
                replaced += '\'';
                ++i;
            }
            else
                replaced += body[i];
        }
        token = "\"";
        for (char c : replaced)
        {
            if (c == '"')
                token += "\\\"";
            else
                token += c;
        }
        token += '"';
    }
    auto s = GoCompat::unquote(token);
    if (!s)
    {
        err = "cannot parse string literal " + quote(token) + ": invalid syntax";
        return false;
    }
    res = std::move(*s);
    return true;
}

String extractStringValue(std::string_view token)
{
    String res;
    String err;
    if (!tryExtractStringValue(token, res, err))
        throw Exception(ErrorCodes::SYNTAX_ERROR, "{}", err);
    return res;
}

}

}
