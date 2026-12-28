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

// The binder (docs/sql-architecture-design.md, M1): names.

#include "internal.hpp"

namespace memoria::sql {

// ---- names

Expected<SExpr> Binder::resolve(std::string_view qual, std::string_view name, Scope& s, Pos pos)
{
    // PL/pgSQL's variable_conflict (plpgsql_post_column_ref): use_variable
    // takes the variable first; error refuses a name both (42702).
    if (const ParamScope* ps = st_.catalog().param_scope; ps && ps->conflict != 'c' && !ps->vars.empty()) {
        if (auto f = ps->find(qual, name)) {
            if (ps->conflict == 'e') {
                st_.catalog().param_scope = nullptr;
                auto col = resolve(qual, name, s, pos);
                st_.catalog().param_scope = ps;
                if (col && (*col)->get_kind() != BK::param) {
                    const std::string shown = qual.empty() ? std::string(name) : std::format("{}.{}", qual, name);
                    return sql_error_detail("42702", std::format("column reference \"{}\" is ambiguous", shown),
                                            "It could refer to either a PL/pgSQL variable or a table column.");
                }
            }
            const size_t i = size_t(f->first);
            if (params_.size() <= i) params_.resize(i + 1);
            if (params_[i].id == TypeId::unknown) params_[i] = f->second;
            auto p = mk(BK::param, params_[i]);
            p->set_index(int(i));
            set_key(*p);
            if (resolutions) [[unlikely]] last_res_ = Resolution{.kind = Resolution::K::param, .col = int(i)};
            return p;
        }
    }
    int found_rel = -1, found_col = -1, matches = 0;
    bool qual_seen = false;
    for (size_t r = 0; r < s.rels.size(); r++) {
        const auto& rel = s.rels[r];
        if (!qual.empty()) {
            if (!qual_matches(rel, qual)) continue;
            qual_seen = true;
        }
        for (size_t c = 0; c < rel.cols.size(); c++) {
            if (rel.cols[c] == name && (qual.empty() ? !rel.hidden[c] : true)) {
                if (matches == 0) {
                    found_rel = int(r);
                    found_col = int(c);
                }
                matches++;
            }
        }
    }
    if (matches > 1) {
        return sql_error("42702", std::format("column reference \"{}\" is ambiguous", qual.empty() ? std::string(name) : std::format("{}.{}", qual, name)));
    }
    if (matches == 1) {
        const auto& rel = s.rels[size_t(found_rel)];
        rel.mark(size_t(found_col));
        if (resolutions) [[unlikely]] last_res_ = Resolution{.kind = Resolution::K::column, .col = found_col, .level = s.query, .range = rel.ref};
        if (!rel.exprs.empty()) return rel.exprs[size_t(found_col)];
        return colref(rel.offset + found_col, rel.types[size_t(found_col)], rel.alias + "." + name);
    }
    if (name == "tableoid") {
        // PostgreSQL's system column: the OID of the relation a row is in.
        int hit = -1, n = 0;
        for (size_t r = 0; r < s.rels.size(); r++) {
            const auto& rel = s.rels[r];
            if ((rel.table_oid || !rel.ext_key.empty()) && (qual.empty() || qual_matches(rel, qual))) {
                if (n++ == 0) hit = int(r);
            }
        }
        if (n > 1 && qual.empty()) return sql_error("42702", "column reference \"tableoid\" is ambiguous");
        if (n >= 1) {
            const auto& rel = s.rels[size_t(hit)];
            if (resolutions) [[unlikely]] last_res_ = Resolution{.kind = Resolution::K::column, .col = -2, .level = s.query, .range = rel.ref};   // tableoid
            uint32_t oid = rel.table_oid;
            if (!oid) {
                for (const auto& r: relation_refs(st_)) {
                    if (rel_key(r.schema, r.name) == rel.ext_key) oid = uint32_t(r.oid);
                }
            }
            // P1b: a partitioned table's row is in its leaf partition.
            // (P1c1: a partition written to, its row's columns the view's
            // expressions over the table's.)
            if (auto rid = oid ? st_.catalog().rid_of_pg_oid(oid) : std::nullopt; rid) {
                LOGOS_TRY(auto tree, partition_tree(st_, *rid));
                const bool in = tree && (rel.exprs.empty() ? tree->nodes.contains(*rid) : tree->nodes.contains(*rid) || tree->parent.contains(*rid));
                if (in) {
                    auto root = st_.catalog().table(tree->root->key);
                    if (root && root->cols.size() == rel.cols.size() && (rel.exprs.empty() || rel.exprs.size() == rel.cols.size())) {
                        std::vector<SExpr> args{constant(Value::of_int(TypeId::oid, oid), SqlType{TypeId::oid}),
                                                constant(Value::of_int(TypeId::int4, 3), SqlType{TypeId::int4})};
                        for (size_t c = 0; c < rel.cols.size(); c++) {
                            rel.mark(c);
                            args.push_back(rel.exprs.empty() ? colref(rel.offset + int(c), rel.types[c], rel.alias + "." + rel.cols[c]) : rel.exprs[c]);
                        }
                        return call(Fn::partition_info, SqlType{TypeId::oid}, std::move(args));
                    }
                }
            }
            return constant(Value::of_int(TypeId::oid, oid), SqlType{TypeId::oid});
        }
    }
    if (!qual.empty() && qual_seen) {
        return sql_error("42703", std::format("column {}.{} does not exist", qual, name));
    }
    if (qual.empty()) {
        // PostgreSQL's whole-row reference: a FROM item's name not a column's is
        // its row, a record of its columns by their names.
        for (size_t ri = 0; ri < s.rels.size(); ri++) {
            const auto& rel = s.rels[ri];
            if (!qual_matches(rel, name)) continue;
            if (resolutions) [[unlikely]] last_res_ = Resolution{.kind = Resolution::K::column, .col = -1, .level = s.query, .range = rel.ref};   // its whole row
            if (rel.scalar) {
                rel.mark(0);
                return colref(rel.offset, rel.types[0], rel.alias + "." + rel.cols[0]);
            }
            std::vector<RecordField> fields;
            std::vector<SExpr> xs;
            // Every column of its own, a USING copy hidden from bare names too.
            // (Not what run_merge adds: its marks that a side has a row tell a
            // null-extended one.)
            int present = -1;
            for (size_t c = 0; c < rel.cols.size(); c++) {
                if (rel.cols[c].starts_with('\x01')) {
                    if (rel.cols[c] == "\x01sp" || rel.cols[c] == "\x01tp") present = int(c);
                    continue;
                }
                rel.mark(c);
                fields.push_back(RecordField{rel.own.empty() ? rel.cols[c] : rel.own[c], rel.types[c]});
                xs.push_back(rel.exprs.empty() ? colref(rel.offset + int(c), rel.types[c], rel.alias + "." + rel.cols[c]) : rel.exprs[c]);
            }
            const SqlType rt{TypeId::record, record_shape(fields)};
            auto rec = call(Fn::record_ctor, rt, std::move(xs));
            if (!rel.nullable && present < 0) return rec;
            // A null-extended row's is NULL (PostgreSQL's): its NOT NULL column
            // null, or with none every column null (F76: a table's own row of
            // nulls reads NULL there too).
            auto test = mk(BK::is_null, SqlType{TypeId::boolean});
            if (present >= 0 || !rel.not_null.empty()) {
                const int c = present >= 0 ? present : rel.not_null[0];
                test->set_args({colref(rel.offset + c, rel.types[size_t(c)], rel.alias + "." + rel.cols[size_t(c)])});
            }
            else {
                test->set_args({rec});
            }
            set_key(*test);
            auto c = mk(BK::case_, rt);
            c->set_args({test, constant(Value::null_of(TypeId::record), rt)});
            c->set_else(rec);
            set_key(*c);
            return c;
        }
    }
    if (s.parent) {
        auto r = resolve(qual, name, *s.parent, pos);
        if (!r) {
            return r;
        }
        if ((*r)->get_kind() == BK::param) return r;   // a function's parameter: no row's
        return from_around(*r, s);
    }
    // A function body's parameter by its name (after the columns).
    if (const ParamScope* ps = st_.catalog().param_scope) {
        if (auto f = ps->find(qual, name)) {
            const size_t i = size_t(f->first);
            if (params_.size() <= i) params_.resize(i + 1);
            if (params_[i].id == TypeId::unknown) params_[i] = f->second;
            auto p = mk(BK::param, params_[i]);
            p->set_index(int(i));
            set_key(*p);
            if (resolutions) [[unlikely]] last_res_ = Resolution{.kind = Resolution::K::param, .col = int(i)};
            return p;
        }
        // A composite parameter's field: r.a (PostgreSQL's sql_fn_post_column_ref).
        if (!qual.empty()) {
            if (auto f = ps->find("", qual); f && f->second.id == TypeId::record) {
                const size_t i = size_t(f->first);
                if (params_.size() <= i) params_.resize(i + 1);
                if (params_[i].id == TypeId::unknown) params_[i] = f->second;
                auto p = mk(BK::param, params_[i]);
                p->set_index(int(i));
                set_key(*p);
                const auto fields = record_shape_fields(p->get_type().mod);
                for (size_t j = 0; j < fields.size(); j++) {
                    if (fields[j].name == name) {
                        if (resolutions) [[unlikely]] last_res_ = Resolution{.kind = Resolution::K::param, .col = int(i), .rid = j + 1, .shape = p->get_type().mod};   // its field j
                        auto r = call(Fn::record_field, fields[j].type,
                                      {p, constant(Value::of_int(TypeId::int4, int64_t(j)), SqlType{TypeId::int4})});
                        r->set_name(std::string(name));
                        return r;
                    }
                }
                // PL/pgSQL's record variable (plpgsql_post_column_ref): its errors.
                if (!ps->vars.empty()) {
                    // Not placed: PostgreSQL's come from the variable's evaluation.
                    if (fields.empty()) {
                        return Unexpected(unplaced(sql_error_detail("55000", std::format("record \"{}\" is not assigned yet", qual),
                                                                    "The tuple structure of a not-yet-assigned record is indeterminate.").error()));
                    }
                    return Unexpected(unplaced(sql_error("42703", std::format("record \"{}\" has no field \"{}\"", qual, name)).error()));
                }
            }
        }
    }
    if (!qual.empty()) return missing_rte(qual, s);
    return sql_error("42703", std::format("column \"{}\" does not exist", name));
}

SExpr Binder::from_around(const SExpr& e, Scope& s)
{
    auto& corr = *s.corr;
    size_t idx = 0;
    while (idx < corr.size() && !same_node(*corr[idx], *e)) idx++;
    if (idx == corr.size()) corr.push_back(e);
    auto o = mk(BK::outer, e->get_type());
    o->set_index(int(idx));
    o->set_name(e->get_name());
    set_key(*o);
    return o;
}

void Binder::note_target(const std::string& name, const std::string& alias, std::string key)
{
    SeenRel x;
    x.ref = alias.empty() ? name : alias;
    x.aliased = !alias.empty();
    x.key = std::move(key);
    x.target = true;
    x.depth = depth_;
    seen_.push_back(std::move(x));
}

// PostgreSQL's errorMissingRTE (and check_lateral_ref_ok's for a DML
// target): a qualifier that names no visible FROM item, but one of the levels
// has an item of that name or of the relation the name finds.
Unexpected Binder::missing_rte(std::string_view qual, const Scope& s) const
{
    const std::string rel_key = qual.find('.') == std::string::npos ? st_.catalog().resolve("", qual) : std::string{};
    const SeenRel* hit = nullptr;
    for (int d = depth_; d >= 0 && !hit; d--) {
        for (const auto& x: seen_) {
            if (x.depth == d && (x.ref == qual || (!rel_key.empty() && x.key == rel_key))) {
                hit = &x;
                break;
            }
        }
    }
    const std::string m = std::format("invalid reference to FROM-clause entry for table \"{}\"", qual);
    if (!hit) return sql_error("42P01", std::format("missing FROM-clause entry for table \"{}\"", qual));
    if (hit->aliased && hit->ref != qual) {
        for (const Scope* p = &s; p; p = p->parent) {
            for (const auto& r: p->rels) {
                if (r.alias == hit->ref) {
                    return sql_error_detail_hint("42P01", m, "", std::format("Perhaps you meant to reference the table alias \"{}\".", hit->ref));
                }
            }
        }
    }
    const std::string there = std::format("There is an entry for table \"{}\", but it cannot be referenced from this part of the query.", hit->ref);
    if (hit->target && lateral_) {
        return sql_error_detail_hint("42P10", std::format("invalid reference to FROM-clause entry for table \"{}\"", hit->ref), "", there);
    }
    const bool lateral_hint = !hit->target && !from_sub_.empty() && hit->depth == from_sub_.back() && depth_ == hit->depth + 1;
    return sql_error_detail_hint("42P01", m, there, lateral_hint ? "To reference that table, you must mark this subquery with LATERAL." : "");
}

Expected<ExprRef> Binder::row_stars(ExprRef row, Scope& s)
{
    if (std::ranges::none_of(row.args(), [](ExprRef a) { return a.kind() == EK::column && a.star(); })) return row;
    std::vector<ExprRef> args;
    for (ExprRef a: row.args()) {
        if (!(a.kind() == EK::column && a.star())) {
            args.push_back(a);
            continue;
        }
        LOGOS_TRY(auto x, expr(a, s));
        if (x->get_type().id != TypeId::record || x->get_type().mod < 0) {
            args.push_back(a);
            continue;
        }
        for (const auto& f: record_shape_fields(x->get_type().mod)) args.push_back(made_.field(made_.copy(a), f.name, a.pos()));
    }
    return made_.with_args(row, args);
}

// As resolve finds a bare name: a PL/pgSQL variable before a column, then level by level its
// columns, then its rows.
bool Binder::names_row(ExprRef e, const Scope& s) const
{
    if (e.kind() != EK::column || !e.qual().empty()) return false;
    const std::string_view name = e.text();
    if (const ParamScope* ps = st_.catalog().param_scope; ps && ps->conflict != 'c' && !ps->vars.empty() && ps->find("", name)) return false;
    for (const Scope* at = &s; at; at = at->parent) {
        for (const auto& rel: at->rels) {
            for (size_t c = 0; c < rel.cols.size(); c++) {
                if (rel.cols[c] == name && !rel.hidden[c]) return false;
            }
        }
        for (const auto& rel: at->rels) {
            if (qual_matches(rel, name)) return !rel.scalar;
        }
    }
    return false;
}

Expected<SExpr> Binder::column(ExprRef e, Scope& s)
{
    // x.*: x's whole row (a FROM item's, a record variable's).
    if (e.star()) {
        auto r = resolve("", e.text(), s, e.pos());
        if (r && (*r)->get_type().id != TypeId::record && !(*r)->get_name().empty() && (*r)->get_kind() == BK::column) {
            return missing_rte(e.text(), s);
        }
        if (!r && sqlstate(r.error()) == "42703") return missing_rte(e.text(), s);
        if (r) resolved(e.id(), last_res_);
        return r;
    }
    auto r = resolve(e.qual(), e.text(), s, e.pos());
    if (r) resolved(e.id(), last_res_);
    return r;
}
}   // namespace memoria::sql

