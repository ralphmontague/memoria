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

// M3 Q2b (docs/sql-stored-queries-design.md): a query's AST as SQL text that parses back
// to the same AST (its positions aside). Not ruleutils' layout (Q7's): each operator in
// parentheses, each name quoted where the grammar needs it, nothing rewritten.

#include "internal.hpp"

#include <memoria/sql/datalog.hpp>
#include <memoria/sql/errors.hpp>

#include <format>
#include <set>

namespace memoria::sql {

using namespace ast;

namespace {

// An operator: OPERATOR(schema.op) for one written with its schema.
std::string op_text(std::string_view op)
{
    if (op.find('.') == std::string_view::npos || op.size() < 2) return std::string(op);
    return "OPERATOR(" + std::string(op) + ")";
}

Unexpected not_printed(std::string_view what)
{
    return sql_error("0A000", std::format("{} is not printed in a query's text (Q2b)", what));
}

// A name: quoted unless a plain lower-case identifier that is no reserved word.
std::string ident(std::string_view name)
{
    static const std::set<std::string_view, std::less<>> reserved = [] {
        std::set<std::string_view, std::less<>> r;
        for (const auto& k: sql_keywords()) {
            if (k.catcode != 'U') r.insert(k.word);
        }
        return r;
    }();
    std::string r = sql_ident(name);
    if (r.size() == name.size() && reserved.contains(name)) return "\"" + r + "\"";
    return r;
}

// A dotted name (schema.name, a qualifier's), each part a name.
std::string dotted(std::string_view name)
{
    std::string r;
    size_t from = 0;
    while (true) {
        const size_t dot = name.find('.', from);
        r += ident(name.substr(from, dot == std::string_view::npos ? std::string_view::npos : dot - from));
        if (dot == std::string_view::npos) return r;
        r += ".";
        from = dot + 1;
    }
}

std::string sql_quoted(std::string_view s)
{
    std::string r = "'";
    for (char c: s) r += c == '\'' ? std::string("''") : std::string(1, c);
    return r + "'";
}

class Printer {
    bool bare_{};   // ON CONFLICT's keys: columns by their names alone

public:
    Expected<std::string> query(QueryRef q)
    {
        if (q.is_return()) {   // BEGIN ATOMIC's RETURN expr
            if (q.items().size() != 1 || !q.items()[0].expr()) return sql_error("XX000", "a RETURN's tree is not one expression");
            LOGOS_TRY(auto x, expr(q.items()[0].expr()));
            return "RETURN " + x;
        }
        std::string r;
        if (!q.with().empty()) {
            r += q.recursive() ? "WITH RECURSIVE " : "WITH ";
            for (size_t i = 0; i < q.with().size(); i++) {
                const CteRef c = q.with()[i];
                if (c.modifies() || !c.query()) return not_printed("a data-modifying WITH query");   // (L2's as parsed)
                if (i) r += ", ";
                r += ident(c.name());
                if (!c.cols().empty()) r += "(" + names(c.cols()) + ")";
                LOGOS_TRY(auto b, query(c.query()));
                r += " AS (" + b + ")";
            }
            r += " ";
        }
        if (q.op() != SetOp::none) {
            if (!q.left() || !q.right()) return sql_error("XX000", "a set operation's side is missing");
            LOGOS_TRY(auto l, query(q.left()));
            LOGOS_TRY(auto rt, query(q.right()));
            const char* op = q.op() == SetOp::union_ ? " UNION " : q.op() == SetOp::intersect ? " INTERSECT " : " EXCEPT ";
            r += "(" + l + ")" + op + (q.all() ? "ALL " : "") + "(" + rt + ")";
        }
        else if (q.modify()) {
            LOGOS_TRY(auto s, modify(q));
            return r + s;
        }
        else if (q.is_values()) {
            r += "VALUES ";
            for (size_t i = 0; i < q.values().size(); i++) {
                LOGOS_TRY(auto row, list(q.values()[i]));
                r += (i ? ", (" : "(") + row + ")";
            }
        }
        else if (q.from().size() == 1 && q.from()[0].kind() == TableRef::K::program) {
            const RangeRef t = q.from()[0];
            LOGOS_TRY(auto s, program_sql(t, t.col_aliases().strings(), [](RangeRef x) { return std::pair(std::string(x.schema()), std::string(x.name())); }));
            r += s;
        }
        else {
            LOGOS_TRY(auto s, select(q));
            r += s;
        }
        if (!q.order().empty()) {
            LOGOS_TRY(auto o, sort(q.order()));
            r += " ORDER BY " + o;
        }
        if (q.offset()) {
            LOGOS_TRY(auto x, expr(q.offset()));
            r += " OFFSET " + x;
        }
        if (q.limit()) {
            LOGOS_TRY(auto x, expr(q.limit()));
            r += q.with_ties() ? " FETCH FIRST (" + x + ") ROWS WITH TIES" : " LIMIT " + x;
        }
        for (const RowLockRef l: q.locks()) {
            r += " " + std::string(l.words());
            const char* sep = " OF ";
            for (const LockNameRef n: l.of()) {
                r += sep + (n.schema().empty() ? std::string() : ident(n.schema()) + ".") + ident(n.name());
                sep = ", ";
            }
            r += l.wait_words();
        }
        return r;
    }

    // ---- S9c: a query that writes.

    // A SET list: c = v; c[i] = v and c.f = v, one after another; (a, b) = (SELECT ..).
    Expected<std::string> sets(Assigns xs)
    {
        std::string r;
        auto put = [&](const std::string& item) { r += (r.empty() ? "" : ", ") + item; };
        for (size_t i = 0; i < xs.size(); i++) {
            const ExprRef v = xs[i].value();
            if (!v) return sql_error("XX000", "an assignment's value is missing");
            if (const size_t n = multiassign_width(v); n && !v.args().empty()) {
                std::string cols;
                for (size_t k = 0; k < n && i + k < xs.size(); k++) cols += (k ? ", " : "") + ident(xs[i + k].name());
                LOGOS_TRY(auto q, expr(v.args()[0]));
                put("(" + cols + ") = " + q);
                i += n - 1;
                continue;
            }
            for (const auto& [path, value]: assignments_of(v)) {
                std::string at = ident(xs[i].name());
                for (const auto& p: path) {
                    if (!p.sub) at += "." + ident(p.field);
                    else {
                        LOGOS_TRY(auto b, bounds(p.sub));
                        at += b;
                    }
                }
                LOGOS_TRY(auto x, expr(value));
                put(at + " = " + x);
            }
        }
        return r;
    }

    Expected<std::string> bounds(ExprRef sub)
    {
        std::string r = "[";
        for (size_t i = 0; i < (sub.star() ? 2u : 1u); i++) {
            if (i) r += ":";
            if (i < sub.args().size() && sub.args()[i]) {
                LOGOS_TRY(auto x, expr(sub.args()[i]));
                r += x;
            }
        }
        return r + "]";
    }

    Expected<std::string> columns(Assigns xs)
    {
        std::string r;
        for (size_t i = 0; i < xs.size(); i++) {
            r += (i ? ", " : "") + ident(xs[i].name());
            for (const TextRef f: xs[i].fields()) r += "." + ident(f);
            for (const ExprRef b: xs[i].subs()) {
                LOGOS_TRY(auto x, bounds(b));
                r += x;
            }
        }
        return r;
    }

    static std::string overriding(char c) { return c == 's' ? " OVERRIDING SYSTEM VALUE" : c == 'u' ? " OVERRIDING USER VALUE" : ""; }

    Expected<std::string> modify(QueryRef q)
    {
        const ModifyRef m = q.modify();
        if (q.from().empty()) return sql_error("XX000", "a query that writes has no target");
        LOGOS_TRY(const auto target, range(q.from()[0]));
        auto others = [&](const char* word) -> Expected<std::string> {
            std::string r;
            for (size_t i = 1; i < q.from().size(); i++) {
                LOGOS_TRY(auto t, range(q.from()[i]));
                r += (i > 1 ? ", " : word) + t;
            }
            return r;
        };
        auto cond = [&](const char* word, ExprRef e) -> Expected<std::string> {
            if (!e) return std::string();
            LOGOS_TRY(auto x, expr(e));
            return word + x;
        };
        std::string r;
        switch (m.command()) {
            case 'i': {
                r = "INSERT INTO " + target;
                if (!m.sets().empty()) {
                    LOGOS_TRY(auto cs, columns(m.sets()));
                    r += " (" + cs + ")";
                }
                r += overriding(m.overriding());
                if (const QueryRef src = m.source()) {
                    LOGOS_TRY(auto s, query(src));
                    r += " " + s;
                }
                else {
                    r += " DEFAULT VALUES";
                }
                if (m.conflict()) {
                    r += " ON CONFLICT";
                    if (!m.keys().empty()) {
                        bare_ = true;   // its keys and their WHERE name the target's columns alone
                        std::string ks;
                        for (size_t i = 0; i < m.keys().size(); i++) {
                            const ExprRef k = m.keys()[i];
                            auto x = expr(k);
                            if (!x) {
                                bare_ = false;
                                return x;
                            }
                            ks += (i ? ", " : "") + (k.kind() == EK::column ? *x : "(" + *x + ")");
                        }
                        auto w = cond(" WHERE ", m.keys_cond());
                        bare_ = false;
                        LOGOS_TRY(auto wh, std::move(w));
                        r += " (" + ks + ")" + wh;
                    }
                    else if (!m.constraint().empty()) {
                        r += " ON CONSTRAINT " + ident(m.constraint());
                    }
                    if (m.conflict() == 'n') r += " DO NOTHING";
                    else {
                        LOGOS_TRY(auto ss, sets(m.conflict_sets()));
                        LOGOS_TRY(auto w, cond(" WHERE ", m.conflict_cond()));
                        r += " DO UPDATE SET " + ss + w;
                    }
                }
                break;
            }
            case 'u': {
                LOGOS_TRY(auto ss, sets(m.sets()));
                LOGOS_TRY(auto f, others(" FROM "));
                LOGOS_TRY(auto w, cond(" WHERE ", q.where()));
                r = "UPDATE " + target + " SET " + ss + f + w;
                break;
            }
            case 'd': {
                LOGOS_TRY(auto f, others(" USING "));
                LOGOS_TRY(auto w, cond(" WHERE ", q.where()));
                r = "DELETE FROM " + target + f + w;
                break;
            }
            case 'm': {
                LOGOS_TRY(auto f, others(" USING "));
                LOGOS_TRY(auto on, cond(" ON ", q.where()));
                r = "MERGE INTO " + target + f + on;
                for (const ModifyWhenRef w: m.whens()) {
                    r += w.match() == 'm' ? " WHEN MATCHED" : w.match() == 's' ? " WHEN NOT MATCHED BY SOURCE" : " WHEN NOT MATCHED BY TARGET";
                    LOGOS_TRY(auto c, cond(" AND ", w.cond()));
                    r += c + " THEN ";
                    if (w.action() == 'n') r += "DO NOTHING";
                    else if (w.action() == 'd') r += "DELETE";
                    else if (w.action() == 'u') {
                        LOGOS_TRY(auto ss, sets(w.sets()));
                        r += "UPDATE SET " + ss;
                    }
                    else if (w.sets().empty()) r += "INSERT" + overriding(w.overriding()) + " DEFAULT VALUES";
                    else {
                        LOGOS_TRY(auto cs, columns(w.sets()));
                        std::string vs;
                        for (size_t i = 0; i < w.sets().size(); i++) {
                            LOGOS_TRY(auto x, expr(w.sets()[i].value()));
                            vs += (i ? ", " : "") + x;
                        }
                        r += "INSERT (" + cs + ")" + overriding(w.overriding()) + " VALUES (" + vs + ")";
                    }
                }
                break;
            }
            default: return sql_error("XX000", "a query of no command");
        }
        if (!q.items().empty()) {
            LOGOS_TRY(auto xs, items(q));
            r += " RETURNING " + xs;
        }
        return r;
    }

    Expected<std::string> items(QueryRef q)
    {
        std::string r;
        for (size_t i = 0; i < q.items().size(); i++) {
            const ItemRef it = q.items()[i];
            if (i) r += ", ";
            if (it.star()) {
                r += it.star_qual().empty() ? std::string("*") : dotted(it.star_qual()) + ".*";
                continue;
            }
            if (!it.expr()) return sql_error("XX000", "a select item is missing");
            LOGOS_TRY(auto x, expr(it.expr()));
            r += x;
            if (!it.alias().empty()) r += " AS " + ident(it.alias());
        }
        return r;
    }

    Expected<std::string> expr(ExprRef e)
    {
        switch (e.kind()) {
            case EK::literal:
                switch (e.lit()) {
                    case Lit::null: return std::string("NULL");
                    case Lit::string: return sql_quoted(e.text());
                    case Lit::boolean: return std::string(e.text() == "true" ? "TRUE" : "FALSE");
                    case Lit::bitstr:
                        if (e.text().empty()) return sql_error("XX000", "a bit string's text is empty");
                        return std::string(e.text()[0] == 'x' ? "X" : "B") + sql_quoted(e.text().substr(1));
                    case Lit::integer:
                    case Lit::decimal: return e.text();
                }
                return sql_error("XX000", "a literal of no kind");
            case EK::column: {
                std::string q = e.qual().empty() || bare_ ? std::string() : dotted(e.qual()) + ".";
                if (e.star()) {
                    // A range's whole row, as an expression: (t.*). By the range's own name:
                    // the binder takes no schema before it, and one level's ranges are
                    // named apart.
                    std::string_view r = e.text();
                    if (const size_t d = r.rfind('.'); d != std::string_view::npos) r = r.substr(d + 1);
                    return "(" + ident(r) + ".*)";
                }
                return q + ident(e.text());
            }
            case EK::param: return std::format("${}", e.param());
            case EK::unary: {
                LOGOS_TRY(auto a, arg(e, 0));
                std::string op = e.op() == "not" ? std::string("NOT") : op_text(e.op());
                return "(" + op + " " + a + ")";
            }
            case EK::binary: {
                LOGOS_TRY(auto l, arg(e, 0));
                LOGOS_TRY(auto r, arg(e, 1));
                std::string op = e.op() == "and" ? std::string("AND") : e.op() == "or" ? std::string("OR") : op_text(e.op());
                return "(" + l + " " + op + " " + r + ")";
            }
            case EK::func: return func(e);
            case EK::case_: {
                std::string r = "CASE";
                if (!e.args().empty() && e.args()[0]) {
                    LOGOS_TRY(auto o, expr(e.args()[0]));
                    r += " " + o;
                }
                for (size_t i = 1; i + 1 < e.args().size(); i += 2) {
                    LOGOS_TRY(auto w, arg(e, i));
                    LOGOS_TRY(auto t, arg(e, i + 1));
                    r += " WHEN " + w + " THEN " + t;
                }
                if (e.else_()) {
                    LOGOS_TRY(auto x, expr(e.else_()));
                    r += " ELSE " + x;
                }
                return r + " END";
            }
            case EK::cast: {
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY(auto t, type(e.type()));
                return "CAST(" + a + " AS " + t + ")";
            }
            case EK::is: {
                LOGOS_TRY(auto a, arg(e, 0));
                std::string r = "(" + a + " IS " + (e.negated() ? "NOT " : "");
                if (e.op() == "distinct") {
                    LOGOS_TRY(auto b, arg(e, 1));
                    return r + "DISTINCT FROM " + b + ")";
                }
                std::string w(e.op());
                for (auto& c: w) c = char(std::toupper(uint8_t(c)));
                return r + w + ")";
            }
            case EK::between: {
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY(auto lo, arg(e, 1));
                LOGOS_TRY(auto hi, arg(e, 2));
                return "(" + a + (e.negated() ? " NOT" : "") + " BETWEEN " + (e.symmetric() ? "SYMMETRIC " : "") + lo + " AND " + hi + ")";
            }
            case EK::in_list: {
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY(auto xs, list(e.args(), 1));
                return "(" + a + (e.negated() ? " NOT IN (" : " IN (") + xs + "))";
            }
            case EK::like: {
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY(auto p, arg(e, 1));
                const char* op = e.op() == "ilike" ? "ILIKE " : e.op() == "similar" ? "SIMILAR TO " : "LIKE ";
                std::string r = "(" + a + (e.negated() ? " NOT " : " ") + op + p;
                if (e.args().size() > 2 && e.args()[2]) {
                    LOGOS_TRY(auto x, expr(e.args()[2]));
                    r += " ESCAPE " + x;
                }
                return r + ")";
            }
            case EK::exists: {
                LOGOS_TRY(auto q, sub(e));
                return std::string(e.negated() ? "(NOT EXISTS (" : "EXISTS (") + q + (e.negated() ? "))" : ")");
            }
            case EK::subquery: {
                LOGOS_TRY(auto q, sub(e));
                return "(" + q + ")";
            }
            case EK::in_query: {
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY(auto q, sub(e));
                if (!e.text().empty()) {
                    std::string quant = e.text() == "all" ? "ALL" : "ANY";
                    return std::string(e.negated() ? "(NOT " : "(") + a + " " + op_text(e.op()) + " " + quant + " (" + q + "))";
                }
                return "(" + a + (e.negated() ? " NOT IN (" : " IN (") + q + "))";
            }
            case EK::row: {
                LOGOS_TRY(auto xs, list(e.args(), 0));
                return (e.parens() && e.args().size() > 1 ? "(" : "ROW(") + xs + ")";
            }
            case EK::array: {
                if (e.query()) {
                    LOGOS_TRY(auto q, sub(e));
                    return "ARRAY(" + q + ")";
                }
                LOGOS_TRY(auto xs, list(e.args(), 0));
                return "ARRAY[" + xs + "]";
            }
            case EK::subscript: {
                LOGOS_TRY(auto a, arg(e, 0));
                std::string r = (e.parens() ? "(" + a + ")" : a) + "[";
                if (e.args().size() > 1 && e.args()[1]) {
                    LOGOS_TRY(auto lo, expr(e.args()[1]));
                    r += lo;
                }
                if (e.star()) {
                    r += ":";
                    if (e.args().size() > 2 && e.args()[2]) {
                        LOGOS_TRY(auto hi, expr(e.args()[2]));
                        r += hi;
                    }
                }
                return r + "]";
            }
            case EK::any_array: {
                LOGOS_TRY(auto l, arg(e, 0));
                LOGOS_TRY(auto r, arg(e, 1));
                return "(" + l + " " + op_text(e.op()) + " " + (e.text() == "all" ? "ALL" : "ANY") + " (" + r + "))";
            }
            case EK::field: {
                LOGOS_TRY(auto a, arg(e, 0));
                const std::string f = e.star() ? std::string("*") : ident(e.text());
                // a[i].f: a subscript's parentheses are its own (they end a chain a[i][j]).
                if (e.args()[0].kind() == EK::subscript && !e.args()[0].parens()) return a + "." + f;
                return "(" + a + ")." + f;
            }
            case EK::collate: {
                LOGOS_TRY(auto a, arg(e, 0));
                return "(" + a + " COLLATE " + dotted(e.text()) + ")";
            }
            case EK::default_: return std::string("DEFAULT");
            case EK::json_ctor:
            case EK::is_json: return json(e);
        }
        return sql_error("XX000", "an expression of no kind");
    }

private:
    static std::string names(const auto& xs)   // names, or NameRefs
    {
        std::string r;
        for (size_t i = 0; i < xs.size(); i++) r += (i ? ", " : "") + ident(xs[i]);
        return r;
    }

    Expected<std::string> arg(ExprRef e, size_t i)
    {
        if (i >= e.args().size() || !e.args()[i]) return sql_error("XX000", "an operand is missing");
        return expr(e.args()[i]);
    }

    // An expression's operands (ExprRef::Args) or a statement's list (ExprHs).
    Expected<std::string> list(const auto& xs, size_t from = 0)
    {
        std::string r;
        for (size_t i = from; i < xs.size(); i++) {
            const ExprRef e = xs[i];
            if (!e) return sql_error("XX000", "a list's item is missing");
            LOGOS_TRY(auto x, expr(e));
            r += (i > from ? ", " : "") + x;
        }
        return r;
    }

    Expected<std::string> sub(ExprRef e)
    {
        if (!e.query()) return sql_error("XX000", "a subquery's query is missing");
        return query(e.query());
    }

    static Expected<std::string> type(const TypeName& t)
    {
        std::string name = t.name;
        std::string dims;
        while (name.ends_with("[]")) {
            name.resize(name.size() - 2);
            dims += "[]";
        }
        std::string mods;
        if (t.m1 >= 0) mods = std::format("({}{})", t.m1, t.m2 != NoMod ? std::format(", {}", t.m2) : "");
        std::string r;
        // A modifier of a type of several words goes after its first (timestamp(3) with
        // time zone; interval's fields are its name's).
        if (!mods.empty() && (name.starts_with("timestamp ") || name.starts_with("time "))) {
            const size_t sp = name.find(' ');
            r = name.substr(0, sp) + mods + name.substr(sp);
        }
        else if ((name.find(' ') != std::string::npos || name.find('"') != std::string::npos) && type_named(TypeName{name}, nullptr)) {
            r = name + mods;   // as the grammar has it: "double precision", "character varying"
        }
        else {
            r = dotted(name) + mods;
        }
        r += dims;
        if (!t.collation.empty()) r += " COLLATE " + dotted(t.collation);
        return r;
    }

    Expected<std::string> func(ExprRef e)
    {
        static const std::set<std::string_view, std::less<>> niladic = {"current_date", "current_timestamp", "localtimestamp", "localtime",
                                                                        "current_catalog", "current_user", "session_user", "current_role",
                                                                        "user", "current_time", "current_schema"};
        if (e.args().empty() && !e.star() && niladic.contains(e.op()) && !e.over() && !e.filter()) {
            std::string w(e.op());
            for (auto& c: w) c = char(std::toupper(uint8_t(c)));
            return w;
        }
        if (e.sql_syntax()) {
            // SQL's own syntax, as written (M3 Q7).
            std::vector<std::string> xs, bare;
            for (const auto& a: e.args()) {
                if (!a) return sql_error("XX000", "a call's argument is missing");
                LOGOS_TRY(auto x, expr(a));
                bare.push_back(x);
                xs.push_back("(" + x + ")");
            }
            const size_t n = xs.size();
            if (e.op() == "extract" && n == 2 && e.args()[0].kind() == EK::literal) return "EXTRACT(" + sql_quoted(e.args()[0].text()) + " FROM " + xs[1] + ")";
            if (e.op() == "timezone" && n == 2) return "(" + xs[1] + " AT TIME ZONE " + xs[0] + ")";
            if (e.op() == "timezone" && n == 1) return "(" + xs[0] + " AT LOCAL)";
            if ((e.op() == "btrim" || e.op() == "ltrim" || e.op() == "rtrim") && (n == 1 || n == 2)) {
                const char* spec = e.op() == "btrim" ? "BOTH" : e.op() == "ltrim" ? "LEADING" : "TRAILING";
                return std::format("TRIM({} {}FROM {})", spec, n == 2 ? xs[1] + " " : std::string(), xs[0]);
            }
            // Not (a) IN (b): the parser reads that as an IN list (its arguments are expr's,
            // not PostgreSQL's b_expr).
            if (e.op() == "position" && n == 2) return "POSITION(" + bare[1] + " IN " + bare[0] + ")";
            if (e.op() == "substring" && (n == 2 || n == 3)) return "SUBSTRING(" + xs[0] + " FROM " + xs[1] + (n == 3 ? " FOR " + xs[2] : "") + ")";
            if (e.op() == "overlay" && (n == 3 || n == 4)) {
                return "OVERLAY(" + xs[0] + " PLACING " + xs[1] + " FROM " + xs[2] + (n == 4 ? " FOR " + xs[3] : "") + ")";
            }
            if (e.op() == "pg_collation_for" && n == 1) return "COLLATION FOR " + xs[0];
        }
        std::string r = dotted(e.op()) + "(";
        if (e.star()) r += "*";
        else {
            if (e.distinct()) r += "DISTINCT ";
            for (size_t i = 0; i < e.args().size(); i++) {
                if (!e.args()[i]) return sql_error("XX000", "a call's argument is missing");
                if (i) r += ", ";
                if (int(i) == e.variadic()) r += "VARIADIC ";
                if (i < e.arg_names().size() && !e.arg_names()[i].empty()) r += ident(e.arg_names()[i]) + " => ";
                LOGOS_TRY(auto x, expr(e.args()[i]));
                r += x;
            }
            if (!e.agg_order().empty() && !e.within_group()) {
                LOGOS_TRY(auto o, sort(Sorts(e.agg_order())));
                r += " ORDER BY " + o;
            }
        }
        r += ")";
        if (e.within_group()) {   // G18
            LOGOS_TRY(auto o, sort(Sorts(e.agg_order())));
            r += " WITHIN GROUP (ORDER BY " + o + ")";
        }
        LOGOS_TRY(auto t, agg_tail(e));
        return r + t;
    }

    // An aggregate's FILTER and OVER.
    Expected<std::string> agg_tail(ExprRef e)
    {
        std::string r;
        if (e.filter()) {
            LOGOS_TRY(auto f, expr(e.filter()));
            r += " FILTER (WHERE " + f + ")";
        }
        if (const WindowRef ow = e.over()) {
            if (ow.bare()) r += " OVER " + ident(ow.ref());
            else {
                LOGOS_TRY(auto w, window(ow));
                r += " OVER " + w;
            }
        }
        return r;
    }

    static std::string format(const JsonFormat& f)
    {
        if (!f.json) return {};
        return f.encoding.empty() ? std::string(" FORMAT JSON") : " FORMAT JSON ENCODING " + f.encoding;
    }

    // SQL/JSON's constructors, query functions and IS JSON, as the grammar has them.
    static std::string upper(std::string w)
    {
        for (auto& c: w) c = char(std::toupper(uint8_t(c)));
        return w;
    }

    // An SQL/JSON query function's wrapper, quotes, ON EMPTY and ON ERROR.
    Expected<std::string> json_clauses(ExprRef e, const JsonClause& j)
    {
        std::string r;
        if (j.wrapper >= 0) r += j.wrapper == 0 ? " WITHOUT WRAPPER" : j.wrapper == 2 ? " WITH CONDITIONAL WRAPPER" : " WITH WRAPPER";
        if (j.quotes >= 0) r += j.quotes ? " OMIT QUOTES" : " KEEP QUOTES";
        auto behavior = [&](const JsonClause::Behavior& b, const char* on) -> Expected<std::string> {
            if (b.kind.empty()) return std::string();
            if (b.kind == "default") {
                if (b.def < 0) return sql_error("XX000", "an SQL/JSON DEFAULT without its expression");
                LOGOS_TRY(auto d, arg(e, size_t(b.def)));
                return " DEFAULT " + d + on;
            }
            return " " + behavior_word(b.kind) + on;
        };
        LOGOS_TRY(auto be, behavior(j.on_empty, " ON EMPTY"));
        LOGOS_TRY(auto bo, behavior(j.on_error, " ON ERROR"));
        return r + be + bo;
    }

    static std::string behavior_word(const std::string& kind)
    {
        return kind == "empty_array" ? "EMPTY ARRAY" : kind == "empty_object" ? "EMPTY OBJECT" : upper(kind);
    }

    // JSON_TABLE (Q8c): each column with its PATH, the default one too (as PostgreSQL's
    // deparse has it).
    Expected<std::string> json_table(const JsonTable& t)
    {
        LOGOS_TRY(auto c, expr(ExprRef(t.context)));
        LOGOS_TRY(auto p, expr(ExprRef(t.path)));
        std::string r = "JSON_TABLE(" + c + format(t.format) + ", " + p;
        if (!t.path_name.empty()) r += " AS " + ident(t.path_name);
        for (size_t i = 0; i < t.passing.size(); i++) {
            LOGOS_TRY(auto v, expr(ExprRef(t.passing[i])));
            r += (i ? ", " : " PASSING ") + v + (i < t.formats.size() ? format(t.formats[i]) : std::string()) + " AS " + ident(t.names[i]);
        }
        LOGOS_TRY(auto cs, json_table_cols(t.cols));
        r += cs;
        if (!t.on_error.kind.empty()) r += " " + behavior_word(t.on_error.kind) + " ON ERROR";
        return r + ")";
    }

    Expected<std::string> json_table_cols(const std::vector<JsonTableCol>& cs)
    {
        std::string r = " COLUMNS (";
        for (size_t i = 0; i < cs.size(); i++) {
            const auto& c = cs[i];
            if (i) r += ", ";
            if (c.kind == JsonTableCol::K::nested) {
                r += "NESTED PATH " + sql_quoted(c.path) + (c.name.empty() ? std::string() : " AS " + ident(c.name));
                LOGOS_TRY(auto sub, json_table_cols(c.cols));
                r += sub;
                continue;
            }
            r += ident(c.name);
            if (c.kind == JsonTableCol::K::ordinality) {
                r += " FOR ORDINALITY";
                continue;
            }
            if (!c.call) return sql_error("XX000", "a JSON_TABLE column without its function");
            const ExprRef e(c.call);
            const auto j = e.json();
            LOGOS_TRY(auto ty, type(j->ret));
            LOGOS_TRY(auto path, arg(e, 1));
            LOGOS_TRY(auto cl, json_clauses(e, *j));
            r += " " + ty + (c.kind == JsonTableCol::K::exists ? std::string(" EXISTS") : format(j->ret_format)) + " PATH " + path + cl;
        }
        return r + ")";
    }

    Expected<std::string> json(ExprRef e)
    {
        const auto jp = e.json();
        if (!jp) return sql_error("XX000", "an SQL/JSON expression without its clause");
        const JsonClause& j = *jp;
        const std::string unique = j.unique < 0 ? "" : j.unique ? " WITH UNIQUE KEYS" : " WITHOUT UNIQUE KEYS";
        if (e.kind() == EK::is_json) {
            LOGOS_TRY(auto a, arg(e, 0));
            return "(" + a + " IS " + (e.negated() ? "NOT " : "") + "JSON" + (j.form == "value" ? std::string() : " " + upper(j.form)) + unique + ")";
        }
        auto with_format = [&](size_t i) -> Expected<std::string> {
            LOGOS_TRY(auto a, arg(e, i));
            return a + (i < j.formats.size() ? format(j.formats[i]) : std::string());
        };
        std::string returning;
        if (j.returning) {
            LOGOS_TRY(auto t, type(j.ret));
            returning = " RETURNING " + t + format(j.ret_format);
        }
        const std::string on_null = j.absent < 0 ? "" : j.absent ? " ABSENT ON NULL" : " NULL ON NULL";
        if (j.form == "json") {
            LOGOS_TRY(auto a, arg(e, 0));
            return "JSON(" + a + format(j.format) + unique + ")";
        }
        if (j.form == "json_scalar") {
            LOGOS_TRY(auto a, arg(e, 0));
            return "JSON_SCALAR(" + a + ")";
        }
        if (j.form == "json_serialize") {
            LOGOS_TRY(auto a, arg(e, 0));
            return "JSON_SERIALIZE(" + a + format(j.format) + returning + ")";
        }
        if (j.form == "json_object" || j.form == "json_objectagg") {
            std::string r = upper(j.form) + "(";
            for (size_t i = 0; i + 1 < e.args().size(); i += 2) {
                LOGOS_TRY(auto k, arg(e, i));
                LOGOS_TRY(auto v, with_format(i + 1));
                r += (i ? ", " : "") + k + " : " + v;
            }
            r += on_null + unique + returning + ")";
            if (j.form == "json_object") return r;
            LOGOS_TRY(auto t, agg_tail(e));
            return r + t;
        }
        if (j.form == "json_array" || j.form == "json_arrayagg") {
            std::string r = upper(j.form) + "(";
            if (e.query()) {
                LOGOS_TRY(auto q, sub(e));
                return r + q + format(j.format) + returning + ")";
            }
            for (size_t i = 0; i < e.args().size(); i++) {
                LOGOS_TRY(auto v, with_format(i));
                r += (i ? ", " : "") + v;
            }
            if (!e.agg_order().empty()) {
                LOGOS_TRY(auto o, sort(Sorts(e.agg_order())));
                r += " ORDER BY " + o;
            }
            r += on_null + returning + ")";
            if (j.form == "json_array") return r;
            LOGOS_TRY(auto t, agg_tail(e));
            return r + t;
        }
        if (j.form == "json_query" || j.form == "json_value" || j.form == "json_exists") {
            if (!j.column.empty()) return sql_error("XX000", "a JSON_TABLE column's function out of its COLUMNS");
            LOGOS_TRY(auto c, with_format(0));
            LOGOS_TRY(auto path, arg(e, 1));
            std::string r = upper(j.form) + "(" + c + ", " + path;
            for (size_t k = 0; k < j.names.size(); k++) {
                LOGOS_TRY(auto v, with_format(2 + k));
                r += (k ? ", " : " PASSING ") + v + " AS " + ident(j.names[k]);
            }
            r += returning;
            LOGOS_TRY(auto cl, json_clauses(e, j));
            return r + cl + ")";
        }
        return not_printed("SQL/JSON's " + j.form);
    }

    Expected<std::string> sort(Sorts xs)
    {
        std::string r;
        for (size_t i = 0; i < xs.size(); i++) {
            if (!xs[i].expr()) return sql_error("XX000", "a sort key is missing");
            LOGOS_TRY(auto x, expr(xs[i].expr()));
            r += (i ? ", " : "") + x + (xs[i].desc() ? " DESC" : "");
            if (xs[i].nulls() == 1) r += " NULLS FIRST";
            if (xs[i].nulls() == 2) r += " NULLS LAST";
        }
        return r;
    }

    Expected<std::string> window(WindowRef w)
    {
        std::vector<std::string> parts;
        if (!w.ref().empty()) parts.push_back(ident(w.ref()));
        if (!w.partition().empty()) {
            LOGOS_TRY(auto p, list(w.partition()));
            parts.push_back("PARTITION BY " + p);
        }
        if (!w.order().empty()) {
            LOGOS_TRY(auto o, sort(w.order()));
            parts.push_back("ORDER BY " + o);
        }
        if (w.mode() != FrameMode::none) {
            std::string f = w.mode() == FrameMode::rows ? "ROWS " : w.mode() == FrameMode::range ? "RANGE " : "GROUPS ";
            LOGOS_TRY(auto s, bound(w.start()));
            if (w.between()) {
                LOGOS_TRY(auto en, bound(w.end()));
                f += "BETWEEN " + s + " AND " + en;
            }
            else {
                f += s;
            }
            if (w.exclude() == 'c') f += " EXCLUDE CURRENT ROW";
            else if (w.exclude() == 'g') f += " EXCLUDE GROUP";
            else if (w.exclude() == 't') f += " EXCLUDE TIES";
            else if (w.exclude() == 'n') f += " EXCLUDE NO OTHERS";
            parts.push_back(f);
        }
        std::string r = "(";
        for (size_t i = 0; i < parts.size(); i++) r += (i ? " " : "") + parts[i];
        return r + ")";
    }

    Expected<std::string> bound(const WindowRef::Bound& b)
    {
        switch (b.kind) {
            case BoundKind::unbounded_preceding: return std::string("UNBOUNDED PRECEDING");
            case BoundKind::unbounded_following: return std::string("UNBOUNDED FOLLOWING");
            case BoundKind::current: return std::string("CURRENT ROW");
            case BoundKind::preceding:
            case BoundKind::following: {
                if (!b.n) return sql_error("XX000", "a frame bound's offset is missing");
                LOGOS_TRY(auto x, expr(b.n));
                return x + (b.kind == BoundKind::preceding ? " PRECEDING" : " FOLLOWING");
            }
        }
        return sql_error("XX000", "a frame bound of no kind");
    }

    Expected<std::string> select(QueryRef q)
    {
        std::string r = "SELECT ";
        if (!q.distinct_on().empty()) {
            LOGOS_TRY(auto d, list(q.distinct_on()));
            r += "DISTINCT ON (" + d + ") ";
        }
        else if (q.distinct()) {
            r += "DISTINCT ";
        }
        LOGOS_TRY(auto xs, items(q));
        r += xs;
        if (!q.from().empty()) {
            r += " FROM ";
            for (size_t i = 0; i < q.from().size(); i++) {
                if (!q.from()[i]) return sql_error("XX000", "a FROM item is missing");
                LOGOS_TRY(auto t, range(q.from()[i]));
                r += (i ? ", " : "") + t;
            }
        }
        if (q.where()) {
            LOGOS_TRY(auto w, expr(q.where()));
            r += " WHERE " + w;
        }
        if (!q.group().empty() || q.has_grouping_sets()) {
            if (!q.has_grouping_sets()) {
                LOGOS_TRY(auto g, list(q.group()));
                r += " GROUP BY " + g;
            }
            else {
                r += " GROUP BY GROUPING SETS (";
                const auto gsets = q.grouping_sets();
                for (size_t i = 0; i < gsets.size(); i++) {
                    r += i ? ", (" : "(";
                    const auto& set = gsets[i];
                    for (size_t j = 0; j < set.size(); j++) {
                        if (set[j] < 0 || size_t(set[j]) >= q.group().size() || !q.group()[size_t(set[j])]) {
                            return sql_error("XX000", "a grouping set's expression is missing");
                        }
                        LOGOS_TRY(auto x, expr(q.group()[size_t(set[j])]));
                        r += (j ? ", " : "") + x;
                    }
                    r += ")";
                }
                r += ")";
            }
        }
        if (q.having()) {
            LOGOS_TRY(auto h, expr(q.having()));
            r += " HAVING " + h;
        }
        if (!q.windows().empty()) {
            r += " WINDOW ";
            const Windows ws = q.windows();
            for (size_t i = 0; i < ws.size(); i++) {
                LOGOS_TRY(auto w, window(ws[i]));
                r += (i ? ", " : "") + ident(ws[i].name()) + " AS " + w;
            }
        }
        return r;
    }

    // A FROM item's alias and column aliases (a column definition list's names and types).
    Expected<std::string> alias_of(RangeRef t)
    {
        const bool named = !t.alias().empty() && t.alias() != "*subquery*";
        if (t.has_col_defs()) {
            std::string r = named ? " AS " + ident(t.alias()) + "(" : std::string(" AS (");
            for (size_t i = 0; i < t.col_defs().size(); i++) {
                LOGOS_TRY(auto ty, type(t.col_defs()[i].type));
                r += (i ? ", " : "") + ident(t.col_defs()[i].name) + " " + ty;
            }
            return r + ")";
        }
        if (!named && t.col_aliases().empty()) return std::string();
        std::string r = " AS " + (named ? ident(t.alias()) : ident(t.name()));
        if (!t.col_aliases().empty()) r += "(" + names(t.col_aliases()) + ")";
        return r;
    }

    Expected<std::string> range(RangeRef t)
    {
        switch (t.kind()) {
            case TableRef::K::table: {
                std::string r = t.only() ? "ONLY " : "";
                r += t.schema().empty() ? ident(t.name()) : ident(t.schema()) + "." + ident(t.name());
                LOGOS_TRY(auto a, alias_of(t));
                return r + a;
            }
            case TableRef::K::subquery: {
                if (!t.query()) return sql_error("XX000", "a subquery range's query is missing");
                LOGOS_TRY(auto q, query(t.query()));
                LOGOS_TRY(auto a, alias_of(t));
                return std::string(t.lateral() ? "LATERAL (" : "(") + q + ")" + a;
            }
            case TableRef::K::program: return sql_error("XX000", "a Datalog program among other FROM items");
            case TableRef::K::join: {
                if (!t.left() || !t.right()) return sql_error("XX000", "a join's side is missing");
                LOGOS_TRY(auto l, range(t.left()));
                LOGOS_TRY(auto r, range(t.right()));
                const char* kind = t.join() == JoinKind::left ? "LEFT JOIN " : t.join() == JoinKind::right ? "RIGHT JOIN "
                                 : t.join() == JoinKind::full ? "FULL JOIN " : t.join() == JoinKind::cross ? "CROSS JOIN " : "JOIN ";
                std::string j = "(" + l + (t.natural() ? " NATURAL " : " ") + kind + r;
                if (t.on()) {
                    LOGOS_TRY(auto on, expr(t.on()));
                    j += " ON " + on;
                }
                else if (!t.using_cols().empty() && !t.natural()) {
                    j += " USING (" + names(t.using_cols()) + ")";
                }
                j += ")";
                if (!t.alias().empty()) {
                    j += " AS " + ident(t.alias());
                    if (!t.col_aliases().empty()) j += "(" + names(t.col_aliases()) + ")";
                }
                return j;
            }
            case TableRef::K::function: {
                if (const auto jt = t.jtable()) {
                    LOGOS_TRY(auto r, json_table(*jt));
                    LOGOS_TRY(auto a, alias_of(t));
                    return r + a;
                }
                std::string r = t.lateral() ? "LATERAL " : "";
                r += (t.schema().empty() ? std::string() : ident(t.schema()) + ".") + ident(t.name()) + "(";
                for (size_t i = 0; i < t.args().size(); i++) {
                    if (!t.args()[i]) return sql_error("XX000", "a FROM function's argument is missing");
                    if (i) r += ", ";
                    if (int(i) == t.variadic()) r += "VARIADIC ";
                    if (i < t.arg_names().size() && !t.arg_names()[i].empty()) r += ident(t.arg_names()[i]) + " => ";
                    LOGOS_TRY(auto x, expr(t.args()[i]));
                    r += x;
                }
                r += ")";
                if (t.ordinality()) r += " WITH ORDINALITY";
                LOGOS_TRY(auto a, alias_of(t));
                return r + a;
            }
        }
        return sql_error("XX000", "a FROM item of no kind");
    }
};

}   // namespace

Expected<std::string> binder_impl::program_sql(RangeRef t, const std::vector<std::string>& cols,
                                               const std::function<std::pair<std::string, std::string>(RangeRef)>& name)
{
    std::vector<DatalogTableNames> now;
    for (const auto& in: t.program_inputs()) {
        DatalogTableNames x;
        if (in.query.from().size() != 1) return sql_error("XX000", "a .table's query is not of one relation");
        std::tie(x.schema, x.name) = name(in.query.from()[0]);
        for (const ItemRef it: in.query.items()) {
            ExprRef e = it.expr();
            if (e && e.kind() != EK::column && !e.args().empty()) e = e.args()[0];   // coalesce(column, constant), column IS NULL
            if (!e || e.kind() != EK::column) return sql_error("XX000", "a .table's column is none");
            x.columns.emplace_back(e.text());
        }
        now.push_back(std::move(x));
    }
    auto text = rename_tables(t.program_text(), now);
    if (!text) return sql_error(text.error().code, text.error().what);
    std::string r = "DATALOG " + (text->find("$$") == std::string::npos && !text->ends_with('$') ? "$$" + *text + "$$" : sql_quoted(*text));
    if (!cols.empty()) {
        r += " AS (";
        for (size_t i = 0; i < cols.size(); i++) r += (i ? ", " : "") + ident(cols[i]);
        r += ")";
    }
    return r;
}

Expected<std::string> query_sql(QueryRef q)
{
    return Printer().query(q);
}

Expected<std::string> query_expr_sql(ExprRef e)
{
    return Printer().expr(e);
}

Expected<std::string> body_sql(char body_kind, const std::vector<QueryH>& stmts)
{
    if (body_kind == 'r') {
        if (stmts.size() != 1 || !stmts[0] || stmts[0]->items().size() != 1 || !stmts[0]->items()[0].expr()) {
            return sql_error("XX000", "a RETURN body's tree is not one query of one expression");
        }
        return Printer().expr(stmts[0]->items()[0].expr());
    }
    if (body_kind != 'a') return sql_error("XX000", "a body of no SQL-standard kind");
    std::string r = " ";
    for (const auto& q: stmts) {
        if (!q) return sql_error("XX000", "a BEGIN ATOMIC body's statement is missing");
        LOGOS_TRY(auto x, Printer().query(*q));
        r += x + "; ";
    }
    return r;
}

}   // namespace memoria::sql
