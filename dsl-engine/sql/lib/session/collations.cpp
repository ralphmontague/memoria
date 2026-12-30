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

// The session (docs/sql-architecture-design.md, M1): collations (PostgreSQL's collationcmds.c).

#include "internal.hpp"
#include "../analyze/l3.hpp"

namespace memoria::sql {

namespace session_impl {

// G10: COMMENT ON (PostgreSQL's CommentObject): the object found, its owner's
// right checked (a role's, a database's: their own rules), the text kept on it.
// ---- G15: collations (PostgreSQL's collationcmds.c)

std::string coll_missing_text(std::string_view schema, std::string_view name)
{
    return std::format("collation \"{}\" for encoding \"UTF8\" does not exist", SessionCatalog::shown(std::string(schema), std::string(name)));
}

// The objects that use a user collation (pg_depend's of it), in the order
// they were made: (RID, DETAIL's line).
std::vector<std::pair<uint64_t, std::string>> collation_dependents(Storage& st, const UserCollation& c)
{
    std::vector<std::pair<uint64_t, std::string>> out;
    const auto uses = [&](SqlType t) { return t.coll == c.id || (t.id == TypeId::array && t.element().coll == c.id); };
    for (const auto& t: st.catalog().contents().tables) {
        for (const auto& col: t->cols) {
            if (!col.domain && uses(col.type)) {
                out.emplace_back(t->oid, std::format("column {} of table {} depends on collation {}", col.name, t->name, c.name));
            }
        }
    }
    for (const auto& u: st.catalog().user_types()) {
        if ((u->kind == 'd' || u->kind == 'r') && !u->parent && uses(u->base)) {
            out.emplace_back(u->oid, std::format("type {} depends on collation {}", u->name, c.name));
        }
        if (u->kind == 'c') {
            for (const auto& a: u->attrs) {
                if (uses(a.type)) out.emplace_back(u->oid, std::format("column {} of composite type {} depends on collation {}", a.name, u->name, c.name));
            }
        }
    }
    // Views and indexes naming it in a COLLATE (their SQL's).
    auto names_it = [&](const std::string& sql) {
        std::string low = sql;
        for (auto& ch: low) ch = char(std::tolower(uint8_t(ch)));
        std::string name = c.name;
        std::string lname = name;
        for (auto& ch: lname) ch = char(std::tolower(uint8_t(ch)));
        for (size_t at = low.find("collate"); at != std::string::npos; at = low.find("collate", at + 7)) {
            size_t i = at + 7;
            while (i < sql.size() && std::isspace(uint8_t(sql[i]))) i++;
            // a schema's qualifier skipped
            auto word = [&](size_t& j) -> std::string {
                std::string w;
                if (j < sql.size() && sql[j] == '"') {
                    for (j++; j < sql.size() && sql[j] != '"'; j++) w += sql[j];
                    j++;
                    return w;
                }
                for (; j < sql.size() && (std::isalnum(uint8_t(sql[j])) || sql[j] == '_' || sql[j] == '-' || uint8_t(sql[j]) >= 0x80); j++) {
                    w += char(std::tolower(uint8_t(sql[j])));
                }
                return w;
            };
            std::string w = word(i);
            if (i < sql.size() && sql[i] == '.') {
                i++;
                w = word(i);
            }
            if (w == name || w == lname) return true;
        }
        return false;
    };
    for (const auto& v: st.catalog().contents().views) {
        if (names_it(v->sql)) out.emplace_back(v->oid, std::format("view {} depends on collation {}", v->name, c.name));
    }
    for (const auto* ix: st.catalog().contents().indexes) {
        if (names_it(ix->sql)) out.emplace_back(ix->oid, std::format("index {} depends on collation {}", ix->name, c.name));
    }
    std::ranges::stable_sort(out, {}, [](const auto& x) { return x.first; });
    return out;
}

// CASCADE: the tables' columns that use a user collation dropped, with what depends on
// them (their texts to `dropped`). What else uses it is refused.
Expected<void> drop_collation_users(Prepared& p, Ctx& ctx, const UserCollation& c, std::vector<std::string>& dropped)
{
    auto& st = *p.engine->st;
    // The next one: a partition's column is its parent's.
    const auto next = [&]() -> std::optional<std::pair<std::string, std::string>> {
        for (const auto& t: st.catalog().contents().tables) {
            if (t->part_parent) continue;
            for (const auto& col: t->cols) {
                if (col.type.coll == c.id) return std::pair(sql_ident(st.catalog().schema_name(t->schema)) + "." + sql_ident(t->name), col.name);
            }
        }
        return std::nullopt;
    };
    while (const auto at = next()) {
        const auto& [table, col] = *at;
        LOGOS_TRY_VOID(run_own(&p, &ctx, std::format("ALTER TABLE {} DROP COLUMN {} CASCADE", table, sql_ident(col))));
        dropped.push_back(std::format("column {} of table {}", sql_ident(col), table));
    }
    if (const auto deps = collation_dependents(st, c); !deps.empty()) {
        std::string detail;
        for (const auto& [r, l]: deps) detail += (detail.empty() ? "" : "\n") + l;
        return sql_error_detail("0A000", std::format("DROP ... CASCADE of the collation {} that a type, a view or an index uses is not supported yet",
                                                     sql_ident(c.name)), detail);
    }
    return {};
}

// A string's SQL literal.
std::string coll_literal(std::string_view v)
{
    std::string r = "'";
    for (char ch: v) {
        r += ch;
        if (ch == '\'') r += '\'';
    }
    return r + "'";
}

// G16 (docs/sql-pg-gaps-design.md): CREATE / ALTER / DROP POLICY, PostgreSQL's
// policy.c (policy_sql: lib/catalog/tables.cpp).

// H-R5, P1a: a view's text with `opts` its WITH (...) (WITH CHECK OPTION's
// among them, as DefineView keeps it).
Expected<std::string> view_sql_with(Storage& st, const View& v, const std::vector<std::pair<std::string, std::string>>& opts)
{
    LOGOS_TRY(auto parsed, parse_sql(v.sql));
    const ViewRef pv(*parsed.at(0));   // B5g1
    const uint32_t at = pv.query_at(), end = pv.query_end();
    std::string sql = "CREATE VIEW " + sql_ident(st.catalog().schema_name(v.schema)) + "." + sql_ident(v.name);
    if (!v.cols.empty()) {
        sql += " (";
        for (size_t i = 0; i < v.cols.size(); i++) sql += (i ? ", " : "") + sql_ident(v.cols[i]);
        sql += ")";
    }
    if (!opts.empty()) {
        sql += " WITH (";
        for (size_t i = 0; i < opts.size(); i++) sql += (i ? ", " : "") + view_option_text(opts[i]);
        sql += ")";
    }
    sql += " AS " + v.sql.substr(at, end > at ? end - at : std::string::npos);
    return sql;
}

// H-R5: a view's option as flatten_reloptions writes it (name=value, the
// value quoted unless a plain word).
std::string view_option_text(const std::pair<std::string, std::string>& o)
{
    const auto& v = o.second;
    if (!v.empty() && sql_ident(v) == v && !(v[0] >= '0' && v[0] <= '9')) return o.first + "=" + v;
    std::string q;
    for (char ch: v) {
        q += ch;
        if (ch == '\'') q += ch;
    }
    return o.first + "='" + q + "'";
}

// H-R5: ALTER VIEW ... SET | RESET (options) (ATExecSetRelOptions of a
// view): the options changed (a name given again replaced, at the end), its
// SQL written again with them.
// P1c2a: ALTER INDEX p ATTACH PARTITION c (ATExecAttachPartitionIdx).
Expected<void> attach_index(Prepared& p, const std::string& pkey)
{
    auto& st = *p.engine->st;
    const NamedRef s(*p.stmt);   // B5b
    const Index* pix = st.catalog().index(pkey);
    auto ptab = st.catalog().table(pix->table);
    if (!ptab) return sql_error("XX000", "an index of no table");
    if (!ptab->part_spec) {
        return sql_error_detail("42809", std::format("ALTER action ATTACH PARTITION cannot be performed on relation \"{}\"", pix->name),
                                "This operation is not supported for indexes.");
    }
    const auto ckey = st.catalog().resolve(s.part_child_schema(), s.part_child());
    if (ckey.empty()) {
        if (key_index_named(st, s.part_child_schema(), s.part_child()).second) {   // P1c2b
            return sql_error("0A000", std::format("attaching the index \"{}\" of a constraint to the index \"{}\" of none is not supported",
                                                  s.part_child(), pix->name));
        }
        return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(s.part_child_schema(), s.part_child())));
    }
    const Index* cix = st.catalog().index(ckey);
    if (!cix) return sql_error("42P17", std::format("\"{}\" is not an index", s.part_child()));
    auto ctab = st.catalog().table(cix->table);
    if (!ctab) return sql_error("XX000", "an index of no table");
    const std::string pname = pix->name, cname = cix->name;
    auto refused = [&](const char* code, std::string detail) {
        return sql_error_detail(code, std::format("cannot attach index \"{}\" as a partition of index \"{}\"", cname, pname), std::move(detail));
    };
    if (cix->parent != pix->oid) {
        for (const Index* x: index_children(st, pix->oid)) {   // refuseDupeIndexAttach
            if (x->table == cix->table) {
                return refused("55000", std::format("Another index \"{}\" is already attached for partition \"{}\".", x->name, ctab->name));
            }
        }
        if (cix->parent) return refused("55000", std::format("Index \"{}\" is already attached to another index.", cname));
        LOGOS_TRY(auto parts, partition_keys_of(st, *ptab));
        if (std::ranges::find(parts, cix->table) == parts.end()) {
            return refused("55000", std::format("Index \"{}\" is not an index on any partition of table \"{}\".", cname, ptab->name));
        }
        if (!same_index_def(index_cols_as(*pix, *ptab, *ctab), *cix, *ctab)) return refused("42P17", "The index definitions do not match.");
        LOGOS_TRY_VOID(st.set_index_tree(ckey, pix->oid, cix->valid));
        return validate_part_index(st, pkey);
    }
    if (!pix->valid) return validate_part_index(st, pkey);
    return {};
}

// P1c2b: ALTER INDEX p ATTACH PARTITION c of a key's index `pname` of `ptab`
// (ATExecAttachPartitionIdx): c a key's index (an index of no constraint:
// 42P17, the parent's a constraint's).
Expected<void> attach_key(Prepared& p, std::shared_ptr<const Table> ptab, const std::string& pname)
{
    auto& st = *p.engine->st;
    const NamedRef s(*p.stmt);   // B5b
    const auto ptkey = rel_key(ptab->schema, ptab->name);
    if (!ptab->part_spec) {
        return sql_error_detail("42809", std::format("ALTER action ATTACH PARTITION cannot be performed on relation \"{}\"", pname),
                                "This operation is not supported for indexes.");
    }
    const UniqueKey pu = *key_of_name(*ptab, pname);
    auto refused = [&](const char* code, const std::string& cname, std::string detail) {
        return sql_error_detail(code, std::format("cannot attach index \"{}\" as a partition of index \"{}\"", cname, pname), std::move(detail));
    };
    LOGOS_TRY(auto parts, partition_keys_of(st, *ptab));
    auto attached_in = [&](const std::string& tk) -> std::string {
        if (auto c = st.catalog().table(tk)) {
            for (const auto& u: c->uniques) {
                if (!u.index && u.parent == pname) return u.name;
            }
        }
        return {};
    };
    const auto ixkey = st.catalog().resolve(s.part_child_schema(), s.part_child());
    if (const Index* cix = ixkey.empty() ? nullptr : st.catalog().index(ixkey)) {
        auto ctab = st.catalog().table(cix->table);
        if (!ctab) return sql_error("XX000", "an index of no table");
        if (auto other = attached_in(cix->table); !other.empty()) {
            return refused("55000", cix->name, std::format("Another index \"{}\" is already attached for partition \"{}\".", other, ctab->name));
        }
        if (cix->parent) return refused("55000", cix->name, std::format("Index \"{}\" is already attached to another index.", cix->name));
        if (std::ranges::find(parts, cix->table) == parts.end()) {
            return refused("55000", cix->name, std::format("Index \"{}\" is not an index on any partition of table \"{}\".", cix->name, ptab->name));
        }
        const auto names = key_col_names(*ptab, pu);
        bool same = !cix->derived() && cix->unique && cix->cols.size() == names.size() && !cix->where
                    && include_sql(*ctab, cix->include) == include_sql(*ptab, pu.include);   // PB4
        for (size_t i = 0; same && i < names.size(); i++) same = cix->cols[i] >= 0 && ctab->cols[size_t(cix->cols[i])].name == names[i];
        if (!same) return refused("42P17", cix->name, "The index definitions do not match.");
        return refused("42P17", cix->name, std::format("The index \"{}\" belongs to a constraint in table \"{}\" but no constraint exists for index \"{}\".",
                                                       pname, ptab->name, cix->name));
    }
    auto [ctab, cu0] = key_index_named(st, s.part_child_schema(), s.part_child());
    if (!cu0) return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(s.part_child_schema(), s.part_child())));
    const UniqueKey cu = *cu0;
    const auto ctkey = rel_key(ctab->schema, ctab->name);
    if (cu.parent == pname && ctab->part_parent == ptab->oid) {
        if (pu.invalid) return validate_part_key(st, ptkey, pname);
        return {};
    }
    if (auto other = attached_in(ctkey); !other.empty()) {
        return refused("55000", cu.name, std::format("Another index \"{}\" is already attached for partition \"{}\".", other, ctab->name));
    }
    if (!cu.parent.empty()) return refused("55000", cu.name, std::format("Index \"{}\" is already attached to another index.", cu.name));
    if (std::ranges::find(parts, ctkey) == parts.end()) {
        return refused("55000", cu.name, std::format("Index \"{}\" is not an index on any partition of table \"{}\".", cu.name, ptab->name));
    }
    if (key_col_names(*ctab, cu) != key_col_names(*ptab, pu) || include_sql(*ctab, cu.include) != include_sql(*ptab, pu.include)) {
        return refused("42P17", cu.name, "The index definitions do not match.");
    }
    if (pu.primary) {   // verifyPartitionIndexNotNull
        for (int c: cu.cols) {
            if (!ctab->cols[size_t(c)].not_null) {
                return sql_error_detail("42P16", "invalid primary key definition",
                                        std::format("Column \"{}\" of relation \"{}\" is not marked NOT NULL.", ctab->cols[size_t(c)].name, ctab->name));
            }
        }
    }
    LOGOS_TRY_VOID(st.set_key_tree(ctkey, cu.name, pname, cu.made_inh, cu.invalid));
    return validate_part_key(st, ptkey, pname);
}

Expected<void> alter_index_options(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const NamedRef s(*p.stmt);   // B5b
    const auto s_reloptions = s.reloptions();
    const auto key = st.catalog().resolve(s.schema(), s.name());
    const auto shown = SessionCatalog::shown(s.schema(), s.name());
    const Index* ix = key.empty() ? nullptr : st.catalog().index(key);
    if (!ix && key.empty()) {
        // P1c2b: a key's index.
        if (auto [kt, ku] = key_index_named(st, s.schema(), s.name()); ku) {
            LOGOS_TRY_VOID(must_own(e, kt->oid, "index", ku->name));
            if (s.alter_op() == "attach") return attach_key(p, kt, ku->name);
            return sql_error("0A000", std::format("storage parameters of a constraint's index (\"{}\") are not supported", shown));   // S16
        }
    }
    if (!ix) {
        if (!key.empty()) return sql_error("42809", std::format("\"{}\" is not an index", shown));
        if (s.if_exists()) {
            notice(p, "00000", std::format("relation \"{}\" does not exist, skipping", s.name()));
            return {};
        }
        return sql_error("42P01", std::format("relation \"{}\" does not exist", shown));
    }
    auto t = st.catalog().table(ix->table);
    if (t) {
        LOGOS_TRY_VOID(must_own(e, t->oid, "index", ix->name));
    }
    if (s.alter_op() == "attach") return attach_index(p, key);   // P1c2a
    const bool set = s.alter_op() == "set";
    auto given = s_reloptions;
    LOGOS_TRY_VOID(check_reloptions(given, ix->gin ? 'g' : 'i', !set));
    auto opts = ix->reloptions;
    for (const auto& [n, val]: given) {
        std::erase_if(opts, [&](const auto& o) { return o.first == n; });
        if (set) opts.emplace_back(n, val);
    }
    return st.set_index_options(key, std::move(opts));
}

Expected<void> alter_view_options(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const NamedRef s(*p.stmt);   // B5b
    const auto s_reloptions = s.reloptions();
    if (s.object_kind() == "index") return alter_index_options(p);   // H-R7
    const auto key = st.catalog().resolve(s.schema(), s.name());
    const auto shown = SessionCatalog::shown(s.schema(), s.name());
    const View* v = key.empty() ? nullptr : st.catalog().view(key);
    if (!v) {
        if (!key.empty()) return sql_error("42809", std::format("\"{}\" is not a view", shown));
        if (s.if_exists()) {
            notice(p, "00000", std::format("relation \"{}\" does not exist, skipping", s.name()));
            return {};
        }
        return sql_error("42P01", std::format("relation \"{}\" does not exist", shown));
    }
    LOGOS_TRY_VOID(must_own(e, v->oid, "view", v->name));
    const bool set = s.alter_op() == "set";
    auto given = s_reloptions;
    LOGOS_TRY_VOID(check_reloptions(given, 'v', !set));
    auto opts = v->options;
    for (const auto& [n, val]: given) {
        std::erase_if(opts, [&](const auto& o) { return o.first == n; });
        if (set) opts.emplace_back(n, val);
    }
    if (std::ranges::any_of(opts, [](const auto& o) { return o.first == "check_option"; })) {
        if (const char* why = view_not_updatable(st, *v, true)) {   // P1a
            return sql_error_detail_hint("0A000", "WITH CHECK OPTION is supported only on automatically updatable views", "", why);
        }
    }
    View nv = *v;
    LOGOS_TRY(nv.sql, view_sql_with(st, *v, opts));
    nv.options = std::move(opts);
    return st.replace_view(key, std::move(nv));
}

Expected<void> run_policy(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const Stmt& s = *p.stmt;
    const AttachedRef a(s);   // B5e1
    const PolicyDef d = a.policy();
    const auto key = st.catalog().resolve(a.schema(), a.name());
    const auto shown = SessionCatalog::shown(a.schema(), a.name());
    auto t = key.empty() ? nullptr : st.catalog().table(key);
    if (!t) {
        if (!key.empty() && (st.catalog().view(key) || st.catalog().sequence(key) || st.catalog().index(key))) {
            return sql_error("42809", std::format("\"{}\" is not a table", a.name()));
        }
        if (a.alter_op() == "drop" && a.if_exists()) {
            notice(p, "00000", std::format("relation \"{}\" does not exist, skipping", shown));
            return {};
        }
        return sql_error("42P01", std::format("relation \"{}\" does not exist", shown));
    }
    if (t->matview()) return sql_error("42809", std::format("\"{}\" is not a table", a.name()));
    LOGOS_TRY_VOID(must_own(e, t->oid, a.alter_op() == "drop" ? "relation" : "table", t->name));   // DROP's: RemoveObjects'
    const auto found = std::ranges::find(t->policies, d.name, &Policy::name);
    const bool exists = found != t->policies.end();
    auto missing = [&] { return sql_error("42704", std::format("policy \"{}\" for table \"{}\" does not exist", d.name, t->name)); };
    if (a.alter_op() == "drop") {
        if (!exists) {
            if (a.if_exists()) {
                notice(p, "00000", std::format("policy \"{}\" for relation \"{}\" does not exist, skipping", d.name, t->name));
                return {};
            }
            return missing();
        }
        return st.drop_policy(key, d.name);
    }
    if (a.alter_op() == "rename") {
        if (!exists) return missing();
        if (std::ranges::find(t->policies, a.target(), &Policy::name) != t->policies.end()) {
            return sql_error("42710", std::format("policy \"{}\" for table \"{}\" already exists", a.target(), t->name));
        }
        Policy pol = *found;
        pol.name = a.target();
        return st.replace_policy(key, d.name, pol);
    }
    Policy pol;
    if (a.alter_op() == "create") {
        if (exists) return sql_error("42710", std::format("policy \"{}\" for table \"{}\" already exists", d.name, t->name));
        pol.name = d.name;
        pol.cmd = d.cmd;
        pol.permissive = d.permissive.value_or(true);
        if ((pol.cmd == 'r' || pol.cmd == 'd') && d.check) return sql_error("42601", "WITH CHECK cannot be applied to SELECT or DELETE");
        if (pol.cmd == 'a' && d.using_) return sql_error("42601", "only WITH CHECK expression allowed for INSERT");
    }
    else {
        if (!exists) return missing();
        pol = *found;
        if (pol.cmd == 'a' && d.using_) return sql_error("42601", "only WITH CHECK expression allowed for INSERT");
        if ((pol.cmd == 'r' || pol.cmd == 'd') && d.check) return sql_error("42601", "only USING expression allowed for SELECT, DELETE");
    }
    if (d.roles || a.alter_op() == "create") {
        // TO's roles (none: PUBLIC); PUBLIC with others: PUBLIC alone (a warning).
        pol.roles.clear();
        const std::vector<std::string> specs = d.roles ? *d.roles : std::vector<std::string>{"\x01public"};
        const bool public_ = std::ranges::find(specs, std::string("\x01public")) != specs.end();
        if (public_) {
            if (specs.size() > 1) {
                notice(p, "01000", "ignoring specified roles other than PUBLIC", {}, "WARNING");
                p.notices.back().hint = "All roles are members of the PUBLIC role.";
            }
            pol.roles = {0};
        }
        else {
            for (const auto& r: specs) {
                LOGOS_TRY(auto rr, role_of_spec(e, r));
                const uint64_t rid = rr.first ? rr.first : UINT64_MAX;   // the bootstrap superuser
                if (std::ranges::find(pol.roles, rid) == pol.roles.end()) pol.roles.push_back(rid);
            }
        }
    }
    if (d.using_) {
        pol.using_ = d.using_text;
        pol.using_expr = d.using_;
    }
    if (d.check) {
        pol.check = d.check_text;
        pol.check_expr = d.check;
    }
    // The expressions bound once (their errors now): boolean, no aggregates.
    {
        TextPool pool;
        std::vector<SqlType> pts;
        Binder b(st, pool, pts);
        b.collect_relations = true;
        b.rls_off = true;   // recursion is the query's error (PostgreSQL's), not the DDL's
        Resolutions rec;   // M3 Q4: their subqueries' names, for the tree
        b.resolutions = &rec;
        std::vector<SExpr> bound;
        // (Their errors have no place: PostgreSQL's policy expressions are parsed apart.)
        for (const ExprRef x: {ExprRef(pol.using_expr), ExprRef(pol.check_expr)}) {
            if (!x) continue;
            auto r = b.bind_policy_expr(x, *t);
            if (!r) return Unexpected(placeless(std::move(r).error()));
            bound.push_back(*r);
        }
        b.resolutions = nullptr;
        {
            // M3 Q4: the expressions' tree.
            l3::Scope sc;
            sc.cat = &st.catalog().cat();
            sc.table = t.get();
            sc.rec = &rec;
            const auto path = st.catalog().search_schema_oids();   // S8
            sc.path = &path;
            LOGOS_TRY(auto doc, l3::policy_of(pol.using_expr, pol.check_expr, sc));
            if (Binder::check_resolutions) {
                LOGOS_TRY(auto back, l3::policy_ast(doc, sc));
                // Q4's law: the expressions read back bind as themselves.
                TextPool lpool;
                std::vector<SqlType> lpts;
                Binder lb(st, lpool, lpts);
                lb.rls_off = true;
                size_t i = 0;
                for (const auto& x: {back.using_, back.check}) {
                    if (!x) continue;
                    auto r = lb.bind_policy_expr(*x, *t);
                    if (!r) return sql_error("XX000", std::format("M3 Q4: policy {}'s expression read back does not bind: {}", pol.name,
                                                                  sql_message(r.error())));
                    const std::string was = i < bound.size() ? relations_whole(l4_text(bound[i]), *sc.cat, path) : std::string();
                    const std::string now = relations_whole(l4_text(*r), *sc.cat, path);
                    if (was != now) {
                        size_t at = 0;
                        while (at < was.size() && at < now.size() && was[at] == now[at]) at++;
                        const size_t from = at > 80 ? at - 80 : 0;
                        return sql_error("XX000", std::format("M3 Q4: policy {}'s expression read back binds to another, at {}: {} | {}", pol.name,
                                                              at, was.substr(from, 200), now.substr(from, 200)));
                    }
                    i++;
                }
            }
            pol.def = std::make_shared<const logos::writ::WritCtr>(std::move(doc));
        }
        // Its dependencies: the relations its expressions read.
        pol.refs.clear();
        for (const auto& n: b.perms) {
            if ((n.kind == 'r' || n.kind == 's') && n.rid != t->oid && std::ranges::find(pol.refs, n.rid) == pol.refs.end()) pol.refs.push_back(n.rid);
        }
    }
    if (a.alter_op() == "create") return st.create_policy(key, std::move(pol));
    return st.replace_policy(key, d.name, std::move(pol));
}

// E1 (docs/sql-fts-extensions-design.md): CREATE / DROP / ALTER EXTENSION, the
// switch of a built-in extension (PostgreSQL's extension.c's checks and words).
Unexpected extension_not_available(std::string_view name)
{
    return sql_error_detail_hint("58P01", std::format("extension \"{}\" is not available", name), "",
                                 "The extension must first be installed on the system where PostgreSQL is running.");
}

Expected<void> run_extension(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const NamedRef s(*p.stmt);   // B5b
    const std::string& op = s.alter_op();
    auto always_on = [](std::string_view name) {   // plpgsql, hrpc
        const auto* b = builtin_extension(name);
        return b && b->always;
    };
    auto has_version = [](const BuiltinExtension& b, std::string_view v) {
        return std::ranges::find(b.versions, v) != b.versions.end();
    };
    if (op == "drop") {
        std::vector<std::shared_ptr<const Extension>> xs;
        for (const auto& name: s.names()) {
            if (always_on(name)) {
                return sql_error("0A000", std::format("cannot drop extension {}: {} is built into the engine", name,
                                                      name == "plpgsql" ? "PL/pgSQL" : "it"));
            }
            auto x = st.catalog().extension(name);
            if (!x) {
                if (s.if_exists()) {
                    notice(p, "00000", std::format("extension \"{}\" does not exist, skipping", name));
                    continue;
                }
                return sql_error("42704", std::format("extension \"{}\" does not exist", name));
            }
            LOGOS_TRY_VOID(must_own(e, x->oid, "extension", x->name));
            // Named twice: dropped once (PostgreSQL's object list).
            if (std::ranges::none_of(xs, [&](const auto& y) { return y->oid == x->oid; })) xs.push_back(std::move(x));
        }
        // R2: pg_trgm's operator classes' indexes depend on it (2BP01; CASCADE drops them).
        std::vector<std::pair<std::string, std::string>> deps;   // index key, its description
        std::vector<std::pair<std::string, std::string>> views;  // N-R1: views using its functions or operators
        for (const auto& x: xs) {
            if (x->name != "pg_trgm") continue;
            const auto contents = st.catalog().contents();
            std::vector<const View*> vs(contents.views.begin(), contents.views.end());
            std::ranges::sort(vs, {}, &View::oid);
            for (const View* v: vs) {
                TextPool pool;
                std::vector<SqlType> pts;
                Binder b(st, pool, pts);
                std::vector<std::string> used;
                b.used_exts = &used;
                (void)b.bind_query(*v->query);
                if (used.empty()) continue;
                views.emplace_back(rel_key(v->schema, v->name), std::format("view {} depends on {}", v->name, used.front()));
            }
            std::vector<const Index*> ixs;
            for (const Index* ix: st.catalog().contents().indexes) {
                if (ix->gin && (ix->opclass == "gin_trgm_ops" || ix->opclass == "gist_trgm_ops")) ixs.push_back(ix);
            }
            // PostgreSQL's order: the latest made first.
            std::ranges::sort(ixs, [](const Index* a, const Index* b) { return a->oid > b->oid; });
            for (const Index* ix: ixs) {
                deps.emplace_back(rel_key(ix->schema, ix->name),
                                  std::format("index {} depends on operator class {} for access method {}", ix->name, ix->opclass,
                                              ix->opclass == "gin_trgm_ops" ? "gin" : "gist"));
            }
        }
        if ((!deps.empty() || !views.empty()) && !s.cascade()) {
            std::string detail;
            for (const auto& [k, d]: views) detail += (detail.empty() ? "" : "\n") + d;
            for (const auto& [k, d]: deps) detail += (detail.empty() ? "" : "\n") + d;
            return sql_error_detail_hint("2BP01", std::format("cannot drop extension {} because other objects depend on it", xs.front()->name),
                                         detail, "Use DROP ... CASCADE to drop the dependent objects too.");
        }
        std::vector<std::string> named;
        for (const auto& [k, d]: views) {
            if (!st.catalog().view(k)) continue;   // an earlier one's CASCADE took it
            LOGOS_TRY_VOID(drop_objects(st, &p, nullptr, {*relation_object(st, k)}, true, &named, true));
        }
        for (const auto& [k, d]: deps) {
            if (!st.catalog().index(k)) continue;
            named.push_back("index " + st.catalog().index(k)->name);
            LOGOS_TRY_VOID(st.drop_index(k));
        }
        cascade_notice(p, named);
        for (const auto& x: xs) {
            LOGOS_TRY_VOID(st.drop_extension(x->oid));
        }
        return {};
    }
    if (op == "update" || op == "schema") {
        auto x = st.catalog().extension(s.name());
        if (!x) {
            if (always_on(s.name())) {
                if (op == "schema") return sql_error("0A000", std::format("extension \"{}\" does not support SET SCHEMA", s.name()));
                notice(p, "00000", std::format("version \"{}\" of extension \"{}\" is already installed", builtin_extension(s.name())->default_version, s.name()));
                return {};
            }
            return sql_error("42704", std::format("extension \"{}\" does not exist", s.name()));
        }
        LOGOS_TRY_VOID(must_own(e, x->oid, "extension", x->name));
        const auto* b = builtin_extension(x->name);
        if (op == "schema") {
            auto o = st.catalog().schema_oid(s.target());
            if (!o) return sql_error("3F000", std::format("schema \"{}\" does not exist", s.target()));
            if (*o == x->schema) return {};
            if (b && !b->relocatable) return sql_error("0A000", std::format("extension \"{}\" does not support SET SCHEMA", x->name));
            return st.update_extension(x->oid, x->version, *o);
        }
        const std::string to = s.values().empty() ? std::string(b ? b->default_version : x->version) : s.values()[0];
        if (to == x->version) {
            notice(p, "00000", std::format("version \"{}\" of extension \"{}\" is already installed", to, x->name));
            return {};
        }
        bool path = false;
        if (b) {
            const auto from_at = std::ranges::find(b->versions, x->version);
            const auto to_at = std::ranges::find(b->versions, to);
            path = to_at != b->versions.end() && from_at < to_at;
        }
        if (!path) {
            return sql_error("22023", std::format("extension \"{}\" has no update path from version \"{}\" to version \"{}\"",
                                                  x->name, x->version, to));
        }
        return st.update_extension(x->oid, to, x->schema);
    }

    // CREATE EXTENSION (CreateExtension).
    if (always_on(s.name()) || st.catalog().extension(s.name())) {
        if (s.if_not_exists()) {
            notice(p, "42710", std::format("extension \"{}\" already exists, skipping", s.name()));
            return {};
        }
        return sql_error("42710", std::format("extension \"{}\" already exists", s.name()));
    }
    const auto* b = builtin_extension(s.name());
    if (!b) return extension_not_available(s.name());
    const std::string version = s.values().empty() ? std::string(b->default_version) : s.values()[0];
    if (!has_version(*b, version)) {
        return sql_error("22023", std::format("extension \"{}\" has no installation script nor update path for version \"{}\"",
                                              s.name(), version));
    }
    uint64_t schema = 0;
    if (!s.target().empty()) {
        auto o = st.catalog().schema_oid(s.target());
        if (!o) return sql_error("3F000", std::format("schema \"{}\" does not exist", s.target()));
        schema = *o;
    }
    else {
        LOGOS_TRY(schema, st.catalog().creation_schema(""));
    }
    if (st.catalog().has_roles()) {
        const Who me = current_who(e);
        if (!me.super) {
            auto has = [&](uint64_t rid, char kind, uint32_t privs) {
                return bool(acl_mask(st, obj_acl(st, rid, kind), me, st.catalog().owner_of(rid), acl_all_rights(kind), kind).first & privs);
            };
            if (!b->trusted) {
                return sql_error_detail_hint("42501", std::format("permission denied to create extension \"{}\"", s.name()), "",
                                             "Must be superuser to create this extension.");
            }
            if (!has(db_rid(st.catalog().database_oid()), 'd', priv::create)) {
                return sql_error_detail_hint("42501", std::format("permission denied to create extension \"{}\"", s.name()), "",
                                             "Must have CREATE privilege on current database to create this extension.");
            }
            if (!has(schema, 'n', priv::create)) {
                return sql_error("42501", std::format("permission denied for schema {}", st.catalog().schema_name(schema)));
            }
        }
    }
    auto x = std::make_shared<Extension>();
    x->name = s.name();
    x->schema = schema;
    x->version = version;
    LOGOS_TRY_VOID(st.create_extension(std::move(x)));
    // Its control file's comment (PostgreSQL's CREATE EXTENSION runs COMMENT ON
    // EXTENSION with it; pg_dump writes it).
    auto made = st.catalog().extension(s.name());
    if (!made || b->comment.empty()) return {};
    return st.set_comment(made->oid, 'o', {}, std::string(b->comment));
}

Expected<void> run_collation(Prepared& p, Ctx& ctx)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const NamedRef s(*p.stmt);   // B5b
    const auto s_reloptions = s.reloptions();
    const auto s_option_pos = s.option_pos();
    const std::string& op = s.alter_op();
    if (op == "refresh_db") {
        notice(p, "00000", "version has not changed");
        return {};
    }
    if (op == "refresh") {
        if (!st.catalog().user_collation_named(s.schema(), s.name())) {
            const bool builtin = (s.schema().empty() || s.schema() == "pg_catalog") && builtin_collation(s.name());
            if (!builtin) return sql_error("42704", coll_missing_text(s.schema(), s.name()));
        }
        notice(p, "00000", "version has not changed");
        return {};
    }
    if (op == "drop") {
        for (size_t i = 0; i < s.names().size(); i++) {
            const auto& schema = s.schemas()[i];
            const auto& name = s.names()[i];
            auto c = st.catalog().user_collation_named(schema, name);
            if (!c) {
                if ((schema.empty() || schema == "pg_catalog") && builtin_collation(name)) {
                    return sql_error("2BP01", std::format("cannot drop collation {} because it is required by the database system", sql_ident(name)));
                }
                if (s.if_exists()) {
                    notice(p, "00000", std::format("collation \"{}\" does not exist, skipping", SessionCatalog::shown(schema, name)));
                    continue;
                }
                return sql_error("42704", coll_missing_text(schema, name));
            }
            LOGOS_TRY_VOID(must_own(e, c->oid, "collation", c->name));
            const auto deps = collation_dependents(st, *c);
            if (!deps.empty()) {
                std::string detail;
                for (const auto& [r, l]: deps) detail += (detail.empty() ? "" : "\n") + l;
                if (!s.cascade()) {
                    return sql_error_detail_hint("2BP01", std::format("cannot drop collation {} because other objects depend on it", sql_ident(c->name)),
                                                 detail, "Use DROP ... CASCADE to drop the dependent objects too.");
                }
                std::vector<std::string> dropped;
                LOGOS_TRY_VOID(drop_collation_users(p, ctx, *c, dropped));
                cascade_notice(p, dropped);
            }
            LOGOS_TRY_VOID(st.drop_collation(c->oid));
        }
        return {};
    }
    if (op == "rename" || op == "schema") {
        auto c = st.catalog().user_collation_named(s.schema(), s.name());
        if (!c) return sql_error("42704", coll_missing_text(s.schema(), s.name()));
        LOGOS_TRY_VOID(must_own(e, c->oid, "collation", c->name));
        uint64_t to_schema = c->schema;
        std::string to_name = c->name;
        if (op == "rename") to_name = s.target();
        else {
            auto o = st.catalog().schema_oid(s.target());
            if (!o) return sql_error("3F000", std::format("schema \"{}\" does not exist", s.target()));
            to_schema = *o;
        }
        if (to_schema == c->schema && to_name == c->name) return {};
        if (st.catalog().user_collation_named(st.catalog().schema_name(to_schema), to_name)) {
            return sql_error("42710", std::format("collation \"{}\" already exists in schema \"{}\"", to_name, st.catalog().schema_name(to_schema)));
        }
        // The catalog keeps the objects' SQL, a collation in it by its name.
        const auto deps = collation_dependents(st, *c);
        if (!deps.empty()) {
            std::string detail;
            for (const auto& [r, l]: deps) detail += (detail.empty() ? "" : "\n") + l;
            return sql_error_detail("0A000", std::format("ALTER COLLATION ... {} of a collation that other objects use is not supported",
                                                         op == "rename" ? "RENAME" : "SET SCHEMA"), detail);
        }
        return st.move_collation(c->oid, to_name, to_schema);
    }

    // CREATE COLLATION (DefineCollation).
    LOGOS_TRY(uint64_t schema, creation_schema(st, s, false));
    if (st.catalog().user_collation_named(st.catalog().schema_name(schema), s.name())) {
        if (s.if_not_exists()) {
            notice(p, "42710", std::format("collation \"{}\" already exists, skipping", s.name()));
            return {};
        }
        return sql_error("42710", std::format("collation \"{}\" already exists", s.name()));
    }
    static constexpr std::string_view known[] = {"from", "locale", "lc_collate", "lc_ctype", "provider", "deterministic", "rules", "version"};
    std::map<std::string, std::string> opt;
    auto at = [&](Expected<void> r, size_t i) -> Expected<void> {
        if (!r && i < s_option_pos.size()) return Unexpected(with_position(std::move(r.error()), uint32_t(s_option_pos[i])));
        return r;
    };
    for (size_t i = 0; i < s_reloptions.size(); i++) {
        const auto& [k, v] = s_reloptions[i];
        if (std::ranges::find(known, k) == std::end(known)) {
            return at(sql_error("42601", std::format("collation attribute \"{}\" not recognized", k)), i);
        }
        if (opt.contains(k)) return at(sql_error("42601", "conflicting or redundant options"), i);
        opt[k] = v;
    }
    if (op == "from") opt["from"] = s.table_schema().empty() ? s.table() : s.table_schema() + "." + s.table();
    if (opt.contains("locale") && (opt.contains("lc_collate") || opt.contains("lc_ctype"))) {
        return sql_error_detail("42601", "conflicting or redundant options", "LOCALE cannot be specified together with LC_COLLATE or LC_CTYPE.");
    }
    if (opt.contains("from") && opt.size() != 1) {
        return sql_error_detail("42601", "conflicting or redundant options", "FROM cannot be specified together with any other options.");
    }
    CollationDesc d;
    std::string collcollate, collctype;
    if (auto f = opt.find("from"); f != opt.end()) {
        auto from = collation_named(f->second, &st.catalog());
        if (!from) return Unexpected(std::move(from.error()));
        const auto& src = collation_desc(*from);
        if (src.provider == 'd') return sql_error("42P17", "collation \"default\" cannot be copied");
        d.provider = src.provider;
        d.deterministic = src.deterministic;
        d.locale = src.locale;
        d.rules = src.rules;
        if (d.provider == 'c') collcollate = collctype = src.locale;
    }
    else {
        std::string prov = opt.contains("provider") ? opt["provider"] : "libc";
        for (auto& ch: prov) ch = char(std::tolower(uint8_t(ch)));
        if (prov == "builtin") d.provider = 'b';
        else if (prov == "icu") d.provider = 'i';
        else if (prov == "libc") d.provider = 'c';
        else return sql_error("42P17", std::format("unrecognized collation provider: {}", opt["provider"]));
        if (auto it = opt.find("deterministic"); it != opt.end()) {
            std::string b = it->second;
            for (auto& ch: b) ch = char(std::tolower(uint8_t(ch)));
            if (b == "true" || b == "on" || b == "yes" || b == "1" || b == "t" || b == "y") d.deterministic = true;
            else if (b == "false" || b == "off" || b == "no" || b == "0" || b == "f" || b == "n") d.deterministic = false;
            else return sql_error("42601", "deterministic requires a Boolean value");
        }
        if (opt.contains("rules")) d.rules = opt["rules"];
        if (opt.contains("version")) d.version = opt["version"];
        if (opt.contains("locale")) {
            if (d.provider == 'c') collcollate = collctype = opt["locale"];
            else d.locale = opt["locale"];
        }
        if (opt.contains("lc_collate")) collcollate = opt["lc_collate"];
        if (opt.contains("lc_ctype")) collctype = opt["lc_ctype"];
        if (d.provider == 'b') {
            if (!opt.contains("locale")) return sql_error("42P17", "parameter \"locale\" must be specified");
            if (d.locale == "C") {}
            else if (d.locale == "C.UTF-8" || d.locale == "C.UTF8") d.locale = "C.UTF-8";
            else if (d.locale == "PG_UNICODE_FAST") {}
            else return sql_error("42809", std::format("invalid locale name \"{}\" for builtin provider", d.locale));
        }
        else if (d.provider == 'c') {
            if (!opt.contains("locale") && !opt.contains("lc_collate")) return sql_error("42P17", "parameter \"lc_collate\" must be specified");
            if (!opt.contains("locale") && !opt.contains("lc_ctype")) return sql_error("42P17", "parameter \"lc_ctype\" must be specified");
        }
        else {
            if (!opt.contains("locale")) return sql_error("42P17", "parameter \"locale\" must be specified");
            // icu_language_tag and icu_validate_locale, at icu_validation_level.
            std::string level = "warning";
            if (auto it = e.settings.find("icu_validation_level"); it != e.settings.end()) level = it->second;
            for (auto& ch: level) ch = char(std::tolower(uint8_t(ch)));
            const bool as_error = level == "error";
            const bool shown = level == "error" || level == "warning" || level == "notice";
            auto report = [&](std::string message, std::string hint) -> Expected<void> {
                if (as_error) return sql_error_detail_hint("22023", std::move(message), "", std::move(hint));
                if (shown) {
                    p.notices.push_back(Notice{level == "notice" ? "NOTICE" : "WARNING", "22023", std::move(message), {}, {}, std::move(hint)});
                }
                return {};
            };
            auto tag = icu_language_tag(d.locale);
            if (!tag) {
                LOGOS_TRY_VOID(report(std::format("could not convert locale name \"{}\" to language tag: {}", d.locale, tag.error()), ""));
            }
            else if (*tag != d.locale) {
                notice(p, "00000", std::format("using standard form \"{}\" for ICU locale \"{}\"", *tag, d.locale));
                d.locale = *tag;
            }
            if (level != "disabled") {
                if (auto lang = icu_unknown_language(d.locale)) {
                    LOGOS_TRY_VOID(report(std::format("ICU locale \"{}\" has unknown language \"{}\"", d.locale, *lang),
                                          "To disable ICU locale validation, set the parameter \"icu_validation_level\" to \"disabled\"."));
                }
            }
        }
        if (!d.deterministic && d.provider != 'i') return sql_error("0A000", "nondeterministic collations not supported with this provider");
        if (opt.contains("rules") && d.provider != 'i') return sql_error("42P17", "ICU rules cannot be specified unless locale provider is ICU");
    }
    if (d.provider == 'c') {
        // libc's: the C locale's order only (bytes'), C.UTF-8's the same.
        static constexpr std::string_view bytes_locales[] = {"C", "POSIX", "C.UTF-8", "C.utf8", "C.UTF8"};
        for (const auto& l: {collcollate, collctype}) {
            if (std::ranges::find(bytes_locales, l) == std::end(bytes_locales)) {
                return sql_error_detail("0A000", std::format("libc collation locale \"{}\" is not supported", l),
                                        "The engine's libc collations are C and POSIX; ICU's and the builtin provider's are supported.");
            }
        }
        d.locale = collcollate;
    }
    if (d.provider == 'i') {
        LOGOS_TRY_VOID(check_icu_locale(d.locale, d.rules));   // the locale (and the rules) open
    }
    if (d.version.empty()) {
        if (d.provider == 'b') d.version = "1";
        else if (d.provider == 'i') d.version = icu_collation_version(d.locale, d.rules);
    }
    // Its canonical SQL (the catalog's).
    std::string sql = std::format("CREATE COLLATION {}.{} (provider = {}", quote_ident_text(st.catalog().schema_name(schema)), quote_ident_text(s.name()),
                                  d.provider == 'i' ? "icu" : d.provider == 'b' ? "builtin" : "libc");
    if (d.provider == 'c') sql += ", lc_collate = " + coll_literal(collcollate) + ", lc_ctype = " + coll_literal(collctype);
    else sql += ", locale = " + coll_literal(d.locale);
    if (!d.deterministic) sql += ", deterministic = false";
    if (!d.rules.empty()) sql += ", rules = " + coll_literal(d.rules);
    if (!d.version.empty()) sql += ", version = " + coll_literal(d.version);
    sql += ")";
    auto uc = std::make_shared<UserCollation>();
    uc->name = s.name();
    uc->schema = schema;
    uc->sql = std::move(sql);
    return st.create_collation(std::move(uc), std::move(d));
}
}   // namespace session_impl

}   // namespace memoria::sql

