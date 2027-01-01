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

// Reeve and SQL (docs/reeve-design.md, 6): a relation's text composed of the query's and of
// those it was given, with their values as parameters; statements kept by their texts; the
// modules of the session.

#include "rules_call.hpp"
#include "vm_impl.hpp"

#include <memoria/sql/array.hpp>
#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <charconv>
#include <format>

namespace memoria::sql::reeve {

SessionState::Stmt_ SessionState::take(const std::string& key)
{
    auto it = idle.find(key);
    if (it == idle.end() || it->second.empty()) return {};
    auto s = std::move(it->second.back());
    it->second.pop_back();
    kept--;
    return s;
}
void SessionState::put(std::string key, Stmt_ s)
{
    if (kept >= MostKept) {   // a program that makes its queries' texts anew each time
        idle.clear();
        kept = 0;
    }
    idle[std::move(key)].push_back(std::move(s));
    kept++;
}

static const char StateKey{};

const SessionState* state_in(const std::unordered_map<const void*, std::shared_ptr<void>>& caches)
{
    const auto it = caches.find(&StateKey);
    return it == caches.end() ? nullptr : static_cast<const SessionState*>(it->second.get());
}
SessionState& state_of(Session& s) { return state_of(*s.pl_caches()); }
SessionState& state_of(std::unordered_map<const void*, std::shared_ptr<void>>& caches)
{
    auto& p = caches[&StateKey];
    if (!p) p = std::make_shared<SessionState>();
    return *static_cast<SessionState*>(p.get());
}

// The mark of a null in what is given to rules.
static constexpr std::string_view NullMark = "reeve_null:";

// A number to the text's end. Texts and their keys are made at each run: with std::format a
// point query by a parameter cost 23,669 instructions, 22,147 so.
static void put(std::string& s, char before, uint64_t n)
{
    char b[24];
    b[0] = before;
    const auto e = std::to_chars(b + 1, b + sizeof b, n).ptr;
    s.append(b, size_t(e - b));
}

// ---- Texts

// A value's place.
Expected<void> Run::value_text(const Val& v, Text& out)
{
    LOGOS_TRY(auto x, to_sql(v, out.pool));
    out.params.push_back(x.v);
    out.types.push_back(x.type);
    put(out.text, '$', out.params.size());
    return {};
}

HeldRows::HeldRows(SessionState& s, SqlRows rows): number(++s.last_held), state_(s) { s.held.emplace(number, std::move(rows)); }
HeldRows::~HeldRows() { state_.held.erase(number); }

SqlRows held_rows(std::unordered_map<const void*, std::shared_ptr<void>>& caches, int64_t number)
{
    auto& held = state_of(caches).held;
    const auto it = held.find(number);
    return it == held.end() ? SqlRows() : it->second;
}

// An array of documents as rows of SQL with these columns; `pool` holds their texts.
static Expected<SqlRows> sql_rows(const ArrayO& a, const Shape& cols, TextPool& pool)
{
    auto rows = std::make_shared<std::vector<std::vector<Value>>>();
    rows->reserve(a.v.size());
    const Shape* last = nullptr;
    std::vector<int> at;              // the columns' places in the documents of the shape `last`
    for (const auto& x: a.v) {
        if (!x.is(VT::doc)) return fail("42809", std::format("an array of documents is a relation; here is {} in it", kind_of(x)));
        const auto& d = x.as<DocO>();
        if (d.shape.get() != last) {
            last = d.shape.get();
            at.clear();
            for (size_t c = 0; c < cols.names.size(); c++) at.push_back(last == &cols ? int(c) : last->find(cols.names[c]));
        }
        auto& row = rows->emplace_back();
        row.reserve(at.size());
        for (size_t c = 0; c < at.size(); c++) {
            const SqlType t = cols.types[c];
            const Val null;
            const Val& v = at[c] < 0 ? null : d.v[size_t(at[c])];
            if (v.null()) {
                row.push_back(Value::null_of(t.id));
                continue;
            }
            if (t.id == TypeId::jsonb) {
                LOGOS_TRY(auto j, to_jsonb(v, pool));
                row.push_back(j);
                continue;
            }
            LOGOS_TRY(auto y, to_sql(v, pool));
            if (y.type.id == TypeId::unknown) { LOGOS_TRY(y.v, parse_value(y.v.s, t, pool)); }
            else if (y.v.type != t.id || y.type.elem != t.elem) { LOGOS_TRY(y.v, cast(y.v, t, pool)); }
            row.push_back(y.v);
        }
    }
    return SqlRows{std::move(rows), cols.types};
}

// A relation's place: a table's name, or a query in parentheses.
Expected<void> Run::relation_text(const Val& v, Text& out, bool target)
{
    if (out.text.size() > size_t(16) << 20) return fail("54001", "a query made of queries is longer than 16 MB");
    if (v.is(VT::array)) {
        const auto& a = v.as<ArrayO>();
        LOGOS_TRY(auto cols, columns_of(a));
        // The rows as they are, under a number (held_rows()): as a jsonb a row of three cells
        // cost 35,000 instructions at each use.
        const bool plain = std::ranges::none_of(cols->types, [](SqlType t) { return t.id == TypeId::record || (t.id == TypeId::array && t.elem == TypeId::record); });
        if (plain) {
            LOGOS_TRY(auto rows, sql_rows(a, *cols, out.pool));
            out.held.push_back(std::make_unique<HeldRows>(state_, std::move(rows)));
            out.params.push_back(Value::of_int(TypeId::int8, out.held.back()->number));
            out.types.push_back(SqlType{TypeId::int8});
        }
        else {
            LOGOS_TRY(auto j, to_jsonb(v, out.pool));
            out.params.push_back(j);
            out.types.push_back(SqlType{TypeId::jsonb});
        }
        out.text += std::format("(select * from {}(${}) as x(", plain ? "reeve_rows" : "jsonb_to_recordset", out.params.size());
        for (size_t i = 0; i < cols->names.size(); i++) {
            out.text += (i ? ", " : "") + quote_ident_text(cols->names[i]) + " " + sql_type_name(cols->types[i]);
        }
        out.text += "))";
        return {};
    }
    if (!v.is(VT::relation)) {
        return fail("42809", std::format("a relation is wanted here, and this is {}", kind_of(v)), v.is(VT::text) ? "`table(name)` is the table of a name" : v.is(VT::doc) ? "an array of documents is one: `@[$d]`" : v.is(VT::stream) ? StreamHint : v.is(VT::object) ? ObjectHint : "");
    }
    const auto& r = v.as<RelationO>();
    const auto begin = uint32_t(out.text.size());
    if (!r.table.empty()) {
        out.text += r.table;
        out.closed.emplace_back(begin, uint32_t(out.text.size()));
        return {};
    }
    if (target) return fail("42809", "a query is no table to write to or to make", "`table(name)` is one");
    out.text += "(";
    LOGOS_TRY_VOID(query_text(r, out));
    out.text += "\n)";
    out.closed.emplace_back(begin, uint32_t(out.text.size()));
    return {};
}

namespace {

// A text's `$n` with numbers from `base` on; quotes and comments as they are.
std::string renumbered(std::string_view s, size_t base)
{
    std::string r;
    for (size_t i = 0; i < s.size();) {
        const char c = s[i];
        size_t e = i + 1;
        if (c == '\'' || c == '"') {
            while (e < s.size() && s[e] != c) e++;
            e = std::min(s.size(), e + 1);
        }
        else if (c == '-' && e < s.size() && s[e] == '-') e = std::min(s.size(), s.find('\n', i));
        else if (c == '/' && e < s.size() && s[e] == '*') {
            const size_t z = s.find("*/", e + 1);
            e = z == std::string_view::npos ? s.size() : z + 2;
        }
        else if (c == '$' && e < s.size() && std::isdigit(uint8_t(s[e]))) {
            size_t n = 0;
            while (e < s.size() && std::isdigit(uint8_t(s[e])) && n < 100000) n = n * 10 + size_t(s[e++] - '0');
            put(r, '$', n + base);
            i = e;
            continue;
        }
        else if (c == '$') {
            const size_t z = s.find('$', e);
            const auto tag = z == std::string_view::npos ? std::string_view() : s.substr(i, z - i + 1);
            if (!tag.empty() && std::ranges::all_of(tag.substr(1, tag.size() - 2), [](char x) { return std::isalnum(uint8_t(x)) || x == '_'; })) {
                const size_t q = s.find(tag, z + 1);
                e = q == std::string_view::npos ? s.size() : q + tag.size();
            }
        }
        r += s.substr(i, e - i);
        i = e;
    }
    return r;
}

}

Expected<void> Run::query_text(const RelationO& r, Text& out)
{
    if (stack_too_deep()) return stack_depth_error();
    if (!r.raw.empty()) {
        const size_t base = out.params.size();
        for (const auto& c: r.captured) {
            LOGOS_TRY(auto x, to_sql(c, out.pool));
            out.params.push_back(x.v);
            out.types.push_back(x.type);
        }
        std::string_view t = r.raw;
        while (!t.empty() && (std::isspace(uint8_t(t.back())) || t.back() == ';')) t.remove_suffix(1);
        out.text += renumbered(t, base);
        return {};
    }
    if (!r.table.empty()) {
        out.text += "select * from " + r.table;
        return {};
    }
    if (!r.piece) return rules_query(r.rules.as<RulesetO>(), r.derived, out);
    const auto& p = *r.piece;
    for (size_t i = 0; i < p.parts.size(); i++) {
        out.text += p.parts[i];
        if (i == p.captures.size()) break;
        if (p.captures[i].relation) { LOGOS_TRY_VOID(relation_text(r.captured[i], out, p.captures[i].target)); }
        else { LOGOS_TRY_VOID(value_text(r.captured[i], out)); }
    }
    return {};
}

// ---- Rules

Expected<Val> Run::ruleset(const Program& p, int rules, std::vector<Val> args)
{
    const Rules& r = p.module->rules[size_t(rules)];
    if (args.size() != r.params.size()) {
        return fail("42883", std::format("`{}` takes {} argument{}, {} given", r.name, r.params.size(), r.params.size() == 1 ? "" : "s", args.size()),
                    args.size() < r.params.size() && !args.empty() && args.back().is(VT::relation) ? std::string(CommaHint) : std::string());
    }
    auto* o = new RulesetO;
    Val v = Val::of(VT::ruleset, o);
    o->program = p.shared_from_this();
    o->rules = rules;
    for (size_t i = 0; i < args.size(); i++) {
        const auto& t = r.params[i].type;
        if (t.name == "relation" || !t.given()) {
            if (!args[i].is(VT::relation) && !args[i].is(VT::array)) {
                return fail("42804", std::format("{}: {}, a relation expected", r.params[i].name, kind_of(args[i])), "`routes(sql { select a, b from t })`");
            }
            o->args.push_back(args[i]);
        }
        else {
            LOGOS_TRY(args[i], as_type(p, std::move(args[i]), t, How::call, r.params[i].name));
            o->args.emplace_back();
        }
    }
    LOGOS_TRY(auto cs, nested(p, p.rules_codes[size_t(rules)], std::move(args)));
    o->captured = cs.as<ArrayO>().v;
    return v;
}

Expected<Run::RulesIn> Run::rules_input(const RulesetO& r, TextPool& pool)
{
    const Rules& def = r.program->module->rules[size_t(r.rules)];
    RulesIn in;
    for (size_t i = 0; i < def.params.size(); i++) {
        if (r.args[i].null()) continue;
        LOGOS_TRY(auto cols, columns(r.args[i]));
        in.tables.push_back({def.params[i].name, cols->names, cols->types});
    }
    for (const auto& c: r.captured) {
        LOGOS_TRY(auto a, to_sql(c, pool));
        if (a.v.null) return fail("22004", std::format("a null is given to the rules `{}`", def.name), "rules know no null: `coalesce(x, ..)`");
        in.types.push_back(a.type);
        in.args.push_back(a);
    }
    return in;
}

std::string Run::rules_key(const RulesetO& r, int derived, const RulesIn& in)
{
    std::string key = std::format("{}\1{}\1{}", r.program->number, r.rules, derived);
    for (const auto& t: in.tables) {
        key += "\2" + t.name;
        for (size_t c = 0; c < t.columns.size(); c++) key += std::format("\1{}\1{}", t.columns[c], type_name(t.types[c]));
    }
    for (const auto& t: in.types) key += std::format("\3{}", type_name(t));
    return key;
}

Expected<void> Run::rules_query(const RulesetO& r, int derived, Text& out)
{
    const auto& read = r.program->rules[size_t(r.rules)];
    if (read.machine) return rules_rows(r, derived, out);
    const Rules& def = r.program->module->rules[size_t(r.rules)];
    // Each relation is a CTE; the program names them by `.table`.
    LOGOS_TRY(const auto in, rules_input(r, out.pool));
    const auto& [tables, args, types] = in;
    std::string key = rules_key(r, derived, in);
    auto it = state_.rules.find(key);
    if (it == state_.rules.end()) {
        auto text = rules_program(read, tables, types, size_t(derived));
        if (!text) {
            const auto& e = text.error();
            const auto [line, column] = line_column(r.program->text, e.at);
            return fail("42804", e.at ? std::format("rules `{}`, line {}: {}", def.name, line, e.what) : std::format("rules `{}`: {}", def.name, e.what), e.hint);
        }
        std::string q = "'";
        for (char c: *text) q += c == '\'' ? std::string("''") : std::string(1, c);
        if (state_.rules.size() >= SessionState::MostKept) state_.rules.clear();
        it = state_.rules.emplace(std::move(key), q + "'").first;
    }
    size_t n = 0;
    for (size_t i = 0; i < def.params.size(); i++) {
        if (r.args[i].null()) continue;
        // Rules know no null, and a row that went without a word would be a trap: a cast that
        // fails tells the column (run() words the error).
        out.text += std::format("{}reeve_in_{} as (select ", n ? ", " : "with ", n + 1);
        for (size_t c = 0; c < tables[n].columns.size(); c++) {
            const std::string q = quote_ident_text(tables[n].columns[c]);
            std::string named = tables[n].name + "." + tables[n].columns[c];
            for (size_t k = named.find('\''); k != std::string::npos; k = named.find('\'', k + 2)) named.insert(k, 1, '\'');
            out.text += std::format("{}case when x.{} is null then case when ('{}{}' || coalesce(x.{}::text, ''))::int = 0 then x.{} end else x.{} end as {}", c ? ", " : "", q, NullMark, named, q, q, q, q);
        }
        out.text += " from ";
        LOGOS_TRY_VOID(relation_text(r.args[i], out, false));
        out.text += " x)";
        n++;
    }
    if (!args.empty()) {
        out.text += std::format("{}reeve_in_args as (select ", n ? ", " : "with ");
        for (size_t i = 0; i < args.size(); i++) {
            out.params.push_back(args[i].v);
            out.types.push_back(args[i].type);
            out.text += std::format("{}${}::{} as c{}", i ? ", " : "", out.params.size(), sql_type_name(args[i].type), i);
        }
        out.text += ")";
    }
    const auto& d = read.derived[size_t(derived)];
    out.text += " select ";
    for (size_t i = 0; i < d.columns.size(); i++) out.text += std::format("{}{} as {}", i ? ", " : "", d.declared ? quote_ident_text(d.columns[i]) : std::format("c{}", i + 1), quote_ident_text(d.columns[i]));
    out.text += " from (datalog " + it->second + ") x";
    return {};
}

// ---- Runs

// `@[]` says nothing of its elements. The statement is asked what it takes at this place: an array of some type, and it is
// one of these; anything else, and it is an array of texts, as `@["a"]` would be. Before it runs: one that was run to see
// whether it takes it would have run twice.
Expected<void> Run::type_empties(Text& t)
{
    auto empty = [&](size_t i) { return t.types[i].id == TypeId::unknown && !t.params[i].null && t.params[i].s == "{}"; };
    size_t at = 0;
    while (at < t.types.size() && !empty(at)) at++;
    if (at == t.types.size()) return {};
    std::string key = key_of(t);
    auto stmt = state_.take(key);
    if (!stmt) {
        auto s = session_.nested_prepare(t.text);
        if (!s) return {};                      // the run says it
        stmt = std::move(*s);
        stmt->closed.at = t.closed;
    }
    const SqlType texts = SqlType::array_of(SqlType{TypeId::text});
    const auto found = session_.nested_param_types(*stmt, t.types);
    auto types = t.types;
    for (size_t i = at; i < types.size(); i++) {
        if (!empty(i)) continue;
        if (i < found.size() && found[i].id == TypeId::array) types[i] = found[i];
        else if (i >= found.size() || found[i].id != TypeId::unknown) types[i] = texts;
    }
    // One that nothing was found for: INSERT .. SELECT $x converts it by its text as it runs, which is right for a column
    // of arrays. Where a document stands the text would be an empty object.
    for (size_t i = at; i < types.size(); i++) {
        if (!empty(i) || types[i].id != TypeId::unknown) continue;
        auto binds = [&](SqlType as) {
            types[i] = as;
            return !session_.nested_param_types(*stmt, types).empty();
        };
        const bool array = !binds(texts) && !binds(SqlType{TypeId::jsonb});
        types[i] = array ? SqlType{} : texts;
    }
    state_.put(std::move(key), std::move(stmt));
    for (size_t i = at; i < types.size(); i++) {
        if (!empty(i) || types[i].id == TypeId::unknown) continue;
        LOGOS_TRY(t.params[i], parse_value("{}", types[i], t.pool));
        t.types[i] = types[i];
    }
    return {};
}

// What a statement is kept by.
std::string Run::key_of(const Text& t)
{
    std::string key = t.text;
    for (const auto& x: t.types) {
        put(key, '\1', uint64_t(x.id));
        put(key, '.', uint64_t(x.elem));
    }
    for (const auto& [b, e]: t.closed) {
        put(key, '\2', b);
        put(key, '.', e);
    }
    return key;
}

Expected<Val> Run::run(Text& t, size_t max_rows, bool reads)
{
    if (!ctx_.session) return fail("0A000", "a module is run where there is no session");
    LOGOS_TRY_VOID(type_empties(t));
    std::string key = key_of(t);
    auto* it = new Iter(state_);
    Val r = Val::of(VT::bound, it);
    it->k = Iter::rows;
    auto placed = [&](Error&& e) -> Unexpected {
        if (step_host && sqlstate(e) == "42P01") {
            return Unexpected(with_query(sql_error_detail_hint("42P01", sql_message(e), sql_detail(e), "in a step names are the actor's own states and timers; an action reads and writes the database's tables").error(), t.text));
        }
        if (sqlstate(e) == "42804" && sql_message(e).contains("is of type jsonb but expression is of type")) {
            return Unexpected(with_query(sql_error_detail_hint("42804", sql_message(e), sql_detail(e), "a value of any kind is made a document by `to_jsonb($x)`").error(), t.text));
        }
        if (sqlstate(e) == "22P02") {
            const std::string m = sql_message(e);
            if (const size_t k = m.find(NullMark); k != std::string::npos) {
                std::string at = m.substr(k + NullMark.size());
                if (at.ends_with('"')) at.pop_back();
                const size_t dot = at.find('.');
                return fail("22004", std::format("a null in the column `{}` of `{}`, which is given to rules", at.substr(dot + 1), at.substr(0, dot)), "rules know no null: leave such rows out, `where x is not null`, or give a value, `coalesce(x, ..)`");
            }
        }
        return Unexpected(has_sqlstate(e) ? with_query(std::move(e), t.text) : std::move(e));
    };
    auto stmt = state_.take(key);
    if (!stmt) {
        auto s = session_.nested_prepare(t.text);
        if (!s) return placed(std::move(s.error()));
        stmt = std::move(*s);
        stmt->closed.at = t.closed;
    }
    if (step_host && !stmt->writes.empty() && stmt->writes != "INSERT" && stmt->writes != "UPDATE" && stmt->writes != "DELETE" && stmt->writes != "MERGE") {
        return fail("0A000", "a statement that defines something is not known in an actor's step", "a step changes the actor's states and timers; an action, `do name(..)`, works with the database");
    }
    if (!ran_) { LOGOS_TRY_VOID(transaction_begin(false, t.text)); }
    // A relation does not write: nobody could say how many times it runs (6).
    const bool was = reads && session_.set_relation_reads(true);
    const int64_t began = trace_ ? microseconds() : 0;
    if (trace_) trace_->depth = depth_ + int(frames_.size());
    auto got = session_.nested_run(*stmt, nullptr, t.types, t.params, ctx_, max_rows);
    if (reads) session_.set_relation_reads(was);
    ran_ = true;
    if (trace_ && !frames_.empty()) {
        auto* values = new ArrayO;
        const Val held = Val::of(VT::array, values);
        for (size_t i = 0; i < t.params.size(); i++) {
            auto v = from_sql(t.params[i], t.types[i]);
            values->v.push_back(v ? std::move(*v) : Val());
        }
        const Frame& f = frames_.back();
        step(f, f.pc ? f.code->code[f.pc - 1].pos : 0, "sql", t.text.substr(0, 4000), brief(held), !got ? -1 : got->dml ? int64_t(got->changes) : int64_t(got->rows.size()), microseconds() - began);
    }
    if (!got) return placed(std::move(got.error()));
    it->stmt = std::move(stmt);
    it->key = std::move(key);
    it->r = *got;
    it->params = std::move(t.pool);
    auto s = std::make_shared<Shape>();
    s->names.assign(got->names.begin(), got->names.end());
    s->types.assign(got->types.begin(), got->types.end());
    it->shape = std::move(s);
    return r;
}

Expected<Val> Run::open(const Val& relation, size_t max_rows)
{
    Text t;
    LOGOS_TRY_VOID(query_text(relation.as<RelationO>(), t));
    return run(t, max_rows, true);
}

Expected<Val> Run::gathered(Iter& it)
{
    auto* a = new ArrayO;
    Val r = Val::of(VT::array, a);
    a->rows = it.shape;
    const size_t n = it.r.rows.size();
    a->v.reserve(n);
    for (size_t i = 0; i < n; i++) {
        LOGOS_TRY(auto row, it.row(i));
        a->v.push_back(std::move(row));
        LOGOS_TRY_VOID(poll());
    }
    return r;
}

Expected<Val> Run::rows(const Val& v, size_t most)
{
    if (v.is(VT::array)) return v;
    if (v.is(VT::stream)) return gathered(v.as<StreamO>());
    if (!v.is(VT::relation)) {
        return fail("42804", std::format("a query is wanted, and here is {}", kind_of(v)), v.is(VT::ruleset) ? "take one of its relations: `routes(q).reach`" : v.is(VT::integer) ? "a statement that writes has rows with RETURNING" : "");
    }
    LOGOS_TRY(auto it, open(v, most));
    return gathered(it.as<Iter>());
}

// A relation's columns, asked of the binder: a run of no rows.
Expected<ShapeP> Run::columns(const Val& relation)
{
    if (relation.is(VT::array)) return columns_of(relation.as<ArrayO>());
    if (relation.is(VT::relation) && relation.as<RelationO>().rules.is(VT::ruleset)) {
        // Rules in a machine would run for it.
        const auto& of = relation.as<RelationO>();
        const auto& r = of.rules.as<RulesetO>();
        if (const auto& read = r.program->rules[size_t(r.rules)]; read.machine) {
            TextPool pool;
            LOGOS_TRY(const auto in, rules_input(r, pool));
            LOGOS_TRY(const auto t, rules_type(r, of.derived, in));
            auto shape = std::make_shared<Shape>();
            shape->names = read.derived[size_t(of.derived)].columns;
            for (const auto& a: t->decl(t->output()).attrs) shape->types.push_back(SqlType{datalog_column(a)});
            return ShapeP(std::move(shape));
        }
    }
    Text t;
    t.text = "select * from ";
    LOGOS_TRY_VOID(relation_text(relation, t, false));
    t.text += " x limit 0";
    LOGOS_TRY(auto it, run(t, 0, true));
    return it.as<Iter>().shape;
}

Expected<Val> Run::scalar_sql(std::string_view text, std::span<const Val> args, bool reads)
{
    Text t;
    t.text = text;
    for (const auto& a: args) {
        LOGOS_TRY(auto x, to_sql(a, t.pool));
        t.params.push_back(x.v);
        t.types.push_back(x.type);
    }
    LOGOS_TRY(auto it, run(t, 0, reads));
    const auto& i = it.as<Iter>();
    if (i.r.rows.empty() || i.shape->types.empty()) return Val();
    if (i.r.rows.size() > 1) return gathered(it.as<Iter>());   // a function of SQL's that gives a set
    return from_sql(i.r.rows.cell(0, 0), i.shape->types[0]);
}

// `sql ..`: a query is a value with what it captured, a statement that writes is run.
Expected<Val> Run::sql(Frame& f, const SqlPiece& p)
{
    auto* o = new RelationO;
    Val r = Val::of(VT::relation, o);
    o->program = f.program->shared_from_this();
    o->piece = &p;
    o->captured = take(p.captures.size());
    if (p.query) return r;
    Text t;
    LOGOS_TRY_VOID(query_text(*o, t));
    LOGOS_TRY_VOID(may_write());
    wrote_ = true;
    LOGOS_TRY_VOID(before_write());
    LOGOS_TRY(auto it, run(t, 0, false));
    LOGOS_TRY_VOID(wrote());
    return outcome(it.as<Iter>());
}

// What a statement gives: RETURNING's rows, the number of rows, or nothing.
Expected<Val> Run::outcome(Iter& i)
{
    if (i.r.query) return gathered(i);
    if (i.r.dml) return Val::of_literal(int64_t(i.r.changes));
    return Val();
}

}
