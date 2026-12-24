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

// A table's and a type's definitions built from their DDL (CREATE, ALTER,
// LIKE, partitions), as the session's DDL and the store's catalog replay make
// them, and the store's uses of them (docs/sql-catalog-split-design.md, 2.4).

#include "table_def.hpp"
#include "l3.hpp"
#include "../ir/l2_write.hpp"

#include <memoria/sql/enum.hpp>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/range.hpp>

#include <format>

namespace memoria::sql {

using namespace ast;

// A table's column of the type: any but a record or a reg type (arrays are
// stored as their bytes; docs/sql-testing-plan.md, F10). An anonymous record
// is PostgreSQL's pseudo-type, its array too (Q-R28: a record[] column made by
// CREATE TABLE AS was stored, and the store did not open again: its type's
// name, "record[]", is no type).
Expected<void> storable(const std::string& col, SqlType type)
{
    const bool record = type.id == TypeId::record || (type.id == TypeId::array && type.elem == TypeId::record);
    if (record && !record_shape_name(type.mod)) {   // a composite type's is stored (G3c)
        return sql_error("42P16", std::format("column \"{}\" has pseudo-type {}", col, type.id == TypeId::record ? "record" : "record[]"));
    }
    if (is_reg(type.id)) {
        return sql_error("0A000", std::format("column \"{}\": a table's column of type {} is not supported yet", col, type_name(type)));
    }
    return {};
}

namespace ddl_impl {


struct BoundIndex {
    uint64_t oid{};
    std::string sql;
    std::vector<std::pair<std::string, SqlType>> shape;
    TextPool pool;
    std::vector<SqlType> params;
    std::vector<BExprP> keys;   // none: the column's value
    BExprP pred;
};

bool same_shape(const BoundIndex& b, const Table& t)
{
    if (b.shape.size() != t.cols.size()) return false;
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (b.shape[i].first != t.cols[i].name || b.shape[i].second != t.cols[i].type) return false;
    }
    return true;
}

Expected<const BoundIndex*> bound_index(StoreAccess& st, const Table& t, const Index& ix)
{
    thread_local std::unordered_map<const Index*, std::unique_ptr<BoundIndex>> cache;
    auto it = cache.find(&ix);
    if (it == cache.end() || it->second->oid != ix.oid || it->second->sql != ix.sql || !same_shape(*it->second, t)) {
        auto b = std::make_unique<BoundIndex>();
        b->oid = ix.oid;
        b->sql = ix.sql;
        for (const auto& c: t.cols) b->shape.emplace_back(c.name, c.type);
        Binder binder(st, b->pool, b->params);
        for (size_t i = 0; i < ix.cols.size(); i++) {
            BExprP k;
            if (i < ix.exprs.size() && ix.exprs[i]) {
                LOGOS_TRY(k, binder.bind_index_part(*ix.exprs[i], t, false, false));
            }
            b->keys.push_back(std::move(k));
        }
        if (ix.where) {
            LOGOS_TRY(b->pred, binder.bind_index_part(*ix.where, t, true, false));
        }
        if (cache.size() >= 256) cache.clear();
        it = cache.insert_or_assign(&ix, std::move(b)).first;
    }
    return it->second.get();
}

}   // namespace ddl_impl

// G10: WITH (storage parameters), PostgreSQL's reloptions.c: `kind` 'i' a
// btree index's, 'g' a gin index's, 't' a table's; a value missing: "true"
// (kept so). They change nothing here. `names_only`: RESET's, the names
// checked, no values.
Expected<void> check_reloptions(std::vector<std::pair<std::string, std::string>>& opts, char kind, bool names_only)
{
    struct Opt {
        std::string_view name;
        char type;               // 'i' integer, 'r' real, 'b' boolean, 'e' auto|on|off
        double lo, hi;
    };
    static constexpr Opt btree[] = {{"fillfactor", 'i', 10, 100}, {"deduplicate_items", 'b', 0, 0}};
    static constexpr Opt gin[] = {{"fastupdate", 'b', 0, 0}, {"gin_pending_list_limit", 'i', 64, 2147483647}};
    static constexpr Opt table[] = {
        {"fillfactor", 'i', 10, 100}, {"toast_tuple_target", 'i', 128, 8160}, {"parallel_workers", 'i', 0, 1024},
        {"autovacuum_enabled", 'b', 0, 0}, {"autovacuum_vacuum_threshold", 'i', 0, 2147483647},
        {"autovacuum_vacuum_insert_threshold", 'i', -1, 2147483647}, {"autovacuum_analyze_threshold", 'i', 0, 2147483647},
        {"autovacuum_vacuum_cost_limit", 'i', 1, 10000}, {"autovacuum_freeze_min_age", 'i', 0, 1000000000},
        {"autovacuum_freeze_max_age", 'i', 100000, 2000000000}, {"autovacuum_freeze_table_age", 'i', 0, 2000000000},
        {"autovacuum_multixact_freeze_min_age", 'i', 0, 1000000000}, {"autovacuum_multixact_freeze_max_age", 'i', 10000, 2000000000},
        {"autovacuum_multixact_freeze_table_age", 'i', 0, 2000000000}, {"log_autovacuum_min_duration", 'i', -1, 2147483647},
        {"autovacuum_vacuum_cost_delay", 'r', 0, 100}, {"autovacuum_vacuum_scale_factor", 'r', 0, 100},
        {"autovacuum_vacuum_insert_scale_factor", 'r', 0, 100}, {"autovacuum_analyze_scale_factor", 'r', 0, 100},
        {"user_catalog_table", 'b', 0, 0}, {"vacuum_index_cleanup", 'e', 0, 0}, {"vacuum_truncate", 'b', 0, 0}};
    // H-R5: a view's (view_relopt_tab).
    static constexpr Opt view[] = {{"security_barrier", 'b', 0, 0}, {"security_invoker", 'b', 0, 0}, {"check_option", 'c', 0, 0}};
    std::span<const Opt> known = kind == 'g' ? std::span<const Opt>(gin) : kind == 'i' ? std::span<const Opt>(btree)
                               : kind == 'v' ? std::span<const Opt>(view) : std::span<const Opt>(table);
    for (size_t k = 0; k < opts.size(); k++) {
        auto& [name, value] = opts[k];
        std::string_view n = name;
        if (const auto dot = n.find('.'); dot != std::string_view::npos) {
            if (kind != 't' || n.substr(0, dot) != "toast") {
                return sql_error("22023", std::format("unrecognized parameter namespace \"{}\"", n.substr(0, dot)));
            }
            n.remove_prefix(dot + 1);
        }
        // H-R7: RESET's names (transformRelOptions' isReset): their namespace
        // checked, not the names (an unknown one removes nothing).
        if (names_only) continue;
        for (size_t j = 0; j < k; j++) {
            if (opts[j].first == name) return sql_error("22023", std::format("parameter \"{}\" specified more than once", n));
        }
        const Opt* o = nullptr;
        for (const auto& x: known) {
            if (x.name == n) o = &x;
        }
        if (!o) return sql_error("22023", std::format("unrecognized parameter \"{}\"", n));
        if (value.empty()) value = "true";
        std::string v = value;
        for (auto& c: v) c = char(std::tolower(uint8_t(c)));
        switch (o->type) {
            case 'b': {
                static constexpr std::string_view words[] = {"true", "false", "on", "off", "yes", "no", "1", "0", "t", "f", "y", "n"};
                if (std::ranges::find(words, std::string_view(v)) == std::end(words)) {
                    return sql_error("22023", std::format("invalid value for boolean option \"{}\": {}", n, value));
                }
                break;
            }
            case 'c':
                if (v != "local" && v != "cascaded") {
                    return sql_error_detail("22023", std::format("invalid value for enum option \"{}\": {}", n, value),
                                            "Valid values are \"local\" and \"cascaded\".");
                }
                break;
            case 'e':
                if (v != "auto" && v != "on" && v != "off" && v != "true" && v != "false") {
                    return sql_error_detail("22023", std::format("invalid value for enum option \"{}\": {}", n, value),
                                            "Valid values are \"on\", \"off\", and \"auto\".");
                }
                break;
            default: {
                char* end = nullptr;
                errno = 0;
                const double d = o->type == 'i' ? double(std::strtoll(v.c_str(), &end, 10)) : std::strtod(v.c_str(), &end);
                if (v.empty() || *end || errno) {
                    return sql_error("22023", std::format("invalid value for {} option \"{}\": {}", o->type == 'i' ? "integer" : "floating point", n, value));
                }
                if (d < o->lo || d > o->hi) {
                    auto num = [&](double x) { return o->type == 'i' ? std::format("{}", int64_t(x)) : std::format("{:.6f}", x); };
                    return sql_error_detail("22023", std::format("value {} out of bounds for option \"{}\"", value, n),
                                            std::format("Valid values are between \"{}\" and \"{}\".", num(o->lo), num(o->hi)));
                }
            }
        }
    }
    return {};
}

Expected<void> keyable(const Table& t, const std::vector<int>& cols)
{
    for (int c: cols) {
        const auto& col = t.cols[size_t(c)];
        if (col.type.id == TypeId::json || col.type.id == TypeId::jsonpath) {
            // No btree operator class, as PostgreSQL's.
            return sql_error_detail_hint("42704", std::format("data type {} has no default operator class for access method \"btree\"",
                                                                     col.type.id == TypeId::json ? "json" : "jsonpath"), {},
                                         "You must specify an operator class for the index or define a default operator class for the data type.");
        }
    }
    return {};
}

// PostgreSQL's MaxHeapAttributeNumber, INDEX_MAX_KEYS (54011; Q-R8: a row
// keeps its column count in 16 bits, and 65537 columns read back NULLs).
constexpr size_t MaxColumns = 1600;

// DEFAULT NULL (or a NULL cast): no default, PostgreSQL's (Q-R19: atthasdef
// was true, information_schema's column_default 'NULL').
ExprH default_of(const ExprH& e)
{
    ExprRef x = e ? ExprRef(e) : ExprRef();
    while (x && x.kind() == ast::EK::cast && !x.args().empty()) x = x.args()[0];
    if (x && x.kind() == ast::EK::literal && x.lit() == ast::Lit::null) return nullptr;
    return e;
}

// H-R3: a type as SQL a load reads again (its user type's name qualified,
// a domain's by its RID).
std::string type_sql(const StoreAccess& st, SqlType t, uint64_t domain)
{
    auto named = [&](const UserType& u) { return std::format("{}.{}", sql_ident(st.catalog().schema_name(u.schema)), sql_ident(u.name)); };
    if (domain) {
        if (auto d = st.catalog().user_type_by_rid(domain)) return named(*d) + (t.id == TypeId::array ? "[]" : "");
    }
    const bool array = t.id == TypeId::array;
    const SqlType e = array ? t.element() : t;
    uint32_t oid = 0;
    if (e.id == TypeId::enum_) oid = enum_desc(e.mod).oid;
    else if (e.id == TypeId::record && e.mod >= 0) {
        if (const auto* n = record_shape_name(e.mod)) oid = n->oid;
    }
    else if (e.id == TypeId::range) oid = range_desc(e.mod).oid;
    if (oid) {
        for (const auto& u: st.catalog().user_types()) {
            if (st.catalog().pg_oid(u->oid) == oid) return named(*u) + (array ? "[]" : "");
        }
    }
    return type_name(t) + collate_sql(t);
}

// PARTITION BY's text as the catalog keeps it.
std::string part_spec_sql(const ast::PartSpecDef& spec)
{
    std::string r = " PARTITION BY " + spec.strategy + " (";
    for (size_t i = 0; i < spec.keys.size(); i++) {
        const auto& k = spec.keys[i];
        if (i) r += ", ";
        r += k.col.empty() ? "(" + expr_sql_text(*k.expr) + ")" : sql_ident(k.col);
        if (!k.collation.empty()) r += " COLLATE " + k.collation;
        if (!k.opclass.empty()) r += " " + k.opclass;
    }
    return r + ")";
}

// CREATE TABLE ... (LIKE source [INCLUDING ...]) (F79): the statement as the
// columns, defaults, checks and keys written out, so the table's SQL (what a
// load reads again) does not depend on the source.
Expected<StmtP> expand_like(StoreAccess& st, const Stmt& s)
{
    const CreateTableRef ts(s);   // B5g2
    const auto ts_columns = ts.columns();
    const auto ts_likes = ts.likes();
    const auto ts_unique_keys = ts.unique_keys();
    const auto ts_key_names = ts.key_names();
    const auto ts_key_includes = ts.key_includes();
    const auto ts_checks = ts.checks();
    const auto ts_part_spec = ts.part_spec();
    std::vector<std::string> elems;
    // An identity column's clause (SQ3): its options written again.
    auto identity_text = [](char kind, const std::string& opts) {
        return std::format(" GENERATED {} AS IDENTITY{}", kind == 'a' ? "ALWAYS" : "BY DEFAULT", opts.empty() ? "" : " (" + opts + ")");
    };
    auto own = [&](const ast::ColumnDef& c) -> Expected<void> {
        LOGOS_TRY(auto type, type_named(c.type, &st.catalog()));
        std::string opts;
        for (const auto& o: c.identity_opts) opts += (opts.empty() ? "" : " ") + seq_opt_text(o);
        elems.push_back(std::format("{} {}{}{}{}", sql_ident(c.name), type_name(type), c.not_null ? " NOT NULL" : "",
                                    c.default_ ? " DEFAULT " + expr_text(*c.default_) : "",
                                    c.identity ? identity_text(c.identity, opts) : ""));
        return {};
    };
    auto like = [&](const ast::TableLike& l) -> Expected<void> {
        if (!l.bad_option.empty()) {
            return sql_error_at("42601", std::format("syntax error at or near \"{}\"", l.bad_option), l.bad_pos);
        }
        const auto key = st.catalog().resolve(l.schema, l.name);
        auto t = st.catalog().table(key);
        if (!t) {
            if (st.catalog().view(key)) return sql_error("0A000", std::format("LIKE of a view (\"{}\") is not supported", l.name));
            return sql_error_at("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(l.schema, l.name)), l.pos);
        }
        for (size_t i = 0; i < t->cols.size(); i++) {
            const auto& c = t->cols[i];
            // An identity column: its kind and its sequence's options with
            // INCLUDING IDENTITY (a new sequence), its default never (SQ3).
            std::string identity;
            if (c.identity && (l.including & ast::LikeIdentity)) {
                for (const auto& q: st.catalog().contents().sequences) {
                    if (q->identity && q->owner == t->oid && q->owner_col == attnum_of(*t, i)) identity = identity_text(c.identity, sequence_options(*q));
                }
            }
            // H-R4: a domain's column its domain; INCLUDING GENERATED its expression.
            std::string generated;
            if (c.generated && (l.including & ast::LikeGenerated)) {
                generated = std::format(" GENERATED ALWAYS AS ({}) {}", expr_text(*c.generated), c.gen_kind == 'v' ? "VIRTUAL" : "STORED");
            }
            const std::string type = c.domain || c.domain_elem ? type_sql(st, c.type, c.domain ? c.domain : c.domain_elem)
                                                               : type_name(c.type) + collate_sql(c.type);
            elems.push_back(std::format("{} {}{}{}{}{}", sql_ident(c.name), type, c.not_null ? " NOT NULL" : "",
                                        (l.including & ast::LikeDefaults) && c.default_ && !c.identity ? " DEFAULT " + expr_text(*c.default_) : "",
                                        identity, generated));
        }
        if (l.including & ast::LikeConstraints) {
            for (const auto& c: t->checks) elems.push_back(std::format("CONSTRAINT {} CHECK ({})", sql_ident(c.name), expr_text(*c.expr)));
        }
        if (l.including & ast::LikeIndexes) {
            for (const auto& u: t->uniques) {
                // A CREATE UNIQUE INDEX's is copied as an index, named as
                // CREATE INDEX names it (Q-R30: a UNIQUE constraint, t_b_key).
                if (std::ranges::any_of(st.catalog().contents().indexes, [&](const Index* ix) { return ix->table == key && ix->name == u.name; })) continue;
                std::string cols;
                for (int i: u.cols) cols += (cols.empty() ? "" : ", ") + sql_ident(t->cols[size_t(i)].name);
                elems.push_back(std::format("{} ({}){}", u.primary ? "PRIMARY KEY" : "UNIQUE", cols, include_sql(*t, u.include)));
            }
        }
        return {};
    };
    for (size_t i = 0; i <= ts_columns.size(); i++) {
        for (const auto& l: ts_likes) {
            if (l.at == i) {
                LOGOS_TRY_VOID(like(l));
            }
        }
        if (i < ts_columns.size()) {
            LOGOS_TRY_VOID(own(ts_columns[i]));
        }
    }
    for (size_t k = 0; k < ts_unique_keys.size(); k++) {
        std::string cols;
        for (const auto& c: ts_unique_keys[k]) cols += (cols.empty() ? "" : ", ") + sql_ident(c);
        const std::string name = k < ts_key_names.size() && !ts_key_names[k].empty() ? "CONSTRAINT " + sql_ident(ts_key_names[k]) + " " : "";
        elems.push_back(std::format("{}{} ({}){}", name, ts.has_pk() && k == 0 ? "PRIMARY KEY" : "UNIQUE", cols,
                                    key_include(ts_key_includes, k) ? include_sql(*key_include(ts_key_includes, k)) : std::string()));
    }
    for (const auto& c: ts_checks) {
        elems.push_back(std::format("{}CHECK ({})", c.name.empty() ? "" : "CONSTRAINT " + sql_ident(c.name) + " ", expr_text(*c.expr)));
    }
    std::string sql = "CREATE TABLE " + sql_ident(ts.name()) + " (";
    for (size_t i = 0; i < elems.size(); i++) sql += (i ? ", " : "") + elems[i];
    sql += ")";
    if (ts_part_spec) sql += part_spec_sql(*ts_part_spec);   // P1c2a: (LIKE t) PARTITION BY ...
    LOGOS_TRY(auto parsed, parse_sql(sql));
    if (parsed.size() != 1 || parsed[0]->kind != SK::create_table) {
        return sql_error("XX000", std::format("CREATE TABLE ... LIKE written out wrongly: {}", sql));
    }
    // B5g2: an L2 item; its caller reads the rest (schema, TEMP, ON COMMIT, two primary
    // keys) from the statement written.
    auto r = parsed[0];
    r->text = sql;
    return r;
}

namespace ddl_impl {


bool is_identity_type(TypeId id) noexcept
{
    return id == TypeId::int2 || id == TypeId::int4 || id == TypeId::int8;
}

Expected<void> identity_column(Column& col, const ast::ColumnDef& c, std::string_view table, bool serial)
{
    if (c.generated) {
        if (serial) {
            return sql_error("42601", std::format("both default and generation expression specified for column \"{}\" of table \"{}\"",
                                                  c.name, table));
        }
        col.generated = c.generated;
        col.gen_kind = c.gen_kind;
    }
    if (!c.identity) return {};
    if (serial || c.default_) {
        return sql_error("42601", std::format("both default and identity specified for column \"{}\" of table \"{}\"", c.name, table));
    }
    if (!is_identity_type(col.type.id)) return sql_error("22023", "identity column type must be smallint, integer, or bigint");
    col.identity = c.identity;
    col.not_null = true;
    return {};
}

uint32_t next_gen_seq(const Table& t)
{
    uint32_t m = uint32_t(t.cols.size());
    for (const auto& c: t.cols) m = std::max(m, c.gen_seq);
    return m + 1;
}

bool constraint_named(const Table& t, std::string_view n)
{
    return std::ranges::any_of(t.checks, [&](const Table::Check& c) { return c.name == n; })
        || std::ranges::any_of(t.uniques, [&](const UniqueKey& u) { return u.name == n; });
}

std::string check_name(const Table& t, std::string_view table, ExprRef e)
{
    std::vector<std::string> cols;
    auto walk = [&](this auto& self, ExprRef x) -> void {
        if (x.kind() == ast::EK::column && t.find(x.text()) >= 0 && std::find(cols.begin(), cols.end(), x.text()) == cols.end()) {
            cols.push_back(x.text());
        }
        for (const auto& a: x.args()) {
            if (a) self(a);
        }
        if (x.else_()) self(x.else_());
    };
    walk(e);
    return choose_name(table, cols.size() == 1 ? std::string_view(cols[0]) : std::string_view{}, "check",
                       [&](const std::string& n) { return constraint_named(t, n); });
}

Expected<void> deterministic_key(std::string_view what, SqlType type)
{
    const uint16_t coll = type.id == TypeId::array ? type.element().coll : type.coll;
    if (!collate_nondeterministic(coll)) return {};
    return sql_error_detail_hint("0A000", std::format("a unique key on \"{}\" of the nondeterministic collation \"{}\" is not supported", what,
                                                      collation_desc(coll).name),
                                 "A unique key's values are compared by their bytes.",
                                 "Use a deterministic collation for the key, or a unique index on an expression such as lower(...).");
}

Expected<void> pattern_opclass_ok(std::string_view opclass, SqlType type)
{
    if (!opclass.ends_with("_pattern_ops") || !collate_nondeterministic(type.coll)) return {};
    return sql_error("0A000", std::format("nondeterministic collations are not supported for operator class \"{}\"", opclass));
}

const std::vector<std::string>* key_include(const Stmt& s, size_t k)
{
    assert(!s.item && "key_include of an L2 item: pass its reader's key_includes()");   // B5g3
    return k < s.key_includes.size() && !s.key_includes[k].empty() ? &s.key_includes[k] : nullptr;
}
const std::vector<std::string>* key_include(const std::vector<std::vector<std::string>>& includes, size_t k)   // B5g2
{
    return k < includes.size() && !includes[k].empty() ? &includes[k] : nullptr;
}

}   // namespace ddl_impl

// G3b: a column of a domain keeps its RID; with no default of its own, the domain's.
void column_domain(Column& col, const ast::TypeName& tn, const TypeScope* scope)
{
    if (col.domain_default) {
        col.default_ = nullptr;
        col.domain_default = false;
    }
    col.domain = 0;
    col.domain_elem = 0;
    auto d = domain_named(tn, scope);
    if (!d && tn.name.ends_with("[]")) {
        // H-R3: an array of a domain: its elements the domain's (no default).
        ast::TypeName et = tn;
        while (et.name.ends_with("[]")) et.name.resize(et.name.size() - 2);
        if (auto e = domain_named(et, scope)) col.domain_elem = e->oid;
        return;
    }
    if (!d) return;
    col.domain = d->oid;
    if (!col.default_ && d->default_) {
        col.default_ = d->default_;
        col.domain_default = true;
    }
}

void name_not_nulls(Table& t, std::string_view table)
{
    if (table.empty()) table = t.name;
    std::vector<bool> nn(t.cols.size());
    for (size_t i = 0; i < t.cols.size(); i++) nn[i] = t.cols[i].not_null;
    for (const auto& u: t.uniques) {
        if (!u.primary) continue;
        for (int c: u.cols) nn[size_t(c)] = true;
    }
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (!nn[i]) t.cols[i].nn_name.clear();
    }
    auto taken = [&](const std::string& n) {
        return std::ranges::any_of(t.checks, [&](const Table::Check& x) { return x.name == n; })
            || std::ranges::any_of(t.uniques, [&](const UniqueKey& x) { return x.name == n; })
            || std::ranges::any_of(t.fkeys, [&](const ForeignKey& x) { return x.name == n; })
            || std::ranges::any_of(t.cols, [&](const Column& x) { return x.nn_name == n; });
    };
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (nn[i] && t.cols[i].nn_name.empty()) t.cols[i].nn_name = choose_name(table, t.cols[i].name, "not_null", taken);
    }
}

namespace ddl_impl {


}   // namespace ddl_impl

// P1b: a PARTITION BY's keys with a column renamed (a copy).
std::shared_ptr<const ast::PartSpecDef> renamed_part_spec(const ast::PartSpecDef& spec, std::string_view from, const std::string& to)
{
    auto r = std::make_shared<ast::PartSpecDef>(spec);
    for (auto& k: r->keys) {
        if (k.col == from) k.col = to;
        if (k.expr && reads_column(*k.expr, from)) k.expr = renamed_column(k.expr, from, to);
    }
    return r;
}

// P1b: whether a PARTITION BY's keys read the column.
bool part_spec_reads(const ast::PartSpecDef& spec, std::string_view col)
{
    return std::ranges::any_of(spec.keys, [&](const ast::PartKeyDef& k) { return k.col == col || (k.expr && reads_column(*k.expr, col)); });
}

// P1b: the partitioned table (the root or a partition) whose key reads the
// root table's column; empty: none (PostgreSQL's internal dependency of a
// partitioned table on its key's columns).
Expected<std::string> partition_key_user(StoreAccess& st, const Table& t, std::string_view col)
{
    if (!t.part_spec) return std::string();
    LOGOS_TRY(auto tree, partition_tree(st, t.oid));
    if (!tree) return std::string();
    std::vector<const PartNode*> order{tree->root.get()};
    for (size_t i = 0; i < order.size(); i++) {
        const PartNode& n = *order[i];
        std::shared_ptr<const ast::PartSpecDef> sp = t.part_spec;
        std::string name = t.name;
        if (auto v = st.catalog().table(n.key)) {
            sp = v->part_spec;
            name = v->name;
        }
        if (sp && part_spec_reads(*sp, col)) return name;
        for (const auto& c: n.children) {
            if (c.sub) order.push_back(c.sub.get());
        }
    }
    return std::string();
}

Expected<void> apply_alter_body(Table& t, const Stmt& s, const TypeScope* scope)
{
    const AlterRef ar(s);   // B5g3
    const auto ar_reloptions = ar.reloptions();
    const auto ar_columns = ar.columns();
    const auto ar_unique_keys = ar.unique_keys();
    const auto ar_checks = ar.checks();
    const auto ar_key_names = ar.key_names();
    const auto ar_default_ = ar.default_();
    if (ar.alter_op() == "set_reloptions" || ar.alter_op() == "reset_reloptions") {   // H-R7: ATExecSetRelOptions'
        for (const auto& [n, v]: ar_reloptions) {
            std::erase_if(t.reloptions, [&](const auto& o) { return o.first == n; });
            if (ar.alter_op() == "set_reloptions" && !n.starts_with("toast.")) t.reloptions.emplace_back(n, v.empty() ? std::string("true") : v);
        }
    }
    else if (ar.alter_op() == "row_security") {   // G16
        if (ar.target() == "enable") t.rls = true;
        else if (ar.target() == "disable") t.rls = false;
        else t.rls_force = ar.target() == "force";
    }
    else if (ar.alter_op() == "add") {
        const auto& c = ar_columns.at(0);
        if (t.find(c.name) >= 0) {
            return sql_error("42701", std::format("column \"{}\" of relation \"{}\" already exists", c.name, t.name));
        }
        if (!ar_unique_keys.empty()) {
            return sql_error("0A000", "ADD COLUMN with PRIMARY KEY or UNIQUE is not supported: add the column, then CREATE UNIQUE INDEX");
        }
        const auto serial = serial_type(c.type.name);
        if (serial && c.default_) {
            return sql_error("42601", std::format("multiple default values specified for column \"{}\" of table \"{}\"", c.name, t.name));
        }
        LOGOS_TRY(auto type, serial ? Expected<SqlType>(SqlType{*serial}) : type_named(c.type, scope));
        LOGOS_TRY_VOID(storable(c.name, type));
        if (t.cols.size() >= MaxColumns) {
            return sql_error("54011", std::format("tables can have at most {} columns", MaxColumns));
        }
        Column col;
        col.name = c.name;
        col.type = type;
        col.not_null = c.not_null || serial;
        col.default_ = default_of(c.default_);
        column_domain(col, c.type, scope);
        LOGOS_TRY_VOID(identity_column(col, c, t.name, bool(serial)));
        if (col.generated) col.gen_seq = next_gen_seq(t);
        number_columns(t);
        if (size_t(t.natts) >= MaxColumns) {
            // PostgreSQL's: the dropped columns count (their attnums are not reused).
            return sql_error("54011", std::format("tables can have at most {} columns", MaxColumns));
        }
        col.attnum = int16_t(t.natts + 1);
        t.natts = col.attnum;
        t.cols.push_back(std::move(col));
        auto taken = [&](const std::string& n) {
            return std::ranges::any_of(t.checks, [&](const Table::Check& x) { return x.name == n; })
                || std::ranges::any_of(t.uniques, [&](const UniqueKey& x) { return x.name == n; });
        };
        for (const auto& k: ar_checks) {
            std::string name = k.name;
            if (!name.empty() && taken(name)) {
                return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", name, t.name));
            }
            if (name.empty()) {
                name = choose_name(t.name, c.name, "check", taken);
            }
            t.checks.push_back(Table::Check{name, k.expr});
        }
    }
    else if (ar.alter_op() == "add_constraint") {
        // G2: a key or a check of the table's own (a foreign key is an object of
        // its own); its name the statement's run chose, written in the text.
        if (!ar_checks.empty()) {
            const auto& k = ar_checks[0];
            std::string name = k.name;
            if (!name.empty() && constraint_named(t, name)) {
                return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", name, t.name));
            }
            if (name.empty()) name = check_name(t, t.name, *k.expr);
            t.checks.push_back(Table::Check{name, k.expr, !ar.not_valid()});
        }
        if (!ar_unique_keys.empty()) {
            const auto ar_key_includes = ar.key_includes();   // (kept: key_include points into it)
            const bool pk = ar.has_pk();
            if (pk && !t.uniques.empty() && t.uniques[0].primary) {
                return sql_error("42P16", std::format("multiple primary keys for table \"{}\" are not allowed", t.name));
            }
            LOGOS_TRY(auto u, table_key(t, t.name, ar_unique_keys[0], pk, ar_key_names.empty() ? std::string() : ar_key_names[0],
                                        [](const std::string&) { return false; }, key_include(ar_key_includes, 0)));
            if (pk) t.uniques.insert(t.uniques.begin(), std::move(u));   // the primary key first
            else t.uniques.push_back(std::move(u));
        }
    }
    else if (ar.alter_op() == "validate_constraint") {
        // G2: a CHECK's (its rows checked by the statement's run).
        for (auto& c: t.checks) {
            if (c.name == ar.column()) c.validated = true;
        }
    }
    else if (ar.alter_op() == "rename_constraint") {
        // H-R2: a check's, a key's, a NOT NULL's (a foreign key: its object's, run's).
        auto named = [&](const std::string& n) {
            return std::ranges::any_of(t.checks, [&](const Table::Check& x) { return x.name == n; })
                || std::ranges::any_of(t.uniques, [&](const UniqueKey& x) { return x.name == n; })
                || std::ranges::any_of(t.fkeys, [&](const ForeignKey& x) { return x.name == n; })
                || std::ranges::any_of(t.cols, [&](const Column& x) { return x.nn_name == n; });
        };
        if (!named(ar.column())) return sql_error("42704", std::format("constraint \"{}\" for table \"{}\" does not exist", ar.column(), t.name));
        if (named(ar.target())) return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", ar.target(), t.name));
        for (auto& c: t.checks) if (c.name == ar.column()) c.name = ar.target();
        for (auto& u: t.uniques) if (u.name == ar.column()) u.name = ar.target();
        for (auto& c: t.cols) if (c.nn_name == ar.column()) c.nn_name = ar.target();
    }
    else if (ar.alter_op() == "drop_constraint") {
        // A CHECK's (K-R5), a key's (G2); a foreign key is an object of its own.
        auto n = std::erase_if(t.checks, [&](const Table::Check& c) { return c.name == ar.column(); });
        n += std::erase_if(t.uniques, [&](const UniqueKey& u) { return u.name == ar.column(); });
        if (n == 0) return sql_error("42704", std::format("constraint \"{}\" of relation \"{}\" does not exist", ar.column(), t.name));
    }
    else if (ar.alter_op() == "drop") {
        const int i = t.find(ar.column());
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", ar.column(), t.name));
        }
        // G4: the generated columns reading it: 2BP01, with CASCADE dropped too.
        // H-R4: every one in the DETAIL, the last first (reportDependentObjects').
        std::vector<int> gone{i};
        std::string detail;
        for (size_t g = t.cols.size(); g-- > 0;) {
            if (int(g) == i || !t.cols[g].generated || !reads_column(*t.cols[g].generated, ar.column())) continue;
            detail += (detail.empty() ? "" : "\n")
                    + std::format("column {} of table {} depends on column {} of table {}", t.cols[g].name, t.name, ar.column(), t.name);
            gone.push_back(int(g));
        }
        if (!ar.cascade() && gone.size() > 1) {
            return sql_error_detail_hint("2BP01", std::format("cannot drop column {} of table {} because other objects depend on it",
                                                              ar.column(), t.name),
                                         detail, "Use DROP ... CASCADE to drop the dependent objects too.");
        }
        std::ranges::sort(gone, std::greater<>());
        for (int x: gone) {
            const std::string name = t.cols[size_t(x)].name;
            t.cols.erase(t.cols.begin() + x);
            // Its keys and checks go with it (PostgreSQL's); the later columns move up.
            // PB4: a key including it too.
            std::erase_if(t.uniques, [&](const UniqueKey& u) {
                return std::ranges::find(u.cols, x) != u.cols.end() || std::ranges::find(u.include, x) != u.include.end();
            });
            for (auto& u: t.uniques) {
                for (auto& c: u.cols) {
                    if (c > x) c--;
                }
                for (auto& c: u.include) {
                    if (c > x) c--;
                }
            }
            std::erase_if(t.checks, [&](const Table::Check& c) { return reads_column(*c.expr, name); });
        }
    }
    else if (ar.alter_op() == "drop_expression" || ar.alter_op() == "set_expression") {
        // G4: ATExecDropExpression, ATExecSetExpression.
        const int i = t.find(ar.column());
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", ar.column(), t.name));
        }
        auto& col = t.cols[size_t(i)];
        if (!col.generated) {
            if (ar.alter_op() == "drop_expression" && ar.if_exists()) return {};   // the run's notice
            return sql_error(ar.alter_op() == "drop_expression" ? "55000" : "42611",
                             std::format("column \"{}\" of relation \"{}\" is not a generated column", ar.column(), t.name));
        }
        if (ar.alter_op() == "drop_expression") {
            if (col.gen_kind == 'v') {
                return sql_error_detail("0A000", "ALTER TABLE / DROP EXPRESSION is not supported for virtual generated columns",
                                        std::format("Column \"{}\" of relation \"{}\" is a virtual generated column.", ar.column(), t.name));
            }
            col.generated = nullptr;
            col.gen_kind = 0;
        }
        else {
            col.generated = ar_default_;
            col.gen_seq = next_gen_seq(t);
        }
    }
    else if (ar.alter_op() == "type") {
        // G2: the column's type (its rows converted by the statement's run).
        const int i = t.find(ar.column());
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", ar.column(), t.name));
        }
        auto named = type_named(ar_columns.at(0).type, scope);
        if (!named) {
            // H-R10: a COLLATE clause's error at the clause (type_named places it).
            const auto& ct = ar_columns.at(0).type;
            if (ct.coll_pos && to_string(named.error()).find("collation") != std::string::npos) return Unexpected(std::move(named.error()));
            return Unexpected(repositioned(std::move(named.error()), ar.type_pos()));
        }
        const SqlType type = *named;
        LOGOS_TRY_VOID(storable(ar.column(), type));
        auto& col = t.cols[size_t(i)];
        if (col.identity && !is_identity_type(type.id)) {
            return sql_error("22023", "identity column type must be smallint, integer, or bigint");
        }
        // G4: ATPrepAlterColumnType's: pg_depend's first (H-R4: the
        // dependency recorded first, `gen_seq`).
        const Column* user = nullptr;
        for (const auto& g: t.cols) {
            if (g.generated && &g != &col && reads_column(*g.generated, ar.column()) && (!user || g.gen_seq < user->gen_seq)) user = &g;
        }
        if (user) {
            return sql_error_detail("0A000", "cannot alter type of a column used by a generated column",
                                    std::format("Column \"{}\" is used by generated column \"{}\".", ar.column(), user->name));
        }
        if (col.generated) col.gen_seq = next_gen_seq(t);   // its expression's dependencies recorded again
        col.type = type;
        column_domain(col, ar_columns.at(0).type, scope);
        for (const auto& u: t.uniques) {
            if (std::ranges::find(u.cols, i) != u.cols.end()) { LOGOS_TRY_VOID(keyable(t, u.cols)); }
        }
    }
    else if (ar.alter_op() == "set_not_null" || ar.alter_op() == "drop_not_null") {
        // G2: the column's NOT NULL (its rows checked by the statement's run).
        const int i = t.find(ar.column());
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", ar.column(), t.name));
        }
        auto& col = t.cols[size_t(i)];
        if (ar.alter_op() == "drop_not_null") {
            for (const auto& u: t.uniques) {
                if (u.primary && std::ranges::find(u.cols, i) != u.cols.end()) {
                    return sql_error("42P16", std::format("column \"{}\" is in a primary key", ar.column()));
                }
            }
            if (col.identity) {
                return sql_error("42P16", std::format("column \"{}\" of relation \"{}\" is an identity column", ar.column(), t.name));
            }
        }
        col.not_null = ar.alter_op() == "set_not_null";
    }
    else if (ar.alter_op() == "default") {
        const int i = t.find(ar.column());
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", ar.column(), t.name));
        }
        if (t.cols[size_t(i)].identity) {
            return sql_error_detail_hint("42601", std::format("column \"{}\" of relation \"{}\" is an identity column", ar.column(), t.name), "",
                                         ar_default_ ? "" : "Use ALTER TABLE ... ALTER COLUMN ... DROP IDENTITY instead.");
        }
        if (t.cols[size_t(i)].generated) {
            return sql_error_detail_hint("42601", std::format("column \"{}\" of relation \"{}\" is a generated column", ar.column(), t.name), "",
                                         ar_default_ ? "Use ALTER TABLE ... ALTER COLUMN ... SET EXPRESSION instead."
                                                    : "Use ALTER TABLE ... ALTER COLUMN ... DROP EXPRESSION instead.");
        }
        auto& col = t.cols[size_t(i)];
        col.default_ = default_of(ar_default_);
        col.domain_default = false;
        if (!col.default_ && col.domain && scope) {
            // G3b: the domain's default again.
            if (auto d = scope->user_type_by_rid(col.domain); d && d->default_) {
                col.default_ = d->default_;
                col.domain_default = true;
            }
        }
    }
    else if (ar.alter_op().starts_with("identity_")) {
        // SQ3: the column's kind; its sequence is the caller's (the
        // statement's run), its default the sequence's.
        const int i = t.find(ar.column());
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", ar.column(), t.name));
        }
        auto& col = t.cols[size_t(i)];
        if (ar.alter_op() == "identity_add") {
            if (!is_identity_type(col.type.id)) return sql_error("22023", "identity column type must be smallint, integer, or bigint");
            if (!col.not_null) {
                return sql_error("55000", std::format("column \"{}\" of relation \"{}\" must be declared NOT NULL before identity can be added",
                                                      col.name, t.name));
            }
            if (col.identity) return sql_error("55000", std::format("column \"{}\" of relation \"{}\" is already an identity column", col.name, t.name));
            if (col.default_) return sql_error("55000", std::format("column \"{}\" of relation \"{}\" already has a default value", col.name, t.name));
            col.identity = ar.identity();
        }
        else {
            if (!col.identity) return sql_error("55000", std::format("column \"{}\" of relation \"{}\" is not an identity column", col.name, t.name));
            if (ar.alter_op() == "identity_drop") {
                col.identity = 0;
                col.default_ = nullptr;
            }
            else if (ar.identity()) {
                col.identity = ar.identity();
            }
        }
    }
    else {
        const int i = t.find(ar.column());
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" does not exist", ar.column()));
        }
        if (t.find(ar.target()) >= 0) {
            return sql_error("42701", std::format("column \"{}\" of relation \"{}\" already exists", ar.target(), t.name));
        }
        t.cols[size_t(i)].name = ar.target();
        if (t.part_spec) t.part_spec = renamed_part_spec(*t.part_spec, ar.column(), ar.target());   // P1b
        // M4 B2c3b: new trees (a tree is not changed: the table this one replaces keeps its own).
        for (auto& c: t.checks) {
            if (reads_column(*c.expr, ar.column())) c.expr = renamed_column(c.expr, ar.column(), ar.target());
        }
        for (auto& c: t.cols) {   // G4: the generated columns' expressions
            if (c.generated && reads_column(*c.generated, ar.column())) c.generated = renamed_column(c.generated, ar.column(), ar.target());
        }
    }
    t.sql += ";\n" + (ar.alter_text().empty() ? s.text : ar.alter_text());
    return {};
}

namespace ddl_impl {


// EnumValuesCreate's check of a label.
Expected<void> enum_label_ok(const std::string& l)
{
    if (l.size() > 63) {
        return sql_error_detail("42602", std::format("invalid enum label \"{}\"", l), "Labels must be 63 bytes or less.");
    }
    return {};
}

// A domain's check's name: its own, or PostgreSQL's <domain>_check[n] past the taken ones.
std::string domain_check_name(const UserType& u, const std::string& given)
{
    if (!given.empty()) return given;
    auto taken = [&](const std::string& n) {
        return std::ranges::any_of(u.checks, [&](const UserType::Check& c) { return c.name == n; });
    };
    std::string n = u.name + "_check";
    for (int i = 1; taken(n); i++) n = std::format("{}_check{}", u.name, i);
    return n;
}

}   // namespace ddl_impl

namespace ddl_impl {


// PostgreSQL's makeObjectName: name1_name2_label within NAMEDATALEN - 1
// bytes, the longer of the names cut first, at a character's start (Q-R37:
// generated names past 63 bytes could not be typed: identifiers are cut).
std::string object_name(std::string_view name1, std::string_view name2, std::string_view label)
{
    size_t overhead = (name2.empty() ? 0 : 1) + (label.empty() ? 0 : label.size() + 1);
    const size_t avail = overhead < 63 ? 63 - overhead : 0;
    size_t n1 = name1.size(), n2 = name2.size();
    while (n1 + n2 > avail) {
        if (n1 > n2) n1--;
        else n2--;
    }
    auto clip = [](std::string_view s, size_t n) {
        while (n > 0 && n < s.size() && (uint8_t(s[n]) & 0xC0) == 0x80) n--;
        return s.substr(0, n);
    };
    std::string r(clip(name1, n1));
    if (!name2.empty()) r += "_" + std::string(clip(name2, n2));
    if (!label.empty()) r += "_" + std::string(label);
    return r;
}

}   // namespace ddl_impl

// ---- the store's uses: index keys of a row, a foreign key's target and text, a partition's legacy keys

Expected<bool> index_keys(StoreAccess& st, const Table& t, const Index& ix, const Row& row, Row& vals, TextPool& pool)
{
    LOGOS_TRY(const BoundIndex* bp, bound_index(st, t, ix));
    const BoundIndex& b = *bp;
    static const std::vector<Value> no_params;
    Ctx ctx{&st, pool, no_params, {}, {}, {}};
    ctx.session = st.calls_session;   // its user functions' calls (none: 0A000 at one)
    // S6a: an expression's error placed in its source, the index in CONTEXT.
    auto placed = [&](Error e, const ExprH& x, bool pred) -> Unexpected {
        if (!x) return Unexpected(std::move(e));
        return Unexpected(placed_in_source(std::move(e), st, x, row, ctx,
                                           std::format("{} of index \"{}\"", pred ? "predicate" : "expression", ix.name),
                                           [&](Binder& bb, ExprRef y) { return bb.bind_index_part(y, t, pred, false); }));
    };
    if (b.pred) {
        auto v = eval(*b.pred, row, ctx);
        if (!v) [[unlikely]] return placed(std::move(v.error()), ix.where, true);
        if (v->null || !v->b) return false;
    }
    vals.resize(ix.cols.size());
    for (size_t i = 0; i < ix.cols.size(); i++) {
        if (b.keys[i]) {
            auto v = eval(*b.keys[i], row, ctx);
            if (!v) [[unlikely]] return placed(std::move(v.error()), i < ix.exprs.size() ? ix.exprs[i] : ExprH(), false);
            vals[i] = std::move(*v);
        }
        else {
            vals[i] = row[size_t(ix.cols[i])];
        }
    }
    return true;
}

std::string fk_definition(const StoreAccess& st, const Table& child, const ForeignKey& fk, bool shown)
{
    auto parent = fk.parent == child.oid ? nullptr : st.catalog().table_of_rid(fk.parent);
    const Table& p = parent ? *parent : child;
    std::string pname = sql_ident(p.name);
    const bool qualify = shown ? st.catalog().resolve("", p.name) != rel_key(p.schema, p.name) : p.schema != child.schema;   // (generate_relation_name)
    if (qualify) pname = sql_ident(st.catalog().schema_name(p.schema)) + "." + pname;
    std::string r = std::format("FOREIGN KEY ({}) REFERENCES {}({})", column_names(child, fk_columns(child, fk)), pname,
                                column_names(p, fk_columns(p, fk, true)));
    if (fk.match == 'f') r += " MATCH FULL";
    if (fk.on_update != 'a') r += std::format(" ON UPDATE {}", fk_action_text(fk.on_update));
    if (fk.on_delete != 'a') {
        r += std::format(" ON DELETE {}", fk_action_text(fk.on_delete));
        if (!fk.delete_set_cols.empty()) {
            std::vector<int> cols;
            for (int16_t a: fk.delete_set_cols) cols.push_back(column_at(child, a));
            r += " (" + column_names(child, cols) + ")";
        }
    }
    if (fk.deferrable) r += " DEFERRABLE";
    if (fk.deferred) r += " INITIALLY DEFERRED";
    // ruleutils.c's: validity is irrelevant when NOT ENFORCED.
    if (!fk.enforced) r += " NOT ENFORCED";
    else if (!fk.validated) r += " NOT VALID";
    return r;
}

Expected<FkTarget> fk_target(const StoreAccess& st, const Table& child, const ForeignKey& fk)
{
    FkTarget r;
    r.parent = st.catalog().table_of_rid(fk.parent);
    if (!r.parent) return sql_error("XX000", std::format("foreign key \"{}\": its referenced table is gone", fk.name));
    r.child_cols = fk_columns(child, fk);
    r.parent_cols = fk_columns(*r.parent, fk, true);
    for (const auto& u: r.parent->uniques) {
        if (u.cols.size() != r.parent_cols.size()) continue;
        std::vector<size_t> order;
        for (int c: u.cols) {
            auto it = std::ranges::find(r.parent_cols, c);
            if (it == r.parent_cols.end()) break;
            order.push_back(size_t(it - r.parent_cols.begin()));
        }
        if (order.size() == u.cols.size()) {
            r.key = &u;
            r.order = std::move(order);
            return r;
        }
    }
    return sql_error("XX000", std::format("foreign key \"{}\": no unique key of \"{}\" for it", fk.name, r.parent->name));
}

// P1c2b: engine.hpp's (the loader's).
Expected<void> partition_legacy_keys(const Table& parent, Table& t)
{
    return legacy_keys_of(parent, t);
}

Expected<std::pair<std::string, SqlType>> index_key_expr(StoreAccess& st, const Table& t, const Index& ix)
{
    LOGOS_TRY(const BoundIndex* b, bound_index(st, t, ix));
    if (b->keys.empty() || !b->keys[0]) return make_error(ErrorCode::INVALID_ARGUMENT, "index {}: no expression", ix.name);
    return std::pair<std::string, SqlType>{b->keys[0]->key, b->keys[0]->type};
}

// A CHECK reads only its table's columns: their qualifiers (the table's
// name when it was written) dropped once it is bound, so a rename of the
// table leaves it readable (Q-R7).
void unqualify_checks(Table& t)
{
    for (auto& c: t.checks) c.expr = unqualified(c.expr);
}

std::string include_sql(const std::vector<std::string>& names)
{
    if (names.empty()) return {};
    std::string r = " INCLUDE (";
    for (size_t i = 0; i < names.size(); i++) r += (i ? ", " : "") + sql_ident(names[i]);
    return r + ")";
}

std::string include_sql(const Table& t, const std::vector<int>& cols)
{
    std::vector<std::string> names;
    for (int c: cols) names.push_back(t.cols[size_t(c)].name);
    return include_sql(names);
}

Expected<std::shared_ptr<Table>> table_of(const Stmt& s, const TypeScope* scope)
{
    const CreateTableRef ts(s);   // B5g2
    const auto ts_columns = ts.columns();
    const auto ts_part_spec = ts.part_spec();
    const auto ts_reloptions = ts.reloptions();
    const auto ts_unique_keys = ts.unique_keys();
    const auto ts_key_names = ts.key_names();
    const auto ts_key_includes = ts.key_includes();
    const auto ts_checks = ts.checks();
    if (ts_columns.size() > MaxColumns) {
        return sql_error("54011", std::format("tables can have at most {} columns", MaxColumns));
    }
    auto t = std::make_shared<Table>();
    t->name = ts.name();
    t->sql = s.text;
    t->unlogged = ts.unlogged();   // H-R8
    t->part_spec = ts_part_spec;   // P1b
    for (const auto& [n, v]: ts_reloptions) {   // H-R7 (WITH (oids = false) not kept)
        // toast.*: its TOAST table's (none here), not the table's.
        if (n != "oids" && !n.starts_with("toast.")) t->reloptions.emplace_back(n, v.empty() ? std::string("true") : v);
    }
    for (const auto& c: ts_columns) {
        if (t->find(c.name) >= 0) {
            return sql_error("42701", std::format("column \"{}\" specified more than once", c.name));
        }
        // serial: its integer, NOT NULL; its default nextval of the sequence
        // the CREATE makes (a load: the sequence's link, SQ2).
        const auto serial = serial_type(c.type.name);
        if (serial && c.default_) {
            return sql_error("42601", std::format("multiple default values specified for column \"{}\" of table \"{}\"", c.name, ts.name()));
        }
        LOGOS_TRY(auto type, serial ? Expected<SqlType>(SqlType{*serial}) : type_named(c.type, scope));
        LOGOS_TRY_VOID(storable(c.name, type));
        Column col;
        col.name = c.name;
        col.type = type;
        col.not_null = c.not_null || c.primary || serial;
        if (c.not_null && !c.nn_name.empty()) col.nn_name = c.nn_name;   // E3: CONSTRAINT name NOT NULL
        col.default_ = default_of(c.default_);
        column_domain(col, c.type, scope);
        LOGOS_TRY_VOID(identity_column(col, c, ts.name(), bool(serial)));
        if (col.generated) col.gen_seq = uint32_t(t->cols.size() + 1);
        t->cols.push_back(std::move(col));
    }
    if (ts.multiple_pk()) {
        const auto m = std::format("multiple primary keys for table \"{}\" are not allowed", ts.name());
        return ts.multiple_pk_pos() ? sql_error_at("42P16", m, ts.multiple_pk_pos()) : sql_error("42P16", m);
    }
    for (size_t k = 0; k < ts_unique_keys.size(); k++) {
        // Named past the table's own keys' names (from its SQL alone: the
        // same at each load).
        LOGOS_TRY(auto u, table_key(*t, ts.name(), ts_unique_keys[k], ts.has_pk() && k == 0,
                                    k < ts_key_names.size() ? ts_key_names[k] : std::string(), [](const std::string&) { return false; },
                                    key_include(ts_key_includes, k)));
        t->uniques.push_back(std::move(u));
    }
    // CHECK constraints: an unnamed one is <table>_<column>_check when it
    // reads one column, else <table>_check, numbered when taken (PostgreSQL's
    // ChooseConstraintName).
    for (const auto& c: ts_checks) {
        std::string name = c.name;
        if (!name.empty() && constraint_named(*t, name)) {
            return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", name, ts.name()));
        }
        if (name.empty()) name = check_name(*t, ts.name(), *c.expr);
        t->checks.push_back(Table::Check{name, c.expr});
    }
    number_columns(*t);
    name_not_nulls(*t);
    LOGOS_TRY_VOID(l3::check_table(*t));
    return t;
}

// P1e: a partition's table: its parent's columns (the root's), NOT NULLs,
// defaults and CHECKs (inherited), its SQL's own column options and CHECKs
// over them (a CHECK of an inherited one's name merged into it).
Expected<std::shared_ptr<Table>> partition_table_of(const Table& parent, const std::shared_ptr<const Stmt>& sp, const TypeScope*, const Table* old)
{
    const Stmt& s = *sp;
    const CreateTableRef ts(s);   // B5g2
    const auto ts_part_spec = ts.part_spec();
    const auto ts_part_bound = ts.part_bound();
    const auto ts_reloptions = ts.reloptions();
    const auto ts_columns = ts.columns();
    const auto ts_unique_keys = ts.unique_keys();
    const auto ts_dup_keys = ts.dup_keys();
    const auto ts_key_names = ts.key_names();
    const auto ts_key_includes = ts.key_includes();
    const auto ts_dup_key_includes = ts.dup_key_includes();
    const auto ts_checks = ts.checks();
    auto t = std::make_shared<Table>();
    t->name = ts.name();
    t->sql = s.text;
    t->unlogged = ts.unlogged();
    t->part_spec = ts_part_spec;
    t->part_bound = ts_part_bound;
    t->part_parent = parent.oid;
    t->part_stmt = sp;
    for (const auto& [n, v]: ts_reloptions) {
        if (n != "oids" && !n.starts_with("toast.")) t->reloptions.emplace_back(n, v.empty() ? std::string("true") : v);
    }
    t->cols = parent.cols;
    t->natts = parent.natts;
    for (auto& c: t->cols) {
        if (c.not_null && c.nn_name.empty()) c.nn_name = std::format("{}_{}_not_null", parent.name, c.name);
        c.own_nn = c.own_default = false;   // (S4d: its parent's own options, inherited, not its)
    }
    for (const auto& cd: ts_columns) {
        // (One not the parent's: a column the parent's ALTER renamed, its
        // partitions' SQL rewritten next: each_partition_own. S4d: the column of
        // its attnum in the table before, its own options then the table's.)
        int c = t->find(cd.name);
        if (c < 0 && old) {
            const int oc = old->find(cd.name);
            if (oc >= 0) c = column_at(*t, attnum_of(*old, size_t(oc)));
        }
        if (c < 0) continue;
        auto& col = t->cols[size_t(c)];
        if (cd.not_null) {
            col.not_null = true;
            col.nn_name = cd.nn_name.empty() ? std::format("{}_{}_not_null", ts.name(), cd.name) : cd.nn_name;
            col.own_nn = true;
        }
        if (cd.default_) {
            // A NULL literal: none (ALTER COLUMN DROP DEFAULT of a partition's own).
            col.default_ = default_of(cd.default_);
            col.domain_default = false;
            col.own_default = true;
        }
    }
    // P1c2b: its keys, its SQL's (each named; those attached to its parent's
    // linked by the catalog object). A column its parent's ALTER renamed (its
    // SQL rewritten next): the key of the name `old` has, by attnum.
    if (ts.multiple_pk()) return sql_error("42P16", std::format("multiple primary keys for table \"{}\" are not allowed", ts.name()));
    for (size_t k = 0; k < ts_unique_keys.size() + ts_dup_keys.size(); k++) {
        const bool dup = k >= ts_unique_keys.size();   // (a key of another's columns: its own)
        const auto& kcols = dup ? ts_dup_keys[k - ts_unique_keys.size()].second : ts_unique_keys[k];
        UniqueKey u;
        u.name = dup ? ts_dup_keys[k - ts_unique_keys.size()].first : k < ts_key_names.size() ? ts_key_names[k] : std::string();
        u.primary = ts.has_pk() && k == 0;
        bool by_old = false;
        for (const auto& n: kcols) {
            const int c = t->find(n);
            if (c >= 0) {
                u.cols.push_back(c);
                continue;
            }
            const UniqueKey* ok = nullptr;
            if (old) {
                for (const auto& x: old->uniques) {
                    if (!x.index && x.name == u.name) ok = &x;
                }
            }
            if (!ok) return sql_error("42703", std::format("column \"{}\" named in key does not exist", n));
            u.cols.clear();
            for (int oc: ok->cols) {
                const int c2 = column_at(*t, attnum_of(*old, size_t(oc)));
                if (c2 < 0) return sql_error("42703", std::format("column \"{}\" named in key does not exist", n));
                u.cols.push_back(c2);
            }
            by_old = true;
            break;
        }
        (void)by_old;
        {
            // PB4: its INCLUDE columns; a renamed one by the old key's attnums.
            const size_t dk = k - ts_unique_keys.size();
            const auto* inc = !dup ? key_include(ts_key_includes, k) : dk < ts_dup_key_includes.size() && !ts_dup_key_includes[dk].empty() ? &ts_dup_key_includes[dk] : nullptr;
            if (inc) {
                for (size_t j = 0; j < inc->size(); j++) {
                    const int c = t->find((*inc)[j]);
                    if (c >= 0) {
                        u.include.push_back(c);
                        continue;
                    }
                    const UniqueKey* ok = nullptr;
                    if (old) {
                        for (const auto& x: old->uniques) {
                            if (!x.index && x.name == u.name && j < x.include.size()) ok = &x;
                        }
                    }
                    const int c2 = ok ? column_at(*t, attnum_of(*old, size_t(ok->include[j]))) : -1;
                    if (c2 < 0) return sql_error("42703", std::format("column \"{}\" named in key does not exist", (*inc)[j]));
                    u.include.push_back(c2);
                }
            }
        }
        if (u.name.empty()) {
            ColNames joined;
            for (int c: u.cols) joined.add(t->cols[size_t(c)].name);
            for (int c: u.include) joined.add(t->cols[size_t(c)].name);
            u.name = object_name(ts.name(), u.primary ? std::string_view{} : std::string_view(joined), u.primary ? "pkey" : "key");
        }
        if (u.primary) {
            for (int c: u.cols) {
                auto& col = t->cols[size_t(c)];
                if (col.not_null) continue;
                col.not_null = true;
                col.nn_name = std::format("{}_{}_not_null", ts.name(), col.name);
            }
        }
        t->uniques.push_back(std::move(u));
    }
    for (const auto& c: parent.checks) {
        Table::Check k = c;
        k.local = false;
        k.inherited = 1;
        t->checks.push_back(std::move(k));
    }
    for (const auto& c: ts_checks) {
        if (auto it = std::ranges::find(t->checks, c.name, &Table::Check::name); it != t->checks.end()) {
            it->local = true;   // merged (MergeWithExistingConstraint)
            continue;
        }
        t->checks.push_back(Table::Check{c.name, c.expr, !c.not_valid});
    }
    // A refresh (`old`) runs while a rename of the parent's column is under way, its
    // own CHECKs naming the old name until each_partition_own renames them: checked
    // when made and loaded.
    if (!old) {
        LOGOS_TRY_VOID(l3::check_table(*t));
    }
    return t;
}

void apply_col_order(Table& t)
{
    if (t.col_order.empty()) return;
    std::vector<int> pos;   // the new column i is the old pos[i]
    std::vector<uint8_t> taken(t.cols.size());
    for (int16_t a: t.col_order) {
        const int c = column_at(t, a);
        if (c < 0 || taken[size_t(c)]) continue;
        taken[size_t(c)] = 1;
        pos.push_back(c);
    }
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (!taken[i]) pos.push_back(int(i));
    }
    bool same = true;
    for (size_t i = 0; i < pos.size(); i++) same &= pos[i] == int(i);
    if (same) {
        t.col_order.clear();
        return;
    }
    std::vector<int> at(t.cols.size());   // an old position's new one
    std::vector<Column> cols;
    cols.reserve(t.cols.size());
    for (size_t i = 0; i < pos.size(); i++) {
        at[size_t(pos[i])] = int(i);
        cols.push_back(std::move(t.cols[size_t(pos[i])]));
    }
    t.cols = std::move(cols);
    for (auto& u: t.uniques) {
        for (auto& c: u.cols) {
            if (c >= 0) c = at[size_t(c)];
        }
    }
    t.col_order.clear();
    for (size_t i = 0; i < t.cols.size(); i++) t.col_order.push_back(attnum_of(t, i));
}

void keep_col_order(Table& t, const Table& old)
{
    t.col_order.clear();
    for (size_t i = 0; i < old.cols.size(); i++) {
        int c = t.find(old.cols[i].name);
        if (c < 0) c = column_at(t, attnum_of(old, i));
        if (c >= 0) t.col_order.push_back(attnum_of(t, size_t(c)));
    }
    apply_col_order(t);
}

// statement_timeout's text: a number with an optional unit (ms by default),
// PostgreSQL's (us, ms, s, min, h, d); 0 or not a duration: none.
std::chrono::milliseconds timeout_of(std::string_view t)
{
    double n = 0;
    auto [q, ec] = std::from_chars(t.data(), t.data() + t.size(), n);
    if (ec != std::errc{} || !(n > 0)) return std::chrono::milliseconds(0);
    std::string_view unit(q, size_t(t.data() + t.size() - q));
    while (!unit.empty() && unit[0] == ' ') unit.remove_prefix(1);
    double ms = n;
    if (unit == "us") ms = n / 1000;
    else if (unit == "ms" || unit.empty()) ms = n;
    else if (unit == "s") ms = n * 1000;
    else if (unit == "min") ms = n * 60000;
    else if (unit == "h") ms = n * 3600000;
    else if (unit == "d") ms = n * 86400000;
    else return std::chrono::milliseconds(0);
    return std::chrono::milliseconds(int64_t(std::min(std::ceil(ms), 2147483647.0)));
}

Expected<void> apply_alter(Table& t, const Stmt& s, const TypeScope* scope)
{
    const AlterRef ar(s);   // B5g3
    LOGOS_TRY_VOID(apply_alter_body(t, s, scope));
    name_not_nulls(t, ar.name());
    LOGOS_TRY_VOID(l3::check_table(t));
    return {};
}

Expected<std::shared_ptr<UserType>> user_type_of(const Stmt& s, const TypeScope* scope)
{
    const TypeDefRef d(s);   // B5d
    const std::vector<std::string> d_values = d.values().strings();
    const auto d_columns = d.columns();
    const auto d_checks = d.checks();
    auto u = std::make_shared<UserType>();
    u->name = d.name();
    u->sql = s.text;
    if (d.object_kind() == "domain") {
        // G3b: a domain over a type (a domain's: its base, its checks too).
        u->kind = 'd';
        const auto& c = d_columns.at(0);
        auto base = type_named(c.type, scope);
        if (!base) return Unexpected(repositioned(std::move(base.error()), d.type_pos()));
        if (base->id == TypeId::record || (base->id == TypeId::array && base->elem == TypeId::record) || is_reg(base->id)) {
            return sql_error("42804", std::format("\"{}\" is not a valid base type for a domain", type_name(*base)));
        }
        u->base = *base;
        u->base_name = c.type;
        auto parent = domain_named(c.type, scope);
        if (parent) u->parent = parent->oid;
        u->not_null = c.not_null;
        u->default_ = c.default_;
        if (!u->default_ && parent) u->default_ = parent->default_;   // DefineDomain's: the base domain's
        for (const auto& d: d_checks) {
            const auto name = domain_check_name(*u, d.name);
            if (std::ranges::any_of(u->checks, [&](const UserType::Check& x) { return x.name == name; })) {
                return sql_error("42710", std::format("constraint \"{}\" for domain \"{}\" already exists", name, u->name));
            }
            u->checks.push_back(UserType::Check{name, d.expr, true});
        }
        return u;
    }
    if (d.object_kind() == "range") {
        // G14: DefineRange's attributes.
        u->kind = 'r';
        bool has_subtype = false;
        std::string range_coll;
        for (const auto& c: d_columns) {
            const std::string& o = c.name;
            if (o == "subtype") {
                if (has_subtype) return sql_error("42601", "conflicting or redundant options");
                auto t = type_named(unplaced(c.type), scope);
                if (!t) return Unexpected(std::move(t.error()));
                if (t->id == TypeId::json || t->id == TypeId::jsonpath) {   // H-R9: DefineRange's opclass lookup
                    return sql_error_detail_hint("42704", std::format("data type {} has no default operator class for access method \"btree\"",
                                                                      type_name(*t)), "",
                                                 "You must specify an operator class for the range type or define a default operator class for the subtype.");
                }
                if (t->id == TypeId::range || t->id == TypeId::multirange || t->id == TypeId::unknown) {
                    return sql_error("42809", std::format("range subtype cannot be {}", type_name(*t)));
                }
                u->base = *t;
                u->base_name = c.type;
                has_subtype = true;
            }
            else if (o == "multirange_type_name") {
                const std::string& n = c.type.name;
                if (const auto dot = n.rfind('.'); dot != std::string::npos) {
                    u->mr_schema_name = n.substr(0, dot);
                    u->mr_name = n.substr(dot + 1);
                }
                else u->mr_name = n;
            }
            else if (o == "canonical") {
                return sql_error("0A000", "a range type's canonical function is not supported (PostgreSQL's must be written in C)");
            }
            else if (o == "collation") {
                // G15: the subtype's comparisons under it (checked against the subtype below).
                if (!range_coll.empty()) return sql_error("42601", "conflicting or redundant options");
                range_coll = c.type.name.empty() ? std::string("default") : c.type.name;
            }
            else if (o == "subtype_opclass" || o == "subtype_diff") {
                // Taken: the subtype's own order is the range's, its distance not used (no GiST).
            }
            else {
                return sql_error("42601", std::format("type attribute \"{}\" not recognized", o));
            }
        }
        if (!has_subtype) return sql_error("42601", "type attribute \"subtype\" is required");
        if (!range_coll.empty()) {
            if (!collatable(u->base)) return sql_error("42809", "range collation specified but subtype does not support collation");
            LOGOS_TRY(u->base.coll, collation_named(range_coll, scope));
        }
        return u;
    }
    if (d.object_kind() == "composite") {
        // G3c: its attributes' types (a domain's: its base, the domain kept).
        u->kind = 'c';
        for (const auto& c: d_columns) {
            if (std::ranges::any_of(u->attrs, [&](const RecordField& f) { return f.name == c.name; })) {
                return sql_error("42701", std::format("column \"{}\" specified more than once", c.name));
            }
            auto t = type_named(unplaced(c.type), scope);
            if (!t) return Unexpected(std::move(t.error()));
            LOGOS_TRY_VOID(storable(c.name, *t));
            auto d = domain_named(c.type, scope);
            u->attrs.push_back(RecordField{c.name, *t});
            u->attr_domains.push_back(d ? d->oid : 0);
        }
        return u;
    }
    u->kind = 'e';
    int64_t key = 0;
    for (const auto& l: d_values) {
        LOGOS_TRY_VOID(enum_label_ok(l));
        for (const auto& [k, x]: u->labels) {
            if (x == l) return sql_error("42710", std::format("enum label \"{}\" used more than once", l));
        }
        u->labels.emplace_back(key, l);
        key += EnumKeyStep;
    }
    LOGOS_TRY_VOID(l3::check_domain(*u));
    return u;
}

Expected<void> apply_alter_type(UserType& u, const Stmt& s, const TypeScope* scope, std::vector<std::string>* skipped)
{
    const TypeDefRef d(s);   // B5d
    const std::vector<std::string> d_values = d.values().strings();
    const auto d_columns = d.columns();
    const auto d_checks = d.checks();
    if (u.kind == 'c') {
        // H-R3: AlterTableCmds of a composite (ATExecAddColumn, ATExecDropColumn,
        // ATExecAlterColumnType, renameatt): PostgreSQL's words.
        auto apply = [&](TypeDefRef c) -> Expected<void> {
            auto at = std::ranges::find_if(u.attrs, [&](const RecordField& f) { return f.name == c.column(); });
            const size_t i = size_t(at - u.attrs.begin());
            auto missing = [&] { return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", c.column(), u.name)); };
            if (c.alter_op() == "add_attribute" || c.alter_op() == "type_attribute") {
                const bool add = c.alter_op() == "add_attribute";
                if (add && at != u.attrs.end()) {
                    return sql_error("42701", std::format("column \"{}\" of relation \"{}\" already exists", c.column(), u.name));
                }
                if (!add && at == u.attrs.end()) return missing();
                const auto def = c.columns().at(0);
                auto t = type_named(unplaced(def.type), scope);
                if (!t) return Unexpected(std::move(t.error()));
                LOGOS_TRY_VOID(storable(def.name, *t));
                if (t->id == TypeId::record && t->mod == u.mod && u.mod >= 0) {
                    return sql_error("42P16", std::format("composite type {} cannot be made a member of itself", u.name));
                }
                auto d = domain_named(def.type, scope);
                if (add) {
                    u.attrs.push_back(RecordField{def.name, *t});
                    u.attr_domains.push_back(d ? d->oid : 0);
                }
                else {
                    at->type = *t;
                    u.attr_domains.resize(u.attrs.size());
                    u.attr_domains[i] = d ? d->oid : 0;
                }
                return {};
            }
            if (c.alter_op() == "drop_attribute") {
                if (at == u.attrs.end()) {
                    if (!c.if_exists()) return missing();
                    if (skipped) skipped->push_back(c.column());
                    return {};
                }
                u.attrs.erase(at);
                if (i < u.attr_domains.size()) u.attr_domains.erase(u.attr_domains.begin() + ptrdiff_t(i));
                return {};
            }
            if (c.alter_op() == "rename_attribute") {
                if (at == u.attrs.end()) return sql_error("42703", std::format("column \"{}\" does not exist", c.column()));
                if (std::ranges::any_of(u.attrs, [&](const RecordField& f) { return f.name == c.target(); })) {
                    return sql_error("42701", std::format("column \"{}\" of relation \"{}\" already exists", c.target(), u.name));
                }
                at->name = c.target();
                return {};
            }
            return sql_error("42809", std::format("\"{}\" is a composite type", u.name));
        };
        LOGOS_TRY_VOID(apply(s));
        for (const auto& m: s.more) {
            LOGOS_TRY_VOID(apply(*m));
        }
        u.sql += ";\n" + s.text;
        return {};
    }
    if (d.alter_op().ends_with("_attribute")) return sql_error("42809", std::format("\"{}\" is not a composite type", u.name));
    if (u.kind == 'd') {
        // G3b: ALTER DOMAIN (the rows checked by the statement's run).
        auto at = [&](const std::string& n) {
            return std::ranges::find_if(u.checks, [&](const UserType::Check& c) { return c.name == n; });
        };
        if (d.alter_op() == "set_default") u.default_ = d_columns.at(0).default_;
        else if (d.alter_op() == "drop_default") u.default_ = nullptr;
        else if (d.alter_op() == "set_not_null") u.not_null = true;
        else if (d.alter_op() == "drop_not_null") u.not_null = false;
        else if (d.alter_op() == "add") {
            const auto name = domain_check_name(u, d_checks.at(0).name);
            if (at(name) != u.checks.end()) {
                return sql_error("42710", std::format("constraint \"{}\" for domain \"{}\" already exists", name, u.name));
            }
            u.checks.push_back(UserType::Check{name, d_checks[0].expr, !d.not_valid()});
        }
        else if (d.alter_op() == "drop_constraint" || d.alter_op() == "validate" || d.alter_op() == "rename_constraint") {
            auto c = at(d.target());
            if (c == u.checks.end()) {
                if (d.alter_op() == "drop_constraint" && d.if_exists()) return {};   // the run's notice
                if (d.alter_op() == "rename_constraint") {   // RenameConstraint's words (H-R3)
                    return sql_error("42704", std::format("constraint \"{}\" for domain {} does not exist", d.target(), u.name));
                }
                return sql_error("42704", std::format("constraint \"{}\" of domain \"{}\" does not exist", d.target(), u.name));
            }
            if (d.alter_op() == "drop_constraint") u.checks.erase(c);
            else if (d.alter_op() == "validate") c->validated = true;
            else {
                if (at(d_values.at(0)) != u.checks.end()) {
                    return sql_error("42710", std::format("constraint \"{}\" for domain {} already exists", d_values[0], u.name));
                }
                c->name = d_values[0];
            }
        }
        u.sql += ";\n" + s.text;
        return {};
    }
    auto at = [&](const std::string& l) {
        return std::ranges::find_if(u.labels, [&](const auto& x) { return x.second == l; });
    };
    const std::string& v = d_values.at(0);
    if (d.alter_op() == "add_value") {
        LOGOS_TRY_VOID(enum_label_ok(v));
        if (at(v) != u.labels.end()) {
            if (d.if_not_exists()) return {};   // the run's notice
            return sql_error("42710", std::format("enum label \"{}\" already exists", v));
        }
        auto pos = u.labels.end();
        if (!d.column().empty()) {
            auto n = at(d.target());
            if (n == u.labels.end()) return sql_error("22023", std::format("\"{}\" is not an existing enum label", d.target()));
            pos = d.column() == "before" ? n : n + 1;
        }
        std::optional<int64_t> lo, hi;
        if (pos != u.labels.begin()) lo = (pos - 1)->first;
        if (pos != u.labels.end()) hi = pos->first;
        auto key = enum_key_between(lo, hi);
        if (!key) {
            return sql_error_detail("0A000", std::format("no room for enum label \"{}\" there", v),
                                    "Too many labels were added at this place of the type's order.");
        }
        u.labels.insert(pos, std::pair<int64_t, std::string>{*key, v});
    }
    else if (d.alter_op() == "rename_value") {
        auto from = at(v);
        if (from == u.labels.end()) return sql_error("22023", std::format("\"{}\" is not an existing enum label", v));
        if (at(d.target()) != u.labels.end()) return sql_error("42710", std::format("enum label \"{}\" already exists", d.target()));
        LOGOS_TRY_VOID(enum_label_ok(d.target()));
        from->second = d.target();
    }
    else {
        return sql_error("0A000", std::format("ALTER TYPE ... {} is not supported", d.alter_op()));
    }
    u.sql += ";\n" + s.text;
    return {};
}

namespace ddl_impl {


std::string column_names(const Table& t, const std::vector<int>& cols)
{
    std::string r;
    for (int c: cols) r += (r.empty() ? "" : ", ") + (c >= 0 ? sql_ident(t.cols[size_t(c)].name) : std::string("?"));
    return r;
}

const char* fk_action_text(char a)
{
    switch (a) {
        case 'r': return "RESTRICT";
        case 'c': return "CASCADE";
        case 'n': return "SET NULL";
        case 'd': return "SET DEFAULT";
        default: return "NO ACTION";
    }
}

}   // namespace ddl_impl

namespace ddl_impl {


// P1c2b: a partition of a store made before P1c2b: its parent's keys, attached
// to them, named as P1e named them; its SQL naming them.
Expected<void> legacy_keys_of(const Table& parent, Table& t)
{
    for (const auto& u: parent.uniques) {
        if (u.index) continue;
        UniqueKey k;
        k.cols = u.cols;
        k.include = u.include;   // PB4
        k.primary = u.primary;
        ColNames joined;
        for (int c: u.cols) joined.add(t.cols[size_t(c)].name);
        k.name = object_name(t.part_stmt ? std::string(CreateTableRef(*t.part_stmt).name()) : t.name, u.primary ? std::string_view{} : std::string_view(joined), u.primary ? "pkey" : "key");
        k.parent = u.name;
        k.made_inh = true;
        t.uniques.push_back(std::move(k));
    }
    if (!t.part_stmt) return {};
    const CreateTableRef ps(*t.part_stmt);   // B5g2
    LOGOS_TRY(t.sql, partition_sql_own(t.sql, partition_own_sql(ps.columns(), ps.checks(), partition_keys_sql(t))));
    return {};
}

}   // namespace ddl_impl

// PostgreSQL's DefineRange and DefineCompositeType look a type up with no parse
// state: an unknown one's error has no position.
ast::TypeName unplaced(ast::TypeName t)
{
    t.pos = 0;
    return t;
}

namespace ddl_impl {


// P1c1: a partition's own columns' options and CHECKs as its SQL writes them
// ("(...) " before FOR VALUES; empty: none).
std::string partition_own_sql(const std::vector<ast::ColumnDef>& cols, const std::vector<ast::CheckDef>& checks,
                              const std::vector<PartKeySql>& keys)
{
    std::string r;
    for (const auto& c: cols) {
        if (!c.not_null && !c.default_) continue;
        r += (r.empty() ? "" : ", ") + sql_ident(c.name) + " WITH OPTIONS";
        if (c.not_null) r += (c.nn_name.empty() ? "" : " CONSTRAINT " + sql_ident(c.nn_name)) + " NOT NULL";
        if (c.default_) r += " DEFAULT " + expr_text(*c.default_);
    }
    // P1c2b: its keys, each named (the primary key first: the parser's order).
    for (int pass = 0; pass < 2; pass++) {
        for (const auto& k: keys) {
            if (k.primary != (pass == 0)) continue;
            r += std::format("{}CONSTRAINT {} {} (", r.empty() ? "" : ", ", sql_ident(k.name), k.primary ? "PRIMARY KEY" : "UNIQUE");
            for (size_t i = 0; i < k.cols.size(); i++) r += (i ? ", " : "") + sql_ident(k.cols[i]);
            r += ")" + include_sql(k.include);
        }
    }
    for (const auto& k: checks) {
        r += std::format("{}CONSTRAINT {} CHECK ({}){}", r.empty() ? "" : ", ", sql_ident(k.name), expr_text(*k.expr), k.not_valid ? " NOT VALID" : "");
    }
    return r.empty() ? r : "(" + r + ") ";
}

// S4d: a partition's own column options and CHECKs, from its table (its names now).
PartitionOwn partition_own_of(const Table& t)
{
    PartitionOwn r;
    for (const auto& c: t.cols) {
        if (!c.own_nn && !c.own_default) continue;
        ast::ColumnDef o;
        o.name = c.name;
        o.options_only = true;
        if (c.own_nn) {
            o.not_null = true;
            o.nn_name = c.nn_name;
        }
        if (c.own_default) {
            if (c.default_) o.default_ = c.default_;
            else {   // DEFAULT NULL: the parent's overridden
                ast::Expr d;
                d.kind = ast::EK::literal;
                d.lit = ast::Lit::null;
                d.text = "NULL";
                o.default_ = make_node(std::move(d));
            }
        }
        r.cols.push_back(std::move(o));
    }
    for (const auto& k: t.checks) {
        if (k.local) r.checks.push_back(ast::CheckDef{k.name, k.expr, !k.validated});
    }
    return r;
}

namespace {

// A bound's value as create_partition writes it: a literal quoted, MINVALUE, MAXVALUE, NULL.
std::string bound_value_sql(ExprRef e)
{
    if (e.kind() == ast::EK::column && e.qual().empty() && (e.text() == "minvalue" || e.text() == "maxvalue")) {
        return e.text() == "minvalue" ? "MINVALUE" : "MAXVALUE";
    }
    std::string text;
    if (e.kind() == ast::EK::literal) {
        if (e.lit() == ast::Lit::null) return "NULL";
        text = e.text();
    }
    else if (e.kind() == ast::EK::unary && e.op() == "-" && e.args().size() == 1 && e.args()[0].kind() == ast::EK::literal) {
        text = "-" + e.args()[0].text();
    }
    else {
        return expr_text(e);
    }
    std::string r = "'";
    for (char c: text) {
        if (c == '\'') r += '\'';
        r += c;
    }
    return r + "'";
}

}   // namespace

std::string partition_bound_sql(const ast::PartBoundDef& b)
{
    auto list = [](const std::vector<ExprH>& es) {
        std::string r;
        for (size_t i = 0; i < es.size(); i++) r += (i ? ", " : "") + bound_value_sql(*es[i]);
        return r;
    };
    switch (b.kind) {
        case 'l': return "FOR VALUES IN (" + list(b.values) + ")";
        case 'r': return "FOR VALUES FROM (" + list(b.lower) + ") TO (" + list(b.upper) + ")";
        case 'h': {
            int64_t m = 0, r = 0;
            for (const auto& [name, val]: b.hash) {
                if (name == "modulus") m = val.first;
                else if (name == "remainder") r = val.first;
            }
            return std::format("FOR VALUES WITH (MODULUS {}, REMAINDER {})", m, r);
        }
        default: return "DEFAULT";
    }
}

std::string partition_sql(const Table& t, std::string_view schema, const Table& parent, std::string_view parent_schema,
                          const std::string* own, const ast::PartSpecDef* spec, const std::string* bound)
{
    std::string r = std::format("CREATE {}TABLE {}.{} PARTITION OF {}.{} ", t.unlogged ? "UNLOGGED " : "", sql_ident(schema), sql_ident(t.name),
                                sql_ident(parent_schema), sql_ident(parent.name));
    if (own) r += *own;
    else {
        const auto o = partition_own_of(t);
        r += partition_own_sql(o.cols, o.checks, partition_keys_sql(t));
    }
    if (bound) r += *bound;
    else if (t.part_bound) r += partition_bound_sql(*t.part_bound);
    if (spec) r += part_spec_sql(*spec);
    else if (t.part_spec) r += part_spec_sql(*t.part_spec);
    return r;
}

// P1c1: a partition's SQL with its own options and CHECKs `own` (partition_own_sql's)
// in place of those it has: its text "CREATE [UNLOGGED ]TABLE s.c PARTITION OF
// s.p [(...) ]FOR VALUES ..." scanned past the names.
Expected<std::string> partition_sql_own(const std::string& sql, const std::string& own)
{
    size_t i = 0;
    auto word = [&](std::string_view w) {
        if (sql.compare(i, w.size(), w) != 0) return false;
        i += w.size();
        return true;
    };
    auto ident = [&]() {
        if (i < sql.size() && sql[i] == '"') {
            for (i++; i < sql.size(); i++) {
                if (sql[i] != '"') continue;
                if (i + 1 < sql.size() && sql[i + 1] == '"') i++;
                else {
                    i++;
                    return true;
                }
            }
            return false;
        }
        const size_t b = i;
        while (i < sql.size() && sql[i] != ' ' && sql[i] != '.' && sql[i] != '(') i++;
        return i > b;
    };
    auto qname = [&]() { return ident() && word(".") && ident(); };
    if (!word("CREATE ") || !(word("UNLOGGED TABLE ") || word("TABLE ")) || !qname() || !word(" PARTITION OF ") || !qname() || !word(" ")) {
        return sql_error("XX000", "a partition's SQL is not CREATE TABLE ... PARTITION OF");
    }
    const size_t from = i;
    if (i < sql.size() && sql[i] == '(') {
        int depth = 0;
        for (; i < sql.size(); i++) {
            const char c = sql[i];
            if (c == '\'' || c == '"') {
                for (i++; i < sql.size(); i++) {
                    if (sql[i] != c) continue;
                    if (i + 1 < sql.size() && sql[i + 1] == c) i++;
                    else break;
                }
            }
            else if (c == '(') depth++;
            else if (c == ')' && --depth == 0) {
                i++;
                break;
            }
        }
        if (!word(" ")) return sql_error("XX000", "a partition's SQL's options do not end");
    }
    return sql.substr(0, from) + own + sql.substr(i);
}

// P1c2b: a partition's keys as its SQL writes them.
std::vector<PartKeySql> partition_keys_sql(const Table& v)
{
    std::vector<PartKeySql> r;
    for (const auto& u: v.uniques) {
        if (u.index) continue;
        PartKeySql k{u.name, {}, u.primary};
        for (int c: u.cols) k.cols.push_back(v.cols[size_t(c)].name);
        for (int c: u.include) k.include.push_back(v.cols[size_t(c)].name);   // PB4
        r.push_back(std::move(k));
    }
    return r;
}

}   // namespace ddl_impl

// G15: a column type's COLLATE clause as SQL (empty: the type's own).
std::string collate_sql(SqlType t)
{
    if (!t.coll || t.coll == CollIndeterminate || !collatable(t)) return {};
    return " COLLATE " + collation_shown(t.coll);
}

}   // namespace memoria::sql
