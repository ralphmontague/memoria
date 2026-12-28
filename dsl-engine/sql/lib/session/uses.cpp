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

// What a statement of SQL uses of the database, told without running it
// (docs/reeve-design.md, 11.6): the binder's needs, where it binds; the names in its
// text, where it does not.

#include "internal.hpp"

#include <algorithm>
#include <set>

namespace memoria::sql {
namespace session_impl {

namespace {

struct Named {
    std::string schema, name;
    bool operator==(const Named&) const = default;
};

// The relations that a statement's queries name in FROM; not those of its WITH. The columns
// that it names, and whether it takes columns without naming them (`*`, NATURAL, a row).
struct Names {
    std::vector<Named> tables;
    std::set<std::string, std::less<>> with, columns, ranges;
    bool unnamed{};

    void map(l2::Map m)
    {
        if (m.schema_type_code() == l2::code::RelName) {
            const auto r = RangeRef::of_l2(m);
            Named n{std::string(r.schema()), std::string(r.name())};
            ranges.emplace(n.name);
            ranges.emplace(r.alias());
            if (std::ranges::find(tables, n) == tables.end()) tables.push_back(std::move(n));
        }
        switch (m.schema_type_code()) {
            case l2::code::ColName:
                columns.emplace(l2::str(m, 2));
                unnamed |= l2::num<uint8_t>(m, 3, 0) != 0;
                break;
            case l2::code::Item: unnamed |= l2::num<uint8_t>(m, 3, 0) != 0; break;
            case l2::code::JoinRange:
                unnamed |= l2::num<uint8_t>(m, 6, 0) != 0;
                if (l2::has(m, 5)) {   // USING
                    const logos::writ::ArrayRef a(m.get(5), m.holder());
                    for (uint64_t i = 0; i < a.size(); i++) columns.emplace(l2::str(l2::at(a, i), 1));
                }
                break;
            default: break;
        }
        if (m.schema_type_code() == l2::code::Cte) with.emplace(CteRef::of_l2(m).name());
        for (uint8_t k = 0; k < 52; k++) value(m.get(k), m.holder());
    }
    bool takes(std::string_view column) const
    {
        return unnamed || columns.contains(column) || std::ranges::any_of(columns, [&](const auto& c) { return ranges.contains(c); });
    }
    void value(const logos::writ::AnyVal& v, logos::writ::MemHolder* h)
    {
        if (logos::writ::is_ref_of(v, logos::writ::tc::TINYMAP)) map(l2::Map(v, h));
        else if (logos::writ::is_ref_of(v, logos::writ::tc::ARRAY)) {
            const logos::writ::ArrayRef a(v, h);
            for (uint64_t i = 0; i < a.size(); i++) value(a.get(i), h);
        }
    }
};

// A text of the tree: a name's, whatever it names, and a constant's.
struct Texts {
    std::string_view wanted;
    bool found{};
    void value(const logos::writ::AnyVal& v, logos::writ::MemHolder* h)
    {
        if (found) return;
        if (logos::writ::is_ref_of(v, logos::writ::tc::STRING)) found = reinterpret_cast<const logos::writ::ArenaString*>(v.resolve())->view() == wanted;
        else if (logos::writ::is_ref_of(v, logos::writ::tc::TINYMAP)) map(l2::Map(v, h));
        else if (logos::writ::is_ref_of(v, logos::writ::tc::ARRAY)) {
            const logos::writ::ArrayRef a(v, h);
            for (uint64_t i = 0; i < a.size(); i++) value(a.get(i), h);
        }
    }
    void map(l2::Map m)
    {
        for (uint8_t k = 0; k < 52; k++) value(m.get(k), m.holder());
    }
};

bool relation_there(const SessionCatalog& cat, const Named& n)
{
    return !cat.resolve(n.schema, n.name).empty();
}

struct Teller {
    Engine& e;
    SqlUses& out;
    const SessionCatalog& cat;
    // UPDATE .. FROM, DELETE .. USING and MERGE bind a join with every column of its sides:
    // those read are the ones that the statement names.
    const Names* named{};

    void add(char does, std::string schema, std::string relation, std::string column = {})
    {
        SqlUse u{does, std::move(schema), std::move(relation), std::move(column)};
        if (std::ranges::find(out.uses, u) == out.uses.end()) out.uses.push_back(std::move(u));
    }
    // A name as written: its schema by the search path, where there is such a relation.
    void add(char does, const Named& n)
    {
        if (n.name.empty()) return;
        std::string schema = n.schema;
        const std::string key = cat.resolve(n.schema, n.name);
        if (const auto t = cat.table(key)) schema = cat.schema_name(t->schema);
        else if (const View* v = cat.view(key)) schema = cat.schema_name(v->schema);
        add(does, std::move(schema), n.name);
    }
    void needs(const std::vector<PermNeed>& ns)
    {
        const auto all = cat.contents();
        for (const auto& n: ns) {
            if (n.as) continue;   // what a view reads, not the statement
            if (n.kind == 'f') {
                for (const auto& f: all.functions) if (f->oid == n.rid) add('c', cat.schema_name(f->schema), f->name);
                continue;
            }
            if (n.kind != 'r' && n.kind != 's') continue;
            std::string schema;
            if (n.table) schema = cat.schema_name(n.table->schema);
            else {
                for (const auto* v: all.views) if (v->oid == n.rid) schema = cat.schema_name(v->schema);
                for (const auto& s: all.sequences) if (s->oid == n.rid) schema = cat.schema_name(s->schema);
            }
            auto column = [&](int16_t attnum) {
                const int i = column_at(*n.table, attnum);
                return i < 0 ? std::string() : n.table->cols[size_t(i)].name;
            };
            if (n.privs & priv::select) {
                bool any = false;
                for (size_t i = 0; n.table && n.read && i < n.read->size() && i < n.table->cols.size(); i++) {
                    if (!(*n.read)[i] || (named && !named->takes(n.table->cols[i].name))) continue;
                    add('r', schema, n.name, n.table->cols[i].name);
                    any = true;
                }
                if (!any) add('r', schema, n.name);
            }
            if (n.privs & priv::delete_) add('w', schema, n.name);
            if (n.table) {
                for (int16_t a: n.inserted) add('w', schema, n.name, column(a));
                for (int16_t a: n.updated) add('w', schema, n.name, column(a));
            }
            if ((n.privs & priv::insert) && n.inserted.empty()) add('w', schema, n.name);
        }
    }
};

// The relations that a statement makes, changes or drops; false: it is no such statement.
bool made(const Stmt& s, Teller& t)
{
    auto listed = [&](auto names, auto schemas) {
        for (size_t i = 0; i < names.size(); i++) t.add('m', Named{i < schemas.size() ? std::string(schemas[i]) : std::string(), std::string(names[i])});
    };
    switch (s.kind) {
        case SK::create_table: t.add('m', Named{std::string(CreateTableRef(s).schema()), std::string(CreateTableRef(s).name())}); return true;
        case SK::create_view: t.add('m', Named{std::string(ViewRef(s).schema()), std::string(ViewRef(s).name())}); return true;
        case SK::alter_table: t.add('m', Named{std::string(AlterRef(s).schema()), std::string(AlterRef(s).name())}); return true;
        case SK::create_index: t.add('m', Named{std::string(IndexRef(s).table_schema()), std::string(IndexRef(s).table())}); return true;
        case SK::rename: t.add('m', Named{std::string(NamedRef(s).schema()), std::string(NamedRef(s).name())}); return true;
        case SK::create_sequence: case SK::alter_sequence: t.add('m', Named{std::string(NamedRef(s).schema()), std::string(NamedRef(s).name())}); return true;
        case SK::drop_table: case SK::drop_view: case SK::drop_sequence: listed(NamedRef(s).names(), NamedRef(s).schemas()); return true;
        case SK::truncate: {
            const UtilRef u(s);
            for (size_t i = 0; i < u.names().size(); i++) t.add('w', Named{i < u.schemas().size() ? std::string(u.schemas()[i]) : std::string(), std::string(u.names()[i])});
            return true;
        }
        default: return false;
    }
}

}

bool names_anywhere(const Stmt& s, std::string_view name)
{
    Texts t{name};
    t.map(s.item.m);
    return t.found;
}

SqlUses uses_in(Engine& e, std::string_view sql, std::span<const SqlType> types, std::string_view unknown)
{
    SqlUses out;
    auto stmts = parse_sql(sql);
    if (!stmts || stmts->size() != 1) {
        if (!stmts) out.error = std::move(stmts.error());
        return out;
    }
    const Stmt& s = *(*stmts)[0];
    auto& st = *e.st;
    Teller t{e, out, st.catalog()};
    Names names;
    names.map(s.item.m);
    if (s.kind == SK::insert || s.kind == SK::update || s.kind == SK::delete_ || s.kind == SK::merge) {
        names.ranges.emplace(DmlRef(s).name());
        names.ranges.emplace(DmlRef(s).alias());
    }
    if (s.kind != SK::select || !names.with.empty()) t.named = &names;
    // By the text: what FROM names, and the relation that is written to.
    auto by_text = [&](bool tell_missing) {
        const DmlRef d = s.kind == SK::insert || s.kind == SK::update || s.kind == SK::delete_ || s.kind == SK::merge ? DmlRef(s) : DmlRef();
        auto one = [&](char does, const Named& n) {
            if (n.name == unknown || (n.schema.empty() && names.with.contains(n.name))) return;
            t.add(does, n);
            if (tell_missing && !out.error && !relation_there(t.cat, n)) {
                out.error = sql_error("42P01", std::format("relation \"{}{}\" does not exist", n.schema.empty() ? "" : n.schema + ".", n.name)).error();
            }
        };
        if (d) one('w', Named{std::string(d.schema()), std::string(d.name())});
        for (const auto& n: names.tables) one('r', n);
    };
    if (made(s, t)) {
        by_text(false);
        return out;
    }
    const bool dml = s.kind == SK::insert || s.kind == SK::update || s.kind == SK::delete_ || s.kind == SK::merge;
    if (!dml && s.kind != SK::select && s.kind != SK::call) return out;
    if (!unknown.empty() && sql.contains(unknown)) {
        by_text(true);
        return out;
    }
    // Bound as it would run, and stopped before it reads or writes. The variables of a
    // function that runs and the places of its texts are not this statement's.
    struct Alone {
        Storage& st;
        const ParamScope* scope;
        const ClosedTexts* closed;
        explicit Alone(Storage& x): st(x), scope(std::exchange(x.catalog().param_scope, nullptr)), closed(std::exchange(x.catalog().closed_texts, nullptr)) {}
        ~Alone()
        {
            st.catalog().param_scope = scope;
            st.catalog().closed_texts = closed;
        }
    } alone(st);
    std::vector<PermNeed> needs;
    Prepared p;
    p.engine = &e;
    p.stmt = (*stmts)[0];
    p.text = std::string(sql);
    p.declared.assign(types.begin(), types.end());
    p.param_types = p.declared;
    p.described = true;
    p.uses = &needs;
    auto bound = [&]() -> Expected<void> {
        if (s.kind == SK::select) return bind(p);
        Ctx ctx{e.st.get(), p.run_pool, p.params, {}, {}, {}};
        EngineSession session(e);
        ctx.session = &session;
        ctx.notices = &p.notices;
        if (s.kind == SK::call) {
            Binder b(st, p.plan_pool, p.param_types);
            b.collect_relations = true;
            auto c = b.bind_call(*UtilRef(s).call());
            if (!c) return Unexpected(std::move(c.error()));
            needs = std::move(b.perms);
            return {};
        }
        p.describing = true;
        return run_dml(p, ctx);
    }();
    if (!bound) {
        out.error = std::move(bound.error());
        by_text(false);
    }
    else t.needs(needs);
    return out;
}

}   // namespace session_impl
}
