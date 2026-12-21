/// Ported from VictoriaMetrics `metricsql` v0.87.6 `parser.go` (Apache-2.0), github.com/VictoriaMetrics/metricsql.

#include <Parsers/MetricsQL/Parser.h>

#include <Common/Exception.h>
#include <Common/checkStackSize.h>
#include <Parsers/MetricsQL/GoCompat/Math.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/FunctionNames.h>
#include <Parsers/MetricsQL/Lexer.h>
#include <Parsers/MetricsQL/Utils.h>

#include <unordered_map>
#include <unordered_set>


namespace DB
{

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
    extern const int SYNTAX_ERROR;
}

namespace MetricsQL
{

using GoCompat::quote;
using GoCompat::toLower;

namespace
{

using WithArgs = std::vector<WithArgExprPtr>;

[[noreturn]] void throwSyntax(const String & message)
{
    throw Exception(ErrorCodes::SYNTAX_ERROR, "{}", message);
}

/// Go's `%s` of a `[]string`.
String formatStringSlice(const std::vector<String> & ss)
{
    String res = "[";
    for (size_t i = 0; i < ss.size(); ++i)
    {
        if (i > 0)
            res += ' ';
        res += ss[i];
    }
    res += ']';
    return res;
}

bool isWith(std::string_view s)
{
    return toLower(s) == "with";
}

bool isKeepMetricNames(std::string_view token)
{
    return toLower(token) == "keep_metric_names";
}

bool isRollupStartToken(std::string_view token)
{
    return token == "[" || token == "@" || isOffset(token);
}

/// `isQuotedString`.
bool isQuotedString(std::string_view s)
{
    return isStringPrefix(s) && isStringPrefix(s.substr(s.size() - 1));
}

void checkDuplicateWithArgNames(const WithArgs & was)
{
    std::unordered_map<String, const WithArgExpr *> m;
    for (const auto & wa : was)
    {
        if (auto it = m.find(wa->name); it != m.end())
        {
            String cur;
            wa->appendString(cur);
            String old;
            it->second->appendString(old);
            throwSyntax("duplicate `with` arg name for: " + cur + "; previous one: " + old);
        }
        m[wa->name] = wa.get();
    }
}

DurationExprPtr newDurationExpr(std::string_view s)
{
    Int64 d;
    String err;
    if (!tryDurationValue(s, 0, d, err))
        throwSyntax("cannot parse duration " + quote(s) + ": " + err);
    auto de = std::make_shared<DurationExpr>();
    de->s = String(s);
    return de;
}

/// `parser`.
class Parser
{
public:
    explicit Parser(std::string_view s) : lex(s) {}

    Lexer lex;

    ExprPtr parseExpr();
    WithArgExprPtr parseWithArgExpr();

private:
    std::shared_ptr<WithExpr> parseWithExpr();
    ExprPtr parseSingleExpr();
    ExprPtr parseSingleExprWithoutRollupSuffix();
    bool parseFillModifier(BinaryOpExpr & be);
    NumberExprPtr parseFillValue();
    NumberExprPtr parsePositiveNumberExpr();
    StringExprPtr parseStringExpr();
    std::shared_ptr<ParensExpr> parseParensExpr();
    std::shared_ptr<AggrFuncExpr> parseAggrFuncExpr();
    std::shared_ptr<FuncExpr> parseFuncExpr();
    void parseModifierExpr(ModifierExpr & me, bool allow_star);
    std::vector<String> parseIdentList(bool allow_star);
    std::vector<ExprPtr> parseArgListExpr();
    std::vector<std::vector<LabelFilterExprPtr>> parseLabelFilterss(const LabelFilterExprPtr & mf);
    std::vector<LabelFilterExprPtr> parseLabelFilters(const LabelFilterExprPtr & mf);
    LabelFilterExprPtr parseLabelFilterExpr();
    void parseWindowAndStep(DurationExprPtr & window, DurationExprPtr & step, bool & inherit_step);
    ExprPtr parseAtExpr();
    DurationExprPtr parseOffset();
    DurationExprPtr parseDuration();
    DurationExprPtr parsePositiveDuration();
    ExprPtr parseIdentExpr();
    std::shared_ptr<MetricExpr> parseMetricExpr();
    ExprPtr parseRollupExpr(ExprPtr arg);
};

ExprPtr balanceBinaryOp(const std::shared_ptr<BinaryOpExpr> & be)
{
    checkStackSize();
    auto bel = std::dynamic_pointer_cast<BinaryOpExpr>(be->left);
    if (!bel)
        return be;
    int lp = binaryOpPriority(bel->op);
    int rp = binaryOpPriority(be->op);
    if (rp < lp)
        return be;
    if (rp == lp && !isRightAssociativeBinaryOp(be->op))
        return be;
    be->left = bel->right;
    bel->right = balanceBinaryOp(be);
    return bel;
}

std::shared_ptr<WithExpr> Parser::parseWithExpr()
{
    auto we = std::make_shared<WithExpr>();
    if (!isWith(lex.token))
        throwSyntax("withExpr: unexpected token " + quote(lex.token) + "; want `WITH`");
    lex.next();
    if (lex.token != "(")
        throwSyntax("withExpr: unexpected token " + quote(lex.token) + "; want \"(\"");
    while (true)
    {
        lex.next();
        if (lex.token == ")")
            break;
        we->was.push_back(parseWithArgExpr());
        if (lex.token == ",")
            continue;
        if (lex.token == ")")
            break;
        throwSyntax("withExpr: unexpected token " + quote(lex.token) + "; want \",\", \")\"");
    }
    checkDuplicateWithArgNames(we->was);
    lex.next();
    we->expr = parseExpr();
    return we;
}

WithArgExprPtr Parser::parseWithArgExpr()
{
    auto wa = std::make_shared<WithArgExpr>();
    if (!isIdentPrefix(lex.token))
        throwSyntax("withArgExpr: unexpected token " + quote(lex.token) + "; want \"ident\"");
    wa->name = unescapeIdent(lex.token);
    lex.next();
    if (lex.token == "(")
    {
        /// Parse func args.
        std::vector<String> args = parseIdentList(false);
        /// Make sure all the args have different names
        std::unordered_set<String> m;
        for (const auto & arg : args)
        {
            if (!m.insert(arg).second)
                throwSyntax("withArgExpr: duplicate func arg found in " + quote(wa->name) + ": " + quote(arg));
        }
        wa->args = std::move(args);
    }
    if (lex.token != "=")
        throwSyntax("withArgExpr: unexpected token " + quote(lex.token) + "; want \"=\"");
    lex.next();
    wa->expr = parseExpr();
    return wa;
}

ExprPtr Parser::parseExpr()
{
    checkStackSize();
    ExprPtr e = parseSingleExpr();
    while (true)
    {
        if (!isBinaryOp(lex.token))
            return e;

        auto be = std::make_shared<BinaryOpExpr>();
        be->op = toLower(lex.token);
        be->left = e;
        lex.next();
        if (isBinaryOpBoolModifier(lex.token))
        {
            if (!isBinaryOpCmp(be->op))
                throwSyntax("bool modifier cannot be applied to " + quote(be->op));
            be->bool_modifier = true;
            lex.next();
        }
        if (isBinaryOpGroupModifier(lex.token))
        {
            parseModifierExpr(be->group_modifier, false);
            if (isBinaryOpJoinModifier(lex.token))
            {
                if (isBinaryOpLogicalSet(be->op))
                    throwSyntax("modifier " + quote(lex.token) + " cannot be applied to " + quote(be->op));
                parseModifierExpr(be->join_modifier, true);
                if (isPrefixModifier(lex.token))
                {
                    lex.next();
                    be->join_modifier_prefix = parseStringExpr();
                }
            }
        }
        while (parseFillModifier(*be))
        {
        }
        be->right = parseSingleExpr();
        if (isKeepMetricNames(lex.token))
        {
            be->keep_metric_names = true;
            lex.next();
        }
        e = balanceBinaryOp(be);
    }
}

/// `parseSingleExpr`: parses non-binaryOp expressions.
ExprPtr Parser::parseSingleExpr()
{
    checkStackSize();
    if (isWith(lex.token))
    {
        bool ok = lex.tryNext();
        std::string_view next_token = lex.token;
        lex.prev();
        if (ok && next_token == "(")
            return parseWithExpr();
    }
    ExprPtr e = parseSingleExprWithoutRollupSuffix();
    if (!isRollupStartToken(lex.token))
    {
        /// There is no rollup expression.
        return e;
    }
    return parseRollupExpr(e);
}

ExprPtr Parser::parseSingleExprWithoutRollupSuffix()
{
    if (isPositiveDuration(lex.token))
        return parsePositiveDuration();
    if (isStringPrefix(lex.token))
        return parseStringExpr();
    if (isPositiveNumberPrefix(lex.token) || isInfOrNaN(lex.token))
        return parsePositiveNumberExpr();
    if (isIdentPrefix(lex.token))
        return parseIdentExpr();
    if (lex.token == "(")
        return parseParensExpr();
    if (lex.token == "{")
        return parseMetricExpr();
    if (lex.token == "-")
    {
        /// Unary minus. Substitute `-expr` with `0 - expr`
        lex.next();
        ExprPtr e = parseSingleExpr();
        auto be = std::make_shared<BinaryOpExpr>();
        be->op = "-";
        be->left = std::make_shared<NumberExpr>(0);
        be->right = e;
        return be;
    }
    if (lex.token == "+")
    {
        /// Unary plus
        lex.next();
        return parseSingleExpr();
    }
    throwSyntax("singleExpr: unexpected token " + quote(lex.token) + "; want \"(\", \"{\", \"-\", \"+\"");
}

bool Parser::parseFillModifier(BinaryOpExpr & be)
{
    if (!isBinaryOpFillModifier(lex.token))
        return false;
    if (isSetOperator(be.op))
        throwSyntax("fill modifier cannot be applied to " + quote(be.op));
    String op = toLower(lex.token);
    lex.next();
    if (lex.token != "(")
    {
        lex.prev();
        return false;
    }
    lex.next();
    NumberExprPtr ne = parseFillValue();
    if (lex.token != ")")
        throwSyntax(op + ": unexpected token " + quote(lex.token) + "; want \")\"");
    lex.next();
    if (op == "fill")
    {
        be.fill_left = ne;
        be.fill_right = ne;
    }
    else if (op == "fill_left")
        be.fill_left = ne;
    else if (op == "fill_right")
        be.fill_right = ne;
    return true;
}

NumberExprPtr Parser::parseFillValue()
{
    bool neg = false;
    if (lex.token == "-")
    {
        neg = true;
        lex.next();
    }
    NumberExprPtr ne = parsePositiveNumberExpr();
    if (neg)
    {
        ne->n = -ne->n;
        ne->s = "-" + ne->s;
    }
    return ne;
}

NumberExprPtr Parser::parsePositiveNumberExpr()
{
    if (!isPositiveNumberPrefix(lex.token) && !isInfOrNaN(lex.token))
        throwSyntax("positiveNumberExpr: unexpected token " + quote(lex.token) + "; want \"number\"");
    String s(lex.token);
    Float64 n;
    String err;
    if (!tryParsePositiveNumber(s, n, err))
        throwSyntax("positivenumberExpr: cannot parse " + quote(s) + ": " + err);
    lex.next();
    auto ne = std::make_shared<NumberExpr>(n);
    ne->s = std::move(s);
    return ne;
}

StringExprPtr Parser::parseStringExpr()
{
    auto se = std::make_shared<StringExpr>();
    while (true)
    {
        if (isStringPrefix(lex.token) || isIdentPrefix(lex.token))
            se->tokens.emplace_back(lex.token);
        else
            throwSyntax("StringExpr: unexpected token " + quote(lex.token) + "; want \"string\"");
        lex.next();
        if (lex.token != "+")
            return se;

        /// composite StringExpr like `"s1" + "s2"`, `"s" + m()` or `"s" + m{}` or `"s" + unknownToken`.
        lex.next();
        if (isStringPrefix(lex.token))
        {
            /// "s1" + "s2"
            continue;
        }
        if (!isIdentPrefix(lex.token))
        {
            /// "s" + unknownToken
            lex.prev();
            return se;
        }
        /// Look after ident
        lex.next();
        if (lex.token == "(" || lex.token == "{")
        {
            /// `"s" + m(` or `"s" + m{`
            lex.prev();
            lex.prev();
            return se;
        }
        /// "s" + ident
        lex.prev();
    }
}

std::shared_ptr<ParensExpr> Parser::parseParensExpr()
{
    if (lex.token != "(")
        throwSyntax("parensExpr: unexpected token " + quote(lex.token) + "; want \"(\"");
    std::vector<ExprPtr> exprs;
    while (true)
    {
        lex.next();
        if (lex.token == ")")
            break;
        exprs.push_back(parseExpr());
        if (lex.token == ",")
            continue;
        if (lex.token == ")")
            break;
        throwSyntax("parensExpr: unexpected token " + quote(lex.token) + "; want \",\" or \")\"");
    }
    lex.next();
    if (exprs.size() == 1)
    {
        if (auto * be = exprs[0]->as<BinaryOpExpr>(); be && isKeepMetricNames(lex.token))
        {
            lex.next();
            be->keep_metric_names = true;
        }
    }
    return std::make_shared<ParensExpr>(std::move(exprs));
}

std::shared_ptr<AggrFuncExpr> Parser::parseAggrFuncExpr()
{
    if (!isAggrFunc(lex.token))
        throwSyntax("AggrFuncExpr: unexpected token " + quote(lex.token) + "; want aggregate func");

    auto ae = std::make_shared<AggrFuncExpr>();
    ae->name = toLower(unescapeIdent(lex.token));
    lex.next();
    if (isIdentPrefix(lex.token))
    {
        if (!isAggrFuncModifier(lex.token))
            throwSyntax("AggrFuncExpr: unexpected token " + quote(lex.token) + "; want aggregate func modifier");
        parseModifierExpr(ae->modifier, false);
    }
    else if (lex.token != "(")
        throwSyntax("AggrFuncExpr: unexpected token " + quote(lex.token) + "; want \"(\"");

    ae->args = parseArgListExpr();

    /// Verify whether func suffix exists.
    if (ae->modifier.op.empty() && isAggrFuncModifier(lex.token))
        parseModifierExpr(ae->modifier, false);

    /// Check for optional limit.
    if (toLower(lex.token) == "limit")
    {
        lex.next();
        auto limit = GoCompat::atoi(lex.token);
        if (limit.error != GoCompat::StrconvError::None)
            throwSyntax("cannot parse limit " + quote(lex.token) + ": " + GoCompat::numErrorText("Atoi", lex.token, limit.error));
        lex.next();
        ae->limit = limit.value;
    }
    return ae;
}

std::shared_ptr<FuncExpr> Parser::parseFuncExpr()
{
    if (!isIdentPrefix(lex.token))
        throwSyntax("FuncExpr: unexpected token " + quote(lex.token) + "; want \"ident\"");

    auto fe = std::make_shared<FuncExpr>();
    fe->name = unescapeIdent(lex.token);
    lex.next();
    if (lex.token != "(")
        throwSyntax("FuncExpr; unexpected token " + quote(lex.token) + "; want \"(\"");
    fe->args = parseArgListExpr();
    if (isKeepMetricNames(lex.token))
    {
        fe->keep_metric_names = true;
        lex.next();
    }
    return fe;
}

void Parser::parseModifierExpr(ModifierExpr & me, bool allow_star)
{
    if (!isIdentPrefix(lex.token))
        throwSyntax("ModifierExpr: unexpected token " + quote(lex.token) + "; want \"ident\"");

    me.op = toLower(lex.token);
    lex.next();
    if (isBinaryOpJoinModifier(me.op) && lex.token != "(")
    {
        /// join modifier may miss ident list.
        return;
    }
    me.args = parseIdentList(allow_star);
}

std::vector<String> Parser::parseIdentList(bool allow_star)
{
    if (lex.token != "(")
        throwSyntax("identList: unexpected token " + quote(lex.token) + "; want \"(\"");
    lex.next();
    if (allow_star && lex.token == "*")
    {
        lex.next();
        if (lex.token != ")")
            throwSyntax("identList: unexpected token " + quote(lex.token) + " after \"*\"; want \")\"");
        lex.next();
        return {"*"};
    }
    std::vector<String> idents;
    while (true)
    {
        if (lex.token == ")")
        {
            lex.next();
            return idents;
        }
        if (isQuotedString(lex.token))
        {
            /// ident could be quoted according to prometheus utf-8 encoding
            /// https://github.com/prometheus/proposals/blob/main/proposals/2023-08-21-utf8.md
            lex.token = lex.token.substr(1, lex.token.size() - 2);
        }
        if (!isIdentPrefix(lex.token))
            throwSyntax("identList: unexpected token " + quote(lex.token) + "; want \"ident\"");
        idents.push_back(unescapeIdent(lex.token));
        lex.next();
        if (lex.token == ",")
            lex.next();
        else if (lex.token != ")")
            throwSyntax("identList: unexpected token " + quote(lex.token) + "; want \",\", \")\"");
    }
}

std::vector<ExprPtr> Parser::parseArgListExpr()
{
    if (lex.token != "(")
        throwSyntax("argList: unexpected token " + quote(lex.token) + "; want \"(\"");
    std::vector<ExprPtr> args;
    while (true)
    {
        lex.next();
        if (lex.token == ")")
            break;
        args.push_back(parseExpr());
        if (lex.token == ",")
            continue;
        if (lex.token == ")")
            break;
        throwSyntax("argList: unexpected token " + quote(lex.token) + "; want \",\", \")\"");
    }
    lex.next();
    return args;
}

std::vector<std::vector<LabelFilterExprPtr>> Parser::parseLabelFilterss(const LabelFilterExprPtr & mf)
{
    if (lex.token != "{")
        throwSyntax("labelFilters: unexpected token " + quote(lex.token) + "; want \"{\"");
    lex.next();
    if (lex.token == "}")
    {
        lex.next();
        if (mf)
            return {{mf}};
        return {};
    }

    std::vector<std::vector<LabelFilterExprPtr>> lfess;
    while (true)
    {
        lfess.push_back(parseLabelFilters(mf));
        String t = toLower(lex.token);
        if (t == "}")
        {
            lex.next();
            return lfess;
        }
        if (t == "or")
            lex.next();
    }
}

std::vector<LabelFilterExprPtr> Parser::parseLabelFilters(const LabelFilterExprPtr & mf)
{
    std::vector<LabelFilterExprPtr> lfes;
    if (mf)
        lfes.push_back(mf);
    while (true)
    {
        lfes.push_back(parseLabelFilterExpr());
        String t = toLower(lex.token);
        if (t == ",")
        {
            lex.next();
            if (lex.token == "}")
                return lfes;
            continue;
        }
        if (t == "or" || t == "}")
            return lfes;
        throwSyntax("labelFilters: unexpected token " + quote(lex.token) + "; want \",\", \"or\", \"}\"");
    }
}

LabelFilterExprPtr Parser::parseLabelFilterExpr()
{
    bool is_possible_metric_name = false;
    if (isQuotedString(lex.token))
    {
        /// strip quotes
        lex.token = lex.token.substr(1, lex.token.size() - 2);
        /// quoted string could be a metric name: {"metric_name"}
        is_possible_metric_name = true;
    }
    else if (!isIdentPrefix(lex.token))
        throwSyntax("labelFilterExpr: unexpected token " + quote(lex.token) + "; want \"ident\"");

    auto lfe = std::make_shared<LabelFilterExpr>();
    lfe->label = unescapeIdent(lex.token);
    lex.next();

    String t = toLower(lex.token);
    if (t == "=")
    {
        /// Nothing to do.
    }
    else if (t == "!=")
        lfe->is_negative = true;
    else if (t == "=~")
        lfe->is_regexp = true;
    else if (t == "!~")
    {
        lfe->is_negative = true;
        lfe->is_regexp = true;
    }
    else if (t == "," || t == "}" || t == "or")
    {
        /// Incomplete label filter `lf` in the forms `{lf}`, `{lf,other="filter"}` or `{lf or other="filter"}`.
        /// It must be substituted by a complete label filter during WITH template expansion. A quoted label name with no
        /// value may be the metric name, as in Prometheus 3.0 UTF-8 quoted names; this is used when expanding WITH.
        /// https://github.com/prometheus/proposals/blob/main/proposals/2023-08-21-utf8.md
        lfe->is_possible_metric_name = is_possible_metric_name;
        return lfe;
    }
    else
        throwSyntax(
            "labelFilterExpr: unexpected token " + quote(lex.token) + "; want \"=\", \"!=\", \"=~\", \"!~\", \",\", \"or\", \"}\"");

    lex.next();
    lfe->value = parseStringExpr();
    return lfe;
}

void Parser::parseWindowAndStep(DurationExprPtr & window, DurationExprPtr & step, bool & inherit_step)
{
    if (lex.token != "[")
        throwSyntax("windowAndStep: unexpected token " + quote(lex.token) + "; want \"[\"");
    lex.next();
    if (!lex.token.starts_with(":"))
    {
        if (lex.token == "$__interval")
        {
            /// Skip $__interval, since it must be treated as missing lookbehind window,
            /// e.g. rate(m[$__interval]) must be equivalent to rate(m).
            /// In this case VictoriaMetrics automatically adjusts the lookbehind window to the interval between samples.
            lex.next();
        }
        else
            window = parsePositiveDuration();
    }
    inherit_step = false;
    if (lex.token.starts_with(":"))
    {
        /// Parse step
        lex.token = lex.token.substr(1);
        if (lex.token.empty())
        {
            lex.next();
            if (lex.token == "]")
                inherit_step = true;
        }
        if (lex.token != "]")
            step = parsePositiveDuration();
    }
    if (lex.token != "]")
        throwSyntax("windowAndStep: unexpected token " + quote(lex.token) + "; want \"]\"");
    lex.next();
}

ExprPtr Parser::parseAtExpr()
{
    if (lex.token != "@")
        throwSyntax("unexpected token " + quote(lex.token) + "; want \"@\"");
    lex.next();
    return parseSingleExprWithoutRollupSuffix();
}

DurationExprPtr Parser::parseOffset()
{
    if (!isOffset(lex.token))
        throwSyntax("offset: unexpected token " + quote(lex.token) + "; want \"offset\"");
    lex.next();
    return parseDuration();
}

DurationExprPtr Parser::parseDuration()
{
    bool is_negative = lex.token == "-";
    if (is_negative)
        lex.next();
    DurationExprPtr de = parsePositiveDuration();
    if (is_negative)
        de->s = "-" + de->s;
    return de;
}

DurationExprPtr Parser::parsePositiveDuration()
{
    std::string_view s = lex.token;
    if (isIdentPrefix(s))
    {
        size_t n = s.find(':');
        if (n != std::string_view::npos)
        {
            lex.pushBack(s.substr(0, n), s.substr(n));
            s = s.substr(0, n);
        }
        lex.next();
        auto de = std::make_shared<DurationExpr>();
        de->s = String(s);
        de->needs_parsing = true;
        return de;
    }
    if (isPositiveDuration(s))
        lex.next();
    else
    {
        if (!isPositiveNumberPrefix(s))
            throwSyntax("duration: unexpected token " + quote(s) + "; want valid duration");
        /// Verify the duration in seconds without explicit suffix.
        parsePositiveNumberExpr();
    }
    /// Verify duration value.
    if (s == "$__interval")
        s = "1i";
    return newDurationExpr(s);
}

/// `parseIdentExpr`: parses expressions starting with `ident` token.
ExprPtr Parser::parseIdentExpr()
{
    /// Look into the next-next token in order to determine how to parse the current expression.
    lex.next();
    if (isEOF(lex.token) || isOffset(lex.token))
    {
        lex.prev();
        return parseMetricExpr();
    }
    if (isIdentPrefix(lex.token))
    {
        lex.prev();
        if (isAggrFunc(lex.token))
            return parseAggrFuncExpr();
        return parseMetricExpr();
    }
    if (isBinaryOp(lex.token))
    {
        lex.prev();
        return parseMetricExpr();
    }
    if (lex.token == "(")
    {
        lex.prev();
        if (isAggrFunc(lex.token))
            return parseAggrFuncExpr();
        return parseFuncExpr();
    }
    if (lex.token == "{" || lex.token == "[" || lex.token == ")" || lex.token == "," || lex.token == "@")
    {
        lex.prev();
        return parseMetricExpr();
    }
    throwSyntax("identExpr: unexpected token " + quote(lex.token) + "; want \"(\", \"{\", \"[\", \")\", \",\" or \"@\"");
}

std::shared_ptr<MetricExpr> Parser::parseMetricExpr()
{
    LabelFilterExprPtr mf;
    auto me = std::make_shared<MetricExpr>();
    if (isIdentPrefix(lex.token))
    {
        mf = std::make_shared<LabelFilterExpr>();
        mf->label = "__name__";
        mf->value = std::make_shared<StringExpr>();
        mf->value->tokens.push_back(quote(unescapeIdent(lex.token)));
        lex.next();
        if (lex.token != "{")
        {
            me->unexpanded_label_filterss.push_back({mf});
            return me;
        }
    }
    auto lfess = parseLabelFilterss(mf);
    for (auto & lfes : lfess)
        me->unexpanded_label_filterss.push_back(std::move(lfes));
    return me;
}

ExprPtr Parser::parseRollupExpr(ExprPtr arg)
{
    auto re = std::make_shared<RollupExpr>();
    re->expr = std::move(arg);
    if (lex.token == "[")
    {
        parseWindowAndStep(re->window, re->step, re->inherit_step);
        if (!isOffset(lex.token) && lex.token != "@")
            return re;
    }
    if (lex.token == "@")
        re->at = parseAtExpr();
    if (isOffset(lex.token))
        re->offset = parseOffset();
    if (lex.token == "@")
    {
        if (re->at != nullptr)
            throwSyntax("duplicate `@` token");
        re->at = parseAtExpr();
    }
    return re;
}

ExprPtr parseInternal(std::string_view s)
{
    /// Go prefixes the errors here with "cannot find the first token" and suffixes them with the unparsed data;
    /// error text is best effort, so they are passed on as they are.
    Parser p(s);
    p.lex.next();
    ExprPtr e = p.parseExpr();
    if (!isEOF(p.lex.token))
        throwSyntax("unparsed data left: " + quote(p.lex.context()));
    return e;
}

WithArgExprPtr mustParseWithArgExpr(std::string_view s)
{
    Parser p(s);
    p.lex.next();
    return p.parseWithArgExpr();
}

const WithArgs & getDefaultWithArgExprs()
{
    static const WithArgs default_with_arg_exprs = []
    {
        const std::string_view templates[] = {
            /// ru - resource utilization
            "ru(freev, maxv) = clamp_min(maxv - clamp_min(freev, 0), 0) / clamp_min(maxv, 0) * 100",
            /// ttf - time till the resource runs out
            "ttf(freev) = smooth_exponential("
            "clamp_max(clamp_max(-freev, 0) / clamp_max(deriv_fast(freev), 0), 365*24*3600), "
            "clamp_max(step()/300, 1))",
            "range_median(q) = range_quantile(0.5, q)",
            R"(alias(q, name) = label_set(q, "__name__", name))",
        };
        WithArgs was;
        for (std::string_view s : templates)
            was.push_back(mustParseWithArgExpr(s));
        checkDuplicateWithArgNames(was);
        return was;
    }();
    return default_with_arg_exprs;
}

WithArgExpr * getWithArgExpr(const WithArgs & was, std::string_view name)
{
    /// Scan backwards, since certain expressions may override previously defined expressions
    for (size_t i = was.size(); i > 0; --i)
        if (was[i - 1]->name == name)
            return was[i - 1].get();
    return nullptr;
}

std::shared_ptr<MetricExpr> newMetricExpr(const String & name)
{
    auto me = std::make_shared<MetricExpr>();
    LabelFilter lf;
    lf.label = "__name__";
    lf.value = name;
    me->label_filterss.push_back({lf});
    return me;
}

LabelFilters prependMetricNameFilter(const LabelFilters & lfs, const String & metric_name)
{
    LabelFilter lf;
    lf.label = "__name__";
    lf.value = metric_name;
    LabelFilters res;
    res.reserve(lfs.size() + 1);
    res.push_back(std::move(lf));
    res.insert(res.end(), lfs.begin(), lfs.end());
    return res;
}

void checkAndPrependMetricNameFilter(LabelFilters & lfs, String & metric_name, const String & new_metric_name)
{
    if (!metric_name.empty() && metric_name != new_metric_name)
        throwSyntax("parse error: metric name must not be set twice: " + quote(metric_name) + " or " + quote(new_metric_name));
    lfs = prependMetricNameFilter(lfs, new_metric_name);
    metric_name = new_metric_name;
}

LabelFilters removeDuplicateLabelFilters(const LabelFilters & lfs)
{
    std::unordered_set<String> lfsm;
    LabelFilters lfs_new;
    for (const auto & lf : lfs)
    {
        if (lfsm.insert(lf.toString()).second)
            lfs_new.push_back(lf);
    }
    return lfs_new;
}

/// `labelFilterExpr.toLabelFilter`.
LabelFilter toLabelFilter(const LabelFilterExpr & lfe)
{
    if (lfe.value == nullptr || !lfe.value->tokens.empty())
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: lfe.Value must be already expanded");

    LabelFilter lf;
    lf.label = lfe.label;
    lf.value = lfe.value->s;
    lf.is_regexp = lfe.is_regexp;
    lf.is_negative = lfe.is_negative;
    if (!lf.is_regexp)
        return lf;

    /// Verify regexp.
    if (String error = checkRegexpAnchored(lf.value); !error.empty())
        throwSyntax("invalid regexp in " + lf.label + "=" + quote(lf.value) + ": " + error);
    return lf;
}

ExprPtr expandWithExpr(const WithArgs & was, const ExprPtr & e);

ExprPtr expandWithExprExt(const WithArgs & was, const WithArgExpr & wa, const std::vector<ExprPtr> * args)
{
    size_t args_size = args ? args->size() : 0;
    if (wa.args.size() != args_size)
    {
        if (args == nullptr)
        {
            /// This case is possible if metric name clashes with one of the WITH template name.
            /// In this case just return MetricExpr with the wa.Name name.
            return newMetricExpr(wa.name);
        }
        throwSyntax("invalid number of args for " + quote(wa.name) + "; got " + std::to_string(args_size) + "; want "
            + std::to_string(wa.args.size()));
    }
    WithArgs was_new;
    was_new.reserve(was.size() + args_size);
    for (const auto & wa_tmp : was)
    {
        if (wa_tmp.get() == &wa)
            break;
        was_new.push_back(wa_tmp);
    }
    for (size_t i = 0; i < args_size; ++i)
    {
        auto arg = std::make_shared<WithArgExpr>();
        arg->name = wa.args[i];
        arg->expr = (*args)[i];
        was_new.push_back(std::move(arg));
    }
    return expandWithExpr(was_new, wa.expr);
}

std::vector<ExprPtr> expandWithArgs(const WithArgs & was, const std::vector<ExprPtr> & args)
{
    std::vector<ExprPtr> dst_args;
    dst_args.reserve(args.size());
    for (const auto & arg : args)
        dst_args.push_back(expandWithExpr(was, arg));
    return dst_args;
}

DurationExprPtr expandDuration(const WithArgs & was, const DurationExprPtr & d)
{
    if (d == nullptr)
        return nullptr;
    if (!d->needs_parsing)
        return d;
    const WithArgExpr * wa = getWithArgExpr(was, d->s);
    if (wa == nullptr)
        throwSyntax("cannot find WITH template for " + quote(d->s));
    std::vector<ExprPtr> no_args;
    ExprPtr e = expandWithExprExt(was, *wa, &no_args);
    if (auto de = std::dynamic_pointer_cast<DurationExpr>(e))
    {
        if (de->needs_parsing)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: DurationExpr {} must be already parsed", quote(de->s));
        return de;
    }
    if (const auto * ne = e->as<NumberExpr>())
    {
        /// Convert number of seconds to DurationExpr
        return newDurationExpr(ne->s);
    }
    throwSyntax("unexpected value for WITH template " + quote(d->s) + "; got " + e->toString() + "; want duration");
}

std::vector<String> expandModifierArgs(const WithArgs & was, const std::vector<String> & args)
{
    if (args.empty())
        return {};
    std::vector<String> dst_args;
    dst_args.reserve(args.size());
    for (const auto & arg : args)
    {
        const WithArgExpr * wa = getWithArgExpr(was, arg);
        if (wa == nullptr)
        {
            /// Leave the arg as is.
            dst_args.push_back(arg);
            continue;
        }
        if (!wa->args.empty())
        {
            /// Template funcs cannot be used inside modifier list. Leave the arg as is.
            dst_args.push_back(arg);
            continue;
        }
        if (const auto * me = wa->expr->as<MetricExpr>())
        {
            if (!me->isOnlyMetricName())
                throwSyntax("cannot use " + quote(me->toString()) + " instead of " + quote(arg) + " in " + formatStringSlice(args));
            dst_args.push_back(me->getMetricName());
            continue;
        }
        if (const auto * pe = wa->expr->as<ParensExpr>())
        {
            for (const auto & p_arg : pe->args)
            {
                const auto * pme = p_arg->as<MetricExpr>();
                if (!pme || !pme->isOnlyMetricName())
                    throwSyntax("cannot use " + quote(pe->toString()) + " instead of " + quote(arg) + " in " + formatStringSlice(args));
                dst_args.push_back(pme->getMetricName());
            }
            continue;
        }
        throwSyntax("cannot use " + quote(wa->expr->toString()) + " instead of " + quote(arg) + " in " + formatStringSlice(args));
    }

    /// Remove duplicate args from dst_args
    std::unordered_set<String> m;
    std::vector<String> filtered_args;
    for (auto & arg : dst_args)
        if (m.insert(arg).second)
            filtered_args.push_back(std::move(arg));
    return filtered_args;
}

ExprPtr expandMetricExpr(const WithArgs & was, const std::shared_ptr<MetricExpr> & me_orig)
{
    std::shared_ptr<MetricExpr> t = me_orig;
    if (!t->unexpanded_label_filterss.empty())
    {
        auto me = std::make_shared<MetricExpr>();

        /// Find out if all or-subclauses that specify a metric name agree on one.
        /// NB: cannot use a guard value because metric names can be any string
        String common_metric_name;
        bool have_common_metric = true;
        for (const auto & lfes : t->unexpanded_label_filterss)
        {
            String local_metric_name;
            LabelFilters lfs_new;
            for (const auto & lfe : lfes)
            {
                if (lfe->value == nullptr)
                {
                    /// Expand lfe.Label into lfs_new.
                    const WithArgExpr * wa = getWithArgExpr(was, lfe->label);
                    if (wa == nullptr)
                    {
                        /// A quoted label name without a value may be the metric name.
                        if (lfe->is_possible_metric_name)
                        {
                            checkAndPrependMetricNameFilter(lfs_new, local_metric_name, lfe->label);
                            continue;
                        }
                        throwSyntax("cannot find WITH template for " + quote(lfe->label) + " inside " + quote(t->toString()));
                    }
                    std::vector<ExprPtr> no_args;
                    ExprPtr e_new = expandWithExprExt(was, *wa, &no_args);
                    const auto * wme = e_new->as<MetricExpr>();
                    if (!wme || !wme->getMetricName().empty())
                        throwSyntax("WITH template " + quote(lfe->label) + " inside " + quote(t->toString()) + " must be {...}; got "
                            + quote(e_new->toString()));
                    if (!wme->unexpanded_label_filterss.empty())
                        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: wme.labelFilterss must be empty after WITH template expansion");
                    const auto & lfss_src = wme->label_filterss;
                    if (lfss_src.size() > 1)
                        throwSyntax("WITH template " + quote(lfe->label) + " at " + quote(t->toString()) + " must be {...} without 'or'; got "
                            + wme->toString());
                    if (lfss_src.size() == 1)
                        lfs_new.insert(lfs_new.end(), lfss_src[0].begin(), lfss_src[0].end());
                    continue;
                }
                /// convert lfe to LabelFilter.
                ExprPtr se = expandWithExpr(was, lfe->value);
                LabelFilterExpr lfe_new;
                lfe_new.label = lfe->label;
                lfe_new.value = std::dynamic_pointer_cast<StringExpr>(se);
                if (!lfe_new.value)
                    throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: the value of a label filter must expand to a string");
                lfe_new.is_negative = lfe->is_negative;
                lfe_new.is_regexp = lfe->is_regexp;
                LabelFilter lf = toLabelFilter(lfe_new);
                if (lf.isMetricNameFilter())
                    checkAndPrependMetricNameFilter(lfs_new, local_metric_name, lf.value);
                else
                    lfs_new.push_back(std::move(lf));
            }
            if (have_common_metric && !local_metric_name.empty())
            {
                if (common_metric_name.empty())
                    common_metric_name = local_metric_name;
                else if (common_metric_name != local_metric_name)
                    have_common_metric = false;
            }
            me->label_filterss.push_back(removeDuplicateLabelFilters(lfs_new));
        }
        /// If all or-subclauses that specify a metric name agree on one, prepend it to clauses
        /// where __name__ is missing entirely (including regexes and negatives)
        if (have_common_metric && !common_metric_name.empty())
        {
            for (auto & lfs : me->label_filterss)
            {
                bool have_name_clause = false;
                for (const auto & lf : lfs)
                {
                    if (lf.label == "__name__")
                    {
                        have_name_clause = true;
                        break;
                    }
                }
                if (!have_name_clause)
                    lfs = prependMetricNameFilter(lfs, common_metric_name);
            }
        }
        t = me;
    }
    String metric_name = t->getMetricName();
    if (metric_name.empty())
        return t;
    const WithArgExpr * wa = getWithArgExpr(was, metric_name);
    if (wa == nullptr)
        return t;
    ExprPtr e_new = expandWithExprExt(was, *wa, nullptr);
    std::shared_ptr<MetricExpr> wme;
    auto re = std::dynamic_pointer_cast<RollupExpr>(e_new);
    if (re)
        wme = std::dynamic_pointer_cast<MetricExpr>(re->expr);
    else
        wme = std::dynamic_pointer_cast<MetricExpr>(e_new);
    if (!wme)
    {
        if (t->isOnlyMetricName())
            return e_new;
        throwSyntax("cannot expand " + quote(t->toString()) + " to non-metric expression " + quote(e_new->toString()));
    }
    if (!wme->unexpanded_label_filterss.empty())
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: wme.labelFilterss must be empty after WITH templates expansion");
    const auto & lfss_src = wme->label_filterss;
    std::vector<LabelFilters> lfss_new;
    if (lfss_src.size() != 1)
    {
        /// template_name{filters} where template_name is {... or ...}
        if (t->isOnlyMetricName())
        {
            /// {filters} is empty. Return {... or ...}
            return e_new;
        }
        if (t->label_filterss.size() != 1)
        {
            /// {filters} contain {... or ...}. It cannot be merged with {... or ...}
            throwSyntax(quote(metric_name) + " mustn't contain 'or' filters; got " + wme->toString());
        }
        /// {filters} doesn't contain `or`. Merge it with {... or ...} into {...,filters or ...,filters}
        for (const auto & lfs : lfss_src)
        {
            LabelFilters lfs_new = lfs;
            lfs_new.insert(lfs_new.end(), t->label_filterss[0].begin() + 1, t->label_filterss[0].end());
            lfss_new.push_back(removeDuplicateLabelFilters(lfs_new));
        }
    }
    else
    {
        /// template_name{... or ...} where template_name is an ordinary {filters} without 'or'.
        /// Merge it into {filters,... or filters,...}
        for (const auto & lfs : t->label_filterss)
        {
            LabelFilters lfs_new = lfss_src[0];
            lfs_new.insert(lfs_new.end(), lfs.begin() + 1, lfs.end());
            lfss_new.push_back(removeDuplicateLabelFilters(lfs_new));
        }
    }
    auto me = std::make_shared<MetricExpr>();
    me->label_filterss = std::move(lfss_new);
    if (re == nullptr)
        return me;
    auto re_new = std::make_shared<RollupExpr>(*re);
    re_new->expr = me;
    return re_new;
}

ExprPtr expandWithExpr(const WithArgs & was, const ExprPtr & e)
{
    checkStackSize();
    switch (e->getType())
    {
        case ExprType::BinaryOp:
        {
            const auto & t = static_cast<const BinaryOpExpr &>(*e);
            ExprPtr left = expandWithExpr(was, t.left);
            ExprPtr right = expandWithExpr(was, t.right);
            auto group_modifier_args = expandModifierArgs(was, t.group_modifier.args);
            auto join_modifier_args = expandModifierArgs(was, t.join_modifier.args);
            StringExprPtr join_modifier_prefix;
            if (t.join_modifier_prefix)
            {
                ExprPtr jmp = expandWithExpr(was, t.join_modifier_prefix);
                join_modifier_prefix = std::dynamic_pointer_cast<StringExpr>(jmp);
                if (!join_modifier_prefix)
                    throwSyntax("unexpected prefix for " + t.join_modifier.toString() + "; want quoted string; got " + jmp->toString());
            }
            if (t.op == "+")
            {
                const auto * lse = left->as<StringExpr>();
                const auto * rse = right->as<StringExpr>();
                if (lse && rse)
                    return std::make_shared<StringExpr>(lse->s + rse->s);
            }
            auto be = std::make_shared<BinaryOpExpr>(t);
            be->left = left;
            be->right = right;
            be->group_modifier.args = std::move(group_modifier_args);
            be->join_modifier.args = std::move(join_modifier_args);
            be->join_modifier_prefix = join_modifier_prefix;
            return std::make_shared<ParensExpr>(std::vector<ExprPtr>{be});
        }
        case ExprType::Func:
        {
            const auto & t = static_cast<const FuncExpr &>(*e);
            auto args = expandWithArgs(was, t.args);
            if (const WithArgExpr * wa = getWithArgExpr(was, t.name))
                return expandWithExprExt(was, *wa, &args);
            auto fe = std::make_shared<FuncExpr>(t);
            fe->args = std::move(args);
            return fe;
        }
        case ExprType::AggrFunc:
        {
            const auto & t = static_cast<const AggrFuncExpr &>(*e);
            auto args = expandWithArgs(was, t.args);
            if (const WithArgExpr * wa = getWithArgExpr(was, t.name))
                return expandWithExprExt(was, *wa, &args);
            auto modifier_args = expandModifierArgs(was, t.modifier.args);
            auto ae = std::make_shared<AggrFuncExpr>(t);
            ae->args = std::move(args);
            ae->modifier.args = std::move(modifier_args);
            return ae;
        }
        case ExprType::Parens:
        {
            const auto & t = static_cast<const ParensExpr &>(*e);
            return std::make_shared<ParensExpr>(expandWithArgs(was, t.args));
        }
        case ExprType::String:
        {
            const auto & t = static_cast<const StringExpr &>(*e);
            if (!t.s.empty())
            {
                /// Already expanded.
                return e;
            }
            String b;
            for (const auto & token : t.tokens)
            {
                if (isStringPrefix(token))
                {
                    b += extractStringValue(token);
                    continue;
                }
                const WithArgExpr * wa = getWithArgExpr(was, token);
                if (wa == nullptr)
                    throwSyntax("missing " + quote(token) + " value inside StringExpr");
                ExprPtr e_new = expandWithExprExt(was, *wa, nullptr);
                const auto * se_src = e_new->as<StringExpr>();
                if (!se_src)
                    throwSyntax(quote(token) + " must be string expression; got " + quote(e_new->toString()));
                if (!se_src->tokens.empty())
                    throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: seSrc.tokens must be empty");
                b += se_src->s;
            }
            return std::make_shared<StringExpr>(std::move(b));
        }
        case ExprType::Rollup:
        {
            const auto & t = static_cast<const RollupExpr &>(*e);
            ExprPtr e_new = expandWithExpr(was, t.expr);
            auto re = std::make_shared<RollupExpr>(t);
            re->expr = e_new;
            re->window = expandDuration(was, re->window);
            re->step = expandDuration(was, re->step);
            re->offset = expandDuration(was, re->offset);
            if (t.at != nullptr)
                re->at = expandWithExpr(was, t.at);
            return re;
        }
        case ExprType::With:
        {
            const auto & t = static_cast<const WithExpr &>(*e);
            WithArgs was_new;
            was_new.reserve(was.size() + t.was.size());
            was_new.insert(was_new.end(), was.begin(), was.end());
            was_new.insert(was_new.end(), t.was.begin(), t.was.end());
            return expandWithExpr(was_new, t.expr);
        }
        case ExprType::Metric:
            return expandMetricExpr(was, std::static_pointer_cast<MetricExpr>(e));
        default:
            return e;
    }
}

/// `removeParensExpr`: removes `parensExpr` for the `(Expr)` case.
ExprPtr removeParensExpr(const ExprPtr & e)
{
    checkStackSize();
    switch (e->getType())
    {
        case ExprType::Rollup:
        {
            auto & t = static_cast<RollupExpr &>(*e);
            t.expr = removeParensExpr(t.expr);
            if (t.at != nullptr)
                t.at = removeParensExpr(t.at);
            return e;
        }
        case ExprType::BinaryOp:
        {
            auto & t = static_cast<BinaryOpExpr &>(*e);
            t.left = removeParensExpr(t.left);
            t.right = removeParensExpr(t.right);
            return e;
        }
        case ExprType::AggrFunc:
        {
            auto & t = static_cast<AggrFuncExpr &>(*e);
            for (auto & arg : t.args)
                arg = removeParensExpr(arg);
            return e;
        }
        case ExprType::Func:
        {
            auto & t = static_cast<FuncExpr &>(*e);
            for (auto & arg : t.args)
                arg = removeParensExpr(arg);
            return e;
        }
        case ExprType::Parens:
        {
            auto & t = static_cast<ParensExpr &>(*e);
            for (auto & arg : t.args)
                arg = removeParensExpr(arg);
            if (t.args.size() == 1)
                return t.args[0];
            /// Treat parensExpr as a function with empty name, i.e. union()
            auto fe = std::make_shared<FuncExpr>();
            fe->args = t.args;
            return fe;
        }
        case ExprType::With:
        {
            auto & t = static_cast<WithExpr &>(*e);
            for (auto & arg : t.was)
                arg->expr = removeParensExpr(arg->expr);
            t.expr = removeParensExpr(t.expr);
            return e;
        }
        default:
            return e;
    }
}

ExprPtr simplifyConstants(const ExprPtr & e, bool use_fma);

ExprPtr simplifyConstantsInBinaryExpr(const std::shared_ptr<BinaryOpExpr> & be, bool use_fma)
{
    be->left = simplifyConstants(be->left, use_fma);
    be->right = simplifyConstants(be->right, use_fma);

    const auto * lne = be->left->as<NumberExpr>();
    const auto * rne = be->right->as<NumberExpr>();
    if (lne && rne)
        return std::make_shared<NumberExpr>(binaryOpEvalNumber(be->op, lne->n, rne->n, be->bool_modifier, use_fma));

    /// Check whether both operands are string literals.
    const auto * lse = be->left->as<StringExpr>();
    const auto * rse = be->right->as<StringExpr>();
    if (!lse || !rse)
        return be;
    if (be->op == "+")
    {
        /// convert "foo" + "bar" to "foobar".
        return std::make_shared<StringExpr>(lse->s + rse->s);
    }
    if (!isBinaryOpCmp(be->op))
        return be;
    /// Perform string comparisons.
    bool ok;
    if (be->op == "==")
        ok = lse->s == rse->s;
    else if (be->op == "!=")
        ok = lse->s != rse->s;
    else if (be->op == ">")
        ok = lse->s > rse->s;
    else if (be->op == "<")
        ok = lse->s < rse->s;
    else if (be->op == ">=")
        ok = lse->s >= rse->s;
    else
        ok = lse->s <= rse->s;
    Float64 n = ok ? 1 : 0;
    if (!be->bool_modifier && n == 0)
        n = GoCompat::nan();
    return std::make_shared<NumberExpr>(n);
}

ExprPtr simplifyConstants(const ExprPtr & e, bool use_fma)
{
    checkStackSize();
    switch (e->getType())
    {
        case ExprType::With:
            throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: withExpr shouldn't be passed to simplifyConstants");
        case ExprType::Parens:
            throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: parensExpr shouldn't be passed to simplifyConstants");
        case ExprType::Rollup:
        {
            auto & t = static_cast<RollupExpr &>(*e);
            t.expr = simplifyConstants(t.expr, use_fma);
            if (t.at != nullptr)
                t.at = simplifyConstants(t.at, use_fma);
            return e;
        }
        case ExprType::AggrFunc:
        {
            auto & t = static_cast<AggrFuncExpr &>(*e);
            for (auto & arg : t.args)
                arg = simplifyConstants(arg, use_fma);
            return e;
        }
        case ExprType::Func:
        {
            auto & t = static_cast<FuncExpr &>(*e);
            for (auto & arg : t.args)
                arg = simplifyConstants(arg, use_fma);
            return e;
        }
        case ExprType::BinaryOp:
            return simplifyConstantsInBinaryExpr(std::static_pointer_cast<BinaryOpExpr>(e), use_fma);
        default:
            return e;
    }
}

void checkSupportedFunctions(Expr & e)
{
    String error;
    visitAll(e, [&](Expr & expr)
    {
        if (!error.empty())
            return;
        const auto * fe = expr.as<FuncExpr>();
        if (!fe)
            return;
        if (!isSupportedFunction(fe->name))
            error = "unsupported function " + quote(fe->name);
    });
    if (!error.empty())
        throwSyntax(error);
}

}


ExprPtr parse(std::string_view s, bool use_fma)
{
    ExprPtr e = parseInternal(s);

    /// Expand `WITH` expressions.
    const WithArgs & was = getDefaultWithArgExprs();
    e = expandWithExpr(was, e);
    e = removeParensExpr(e);
    e = simplifyConstants(e, use_fma);
    checkSupportedFunctions(*e);
    return e;
}

}

}
