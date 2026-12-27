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

// The session (docs/sql-architecture-design.md, M1): sequences' links (docs/sql-sequences-design.md, SQ2).

#include "internal.hpp"

namespace memoria::sql {

namespace session_impl {

// `dropped`: the relations dropped besides `keys` (CASCADE's), in the order
// they were made; with `all`, `keys`' tables and views too (DROP SCHEMA's).
// ---- sequences' links (docs/sql-sequences-design.md, SQ2)

// A serial column's sequence: <table>_<column>_seq (PostgreSQL's
// ChooseRelationName), of the column's type; its key. `also`: names the
// statement takes besides the catalog's.
// `opts`: an identity column's options (SQ3; its SEQUENCE NAME the name).
Expected<std::string> make_serial_sequence(Storage& st, uint64_t schema, const std::string& table, const std::string& column,
                                           TypeId type, const std::function<bool (const std::string&)>& also,
                                           std::span<const SeqOpt> opts)
{
    std::vector<SeqOpt> all(1);
    all[0].name = "as";
    all[0].type = TypeName{std::string(sequence_type_name(type))};
    std::string name;
    for (const auto& o: opts) {
        if (o.name == "owned_by") {
            return sql_error_detail("0A000", "cannot change ownership of identity sequence",
                                    std::format("Sequence for column \"{}\" of table \"{}\" is owned by it.", column, table));
        }
        if (o.name != "sequence_name") {
            all.push_back(o);
            continue;
        }
        if (!name.empty()) return sql_error_at("42601", "conflicting or redundant options", o.pos);
        name = o.names.back();
        if (o.names.size() == 2) {
            const auto named = st.catalog().schema_oid(o.names[0]);
            if (!named) return sql_error("3F000", std::format("schema \"{}\" does not exist", o.names[0]));
            schema = *named;
        }
        if (name_taken(st, schema, name) || (also && also(name))) {
            return sql_error("42P07", std::format("relation \"{}\" already exists", name));
        }
    }
    if (name.empty()) {
        name = choose_name(table, column, "seq", [&](const std::string& n) {
            return name_taken(st, schema, n) || (also && also(n));
        });
    }
    LOGOS_TRY(auto def, sequence_of(all, nullptr, std::nullopt, nullptr));
    def.name = name;
    def.schema = schema;
    def.sql = sequence_sql(def, st.catalog().schema_name(schema));
    LOGOS_TRY_VOID(st.create_sequence(std::make_shared<Sequence>(std::move(def))));
    return rel_key(schema, name);
}

// A column's default of the sequence: its name as PostgreSQL shows a
// regclass (bare in public and the temporary schema).
ExprH serial_default(const Storage& st, const Sequence& q)
{
    const auto schema = st.catalog().schema_name(q.schema);
    const bool bare = schema.empty() || schema == "public" || SessionCatalog::is_temp_schema(schema);
    return nextval_default(bare ? sql_ident(q.name) : sql_ident(schema) + "." + sql_ident(q.name));
}

// The sequence a column default is nextval of: nextval('name') or
// nextval('name'::regclass), a literal name; null for another default.
std::shared_ptr<const Sequence> default_sequence(const Storage& st, ExprRef e)
{
    if (!e || e.kind() != EK::func || e.op() != "nextval" || e.args().size() != 1 || !e.qual().empty()) return nullptr;
    ExprRef a = e.args()[0];
    // 'name' or 'name'::regclass: bound when the default is made. A text
    // ('name'::text) is looked up at each call: no dependency (PostgreSQL's;
    // S-R12: DROP SEQUENCE of it was refused).
    if (a && a.kind() == EK::cast) {
        if (a.type().name != "regclass" || a.args().empty()) return nullptr;
        a = a.args()[0];
    }
    if (!a || a.kind() != EK::literal || a.lit() != Lit::string) return nullptr;
    const auto parts = name_parts(a.text());
    if (parts.empty() || parts.size() > 2) return nullptr;
    const auto key = parts.size() == 2 ? st.catalog().resolve(parts[0], parts[1]) : st.catalog().resolve({}, parts[0]);
    return key.empty() ? nullptr : st.catalog().sequence(key);
}

std::string seq_key(const Sequence& q) { return rel_key(q.schema, q.name); }

std::string column_named(const Table& t, int16_t attnum)
{
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (attnum_of(t, i) == attnum) return t.cols[i].name;
    }
    return {};
}

// The table's columns (one, or all) no longer defaults of any sequence.
Expected<void> unlink_defaults(Storage& st, uint64_t toid, std::optional<int16_t> attnum)
{
    for (const auto& q: st.catalog().contents().sequences) {
        auto d = q->defaults;
        std::erase_if(d, [&](const auto& x) { return x.first == toid && (!attnum || x.second == *attnum); });
        if (d.size() != q->defaults.size()) {
            LOGOS_TRY_VOID(st.relink_sequence(seq_key(*q), q->owner, q->owner_col, std::move(d), q->identity));
        }
    }
    return {};
}

// A column whose default is nextval of a sequence: its link.
Expected<void> link_default(Storage& st, uint64_t toid, int16_t attnum, ExprRef def)
{
    auto q = default_sequence(st, def);
    if (!q) return {};
    auto d = q->defaults;
    if (std::ranges::find(d, std::pair{toid, attnum}) != d.end()) return {};
    d.emplace_back(toid, attnum);
    return st.relink_sequence(seq_key(*q), q->owner, q->owner_col, std::move(d), q->identity);
}

// A column's identity sequence (SQ3); null when none.
std::shared_ptr<const Sequence> identity_sequence(const Storage& st, uint64_t toid, int16_t attnum)
{
    for (const auto& q: st.catalog().contents().sequences) {
        if (q->identity && q->owner == toid && q->owner_col == attnum) return q;
    }
    return nullptr;
}

// The sequences the table (its column) owns: dropped with it, PostgreSQL's
// automatic dependency (no notice).
Expected<void> drop_owned(Storage& st, uint64_t toid, std::optional<int16_t> attnum)
{
    std::vector<std::string> keys;
    for (const auto& q: st.catalog().contents().sequences) {
        if (q->owner == toid && (!attnum || q->owner_col == *attnum)) keys.push_back(seq_key(*q));
    }
    for (const auto& k: keys) {
        LOGOS_TRY_VOID(st.drop_sequence(k));
    }
    return {};
}

// A table changed by an ALTER TABLE of its own (its SQL's next statement).
Expected<void> alter_by_text(Storage& st, const Table& t, const std::string& text)
{
    LOGOS_TRY(auto stmts, parse_sql(text));
    auto nt = std::make_shared<Table>(t);
    LOGOS_TRY_VOID(apply_alter(*nt, *stmts.at(0), &st.catalog()));
    return st.redefine(rel_key(t.schema, t.name), nt);
}

Expected<void> drop_relations(Storage& st, const std::vector<std::string>& keys, bool cascade, const char* kind,
                              std::vector<std::string>* dropped, bool all,
                              const std::map<std::string, std::string>* via)
{
    // An identity column's sequence goes with its column only (SQ3: PostgreSQL's
    // internal dependency, CASCADE too).
    for (const auto& key: keys) {
        auto q = st.catalog().sequence(key);
        if (!q || !q->identity) continue;
        auto t = st.catalog().table_of_rid(q->owner);
        if (!t || std::find(keys.begin(), keys.end(), rel_key(t->schema, t->name)) != keys.end()) continue;
        const auto col = column_named(*t, q->owner_col);
        return sql_error_detail_hint("2BP01", std::format("cannot drop sequence {} because column {} of table {} requires it", q->name, col, t->name),
                                     "", std::format("You can drop column {} of table {} instead.", col, t->name));
    }
    std::vector<std::pair<std::string, uint64_t>> readers;
    // Without CASCADE: what depends on what, for the error's DETAIL (Q-R37;
    // reportDependentObjects'): (the dependent's oid, its line).
    std::vector<std::pair<uint64_t, std::string>> why;
    std::optional<std::string> refused;
    for (const auto& key: keys) {
        if (st.catalog().index(key)) continue;
        std::vector<std::string> todo{key};
        while (!todo.empty()) {
            const std::string at = std::move(todo.back());
            todo.pop_back();
            LOGOS_TRY(auto deps, st.dependents(at));
            for (auto& d: deps) {
                if (std::find(keys.begin(), keys.end(), d.first) != keys.end()) continue;
                if (!cascade && !refused) {
                    // P1b: a partition dropped with its parent: the parent named.
                    const auto& named = via && via->contains(key) ? via->at(key) : key;
                    const auto* v = st.catalog().view(named);
                    auto t = st.catalog().table(named);
                    refused = std::format("cannot drop {} {} because other objects depend on it", kind,
                                          shown_rel(st, named, v ? v->name : t ? t->name : named));
                }
                if (std::find(readers.begin(), readers.end(), d) == readers.end()) {
                    if (!cascade) why.emplace_back(d.second, described(st, d.first) + " depends on " + described(st, at));
                    todo.push_back(d.first);
                    readers.push_back(std::move(d));
                }
            }
        }
    }
    // A sequence's defaults (SQ2): a column's default of a table not dropped
    // with it depends on it; CASCADE drops the default.
    std::vector<std::pair<std::shared_ptr<const Table>, int16_t>> lost_defaults;
    // The sequences dropped: those named, and those a table dropped owns
    // (their dependents are the table's: the error names the table).
    std::vector<std::pair<std::shared_ptr<const Sequence>, std::string>> seqs_gone;
    for (const auto& key: keys) {
        if (auto q = st.catalog().sequence(key)) seqs_gone.emplace_back(q, std::format("sequence {}", q->name));
        else if (auto t = st.catalog().table(key)) {
            for (const auto& q: st.catalog().contents().sequences) {
                if (q->owner == t->oid) seqs_gone.emplace_back(q, std::format("{} {}", kind, t->name));
            }
        }
    }
    for (const auto& [q, whose]: seqs_gone) {
        for (const auto& [toid, attnum]: q->defaults) {
            auto t = st.catalog().table_of_rid(toid);
            if (!t || std::find(keys.begin(), keys.end(), rel_key(t->schema, t->name)) != keys.end()) continue;
            if (!cascade && !refused) refused = std::format("cannot drop {} because other objects depend on it", whose);
            if (!cascade) why.emplace_back(q->oid, std::format("default value for column {} of table {} depends on sequence {}",
                                                              column_named(*t, attnum), t->name, q->name));
            lost_defaults.emplace_back(t, attnum);
        }
    }
    // FK1: the foreign keys of tables not dropped that reference a table
    // dropped, or the unique index their key is: (the child's key, the
    // foreign key's name, its OID, its line).
    struct LostFk {
        std::string child;
        std::string name;
        uint64_t oid;
        std::string line;
    };
    std::vector<LostFk> lost_fks;
    auto dropped_key = [&](const Table& t) { return std::find(keys.begin(), keys.end(), rel_key(t.schema, t.name)) != keys.end(); };
    for (const auto& key: keys) {
        std::shared_ptr<const Table> parent;
        const Index* ix = st.catalog().index(key);
        if (ix && ix->unique) parent = st.catalog().table(ix->table);
        else if (!ix) parent = st.catalog().table(key);
        if (!parent) continue;
        for (const auto& [child, fk]: st.catalog().referencing(parent->oid)) {
            if (dropped_key(*child)) continue;
            if (ix) {
                auto tg = fk_target(st, *child, *fk);
                if (!tg || tg->key->name != ix->name) continue;
            }
            if (std::ranges::any_of(lost_fks, [&](const LostFk& l) { return l.oid == fk->oid; })) continue;
            const auto line = std::format("constraint {} on {} depends on {}", fk->name, described(st, rel_key(child->schema, child->name)),
                                          ix ? "index " + ix->name : described(st, rel_key(parent->schema, parent->name)));
            if (!cascade && !refused) {
                refused = std::format("cannot drop {} {} because other objects depend on it", kind, ix ? ix->name : parent->name);
            }
            if (!cascade) why.emplace_back(fk->oid, line);
            lost_fks.push_back(LostFk{rel_key(child->schema, child->name), fk->name, fk->oid, line});
        }
        // P1c4b: a partition dropped (not with its parent) is referenced by
        // the foreign keys of its ancestors (their constraints for it).
        if (ix || !parent->partition()) continue;
        for (uint64_t at = parent->part_parent; at;) {
            auto a = st.catalog().table_of_rid(at);
            if (!a || dropped_key(*a)) break;
            for (const auto& [child, fk]: st.catalog().referencing(a->oid)) {
                if (dropped_key(*child)) continue;
                if (std::ranges::any_of(lost_fks, [&](const LostFk& l) { return l.oid == fk->oid; })) continue;
                const auto line = std::format("constraint {} on {} depends on {}", fk->name, described(st, rel_key(child->schema, child->name)),
                                              described(st, rel_key(parent->schema, parent->name)));
                if (!cascade && !refused) refused = std::format("cannot drop {} {} because other objects depend on it", kind, parent->name);
                if (!cascade) why.emplace_back(fk->oid, line);
                lost_fks.push_back(LostFk{rel_key(child->schema, child->name), fk->name, fk->oid, line});
            }
            at = a->partition() ? a->part_parent : 0;
        }
    }
    // G16: the policies of tables not dropped that read a relation dropped.
    struct LostPolicy {
        std::string table;
        std::string name;
        uint64_t oid;
    };
    std::vector<LostPolicy> lost_policies;
    {
        std::vector<std::pair<uint64_t, std::string>> gone;   // (RID, key)
        for (const auto& key: keys) {
            if (const auto* v = st.catalog().view(key)) gone.emplace_back(v->oid, key);
            else if (auto t = st.catalog().table(key)) gone.emplace_back(t->oid, key);
            else if (auto q = st.catalog().sequence(key)) gone.emplace_back(q->oid, key);
        }
        for (const auto& r: readers) gone.emplace_back(r.second, r.first);
        for (const auto& t: st.catalog().contents().tables) {
            if (dropped_key(*t) || std::ranges::any_of(readers, [&](const auto& r) { return r.first == rel_key(t->schema, t->name); })) continue;
            for (const auto& pol: t->policies) {
                for (const auto& [rid, gk]: gone) {
                    if (std::ranges::find(pol.refs, rid) == pol.refs.end()) continue;
                    if (!cascade && !refused) {
                        const auto* v = st.catalog().view(gk);
                        auto gt = st.catalog().table(gk);
                        refused = std::format("cannot drop {} {} because other objects depend on it", kind,
                                              shown_rel(st, gk, v ? v->name : gt ? gt->name : gk));
                    }
                    if (!cascade) {
                        why.emplace_back(pol.oid, std::format("policy {} on table {} depends on {}", pol.name,
                                                              shown_rel(st, rel_key(t->schema, t->name), t->name), described(st, gk)));
                    }
                    lost_policies.push_back(LostPolicy{rel_key(t->schema, t->name), pol.name, pol.oid});
                    break;
                }
            }
        }
    }
    // The readers' order: depth first from the relations dropped (PostgreSQL's).
    std::map<uint64_t, size_t> reader_order;
    {
        std::vector<std::tuple<std::string, uint64_t, std::string>> firsts;
        for (const auto& key: keys) {
            if (st.catalog().index(key)) continue;
            LOGOS_TRY(auto deps, st.dependents(key));
            std::ranges::sort(deps, {}, [](const auto& d) { return d.second; });
            for (auto& [dk, doid]: deps) {
                if (std::find(keys.begin(), keys.end(), dk) == keys.end()) firsts.emplace_back(dk, doid, std::string());
            }
        }
        LOGOS_TRY(auto all, readers_depth_first(st, std::move(firsts), keys));
        for (const auto& r: all) reader_order.emplace(std::get<1>(r), reader_order.size());
    }
    if (refused) {
        in_reader_order(why, reader_order);
        std::string detail;
        for (const auto& [oid, line]: why) detail += (detail.empty() ? "" : "\n") + line;
        return sql_error_detail_hint("2BP01", std::move(*refused), detail, "Use DROP ... CASCADE to drop the dependent objects too.");
    }
    if (dropped) {
        std::vector<std::pair<uint64_t, std::string>> named;
        for (const auto& d: readers) named.emplace_back(d.second, described(st, d.first));
        if (all) {
            std::unordered_set<uint64_t> oids;   // P1b: a partition of one of them goes with it, unnamed
            for (const auto& key: keys) {
                if (const auto* v = st.catalog().view(key)) oids.insert(v->oid);
                else if (auto t = st.catalog().table(key)) oids.insert(t->oid);
            }
            for (const auto& key: keys) {
                if (auto pt = st.catalog().table(key); pt && pt->partition() && oids.contains(pt->part_parent)) continue;
                if (const auto* v = st.catalog().view(key)) named.emplace_back(v->oid, described(st, key));
                else if (auto t = st.catalog().table(key)) named.emplace_back(t->oid, described(st, key));
                else if (auto q = st.catalog().sequence(key)) {
                    // One its table owns goes with the table, unnamed (PostgreSQL's automatic dependency).
                    auto owner = q->owner ? st.catalog().table_of_rid(q->owner) : nullptr;
                    if (owner && std::find(keys.begin(), keys.end(), rel_key(owner->schema, owner->name)) != keys.end()) continue;
                    named.emplace_back(q->oid, described(st, key));
                }
            }
        }
        for (const auto& l: lost_fks) {
            auto c = st.catalog().table(l.child);
            named.emplace_back(l.oid, std::format("constraint {} on table {}", l.name, c ? c->name : l.child));
        }
        for (const auto& l: lost_policies) {
            auto c = st.catalog().table(l.table);
            named.emplace_back(l.oid, std::format("policy {} on table {}", l.name, c ? c->name : l.table));
        }
        in_reader_order(named, reader_order);
        for (auto& [oid, d]: named) dropped->push_back(std::move(d));
        for (const auto& [t, attnum]: lost_defaults) {
            dropped->push_back(std::format("default value for column {} of table {}", column_named(*t, attnum), t->name));
        }
    }
    for (const auto& [t, attnum]: lost_defaults) {
        auto now = st.catalog().table_of_rid(t->oid);
        if (!now) continue;
        LOGOS_TRY_VOID(alter_by_text(st, *now, std::format("ALTER TABLE {}.{} ALTER COLUMN {} DROP DEFAULT",
                                                           sql_ident(st.catalog().schema_name(now->schema)), sql_ident(now->name),
                                                           sql_ident(column_named(*now, attnum)))));
    }
    for (const auto& l: lost_fks) {
        if (auto c = st.catalog().table(l.child)) { LOGOS_TRY_VOID(fkey_clones_dropped(st, *c, l.name)); }   // P1c4a
        LOGOS_TRY_VOID(st.drop_fkey(l.child, l.name));
    }
    for (const auto& l: lost_policies) {
        LOGOS_TRY_VOID(st.drop_policy(l.table, l.name));
    }
    std::ranges::sort(readers, std::greater<>{}, [](const auto& d) { return d.second; });
    for (const auto& d: readers) {
        if (st.catalog().view(d.first)) {
            LOGOS_TRY_VOID(st.drop_view(d.first));
        }
        else if (auto mt = st.catalog().table(d.first); mt && mt->matview()) {   // G11
            const uint64_t moid = mt->oid;
            LOGOS_TRY_VOID(st.drop_table(d.first));
            LOGOS_TRY_VOID(drop_owned(st, moid, std::nullopt));
            LOGOS_TRY_VOID(unlink_defaults(st, moid, std::nullopt));
        }
    }
    // The views among them first, the later made first: one may read another.
    std::vector<std::pair<uint64_t, std::string>> views;
    for (const auto& key: keys) {
        if (const auto* v = st.catalog().view(key)) views.emplace_back(v->oid, key);
    }
    std::ranges::sort(views, std::greater<>{});
    for (const auto& [oid, key]: views) {
        LOGOS_TRY_VOID(st.drop_view(key));
    }
    for (const auto& key: keys) {
        if (auto t = st.catalog().table(key)) {
            const uint64_t toid = t->oid;
            LOGOS_TRY_VOID(st.drop_table(key));
            // Its sequences go with it; its defaults' links too.
            LOGOS_TRY_VOID(drop_owned(st, toid, std::nullopt));
            LOGOS_TRY_VOID(unlink_defaults(st, toid, std::nullopt));
        }
        else if (st.catalog().index(key)) {
            // P1c2a: a partitioned table's: the indexes attached to it too.
            std::vector<std::string> tree;
            index_subtree(st, key, tree);
            for (const auto& k: tree) {
                if (st.catalog().index(k)) { LOGOS_TRY_VOID(st.drop_index(k)); }
            }
        }
        else if (st.catalog().sequence(key)) {
            LOGOS_TRY_VOID(st.drop_sequence(key));   // (dropped with its table above: not there)
        }
    }
    return {};
}

// PostgreSQL's command tag of a statement run (CommandComplete's; psql prints it).
std::string command_tag(const Stmt& s, int64_t changes, int64_t rows, bool was_aborted)
{
    auto kind_word = [&]() -> std::string {
        const std::string k(NamedRef(s).object_kind());   // RENAME's (B5b)
        return k == "view" ? "VIEW" : k == "index" ? "INDEX" : k == "sequence" ? "SEQUENCE" : k == "materialized view" ? "MATERIALIZED VIEW" : "TABLE";
    };
    switch (s.kind) {
        case SK::select: return std::format("SELECT {}", rows);
        case SK::explain: return "EXPLAIN";
        case SK::show: return "SHOW";
        case SK::insert: return std::format("INSERT 0 {}", changes);
        case SK::update: return std::format("UPDATE {}", changes);
        case SK::delete_: return std::format("DELETE {}", changes);
        case SK::merge: return std::format("MERGE {}", changes);
        case SK::create_role: return "CREATE ROLE";
        case SK::alter_role: return "ALTER ROLE";
        case SK::drop_role: return "DROP ROLE";
        case SK::grant_role: return "GRANT ROLE";
        case SK::revoke_role: return "REVOKE ROLE";
        case SK::reassign_owned: return "REASSIGN OWNED";
        case SK::drop_owned: return "DROP OWNED";
        case SK::grant_priv: return "GRANT";
        case SK::revoke_priv: return "REVOKE";
        case SK::alter_default_privs: return "ALTER DEFAULT PRIVILEGES";
        case SK::comment_on: return "COMMENT";
        case SK::collation:
            return NamedRef(s).alter_op() == "drop" ? "DROP COLLATION" : NamedRef(s).alter_op() == "refresh_db" ? "ALTER DATABASE"
                 : NamedRef(s).alter_op() == "create" || NamedRef(s).alter_op() == "from" ? "CREATE COLLATION" : "ALTER COLLATION";
        case SK::text_search: {   // FTS3
            std::string k(NamedRef(s).object_kind());
            for (auto& ch: k) ch = char(std::toupper(uint8_t(ch)));
            return (NamedRef(s).alter_op() == "drop" ? "DROP TEXT SEARCH " : NamedRef(s).alter_op() == "create" ? "CREATE TEXT SEARCH " : "ALTER TEXT SEARCH ") + k;
        }
        case SK::policy: {   // G16; B5e1
            const AttachedRef a(s);
            return a.alter_op() == "drop" ? "DROP POLICY" : a.alter_op() == "create" ? "CREATE POLICY" : "ALTER POLICY";
        }
        case SK::alter_view_opts: return NamedRef(s).object_kind() == "index" ? "ALTER INDEX" : "ALTER VIEW";
        case SK::lock_table: return "LOCK TABLE";
        case SK::extension:
            return NamedRef(s).alter_op() == "drop" ? "DROP EXTENSION" : NamedRef(s).alter_op() == "create" ? "CREATE EXTENSION" : "ALTER EXTENSION";
        case SK::alter_owner: {
            std::string w = "ALTER " + std::string(NamedRef(s).object_kind());
            for (auto& ch: w) ch = char(std::toupper(uint8_t(ch)));
            return w;
        }
        case SK::create_table: {   // B5g2
            const CreateTableRef t(s);
            if (t.matview() && t.no_data()) return "CREATE MATERIALIZED VIEW";
            // G13: WITH NO DATA; H-R8: an EXECUTE's is "SELECT 0" (ExecCreateTableAs
            // runs it: its tag the query's count).
            if (t.no_data() && t.exec_name().empty()) return "CREATE TABLE AS";
            return statement_query(s) || !t.exec_name().empty() ? std::format("SELECT {}", changes) : "CREATE TABLE";
        }
        case SK::drop_table: return NamedRef(s).matview() ? "DROP MATERIALIZED VIEW" : "DROP TABLE";
        case SK::refresh_matview: return "REFRESH MATERIALIZED VIEW";
        case SK::create_index: return "CREATE INDEX";
        case SK::drop_index: return "DROP INDEX";
        case SK::create_view: return "CREATE VIEW";
        case SK::drop_view: return "DROP VIEW";
        case SK::create_sequence: return "CREATE SEQUENCE";
        case SK::alter_sequence: return "ALTER SEQUENCE";
        case SK::drop_sequence: return "DROP SEQUENCE";
        case SK::create_type: return TypeDefRef(s).object_kind() == "domain" ? "CREATE DOMAIN" : "CREATE TYPE";
        case SK::alter_type: return TypeDefRef(s).object_kind() == "domain" ? "ALTER DOMAIN" : "ALTER TYPE";
        case SK::drop_type: return TypeDefRef(s).object_kind() == "domain" ? "DROP DOMAIN" : "DROP TYPE";
        case SK::create_function: return RoutineRef(s).object_kind() == "module" ? "CREATE MODULE" : RoutineRef(s).fn_kind() == 'p' ? "CREATE PROCEDURE" : "CREATE FUNCTION";
        case SK::create_trigger: return "CREATE TRIGGER";
        case SK::drop_trigger: return "DROP TRIGGER";
        case SK::alter_trigger: return "ALTER TRIGGER";
        case SK::drop_function: return RoutineRef(s).object_kind() == "module" ? "DROP MODULE" : RoutineRef(s).object_kind() == "procedure" ? "DROP PROCEDURE" : RoutineRef(s).object_kind() == "routine" ? "DROP ROUTINE" : "DROP FUNCTION";
        case SK::alter_function: return RoutineRef(s).object_kind() == "procedure" ? "ALTER PROCEDURE" : RoutineRef(s).object_kind() == "routine" ? "ALTER ROUTINE" : "ALTER FUNCTION";
        case SK::call: return "CALL";
        case SK::do_block: return "DO";
        case SK::begin: {
            // START TRANSACTION's own tag (PostgreSQL's; S-R12).
            const auto w = s.text.find_first_not_of(" \t\r\n");
            const bool start = w != std::string::npos && s.text.size() >= w + 5
                && std::ranges::equal(std::string_view(s.text).substr(w, 5), std::string_view("start"),
                                      [](char a, char b) { return (a | 0x20) == b; });
            return start ? "START TRANSACTION" : "BEGIN";
        }
        case SK::commit:
            // PREPARE TRANSACTION never prepares (none here): rolled back.
            if (UtilRef(s).object_kind() == "prepare") return "ROLLBACK";
            return was_aborted ? "ROLLBACK" : "COMMIT";
        case SK::rollback: return "ROLLBACK";
        case SK::savepoint: return "SAVEPOINT";
        case SK::rollback_to: return "ROLLBACK";
        case SK::release: return "RELEASE";
        case SK::truncate: return "TRUNCATE TABLE";
        case SK::rename: return "ALTER " + kind_word();
        case SK::alter_table: return AlterRef(s).matview() ? "ALTER MATERIALIZED VIEW" : "ALTER TABLE";   // B5g3
        case SK::create_schema: return "CREATE SCHEMA";
        case SK::drop_schema: return "DROP SCHEMA";
        case SK::set: return UtilRef(s).values().empty() && s.text.size() >= 5 && (s.text[0] == 'r' || s.text[0] == 'R') ? "RESET" : "SET";
        case SK::checkpoint: return "CHECKPOINT";
        case SK::create_database: return "CREATE DATABASE";
        case SK::drop_database: return "DROP DATABASE";
        case SK::alter_database: return "ALTER DATABASE";
        case SK::listen: return "LISTEN";
        case SK::unlisten: return "UNLISTEN";
        case SK::notify: return "NOTIFY";
        case SK::copy: return std::format("COPY {}", changes);
        case SK::discard: {
            std::string w(UtilRef(s).object_kind());
            for (char& c: w) c = char(std::toupper(uint8_t(c)));
            return "DISCARD " + w;
        }
        case SK::deallocate: return UtilRef(s).name().empty() ? "DEALLOCATE ALL" : "DEALLOCATE";
        case SK::prepare: return "PREPARE";
        case SK::execute: return "EXECUTE";
        case SK::declare_cursor: return "DECLARE CURSOR";
        case SK::fetch: return std::format("{} {}", UtilRef(s).fetch().move ? "MOVE" : "FETCH", UtilRef(s).fetch().move ? changes : rows);
        case SK::close_cursor: return UtilRef(s).name().empty() ? "CLOSE CURSOR ALL" : "CLOSE CURSOR";
        case SK::maintenance: {
            std::string w(UtilRef(s).object_kind());
            for (char& c: w) c = char(std::toupper(uint8_t(c)));
            return w;
        }
        case SK::set_transaction: return "SET";
        case SK::set_constraints: return "SET CONSTRAINTS";
    }
    return "";
}

// A notice of the statement's run (S2).
void notice(Prepared& p, std::string_view state, std::string message, std::string detail, const char* severity)
{
    p.notices.push_back(Notice{severity, std::string(state), std::move(message), std::move(detail)});
}

// PostgreSQL's notice of a CASCADE's drops: one named, or their count and
// each in its DETAIL.
void cascade_notice(Prepared& p, const std::vector<std::string>& dropped)
{
    if (dropped.empty()) return;
    if (dropped.size() == 1) {
        notice(p, "00000", "drop cascades to " + dropped[0]);
        return;
    }
    std::string detail;
    for (const auto& d: dropped) detail += (detail.empty() ? "" : "\n") + ("drop cascades to " + d);
    notice(p, "00000", std::format("drop cascades to {} other objects", dropped.size()), std::move(detail));
}

// The session's temporary relations dropped, their schema too (DISCARD TEMP,
// the session's end); the schema's name kept for the next.
Expected<void> discard_temp(Storage& st)
{
    const auto t = st.catalog().temp();
    if (!t) return {};
    t->on_commit.clear();
    if (t->name.empty()) return {};
    const auto oid = st.catalog().schema_oid(t->name);
    if (!oid) return {};
    // The temporary functions (of temporary objects) first.
    for (const auto& f: st.catalog().contents().functions) {
        if (SessionCatalog::is_temp_id(f->oid)) {
            LOGOS_TRY_VOID(st.drop_function(f->oid));
        }
    }
    LOGOS_TRY_VOID(drop_relations(st, st.catalog().relations_in(*oid), true, "schema", nullptr, true));
    return st.drop_schema(t->name);
}

// The ON COMMIT actions kept by the tables' keys: a renamed table's moved to
// its new key (Q-R26: its action was lost), a gone one's forgotten.
void rekey_on_commit(Storage& st, TempSchema& t)
{
    std::optional<SessionCatalog::Contents> all;
    std::vector<std::pair<std::string, TempSchema::Action>> moved;
    for (auto it = t.on_commit.begin(); it != t.on_commit.end();) {
        auto tab = st.catalog().table(it->first);
        if (tab && tab->oid == it->second.rid) {
            ++it;
            continue;
        }
        if (!all) all = st.catalog().contents();
        for (const auto& x: all->tables) {
            if (x->oid == it->second.rid) {
                moved.emplace_back(rel_key(x->schema, x->name), it->second);
                break;
            }
        }
        it = t.on_commit.erase(it);
    }
    for (auto& [k, a]: moved) t.on_commit.insert_or_assign(std::move(k), a);
}

// A commit's ON COMMIT actions, in its transaction before the store's commit:
// DELETE ROWS's tables emptied, DROP's dropped (an action of a table gone forgotten).
// H-R3: at a commit, the enums' labels added by it usable (their types'
// descriptions made again), the types made by it no longer fresh.
Expected<void> pending_enums_committed(Storage& st)
{
    if (!st.enums_pending) return {};
    st.enums_pending = false;
    for (const auto& u: st.catalog().user_types()) {
        if (u->kind != 'e' || (u->pending.empty() && !u->fresh)) continue;
        auto n = std::make_shared<UserType>(*u);
        n->pending.clear();
        n->fresh = false;
        LOGOS_TRY_VOID(st.redefine_type(std::move(n)));
    }
    return {};
}

Expected<void> on_commit_actions(Storage& st)
{
    LOGOS_TRY_VOID(pending_enums_committed(st));
    const auto t = st.catalog().temp();
    if (!t) return {};
    if (!t->on_commit.empty()) rekey_on_commit(st, *t);
    // K-R2: a table emptied referenced by one that is not (heap_truncate_check_FKs).
    std::unordered_set<uint64_t> emptied;
    for (const auto& [k, a]: t->on_commit) {
        if (a.what == TempSchema::OnCommit::delete_rows) emptied.insert(a.rid);
    }
    for (const auto& [k, a]: t->on_commit) {
        if (a.what != TempSchema::OnCommit::delete_rows) continue;
        auto tab = st.catalog().table(k);
        if (!tab || tab->oid != a.rid) continue;
        for (const auto& [child, fk]: st.catalog().referencing(tab->oid)) {
            if (emptied.contains(child->oid)) continue;
            return sql_error_detail("0A000", "unsupported ON COMMIT and foreign key combination",
                                    std::format("Table \"{}\" references \"{}\", but they do not have the same ON COMMIT setting.",
                                                child->name, tab->name));
        }
    }
    for (auto it = t->on_commit.begin(); it != t->on_commit.end();) {
        auto tab = st.catalog().table(it->first);
        if (!tab || tab->oid != it->second.rid) {
            it = t->on_commit.erase(it);
            continue;
        }
        if (it->second.what == TempSchema::OnCommit::delete_rows) {
            LOGOS_TRY_VOID(st.truncate(*tab));
            ++it;
            continue;
        }
        const std::string key = it->first;
        it = t->on_commit.erase(it);
        LOGOS_TRY_VOID(drop_relations(st, {key}, true, "table"));
    }
    return {};
}

// After a rollback: the actions of tables it took away forgotten.
void forget_rolled_back(Storage& st)
{
    const auto t = st.catalog().temp();
    if (t && !t->on_commit.empty()) rekey_on_commit(st, *t);
}

// DROP of another kind's relation: PostgreSQL's hint of the right DROP.
// A DROP of a relation not there: PostgreSQL's message names the relation
// alone, or a named schema not there (3F000; pg_temp is there once the
// session made its temporary schema). T-R1.
std::pair<std::string, const char*> drop_missing(const Storage& st, const char* kind, std::string_view schema,
                                                 std::string_view name, const char* code)
{
    const bool there = schema == "pg_temp" ? st.catalog().temp() && !st.catalog().temp()->name.empty() : bool(st.catalog().schema_oid(schema));
    if (!schema.empty() && !there) {
        return {std::format("schema \"{}\" does not exist", schema), "3F000"};
    }
    return {std::format("{} \"{}\" does not exist", kind, name), code};
}

std::string drop_hint(const Storage& st, const std::string& key)
{
    if (auto t = st.catalog().table(key)) {
        return t->matview() ? "Use DROP MATERIALIZED VIEW to remove a materialized view." : "Use DROP TABLE to remove a table.";
    }
    if (st.catalog().view(key)) return "Use DROP VIEW to remove a view.";
    if (st.catalog().index(key)) return "Use DROP INDEX to remove an index.";
    if (st.catalog().sequence(key)) return "Use DROP SEQUENCE to remove a sequence.";
    return {};
}

// CREATE SEQUENCE (docs/sql-sequences-design.md, SQ1).
// OWNED BY table.column | NONE: the column's table RID and attnum (0: NONE),
// PostgreSQL's process_owned_by checks.
Expected<std::pair<uint64_t, int16_t>> owned_by_of(const Storage& st, const SeqOpt& o, uint64_t seq_schema)
{
    if (o.names.size() == 1 && o.names[0] == "none") return std::pair<uint64_t, int16_t>{0, 0};
    if (o.names.size() < 2 || o.names.size() > 3) {
        return sql_error_detail_hint("42601", "invalid OWNED BY option", "", "Specify OWNED BY table.column or OWNED BY NONE.");
    }
    const std::string column = o.names.back();
    const std::string schema = o.names.size() == 3 ? o.names[0] : std::string();
    const std::string table = o.names[o.names.size() - 2];
    const auto key = st.catalog().resolve(schema, table);
    if (key.empty()) return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(schema, table)));
    auto t = st.catalog().table(key);
    if (!t) {
        // PostgreSQL's DETAIL names the kind (S-R12).
        const char* kind = st.catalog().index(key) ? "indexes" : st.catalog().view(key) ? "views" : st.catalog().sequence(key) ? "sequences" : nullptr;
        if (kind) {
            return sql_error_detail("42809", std::format("sequence cannot be owned by relation \"{}\"", table),
                                    std::format("This operation is not supported for {}.", kind));
        }
        return sql_error("42809", std::format("sequence cannot be owned by relation \"{}\"", table));
    }
    if (t->schema != seq_schema) return sql_error("55000", "sequence must be in same schema as table it is linked to");
    const int i = t->find(column);
    if (i < 0) return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", column, table));
    return std::pair<uint64_t, int16_t>{t->oid, attnum_of(*t, size_t(i))};
}
}   // namespace session_impl

}   // namespace memoria::sql

