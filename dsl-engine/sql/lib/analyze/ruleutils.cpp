// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// M3 Q7 (docs/sql-stored-queries-design.md): a query's text in PostgreSQL's ruleutils
// layout (get_query_def at PRETTYFLAG_INDENT, pg_get_viewdef(oid)'s), from its AST and
// the record of its binding (its names' ranges, its expressions' types and coercions).
// The names of functions follow ruleutils.c's: get_query_def, get_target_list,
// get_from_clause, appendContextKeyword, get_rule_expr, get_const_expr.

#include "internal.hpp"
#include "l3.hpp"
#include "../ir/chains.hpp"

#include <memoria/sql/errors.hpp>

#include <cstring>
#include <format>
#include <functional>
#include <set>

namespace memoria::sql {

using namespace ast;

namespace {

constexpr int IndentStd = 8;    // PRETTYINDENT_STD
constexpr int IndentJoin = 4;   // PRETTYINDENT_JOIN
constexpr int IndentVar = 4;    // PRETTYINDENT_VAR
constexpr int IndentLimit = 40; // PRETTYINDENT_LIMIT

// quote_identifier: quoted unless lower-case plain and no keyword but an unreserved one.
// PostgreSQL's keywords of the other categories (col_name, type_func_name, reserved:
// kwlist.h), as it quotes them, ours added.
std::string quote_ident(std::string_view name)
{
    static const std::set<std::string_view, std::less<>> reserved = [] {
        std::set<std::string_view, std::less<>> r = {
            "between", "bigint", "bit", "boolean", "char", "character", "coalesce", "dec", "decimal", "exists", "extract", "float",
            "greatest", "grouping", "inout", "int", "integer", "interval", "json", "json_array", "json_arrayagg", "json_exists",
            "json_object", "json_objectagg", "json_query", "json_scalar", "json_serialize", "json_table", "json_value", "least",
            "merge_action", "national", "nchar", "none", "normalize", "nullif", "numeric", "out", "overlay", "position", "precision",
            "real", "row", "setof", "smallint", "substring", "time", "timestamp", "treat", "trim", "values", "varchar",
            "xmlattributes", "xmlconcat", "xmlelement", "xmlexists", "xmlforest", "xmlnamespaces", "xmlparse", "xmlpi", "xmlroot",
            "xmlserialize", "xmltable",
            "authorization", "binary", "collation", "concurrently", "cross", "current_schema", "freeze", "full", "ilike", "inner",
            "is", "isnull", "join", "left", "like", "natural", "notnull", "outer", "overlaps", "right", "similar", "tablesample",
            "verbose",
            "all", "analyse", "analyze", "and", "any", "array", "as", "asc", "asymmetric", "both", "case", "cast", "check",
            "collate", "column", "constraint", "create", "current_catalog", "current_date", "current_role", "current_time",
            "current_timestamp", "current_user", "default", "deferrable", "desc", "distinct", "do", "else", "end", "except", "false",
            "fetch", "for", "foreign", "from", "grant", "group", "having", "in", "initially", "intersect", "into", "lateral",
            "leading", "limit", "localtime", "localtimestamp", "not", "null", "offset", "on", "only", "or", "order", "placing",
            "primary", "references", "returning", "select", "session_user", "some", "symmetric", "system_user", "table", "then",
            "to", "trailing", "true", "union", "unique", "user", "using", "variadic", "when", "where", "window", "with"};
        for (const auto& k: sql_keywords()) {
            if (k.catcode != 'U') r.insert(k.word);
        }
        return r;
    }();
    std::string r = sql_ident(name);
    if (r.size() == name.size() && reserved.contains(name)) return "\"" + r + "\"";
    return r;
}

std::string quote_literal(std::string_view s)
{
    std::string r = "'";
    for (char c: s) r += c == '\'' ? std::string("''") : std::string(1, c);
    return r + "'";
}

std::string last_part(std::string_view name)
{
    const size_t d = name.rfind('.');
    return std::string(d == std::string_view::npos ? name : name.substr(d + 1));
}

Unexpected not_printed(std::string_view what)
{
    return sql_error("0A000", std::format("{} is not printed in ruleutils' layout (Q7)", what));
}

class RulePrinter {
public:
    RulePrinter(const Resolutions& rec, const RuleOptions& o): rec_(rec), o_(o) {}

    Expected<std::string> top(QueryRef q, const std::vector<std::string>* names)
    {
        std::string out;
        buf_ = &out;
        LOGOS_TRY_VOID(query_def(q, names, o_.col_names_visible, o_.start_indent));
        return out;
    }

    Expected<std::string> top_expr(ExprRef e)
    {
        std::string out;
        buf_ = &out;
        indent_ = 0;
        Level lv;
        lv.varprefix = o_.prefix;
        levels_.push_back(lv);
        LOGOS_TRY_VOID(expr(e, false));
        levels_.pop_back();
        return out;
    }

private:
    struct Level {
        const void* q{};   // the query's id()
        bool varprefix{};
        std::vector<std::string> names;   // the ranges' names of this level and those above
        std::set<const void*> ranges;     // this level's FROM items
    };

    const Resolutions& rec_;
    const RuleOptions& o_;
    std::string* buf_{};
    int indent_{};
    std::vector<Level> levels_;
    std::unordered_map<const void*, std::string> refname_;
    const void* insert_source_{};   // an INSERT's query (its id())

    void put(std::string_view s) { *buf_ += s; }

    // ---- PRETTYFLAG_PAREN (pg_get_viewdef(oid, true)). A node prints no parentheses of
    // its own (ruleutils' `if (!PRETTY_PAREN(context))`); where get_rule_expr_paren prints
    // an operand, the operand gets them unless isSimpleNode finds it needs none. The node
    // an expression prints as, in isSimpleNode's terms:
    struct PNode {
        enum K : uint8_t { simple, op, boolexpr, test, cast, field, other };
        K k = simple;
        char opc = 0;               // op: its operator of one character (get_simple_binary_op_name), else 0
        char boolop = 0;            // boolexpr: 'a' AND, 'o' OR, 'n' NOT
        ExprRef arg{};  // cast (RelabelType, CoerceViaIO): what it casts; simple as that is
    };

    static PNode pn(PNode::K k, char op = 0) { return PNode{k, k == PNode::op ? op : char(0), k == PNode::boolexpr ? op : char(0), {}}; }

    // isSimpleNode(node, parentNode); `first`: the parent's first operand. A parent here is
    // what calls get_rule_expr_paren: an operator, AND/OR/NOT, a test (IS ..., IS DISTINCT
    // FROM), a cast (a FuncExpr's of a cast or of SQL's syntax, a RelabelType), another
    // (ScalarArrayOpExpr, CollateExpr).
    bool is_simple(const PNode& n, const PNode& parent, bool first) const
    {
        auto basic = [](char c) { return c != 0 && std::strchr("+-*/%", c) != nullptr; };
        switch (n.k) {
            case PNode::simple: return true;
            case PNode::field: return parent.k != PNode::field;
            case PNode::cast: return !n.arg || is_simple(node_of(n.arg), pn(PNode::cast), true);
            case PNode::op:
                if (parent.k == PNode::op) {
                    if (!basic(n.opc) || !basic(parent.opc)) return false;
                    const bool hi = std::strchr("*/%", n.opc), phi = std::strchr("*/%", parent.opc);
                    if (hi && !phi) return true;    // binds tighter than its parent
                    if (!hi && phi) return false;
                    return first;                   // (a - b) - c, not a - (b - c)
                }
                return parent.k == PNode::boolexpr;
            case PNode::test: return parent.k == PNode::boolexpr;
            case PNode::boolexpr:
                if (parent.k != PNode::boolexpr) return false;
                if (n.boolop == 'n' || n.boolop == 'a') return parent.boolop == 'a' || parent.boolop == 'o';
                return parent.boolop == 'o';
            case PNode::other: return false;
        }
        return false;
    }

    // The node expr(e) prints.
    PNode node_of(ExprRef e) const
    {
        switch (e.kind()) {
            case EK::unary: return e.op() == "not" ? pn(PNode::boolexpr, 'n') : pn(PNode::op, 0);
            case EK::binary:
                if (e.op() == "and" || e.op() == "or") return pn(PNode::boolexpr, e.op() == "and" ? 'a' : 'o');
                if (e.args().size() == 2 && e.args()[0] && e.args()[1] && e.args()[0].kind() == EK::row && e.args()[1].kind() == EK::row &&
                    e.args()[0].args().size() == e.args()[1].args().size()) {
                    if (e.op() != "=" && e.op() != "<>") return pn(PNode::other);   // RowCompareExpr
                    if (e.args()[0].args().size() > 1) return pn(PNode::boolexpr, e.op() == "=" ? 'a' : 'o');
                }
                return pn(PNode::op, e.op().size() == 1 ? e.op()[0] : char(0));
            case EK::cast: {
                if (e.args().empty() || !e.args()[0]) return pn(PNode::simple);
                ExprRef x = e.args()[0];
                const auto t = type_of(e);
                if (x.kind() == EK::literal && (x.lit() == Lit::string || x.lit() == Lit::null)) return pn(PNode::simple);   // a Const
                if (auto own = type_of(x); t && own && own->id == t->id && own->mod == t->mod && own->elem == t->elem) return node_of(x);
                if (x.kind() == EK::array && !x.query() && !x.args().empty() && t && t->id == TypeId::array) return pn(PNode::simple);
                if (function_cast(e)) return pn(PNode::simple);   // a FuncExpr
                PNode c = pn(PNode::cast);
                c.arg = x;
                return c;
            }
            case EK::is:
                if (e.op() == "distinct" && e.negated()) return pn(PNode::boolexpr, 'n');
                return pn(PNode::test);
            case EK::between: return pn(PNode::boolexpr, e.negated() ? 'o' : 'a');
            case EK::in_list: case EK::any_array: case EK::collate: return pn(PNode::other);
            case EK::like: return pn(PNode::op, 0);
            case EK::exists: case EK::in_query: return e.negated() ? pn(PNode::boolexpr, 'n') : pn(PNode::test);
            case EK::subquery: return pn(PNode::test);
            case EK::field: return pn(PNode::field);
            default: return pn(PNode::simple);
        }
    }

    // The node arg(e, bare) prints: an implicit cast shown, or the expression's.
    PNode arg_node(ExprRef e, bool bare) const
    {
        const auto to = coerced_to(e);
        const auto own = own_type(e);
        if (e.kind() == EK::literal && e.lit() == Lit::string && own && own->id == TypeId::varchar) return pn(PNode::simple);
        if (e.kind() == EK::literal && (e.lit() != Lit::integer && e.lit() != Lit::decimal)) return pn(PNode::simple);
        PNode c = pn(PNode::cast);
        c.arg = e;
        if (own && own->id == TypeId::varchar && (!to || to->id == TypeId::varchar)) return c;   // a RelabelType to text
        if (!bare && to && own && !(to->id == own->id && to->elem == own->elem && (to->mod == own->mod || to->mod < 0)) && own->id != TypeId::unknown) {
            auto io = [](TypeId t) { return t == TypeId::text || t == TypeId::varchar || t == TypeId::bpchar || t == TypeId::name; };
            return to->id != own->id && !io(to->id) && !io(own->id) ? pn(PNode::simple) : c;   // a FuncExpr, else a coercion
        }
        return node_of(e);
    }

    // A node's own parentheses.
    void open() { if (!o_.paren) put("("); }
    void close() { if (!o_.paren) put(")"); }

    // get_rule_expr_paren: operand i of `owner` (its implicit cast shown) under `parent`.
    Expected<void> operand(ExprRef owner, size_t i, const PNode& parent, bool bare = false)
    {
        if (i >= owner.args().size() || !owner.args()[i]) return sql_error("XX000", "an operand is missing");
        return operand_of(owner.args()[i], parent, i == 0, bare);
    }

    Expected<void> operand_of(ExprRef e, const PNode& parent, bool first, bool bare = false)
    {
        const bool p = o_.paren && !is_simple(arg_node(e, bare), parent, first);
        if (p) put("(");
        LOGOS_TRY_VOID(arg(e, bare));
        if (p) put(")");
        return {};
    }

    // get_coercion_expr's operand: (x)::type, x::type where x is simple.
    Expected<void> cast_operand(ExprRef x, const std::function<Expected<void> ()>& print)
    {
        const bool p = !o_.paren || !is_simple(node_of(x), pn(PNode::cast), true);
        if (p) put("(");
        LOGOS_TRY_VOID(print());
        if (p) put(")");
        return {};
    }

    // appendContextKeyword.
    void keyword(std::string_view s, int before, int after, int plus)
    {
        if (!o_.indent) {
            *buf_ += s;
            return;
        }
        indent_ += before;
        while (!buf_->empty() && buf_->back() == ' ') buf_->pop_back();
        *buf_ += '\n';
        int amount;
        if (indent_ < IndentLimit) {
            amount = std::max(indent_, 0) + plus;
        }
        else {
            amount = IndentLimit + (indent_ - IndentLimit) / (IndentStd / 2);
            amount %= IndentLimit;
            amount += plus;
        }
        buf_->append(size_t(amount), ' ');
        *buf_ += s;
        indent_ += after;
        if (indent_ < 0) indent_ = 0;
    }

    void remove_spaces()
    {
        while (!buf_->empty() && buf_->back() == ' ') buf_->pop_back();
    }

    // ---- names of ranges (set_rtable_names): unique among this level's and those above.

    std::string unique(std::string base)
    {
        auto taken = [&](const std::string& n) {
            for (const auto& lv: levels_) {
                if (std::ranges::find(lv.names, n) != lv.names.end()) return true;
            }
            return false;
        };
        if (!taken(base)) return base;
        for (int i = 1;; i++) {
            std::string n = std::format("{}_{}", base, i);
            if (!taken(n)) return n;
        }
    }

    void name_ranges(RangeRef t)
    {
        std::string base;
        switch (t.kind()) {
            case TableRef::K::table: base = !t.alias().empty() ? t.alias() : t.name(); break;
            case TableRef::K::subquery: base = !t.alias().empty() && t.alias() != "*subquery*" ? t.alias() : "unnamed_subquery"; break;
            case TableRef::K::function: base = !t.alias().empty() ? t.alias() : t.name(); break;
            case TableRef::K::program: base = "program"; break;
            case TableRef::K::join:
                if (t.left()) name_ranges(t.left());
                if (t.right()) name_ranges(t.right());
                if (t.alias().empty()) return;
                base = t.alias();
                break;
        }
        std::string n = unique(base);
        levels_.back().names.push_back(n);
        levels_.back().ranges.insert(t.id());
        refname_[t.id()] = std::move(n);
    }

    // The number of range table entries a FROM list makes (a join's own one too).
    static size_t rtes(RangeRef t)
    {
        if (t.kind() == TableRef::K::join) return 1 + (t.left() ? rtes(t.left()) : 0) + (t.right() ? rtes(t.right()) : 0);
        return 1;
    }

    // ---- queries

    // get_query_def: a level of its own, its indentation from `indent`.
    Expected<void> query_def(QueryRef q, const std::vector<std::string>* names, bool col_names_visible, int indent)
    {
        const int saved = indent_;
        indent_ = indent;
        Level lv;
        lv.q = q.id();
        size_t n = 0;
        for (const auto& t: q.from()) n += t ? rtes(t) : 0;
        lv.varprefix = !levels_.empty() || n != 1 || o_.prefix;
        levels_.push_back(std::move(lv));
        for (const auto& t: q.from()) {
            if (t) name_ranges(t);
        }
        auto r = select_query_def(q, names, col_names_visible);
        levels_.pop_back();
        indent_ = saved;
        return r;
    }

    Expected<void> select_query_def(QueryRef q, const std::vector<std::string>* names, bool col_names_visible)
    {
        LOGOS_TRY_VOID(with_clause(q));
        if (q.op() != SetOp::none) {
            LOGOS_TRY_VOID(setop_inner(q, names, col_names_visible));
        }
        else if (q.modify()) {
            return modify_query_def(q);
        }
        else if (q.is_values()) {
            // get_values_def, after get_basic_select_query's indentation.
            indent_ += IndentStd;
            if (o_.indent) put(" ");
            // S18: named otherwise than VALUES names them, a SELECT of them (get_simple_values_rte's).
            const size_t n = names && !q.values().empty() ? std::min(names->size(), q.values()[0].size()) : 0;
            bool own = false;
            for (size_t i = 0; i < n; i++) own = own || (*names)[i] != std::format("column{}", i + 1);
            for (size_t i = 0; own && i < n; i++) {
                put(i ? ", " : "SELECT ");
                if (i) keyword("", -IndentStd, IndentStd, IndentVar);
                const auto col = std::format("column{}", i + 1);
                put(col + ((*names)[i] == col ? std::string() : " AS " + quote_ident((*names)[i])));
            }
            if (own) {
                keyword(" FROM ", -IndentStd, IndentStd, 2);
                put("(");
            }
            LOGOS_TRY_VOID(values_def(q));
            if (own) put(") \"*VALUES*\"");
        }
        else if (q.from().size() == 1 && q.from()[0].kind() == TableRef::K::program) {
            // V-a: the program, its columns named where the view names them otherwise.
            const RangeRef t = q.from()[0];
            std::vector<std::string> own = t.program_cols().strings(), cols = names ? *names : t.col_aliases().strings();
            if (cols.size() <= own.size() && std::equal(cols.begin(), cols.end(), own.begin())) cols.clear();
            LOGOS_TRY(auto s, program_sql(t, cols, [](RangeRef x) {   // relation_name's schema
                const std::string schema(x.schema());
                return std::pair((schema == "public" && public_on_search_path()) || schema == "pg_catalog" ? std::string() : schema, std::string(x.name()));
            }));
            put(s);
        }
        else {
            LOGOS_TRY_VOID(basic_select(q, names, col_names_visible));
        }
        if (!q.order().empty()) {
            keyword(" ORDER BY ", -IndentStd, IndentStd, 1);
            for (size_t i = 0; i < q.order().size(); i++) {
                if (i) put(", ");
                LOGOS_TRY_VOID(sort_key(q, q.order()[i], q.op() != SetOp::none));
            }
        }
        if (q.offset()) {
            keyword(" OFFSET ", -IndentStd, IndentStd, 0);
            LOGOS_TRY_VOID(expr(q.offset(), false));
        }
        if (q.limit()) {
            if (q.with_ties()) {
                keyword(" FETCH FIRST ", -IndentStd, IndentStd, 0);
                put("(");
                LOGOS_TRY_VOID(expr(q.limit(), false));
                put(") ROWS WITH TIES");
            }
            else {
                keyword(" LIMIT ", -IndentStd, IndentStd, 0);
                if (q.limit().kind() == EK::literal && q.limit().lit() == Lit::null) put("ALL");
                else { LOGOS_TRY_VOID(expr(q.limit(), false)); }
            }
        }
        for (const RowLockRef l: q.locks()) {   // S20: a clause for each range locked
            keyword(" " + std::string(l.words()), -IndentStd, IndentStd, 0);
            const char* sep = " OF ";
            for (const LockNameRef n: l.of()) {
                std::string name(n.name());
                std::function<bool(RangeRef)> named = [&](RangeRef t) {
                    if (t.kind() == TableRef::K::join) return named(t.left()) || named(t.right());
                    if (!names_range(n, t)) return false;
                    if (auto it = refname_.find(t.id()); it != refname_.end()) name = it->second;
                    return true;
                };
                for (const auto& t: q.from()) {
                    if (named(t)) break;
                }
                put(sep + quote_ident(name));
                sep = ", ";
            }
            put(l.wait_words());
        }
        return {};
    }

    // get_values_def.
    Expected<void> values_def(QueryRef q)
    {
        put("VALUES ");
        for (size_t i = 0; i < q.values().size(); i++) {
            put(i ? ", (" : "(");
            for (size_t j = 0; j < q.values()[i].size(); j++) {
                if (!q.values()[i][j]) return sql_error("XX000", "a VALUES item is missing");
                if (j) put(",");
                LOGOS_TRY_VOID(expr(q.values()[i][j], false));
            }
            put(")");
        }
        return {};
    }

    // ---- S9c: get_insert_query_def, get_update_query_def, get_delete_query_def,
    // get_merge_query_def.

    // processIndirection, printSubscripts: a column's field or subscript assigned.
    Expected<void> subscript_of(ExprRef sub)
    {
        put("[");
        for (size_t i = 0; i < (sub.star() ? 2u : 1u); i++) {
            if (i) put(":");
            if (i < sub.args().size() && sub.args()[i]) { LOGOS_TRY_VOID(expr(sub.args()[i], false)); }
        }
        put("]");
        return {};
    }

    // An INSERT's column names.
    Expected<void> insert_columns(Assigns xs)
    {
        for (size_t i = 0; i < xs.size(); i++) {
            put((i ? ", " : "") + quote_ident(xs[i].name()));
            for (const TextRef f: xs[i].fields()) put("." + quote_ident(f));
            for (const ExprRef b: xs[i].subs()) { LOGOS_TRY_VOID(subscript_of(b)); }
        }
        return {};
    }

    // get_update_query_targetlist_def.
    Expected<void> set_list(Assigns xs)
    {
        const char* sep = "";
        for (size_t i = 0; i < xs.size(); i++) {
            const ExprRef v = xs[i].value();
            if (!v) return sql_error("XX000", "an assignment's value is missing");
            if (const size_t n = multiassign_width(v); n && !v.args().empty()) {
                put(sep);
                put("(");
                for (size_t k = 0; k < n && i + k < xs.size(); k++) put((k ? ", " : "") + quote_ident(xs[i + k].name()));
                put(") = ");
                LOGOS_TRY_VOID(expr(v.args()[0], false));
                sep = ", ";
                i += n - 1;
                continue;
            }
            for (const auto& [path, value]: assignments_of(v)) {
                put(sep + quote_ident(xs[i].name()));
                for (const auto& p: path) {
                    if (!p.sub) put("." + quote_ident(p.field));
                    else { LOGOS_TRY_VOID(subscript_of(p.sub)); }
                }
                put(" = ");
                LOGOS_TRY_VOID(expr(value, false));
                sep = ", ";
            }
        }
        return {};
    }

    Expected<void> where_clause(ExprRef e)
    {
        if (!e) return {};
        keyword(" WHERE ", -IndentStd, IndentStd, 1);
        return expr(e, false);
    }

    // The target: its name, its alias where it has one or needs one.
    Expected<void> target_name(RangeRef t)
    {
        if (t.only()) put("ONLY ");
        put(relation_name(t));
        const auto it = refname_.find(t.id());
        const std::string refname = it == refname_.end() ? std::string(t.name()) : it->second;
        if (!t.alias().empty() || refname != t.name()) put(" AS " + quote_ident(refname));
        return {};
    }

    Expected<void> modify_query_def(QueryRef q)
    {
        const ModifyRef m = q.modify();
        if (q.from().empty()) return sql_error("XX000", "a query that writes has no target");
        const RangeRef target = q.from()[0];
        indent_ += IndentStd;
        if (o_.indent) put(" ");
        switch (m.command()) {
            case 'i': {
                LOGOS_TRY_VOID(insert_def(m, target));
                break;
            }
            case 'u': {
                put("UPDATE ");
                LOGOS_TRY_VOID(target_name(target));
                put(" SET ");
                LOGOS_TRY_VOID(set_list(m.sets()));
                LOGOS_TRY_VOID(from_list(q, 1, " FROM "));
                LOGOS_TRY_VOID(where_clause(q.where()));
                break;
            }
            case 'd': {
                put("DELETE FROM ");
                LOGOS_TRY_VOID(target_name(target));
                LOGOS_TRY_VOID(from_list(q, 1, " USING "));
                LOGOS_TRY_VOID(where_clause(q.where()));
                break;
            }
            case 'm': {
                put("MERGE INTO ");
                LOGOS_TRY_VOID(target_name(target));
                LOGOS_TRY_VOID(from_list(q, 1, " USING "));
                keyword(" ON ", -IndentStd, IndentStd, 2);
                LOGOS_TRY_VOID(expr(q.where(), false));
                bool by_source = false;
                for (const ModifyWhenRef w: m.whens()) by_source = by_source || w.match() == 's';
                for (const ModifyWhenRef w: m.whens()) { LOGOS_TRY_VOID(when_def(w, by_source)); }
                break;
            }
            default: return sql_error("XX000", "a query of no command");
        }
        if (!q.items().empty()) {
            keyword(" RETURNING", -IndentStd, IndentStd, 1);
            LOGOS_TRY_VOID(target_list(q, nullptr, false));
        }
        return {};
    }

    Expected<void> insert_def(ModifyRef m, RangeRef target)
    {
        put("INSERT INTO ");
        LOGOS_TRY_VOID(target_name(target));
        put(" ");
        if (!m.sets().empty()) {
            put("(");
            LOGOS_TRY_VOID(insert_columns(m.sets()));
            put(") ");
        }
        if (m.overriding()) put(m.overriding() == 's' ? "OVERRIDING SYSTEM VALUE " : "OVERRIDING USER VALUE ");
        const QueryRef src = m.source();
        if (!src) put("DEFAULT VALUES");
        else if (!src.is_values()) {
            insert_source_ = src.id();
            LOGOS_TRY_VOID(query_def(src, nullptr, false, indent_));
        }
        else if (src.values().size() > 1) { LOGOS_TRY_VOID(values_def(src)); }
        else {
            keyword("VALUES (", -IndentStd, IndentStd, 2);
            for (size_t i = 0; i < src.values()[0].size(); i++) {
                if (i) put(", ");
                LOGOS_TRY_VOID(expr(src.values()[0][i], false));
            }
            put(")");
        }
        if (!m.conflict()) return {};
        put(" ON CONFLICT");
        if (!m.keys().empty()) {
            const bool prefix = std::exchange(levels_.back().varprefix, false);   // the target's columns alone
            auto r = [&]() -> Expected<void> {
                put("(");
                for (size_t i = 0; i < m.keys().size(); i++) {
                    if (i) put(", ");
                    const ExprRef k = m.keys()[i];
                    const bool paren = k.kind() != EK::column && (k.kind() != EK::func || k.sql_syntax());
                    if (paren) put("(");
                    LOGOS_TRY_VOID(expr(k, false));
                    if (paren) put(")");
                }
                put(")");
                return where_clause(m.keys_cond());
            }();
            levels_.back().varprefix = prefix;
            if (!r) return r;
        }
        else if (!m.constraint().empty()) {
            put(" ON CONSTRAINT " + quote_ident(m.constraint()));
        }
        if (m.conflict() == 'n') {
            put(" DO NOTHING");
            return {};
        }
        put(" DO UPDATE SET ");
        LOGOS_TRY_VOID(set_list(m.conflict_sets()));
        return where_clause(m.conflict_cond());
    }

    // `by_source`: a WHEN clause is NOT MATCHED BY SOURCE's, so the others say BY TARGET.
    Expected<void> when_def(ModifyWhenRef w, bool by_source)
    {
        keyword(" WHEN ", -IndentStd, IndentStd, 2);
        put(w.match() == 'm' ? "MATCHED" : w.match() == 's' ? "NOT MATCHED BY SOURCE" : by_source ? "NOT MATCHED BY TARGET" : "NOT MATCHED");
        if (w.cond()) {
            keyword(" AND ", -IndentStd, IndentStd, 3);
            LOGOS_TRY_VOID(expr(w.cond(), false));
        }
        keyword(" THEN ", -IndentStd, IndentStd, 3);
        switch (w.action()) {
            case 'u':
                put("UPDATE SET ");
                return set_list(w.sets());
            case 'd': put("DELETE"); return {};
            case 'n': put("DO NOTHING"); return {};
            default: break;
        }
        put("INSERT");
        if (!w.sets().empty()) {
            put(" (");
            LOGOS_TRY_VOID(insert_columns(w.sets()));
            put(")");
        }
        if (w.overriding()) put(w.overriding() == 's' ? " OVERRIDING SYSTEM VALUE" : " OVERRIDING USER VALUE");
        if (w.sets().empty()) {
            put(" DEFAULT VALUES");
            return {};
        }
        keyword(" VALUES (", -IndentStd, IndentStd, 4);
        for (size_t i = 0; i < w.sets().size(); i++) {
            if (i) put(", ");
            LOGOS_TRY_VOID(expr(w.sets()[i].value(), false));
        }
        put(")");
        return {};
    }

    // get_from_clause: the ranges from the `first`.
    Expected<void> from_list(QueryRef q, size_t first, const char* word)
    {
        for (size_t i = first; i < q.from().size(); i++) {
            if (!q.from()[i]) return sql_error("XX000", "a FROM item is missing");
            if (i == first) {
                keyword(word, -IndentStd, IndentStd, 2);
                LOGOS_TRY_VOID(from_item(q.from()[i]));
                continue;
            }
            put(", ");
            std::string item;
            std::string* saved = std::exchange(buf_, &item);
            auto r = from_item(q.from()[i]);
            buf_ = saved;
            if (!r) return r;
            if (!item.empty() && item[0] == '\n') remove_spaces();
            else keyword("", -IndentStd, IndentStd, IndentVar);
            put(item);
        }
        return {};
    }

    Expected<void> with_clause(QueryRef q)
    {
        if (q.with().empty()) return {};
        indent_ += IndentStd;
        put(" ");
        const char* sep = q.recursive() ? "WITH RECURSIVE " : "WITH ";
        for (const auto& c: q.with()) {
            if (c.modifies() || !c.query()) return not_printed("a data-modifying WITH query");
            put(sep);
            put(quote_ident(c.name()));
            if (!c.cols().empty()) {
                put("(");
                for (size_t i = 0; i < c.cols().size(); i++) put((i ? ", " : "") + quote_ident(c.cols()[i]));
                put(")");
            }
            put(" AS (");
            keyword("", 0, 0, 0);
            LOGOS_TRY_VOID(query_def(c.query(), nullptr, true, indent_));
            keyword("", 0, 0, 0);
            put(")");
            sep = ", ";
        }
        indent_ -= IndentStd;
        keyword("", 0, 0, 0);
        return {};
    }

    static bool needs_parens_as_leaf(QueryRef q)
    {
        return !q.with().empty() || !q.order().empty() || q.locking() || q.offset() || q.limit() || q.op() != SetOp::none;
    }

    // get_setop_query: a side a set operation of its own (its sides at this level, not
    // in parentheses but where its kind changes), else a leaf query.
    Expected<void> setop_side(QueryRef q, const std::vector<std::string>* names, bool col_names_visible)
    {
        if (q.op() != SetOp::none && q.with().empty() && q.order().empty() && !q.limit() && !q.offset()) {
            return setop_inner(q, names, col_names_visible);
        }
        const bool paren = needs_parens_as_leaf(q);
        if (paren) put("(");
        LOGOS_TRY_VOID(query_def(q, names, col_names_visible, indent_));
        if (paren) put(")");
        return {};
    }

    Expected<void> setop_inner(QueryRef q, const std::vector<std::string>* names, bool col_names_visible)
    {
        const QueryRef l = q.left();
        bool paren = false;
        if (l.op() != SetOp::none && l.with().empty() && l.order().empty() && !l.limit() && !l.offset()) paren = !(l.op() == q.op() && l.all() == q.all());
        int sub = 0;
        if (paren) {
            put("(");
            sub = IndentStd;
            keyword("", sub, 0, 0);
        }
        LOGOS_TRY_VOID(setop_side(l, names, col_names_visible));
        if (paren) keyword(") ", -sub, 0, 0);
        else keyword("", -sub, 0, 0);
        put(q.op() == SetOp::union_ ? "UNION " : q.op() == SetOp::intersect ? "INTERSECT " : "EXCEPT ");
        if (q.all()) put("ALL ");
        const QueryRef r = q.right();
        paren = r.op() != SetOp::none && r.with().empty() && r.order().empty() && !r.limit() && !r.offset();
        sub = 0;
        if (paren) {
            put("(");
            sub = IndentStd;
        }
        keyword("", sub, 0, 0);
        LOGOS_TRY_VOID(setop_side(r, names, false));
        indent_ -= sub;
        if (paren) keyword(")", 0, 0, 0);
        return {};
    }

    // A relation's name in a constant, whole, as the search path shows it (S8).
    static std::string relation_shown(std::string whole)
    {
        if (whole.starts_with("public.") && public_on_search_path()) whole.erase(0, 7);
        else if (whole.starts_with("pg_temp.")) whole.erase(0, 8);
        return whole;
    }

    // GROUP BY ROLLUP (a, b) and CUBE (a, b) the lowering made sets of: their sets
    // recognized (each key one column), the form printed (get_rule_groupingset's).
    static const char* rollup_or_cube(QueryRef q)
    {
        const size_t n = q.group().size();
        const auto& sets = q.grouping_sets();
        if (n == 0 || n > 12) return nullptr;
        if (sets.size() == n + 1) {
            bool ok = true;
            for (size_t k = 0; k <= n && ok; k++) {
                const auto& s = sets[k];
                ok = s.size() == n - k;
                for (size_t i = 0; ok && i < s.size(); i++) ok = s[i] == int(i);
            }
            if (ok) return "ROLLUP";
        }
        if (sets.size() == (size_t(1) << n)) {
            size_t k = 0;
            for (size_t m = (size_t(1) << n); m-- > 0; k++) {
                std::vector<int> s;
                for (size_t i = 0; i < n; i++) {
                    if (m >> (n - 1 - i) & 1) s.push_back(int(i));
                }
                if (sets[k] != s) return nullptr;
            }
            return "CUBE";
        }
        return nullptr;
    }

    // The output names of q (the binder's).
    const std::vector<std::string>* outputs(QueryRef q) const
    {
        auto it = rec_.outputs.find(q.id());
        return it == rec_.outputs.end() ? nullptr : &it->second;
    }

    Expected<void> basic_select(QueryRef q, const std::vector<std::string>* names, bool col_names_visible)
    {
        indent_ += IndentStd;
        if (o_.indent) put(" ");
        put(q.is_return() ? "RETURN" : "SELECT");
        if (!q.distinct_on().empty()) {
            put(" DISTINCT ON (");
            for (size_t i = 0; i < q.distinct_on().size(); i++) {
                if (i) put(", ");
                LOGOS_TRY_VOID(expr(q.distinct_on()[i], false));
            }
            put(")");
        }
        else if (q.distinct()) {
            put(" DISTINCT");
        }
        LOGOS_TRY_VOID(target_list(q, names, col_names_visible));
        LOGOS_TRY_VOID(from_list(q, 0, " FROM "));
        LOGOS_TRY_VOID(where_clause(q.where()));
        if (!q.group().empty() || q.has_grouping_sets()) {
            keyword(" GROUP BY ", -IndentStd, IndentStd, 1);
            if (!q.has_grouping_sets()) {
                for (size_t i = 0; i < q.group().size(); i++) {
                    if (i) put(", ");
                    LOGOS_TRY_VOID(group_key(q, q.group()[i]));
                }
            }
            else if (const char* form = rollup_or_cube(q)) {
                put(std::string(form) + "(");
                for (size_t i = 0; i < q.group().size(); i++) {
                    if (i) put(", ");
                    LOGOS_TRY_VOID(group_key(q, q.group()[i]));
                }
                put(")");
            }
            else {
                put("GROUPING SETS (");
                const auto gsets = q.grouping_sets();
                for (size_t i = 0; i < gsets.size(); i++) {
                    put(i ? ", (" : "(");
                    const auto& set = gsets[i];
                    for (size_t j = 0; j < set.size(); j++) {
                        if (set[j] < 0 || size_t(set[j]) >= q.group().size()) return sql_error("XX000", "a grouping set's expression is missing");
                        if (j) put(", ");
                        LOGOS_TRY_VOID(group_key(q, q.group()[size_t(set[j])]));
                    }
                    put(")");
                }
                put(")");
            }
        }
        if (q.having()) {
            keyword(" HAVING ", -IndentStd, IndentStd, 0);
            LOGOS_TRY_VOID(expr(q.having(), false));
        }
        if (!q.windows().empty()) {
            keyword(" WINDOW ", -IndentStd, IndentStd, 1);
            const Windows ws = q.windows();
            for (size_t i = 0; i < ws.size(); i++) {
                if (i) put(", ");
                put(quote_ident(ws[i].name()) + " AS ");
                LOGOS_TRY_VOID(window(ws[i]));
            }
        }
        return {};
    }

    // A column of a range (a Var), its name: the attribute name ruleutils compares with
    // the output's.
    const Resolution* column_of(ExprRef e) const
    {
        if (e.kind() != EK::column) return nullptr;
        auto it = rec_.nodes.find(e.id());
        if (it == rec_.nodes.end() || it->second.kind != Resolution::K::column) return nullptr;
        return &it->second;
    }

    Expected<void> target_list(QueryRef q, const std::vector<std::string>* names, bool col_names_visible)
    {
        const auto* outs = outputs(q);
        const char* sep = " ";
        for (size_t i = 0; i < q.items().size(); i++) {
            const ItemRef it = q.items()[i];
            if (it.star() || !it.expr()) return not_printed("a select list's *");
            put(sep);
            sep = ", ";
            std::string target;
            std::string* saved = std::exchange(buf_, &target);
            std::optional<std::string> attname;
            const Resolution* col = column_of(it.expr());
            const ExprRef x = it.expr();
            // An INSERT's query: its literals are the columns', of no type of their own.
            const bool untyped = q.id() == insert_source_ && x.kind() == EK::literal && x.lit() == Lit::string && literal_type(x).id == TypeId::unknown;
            auto r = untyped ? (put(quote_literal(x.text())), Expected<void>{})
                   : col && !x.star() ? (attname = x.text(), var(x, *col)) : expr(x, true);
            if (!col || it.expr().star()) attname = col_names_visible ? std::nullopt : std::optional<std::string>("?column?");
            std::string colname = names && i < names->size() ? (*names)[i] : outs && i < outs->size() ? (*outs)[i] : it.alias();
            if (!colname.empty() && (!attname || *attname != colname)) target += " AS " + quote_ident(colname);
            buf_ = saved;
            if (!r) return r;
            if (!target.empty() && target[0] == '\n') remove_spaces();
            else if (i > 0) keyword("", -IndentStd, IndentStd, IndentVar);
            put(target);
        }
        return {};
    }

    // get_rule_sortgroupclause: a key that names an output by the output's expression.
    ExprRef output_expr(QueryRef q, ExprRef e, int* ordinal) const
    {
        int n = -1;
        if (e.kind() == EK::literal && e.lit() == Lit::integer) {
            n = std::atoi(std::string(e.text()).c_str()) - 1;   // ORDER BY 1
        }
        else {
            auto it = rec_.nodes.find(e.id());
            if (it == rec_.nodes.end() || it->second.kind != Resolution::K::output) return {};
            n = it->second.col;
        }
        if (n < 0 || size_t(n) >= q.items().size()) return {};
        if (ordinal) *ordinal = n + 1;
        return q.items()[size_t(n)].expr();
    }

    Expected<void> sort_group_expr(ExprRef x)
    {
        if (x.kind() == EK::literal) return constant(x, 1);
        if (const Resolution* c = column_of(x)) return var(x, *c);
        static const std::set<std::string_view, std::less<>> not_funcexpr = {"coalesce", "nullif", "greatest", "least", "current_date",
            "current_timestamp", "localtimestamp", "localtime", "current_catalog", "current_user", "session_user", "current_role", "user",
            "current_time", "current_schema", "grouping"};
        const bool paren = o_.paren || (x.kind() == EK::func && !(not_funcexpr.contains(x.op()) && !x.over() && !x.filter())) || function_cast(x);
        std::string key;
        std::string* const saved = std::exchange(buf_, &key);
        auto r = expr(x, true);
        buf_ = saved;
        if (!r) return r;
        // A number alone would be read as an output's (2::int), or refused (0.5::numeric):
        // with its type, as a constant's.
        const bool number = key.find_first_not_of("0123456789.-() ") == std::string::npos;
        put(paren ? "(" + key + ")" : key);
        if (const auto t = type_of(x); number && t && t->id != TypeId::unknown) put("::" + type_name(*t));
        return {};
    }

    // Whether the expression has a subquery in it.
    static bool has_query(ExprRef e)
    {
        if (e.kind() == EK::subquery || e.kind() == EK::exists || e.kind() == EK::in_query) return true;
        if (e.kind() == EK::array && e.query()) return true;
        if (e.else_() && has_query(e.else_())) return true;
        return std::ranges::any_of(e.args(), [](ExprRef a) { return a && has_query(a); });
    }

    // A cast PostgreSQL makes a FuncExpr (a cast function's call): not a constant's, not
    // one by I/O (a string type's, CoerceViaIO) or binary (RelabelType).
    bool function_cast(ExprRef x) const
    {
        if (x.kind() != EK::cast || x.args().empty() || !x.args()[0]) return false;
        ExprRef a = x.args()[0];
        if (a.kind() == EK::literal && (a.lit() == Lit::string || a.lit() == Lit::null)) return false;
        const auto to = type_of(x), from = own_type(a);
        if (!to || !from || to->id == from->id) return false;
        auto io = [](TypeId t) { return t == TypeId::text || t == TypeId::varchar || t == TypeId::bpchar || t == TypeId::name; };
        return !io(to->id) && !io(from->id);
    }

    Expected<void> sort_key(QueryRef q, SortRef o, bool force_colno)
    {
        if (!o.expr()) return sql_error("XX000", "a sort key is missing");
        int ordinal = 0;
        const ExprRef x = output_expr(q, o.expr(), &ordinal);
        if (force_colno) {
            // A set operation's: its output by number.
            if (o.expr().kind() == EK::literal && o.expr().lit() == Lit::integer) ordinal = std::atoi(std::string(o.expr().text()).c_str());
            else if (auto it = rec_.nodes.find(o.expr().id()); it != rec_.nodes.end() && it->second.kind == Resolution::K::output) {
                ordinal = it->second.col + 1;
            }
        }
        // Two subqueries are two expressions, whatever their texts: an output with one in it by
        // its number too.
        if (ordinal > 0 && (force_colno || has_query(x))) put(std::to_string(ordinal));
        else { LOGOS_TRY_VOID(sort_group_expr(x ? x : o.expr())); }
        if (o.desc()) put(" DESC");
        if (o.nulls() == 1 && !o.desc()) put(" NULLS FIRST");
        if (o.nulls() == 2 && o.desc()) put(" NULLS LAST");
        return {};
    }

    Expected<void> group_key(QueryRef q, ExprRef e)
    {
        int ordinal = 0;
        const ExprRef x = output_expr(q, e, &ordinal);
        if (x && has_query(x)) {   // as a sort key's
            put(std::to_string(ordinal));
            return {};
        }
        return sort_group_expr(x ? x : e);
    }

    // ---- FROM

    Expected<void> alias_of(RangeRef t, bool always)
    {
        const auto it = refname_.find(t.id());
        const std::string refname = it == refname_.end() ? t.name() : it->second;
        const bool named = !t.alias().empty() && t.alias() != "*subquery*";
        if (named || always || refname != t.name() || !t.col_aliases().empty()) put(" " + quote_ident(refname));
        if (t.has_col_defs()) return not_printed("a column definition list");
        if (!t.col_aliases().empty()) {
            put("(");
            for (size_t i = 0; i < t.col_aliases().size(); i++) put((i ? ", " : "") + quote_ident(t.col_aliases()[i]));
            put(")");
        }
        return {};
    }

    std::string relation_name(RangeRef t) const
    {
        // generate_relation_name: qualified when the search path does not find it.
        if (t.schema().empty() || (t.schema() == "public" && public_on_search_path()) || t.schema() == "pg_catalog") return quote_ident(t.name());
        return quote_ident(t.schema()) + "." + quote_ident(t.name());
    }

    // A FROM item's columns as its level sees them (the binder's record).
    std::vector<std::string> columns_of(RangeRef t) const
    {
        if (auto it = rec_.columns.find(t.id()); it != rec_.columns.end()) return it->second;
        std::vector<std::string> r;
        if (t.kind() == TableRef::K::join && t.left() && t.right()) {
            r = columns_of(t.left());
            for (auto& c: columns_of(t.right())) {
                if (std::ranges::find(r, c) == r.end()) r.push_back(std::move(c));
            }
        }
        return r;
    }

    // A function's arguments read a column of a range before it: LATERAL, as the parser
    // marks it (transformRangeFunction).
    bool reads_level(ExprRef e) const
    {
        if (e.kind() == EK::column) {
            auto it = rec_.nodes.find(e.id());
            if (it != rec_.nodes.end() && it->second.kind == Resolution::K::column && levels_.back().ranges.contains(it->second.range)) return true;
        }
        for (const auto& a: e.args()) {
            if (a && reads_level(a)) return true;
        }
        return false;
    }

    Expected<void> from_item(RangeRef t)
    {
        switch (t.kind()) {
            case TableRef::K::table:
                if (t.only()) put("ONLY ");
                put(relation_name(t));
                return alias_of(t, false);
            case TableRef::K::subquery: {
                if (!t.query()) return sql_error("XX000", "a subquery range's query is missing");
                if (t.lateral()) put("LATERAL ");
                put("(");
                LOGOS_TRY_VOID(query_def(t.query(), nullptr, true, indent_));
                put(")");
                return alias_of(t, true);
            }
            case TableRef::K::function: {
                if (t.has_jtable()) return not_printed("JSON_TABLE");
                if (t.lateral() || std::ranges::any_of(t.args(), [&](ExprRef a) { return a && reads_level(a); })) put("LATERAL ");
                put(function_name(t.schema().empty() ? t.name() : t.schema() + "." + t.name()) + "(");
                for (size_t i = 0; i < t.args().size(); i++) {
                    if (i) put(", ");
                    if (int(i) == t.variadic()) put("VARIADIC ");
                    if (i < t.arg_names().size() && !t.arg_names()[i].empty()) put(quote_ident(t.arg_names()[i]) + " => ");
                    LOGOS_TRY_VOID(expr(t.args()[i], true));
                }
                put(")");
                if (t.ordinality()) put(" WITH ORDINALITY");
                LOGOS_TRY_VOID(alias_of(t, true));
                // A function's columns always named (set_relation_column_names: its
                // output's names may change).
                if (t.col_aliases().empty()) {
                    if (auto it = rec_.columns.find(t.id()); it != rec_.columns.end() && !it->second.empty()) {
                        put("(");
                        for (size_t i = 0; i < it->second.size(); i++) put((i ? ", " : "") + quote_ident(it->second[i]));
                        put(")");
                    }
                }
                return {};
            }
            case TableRef::K::program: return sql_error("XX000", "a Datalog program among other FROM items");
            case TableRef::K::join: {
                if (!t.left() || !t.right()) return sql_error("XX000", "a join's side is missing");
                const bool paren_right = o_.paren && t.right().kind() == TableRef::K::join && t.right().alias().empty();
                if (!o_.paren || !t.alias().empty()) put("(");
                LOGOS_TRY_VOID(from_item(t.left()));
                // NATURAL: USING the columns both sides have (transformFromClauseItem's).
                std::vector<std::string> using_cols = t.using_cols().strings();
                if (t.natural()) {
                    using_cols.clear();
                    const auto l = columns_of(t.left()), r = columns_of(t.right());
                    for (const auto& c: l) {
                        if (std::ranges::find(r, c) != r.end() && std::ranges::find(using_cols, c) == using_cols.end()) using_cols.push_back(c);
                    }
                }
                const bool quals = t.on() || !using_cols.empty();
                std::string kind = t.join() == JoinKind::left ? " LEFT JOIN " : t.join() == JoinKind::right ? " RIGHT JOIN "
                                 : t.join() == JoinKind::full ? " FULL JOIN " : !quals ? " CROSS JOIN " : " JOIN ";
                keyword(kind, -IndentStd, IndentStd, IndentJoin);
                if (paren_right) put("(");
                LOGOS_TRY_VOID(from_item(t.right()));
                if (paren_right) put(")");
                if (!using_cols.empty()) {
                    put(" USING (");
                    for (size_t i = 0; i < using_cols.size(); i++) put((i ? ", " : "") + quote_ident(using_cols[i]));
                    put(")");
                }
                else if (t.on()) {
                    put(" ON ");
                    if (!o_.paren) put("(");
                    LOGOS_TRY_VOID(expr(t.on(), false));
                    if (!o_.paren) put(")");
                }
                else if (t.join() != JoinKind::inner && t.join() != JoinKind::cross) {
                    put(" ON TRUE");
                }
                if (!o_.paren || !t.alias().empty()) put(")");
                if (!t.alias().empty()) put(" " + quote_ident(t.alias()));
                return {};
            }
        }
        return sql_error("XX000", "a FROM item of no kind");
    }

    // ---- expressions

    // A column (get_variable): its range's name before it where the level asks for it.
    Expected<void> var(ExprRef e, const Resolution& r)
    {
        const std::string name = e.star() ? std::string("*") : quote_ident(e.text());
        std::string ref;
        if (auto it = refname_.find(r.range); it != refname_.end()) ref = it->second;
        else if (!e.qual().empty()) ref = last_part(e.qual());
        else ref = o_.relation;   // a policy's table
        const bool prefix = levels_.empty() || levels_.back().varprefix;
        if (e.star()) {
            put(quote_ident(ref.empty() ? last_part(e.text()) : ref) + ".*");
            return {};
        }
        if (prefix && !ref.empty()) put(quote_ident(ref) + ".");
        put(name);
        return {};
    }

    std::optional<SqlType> type_of(ExprRef e) const
    {
        auto it = rec_.types.find(e.id());
        if (it == rec_.types.end()) return std::nullopt;
        return it->second;
    }

    std::optional<SqlType> coerced_to(ExprRef e) const
    {
        auto it = rec_.coerced.find(e.id());
        if (it == rec_.coerced.end()) return std::nullopt;
        return it->second;
    }

    // get_const_expr: a literal of the type it ends as; showtype -1 none, 0 where the
    // reader would not take it as that type, 1 always.
    // A number literal's type as the parser makes it (make_const): integer, bigint where
    // it does not fit, numeric with a point or beyond; a string's (unknown) the type it
    // is coerced to (coerce_type folds it).
    SqlType literal_type(ExprRef e) const
    {
        if (e.lit() == Lit::integer) {
            int64_t v{};
            const auto* end = e.text().data() + e.text().size();
            const auto [p, ec] = std::from_chars(e.text().data(), end, v);
            if (ec != std::errc() || p != end) return SqlType{TypeId::numeric};
            return v >= INT32_MIN && v <= INT32_MAX ? SqlType{TypeId::int4} : SqlType{TypeId::int8};
        }
        if (e.lit() == Lit::decimal) return SqlType{TypeId::numeric};
        if (e.lit() == Lit::boolean) return SqlType{TypeId::boolean};
        return coerced_to(e).value_or(type_of(e).value_or(SqlType{}));
    }

    static bool cast_free(SqlType a, SqlType b)
    {
        auto fam = [](TypeId t) {
            switch (t) {
                case TypeId::int2: case TypeId::int4: case TypeId::int8: return 1;
                case TypeId::float4: case TypeId::float8: return 2;
                case TypeId::date: case TypeId::timestamp: case TypeId::timestamptz: return 3;
                default: return 0;
            }
        };
        return fam(a.id) != 0 && fam(a.id) == fam(b.id);
    }

    // The type an operand has before any implicit cast.
    std::optional<SqlType> own_type(ExprRef e) const
    {
        if (e.kind() == EK::literal) return literal_type(e);
        return type_of(e);
    }

    Expected<void> constant(ExprRef e, int showtype)
    {
        SqlType t = literal_type(e);
        if (t.id == TypeId::unknown && e.lit() == Lit::string) t = SqlType{TypeId::text};   // an output's unknown is text
        if (e.lit() == Lit::null) {
            if (t.id == TypeId::unknown && showtype >= 0) t = SqlType{TypeId::text};
            put("NULL");
            if (showtype >= 0 && t.id != TypeId::unknown) put("::" + type_name(t));
            return {};
        }
        std::string text(e.text());
        if (e.lit() == Lit::string && t.id == TypeId::regclass) text = relation_shown(std::move(text));
        if (e.lit() == Lit::integer || e.lit() == Lit::decimal) {
            // make_const's value printed by its type's output (1e3: 1000).
            TextPool pool;
            if (auto v = parse_value(text, t, pool)) {
                if (auto f = format(*v)) text = *f;
            }
        }
        if (e.lit() == Lit::bitstr) {
            if (!text.empty() && text[0] == 'x') {
                // A hex bit string's value in bits.
                TextPool pool;
                if (auto v = parse_value(text, SqlType{TypeId::bit}, pool)) {
                    if (auto f = format(*v)) text = *f;
                }
            }
            else if (!text.empty()) text = text.substr(1);
        }
        else if (e.lit() == Lit::string && t.id != TypeId::text && t.id != TypeId::unknown && t.id != TypeId::varchar && t.id != TypeId::bpchar) {
            // The value's text as its type prints it (a date's, a number's).
            TextPool pool;
            if (auto v = parse_value(text, t, pool)) {
                if (auto f = format(*v)) text = *f;
            }
        }
        bool label = false;
        switch (t.id) {
            case TypeId::int4:
                if (!text.empty() && text[0] != '-') put(text);
                else {
                    put(quote_literal(text));
                    label = true;
                }
                break;
            case TypeId::numeric:
                if (!text.empty() && std::isdigit(uint8_t(text[0])) && text.find_first_of("eE.") != std::string::npos) put(text);
                else {
                    put(quote_literal(text));
                    label = true;
                }
                break;
            case TypeId::boolean:
                put(text == "t" || text == "true" || text == "TRUE" ? "true" : "false");
                break;
            default:
                put(quote_literal(text));
                break;
        }
        if (showtype < 0) return {};
        switch (t.id) {
            case TypeId::boolean: case TypeId::unknown: label = false; break;
            case TypeId::int4: break;
            case TypeId::numeric: label |= t.mod >= 0; break;
            default: label = true; break;
        }
        if (label || showtype > 0) put("::" + type_name(t));
        return {};
    }

    // An expression where it is an argument (showimplicit): its implicit cast shown.
    // `bare`: an operator's operand PostgreSQL has an operator of the two types for
    // (int4 = int8): no cast, the operand as it is.
    Expected<void> arg(ExprRef e, bool bare = false)
    {
        const auto to = coerced_to(e);
        const auto own = own_type(e);
        if (e.kind() == EK::literal && e.lit() == Lit::string && own && own->id == TypeId::varchar) {
            return const_of(e, SqlType{TypeId::text}, 0);   // varchar's operators are text's
        }
        if (e.kind() == EK::literal && (e.lit() != Lit::integer && e.lit() != Lit::decimal)) return constant(e, 0);
        if (own && own->id == TypeId::varchar && (!to || to->id == TypeId::varchar)) {
            LOGOS_TRY_VOID(cast_operand(e, [&] { return expr(e, true); }));
            put("::text");
            return {};
        }
        if (!bare && to && own && !(to->id == own->id && to->elem == own->elem && (to->mod == own->mod || to->mod < 0)) && own->id != TypeId::unknown) {
            LOGOS_TRY_VOID(cast_operand(e, [&] { return expr(e, true); }));
            put("::" + type_name(*to));
            return {};
        }
        return expr(e, true);
    }

    Expected<void> arg_at(ExprRef e, size_t i, bool bare = false)
    {
        if (i >= e.args().size() || !e.args()[i]) return sql_error("XX000", "an operand is missing");
        return arg(e.args()[i], bare);
    }

    // An operator's operand `i` needs no cast where PostgreSQL has an operator of its own
    // type and the type the other operand ends as (float48lt: real < float8).
    bool cross_type(ExprRef e, size_t i) const
    {
        if (e.args().size() != 2) return false;
        return cross_type(e.op(), e.args()[i], e.args()[1 - i]);
    }

    // The same of `op`'s operands x and other.
    bool cross_type(std::string_view op, ExprRef x, ExprRef other) const
    {
        static const std::set<std::string_view, std::less<>> ops = {"=", "<>", "<", ">", "<=", ">=", "+", "-", "*", "/"};
        if (!x || !other || !ops.contains(op)) return false;
        const auto a = own_type(x);
        const auto b = coerced_to(other) ? coerced_to(other) : own_type(other);
        return a && b && cast_free(*a, *b);
    }

    // make_row_comparison_op: rows' = the pairs' AND, <> their OR; another operator a
    // RowCompareExpr, (ROW(..) < ROW(..)).
    Expected<void> row_compare(ExprRef e)
    {
        ExprRef l = e.args()[0];
        ExprRef r = e.args()[1];
        if (e.op() != "=" && e.op() != "<>") {
            put("(ROW(");
            for (size_t i = 0; i < l.args().size(); i++) {
                if (i) put(", ");
                LOGOS_TRY_VOID(arg_at(l, i));
            }
            put(") " + op_name(e.op()) + " ROW(");
            for (size_t i = 0; i < r.args().size(); i++) {
                if (i) put(", ");
                LOGOS_TRY_VOID(arg_at(r, i));
            }
            put("))");
            return {};
        }
        const bool one = l.args().size() == 1;
        if (!one) open();
        const PNode me = pn(PNode::op, e.op().size() == 1 ? e.op()[0] : char(0));
        for (size_t i = 0; i < l.args().size(); i++) {
            if (!l.args()[i] || !r.args()[i]) return sql_error("XX000", "a row's item is missing");
            if (i) put(e.op() == "=" ? " AND " : " OR ");
            open();   // an OpExpr under the BoolExpr: simple there
            LOGOS_TRY_VOID(operand_of(l.args()[i], me, true, cross_type(e.op(), l.args()[i], r.args()[i])));
            put(" " + op_name(e.op()) + " ");
            LOGOS_TRY_VOID(operand_of(r.args()[i], me, false, cross_type(e.op(), r.args()[i], l.args()[i])));
            close();
        }
        if (!one) close();
        return {};
    }

    std::string function_name(std::string_view opv) const
    {
        std::string op(opv);
        // generate_function_name: unqualified when the search path finds it.
        if ((op.starts_with("public.") && public_on_search_path()) || op.starts_with("pg_catalog.")) op = op.substr(op.find('.') + 1);
        std::string r;
        size_t from = 0;
        while (true) {
            const size_t dot = op.find('.', from);
            r += quote_ident(op.substr(from, dot == std::string::npos ? std::string::npos : dot - from));
            if (dot == std::string::npos) return r;
            r += ".";
            from = dot + 1;
        }
    }

    static std::string op_name(std::string_view op)
    {
        if (op.find('.') == std::string_view::npos || op.size() < 2) return std::string(op);
        return "OPERATOR(" + std::string(op) + ")";
    }

    Expected<void> sublink_query(ExprRef e)
    {
        if (!e.query()) return sql_error("XX000", "a subquery's query is missing");
        return query_def(e.query(), nullptr, false, indent_);
    }

    Expected<void> case_expr(ExprRef e)
    {
        keyword("CASE", 0, IndentVar, 0);
        const bool operand = !e.args().empty() && e.args()[0];
        if (operand) {
            put(" ");
            LOGOS_TRY_VOID(expr(e.args()[0], true));
        }
        for (size_t i = 1; i + 1 < e.args().size(); i += 2) {
            if (!o_.indent) put(" ");
            keyword("WHEN ", 0, 0, 0);
            LOGOS_TRY_VOID(operand ? arg_at(e, i) : expr(e.args()[i], false));
            put(" THEN ");
            LOGOS_TRY_VOID(arg_at(e, i + 1));
        }
        if (!o_.indent) put(" ");
        keyword("ELSE ", 0, 0, 0);
        if (e.else_()) { LOGOS_TRY_VOID(arg(e.else_())); }
        else {
            put("NULL");
            if (auto t = type_of(e); t && t->id != TypeId::unknown) put("::" + type_name(*t));
        }
        if (!o_.indent) put(" ");
        keyword("END", -IndentVar, 0, 0);
        return {};
    }

    Expected<void> func(ExprRef e)
    {
        static const std::set<std::string_view, std::less<>> niladic = {"current_date", "current_timestamp", "localtimestamp", "localtime",
                                                                        "current_catalog", "current_user", "session_user", "current_role",
                                                                        "user", "current_time", "current_schema"};
        static const std::set<std::string_view, std::less<>> special = {"coalesce", "nullif", "greatest", "least"};
        std::string lower(e.op());
        for (auto& c: lower) c = char(std::tolower(uint8_t(c)));
        if (e.args().empty() && !e.star() && niladic.contains(lower) && !e.over() && !e.filter()) {
            std::string w = lower;
            for (auto& c: w) c = char(std::toupper(uint8_t(c)));
            if (w == "CURRENT_ROLE") w = "CURRENT_USER";
            put(w);
            return {};
        }
        if (lower == "merge_action" && e.args().empty()) {   // MergeSupportFunc
            put("MERGE_ACTION()");
            return {};
        }
        if ((lower == "nextval" || lower == "currval" || lower == "setval") && !e.args().empty() && e.args()[0] &&
            e.args()[0].kind() == EK::literal && e.args()[0].lit() == Lit::string) {
            // Its sequence a regclass constant, by its name as the search path shows it.
            put(lower + "(" + quote_literal(relation_shown(std::string(e.args()[0].text()))) + "::regclass");
            for (size_t i = 1; i < e.args().size(); i++) {
                if (!e.args()[i]) return sql_error("XX000", "a call's argument is missing");
                put(", ");
                LOGOS_TRY_VOID(arg(e.args()[i]));
            }
            put(")");
            return {};
        }
        if (e.sql_syntax()) {
            bool done = false;
            LOGOS_TRY_VOID(sql_syntax(e, lower, done));
            if (done) return {};
        }
        if (lower == "grouping") {   // over the groups' expressions as they are
            put("GROUPING(");
            for (size_t i = 0; i < e.args().size(); i++) {
                if (!e.args()[i]) return sql_error("XX000", "a call's argument is missing");
                if (i) put(", ");
                LOGOS_TRY_VOID(expr(e.args()[i], true));
            }
            put(")");
            return {};
        }
        if (special.contains(lower)) {
            std::string w = lower;
            for (auto& c: w) c = char(std::toupper(uint8_t(c)));
            put(w + "(");
        }
        else {
            put(function_name(e.op()) + "(");
        }
        if (e.star()) put("*");
        else {
            if (e.distinct()) put("DISTINCT ");
            for (size_t i = 0; i < e.args().size(); i++) {
                if (!e.args()[i]) return sql_error("XX000", "a call's argument is missing");
                if (i) put(", ");
                if (int(i) == e.variadic()) put("VARIADIC ");
                if (i < e.arg_names().size() && !e.arg_names()[i].empty()) put(quote_ident(e.arg_names()[i]) + " => ");
                if (any_arg(lower, i) && e.args()[i].kind() == EK::literal && e.args()[i].lit() == Lit::string) {
                    put(quote_literal(e.args()[i].text()));   // an "any" parameter's: unknown, no type shown
                    continue;
                }
                LOGOS_TRY_VOID(arg(e.args()[i]));
            }
            if (!e.agg_order().empty() && !e.within_group()) {
                put(" ORDER BY ");
                LOGOS_TRY_VOID(sort_list(Sorts(e.agg_order())));
            }
        }
        put(")");
        if (e.within_group()) {   // G18
            put(" WITHIN GROUP (ORDER BY ");
            LOGOS_TRY_VOID(sort_list(Sorts(e.agg_order())));
            put(")");
        }
        if (e.filter()) {
            put(" FILTER (WHERE ");
            LOGOS_TRY_VOID(expr(e.filter(), false));
            put(")");
        }
        if (const WindowRef ow = e.over()) {
            put(" OVER ");
            if (ow.bare()) put(quote_ident(ow.ref()));
            else { LOGOS_TRY_VOID(window(ow)); }
        }
        return {};
    }

    // A parameter of type "any" (VARIADIC "any"): an untyped literal is not coerced there.
    static bool any_arg(const std::string& fn, size_t i)
    {
        if (fn == "json_build_object" || fn == "json_build_array" || fn == "jsonb_build_object" || fn == "jsonb_build_array" ||
            fn == "concat" || fn == "num_nulls" || fn == "num_nonnulls") {
            return true;
        }
        return (fn == "concat_ws" || fn == "format") && i > 0;
    }

    // get_func_sql_syntax: a call written in SQL's syntax printed so.
    Expected<void> sql_syntax(ExprRef e, const std::string& name, bool& done)
    {
        const size_t n = e.args().size();
        for (const auto& a: e.args()) {
            if (!a) return sql_error("XX000", "a call's argument is missing");
        }
        auto x = [&](size_t i) { return expr(e.args()[i], false); };
        done = true;
        if (name == "extract" && n == 2 && e.args()[0].kind() == EK::literal) {
            put("EXTRACT(" + std::string(e.args()[0].text()) + " FROM ");
            LOGOS_TRY_VOID(x(1));
            put(")");
        }
        else if (name == "timezone" && (n == 1 || n == 2)) {
            // Its operands get_rule_expr_paren's, under the FuncExpr of SQL's syntax.
            auto xp = [&](size_t i) -> Expected<void> {
                const bool p = o_.paren && !is_simple(node_of(e.args()[i]), pn(PNode::cast), i == n - 1);
                if (p) put("(");
                LOGOS_TRY_VOID(x(i));
                if (p) put(")");
                return {};
            };
            put("(");
            LOGOS_TRY_VOID(xp(n - 1));
            if (n == 2) {
                put(" AT TIME ZONE ");
                LOGOS_TRY_VOID(xp(0));
            }
            else put(" AT LOCAL");
            put(")");
        }
        else if ((name == "btrim" || name == "ltrim" || name == "rtrim") && (n == 1 || n == 2)) {
            put(name == "btrim" ? "TRIM(BOTH " : name == "ltrim" ? "TRIM(LEADING " : "TRIM(TRAILING ");
            if (n == 2) {
                LOGOS_TRY_VOID(x(1));
                put(" ");
            }
            put("FROM ");
            LOGOS_TRY_VOID(x(0));
            put(")");
        }
        else if (name == "position" && n == 2) {
            put("POSITION((");
            LOGOS_TRY_VOID(x(1));
            put(") IN (");
            LOGOS_TRY_VOID(x(0));
            put("))");
        }
        else if (name == "substring" && (n == 2 || n == 3)) {
            put("SUBSTRING(");
            LOGOS_TRY_VOID(x(0));
            put(" FROM ");
            LOGOS_TRY_VOID(x(1));
            if (n == 3) {
                put(" FOR ");
                LOGOS_TRY_VOID(x(2));
            }
            put(")");
        }
        else if (name == "overlay" && (n == 3 || n == 4)) {
            put("OVERLAY(");
            LOGOS_TRY_VOID(x(0));
            put(" PLACING ");
            LOGOS_TRY_VOID(x(1));
            put(" FROM ");
            LOGOS_TRY_VOID(x(2));
            if (n == 4) {
                put(" FOR ");
                LOGOS_TRY_VOID(x(3));
            }
            put(")");
        }
        else if (name == "pg_collation_for" && n == 1) {
            put("COLLATION FOR (");
            LOGOS_TRY_VOID(x(0));
            put(")");
        }
        else done = false;
        return {};
    }

    Expected<void> sort_list(Sorts xs)
    {
        for (size_t i = 0; i < xs.size(); i++) {
            if (!xs[i].expr()) return sql_error("XX000", "a sort key is missing");
            if (i) put(", ");
            // get_rule_orderby's keys: get_rule_sortgroupclause's.
            LOGOS_TRY_VOID(sort_group_expr(xs[i].expr()));
            if (xs[i].desc()) put(" DESC");
            if (xs[i].nulls() == 1 && !xs[i].desc()) put(" NULLS FIRST");
            if (xs[i].nulls() == 2 && xs[i].desc()) put(" NULLS LAST");
        }
        return {};
    }

    Expected<void> window(WindowRef w)
    {
        put("(");
        bool sp = false;
        if (!w.ref().empty()) {
            put(quote_ident(w.ref()));
            sp = true;
        }
        if (const Exprs ps = w.partition(); !ps.empty()) {
            if (sp) put(" ");
            put("PARTITION BY ");
            for (size_t i = 0; i < ps.size(); i++) {
                if (i) put(", ");
                LOGOS_TRY_VOID(sort_group_expr(ps[i]));
            }
            sp = true;
        }
        if (!w.order().empty()) {
            if (sp) put(" ");
            put("ORDER BY ");
            LOGOS_TRY_VOID(sort_list(w.order()));
            sp = true;
        }
        if (w.mode() != FrameMode::none) {
            if (sp) put(" ");
            put(w.mode() == FrameMode::rows ? "ROWS " : w.mode() == FrameMode::range ? "RANGE " : "GROUPS ");
            if (w.between()) put("BETWEEN ");
            LOGOS_TRY_VOID(bound(w.start()));
            if (w.between()) {
                put(" AND ");
                LOGOS_TRY_VOID(bound(w.end()));
            }
            if (w.exclude() == 'c') put(" EXCLUDE CURRENT ROW");
            else if (w.exclude() == 'g') put(" EXCLUDE GROUP");
            else if (w.exclude() == 't') put(" EXCLUDE TIES");
        }
        put(")");
        return {};
    }

    Expected<void> bound(const WindowRef::Bound& b)
    {
        switch (b.kind) {
            case BoundKind::unbounded_preceding: put("UNBOUNDED PRECEDING"); return {};
            case BoundKind::unbounded_following: put("UNBOUNDED FOLLOWING"); return {};
            case BoundKind::current: put("CURRENT ROW"); return {};
            case BoundKind::preceding:
            case BoundKind::following:
                if (!b.n) return sql_error("XX000", "a frame bound's offset is missing");
                LOGOS_TRY_VOID(expr(b.n, false));
                put(b.kind == BoundKind::preceding ? " PRECEDING" : " FOLLOWING");
                return {};
        }
        return sql_error("XX000", "a frame bound of no kind");
    }

    Expected<void> type_cast(ExprRef e)
    {
        if (e.args().empty() || !e.args()[0]) return sql_error("XX000", "a cast's operand is missing");
        ExprRef x = e.args()[0];
        const auto t = type_of(e);
        if (!t) return not_printed("a cast of no type");
        if (x.kind() == EK::literal && (x.lit() == Lit::string || x.lit() == Lit::null)) {
            return const_of(x, *t, 0);   // an untyped literal: a constant of the type (get_const_expr)
        }
        if (auto own = type_of(x); own && own->id == t->id && own->mod == t->mod && own->elem == t->elem) return expr(x, true);
        if (x.kind() == EK::array && !x.query() && !x.args().empty() && t->id == TypeId::array) {
            // transformArrayExpr: the array's type given, each element coerced to its element.
            const SqlType el = t->element();
            put("ARRAY[");
            for (size_t i = 0; i < x.args().size(); i++) {
                if (!x.args()[i]) return sql_error("XX000", "an array's element is missing");
                if (i) put(", ");
                ExprRef a = x.args()[i];
                const auto own = own_type(a);
                if (a.kind() == EK::literal && (a.lit() == Lit::string || a.lit() == Lit::null)) { LOGOS_TRY_VOID(const_of(a, el, 0)); }
                else if (own && own->id == el.id && own->mod == el.mod) { LOGOS_TRY_VOID(expr(a, true)); }
                else {
                    LOGOS_TRY_VOID(cast_operand(a, [&] { return expr(a, true); }));
                    put("::" + type_name(el));
                }
            }
            put("]");
            return {};
        }
        LOGOS_TRY_VOID(cast_operand(x, [&]() -> Expected<void> {
            if (x.kind() == EK::literal) return const_of(x, type_of(x).value_or(SqlType{}), -1);
            return expr(x, true);
        }));
        put("::" + type_name(*t));
        return {};
    }

    // A literal printed as a constant of type t.
    Expected<void> const_of(ExprRef x, SqlType t, int showtype)
    {
        Resolutions one;
        one.types[x.id()] = t;
        RulePrinter p(one, o_);
        p.buf_ = buf_;
        return p.constant(x, showtype);
    }

    Expected<void> expr(ExprRef e, bool /*showimplicit*/)
    {
        switch (e.kind()) {
            case EK::literal: return constant(e, 0);
            case EK::column: {
                if (const Resolution* r = column_of(e)) return var(e, *r);
                if (auto it = rec_.nodes.find(e.id()); it != rec_.nodes.end() && it->second.kind == Resolution::K::param) {
                    return param(it->second.col + 1, e);
                }
                if (!e.qual().empty()) put(quote_ident(last_part(e.qual())) + ".");
                put(quote_ident(e.text()));
                return {};
            }
            case EK::param: return param(e.param(), e);
            case EK::unary: {
                open();
                if (e.op() == "not") {
                    put("NOT ");
                    LOGOS_TRY_VOID(operand(e, 0, pn(PNode::boolexpr, 'n')));
                }
                else {
                    put(op_name(e.op()) + " ");
                    LOGOS_TRY_VOID(operand(e, 0, pn(PNode::op, 0)));
                }
                close();
                return {};
            }
            case EK::binary: {
                if (e.op() == "and" || e.op() == "or") {
                    const auto xs = chain_items(e);
                    open();
                    const PNode me = pn(PNode::boolexpr, e.op() == "and" ? 'a' : 'o');
                    for (size_t i = 0; i < xs.size(); i++) {
                        if (i) put(e.op() == "and" ? " AND " : " OR ");
                        LOGOS_TRY_VOID(operand_of(xs[i], me, i == 0));
                    }
                    close();
                    return {};
                }
                if (e.args().size() == 2 && e.args()[0] && e.args()[1] && e.args()[0].kind() == EK::row && e.args()[1].kind() == EK::row &&
                    e.args()[0].args().size() == e.args()[1].args().size()) {
                    return row_compare(e);
                }
                const PNode me = pn(PNode::op, e.op().size() == 1 ? e.op()[0] : char(0));
                open();
                LOGOS_TRY_VOID(operand(e, 0, me, cross_type(e, 0)));
                put(" " + op_name(e.op()) + " ");
                LOGOS_TRY_VOID(operand(e, 1, me, cross_type(e, 1)));
                close();
                return {};
            }
            case EK::func: return func(e);
            case EK::case_: return case_expr(e);
            case EK::cast: return type_cast(e);
            case EK::is: {
                if (e.op() == "distinct") {
                    // IS NOT DISTINCT FROM: NOT over the DistinctExpr (simple there).
                    if (e.negated()) {
                        open();
                        put("NOT ");
                    }
                    open();
                    LOGOS_TRY_VOID(operand(e, 0, pn(PNode::test)));
                    put(" IS DISTINCT FROM ");
                    LOGOS_TRY_VOID(operand(e, 1, pn(PNode::test)));
                    close();
                    if (e.negated()) close();
                    return {};
                }
                open();
                LOGOS_TRY_VOID(operand(e, 0, pn(PNode::test)));
                std::string w(e.op());
                for (auto& c: w) c = char(std::toupper(uint8_t(c)));
                put(" IS " + std::string(e.negated() ? "NOT " : "") + w);
                close();
                return {};
            }
            case EK::between: {
                if (e.symmetric()) return not_printed("BETWEEN SYMMETRIC");
                // ((a >= lo) AND (a <= hi)); NOT: ((a < lo) OR (a > hi)). The comparisons
                // are simple under the AND (OR).
                const PNode lo = pn(PNode::op, e.negated() ? '<' : char(0)), hi = pn(PNode::op, e.negated() ? '>' : char(0));
                open();
                open();
                LOGOS_TRY_VOID(operand(e, 0, lo));
                put(e.negated() ? " < " : " >= ");
                LOGOS_TRY_VOID(operand_of(e.args()[1], lo, false));
                close();
                put(e.negated() ? " OR " : " AND ");
                open();
                LOGOS_TRY_VOID(operand(e, 0, hi));
                put(e.negated() ? " > " : " <= ");
                LOGOS_TRY_VOID(operand_of(e.args()[2], hi, false));
                close();
                close();
                return {};
            }
            case EK::in_list: {
                // transformAExprIn: the constants' = ANY (ARRAY[...]), a Var's equality OR'ed.
                open();
                LOGOS_TRY_VOID(operand(e, 0, pn(PNode::other)));
                put(e.negated() ? " <> ALL (ARRAY[" : " = ANY (ARRAY[");
                for (size_t i = 1; i < e.args().size(); i++) {
                    if (i > 1) put(", ");
                    LOGOS_TRY_VOID(arg_at(e, i));
                }
                put("])");
                close();
                return {};
            }
            case EK::like: {
                if (e.op() == "similar") return not_printed("SIMILAR TO");
                if (e.args().size() > 2 && e.args()[2]) return not_printed("LIKE ... ESCAPE");
                const bool i = e.op() == "ilike";
                open();
                LOGOS_TRY_VOID(operand(e, 0, pn(PNode::op, 0)));
                put(std::string(" ") + (e.negated() ? "!" : "") + (i ? "~~* " : "~~ "));
                LOGOS_TRY_VOID(operand(e, 1, pn(PNode::op, 0)));
                close();
                return {};
            }
            case EK::exists: {
                // NOT EXISTS: NOT over the SubLink (simple there), whose parentheses are its own.
                if (e.negated()) {
                    open();
                    put("NOT ");
                }
                put("(EXISTS (");
                LOGOS_TRY_VOID(sublink_query(e));
                put("))");
                if (e.negated()) close();
                return {};
            }
            case EK::subquery: {
                put("(");
                LOGOS_TRY_VOID(sublink_query(e));
                put(")");
                return {};
            }
            case EK::in_query: {
                if (e.negated()) {
                    open();
                    put("NOT ");
                }
                put("(");
                LOGOS_TRY_VOID(arg_at(e, 0));
                if (!e.text().empty()) put(" " + op_name(e.op()) + (e.text() == "all" ? " ALL (" : " ANY ("));
                else put(" IN (");
                LOGOS_TRY_VOID(sublink_query(e));
                put("))");
                if (e.negated()) close();
                return {};
            }
            case EK::row: {
                put(e.parens() && e.args().size() > 1 ? "(" : "ROW(");   // get_rule_expr's row_format
                for (size_t i = 0; i < e.args().size(); i++) {
                    if (i) put(", ");
                    LOGOS_TRY_VOID(arg_at(e, i));
                }
                put(")");
                return {};
            }
            case EK::array: {
                if (e.query()) {
                    put("ARRAY(");
                    LOGOS_TRY_VOID(sublink_query(e));
                    put(")");
                    return {};
                }
                put("ARRAY[");
                for (size_t i = 0; i < e.args().size(); i++) {
                    if (i) put(", ");
                    LOGOS_TRY_VOID(arg_at(e, i));
                }
                put("]");
                if (e.args().empty()) {
                    if (auto t = type_of(e)) put("::" + type_name(*t));
                }
                return {};
            }
            case EK::subscript: {
                if (e.args().empty() || !e.args()[0]) return sql_error("XX000", "a subscript's operand is missing");
                const bool paren = !column_of(e.args()[0]) && e.args()[0].kind() != EK::field;
                if (paren) put("(");
                LOGOS_TRY_VOID(expr(e.args()[0], true));
                if (paren) put(")");
                put("[");
                if (e.args().size() > 1 && e.args()[1]) { LOGOS_TRY_VOID(expr(e.args()[1], false)); }
                if (e.star()) {
                    put(":");
                    if (e.args().size() > 2 && e.args()[2]) { LOGOS_TRY_VOID(expr(e.args()[2], false)); }
                }
                put("]");
                return {};
            }
            case EK::any_array: {
                open();
                LOGOS_TRY_VOID(operand(e, 0, pn(PNode::other)));
                put(" " + op_name(e.op()) + (e.text() == "all" ? " ALL (" : " ANY ("));
                LOGOS_TRY_VOID(operand(e, 1, pn(PNode::other)));
                put(")");
                close();
                return {};
            }
            case EK::field: {
                if (e.args().empty() || !e.args()[0]) return sql_error("XX000", "a field's operand is missing");
                ExprRef a = e.args()[0];
                const bool paren = a.kind() != EK::subscript && a.kind() != EK::field;
                if (paren) put("(");
                LOGOS_TRY_VOID(expr(a, true));
                if (paren) put(")");
                put("." + (e.star() ? std::string("*") : quote_ident(e.text())));
                return {};
            }
            case EK::collate: {
                open();
                LOGOS_TRY_VOID(operand(e, 0, pn(PNode::other)));
                put(" COLLATE " + quote_ident(last_part(e.text())));
                close();
                return {};
            }
            case EK::default_: put("DEFAULT"); return {};
            case EK::json_ctor:
            case EK::is_json: return not_printed("SQL/JSON");
        }
        return sql_error("XX000", "an expression of no kind");
    }

    // get_parameter: a function's argument by its name (qualified by the function's when
    // a range is in scope), else $n.
    Expected<void> param(int n, ExprRef)
    {
        if (o_.arg_names && n > 0 && size_t(n) <= o_.arg_names->size() && !(*o_.arg_names)[size_t(n - 1)].empty()) {
            bool qualify = false;
            for (const auto& lv: levels_) qualify |= !lv.names.empty();
            if (qualify && !o_.function_name.empty()) put(quote_ident(o_.function_name) + ".");
            put(quote_ident((*o_.arg_names)[size_t(n - 1)]));
            return {};
        }
        put(std::format("${}", n));
        return {};
    }
};

}   // namespace

Expected<std::string> ruleutils_query(QueryRef q, const Resolutions& rec, const std::vector<std::string>* names, const RuleOptions& o)
{
    return RulePrinter(rec, o).top(q, names);
}

Expected<std::string> ruleutils_expr(ExprRef e, const Resolutions& rec, const RuleOptions& o)
{
    return RulePrinter(rec, o).top_expr(e);
}

namespace {

// A stored query's tree read back, bound with a record, printed; nothing where any step
// fails (the text then).
std::optional<std::string> ruled(StoreAccess& st, const logos::writ::WritCtr& def, const std::vector<std::string>& names, bool pretty)
{
    l3::Scope sc;
    sc.cat = &st.catalog().cat();
    auto q = l3::query_l2(def, sc);   // B6e2
    if (!q) return std::nullopt;
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    b.rls_off = true;
    b.check_populated = false;
    Resolutions rec;
    b.resolutions = &rec;
    if (!b.bind_query(**q)) return std::nullopt;
    // The relation's columns' names: its query's, those its column list gives over them.
    std::vector<std::string> shown;
    if (auto it = rec.outputs.find((*q)->id()); it != rec.outputs.end()) shown = it->second;
    for (size_t i = 0; i < names.size() && i < shown.size(); i++) shown[i] = names[i];
    RuleOptions o;
    o.paren = pretty;
    auto r = ruleutils_query(**q, rec, &shown, o);
    if (!r) return std::nullopt;
    return *r + ";";
}

}   // namespace

std::optional<std::string> ruled_view_definition(StoreAccess& st, const View& v, bool pretty)
{
    return ruled(st, *v.def, v.cols, pretty);
}

std::optional<std::string> ruled_function_sqlbody(StoreAccess& st, const Function& f)
{
    if (!f.def || (f.body_kind != 'r' && f.body_kind != 'a')) return std::nullopt;
    l3::Scope sc;
    sc.cat = &st.catalog().cat();
    auto qs = l3::func_body_l2(*f.def, sc);   // B6e2
    if (!qs) return std::nullopt;
    // Bound as the function's body is: its arguments in scope by name and number.
    ParamScope scope;
    scope.qual = f.name;
    std::vector<SqlType> types;
    std::vector<std::string> arg_names;
    for (const auto* a: f.call_args()) {
        scope.names.emplace_back(a->name, a->type);
        types.push_back(a->type);
        arg_names.push_back(a->name);
    }
    const ParamScope* saved = st.catalog().param_scope;
    st.catalog().param_scope = &scope;
    struct Restore {
        StoreAccess& st;
        const ParamScope* saved;
        ~Restore() { st.catalog().param_scope = saved; }
    } restore{st, saved};
    RuleOptions o;
    o.arg_names = &arg_names;
    o.function_name = f.name;
    o.col_names_visible = false;
    o.prefix = true;                    // the function's namespace above: columns qualified
    o.indent = f.body_kind == 'a';      // RETURN's: print_function_sqlbody's prettyFlags 0
    std::string r;
    for (const auto& q: *qs) {
        if (!q) return std::nullopt;
        TextPool pool;
        std::vector<SqlType> pts = types;
        Binder b(st, pool, pts);
        b.rls_off = true;
        b.check_populated = false;
        Resolutions rec;
        b.resolutions = &rec;
        if (!b.bind_query(*q)) return std::nullopt;
        if (f.body_kind == 'r') {
            // RETURN expr: its one query's one target.
            if (q->items().size() != 1 || !q->items()[0].expr() || !q->from().empty()) return std::nullopt;
            auto e = ruleutils_expr(q->items()[0].expr(), rec, o);
            if (!e) return std::nullopt;
            return "RETURN " + *e;
        }
        o.start_indent = 1;
        auto s = ruleutils_query(*q, rec, nullptr, o);
        if (!s) return std::nullopt;
        r += *s + ";\n";
    }
    return "BEGIN ATOMIC\n" + r + "END";
}

std::optional<RuledPolicy> ruled_policy(StoreAccess& st, const Policy& pol, const Table& t)
{
    l3::Scope sc;
    sc.cat = &st.catalog().cat();
    sc.table = &t;
    auto back = l3::policy_ast(*pol.def, sc);
    if (!back) return std::nullopt;
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    b.rls_off = true;
    b.check_populated = false;
    Resolutions rec;
    b.resolutions = &rec;
    RuleOptions o;   // pg_get_expr's: indented, its one relation's columns unqualified
    o.relation = t.name;
    RuledPolicy r;
    for (auto [x, out]: {std::pair{ExprRef(back->using_), &r.using_}, std::pair{ExprRef(back->check), &r.check}}) {
        if (!x) continue;
        if (!b.bind_policy_expr(x, t)) return std::nullopt;
        auto s = ruleutils_expr(x, rec, o);
        if (!s) return std::nullopt;
        *out = std::move(*s);
    }
    return r;
}

std::optional<std::string> ruled_matview_definition(StoreAccess& st, const Table& t, bool pretty)
{
    if (!t.matview()) return std::nullopt;
    std::vector<std::string> names;
    for (const auto& c: t.cols) names.push_back(c.name);
    return ruled(st, *t.mv_def, names, pretty);
}

}   // namespace memoria::sql
