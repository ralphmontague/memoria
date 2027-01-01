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

#include <memoria/sql/datalog_names.hpp>

#include <memoria/ee/analysis.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <set>
#include <tuple>

namespace memoria::sql {

namespace {

struct Infer {
    const std::vector<ee::Rule>& rules;
    RelationKinds& rels;
    bool changed{};

    using Env = std::map<std::string, ColumnKind, std::less<>>;

    // A field of a fact or a record, whose kind is told by its name.
    static ColumnKind read(const ee::Expr& e)
    {
        using K = ee::Kind;
        for (const K k: {K::number, K::unsigned_, K::float_, K::symbol}) {
            if (e.text == ee::to_string(k)) return {k, e.domain, true};
        }
        return {};
    }
    static bool known(const Env& env, const std::string& v)
    {
        const auto at = env.find(v);
        return at != env.end() && at->second.known;
    }
    static bool put(Env& env, const std::string& v, ColumnKind t)
    {
        if (!t.known || known(env, v)) return false;
        env[v] = std::move(t);
        return true;
    }
    ColumnKind type(const ee::Expr& e, Env& env)
    {
        using K = ee::Kind;
        auto is = [](K k) { return ColumnKind{k, {}, true}; };
        switch (e.op) {
            case ee::ExprOp::var: {
                auto it = env.find(e.name);
                return it == env.end() ? ColumnKind{} : it->second;
            }
            case ee::ExprOp::constant:
                return is(e.literal_string ? K::symbol : e.literal_float ? K::float_ : e.literal_unsigned ? K::unsigned_ : K::number);
            case ee::ExprOp::aggregate: {
                if (e.name == "count") return is(K::number);
                if (e.name == "mean") return is(K::float_);
                Env in = env;
                body(e.body, in);
                return e.args.empty() || !e.args[0] ? ColumnKind{} : type(*e.args[0], in);
            }
            case ee::ExprOp::functor: {
                static const std::map<std::string, K, std::less<>> fixed{
                    {"cat", K::symbol}, {"substr", K::symbol}, {"to_string", K::symbol}, {"strlen", K::number}, {"ord", K::number}, {"to_number", K::number},
                    {"to_float", K::float_}, {"to_unsigned", K::unsigned_}, {"autoinc", K::number}, {"bits", K::number}, {"lot", K::number},
                    {"@pack", K::number}, {"path", K::unsigned_}, {"steps", K::symbol}, {"len", K::number}, {"up", K::unsigned_}, {"common", K::unsigned_}};
                if (e.name == "@pack" && ee::Program::is_fact_type(e.text)) return {K::number, {}, true, std::string(ee::Program::FACT)};
                if (e.name == "@rf" && !e.text.empty()) return read(e);
                if (auto it = fixed.find(e.name); it != fixed.end()) return is(it->second);
                std::optional<ColumnKind> first;
                for (const auto& a: e.args) {
                    ColumnKind t = type(*a, env);
                    if (!t.known) continue;
                    // One time less another is a number.
                    if (first && e.name == "-" && !first->domain.empty() && !t.domain.empty()) return is(K::number);
                    if (!first || (first->domain.empty() && !t.domain.empty())) first = std::move(t);
                }
                return first.value_or(ColumnKind{});
            }
            default: return {};
        }
    }
    static bool aggregates(const ee::Expr& e)
    {
        return e.op == ee::ExprOp::aggregate || std::ranges::any_of(e.args, [](const ee::ExprPtr& a) { return a && aggregates(*a); });
    }
    // What the body says of its variables, until it says nothing new. An aggregate has a body of its own: after all else, and no
    // more once its variable is known, for each of those within it would be walked as many times more.
    void body(const std::vector<ee::Literal>& ls, Env& env)
    {
        const auto said = [&](bool of_aggregates) {
            bool more = false;
            for (const auto& l: ls) {
                if (l.kind == ee::LitKind::atom && !of_aggregates) {
                    auto it = rels.find(l.atom.rel);
                    if (it == rels.end()) continue;
                    for (size_t i = 0; i < l.atom.args.size() && i < it->second.size(); i++) {
                        if (l.atom.args[i]->op == ee::ExprOp::var) more |= put(env, l.atom.args[i]->name, it->second[i]);
                    }
                }
                else if (l.kind == ee::LitKind::constraint && l.cond && l.cond->op == ee::ExprOp::functor && l.cond->name == "=" && l.cond->args.size() == 2) {
                    for (const size_t i: {0u, 1u}) {
                        const auto &v = *l.cond->args[i], &is = *l.cond->args[1 - i];
                        if (v.op == ee::ExprOp::var && aggregates(is) == of_aggregates && !known(env, v.name)) more |= put(env, v.name, type(is, env));
                    }
                }
            }
            return more;
        };
        do {
            while (said(false)) {}
        } while (said(true));
    }
    void run()
    {
        do {
            changed = false;
            for (const auto& rule: rules) {
                auto it = rels.find(rule.head.rel);
                if (it == rels.end()) continue;
                Env env;
                body(rule.body, env);
                for (size_t i = 0; i < rule.head.args.size() && i < it->second.size(); i++) {
                    if (it->second[i].known) continue;
                    ColumnKind t = type(*rule.head.args[i], env);
                    if (t.known) it->second[i] = std::move(t), changed = true;
                }
            }
        } while (changed);
    }
};

}

void infer_kinds(const std::vector<ee::Rule>& rules, RelationKinds& relations) { Infer{rules, relations}.run(); }

std::string kind_word(const ColumnKind& t)
{
    if (!t.record.empty()) return t.record;
    if (!t.domain.empty()) return t.domain;
    switch (t.kind) {
        case ee::Kind::float_: return "float";
        case ee::Kind::symbol: return "symbol";
        case ee::Kind::unsigned_: return "unsigned";
        default: return "number";
    }
}

std::vector<std::string> head_columns(const ee::Atom& head, std::string_view no_name)
{
    if (!head.names.empty()) return head.names;
    std::vector<std::string> r(head.args.size());
    for (size_t i = 0; i < r.size(); i++) {
        const ee::Expr& e = *head.args[i];
        if (e.op == ee::ExprOp::var && (no_name.empty() || !e.name.starts_with(no_name)) && !std::ranges::contains(r, e.name)) r[i] = e.name;
    }
    for (size_t i = 0; i < r.size(); i++) {
        if (!r[i].empty()) continue;
        std::string c = std::format("c{}", i + 1);
        while (std::ranges::contains(r, c)) c += "_";
        r[i] = std::move(c);
    }
    return r;
}

std::vector<const ee::Atom*> naming_heads(const ee::Program& p)
{
    const auto variables = [](const ee::Atom& h) { return std::ranges::count_if(h.args, [](const auto& x) { return x->op == ee::ExprOp::var; }); };
    std::vector<const ee::Atom*> all;
    for (const auto& r: p.rules) {
        const ee::Atom& h = r.head;
        if (p.find_rel(h.rel) >= 0 || h.rel == "sys_over") continue;
        const auto d = std::ranges::find(all, h.rel, [](const ee::Atom* a) -> const std::string& { return a->rel; });
        if (d == all.end()) all.push_back(&h);
        else if ((*d)->names.empty() && (!h.names.empty() || variables(h) > variables(**d))) *d = &h;
    }
    return all;
}

std::optional<DatalogError> stray_null(const std::vector<ee::Rule>& rules, const std::function<bool(const ee::Atom&)>& table)
{
    std::optional<DatalogError> bad;
    std::function<void(const std::vector<ee::Literal>&)> body;
    const std::function<void(const ee::ExprPtr&)> expr = [&](const ee::ExprPtr& e) {
        if (!e || bad) return;
        if (e->op == ee::ExprOp::var && e->name == "null") {
            bad = DatalogError{e->loc, "null stands for a column of a table only: orders(customer: null)", "42601",
                               "A relation of the program has no NULLs, and no value is equal to one. _ is for any value."};
        }
        for (const auto& x: e->args) expr(x);
        body(e->body);
    };
    const auto atom = [&](const ee::Atom& a, bool of_table) {
        for (const auto& x: a.args) if (!of_table || x->op != ee::ExprOp::var) expr(x);
    };
    body = [&](const std::vector<ee::Literal>& ls) {
        for (const auto& l: ls) {
            expr(l.cond);
            if (l.kind != ee::LitKind::constraint) atom(l.atom, table(l.atom));
        }
    };
    for (const auto& r: rules) {
        atom(r.head, false);
        body(r.body);
    }
    return bad;
}

DatalogError CompleteProgram::in_source(DatalogError e) const
{
    if (!e.loc.line || !e.file.empty()) return e;
    const size_t off = datalog_offset(text, e.loc);
    e.loc = {};
    if (off >= body) return e;
    size_t shift = 0, at = off;          // the text is so much longer than the source up to here
    for (const Edit& x: edits) {
        if (off < x.at + shift) break;
        if (off < x.at + shift + x.text.size()) {
            at = x.at + shift;
            break;
        }
        shift += x.text.size() - x.length;
    }
    at = read.origin(at - shift);
    e.loc = place_of(source, at);
    return e;
}

std::pair<std::string, std::string> catalog_name(std::string_view name)
{
    std::string r(name);
    for (char& c: r) c = char(std::tolower(uint8_t(c)));
    const size_t dot = r.find('.');
    return dot == r.npos ? std::pair(std::string(), r) : std::pair(r.substr(0, dot), r.substr(dot + 1));
}

ee::Loc place_of(std::string_view source, size_t at) noexcept
{
    const std::string_view before = source.substr(0, at);
    const size_t line = before.rfind('\n');
    return {uint32_t(std::ranges::count(before, '\n') + 1), uint32_t(before.size() - (line == before.npos ? 0 : line + 1) + 1)};
}

namespace {

class Completing {
public:
    Completing(std::string_view source, std::string_view view, const CatalogLookup& catalog, const DatalogLibrary* library, bool sides): view_(view), catalog_(catalog), library_(library), sides_(sides)
    {
        out_.source = source;
    }

    using Made = std::expected<CompleteProgram, DatalogError>;
    Expected<Made> run()
    {
        auto view = parse_datalog_view(out_.source, library_, sides_, &lacks_);
        if (!view) return Made(std::unexpected(std::move(view.error())));
        for (const auto& r: view->program.rels) taken_.insert(r.name);
        for (const auto& r: view->program.rules) taken_.insert(r.head.rel);
        for (const auto& a: lacks_.atoms) used_.insert(a.rel);
        out_.read = lacks_.text;
        LOGOS_TRY_VOID(written(view->tables));
        LOGOS_TRY_VOID(tables());
        if (bad_) return Made(std::unexpected(std::move(*bad_)));
        assemble();
        finish();
        if (bad_) return Made(std::unexpected(std::move(*bad_)));
        return Made(std::move(out_));
    }

private:
    // The same columns of a table for all atoms that ask the same of NULLs.
    struct Reads {
        std::string rel;
        std::set<size_t> columns, not_null, null;
        std::set<size_t> asked;             // whether they are NULL, in columns of their own after the others; the value is a constant then

        bool alike(const Reads& x) const { return not_null == x.not_null && null == x.null && asked == x.asked; }
    };
    struct Table {
        std::string schema, name;
        FoundRelation has;
        std::vector<Reads> reads;
    };

    std::string_view view_;
    const CatalogLookup& catalog_;
    const DatalogLibrary* library_;
    bool sides_;
    CompleteProgram out_;
    OpenProgram lacks_;
    std::set<std::string, std::less<>> taken_, used_;
    std::map<std::string, Table, std::less<>> tables_;
    std::vector<Table*> order_;
    RelationKinds written_;            // of the tables that the program names by .table
    std::optional<DatalogError> bad_;

    void refuse(ee::Loc at, std::string what, std::string code, std::string hint = {})
    {
        if (!bad_) bad_ = DatalogError{at, std::move(what), std::move(code), std::move(hint)};
    }

    Expected<void> written(const std::vector<DatalogTable>& tables)
    {
        for (const auto& t: tables) {
            LOGOS_TRY(const auto has, catalog_(t.schema, t.name));
            auto& ks = written_[t.rel];
            for (const auto& c: t.columns) {
                auto& k = ks.emplace_back();
                if (c.tells()) k = kind_of(TypeId::boolean);
                else if (const auto is = has ? std::ranges::find(has->columns, c.name, &FoundRelation::Column::name) : std::vector<FoundRelation::Column>::const_iterator(); has && is != has->columns.end()) k = kind_of(is->type);
            }
        }
        return {};
    }

    Expected<void> tables()
    {
        std::map<size_t, std::string_view> seen;     // a component's atoms are read once for each instance
        for (const auto& a: lacks_.atoms) {
            if (a.head || (taken_.contains(a.rel) && !tables_.contains(a.rel)) || a.rel == "now" || a.rel == "sys_over") continue;
            const auto [at, fresh] = seen.try_emplace(a.at, a.rel);
            if (!fresh) continue;
            LOGOS_TRY(Table* const t, table(a));
            if (!t) return {};
            reads(a, *t);
            if (bad_) return {};
        }
        return {};
    }

    Expected<Table*> table(const OpenProgram::Atom& a)
    {
        if (const auto it = tables_.find(a.rel); it != tables_.end()) return &it->second;
        Table t;
        std::tie(t.schema, t.name) = catalog_name(a.rel);
        std::optional<FoundRelation> has;
        if (!t.name.contains('.')) { LOGOS_TRY(has, catalog_(t.schema, t.name)); }
        if (!has) {
            ee::Program p;
            for (const auto& n: taken_) p.rels.emplace_back().name = n;
            std::string near;
            for (const auto& n: ee::near_names(p, a.rel)) near += std::format("{}'{}'", near.empty() ? "; did you mean " : " or ", n);
            refuse(a.loc, std::format("relation '{}' is not declared{}{}", a.rel, near, near.empty() ? "" : "?"), "42P01",
                   "It stands at no rule's beginning, and SQL has no table or view of that name" + std::string(t.schema.empty() ? " on the search path." : "."));
            return nullptr;
        }
        t.has = std::move(*has);
        Table* const r = &tables_.emplace(a.rel, std::move(t)).first->second;
        order_.push_back(r);
        return r;
    }

    void reads(const OpenProgram::Atom& a, Table& t)
    {
        using Is = OpenProgram::Arg::Is;
        const auto& has = t.has.columns;
        const auto names = [&] {
            std::string r;
            for (const auto& c: has) r += (r.empty() ? "" : ", ") + c.name;
            return r;
        };
        const bool by_place = !a.args.empty() && a.args[0].column.empty();
        if (a.args.empty() || (by_place && a.args.size() != has.size())) {
            return refuse(a.loc, std::format("'{}' has {} {}, {} given", a.rel, has.size(), has.size() == 1 ? "column" : "columns", a.args.size()), "42601",
                          std::format("Name those that are wanted, {}({}: x): its columns are {}.", a.rel, table_word_text(has.empty() ? "c" : has[0].name), names()));
        }
        Reads want;
        std::vector<size_t> columns;
        for (size_t i = 0; i < a.args.size(); i++) {
            const auto& x = a.args[i];
            const size_t c = by_place ? i : column_of(x.column, has.size(), [&](size_t k) -> std::string_view { return has[k].name; });
            const ee::Loc at = place_of(out_.source, out_.read.origin(begins(x)));
            if (c == has.size()) return refuse(at, std::format("relation '{}' has no column '{}'", a.rel, x.column), "42703", "Its columns are " + names() + ".");
            if (std::ranges::contains(columns, c)) {
                return refuse(at, std::format("column '{}' of '{}' is given twice", x.column, a.rel), "42703", "Two conditions on a column are written after the atom: x = y.");
            }
            columns.push_back(c);
            if (x.is == Is::any) continue;
            want.columns.insert(c);
            if (x.is == Is::null) {
                want.null.insert(c);
                continue;
            }
            if (!readable(a, has[c], at)) return;
            if (!has[c].not_null) want.not_null.insert(c);
        }
        // How many rows there are is asked of rows that can be told apart.
        if (a.counted) {
            std::vector<size_t> all = t.has.key;
            for (size_t c = 0; t.has.key.empty() && c < has.size(); c++) all.push_back(c);
            for (const size_t c: all) {
                if (want.columns.contains(c)) continue;
                if (!readable(a, has[c], a.loc)) return;
                if (!has[c].not_null) want.asked.insert(c);
                want.columns.insert(c);
            }
        }
        // An atom that asks for nothing but a row.
        if (want.columns.empty()) {
            size_t c = has.size();
            for (size_t k = 0; c == has.size() && k < has.size(); k++) c = has[k].not_null && datalog_kind(has[k].type) ? k : c;
            if (c == has.size()) want.asked.insert(0);
            else want.columns.insert(c);
        }
        auto r = std::ranges::find_if(t.reads, [&](const Reads& x) { return x.alike(want); });
        if (r == t.reads.end()) {
            want.rel = name_of(a.rel);
            r = t.reads.insert(t.reads.end(), std::move(want));
        }
        else r->columns.insert(want.columns.begin(), want.columns.end());
        edit(a, t, *r, columns);
    }

    bool readable(const OpenProgram::Atom& a, const FoundRelation::Column& c, ee::Loc at)
    {
        if (datalog_kind(c.type)) return true;
        refuse(at, std::format("column \"{}\" of \"{}\" is {}, which a Datalog program cannot read yet", c.name, a.rel, c.type_name), "0A000",
               "It reads integers, real, double precision, numeric, text, varchar, boolean, uuid, dates, times and timestamps: make a view that casts "
               "the column to one of them, and name the view.");
        return false;
    }

    // A relation's name for these rows of the table: the table's own first.
    std::string name_of(std::string_view rel)
    {
        const size_t dot = rel.find('.');
        const std::string own(dot == rel.npos ? rel : rel.substr(dot + 1));
        std::string r = own;
        for (int i = 2; taken_.contains(r) || (r != rel && used_.contains(r)); i++) r = std::format("{}_{}", own, i);
        taken_.insert(r);
        return r;
    }

    size_t begins(const OpenProgram::Arg& x) const
    {
        size_t at = x.at;
        while (at < x.end && std::isspace(uint8_t(out_.read.text[at]))) at++;
        return at;
    }

    // The name of the column that says whether the table's column `c` is NULL: no other column's.
    static std::string asked_name(const Table& t, size_t c)
    {
        std::string n = std::format("null_{}", c + 1);
        while (std::ranges::contains(t.has.columns, n, &FoundRelation::Column::name)) n += '_';
        return n;
    }

    // A constant of the type, as `or` takes it: which one does not matter.
    static std::string_view any_value(TypeId t)
    {
        switch (t) {
            case TypeId::boolean: return "\"false\"";
            case TypeId::date: case TypeId::timestamp: case TypeId::timestamptz: return "\"epoch\"";
            case TypeId::time: return "\"00:00\"";
            case TypeId::uuid: return "\"00000000-0000-0000-0000-000000000000\"";
            case TypeId::numeric: return "\"0\"";
            default: return datalog_kind(t) == ee::Kind::symbol ? "\"\"" : "0";
        }
    }

    // The types of the relation's columns.
    static std::vector<TypeId> types_of(const Table& t, const Reads& r)
    {
        std::vector<TypeId> ts;
        for (const size_t c: r.columns) ts.push_back(r.null.contains(c) ? TypeId::boolean : t.has.columns[c].type);
        ts.resize(ts.size() + r.asked.size(), TypeId::boolean);
        return ts;
    }

    // The atom by its columns' names: what it does not ask for goes.
    void edit(const OpenProgram::Atom& a, const Table& t, const Reads& r, const std::vector<size_t>& columns)
    {
        using Is = OpenProgram::Arg::Is;
        if (r.rel != a.rel) out_.edits.push_back({a.at, a.end - a.at, r.rel});
        const auto stays = [&](size_t i) { return a.args[i].is == Is::value; };
        size_t first = 0;
        while (first < a.args.size() && !stays(first)) first++;
        if (first == a.args.size()) {
            out_.edits.push_back({a.args[0].at, a.args.back().end - a.args[0].at, (r.columns.empty() ? asked_name(t, *r.asked.begin()) : table_word_text(t.has.columns[*r.columns.begin()].name)) + ": _"});
            return;
        }
        if (first) out_.edits.push_back({a.args[0].at, a.args[first].at - a.args[0].at, ""});
        for (size_t i = first; i < a.args.size(); i++) {
            if (!stays(i)) out_.edits.push_back({a.args[i - 1].end, a.args[i].end - a.args[i - 1].end, ""});
            else if (a.args[i].column.empty()) out_.edits.push_back({begins(a.args[i]), 0, table_word_text(t.has.columns[columns[i]].name) + ": "});
        }
    }

    // The text with its tables.
    void assemble()
    {
        std::ranges::stable_sort(out_.edits, {}, &CompleteProgram::Edit::at);
        const std::string& was = out_.read.text;
        size_t from = 0;
        for (const auto& e: out_.edits) {
            out_.text.append(was, from, e.at - from);
            out_.text += e.text;
            from = e.at + e.length;
        }
        out_.text.append(was, from);
        std::ranges::replace(out_.text, ProgramText::NameDot, '.');
        out_.body = out_.text.size();
        if (!out_.text.ends_with('\n')) out_.text += '\n';
        for (const Table* t: order_) {
            for (const Reads& r: t->reads) {
                out_.text += ".table " + (t->schema.empty() ? "" : table_word_text(t->schema) + ".") + table_word_text(t->name) + (r.rel == t->name ? "" : " as " + r.rel) + "(";
                out_.types.push_back(types_of(*t, r));
                std::string_view sep;
                for (const size_t c: r.columns) {
                    const auto& is = t->has.columns[c];
                    out_.text += std::format("{}{}{}", sep, table_word_text(is.name), r.null.contains(c) ? " null" : r.not_null.contains(c) ? " not null" : "");
                    if (r.asked.contains(c)) out_.text += std::format(" or {}", any_value(is.type));
                    sep = ", ";
                }
                for (const size_t c: r.asked) {
                    out_.text += std::format("{}{} as {} is null", sep, table_word_text(t->has.columns[c].name), asked_name(*t, c));
                    sep = ", ";
                }
                out_.text += ")\n";
            }
        }
    }

    // The declarations and the output.
    void finish()
    {
        OpenProgram open;
        auto v = parse_datalog_view(out_.text, library_, sides_, &open);
        if (!v) {
            bad_ = out_.in_source(std::move(v.error()));
            return;
        }
        ee::Program& p = v->program;
        if (auto e = stray_null(p.rules, [](const ee::Atom&) { return false; })) {
            bad_ = out_.in_source(std::move(*e));
            return;
        }
        const auto wrong = [&](ee::Loc at, std::string what, std::string code, std::string hint = {}) {
            bad_ = out_.in_source(DatalogError{at, std::move(what), std::move(code), std::move(hint)});
        };
        RelationKinds kinds;
        for (const auto& d: p.rels) {
            auto& ks = kinds[d.name];
            for (const auto& a: d.attrs) ks.push_back({a.kind, a.domain, true, a.record});
        }
        for (const Table* t: order_) {
            for (const Reads& r: t->reads) {
                size_t i = 0;
                for (const TypeId x: types_of(*t, r)) kinds[r.rel][i++] = kind_of(x);
            }
        }
        for (auto& [rel, ks]: written_) kinds[rel] = ks;

        const auto derived = naming_heads(p);
        for (const auto* h: derived) {
            if (h->rel.contains('.')) return wrong(h->loc, std::format("relation '{}' is not declared", h->rel), "42P01", "Rules derive relations of their own, whose names have no dot.");
        }
        std::map<std::string, std::vector<ee::Attr>, std::less<>> columns;
        for (const auto* d: derived) {
            auto& as = columns[d->rel];
            for (auto& n: head_columns(*d)) {
                if (!std::ranges::all_of(n, [](char c) { return std::isalnum(uint8_t(c)) || c == '_' || c == '?'; }) || n.empty() || std::isdigit(uint8_t(n[0]))) {
                    return wrong(d->loc, std::format("\"{}\" is not a name for a column of '{}'", n, d->rel), "42601", "A column that rules derive is named by an identifier.");
                }
                as.emplace_back().name = std::move(n);
            }
            kinds[d->rel].resize(as.size());
        }
        if (auto e = place_names(p.rules, [&](std::string_view n) { const auto it = columns.find(n); return it == columns.end() ? nullptr : &it->second; })) {
            bad_ = out_.in_source(std::move(*e));
            return;
        }
        infer_kinds(p.rules, kinds);
        std::optional<DatalogError> untyped;
        for (const auto* d: derived) {
            const auto& as = columns[d->rel];
            const auto& ks = kinds[d->rel];
            out_.text += ".decl " + d->rel + "(";
            for (size_t i = 0; i < as.size(); i++) {
                if (!ks[i].known && !untyped) {
                    untyped = out_.in_source({d->loc, std::format("the type of column '{}' of '{}' does not follow from the rules", as[i].name, d->rel), "42P18",
                                              std::format("Declare it: .decl {}({}: number).", d->rel, as[i].name)});
                }
                out_.text += std::format("{}{}: {}", i ? ", " : "", as[i].name, kind_word(ks[i]));
            }
            out_.text += ")\n";
        }
        if (v->output < 0 && open.outputs.empty() && !output(p)) return;
        if (!untyped) return;
        // A rule that is wrong leaves types unknown too, and says more.
        if (auto again = parse_datalog_view(out_.text, library_, sides_)) {
            if (auto a = ee::analyse(std::move(again->program)); !a) {
                if (auto e = datalog_error(a.error()); e.code == "42P10" || e.code == "42601") untyped = out_.in_source(std::move(e));
            }
        }
        bad_ = std::move(untyped);
    }

    // The relation of the view's name, or else the one that no other rule reads.
    bool output(const ee::Program& p)
    {
        std::vector<std::string_view> heads;
        std::set<std::string_view> read;
        for (const auto& r: p.rules) {
            if (!std::ranges::contains(heads, r.head.rel)) heads.push_back(r.head.rel);
            const std::function<void(const std::vector<ee::Literal>&)> body = [&](const std::vector<ee::Literal>& ls) {
                const std::function<void(const ee::ExprPtr&)> expr = [&](const ee::ExprPtr& e) {
                    if (!e) return;
                    for (const auto& x: e->args) expr(x);
                    body(e->body);
                };
                for (const auto& l: ls) {
                    expr(l.cond);
                    if (l.kind != ee::LitKind::constraint && l.atom.rel != r.head.rel) read.insert(l.atom.rel);
                }
            };
            body(r.body);
        }
        std::string_view is;
        for (const auto h: heads) if (!view_.empty() && h == view_) is = h;
        std::string last;
        size_t n = 0;
        for (const auto h: heads) {
            if (!is.empty() || read.contains(h)) continue;
            last += std::format("{}'{}'", n ? ", " : "", h);
            n++;
        }
        if (is.empty() && n == 1) is = std::string_view(last).substr(1, last.size() - 2);
        if (is.empty()) {
            refuse({}, "the program of a view has no output", "42P16",
                   "Name the relation that is the view's rows: .output r" + (n ? std::format(". No other rule reads {}.", last) : std::string()));
            return false;
        }
        out_.text += std::format(".output {}\n", is);
        return true;
    }

    static ColumnKind kind_of(TypeId t) { return {datalog_kind(t).value_or(ee::Kind::number), std::string(datalog_domain(t)), datalog_kind(t).has_value()}; }
};

}

Expected<std::expected<CompleteProgram, DatalogError>> complete_program(std::string_view source, std::string_view view, const CatalogLookup& catalog, const DatalogLibrary* library, bool sides)
{
    return Completing(source, view, catalog, library, sides).run();
}

}
