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

// The session (docs/sql-architecture-design.md, M1): the declared table: columns, keys, checks, LIKE, partition specs.

#include "internal.hpp"

namespace memoria::sql {
   // namespace session_impl

// ---- the declared table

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
namespace session_impl {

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
Expected<const BoundIndex*> bound_index(Storage& st, const Table& t, const Index& ix)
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
}   // namespace session_impl
   // namespace session_impl

Expected<std::pair<std::string, SqlType>> index_key_expr(Storage& st, const Table& t, const Index& ix)
{
    LOGOS_TRY(const BoundIndex* b, bound_index(st, t, ix));
    if (b->keys.empty() || !b->keys[0]) return make_error(ErrorCode::INVALID_ARGUMENT, "index {}: no expression", ix.name);
    return std::pair<std::string, SqlType>{b->keys[0]->key, b->keys[0]->type};
}

Expected<bool> index_keys(Storage& st, const Table& t, const Index& ix, const Row& row, Row& vals, TextPool& pool)
{
    LOGOS_TRY(const BoundIndex* bp, bound_index(st, t, ix));
    const BoundIndex& b = *bp;
    static const std::vector<Value> no_params;
    Ctx ctx{&st, pool, no_params, {}, {}, {}};
    if (b.pred) {
        LOGOS_TRY(auto v, eval(*b.pred, row, ctx));
        if (v.null || !v.b) return false;
    }
    vals.resize(ix.cols.size());
    for (size_t i = 0; i < ix.cols.size(); i++) {
        if (b.keys[i]) {
            LOGOS_TRY(vals[i], eval(*b.keys[i], row, ctx));
        }
        else {
            vals[i] = row[size_t(ix.cols[i])];
        }
    }
    return true;
}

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

// A CHECK reads only its table's columns: their qualifiers (the table's
// name when it was written) dropped once it is bound, so a rename of the
// table leaves it readable (Q-R7).
void unqualify_checks(Table& t)
{
    auto strip = [](this auto& self, const ast::ExprP& e) -> ast::ExprP {
        if (!e) return e;
        auto c = std::make_shared<ast::Expr>(*e);
        if (c->kind == ast::EK::column) c->qual.clear();
        for (auto& a: c->args) a = self(a);
        c->else_ = self(c->else_);
        return c;
    };
    for (auto& c: t.checks) c.expr = strip(c.expr);
}

// PostgreSQL's MaxHeapAttributeNumber, INDEX_MAX_KEYS (54011; Q-R8: a row
// keeps its column count in 16 bits, and 65537 columns read back NULLs).
constexpr size_t MaxColumns = 1600;

// DEFAULT NULL (or a NULL cast): no default, PostgreSQL's (Q-R19: atthasdef
// was true, information_schema's column_default 'NULL').
ast::ExprP default_of(const ast::ExprP& e)
{
    const ast::Expr* x = e.get();
    while (x && x->kind == ast::EK::cast && !x->args.empty()) x = x->args[0].get();
    if (x && x->kind == ast::EK::literal && x->lit == ast::Lit::null) return nullptr;
    return e;
}

// H-R3: a type as SQL a load reads again (its user type's name qualified,
// a domain's by its RID).
std::string type_sql(const Storage& st, SqlType t, uint64_t domain)
{
    auto named = [&](const UserType& u) { return std::format("{}.{}", sql_ident(st.schema_name(u.schema)), sql_ident(u.name)); };
    if (domain) {
        if (auto d = st.user_type_by_rid(domain)) return named(*d) + (t.id == TypeId::array ? "[]" : "");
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
        for (const auto& u: st.user_types()) {
            if (st.pg_oid(u->oid) == oid) return named(*u) + (array ? "[]" : "");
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
Expected<StmtP> expand_like(Storage& st, const Stmt& s)
{
    std::vector<std::string> elems;
    // An identity column's clause (SQ3): its options written again.
    auto identity_text = [](char kind, const std::string& opts) {
        return std::format(" GENERATED {} AS IDENTITY{}", kind == 'a' ? "ALWAYS" : "BY DEFAULT", opts.empty() ? "" : " (" + opts + ")");
    };
    auto own = [&](const ast::ColumnDef& c) -> Expected<void> {
        LOGOS_TRY(auto type, type_named(c.type, &st));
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
        const auto key = st.resolve(l.schema, l.name);
        auto t = st.table(key);
        if (!t) {
            if (st.view(key)) return sql_error("0A000", std::format("LIKE of a view (\"{}\") is not supported", l.name));
            return sql_error_at("42P01", std::format("relation \"{}\" does not exist", Storage::shown(l.schema, l.name)), l.pos);
        }
        for (size_t i = 0; i < t->cols.size(); i++) {
            const auto& c = t->cols[i];
            // An identity column: its kind and its sequence's options with
            // INCLUDING IDENTITY (a new sequence), its default never (SQ3).
            std::string identity;
            if (c.identity && (l.including & ast::LikeIdentity)) {
                for (const auto& q: st.contents().sequences) {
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
                if (std::ranges::any_of(st.contents().indexes, [&](const Index* ix) { return ix->table == key && ix->name == u.name; })) continue;
                std::string cols;
                for (int i: u.cols) cols += (cols.empty() ? "" : ", ") + sql_ident(t->cols[size_t(i)].name);
                elems.push_back(std::format("{} ({}){}", u.primary ? "PRIMARY KEY" : "UNIQUE", cols, include_sql(*t, u.include)));
            }
        }
        return {};
    };
    for (size_t i = 0; i <= s.columns.size(); i++) {
        for (const auto& l: s.likes) {
            if (l.at == i) {
                LOGOS_TRY_VOID(like(l));
            }
        }
        if (i < s.columns.size()) {
            LOGOS_TRY_VOID(own(s.columns[i]));
        }
    }
    for (size_t k = 0; k < s.unique_keys.size(); k++) {
        std::string cols;
        for (const auto& c: s.unique_keys[k]) cols += (cols.empty() ? "" : ", ") + sql_ident(c);
        const std::string name = k < s.key_names.size() && !s.key_names[k].empty() ? "CONSTRAINT " + sql_ident(s.key_names[k]) + " " : "";
        elems.push_back(std::format("{}{} ({}){}", name, s.has_pk && k == 0 ? "PRIMARY KEY" : "UNIQUE", cols,
                                    key_include(s, k) ? include_sql(*key_include(s, k)) : std::string()));
    }
    for (const auto& c: s.checks) {
        elems.push_back(std::format("{}CHECK ({})", c.name.empty() ? "" : "CONSTRAINT " + sql_ident(c.name) + " ", expr_text(*c.expr)));
    }
    std::string sql = "CREATE TABLE " + sql_ident(s.name) + " (";
    for (size_t i = 0; i < elems.size(); i++) sql += (i ? ", " : "") + elems[i];
    sql += ")";
    if (s.part_spec) sql += part_spec_sql(*s.part_spec);   // P1c2a: (LIKE t) PARTITION BY ...
    LOGOS_TRY(auto parsed, parse_sql(sql));
    if (parsed.size() != 1 || parsed[0]->kind != SK::create_table) {
        return sql_error("XX000", std::format("CREATE TABLE ... LIKE written out wrongly: {}", sql));
    }
    auto r = parsed[0];
    r->text = sql;
    r->schema = s.schema;
    r->temp = s.temp;
    r->on_commit = s.on_commit;
    r->if_not_exists = s.if_not_exists;
    r->name_pos = s.name_pos;
    r->multiple_pk = r->multiple_pk || s.multiple_pk;
    return r;
}
namespace session_impl {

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
std::string check_name(const Table& t, std::string_view table, const ast::Expr& e)
{
    std::vector<std::string> cols;
    auto walk = [&](this auto& self, const ast::Expr& x) -> void {
        if (x.kind == ast::EK::column && t.find(x.text) >= 0 && std::find(cols.begin(), cols.end(), x.text) == cols.end()) {
            cols.push_back(x.text);
        }
        for (const auto& a: x.args) {
            if (a) self(*a);
        }
        if (x.else_) self(*x.else_);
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
}   // namespace session_impl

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
namespace session_impl {

const std::vector<std::string>* key_include(const Stmt& s, size_t k)
{
    return k < s.key_includes.size() && !s.key_includes[k].empty() ? &s.key_includes[k] : nullptr;
}
}   // namespace session_impl
   // namespace session_impl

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

Expected<std::shared_ptr<Table>> table_of(const Stmt& s, const TypeScope* scope)
{
    if (s.columns.size() > MaxColumns) {
        return sql_error("54011", std::format("tables can have at most {} columns", MaxColumns));
    }
    auto t = std::make_shared<Table>();
    t->name = s.name;
    t->sql = s.text;
    t->unlogged = s.unlogged;   // H-R8
    t->part_spec = s.part_spec;   // P1b
    for (const auto& [n, v]: s.reloptions) {   // H-R7 (WITH (oids = false) not kept)
        // toast.*: its TOAST table's (none here), not the table's.
        if (n != "oids" && !n.starts_with("toast.")) t->reloptions.emplace_back(n, v.empty() ? std::string("true") : v);
    }
    for (const auto& c: s.columns) {
        if (t->find(c.name) >= 0) {
            return sql_error("42701", std::format("column \"{}\" specified more than once", c.name));
        }
        // serial: its integer, NOT NULL; its default nextval of the sequence
        // the CREATE makes (a load: the sequence's link, SQ2).
        const auto serial = serial_type(c.type.name);
        if (serial && c.default_) {
            return sql_error("42601", std::format("multiple default values specified for column \"{}\" of table \"{}\"", c.name, s.name));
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
        LOGOS_TRY_VOID(identity_column(col, c, s.name, bool(serial)));
        if (col.generated) col.gen_seq = uint32_t(t->cols.size() + 1);
        t->cols.push_back(std::move(col));
    }
    if (s.multiple_pk) {
        const auto m = std::format("multiple primary keys for table \"{}\" are not allowed", s.name);
        return s.multiple_pk_pos ? sql_error_at("42P16", m, s.multiple_pk_pos) : sql_error("42P16", m);
    }
    for (size_t k = 0; k < s.unique_keys.size(); k++) {
        // Named past the table's own keys' names (from its SQL alone: the
        // same at each load).
        LOGOS_TRY(auto u, table_key(*t, s.name, s.unique_keys[k], s.has_pk && k == 0,
                                    k < s.key_names.size() ? s.key_names[k] : std::string(), [](const std::string&) { return false; },
                                    key_include(s, k)));
        t->uniques.push_back(std::move(u));
    }
    // CHECK constraints: an unnamed one is <table>_<column>_check when it
    // reads one column, else <table>_check, numbered when taken (PostgreSQL's
    // ChooseConstraintName).
    for (const auto& c: s.checks) {
        std::string name = c.name;
        if (!name.empty() && constraint_named(*t, name)) {
            return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", name, s.name));
        }
        if (name.empty()) name = check_name(*t, s.name, *c.expr);
        t->checks.push_back(Table::Check{name, c.expr});
    }
    number_columns(*t);
    name_not_nulls(*t);
    return t;
}

// P1e: a partition's table: its parent's columns (the root's), NOT NULLs,
// defaults and CHECKs (inherited), its SQL's own column options and CHECKs
// over them (a CHECK of an inherited one's name merged into it).
Expected<std::shared_ptr<Table>> partition_table_of(const Table& parent, const std::shared_ptr<const Stmt>& sp, const TypeScope*, const Table* old)
{
    const Stmt& s = *sp;
    auto t = std::make_shared<Table>();
    t->name = s.name;
    t->sql = s.text;
    t->unlogged = s.unlogged;
    t->part_spec = s.part_spec;
    t->part_bound = s.part_bound;
    t->part_parent = parent.oid;
    t->part_stmt = sp;
    for (const auto& [n, v]: s.reloptions) {
        if (n != "oids" && !n.starts_with("toast.")) t->reloptions.emplace_back(n, v.empty() ? std::string("true") : v);
    }
    t->cols = parent.cols;
    t->natts = parent.natts;
    for (auto& c: t->cols) {
        if (c.not_null && c.nn_name.empty()) c.nn_name = std::format("{}_{}_not_null", parent.name, c.name);
    }
    for (const auto& cd: s.columns) {
        // (One not the parent's: a column the parent's ALTER renamed, its
        // partitions' SQL rewritten next: each_partition_own.)
        const int c = t->find(cd.name);
        if (c < 0) continue;
        auto& col = t->cols[size_t(c)];
        if (cd.not_null) {
            col.not_null = true;
            col.nn_name = cd.nn_name.empty() ? std::format("{}_{}_not_null", s.name, cd.name) : cd.nn_name;
        }
        if (cd.default_) {
            // A NULL literal: none (ALTER COLUMN DROP DEFAULT of a partition's own).
            col.default_ = default_of(cd.default_);
            col.domain_default = false;
        }
    }
    // P1c2b: its keys, its SQL's (each named; those attached to its parent's
    // linked by the catalog object). A column its parent's ALTER renamed (its
    // SQL rewritten next): the key of the name `old` has, by attnum.
    if (s.multiple_pk) return sql_error("42P16", std::format("multiple primary keys for table \"{}\" are not allowed", s.name));
    for (size_t k = 0; k < s.unique_keys.size() + s.dup_keys.size(); k++) {
        const bool dup = k >= s.unique_keys.size();   // (a key of another's columns: its own)
        const auto& kcols = dup ? s.dup_keys[k - s.unique_keys.size()].second : s.unique_keys[k];
        UniqueKey u;
        u.name = dup ? s.dup_keys[k - s.unique_keys.size()].first : k < s.key_names.size() ? s.key_names[k] : std::string();
        u.primary = s.has_pk && k == 0;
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
            const size_t dk = k - s.unique_keys.size();
            const auto* inc = !dup ? key_include(s, k) : dk < s.dup_key_includes.size() && !s.dup_key_includes[dk].empty() ? &s.dup_key_includes[dk] : nullptr;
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
            u.name = object_name(s.name, u.primary ? std::string_view{} : std::string_view(joined), u.primary ? "pkey" : "key");
        }
        if (u.primary) {
            for (int c: u.cols) {
                auto& col = t->cols[size_t(c)];
                if (col.not_null) continue;
                col.not_null = true;
                col.nn_name = std::format("{}_{}_not_null", s.name, col.name);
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
    for (const auto& c: s.checks) {
        if (auto it = std::ranges::find(t->checks, c.name, &Table::Check::name); it != t->checks.end()) {
            it->local = true;   // merged (MergeWithExistingConstraint)
            continue;
        }
        t->checks.push_back(Table::Check{c.name, c.expr, !c.not_valid});
    }
    return t;
}

ColMap col_map(const PartTree& tree, uint64_t from, uint64_t to)
{
    if (from == to) return {};
    auto f = tree.orders.find(from);
    auto g = tree.orders.find(to);
    if (f == tree.orders.end() && g == tree.orders.end()) return {};
    const size_t n = tree.root_cols;
    std::vector<int> root_at(n, -1);   // a root column's position in `from`
    for (size_t i = 0; i < n; i++) {
        if (f == tree.orders.end()) root_at[i] = int(i);
    }
    if (f != tree.orders.end()) {
        for (size_t i = 0; i < f->second.size(); i++) {
            if (f->second[i] >= 0 && size_t(f->second[i]) < n) root_at[size_t(f->second[i])] = int(i);
        }
    }
    ColMap m;
    const size_t k = g == tree.orders.end() ? n : g->second.size();
    m.at.resize(k);
    bool same = k == (f == tree.orders.end() ? n : f->second.size());
    for (size_t i = 0; i < k; i++) {
        const int r = g == tree.orders.end() ? int(i) : g->second[i];
        m.at[i] = r >= 0 && size_t(r) < n ? root_at[size_t(r)] : -1;
        same &= m.at[i] == int(i);
    }
    if (same) m.at.clear();
    return m;
}

const Row& rel_row(const PartTree& tree, uint64_t from, uint64_t to, const Row& row, Row& scratch)
{
    if (tree.orders.empty() || from == to) [[likely]] return row;
    // From or to the root: its map (no map made).
    const uint64_t root = tree.root->oid;
    if (from == root || to == root) {
        const auto& maps = from == root ? tree.orders : tree.inverse;
        auto it = maps.find(from == root ? to : from);
        if (it == maps.end()) return row;
        const auto& at = it->second;
        scratch.resize(at.size());
        for (size_t i = 0; i < at.size(); i++) scratch[i] = at[i] >= 0 ? row[size_t(at[i])] : Value{};
        return scratch;
    }
    const auto m = col_map(tree, from, to);
    if (m.same()) return row;
    m.apply(row, scratch);
    return scratch;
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
namespace session_impl {

ast::ExprP clone_expr(const ast::ExprP& e)
{
    if (!e) return e;
    auto c = std::make_shared<ast::Expr>(*e);
    for (auto& a: c->args) a = clone_expr(a);
    c->else_ = clone_expr(c->else_);
    return c;
}

bool reads_column(const ast::Expr& e, std::string_view col)
{
    if (e.kind == ast::EK::column && e.text == col) return true;
    for (const auto& a: e.args) {
        if (a && reads_column(*a, col)) return true;
    }
    return e.else_ && reads_column(*e.else_, col);
}

void rename_column(ast::Expr& e, std::string_view from, const std::string& to)
{
    if (e.kind == ast::EK::column && e.text == from) e.text = to;
    for (auto& a: e.args) {
        if (a) rename_column(*a, from, to);
    }
    if (e.else_) rename_column(*e.else_, from, to);
}
}   // namespace session_impl
   // namespace session_impl

// P1b: a PARTITION BY's keys with a column renamed (a copy).
std::shared_ptr<const ast::PartSpecDef> renamed_part_spec(const ast::PartSpecDef& spec, std::string_view from, const std::string& to)
{
    auto r = std::make_shared<ast::PartSpecDef>(spec);
    for (auto& k: r->keys) {
        if (k.col == from) k.col = to;
        if (k.expr && reads_column(*k.expr, from)) {
            k.expr = clone_expr(k.expr);
            rename_column(*k.expr, from, to);
        }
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
Expected<std::string> partition_key_user(Storage& st, const Table& t, std::string_view col)
{
    if (!t.part_spec) return std::string();
    LOGOS_TRY(auto tree, partition_tree(st, t.oid));
    if (!tree) return std::string();
    std::vector<const PartNode*> order{tree->root.get()};
    for (size_t i = 0; i < order.size(); i++) {
        const PartNode& n = *order[i];
        std::shared_ptr<const ast::PartSpecDef> sp = t.part_spec;
        std::string name = t.name;
        if (auto v = st.table(n.key)) {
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

ast::ExprP domain_check_over(const ast::ExprP& check, const std::string& col)
{
    if (!check) {
        // NOT NULL: col IS NOT NULL.
        auto c = std::make_shared<ast::Expr>();
        c->kind = ast::EK::column;
        c->text = col;
        auto e = std::make_shared<ast::Expr>();
        e->kind = ast::EK::is;
        e->op = "null";
        e->negated = true;
        e->args = {c};
        return e;
    }
    auto e = clone_expr(check);
    rename_column(*e, "value", col);
    return e;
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
    LOGOS_TRY_VOID(apply_alter_body(t, s, scope));
    name_not_nulls(t, s.name);
    return {};
}

Expected<void> apply_alter_body(Table& t, const Stmt& s, const TypeScope* scope)
{
    // The checks copied: the table this one replaces keeps its own.
    for (auto& c: t.checks) c.expr = clone_expr(c.expr);
    if (s.alter_op == "set_reloptions" || s.alter_op == "reset_reloptions") {   // H-R7: ATExecSetRelOptions'
        for (const auto& [n, v]: s.reloptions) {
            std::erase_if(t.reloptions, [&](const auto& o) { return o.first == n; });
            if (s.alter_op == "set_reloptions" && !n.starts_with("toast.")) t.reloptions.emplace_back(n, v.empty() ? std::string("true") : v);
        }
    }
    else if (s.alter_op == "row_security") {   // G16
        if (s.target == "enable") t.rls = true;
        else if (s.target == "disable") t.rls = false;
        else t.rls_force = s.target == "force";
    }
    else if (s.alter_op == "add") {
        const auto& c = s.columns.at(0);
        if (t.find(c.name) >= 0) {
            return sql_error("42701", std::format("column \"{}\" of relation \"{}\" already exists", c.name, t.name));
        }
        if (!s.unique_keys.empty()) {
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
        for (const auto& k: s.checks) {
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
    else if (s.alter_op == "add_constraint") {
        // G2: a key or a check of the table's own (a foreign key is an object of
        // its own); its name the statement's run chose, written in the text.
        if (!s.checks.empty()) {
            const auto& k = s.checks[0];
            std::string name = k.name;
            if (!name.empty() && constraint_named(t, name)) {
                return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", name, t.name));
            }
            if (name.empty()) name = check_name(t, t.name, *k.expr);
            t.checks.push_back(Table::Check{name, k.expr, !s.not_valid});
        }
        if (!s.unique_keys.empty()) {
            const bool pk = s.has_pk;
            if (pk && !t.uniques.empty() && t.uniques[0].primary) {
                return sql_error("42P16", std::format("multiple primary keys for table \"{}\" are not allowed", t.name));
            }
            LOGOS_TRY(auto u, table_key(t, t.name, s.unique_keys[0], pk, s.key_names.empty() ? std::string() : s.key_names[0],
                                        [](const std::string&) { return false; }, key_include(s, 0)));
            if (pk) t.uniques.insert(t.uniques.begin(), std::move(u));   // the primary key first
            else t.uniques.push_back(std::move(u));
        }
    }
    else if (s.alter_op == "validate_constraint") {
        // G2: a CHECK's (its rows checked by the statement's run).
        for (auto& c: t.checks) {
            if (c.name == s.column) c.validated = true;
        }
    }
    else if (s.alter_op == "rename_constraint") {
        // H-R2: a check's, a key's, a NOT NULL's (a foreign key: its object's, run's).
        auto named = [&](const std::string& n) {
            return std::ranges::any_of(t.checks, [&](const Table::Check& x) { return x.name == n; })
                || std::ranges::any_of(t.uniques, [&](const UniqueKey& x) { return x.name == n; })
                || std::ranges::any_of(t.fkeys, [&](const ForeignKey& x) { return x.name == n; })
                || std::ranges::any_of(t.cols, [&](const Column& x) { return x.nn_name == n; });
        };
        if (!named(s.column)) return sql_error("42704", std::format("constraint \"{}\" for table \"{}\" does not exist", s.column, t.name));
        if (named(s.target)) return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", s.target, t.name));
        for (auto& c: t.checks) if (c.name == s.column) c.name = s.target;
        for (auto& u: t.uniques) if (u.name == s.column) u.name = s.target;
        for (auto& c: t.cols) if (c.nn_name == s.column) c.nn_name = s.target;
    }
    else if (s.alter_op == "drop_constraint") {
        // A CHECK's (K-R5), a key's (G2); a foreign key is an object of its own.
        auto n = std::erase_if(t.checks, [&](const Table::Check& c) { return c.name == s.column; });
        n += std::erase_if(t.uniques, [&](const UniqueKey& u) { return u.name == s.column; });
        if (n == 0) return sql_error("42704", std::format("constraint \"{}\" of relation \"{}\" does not exist", s.column, t.name));
    }
    else if (s.alter_op == "drop") {
        const int i = t.find(s.column);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", s.column, t.name));
        }
        // G4: the generated columns reading it: 2BP01, with CASCADE dropped too.
        // H-R4: every one in the DETAIL, the last first (reportDependentObjects').
        std::vector<int> gone{i};
        std::string detail;
        for (size_t g = t.cols.size(); g-- > 0;) {
            if (int(g) == i || !t.cols[g].generated || !reads_column(*t.cols[g].generated, s.column)) continue;
            detail += (detail.empty() ? "" : "\n")
                    + std::format("column {} of table {} depends on column {} of table {}", t.cols[g].name, t.name, s.column, t.name);
            gone.push_back(int(g));
        }
        if (!s.cascade && gone.size() > 1) {
            return sql_error_detail_hint("2BP01", std::format("cannot drop column {} of table {} because other objects depend on it",
                                                              s.column, t.name),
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
    else if (s.alter_op == "drop_expression" || s.alter_op == "set_expression") {
        // G4: ATExecDropExpression, ATExecSetExpression.
        const int i = t.find(s.column);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", s.column, t.name));
        }
        auto& col = t.cols[size_t(i)];
        if (!col.generated) {
            if (s.alter_op == "drop_expression" && s.if_exists) return {};   // the run's notice
            return sql_error(s.alter_op == "drop_expression" ? "55000" : "42611",
                             std::format("column \"{}\" of relation \"{}\" is not a generated column", s.column, t.name));
        }
        if (s.alter_op == "drop_expression") {
            if (col.gen_kind == 'v') {
                return sql_error_detail("0A000", "ALTER TABLE / DROP EXPRESSION is not supported for virtual generated columns",
                                        std::format("Column \"{}\" of relation \"{}\" is a virtual generated column.", s.column, t.name));
            }
            col.generated = nullptr;
            col.gen_kind = 0;
        }
        else {
            col.generated = s.default_;
            col.gen_seq = next_gen_seq(t);
        }
    }
    else if (s.alter_op == "type") {
        // G2: the column's type (its rows converted by the statement's run).
        const int i = t.find(s.column);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", s.column, t.name));
        }
        auto named = type_named(s.columns.at(0).type, scope);
        if (!named) {
            // H-R10: a COLLATE clause's error at the clause (type_named places it).
            const auto& ct = s.columns.at(0).type;
            if (ct.coll_pos && to_string(named.error()).find("collation") != std::string::npos) return Unexpected(std::move(named.error()));
            return Unexpected(repositioned(std::move(named.error()), s.type_pos));
        }
        const SqlType type = *named;
        LOGOS_TRY_VOID(storable(s.column, type));
        auto& col = t.cols[size_t(i)];
        if (col.identity && !is_identity_type(type.id)) {
            return sql_error("22023", "identity column type must be smallint, integer, or bigint");
        }
        // G4: ATPrepAlterColumnType's: pg_depend's first (H-R4: the
        // dependency recorded first, `gen_seq`).
        const Column* user = nullptr;
        for (const auto& g: t.cols) {
            if (g.generated && &g != &col && reads_column(*g.generated, s.column) && (!user || g.gen_seq < user->gen_seq)) user = &g;
        }
        if (user) {
            return sql_error_detail("0A000", "cannot alter type of a column used by a generated column",
                                    std::format("Column \"{}\" is used by generated column \"{}\".", s.column, user->name));
        }
        if (col.generated) col.gen_seq = next_gen_seq(t);   // its expression's dependencies recorded again
        col.type = type;
        column_domain(col, s.columns.at(0).type, scope);
        for (const auto& u: t.uniques) {
            if (std::ranges::find(u.cols, i) != u.cols.end()) { LOGOS_TRY_VOID(keyable(t, u.cols)); }
        }
    }
    else if (s.alter_op == "set_not_null" || s.alter_op == "drop_not_null") {
        // G2: the column's NOT NULL (its rows checked by the statement's run).
        const int i = t.find(s.column);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", s.column, t.name));
        }
        auto& col = t.cols[size_t(i)];
        if (s.alter_op == "drop_not_null") {
            for (const auto& u: t.uniques) {
                if (u.primary && std::ranges::find(u.cols, i) != u.cols.end()) {
                    return sql_error("42P16", std::format("column \"{}\" is in a primary key", s.column));
                }
            }
            if (col.identity) {
                return sql_error("42P16", std::format("column \"{}\" of relation \"{}\" is an identity column", s.column, t.name));
            }
        }
        col.not_null = s.alter_op == "set_not_null";
    }
    else if (s.alter_op == "default") {
        const int i = t.find(s.column);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", s.column, t.name));
        }
        if (t.cols[size_t(i)].identity) {
            return sql_error_detail_hint("42601", std::format("column \"{}\" of relation \"{}\" is an identity column", s.column, t.name), "",
                                         s.default_ ? "" : "Use ALTER TABLE ... ALTER COLUMN ... DROP IDENTITY instead.");
        }
        if (t.cols[size_t(i)].generated) {
            return sql_error_detail_hint("42601", std::format("column \"{}\" of relation \"{}\" is a generated column", s.column, t.name), "",
                                         s.default_ ? "Use ALTER TABLE ... ALTER COLUMN ... SET EXPRESSION instead."
                                                    : "Use ALTER TABLE ... ALTER COLUMN ... DROP EXPRESSION instead.");
        }
        auto& col = t.cols[size_t(i)];
        col.default_ = default_of(s.default_);
        col.domain_default = false;
        if (!col.default_ && col.domain && scope) {
            // G3b: the domain's default again.
            if (auto d = scope->user_type_by_rid(col.domain); d && d->default_) {
                col.default_ = d->default_;
                col.domain_default = true;
            }
        }
    }
    else if (s.alter_op.starts_with("identity_")) {
        // SQ3: the column's kind; its sequence is the caller's (the
        // statement's run), its default the sequence's.
        const int i = t.find(s.column);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", s.column, t.name));
        }
        auto& col = t.cols[size_t(i)];
        if (s.alter_op == "identity_add") {
            if (!is_identity_type(col.type.id)) return sql_error("22023", "identity column type must be smallint, integer, or bigint");
            if (!col.not_null) {
                return sql_error("55000", std::format("column \"{}\" of relation \"{}\" must be declared NOT NULL before identity can be added",
                                                      col.name, t.name));
            }
            if (col.identity) return sql_error("55000", std::format("column \"{}\" of relation \"{}\" is already an identity column", col.name, t.name));
            if (col.default_) return sql_error("55000", std::format("column \"{}\" of relation \"{}\" already has a default value", col.name, t.name));
            col.identity = s.identity;
        }
        else {
            if (!col.identity) return sql_error("55000", std::format("column \"{}\" of relation \"{}\" is not an identity column", col.name, t.name));
            if (s.alter_op == "identity_drop") {
                col.identity = 0;
                col.default_ = nullptr;
            }
            else if (s.identity) {
                col.identity = s.identity;
            }
        }
    }
    else {
        const int i = t.find(s.column);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" does not exist", s.column));
        }
        if (t.find(s.target) >= 0) {
            return sql_error("42701", std::format("column \"{}\" of relation \"{}\" already exists", s.target, t.name));
        }
        t.cols[size_t(i)].name = s.target;
        if (t.part_spec) t.part_spec = renamed_part_spec(*t.part_spec, s.column, s.target);   // P1b
        for (auto& c: t.checks) rename_column(*c.expr, s.column, s.target);
        for (auto& c: t.cols) {   // G4: the generated columns' expressions (copies: the AST is shared)
            if (!c.generated || !reads_column(*c.generated, s.column)) continue;
            c.generated = clone_expr(c.generated);
            rename_column(*c.generated, s.column, s.target);
        }
    }
    t.sql += ";\n" + (s.alter_text.empty() ? s.text : s.alter_text);
    return {};
}
namespace session_impl {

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
}   // namespace session_impl
   // namespace session_impl

// PostgreSQL's DefineRange and DefineCompositeType look a type up with no parse
// state: an unknown one's error has no position.
ast::TypeName unplaced(ast::TypeName t)
{
    t.pos = 0;
    return t;
}

Expected<std::shared_ptr<UserType>> user_type_of(const Stmt& s, const TypeScope* scope)
{
    auto u = std::make_shared<UserType>();
    u->name = s.name;
    u->sql = s.text;
    if (s.object_kind == "domain") {
        // G3b: a domain over a type (a domain's: its base, its checks too).
        u->kind = 'd';
        const auto& c = s.columns.at(0);
        auto base = type_named(c.type, scope);
        if (!base) return Unexpected(repositioned(std::move(base.error()), s.type_pos));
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
        for (const auto& d: s.checks) {
            const auto name = domain_check_name(*u, d.name);
            if (std::ranges::any_of(u->checks, [&](const UserType::Check& x) { return x.name == name; })) {
                return sql_error("42710", std::format("constraint \"{}\" for domain \"{}\" already exists", name, u->name));
            }
            u->checks.push_back(UserType::Check{name, d.expr, true});
        }
        return u;
    }
    if (s.object_kind == "range") {
        // G14: DefineRange's attributes.
        u->kind = 'r';
        bool has_subtype = false;
        std::string range_coll;
        for (const auto& c: s.columns) {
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
    if (s.object_kind == "composite") {
        // G3c: its attributes' types (a domain's: its base, the domain kept).
        u->kind = 'c';
        for (const auto& c: s.columns) {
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
    for (const auto& l: s.values) {
        LOGOS_TRY_VOID(enum_label_ok(l));
        for (const auto& [k, x]: u->labels) {
            if (x == l) return sql_error("42710", std::format("enum label \"{}\" used more than once", l));
        }
        u->labels.emplace_back(key, l);
        key += EnumKeyStep;
    }
    return u;
}

Expected<void> apply_alter_type(UserType& u, const Stmt& s, const TypeScope* scope, std::vector<std::string>* skipped)
{
    if (u.kind == 'c') {
        // H-R3: AlterTableCmds of a composite (ATExecAddColumn, ATExecDropColumn,
        // ATExecAlterColumnType, renameatt): PostgreSQL's words.
        auto apply = [&](const Stmt& c) -> Expected<void> {
            auto at = std::ranges::find_if(u.attrs, [&](const RecordField& f) { return f.name == c.column; });
            const size_t i = size_t(at - u.attrs.begin());
            auto missing = [&] { return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", c.column, u.name)); };
            if (c.alter_op == "add_attribute" || c.alter_op == "type_attribute") {
                const bool add = c.alter_op == "add_attribute";
                if (add && at != u.attrs.end()) {
                    return sql_error("42701", std::format("column \"{}\" of relation \"{}\" already exists", c.column, u.name));
                }
                if (!add && at == u.attrs.end()) return missing();
                const auto& def = c.columns.at(0);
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
            if (c.alter_op == "drop_attribute") {
                if (at == u.attrs.end()) {
                    if (!c.if_exists) return missing();
                    if (skipped) skipped->push_back(c.column);
                    return {};
                }
                u.attrs.erase(at);
                if (i < u.attr_domains.size()) u.attr_domains.erase(u.attr_domains.begin() + ptrdiff_t(i));
                return {};
            }
            if (c.alter_op == "rename_attribute") {
                if (at == u.attrs.end()) return sql_error("42703", std::format("column \"{}\" does not exist", c.column));
                if (std::ranges::any_of(u.attrs, [&](const RecordField& f) { return f.name == c.target; })) {
                    return sql_error("42701", std::format("column \"{}\" of relation \"{}\" already exists", c.target, u.name));
                }
                at->name = c.target;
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
    if (s.alter_op.ends_with("_attribute")) return sql_error("42809", std::format("\"{}\" is not a composite type", u.name));
    if (u.kind == 'd') {
        // G3b: ALTER DOMAIN (the rows checked by the statement's run).
        auto at = [&](const std::string& n) {
            return std::ranges::find_if(u.checks, [&](const UserType::Check& c) { return c.name == n; });
        };
        if (s.alter_op == "set_default") u.default_ = s.columns.at(0).default_;
        else if (s.alter_op == "drop_default") u.default_ = nullptr;
        else if (s.alter_op == "set_not_null") u.not_null = true;
        else if (s.alter_op == "drop_not_null") u.not_null = false;
        else if (s.alter_op == "add") {
            const auto name = domain_check_name(u, s.checks.at(0).name);
            if (at(name) != u.checks.end()) {
                return sql_error("42710", std::format("constraint \"{}\" for domain \"{}\" already exists", name, u.name));
            }
            u.checks.push_back(UserType::Check{name, s.checks[0].expr, !s.not_valid});
        }
        else if (s.alter_op == "drop_constraint" || s.alter_op == "validate" || s.alter_op == "rename_constraint") {
            auto c = at(s.target);
            if (c == u.checks.end()) {
                if (s.alter_op == "drop_constraint" && s.if_exists) return {};   // the run's notice
                if (s.alter_op == "rename_constraint") {   // RenameConstraint's words (H-R3)
                    return sql_error("42704", std::format("constraint \"{}\" for domain {} does not exist", s.target, u.name));
                }
                return sql_error("42704", std::format("constraint \"{}\" of domain \"{}\" does not exist", s.target, u.name));
            }
            if (s.alter_op == "drop_constraint") u.checks.erase(c);
            else if (s.alter_op == "validate") c->validated = true;
            else {
                if (at(s.values.at(0)) != u.checks.end()) {
                    return sql_error("42710", std::format("constraint \"{}\" for domain {} already exists", s.values[0], u.name));
                }
                c->name = s.values[0];
            }
        }
        u.sql += ";\n" + s.text;
        return {};
    }
    auto at = [&](const std::string& l) {
        return std::ranges::find_if(u.labels, [&](const auto& x) { return x.second == l; });
    };
    const std::string& v = s.values.at(0);
    if (s.alter_op == "add_value") {
        LOGOS_TRY_VOID(enum_label_ok(v));
        if (at(v) != u.labels.end()) {
            if (s.if_not_exists) return {};   // the run's notice
            return sql_error("42710", std::format("enum label \"{}\" already exists", v));
        }
        auto pos = u.labels.end();
        if (!s.column.empty()) {
            auto n = at(s.target);
            if (n == u.labels.end()) return sql_error("22023", std::format("\"{}\" is not an existing enum label", s.target));
            pos = s.column == "before" ? n : n + 1;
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
    else if (s.alter_op == "rename_value") {
        auto from = at(v);
        if (from == u.labels.end()) return sql_error("22023", std::format("\"{}\" is not an existing enum label", v));
        if (at(s.target) != u.labels.end()) return sql_error("42710", std::format("enum label \"{}\" already exists", s.target));
        LOGOS_TRY_VOID(enum_label_ok(s.target));
        from->second = s.target;
    }
    else {
        return sql_error("0A000", std::format("ALTER TYPE ... {} is not supported", s.alter_op));
    }
    u.sql += ";\n" + s.text;
    return {};
}
namespace session_impl {

// A relation of that name in the schema (relations share one namespace a schema).
bool name_taken(const Storage& st, uint64_t schema, std::string_view name)
{
    const auto key = rel_key(schema, name);
    return st.table(key) || st.view(key) || st.index(key) || st.sequence(key) || st.external(key) || st.key_named(schema, name);
}

std::string index_name(const Table& t, const std::vector<std::string>& cols, const Storage& st)
{
    // H-R7: ChooseIndexColumnNames: a name met before gets a number ("expr",
    // "expr1").
    ColNames joined;
    for (const auto& c: cols) joined.add(c);
    return choose_name(t.name, joined, "idx", [&](const std::string& n) { return name_taken(st, t.schema, n); });
}

// Unique keys: the key's values of a row, or none when a value is NULL.
std::optional<Row> key_of(const UniqueKey& u, RowRef row)
{
    Row k;
    for (int c: u.cols) {
        if (row[size_t(c)].null) return std::nullopt;
        k.push_back(row[size_t(c)]);
    }
    return k;
}

std::string key_text(const Table& t, const UniqueKey& u, const Row& row)
{
    std::string cols, vals;
    for (size_t i = 0; i < u.cols.size(); i++) {
        cols += (i ? ", " : "") + t.cols[size_t(u.cols[i])].name;
        vals += (i ? ", " : "") + format(row[size_t(u.cols[i])]).value_or("null");
    }
    return std::format("Key ({})=({}) already exists.", cols, vals);
}

// F14: a table's error's object (errtable, errtablecol, errtableconstraint).
ErrorObject rel_object(const Storage* st, const Table& t, std::string_view column, std::string_view constraint)
{
    return ErrorObject{st ? st->schema_name(t.schema) : std::string(), t.name, std::string(column), std::string(constraint), {}};
}

Unexpected duplicate(const Storage* st, const Table& t, const UniqueKey& u, const Row& row)
{
    return about(sql_error_detail("23505", std::format("duplicate key value violates unique constraint \"{}\"", u.name),
                                  st && st->hides_keys(t.oid) ? std::string() : key_text(t, u, row)),
                 rel_object(st, t, {}, u.name));
}

// PostgreSQL's DETAIL of a row refused by a constraint.
std::string failing_row(const Row& row)
{
    std::string r = "Failing row contains (";
    for (size_t i = 0; i < row.size(); i++) r += (i ? ", " : "") + format(row[i]).value_or("null");
    return r + ").";
}

// A unique key's values of the statement's rows (6.3).
// A new row's constraints, PostgreSQL's ExecConstraints: NOT NULL, then CHECK
// (NULL passes).
// G3b: a domain's constraint's name in a table's checks (Binder::bind_checks):
// (domain, constraint; empty: its NOT NULL).
std::optional<std::pair<std::string_view, std::string_view>> domain_of_check(std::string_view n)
{
    if (!n.starts_with('\x01')) return std::nullopt;
    const auto sep = n.find('\x01', 1);
    return std::pair{n.substr(1, sep - 1), n.substr(sep + 1)};
}

// The error of a domain's constraint a value violates.
Unexpected domain_violation(std::string_view domain, std::string_view constraint)
{
    if (constraint.empty()) return about(sql_error("23502", std::format("domain {} does not allow null values", domain)), domain_object(domain));
    return about(sql_error("23514", std::format("value for domain {} violates check constraint \"{}\"", domain, constraint)),
                 domain_object(domain, constraint));
}

// G16: row security's checks of `checks` (PostgreSQL's WithCheckOptions:
// before the constraints; NULL fails).
Expected<void> rls_check_row(const Table& t, const Row& row, const Binder::Checks& checks, Ctx& ctx, size_t from)
{
    for (size_t k = from; k < checks.size(); k++) {
        const auto& [name, e] = checks[k];
        if (!name.starts_with('\x03')) continue;
        LOGOS_TRY(auto v, eval(*e, row, ctx));
        if (!v.null && v.b) continue;
        const bool using_ = name.size() > 1 && (name[1] == '\x04' || name[1] == '\x05');
        const char* what = using_ && name[1] == '\x05' ? "target" : "new";
        const std::string pol = name.substr(using_ ? 2 : 1);
        const char* u = using_ ? " (USING expression)" : "";
        return sql_error("42501", pol.empty() ? std::format("{} row violates row-level security policy{} for table \"{}\"", what, u, t.name)
                                              : std::format("{} row violates row-level security policy \"{}\"{} for table \"{}\"", what, pol, u, t.name));
    }
    return {};
}

// P1a: the views' WITH CHECK OPTION ("\x06" and the view's name, the
// innermost first; PostgreSQL's WCO_VIEW_CHECK: NULL fails).
Expected<void> view_check_row(const Row& row, const Binder::Checks& checks, Ctx& ctx)
{
    for (const auto& [name, e]: checks) {
        if (!name.starts_with('\x06')) continue;
        LOGOS_TRY(auto v, eval(*e, row, ctx));
        if (v.null || !v.b) {
            return sql_error_detail("44000", std::format("new row violates check option for view \"{}\"", name.substr(1)), failing_row(row));
        }
    }
    return {};
}

// P1b: no leaf for a row: 23514 (ExecFindPartition's) naming the node it fell out of.
Expected<void> no_partition(const Table& t, const Row& row, const PartNode* failed, Ctx& ctx)
{
    std::string name = t.name;
    if (auto ft = ctx.st->table(failed->key)) name = ft->name;
    const auto msg = std::format("no partition of relation \"{}\" found for row", name);
    // ExecBuildSlotPartitionKeyDescription: none of a key of an expression,
    // of a table under row security, of columns the user may not read.
    if (ctx.session) {
        const uint64_t rid = failed->oid;
        LOGOS_TRY(bool rls, ctx.session->rls_applies(rid, std::nullopt, true));
        if (rls) return sql_error("23514", msg);
        Session::PrivAsk q;
        q.what = 't';
        q.oid = ctx.st->pg_oid(rid);
        q.privs = "SELECT";
        LOGOS_TRY(auto whole, ctx.session->has_privilege(q));
        if (!whole || !*whole) {
            q.what = 'c';
            for (const auto& k: failed->keys) {
                if (k.expr) return sql_error("23514", msg);
                const int tc = t.find(k.name);   // (E4: the key's column by name: `t` may be of another order)
                q.attnum = int32_t(tc >= 0 ? attnum_of(t, size_t(tc)) : int16_t(k.col + 1));
                LOGOS_TRY(auto col, ctx.session->has_privilege(q));
                if (!col || !*col) return sql_error("23514", msg);
            }
        }
    }
    std::vector<Value> keys;
    LOGOS_TRY_VOID(partition_keys(*failed, row, ctx, keys));
    std::string cols, vals;
    for (size_t i = 0; i < keys.size(); i++) {
        const auto& k = failed->keys[i];
        cols += (i ? ", " : "") + (k.expr ? expr_sql_text(*k.expr) : k.name);
        vals += (i ? ", " : "") + format(keys[i]).value_or("null");
    }
    return sql_error_detail("23514", msg, std::format("Partition key of the failing row contains ({}) = ({}).", cols, vals));
}

// P1e: a partition's constraint (ExecPartitionCheck's): the route from its
// root reaches it.
Expected<void> partition_constraint_row(const Table& t, const Row& row, Ctx& ctx)
{
    LOGOS_TRY(auto tree, partition_tree(*ctx.st, t.oid));
    if (!tree) return {};
    Row scratch;
    LOGOS_TRY(bool in, partition_row_in(*tree, rel_row(*tree, t.oid, tree->root->oid, row, scratch), ctx, t.oid));
    if (in) return {};
    return sql_error_detail("23514", std::format("new row for relation \"{}\" violates partition constraint", t.name), failing_row(row));
}

// P1b, P1c1, P1e: a row written to a partitioned table: its leaf's checks, in
// ExecInsert's order: a partitioned partition's own constraint
// (ExecFindPartition's), the route, row security, the leaf's NOT NULLs and
// CHECKs (by name; the errors naming the leaf), a view's CHECK OPTION.
// E4: `Ordered`, a tree of partitions of other column orders: the route's
// and the partition constraint's row is the root's, the leaf's NOT NULLs'
// and CHECKs' the leaf's (a tree of one order: the row itself, no cost).
template <bool Ordered>
Expected<void> partition_check_row_of(const Table& t, const Row& row, const Binder::Checks& checks, Ctx& ctx, size_t at, const PartTree* tree)
{
    Row in_root;
    const Row& rr = Ordered ? rel_row(*tree, t.oid, tree->root->oid, row, in_root) : row;
    if (t.partition()) {
        LOGOS_TRY(bool in, partition_row_in(*tree, rr, ctx, t.oid));
        if (!in) {
            return sql_error_detail("23514", std::format("new row for relation \"{}\" violates partition constraint", t.name), failing_row(row));
        }
    }
    const PartNode* failed = nullptr;
    uint64_t leaf = ctx.route_leaf;
    if (!leaf) {
        LOGOS_TRY(leaf, partition_route(*tree, rr, ctx, &failed));
    }
    if (!leaf) return failed ? no_partition(t, rr, failed, ctx) : Expected<void>{};
    LOGOS_TRY_VOID(rls_check_row(t, row, checks, ctx, at));
    auto it = tree->rels.find(leaf);
    if (it == tree->rels.end()) return {};
    const PartRel& rel = it->second;
    Row in_leaf;
    const Row& lr = Ordered ? rel_row(*tree, t.oid, leaf, row, in_leaf) : row;
    if (ctx.route_out) *ctx.route_out = PartRoute{rel.table, rel.tag, Ordered && &lr != &row};
    const Table& lt = Ordered && rel.table ? *rel.table : t;
    for (size_t i = 0; i < lr.size() && i < rel.not_null.size() && i < lt.cols.size(); i++) {
        if (lr[i].null && rel.not_null[i]) {
            return about(sql_error_detail("23502", std::format("null value in column \"{}\" of relation \"{}\" violates not-null constraint",
                                                               lt.cols[i].name, rel.name),
                                          failing_row(row)),
                         rel_object(ctx.st, t, lt.cols[i].name));
        }
    }
    for (const auto& [name, e]: rel.checks) {
        LOGOS_TRY(auto v, eval(*e, lr, ctx));
        if (!v.null && !v.b) {
            return about(sql_error_detail("23514", std::format("new row for relation \"{}\" violates check constraint \"{}\"", rel.name, name),
                                          failing_row(row)),
                         rel_object(ctx.st, t, {}, name));
        }
    }
    for (const auto& [name, e]: checks) {
        if (name.starts_with('\x06')) return view_check_row(row, checks, ctx);
    }
    return {};
}

Expected<void> partition_check_row(const Table& t, const Row& row, const Binder::Checks& checks, Ctx& ctx, size_t at)
{
    LOGOS_TRY(auto tree, partition_tree(*ctx.st, t.oid));
    if (!tree) return {};
    if (!tree->orders.empty()) [[unlikely]] return partition_check_row_of<true>(t, row, checks, ctx, at, tree.get());
    return partition_check_row_of<false>(t, row, checks, ctx, at, tree.get());
}

Expected<void> check_row(const Table& t, Row& row, const Binder::Checks& checks, Ctx& ctx)
{
    // G4: the generated columns' values (first in `checks`), in the columns' order.
    size_t at = 0;
    for (; at < checks.size() && checks[at].first.starts_with('\x02'); at++) {
        const size_t c = size_t(std::stoul(checks[at].first.substr(1)));
        LOGOS_TRY(row[c], eval(*checks[at].second, row, ctx));
    }
    for (size_t k = at; k < checks.size(); k++) {
        const auto& [name, e] = checks[k];
        auto d = domain_of_check(name);
        if (!d) break;   // the domains' are next
        LOGOS_TRY(auto v, eval(*e, row, ctx));
        if (!v.null && !v.b) return domain_violation(d->first, d->second);
    }
    if (t.part_spec) [[unlikely]] return partition_check_row(t, row, checks, ctx, at);
    // P1e: a leaf partition written to: its constraint (ExecUpdate's first,
    // ExecInsert's after the table's).
    bool part_update = false;
    if (t.part_parent) [[unlikely]] {
        for (const auto& [name, e]: checks) part_update = part_update || name == "\x09u";
        if (part_update) { LOGOS_TRY_VOID(partition_constraint_row(t, row, ctx)); }
    }
    LOGOS_TRY_VOID(rls_check_row(t, row, checks, ctx, at));
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (row[i].null && t.cols[i].not_null) {
            return about(sql_error_detail("23502", std::format("null value in column \"{}\" of relation \"{}\" violates not-null constraint",
                                                               t.cols[i].name, t.name),
                                          failing_row(row)),
                         rel_object(ctx.st, t, t.cols[i].name));
        }
    }
    bool view = false;   // P1a: a view's CHECK OPTION after the table's (a call a row less without)
    for (const auto& [name, e]: checks) {
        if (name.starts_with('\x06')) {
            view = true;
            continue;
        }
        if (name.starts_with('\x01') || name.starts_with('\x02') || name.starts_with('\x03') || name.starts_with('\x09')) continue;
        LOGOS_TRY(auto v, eval(*e, row, ctx));
        if (!v.null && !v.b) {
            return about(sql_error_detail("23514", std::format("new row for relation \"{}\" violates check constraint \"{}\"", t.name, name),
                                          failing_row(row)),
                         rel_object(ctx.st, t, {}, name));
        }
    }
    if (t.part_parent && !part_update) [[unlikely]] { LOGOS_TRY_VOID(partition_constraint_row(t, row, ctx)); }
    if (view) return view_check_row(row, checks, ctx);
    return {};
}

// P1a: a target view's privileges (PostgreSQL's rewriteTargetView): `top`
// the current user's on the view (its columns'); on each relation a level
// reads, the same as the level's owner (a security_invoker view: the current
// user's, checkAsUser InvalidOid), its columns mapped; the table's read
// columns `reads[l]`, all its definition reads (selectedCols: the view's
// owner reads them all, whatever of them the statement uses).
Expected<void> view_perm_needs(Storage& st, const TargetView& tv, PermNeed top,
                               std::vector<std::shared_ptr<std::vector<uint8_t>>> reads, std::vector<PermNeed>& out)
{
    std::optional<uint64_t> as;
    std::vector<int> ins, upd;   // the level's view columns
    for (int16_t a: top.inserted) ins.push_back(a - 1);
    for (int16_t a: top.updated) upd.push_back(a - 1);
    const uint32_t privs = top.privs;
    out.push_back(std::move(top));
    for (size_t l = 0; l < tv.levels.size(); l++) {
        const ViewLevel& lv = tv.levels[l];
        as = lv.view->security_invoker() ? std::nullopt : std::optional<uint64_t>(st.owner_of(lv.view->oid));
        const bool last = l + 1 == tv.levels.size();
        std::shared_ptr<const Table> rt = tv.table;
        if (!last) { LOGOS_TRY(rt, view_table(st, lv.key)); }
        auto map = [&](std::vector<int>& cols) {
            std::vector<int> r;
            for (int c: cols) {
                if (c >= 0 && size_t(c) < lv.src.size() && lv.src[size_t(c)] >= 0) r.push_back(lv.src[size_t(c)]);
            }
            cols = std::move(r);
        };
        map(ins);
        map(upd);
        PermNeed n;
        n.rid = rt->oid;
        n.what = last ? "table" : "view";
        n.name = rt->name;
        n.table = rt;
        n.privs = privs;
        n.as = as;
        for (int c: ins) n.inserted.push_back(attnum_of(*rt, size_t(c)));
        for (int c: upd) n.updated.push_back(attnum_of(*rt, size_t(c)));
        if (privs & priv::select) n.read = std::move(reads[l]);
        out.push_back(std::move(n));
    }
    return {};
}

// P1a: a target view's WITH CHECK OPTIONs appended to `out` (PostgreSQL's
// rewriteTargetView: a level checked when it has the option or the level
// above checked CASCADED; the innermost first).
Expected<void> view_checks(Binder& b, const TargetView& tv, Binder::Checks& out)
{
    std::vector<BExprP> qs;
    bool any = false;
    for (const auto& lv: tv.levels) {
        for (const auto& [n, v]: lv.view->options) any = any || n == "check_option";
    }
    if (!any) return {};
    LOGOS_TRY(qs, b.target_view_quals());
    Binder::Checks wcos;
    bool parent_cascaded = false;
    for (size_t l = 0; l < tv.levels.size(); l++) {
        const View& v = *tv.levels[l].view;
        bool has = false, cascaded = false;
        for (const auto& [n, val]: v.options) {
            if (n != "check_option") continue;
            has = true;
            cascaded = val == "cascaded";
        }
        if (parent_cascaded) has = cascaded = true;
        if (!has || !(cascaded || qs[l])) continue;
        parent_cascaded = cascaded;
        if (qs[l]) wcos.emplace_back("\x06" + v.name, qs[l]);
    }
    out.insert(out.end(), wcos.rbegin(), wcos.rend());
    return {};
}

RowSet key_set(const Table& t, const UniqueKey& u)
{
    std::vector<SqlType> types;
    for (int c: u.cols) types.push_back(t.cols[size_t(c)].type);
    return RowSet(types);
}

std::vector<SqlType> types_of(const Table& t)
{
    std::vector<SqlType> r;
    for (const auto& c: t.cols) r.push_back(c.type);
    return r;
}
}   // namespace session_impl

}   // namespace memoria::sql

