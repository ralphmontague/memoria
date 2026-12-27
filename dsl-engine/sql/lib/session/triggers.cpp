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

// The session (docs/sql-architecture-design.md, M1): triggers and their statements (docs/sql-functions-design.md, F5).

#include "internal.hpp"
#include "../analyze/l3.hpp"

namespace memoria::sql {

namespace session_impl {

// ---- F5: triggers

bool TriggerFire::applies(const Trigger& tr, char timing, bool row) const
{
    if (!tr.fires(replica) || tr.timing != timing || tr.row != row || !(tr.events & ev)) return false;
    if (row && t.part_spec) return false;   // P1c3: its leaves' clones fire (PartFire)
    // UPDATE OF: SET names one of its columns (PostgreSQL's modifiedCols).
    if (ev == TrigUpdate && !tr.update_cols.empty()) {
        for (int16_t a: tr.update_cols) {
            const int c = column_at(t, a);
            if (c >= 0 && std::ranges::find(set_cols, c) != set_cols.end()) return true;
        }
        return false;
    }
    return true;
}

bool TriggerFire::any(char timing, bool row) const
{
    for (const auto& tr: t.triggers) {
        if (applies(tr, timing, row)) return true;
    }
    return false;
}

Value TriggerFire::record(const Row& r)
{
    return Value::of_text(TypeId::record, ctx.pool.keep(make_record(r)));
}

Expected<Row> TriggerFire::row_of(const Trigger& tr, const Function& f, const Value& v)
{
    (void)tr;
    if (v.type != TypeId::record) {
        return sql_error("42804", "cannot return non-composite value from function returning composite type");
    }
    auto fields = record_fields(v.s);
    if (fields.size() != t.cols.size()) {
        // pl_exec.c's exec_stmt_return / ExecBRInsertTriggers' check.
        // PL/pgSQL's at its exit (K-R7: its CONTEXT).
        return sql_error_fields("42804", "returned row structure does not match the structure of the triggering table",
                                std::format("Number of returned columns ({}) does not match expected column count ({}).", fields.size(), t.cols.size()),
                                "", f.language == "plpgsql" ? std::format("PL/pgSQL function {}() during function exit", f.name) : std::string());
    }
    Row r(t.cols.size());
    for (size_t c = 0; c < t.cols.size(); c++) {
        const Value& x = fields[c];
        const SqlType ct = t.cols[c].type;
        if (x.null) r[c] = Value::null_of(ct.id);
        else if (x.type == ct.id && x.type != TypeId::array && ct.mod < 0) r[c] = x;
        else {
            LOGOS_TRY(r[c], cast(x, ct, ctx.pool, true));
        }
    }
    return r;
}

Expected<std::optional<Value>> TriggerFire::call(const Trigger& tr, bool row, const Value& nw, const Value& old, Row* row_new, char when)
{
    auto& st = *p.engine->st;
    if (!shaped) {
        std::vector<RecordField> fs;
        for (const auto& c: t.cols) fs.push_back(RecordField{c.name, c.type});
        row_type = SqlType{TypeId::record, record_shape(fs)};
        schema = st.catalog().schema_name(t.schema);
        relid = st.catalog().pg_oid(t.oid);
        shaped = true;
    }
    // TG_ARGV: made once a statement.
    Value argv;
    if (auto a = std::ranges::find(argvs, &tr, &std::pair<const Trigger*, Value>::first); a != argvs.end()) argv = a->second;
    else {
        ArrayBuilder ab(TypeId::text);
        for (const auto& x: tr.args) ab.push(Value::of_text(TypeId::text, x));
        // PostgreSQL's: lower bound 0 (G12).
        ArrayShape sh = ArrayShape::linear(tr.args.size());
        if (sh.ndim) sh.lbs[0] = 0;
        ab.set_shape(sh);
        argv = std::move(ab).value(argv_pool);
        argvs.emplace_back(&tr, argv);
    }
    static constexpr std::string_view ops[] = {"", "INSERT", "DELETE", "", "UPDATE", "", "", "", "TRUNCATE"};
    TriggerCall c;
    c.name = tr.name;
    c.when = tr.timing == 'b' ? "BEFORE" : tr.timing == 'i' ? "INSTEAD OF" : "AFTER";
    c.row = row;
    c.op = ops[ev];
    c.relid = relid;
    c.table = t.name;
    c.schema = schema;
    c.args = &tr.args;
    c.argv = argv;
    c.row_type = row_type;
    c.new_ = nw;
    c.old_ = old;
    if (!tr.when.empty() && when != 's') {
        // WHEN: a PL/pgSQL expression over NEW and OLD, compiled at its first firing.
        if (!tr.when_fn->fn) {
            auto w = std::make_shared<Function>();
            w->name = tr.name;
            w->language = "plpgsql";
            w->ret = SqlType{TypeId::boolean};
            w->ret_name = "boolean";
            w->body = "BEGIN RETURN (" + tr.when + "); END";
            LOGOS_TRY_VOID(function_compile(*w));
            tr.when_fn->fn = std::move(w);
        }
        NonAtomic na(*p.engine, false);
        LOGOS_TRY(auto ok, pl_call(*p.engine, [&] { return plpgsql_trigger(*tr.when_fn->fn, c, ctx); }));
        if (ok.null || !ok.b) return std::nullopt;
    }
    if (when == 'w') return std::optional<Value>(Value::of_bool(true));
    if (tr.builtin) {
        // FTS2: tsvector_op.c's tsvector_update_trigger's checks, then its work
        // on NEW (nothing returned: the row as changed).
        if (!row) return sql_error("XX000", "tsvector_update_trigger: must be fired for row");
        if (tr.timing != 'b') return sql_error("XX000", "tsvector_update_trigger: must be fired BEFORE event");
        if (!(ev & (TrigInsert | TrigUpdate)) || !row_new) {
            return sql_error("XX000", "tsvector_update_trigger: must be fired for INSERT or UPDATE");
        }
        LOGOS_TRY_VOID(tsvector_update(tr, *row_new));
        return std::optional<Value>();
    }
    auto f = st.catalog().function(tr.fn);
    if (!f) return sql_error("XX000", std::format("trigger \"{}\": its function is gone", tr.name));
    struct Depth {
        Session* s;
        Depth(Session* s): s(s) { if (s) s->trigger_depth++; }
        ~Depth() { if (s) s->trigger_depth--; }
    } depth{ctx.session};
    NonAtomic na(*p.engine, false);
    FnSettings fs(*p.engine);
    if (f->definer || !f->config.empty()) { LOGOS_TRY_VOID(fs.enter(*f)); }
    LOGOS_TRY(auto r, pl_call(*p.engine, [&] { return plpgsql_trigger(*f, c, ctx); }));
    return std::optional<Value>(r);
}

// FTS2: tsvector_op.c's tsvector_update_trigger(_column): the tsvector column
// (TG_ARGV[0]) made of the text columns (TG_ARGV[2..]) under the configuration
// TG_ARGV[1] names (or, _column, the column of the row it names holds).
Expected<void> TriggerFire::tsvector_update(const Trigger& tr, Row& nw)
{
    if (tr.args.size() < 3) {
        return sql_error("XX000", "tsvector_update_trigger: arguments must be tsvector_field, ts_config, text_field1, ...)");
    }
    auto column = [&](const std::string& n) -> int {
        for (size_t i = 0; i < t.cols.size(); i++) {
            if (t.cols[i].name == n) return int(i);
        }
        return -1;
    };
    const int tcol = column(tr.args[0]);
    if (tcol < 0) return sql_error("42703", std::format("tsvector column \"{}\" does not exist", tr.args[0]));
    if (t.cols[size_t(tcol)].type.id != TypeId::tsvector) {
        return sql_error("42804", std::format("column \"{}\" is not of tsvector type", tr.args[0]));
    }
    uint32_t cfg = 0;
    if (tr.builtin == 2) {
        const int c = column(tr.args[1]);
        if (c < 0) return sql_error("42703", std::format("configuration column \"{}\" does not exist", tr.args[1]));
        const TypeId ct = t.cols[size_t(c)].type.id;
        // IsBinaryCoercible(type, regconfig): oid (regconfig is no column's type here).
        if (ct != TypeId::oid && ct != TypeId::regconfig) {
            return sql_error("42804", std::format("column \"{}\" is not of regconfig type", tr.args[1]));
        }
        const Value& v = nw[size_t(c)];
        if (v.null) return sql_error("22004", std::format("configuration column \"{}\" must not be null", tr.args[1]));
        cfg = ct == TypeId::oid ? uint32_t(v.i) : reg_oid(v.s);
    }
    else {
        LOGOS_TRY(cfg, tsearch::trigger_config(tr.args[1], ctx.st ? &ctx.st->catalog().ts() : nullptr));
    }
    bool update_needed = ev == TrigInsert;
    std::vector<std::string_view> texts;
    for (size_t i = 2; i < tr.args.size(); i++) {
        const int c = column(tr.args[i]);
        if (c < 0) return sql_error("42703", std::format("column \"{}\" does not exist", tr.args[i]));
        const TypeId ct = t.cols[size_t(c)].type.id;
        if (ct != TypeId::text && ct != TypeId::varchar) {
            return sql_error("42804", std::format("column \"{}\" is not of a character type", tr.args[i]));
        }
        if (std::ranges::find(set_cols, c) != set_cols.end()) update_needed = true;
        if (!nw[size_t(c)].null) texts.push_back(nw[size_t(c)].s);
    }
    if (!update_needed) return {};
    LOGOS_TRY(nw[size_t(tcol)], tsearch::tsvector_of_texts(cfg, texts, ctx));
    return {};
}

Expected<void> TriggerFire::statement(char timing)
{
    if (t.triggers.empty()) return {};
    for (const auto& tr: t.triggers) {
        if (!applies(tr, timing, false)) continue;
        LOGOS_TRY(auto r, call(tr, false, Value::null_of(TypeId::record), Value::null_of(TypeId::record)));
        (void)r;
    }
    return {};
}

Expected<bool> TriggerFire::before_row(const Row* old, Row* nw, char timing)
{
    bool cleared = false;
    for (const auto& tr: t.triggers) {
        if (!applies(tr, timing, true)) continue;
        if (nw && !cleared) {
            // H-R4: a BEFORE trigger's NEW has its generated columns NULL (they
            // are computed after it, ExecComputeStoredGenerated's; a value it
            // gives them is not kept).
            for (size_t i = 0; i < t.cols.size() && i < nw->size(); i++) {
                if (t.cols[i].generated) (*nw)[i] = Value::null_of(t.cols[i].type.id);
            }
            cleared = true;
        }
        const Value n = nw ? record(*nw) : Value::null_of(TypeId::record);
        const Value o = old ? record(*old) : Value::null_of(TypeId::record);
        LOGOS_TRY(auto r, call(tr, true, n, o, nw));
        if (!r) continue;
        if (r->null) return false;
        if (nw) {
            auto f = p.engine->st->catalog().function(tr.fn);
            LOGOS_TRY(*nw, row_of(tr, *f, *r));
            if (on_before) { LOGOS_TRY_VOID(on_before(tr, *nw)); }   // P1c3
        }
    }
    return true;
}

Expected<bool> TriggerFire::after_when(const Row* old, const Row* nw, std::vector<uint8_t>& mask)
{
    bool any_held = false;
    for (const auto& tr: t.triggers) {
        if (!applies(tr, 'a', true)) continue;
        bool held = true;
        if (!tr.when.empty()) {
            LOGOS_TRY(auto r, call(tr, true, nw ? record(*nw) : Value::null_of(TypeId::record), old ? record(*old) : Value::null_of(TypeId::record), nullptr, 'w'));
            held = r.has_value();
        }
        mask.push_back(held);
        any_held |= held;
    }
    return any_held;
}

Expected<void> TriggerFire::after_row(const Row* old, const Row* nw, const uint8_t* mask)
{
    size_t k = 0;
    for (const auto& tr: t.triggers) {
        if (!applies(tr, 'a', true)) continue;
        if (!mask[k++]) continue;
        LOGOS_TRY(auto r, call(tr, true, nw ? record(*nw) : Value::null_of(TypeId::record), old ? record(*old) : Value::null_of(TypeId::record), nullptr, 's'));
        (void)r;
    }
    return {};
}

PartFire::PartFire(Prepared& p, Ctx& ctx, const Table& t, std::vector<int> set_cols)
    : p(p), ctx(ctx), t(t), set_cols(std::move(set_cols)), olds(types_of(t)), news(types_of(t))
{
}

Expected<void> PartFire::init(uint8_t evs)
{
    auto& st = *p.engine->st;
    LOGOS_TRY(tree, partition_tree(st, t.oid));
    if (!tree) return {};
    size_t first = 0, last = tree->leaves.size();
    if (auto sp = tree->spans.find(t.oid); sp != tree->spans.end()) std::tie(first, last) = sp->second;
    for (size_t i = first; i < last; i++) {
        const uint64_t oid = tree->leaves[i];
        auto r = tree->rels.find(oid);
        if (r == tree->rels.end() || !r->second.table || r->second.table->triggers.empty()) continue;
        Leaf& lf = leaves[oid];
        lf.table = r->second.table;
        if (!tree->orders.empty()) {
            lf.to = col_map(*tree, t.oid, oid);
            lf.from = col_map(*tree, oid, t.oid);
        }
        {
            auto inv = tree->inverse.find(oid);
            for (const auto& [n, node]: tree->nodes) {
                for (const auto& k: node->keys) {
                    if (k.col < 0) { lf.key_expr = true; continue; }
                    const int c = inv == tree->inverse.end() ? k.col : size_t(k.col) < inv->second.size() ? inv->second[size_t(k.col)] : -1;
                    if (c >= 0 && std::ranges::find(lf.key_cols, c) == lf.key_cols.end()) lf.key_cols.push_back(c);
                }
            }
        }
        for (uint8_t ev: {uint8_t(TrigInsert), uint8_t(TrigUpdate), uint8_t(TrigDelete)}) {
            if (!(evs & ev)) continue;
            std::vector<int> cols;
            if (ev == TrigUpdate) {
                for (int c: set_cols) {
                    const int lc = column_at(*lf.table, attnum_of(t, size_t(c)));
                    if (lc >= 0) cols.push_back(lc);
                }
            }
            auto f = std::make_unique<TriggerFire>(p, ctx, *lf.table, ev, std::move(cols));
            has[0][slot(ev)] |= f->any('b', true);
            has[1][slot(ev)] |= f->any('a', true);
            if (ev == TrigInsert) {
                // ExecBRInsertTriggers: a clone's row out of its leaf 0A000.
                const Table* lt = lf.table.get();
                Leaf* lp = &lf;   // (an unordered_map's node: it stays)
                f->on_before = [&st, lt, lp, this](const Trigger& tr, const Row& row) -> Expected<void> {
                    if (tr.parent.empty()) return {};
                    if (!lp->key_expr) {
                        bool moved = false;
                        for (size_t i = 0; i < lp->key_cols.size() && !moved; i++) {
                            const size_t c = size_t(lp->key_cols[i]);
                            moved = c < row.size() && !same(row[c], lp->key_vals[i]);
                        }
                        if (!moved) return {};
                    }
                    auto r = row_route(st, *lt, row, ctx);
                    if (r && r->table && r->table->oid == lt->oid) return {};
                    return sql_error_detail("0A000", "moving row to another partition during a BEFORE FOR EACH ROW trigger is not supported",
                                            std::format("Before executing trigger \"{}\", the row was to be in partition \"{}.{}\".", tr.name,
                                                        st.catalog().schema_name(lt->schema), lt->name));
                };
            }
            lf.fires[slot(ev)] = std::move(f);
        }
    }
    return {};
}

Expected<bool> PartFire::before_row(uint64_t leaf, uint8_t ev, const Row* old, Row* nw)
{
    auto it = leaves.find(leaf);
    if (it == leaves.end() || !it->second.fires[slot(ev)]) return true;
    Leaf& lf = *&it->second;
    TriggerFire& f = *lf.fires[slot(ev)];
    auto keep_keys = [&](const Row& r) {
        if (ev != TrigInsert || lf.key_expr) return;
        lf.key_vals.resize(lf.key_cols.size());
        for (size_t i = 0; i < lf.key_cols.size(); i++) {
            const size_t c = size_t(lf.key_cols[i]);
            lf.key_vals[i] = c < r.size() ? r[c] : Value{};
        }
    };
    if (lf.to.same()) {
        if (nw) keep_keys(*nw);
        return f.before_row(old, nw);
    }
    Row lo, ln;
    if (old) lf.to.apply(*old, lo);
    if (nw) {
        lf.to.apply(*nw, ln);
        keep_keys(ln);
    }
    LOGOS_TRY(bool go, f.before_row(old ? &lo : nullptr, nw ? &ln : nullptr));
    if (go && nw) lf.from.apply(ln, *nw);
    return go;
}

bool PartFire::keys_kept(uint64_t leaf, const Row& nw) const
{
    auto it = leaves.find(leaf);
    if (it == leaves.end()) return true;   // (no triggers: the row as routed)
    const Leaf& lf = it->second;
    if (lf.key_expr || lf.key_vals.size() != lf.key_cols.size()) return false;
    for (size_t i = 0; i < lf.key_cols.size(); i++) {
        // key_cols are the leaf's positions: t's by `to` (the leaf's column i is t's to.at[i]).
        const size_t lc = size_t(lf.key_cols[i]);
        const int c = lf.to.same() ? int(lc) : lc < lf.to.at.size() ? lf.to.at[lc] : -1;
        if (c < 0 || size_t(c) >= nw.size() || !same(nw[size_t(c)], lf.key_vals[i])) return false;
    }
    return true;
}

Expected<void> PartFire::after_inserted(const Rows& rows, const std::vector<uint32_t>& tags)
{
    if (!any('a', TrigInsert) || tags.size() != rows.size()) return {};
    // The WHENs of every row first (queued), then the triggers; the rows
    // read from the statement's, not kept again.
    Row r(t.cols.size()), lr;
    std::vector<uint32_t> at(rows.size(), UINT32_MAX);   // a row's mask in masks; none: nothing fires
    for (size_t i = 0; i < rows.size(); i++) {
        auto it = leaves.find(leaf_of_tag(tags[i]));
        if (it == leaves.end() || !it->second.fires[0] || !it->second.fires[0]->any('a', true)) continue;
        Leaf& lf = it->second;
        rows.decode(i, r);
        const Row* pr = &r;
        if (!lf.to.same()) {
            lf.to.apply(r, lr);
            pr = &lr;
        }
        const uint32_t m = uint32_t(masks.size());
        LOGOS_TRY(bool held, lf.fires[0]->after_when(nullptr, pr, masks));
        if (held) at[i] = m;
        else masks.resize(m);
    }
    for (size_t i = 0; i < rows.size(); i++) {
        if (at[i] == UINT32_MAX) continue;
        Leaf& lf = leaves.at(leaf_of_tag(tags[i]));
        rows.decode(i, r);
        const Row* pr = &r;
        if (!lf.to.same()) {
            lf.to.apply(r, lr);
            pr = &lr;
        }
        LOGOS_TRY_VOID(lf.fires[0]->after_row(nullptr, pr, masks.data() + at[i]));
    }
    masks.clear();
    return {};
}

Expected<void> PartFire::after_row(uint64_t leaf, uint8_t ev, const Row* old, const Row* nw)
{
    auto it = leaves.find(leaf);
    if (it == leaves.end() || !it->second.fires[slot(ev)] || !it->second.fires[slot(ev)]->any('a', true)) return {};
    Leaf& lf = it->second;
    Event e{leaf, ev, UINT32_MAX, UINT32_MAX, uint32_t(masks.size())};
    // The WHENs now, over the leaf's rows (AfterTriggerSaveEvent).
    bool held;
    if (lf.to.same()) {
        LOGOS_TRY(held, lf.fires[slot(ev)]->after_when(old, nw, masks));
    }
    else {
        Row lo, ln;
        if (old) lf.to.apply(*old, lo);
        if (nw) lf.to.apply(*nw, ln);
        LOGOS_TRY(held, lf.fires[slot(ev)]->after_when(old ? &lo : nullptr, nw ? &ln : nullptr, masks));
    }
    if (!held) {
        masks.resize(e.mask);
        return {};
    }
    if (old) { LOGOS_TRY(e.o, olds.append(*old)); }
    if (nw) { LOGOS_TRY(e.n, news.append(*nw)); }
    events.push_back(e);
    return {};
}

Expected<void> PartFire::fire_after()
{
    Row o(t.cols.size()), n(t.cols.size()), lo, ln;
    for (const auto& e: events) {
        Leaf& lf = leaves.at(e.leaf);
        if (e.o != UINT32_MAX) olds.decode(e.o, o);
        if (e.n != UINT32_MAX) news.decode(e.n, n);
        const Row* po = e.o != UINT32_MAX ? &o : nullptr;
        const Row* pn = e.n != UINT32_MAX ? &n : nullptr;
        if (!lf.to.same()) {
            if (po) { lf.to.apply(o, lo); po = &lo; }
            if (pn) { lf.to.apply(n, ln); pn = &ln; }
        }
        LOGOS_TRY_VOID(lf.fires[slot(e.ev)]->after_row(po, pn, masks.data() + e.mask));
    }
    events.clear();
    masks.clear();
    return {};
}

Expected<void> TriggerFire::after_rows(const Rows* olds, const Rows* news)
{
    if (!any('a', true)) return {};
    const size_t n = olds ? olds->size() : news ? news->size() : 0;
    Row o(t.cols.size()), w(t.cols.size());
    // P1c3: the WHENs of every row first, as PostgreSQL's queue evaluates
    // them (AfterTriggerSaveEvent), then the triggers.
    std::vector<uint8_t> mask;
    const bool whens = std::ranges::any_of(t.triggers, [&](const Trigger& tr) { return !tr.when.empty() && applies(tr, 'a', true); });
    if (whens) {
        for (size_t i = 0; i < n; i++) {
            if (olds) olds->decode(i, o);
            if (news) news->decode(i, w);
            LOGOS_TRY(bool held, after_when(olds ? &o : nullptr, news ? &w : nullptr, mask));
            (void)held;
        }
    }
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (olds) olds->decode(i, o);
        if (news) news->decode(i, w);
        for (const auto& tr: t.triggers) {
            if (!applies(tr, 'a', true)) continue;
            if (whens && !mask[k++]) continue;
            LOGOS_TRY(auto r, call(tr, true, news ? record(w) : Value::null_of(TypeId::record),
                                   olds ? record(o) : Value::null_of(TypeId::record), nullptr, 's'));
            (void)r;
        }
    }
    return {};
}

void TriggerFireFree::operator()(TriggerFire* f) const
{
    delete f;
}

ActionFire action_fire(Prepared& p, Ctx& ctx, const Table& t, bool update, std::vector<int> set_cols)
{
    return ActionFire(new TriggerFire(p, ctx, t, update ? TrigUpdate : TrigDelete, std::move(set_cols)));
}

bool action_fire_rows(const TriggerFire& f, char timing)
{
    return f.any(timing, true);
}

Expected<void> action_fire_statement(TriggerFire& f, char timing)
{
    return f.statement(timing);
}

Expected<bool> action_fire_before(TriggerFire& f, const Row& old, Row* nw)
{
    return f.before_row(&old, nw);
}

Expected<void> action_fire_after(TriggerFire& f, const Rows& olds, const Rows* news)
{
    return f.after_rows(&olds, news);
}

// PB1: a call's column definition list against the body's last statement
// (check_sql_fn_retval as the function is planned for the call).
Expected<void> sql_call_result_check(const Function& f, const FnBody& body, const Prepared* last)
{
    std::vector<SqlType> out;
    bool rows = false;
    if (last) {
        const SK k = last->stmt->kind;
        rows = k == SK::select || ((k == SK::insert || k == SK::update || k == SK::delete_ || k == SK::merge) && !DmlRef(*last->stmt).returning().empty());
        if (rows) out = last->types;
    }
    for (auto& t: out) {
        if (t.id == TypeId::unknown) t = SqlType{TypeId::text};
    }
    const bool whole = rows && out.size() == 1 && out[0].id == TypeId::record;
    const int32_t shape = whole ? out[0].mod : -1;
    auto r = sql_result_check(f, rows, std::move(out));
    if (!r) {
        // Its CONTEXT: the statement's number (functions.c's sql_exec_error_callback).
        Error& err = r.error();
        return sql_error_fields(sqlstate(err), sql_message(err), sql_detail(err), sql_hint(err),
                                std::format("SQL function \"{}\" statement {}", f.name, body.stmts.size()));
    }
    if (whole && !last->rows.empty()) {
        // A whole row's fields against the list (ExecMakeTableFunctionResult's
        // tupledesc_match, of a row returned).
        std::vector<RecordField> want;
        for (const auto& [n, t]: f.cols) want.push_back(RecordField{n, t});
        const Value v = last->rows.cell(0, 0);
        std::vector<RecordField> got;
        if (!record_shape_fields(shape).empty() || v.null) {
            const auto fs = record_shape_fields(shape);
            got.assign(fs.begin(), fs.end());
        }
        else {
            got = record_value_fields(record_fields(v.s), shape);
        }
        if (!got.empty()) { LOGOS_TRY_VOID(row_shape_matched(got, want)); }
    }
    return r;
}

Expected<std::vector<std::vector<Value>>> call_user_function_rows(Engine& e, const Function& f, std::span<const Value> args, Ctx& ctx)
{
    NonAtomic na(e, false);
    if (f.trigger) return not_as_trigger(f);
    FnSettings fs(e);
    if (f.definer || !f.config.empty()) { LOGOS_TRY_VOID(fs.enter(f)); }
    if (f.language == "plpgsql") return pl_call(e, [&] { return plpgsql_call_rows(f, args, ctx); });
    if (f.language == "reeve") return pl_call(e, [&] { return reeve::call_function_rows(f, args, ctx); });
    if (f.language == "c" || f.language == "internal") return pl_call(e, [&] { return native_call_rows(f, args, ctx); });
    if (f.language != "sql") return sql_error("0A000", std::format("functions in language \"{}\" are not supported yet", f.language));
    LOGOS_TRY(auto run, run_fn_body(e, f, args, ctx, false));
    Prepared* last = run.second;
    if (f.col_defs) [[unlikely]] { LOGOS_TRY_VOID(sql_call_result_check(f, *run.first, last)); }
    std::vector<std::vector<Value>> out;
    if (!last || f.ret_void) return out;
    const Rows& rows = last->rows;
    for (size_t i = 0; i < rows.size(); i++) {
        std::vector<Value> row;
        if (f.ret.id == TypeId::record && !f.cols.empty()) {
            LOGOS_TRY(auto r, fn_row_value(f, rows, i, ctx.pool));   // a whole row's fields too (G3c)
            if (r.null) {
                for (const auto& c: f.cols) row.push_back(Value::null_of(c.second.id));
            }
            else {
                row = record_fields(r.s);
            }
        }
        else if (anonymous_record(f)) [[unlikely]] {
            LOGOS_TRY(auto r, fn_row_value(f, rows, i, ctx.pool));
            row.push_back(r);
        }
        else {
            LOGOS_TRY(auto x, fn_result_value(rows.cell(i, 0), f.ret, ctx.pool));
            row.push_back(x);
        }
        out.push_back(std::move(row));
    }
    return out;
}

// An assignment's cast from `from` to `to` exists (check_sql_fn_retval's).
bool fn_assignable(SqlType from, SqlType to)
{
    if (from.id == TypeId::unknown || implicit_cast(from, to)) return true;
    if (is_numeric_category(from.id) && is_numeric_category(to.id)) return true;
    if (is_string(to.id)) return true;
    return false;
}

bool check_bodies(const Engine& e)
{
    auto it = e.settings.find("check_function_bodies");
    return it == e.settings.end() || it->second == "on" || it->second == "true";
}

// A body's offset (0-based, of the parsed text) as one of the CREATE's text:
// past the quote and the doubled quotes of an AS string.
uint32_t body_offset(const Stmt& create, const Function& f, int shift, uint32_t off)
{
    const FnDef d = RoutineRef(create).fn();   // B5e2
    const uint32_t at = off >= uint32_t(shift) ? off - uint32_t(shift) : 0;
    if (f.body_kind == 'r') return uint32_t(d.return_pos) + at;
    if (f.body_kind == 'a') return uint32_t(d.atomic_pos) + at;
    const size_t rel = size_t(d.body_pos) >= size_t(create.pos) ? size_t(d.body_pos) - size_t(create.pos) : 0;
    std::string_view raw = rel < create.text.size() ? std::string_view(create.text).substr(rel) : std::string_view();
    if (raw.starts_with('$')) {
        const size_t tag = raw.find('$', 1);
        return uint32_t(d.body_pos) + uint32_t(tag == std::string_view::npos ? 0 : tag + 1) + at;
    }
    // '...': a quote doubled is one character of the body.
    size_t i = 1, k = 0;
    while (i < raw.size() && k < at) {
        if (raw[i] == '\'' && i + 1 < raw.size() && raw[i + 1] == '\'') i++;
        i++;
        k++;
    }
    return uint32_t(d.body_pos) + uint32_t(i);
}

Expected<void> check_sql_body(Engine& e, const Function& f, const Stmt& create)
{
    auto& st = *e.st;
    int shift = 0;
    auto placed = [&](Error&& err) -> Unexpected {
        const int at = sql_position(err);
        if (at <= 0) return Unexpected(std::move(err));
        return Unexpected(repositioned(std::move(err), body_offset(create, f, shift, uint32_t(at - 1))));
    };
    auto made = make_fn_body(e, f, false);
    if (!made) {
        // A parse error's place: fn_statements' shift.
        shift = f.body_kind == 'r' ? 7 : f.body_kind == 'a' ? 44 : 0;
        Error err = std::move(made.error());
        if (sql_position(err) > 0) return placed(std::move(err));
        // Not of a place: functions.c's context.
        const std::string line = std::format("SQL function \"{}\"", f.name);
        auto c = sql_context(err);
        return sql_error_fields(sqlstate(err), sql_message(err), sql_detail(err), sql_hint(err), c.empty() ? line : c + "\n" + line);
    }
    auto body = std::move(*made);
    // F7: a polymorphic function's statements are parsed only (fmgr_sql_validator's):
    // their types are a call's.
    if (f.polymorphic()) return {};
    shift = body->shift;
    const ParamScope* saved = st.catalog().param_scope;
    st.catalog().param_scope = &body->scope;
    struct Restore {
        Storage& st;
        const ParamScope* saved;
        ~Restore() { st.catalog().param_scope = saved; }
    } restore{st, saved};
    std::vector<SqlType> out;
    bool rows = false;
    for (auto& pp: body->stmts) {
        auto& p = *pp;
        const SK k = p.stmt->kind;
        if (k == SK::select) {
            auto r = bind(p);
            if (!r) return placed(std::move(r.error()));
            out = p.types;
            rows = true;
        }
        else if (k == SK::insert || k == SK::update || k == SK::delete_ || k == SK::merge) {
            Ctx ctx{&st, p.run_pool, p.params, {}, {}, {}};
            p.params.assign(p.declared.size(), Value{});
            for (size_t i = 0; i < p.declared.size(); i++) p.params[i] = Value::null_of(p.declared[i].id);
            p.param_types = p.declared;
            p.describing = true;
            auto r = run_dml(p, ctx);
            p.describing = false;
            p.plan_pool.clear();
            if (!r) return placed(std::move(r.error()));
            rows = !DmlRef(*p.stmt).returning().empty();
            out = rows ? p.types : std::vector<SqlType>{};
        }
        else {
            // A utility statement: not checked (PostgreSQL's checks it as it runs).
            rows = false;
            out.clear();
        }
    }
    return sql_result_check(f, rows, std::move(out));
}

// M3 Q5 (docs/sql-stored-queries-design.md): an SQL-standard body's tree, its
// statements bound each with a record, the function's parameters in scope. Null: a body
// the tree does not hold (a quoted one, a write, a polymorphic function's, a part L3
// does not hold), or one that does not bind (check_function_bodies off: as before).
Expected<std::shared_ptr<const logos::writ::WritCtr>> body_tree(Engine& e, const Function& f)
{
    using Tree = std::shared_ptr<const logos::writ::WritCtr>;
    if ((f.body_kind != 'r' && f.body_kind != 'a') || f.polymorphic()) return Tree{};
    auto& st = *e.st;
    auto made = make_fn_body(e, f, false);
    if (!made) return Tree{};
    auto body = std::move(*made);
    for (const auto& pp: body->stmts) {
        const Stmt& s = *pp->stmt;
        if (s.kind != SK::select || !statement_query(s)) return Tree{};
        if (std::ranges::any_of(QueryRef(statement_query(s)).with(), [](const CteRef c) { return c.modifies(); })) return Tree{};
    }
    const ParamScope* saved = st.catalog().param_scope;
    st.catalog().param_scope = &body->scope;
    struct Restore {
        Storage& st;
        const ParamScope* saved;
        ~Restore() { st.catalog().param_scope = saved; }
    } restore{st, saved};
    std::vector<Resolutions> recs(body->stmts.size());
    std::vector<l3::BodyStatement> stmts;
    for (size_t i = 0; i < body->stmts.size(); i++) {
        auto& p = *body->stmts[i];
        p.resolutions = &recs[i];
        auto r = bind(p);
        p.resolutions = nullptr;
        if (!r) {
            if (sqlstate(r.error()) == "XX000") return Unexpected(std::move(r.error()));
            return Tree{};
        }
        stmts.push_back({*statement_query(*p.stmt), &recs[i]});
    }
    const auto path = st.catalog().search_schema_oids();   // S8
    auto doc = l3::func_body_of(stmts, st.catalog().cat(), &path);
    if (!doc) {
        if (sqlstate(doc.error()) == "XX000") return Unexpected(std::move(doc.error()));
        return Tree{};
    }
    if (Binder::check_resolutions.load(std::memory_order_relaxed)) [[unlikely]] {
        // The law: the body printed from the tree parses as as many queries.
        l3::Scope sc;
        sc.cat = &st.catalog().cat();
        LOGOS_TRY(auto back, l3::func_body_l2(*doc, sc));   // B6e2
        LOGOS_TRY(auto text, body_sql(f.body_kind, back));
        Function g = f;
        g.body = text;
        int shift = 0;
        auto again = fn_statements(g, shift);
        if (!again) {
            return sql_error("XX000", std::format("M3 Q5: function {}'s body printed from its tree does not parse ({}): {}", f.name,
                                                  sql_message(again.error()), text));
        }
        if (again->size() != back.size() || std::ranges::any_of(*again, [](const StmtP& s) { return !s || s->kind != SK::select; })) {
            return sql_error("XX000", std::format("M3 Q5: function {}'s body printed from its tree is other statements: {}", f.name, text));
        }
    }
    return std::make_shared<const logos::writ::WritCtr>(std::move(*doc));
}

// check_sql_fn_retval: a body's last statement's columns `out` (`rows`: it
// returns rows) against `f`'s result; PB1's column definition list's at a call.
Expected<void> sql_result_check(const Function& f, bool rows, std::vector<SqlType> out)
{
    // An untyped literal's column is text (PostgreSQL's resolution of unknown).
    for (auto& t: out) {
        if (t.id == TypeId::unknown) t = SqlType{TypeId::text};
    }
    if (f.ret_void || (f.kind == 'p' && f.cols.empty())) return {};
    // PB1: RETURNS record without OUT parameters: any row (a call's column
    // definition list checks it, its specialization's cols).
    if (f.ret.id == TypeId::record && f.cols.empty() && !f.ret_rowtype && !record_shape_name(f.ret.mod)) {
        if (!rows) {
            return sql_error_fields("42P13", "return type mismatch in function declared to return record",
                                    "Function's final statement must be SELECT or INSERT/UPDATE/DELETE/MERGE RETURNING.", "",
                                    std::format("SQL function \"{}\"", f.name));
        }
        return {};
    }
    const std::string declared = f.ret.id == TypeId::record && !f.cols.empty() && f.ret_rowtype == 0 && f.cols.size() > 1
                                     ? std::string("record") : f.ret_name;
    const std::string context = std::format("SQL function \"{}\"", f.name);
    auto mismatch = [&](std::string detail) {
        return sql_error_fields("42P13", std::format("return type mismatch in function declared to return {}", declared), detail, "", context);
    };
    if (!rows) return mismatch("Function's final statement must be SELECT or INSERT/UPDATE/DELETE/MERGE RETURNING.");
    if (f.ret.id == TypeId::record && !f.cols.empty()) {
        // A whole row (a composite type's value of one field too, G3c; a column
        // definition list's always: the result is record, check_sql_stmt_retval's
        // IsBinaryCoercible(tle_type, RECORDOID), its fields matched as it runs).
        if (out.size() == 1 && out[0].id == TypeId::record && (f.col_defs || f.cols.size() > 1 || f.cols[0].second.id != TypeId::record)) return {};
        if (out.size() > f.cols.size()) return mismatch("Final statement returns too many columns.");
        if (out.size() < f.cols.size()) return mismatch("Final statement returns too few columns.");
        for (size_t i = 0; i < out.size(); i++) {
            if (!fn_assignable(out[i], f.cols[i].second)) {
                return mismatch(std::format("Final statement returns {} instead of {} at column {}.", type_name(SqlType{out[i].id, -1, out[i].elem}),
                                            type_name(f.cols[i].second), i + 1));
            }
        }
        return {};
    }
    if (out.size() != 1) return mismatch("Final statement must return exactly one column.");
    if (!fn_assignable(out[0], f.ret)) return mismatch(std::format("Actual return type is {}.", type_name(SqlType{out[0].id, -1, out[0].elem})));
    return {};
}

RowTypeLookup row_types(Storage& st)
{
    return [&st](std::string_view schema, std::string_view name) -> std::optional<RowTypeRef> {
        const auto key = st.catalog().resolve(schema, name);
        if (key.empty()) return std::nullopt;
        auto t = st.catalog().table(key);
        if (!t) return std::nullopt;
        return RowTypeRef{t, st.catalog().schema_name(t->schema)};
    };
}

// A function named by DROP or ALTER: its definition; nullptr when none (and
// `missing` its message).
Expected<FunctionP> find_function(Storage& st, const FnRef& r, std::string_view kind, std::string& missing)
{
    std::vector<uint64_t> schemas;
    if (!r.schema.empty()) {
        auto oid = st.catalog().schema_oid(r.schema);
        if (!oid) return sql_error("3F000", std::format("schema \"{}\" does not exist", r.schema));
        schemas.push_back(*oid);
    }
    else {
        schemas = st.catalog().function_schema_oids();
    }
    const std::string shown = r.schema.empty() ? r.name : r.schema + "." + r.name;
    const char* what = kind == "procedure" ? "procedure" : kind == "routine" ? "routine" : "function";
    if (!r.has_args) {
        std::vector<FunctionP> all;
        for (uint64_t sc: schemas) {
            for (auto& f: st.catalog().functions(sc, r.name)) all.push_back(f);
            if (!all.empty()) break;
        }
        if (all.empty()) {
            missing = std::format("could not find a {} named \"{}\"", what, shown);
            return FunctionP{};
        }
        if (all.size() > 1) {
            return sql_error_detail_hint("42725", std::format("{} name \"{}\" is not unique", what, shown), "",
                                         std::format("Specify the argument list to select the {} unambiguously.", what));
        }
        return all[0];
    }
    // The arguments' types: the IN, INOUT, VARIADIC ones (OUT ones too when all are listed so).
    // (F7: a polymorphic pseudo-type by its code.)
    struct Want {
        SqlType type;
        uint64_t rowtype{};
        uint64_t domain{};   // H-R3: a domain is a type of its own (f(pos) is not f(int))
        char poly{};
    };
    std::vector<Want> want, want_all;
    std::string sig;
    for (const auto& a: r.args) {
        Want w;
        if (const char pc = poly_code(a.type.name)) {
            w.poly = pc;
            w.type = SqlType{TypeId::unknown};
        }
        else {
            LOGOS_TRY(auto t, function_arg_type(a.type, row_types(st), &st.catalog()));
            w.type = t.first;
            w.rowtype = t.second;
            TypeName q = a.type;
            if (!a.type_schema.empty()) q.name = a.type_schema + "." + q.name;
            if (auto d = domain_named(q, &st.catalog())) w.domain = d->oid;
        }
        want_all.push_back(w);
        if (a.mode != 'o') want.push_back(w);
        if (a.mode != 'o') {
            sig += std::string(sig.empty() ? "" : ", ") + (w.rowtype || w.poly ? (w.poly == '*' ? std::string("\"any\"") : a.type.name) : type_name(w.type));
        }
    }
    auto fits = [&](const std::vector<const Function::Arg*>& ins, const std::vector<Want>& w) {
        if (ins.size() != w.size()) return false;
        for (size_t i = 0; i < ins.size(); i++) {
            if (ins[i]->poly != w[i].poly) return false;
            if (ins[i]->type.id != w[i].type.id || ins[i]->type.elem != w[i].type.elem || ins[i]->rowtype != w[i].rowtype) return false;
            if (ins[i]->domain != w[i].domain) return false;
        }
        return true;
    };
    // LookupFuncWithArgs: by the input arguments; a PROCEDURE's or ROUTINE's
    // list without modes also by all its arguments, two objects found so
    // ambiguous.
    FunctionP by_in, by_all;
    bool ambiguous = false;
    for (uint64_t sc: schemas) {
        for (auto& f: st.catalog().functions(sc, r.name)) {
            if (fits(f->inputs(), want)) by_in = f;
        }
        if (by_in) break;
    }
    const bool modes = std::ranges::any_of(r.args, [](const auto& a) { return a.mode_given; });
    if ((kind == "procedure" || kind == "routine") && !r.args.empty() && !modes) {
        for (uint64_t sc: schemas) {
            for (auto& f: st.catalog().functions(sc, r.name)) {
                if ((kind == "routine" || f->kind == 'p') && fits(f->call_args(), want_all)) {
                    ambiguous = ambiguous || (by_all && by_all != f);
                    by_all = f;
                }
            }
            if (by_all) break;
        }
    }
    if (ambiguous || (by_in && by_all && by_in != by_all)) {
        return sql_error("42725", std::format("{} name \"{}\" is not unique", what, shown));
    }
    if (by_in) return by_in;
    if (by_all) return by_all;
    missing = std::format("{} {}({}) does not exist", what, shown, sig);
    return FunctionP{};
}

// getObjectDescription's name of a function: kind name(type,type).
std::string fn_object(const Function& f)
{
    std::string r = std::format("{} {}(", f.kind == 'p' ? "procedure" : "function", f.name);
    bool first = true;
    for (const auto* a: f.inputs()) {
        std::string tn = a->type_name;
        std::erase(tn, '"');
        if (tn.starts_with("public.")) tn = tn.substr(7);
        r += (first ? "" : ",") + tn;
        first = false;
    }
    return r + ")";
}

// A function as getObjectDescription names it: its schema's name when the
// search path does not find it (K-R3: DROP SCHEMA's DETAIL and NOTICE).
std::string fn_object_shown(Storage& st, const Function& f)
{
    auto r = fn_object(f);
    const auto schema = st.catalog().schema_name(f.schema);
    const auto& path = st.catalog().search_path();
    // N-R9: a temporary function's always (never searched for functions).
    if (schema != "pg_catalog" && (SessionCatalog::is_temp_schema(schema) || std::ranges::find(path, schema) == path.end())) {
        const auto at = r.find(' ') + 1;
        r.insert(at, sql_ident(schema) + ".");
    }
    return r;
}

// DROP SCHEMA's objects in findDependentObjects' order (K-R3): each of its
// own by its RID, then what outside depends on it, depth first (foreign
// keys of other tables, views reading it), each by its RID. (what, on what).
// A function's triggers on relations not in `inside` (keys): (the trigger's
// object, "trigger t on table x"), in their order of creation (PostgreSQL's
// by OID). DROP SCHEMA ... CASCADE drops them with the function.
std::vector<std::pair<uint64_t, std::string>> outside_triggers(Storage& st, const Function& f, const std::unordered_set<std::string>& inside)
{
    std::vector<std::pair<uint64_t, std::string>> r;
    auto of = [&](uint64_t schema, const std::string& name, const std::vector<Trigger>& list) {
        const auto k = rel_key(schema, name);
        if (inside.contains(k)) return;
        for (const auto& tr: list) {
            if (tr.fn == f.oid) r.emplace_back(tr.oid, std::format("trigger {} on {}", tr.name, described(st, k)));
        }
    };
    for (const auto& t: st.catalog().contents().tables) of(t->schema, t->name, t->triggers);
    for (const auto* v: st.catalog().contents().views) of(v->schema, v->name, v->triggers);
    std::ranges::sort(r, {}, [&](const auto& x) { return st.catalog().pg_oid(x.first); });
    return r;
}

Expected<std::vector<std::pair<std::string, std::string>>> schema_dependents(Storage& st, const std::string& schema,
                                                                            const std::vector<std::string>& rels,
                                                                            const std::vector<std::shared_ptr<const Function>>& fns,
                                                                            const std::vector<std::shared_ptr<const UserType>>& types)
{
    struct Member {
        uint64_t rid;
        std::string key;                         // a relation's
        std::shared_ptr<const Function> fn;      // or a function
        std::shared_ptr<const UserType> type{};  // or a user type
    };
    std::vector<Member> members;
    std::unordered_set<std::string> inside(rels.begin(), rels.end());
    std::unordered_set<uint64_t> oids;   // P1b: a partition of one of them goes with it, unnamed
    for (const auto& k: rels) {
        if (auto t = st.catalog().table(k)) oids.insert(t->oid);
        else if (const auto* v = st.catalog().view(k)) oids.insert(v->oid);
    }
    for (const auto& k: rels) {
        if (auto t = st.catalog().table(k); t && t->partition() && oids.contains(t->part_parent)) continue;
        if (auto t = st.catalog().table(k)) members.push_back({t->oid, k, {}});
        else if (const auto* v = st.catalog().view(k)) members.push_back({v->oid, k, {}});
        else if (auto q = st.catalog().sequence(k)) {
            if (!q->owner) members.push_back({q->oid, k, {}});   // an owned one: its table's
        }
    }
    for (const auto& f: fns) members.push_back({f->oid, {}, f});
    for (const auto& u: types) members.push_back({u->oid, {}, {}, u});
    std::ranges::sort(members, {}, &Member::rid);
    std::vector<std::pair<std::string, std::string>> out;
    std::unordered_set<uint64_t> seen;
    std::unordered_set<std::string> type_seen;   // the types' dependents' lines
    std::function<Expected<void> (const std::string&, const std::string&)> deps = [&](const std::string& key, const std::string& shown) -> Expected<void> {
        std::vector<std::tuple<uint64_t, std::string, std::string>> next;   // (rid, line's object, its key or "")
        if (auto t = st.catalog().table(key)) {
            for (const auto& [child, fk]: st.catalog().referencing(t->oid)) {
                const auto ck = rel_key(child->schema, child->name);
                if (inside.contains(ck)) continue;
                next.emplace_back(fk->oid, std::format("constraint {} on {}", fk->name, described(st, ck)), std::string());
            }
        }
        LOGOS_TRY(auto ds, st.dependents(key));
        for (auto& [dk, rid]: ds) {
            if (inside.contains(dk)) continue;
            next.emplace_back(rid, described(st, dk), dk);
        }
        std::ranges::sort(next);
        for (auto& [rid, what, dk]: next) {
            if (!seen.insert(rid).second) continue;
            out.emplace_back(what, shown);
            if (!dk.empty()) {
                LOGOS_TRY_VOID(deps(dk, what));
            }
        }
        return {};
    };
    for (const auto& m: members) {
        if (m.type) {
            // getObjectDescription's "type x" (a domain's too), then what of
            // other schemas depends on it (DROP TYPE ... CASCADE's: a column,
            // a type over it, a function); the schema's own go with it.
            const auto shown = "type " + m.type->shown;
            out.emplace_back(shown, "schema " + schema);
            std::vector<TypeDependent> tds;
            type_dependents(st, *m.type, tds);

            for (const auto& d: tds) {
                std::optional<uint64_t> of;
                if (d.kind == 't' && d.table) of = d.table->schema;
                else if (d.kind == 'd' || d.kind == 'c') {
                    if (auto u = st.catalog().user_type_by_rid(d.rid)) of = u->schema;
                }
                else if (d.kind == 'f') {
                    if (std::ranges::any_of(fns, [&](const auto& f) { return f->oid == d.rid; })) continue;
                }
                if (of && *of == m.type->schema) continue;
                if (!type_seen.insert(d.line).second) continue;
                out.emplace_back(d.line.substr(0, d.line.find(" depends on ")), shown);
            }
            continue;
        }
        const auto shown = m.fn ? fn_object_shown(st, *m.fn) : described(st, m.key);
        out.emplace_back(shown, "schema " + schema);
        if (!m.fn) {
            LOGOS_TRY_VOID(deps(m.key, shown));
        }
        else {
            // Its triggers on relations of other schemas (theirs inside go with them).
            for (auto& [o, line]: outside_triggers(st, *m.fn, inside)) out.emplace_back(std::move(line), shown);
        }
    }
    return out;
}

// An SQL-standard body's objects (PostgreSQL records them for prosqlbody):
// the relations its statements name, the sequences of nextval('name'), the
// user functions it calls.
Expected<std::vector<uint64_t>> body_refs(Storage& st, const Function& f)
{
    std::vector<uint64_t> r;
    auto add = [&](uint64_t x) {
        if (x && std::ranges::find(r, x) == r.end()) r.push_back(x);
    };
    auto rel = [&](const std::string& schema, const std::string& name) {
        const auto key = st.catalog().resolve(schema, name);
        if (key.empty()) return;
        if (auto t = st.catalog().table(key)) add(t->oid);
        else if (const auto* v = st.catalog().view(key)) add(v->oid);
        else if (auto q = st.catalog().sequence(key)) add(q->oid);
    };
    const bool std_body = f.body_kind == 'r' || f.body_kind == 'a';
    if (std_body) {
        int shift = 0;
        LOGOS_TRY(auto stmts, fn_statements(f, shift));
        for (const auto& s: stmts) {
            if (!s) continue;
            if (s->kind == SK::insert || s->kind == SK::update || s->kind == SK::delete_ || s->kind == SK::merge) {
                const DmlRef d(*s);
                rel(std::string(d.schema()), std::string(d.name()));
                if (d.query()) {
                    for (const auto& [sc, n]: query_relations(d.query())) rel(sc, n);
                }
            }
            else if (statement_query(*s)) {
                for (const auto& [sc, n]: query_relations(*statement_query(*s))) rel(sc, n);
            }
        }
    }
    // The defaults' (every function's) and the body's: nextval('name') and
    // its kin's sequence, the functions called.
    std::string b = std_body ? f.body : std::string();
    for (const auto& a: f.args) {
        if (!a.def_sql.empty()) b += " " + a.def_sql;
    }
    for (size_t at = 0; (at = b.find('(', at)) != std::string::npos; at++) {
        size_t w = at;
        while (w > 0 && (std::isalnum(uint8_t(b[w - 1])) || b[w - 1] == '_')) w--;
        std::string fn = b.substr(w, at - w);
        for (auto& c: fn) c = char(std::tolower(uint8_t(c)));
        if (fn != "nextval" && fn != "currval" && fn != "setval") continue;
        size_t q = at + 1;
        while (q < b.size() && std::isspace(uint8_t(b[q]))) q++;
        if (q >= b.size() || b[q] != '\'') continue;
        const size_t e = b.find('\'', q + 1);
        if (e == std::string::npos) continue;
        auto parts = name_parts(b.substr(q + 1, e - q - 1));
        if (parts.size() == 1) rel("", parts[0]);
        else if (parts.size() == 2) rel(parts[0], parts[1]);
    }
    for (const auto& [sc, n]: called_names(b)) {
        std::vector<uint64_t> schemas;
        if (!sc.empty()) {
            if (auto o = st.catalog().schema_oid(sc)) schemas.push_back(*o);
        }
        else {
            schemas = st.catalog().function_schema_oids();
        }
        for (uint64_t o: schemas) {
            for (const auto& g: st.catalog().functions(o, n)) add(g->oid);
        }
    }
    return r;
}

// The functions whose objects are gone (a CASCADE's drop of a view that one
// named): dropped too, their names into `dropped`.
Expected<void> drop_orphan_functions(Prepared& p, std::vector<std::string>& dropped)
{
    auto& st = *p.engine->st;
    for (bool again = true; again;) {
        again = false;
        const auto c = st.catalog().contents();
        std::unordered_set<uint64_t> live;
        for (const auto& t: c.tables) live.insert(t->oid);
        for (const auto* v: c.views) live.insert(v->oid);
        for (const auto& q: c.sequences) live.insert(q->oid);
        for (const auto& f: c.functions) live.insert(f->oid);
        for (const auto& f: c.functions) {
            const auto rts = f->rowtypes();
            const bool gone = std::ranges::any_of(f->refs, [&](uint64_t r) { return !live.contains(r); })
                           || std::ranges::any_of(rts, [&](uint64_t r) { return !live.contains(r); });
            if (!gone) continue;
            LOGOS_TRY_VOID(st.drop_function(f->oid));
            p.engine->fn_bodies.erase(f->oid);
            dropped.push_back(fn_object(*f));
            again = true;
            break;
        }
    }
    return {};
}

// The functions that depend on the objects (their RIDs): dropped with CASCADE
// (and theirs), else 2BP01 for `what` (PostgreSQL's "cannot drop table t ...").
Expected<void> drop_dependent_functions(Prepared& p, const std::vector<uint64_t>& rids, bool cascade, const std::string& what,
                                        std::vector<std::string>& dropped, std::string_view on)
{
    auto& st = *p.engine->st;
    std::vector<uint64_t> todo = rids;
    std::vector<FunctionP> deps;
    std::string why;
    while (!todo.empty()) {
        const uint64_t at = todo.back();
        todo.pop_back();
        for (const auto& f: st.catalog().contents().functions) {
            if (std::ranges::find(rids, f->oid) != rids.end() || std::ranges::find(deps, f) != deps.end()) continue;
            const auto rts = f->rowtypes();
            const bool on_type = std::ranges::find(rts, at) != rts.end();
            if (!on_type && std::ranges::find(f->refs, at) == f->refs.end()) continue;
            deps.push_back(f);
            todo.push_back(f->oid);
            if (!on.empty()) why += std::format("{}{} depends on {}", why.empty() ? "" : "\n", fn_object(*f), on_type ? "type " + std::string(on.substr(on.find(' ') + 1)) : std::string(on));
        }
    }
    if (deps.empty()) return {};
    if (!cascade) {
        return sql_error_detail_hint("2BP01", std::format("cannot drop {} because other objects depend on it", what), why,
                                     "Use DROP ... CASCADE to drop the dependent objects too.");
    }
    for (const auto& f: deps) {
        LOGOS_TRY_VOID(st.drop_function(f->oid));
        p.engine->fn_bodies.erase(f->oid);
        dropped.push_back(fn_object(*f));
    }
    return {};
}

// A PL/pgSQL body parsed, its SQL parts' syntax checked (check_function_bodies:
// pl_comp.c's check_sql_expr); errors at their places in the CREATE's (or DO's) text.
// plpgsql.extra_warnings / extra_errors: 1 shadowed_variables, 2 too_many_rows,
// 4 strict_multi_assignment.
int pl_checks(std::string_view v)
{
    int r = 0;
    std::string w;
    auto flush = [&] {
        if (w == "all") r |= 7;
        else if (w == "shadowed_variables") r |= 1;
        else if (w == "too_many_rows") r |= 2;
        else if (w == "strict_multi_assignment") r |= 4;
        w.clear();
    };
    for (char c: v) {
        if (c == ',') flush();
        else if (!std::isspace(uint8_t(c))) w += char(std::tolower(uint8_t(c)));
    }
    flush();
    return r;
}

// pl_gram.y's shadowed_variables check: a block's variable of a name an outer
// block (or the function's parameters) declared.
Expected<void> pl_shadow_check(Engine& e, const Stmt& create, const Function& f, std::vector<Notice>* notices)
{
    auto w = show_setting(e, "plpgsql.extra_warnings");
    auto x = show_setting(e, "plpgsql.extra_errors");
    const bool err = x && (pl_checks(*x) & 1);
    const bool warn = w && (pl_checks(*w) & 1);
    if (!err && !warn) return {};
    std::vector<std::string> names;
    for (const auto& a: f.args) {
        if (!a.name.empty()) names.push_back(a.name);
    }
    std::optional<Error> bad;
    std::function<void (const plpgsql::Block&)> walk;
    std::function<void (const plpgsql::Stmts&)> walk_stmts = [&](const plpgsql::Stmts& ss) {
        for (const auto& sp: ss) {
            if (bad) return;
            if (sp->block) walk(*sp->block);
            for (const auto& b: sp->branches) walk_stmts(b);
            walk_stmts(sp->else_);
            walk_stmts(sp->body);
        }
    };
    walk = [&](const plpgsql::Block& b) {
        const size_t mark = names.size();
        for (const auto& d: b.decls) {
            if (bad) return;
            if (std::ranges::find(names, d.name) != names.end()) {
                const std::string msg = std::format("variable \"{}\" shadows a previously defined variable", d.name);
                const uint32_t at = body_offset(create, f, 0, d.pos);
                if (err) {
                    bad = sql_error_at("42712", msg, at).error();
                    return;
                }
                if (notices) {
                    Notice n{"WARNING", "42712", msg, {}};
                    n.position = int(at) + 1;   // an error's are moved by its statement's run (one more)
                    notices->push_back(std::move(n));
                }
            }
            names.push_back(d.name);
        }
        walk_stmts(b.body);
        for (const auto& h: b.handlers) walk_stmts(h.body);
        names.resize(mark);
    };
    walk(*f.pl->block);
    if (bad) return Unexpected(std::move(*bad));
    return {};
}

Expected<void> compile_pl(Engine& e, const Stmt& create, Function& f, std::vector<Notice>* notices)
{
    auto placed = [&](Error&& err, uint32_t base, int shift) -> Unexpected {
        const int at = sql_position(err);
        if (at <= 0) return Unexpected(std::move(err));
        const uint32_t off = base + uint32_t(std::max(0, at - 1 - shift));
        return Unexpected(repositioned(std::move(err), body_offset(create, f, 0, off)));
    };
    if (auto c = function_compile(f); !c) {
        if (auto ctx = sql_context(c.error()); ctx.find(plpgsql::CompileMark) != std::string::npos) {
            ctx.replace(ctx.find(plpgsql::CompileMark), plpgsql::CompileMark.size(), f.name);
            const Error& e = c.error();
            return sql_error_fields(sqlstate(e), sql_message(e), sql_detail(e), sql_hint(e), ctx);
        }
        return placed(std::move(c.error()), 0, 0);
    }
    // pl_comp.c's plpgsql_parse_err_condition: the handlers' conditions known.
    {
        std::optional<std::string> unknown;
        int unknown_line = 0;
        auto handlers = [&](const plpgsql::Block& b) {
            for (const auto& h: b.handlers) {
                for (const auto& c: h.conditions) {
                    if (!unknown && !plpgsql_condition_known(c)) unknown = c, unknown_line = h.line;
                }
            }
        };
        handlers(*f.pl->block);
        plpgsql::for_each_stmt(*f.pl, [&](const plpgsql::Stmt& s) {
            if (s.block) handlers(*s.block);
        });
        if (unknown) {
            return sql_error_fields("42704", std::format("unrecognized exception condition \"{}\"", *unknown), "", "",
                                    std::format("compilation of PL/pgSQL function \"{}\" near line {}", f.name, unknown_line));
        }
    }
    // pl_gram.y's RETURN checks against the function's result.
    {
        const bool outs = std::ranges::any_of(f.args, [](const auto& a) { return a.mode == 'o' || a.mode == 'b' || a.mode == 't'; });
        std::optional<Error> bad;
        plpgsql::for_each_stmt(*f.pl, [&](const plpgsql::Stmt& s) {
            if (bad) return;
            auto fail = [&](std::string msg, uint32_t at, std::string hint = {}) {
                bad = placed(hint.empty() ? sql_error_at("42804", std::move(msg), at + 1).error()
                                          : with_position(sql_error_detail_hint("42804", std::move(msg), "", hint).error(), at + 1),
                             0, 1).error();
            };
            const bool do_block = f.name == "inline_code_block" && create.kind == SK::do_block;
            if (s.kind == plpgsql::Kind::return_ && s.expr.empty() && !f.setof && f.kind != 'p' && !f.ret_void && !do_block && !outs) {
                bad = placed(sql_error_at("42601", "missing expression at or near \";\"", s.expr.pos + 1).error(), 0, 1).error();
            }
            else if (s.kind == plpgsql::Kind::return_ && !s.expr.empty()) {
                if (f.setof) fail("RETURN cannot have a parameter in function returning set", s.expr.pos, "Use RETURN NEXT or RETURN QUERY.");
                else if (f.kind == 'p') fail("RETURN cannot have a parameter in a procedure", s.expr.pos);
                else if (f.ret_void || do_block) fail("RETURN cannot have a parameter in function returning void", s.expr.pos);
                else if (outs) fail("RETURN cannot have a parameter in function with OUT parameters", s.expr.pos);
            }
            else if (s.kind == plpgsql::Kind::return_next) {
                if (!f.setof) fail("cannot use RETURN NEXT in a non-SETOF function", s.pos);
                else if (outs && !s.expr.empty()) fail("RETURN NEXT cannot have a parameter in function with OUT parameters", s.expr.pos);
            }
            else if (s.kind == plpgsql::Kind::return_query && !f.setof) {
                fail("cannot use RETURN QUERY in a non-SETOF function", s.pos);
            }
        });
        if (bad) return Unexpected(std::move(*bad));
    }
    LOGOS_TRY_VOID(pl_shadow_check(e, create, f, notices));
    if (!check_bodies(e)) return {};
    std::optional<Error> first;
    plpgsql::for_each_text(*f.pl, [&](const plpgsql::Text& t, bool expr) {
        if (first) return;
        auto r = parse_sql(expr ? "SELECT " + t.sql : t.sql);
        if (!r) {
            first = placed(std::move(r.error()), t.pos, expr ? 7 : 0).error();
        }
    });
    if (first) return Unexpected(std::move(*first));
    return {};
}

// SAVEPOINT, ROLLBACK TO, RELEASE: the store's and the engine's state at a
// savepoint (settings, NOTIFYs, cursors, subtransactions' numbers, deferred
// foreign key checks); `internal`: PL/pgSQL's (F4), in an implicit transaction too.
Expected<void> engine_savepoint(Engine& e, std::string_view name, bool internal)
{
    LOGOS_TRY_VOID(e.st->savepoint(name, internal));
    e.sp_settings.push_back({std::string(name), e.settings, e.local_saved, e.local_search_path});
    e.sp_notify.emplace_back(e.notes.size(), e.listens.size());
    e.sp_cursors.push_back(e.cursors ? e.cursors->next_seq : 0);
    e.sp_sub.push_back(++e.sub_seq);
    return {};
}

Expected<void> engine_rollback_to(Engine& e, std::string_view name, bool internal)
{
    LOGOS_TRY_VOID(e.st->rollback_to(name, internal));
    // The settings as at the savepoint (it stays; the later ones go).
    auto& sps = e.sp_settings;
    auto it = std::find_if(sps.rbegin(), sps.rend(), [&](const auto& x) { return x.name == name; });
    if (it != sps.rend()) {
        sps.erase(it.base(), sps.end());
        e.settings = sps.back().settings;
        e.local_saved = sps.back().local_saved;
        e.local_search_path = sps.back().local_search_path;
        e.identity_stale = true;
        notify_rollback_to(e, sps.size() - 1);
        if (e.sp_notify.size() > sps.size()) e.sp_notify.resize(sps.size());
        auto& spc = e.sp_cursors;
        if (spc.size() >= sps.size()) {
            const uint64_t first = spc[sps.size() - 1];
            if (e.cursors) {
                std::erase_if(e.cursors->by_name, [&](const auto& kv) { return kv.second->seq >= first; });
            }
            spc.resize(sps.size());
        }
        // The savepoint stays, as a new subtransaction.
        auto& sub = e.sp_sub;
        if (sub.size() >= sps.size()) {
            sub.resize(sps.size());
            // Its work and its children's undone: their numbers are
            // the savepoint's and the later ones.
            for (auto* m: {&e.created_in, &e.truncated_in}) {
                std::erase_if(*m, [&](const auto& kv) { return kv.second >= sub.back(); });
            }
            // FK3: the deferred checks of the work undone.
            std::erase_if(e.fk_defer.pending, [&](const auto& kv) { return std::get<2>(kv.first) >= sub.back(); });
            // G13: the advisory holds taken since (the subtransaction's resource owner's).
            std::erase_if(e.adv_xact, [&](const auto& h) {
                if (h.sub < sub.back()) return false;
                adv::release(*e.registry, session_of(e), h.key, h.excl, true);
                return true;
            });
            sub.back() = ++e.sub_seq;
        }
    }
    return {};
}

Expected<void> engine_release(Engine& e, std::string_view name, bool internal)
{
    LOGOS_TRY_VOID(e.st->release(name, internal));
    auto& sps = e.sp_settings;
    auto it = std::find_if(sps.rbegin(), sps.rend(), [&](const auto& x) { return x.name == name; });
    if (it != sps.rend()) sps.erase(std::prev(it.base()), sps.end());
    if (e.sp_notify.size() > sps.size()) e.sp_notify.resize(sps.size());
    if (e.sp_cursors.size() > sps.size()) e.sp_cursors.resize(sps.size());
    auto& sub = e.sp_sub;
    if (sub.size() > sps.size()) {
        const uint64_t parent = sps.empty() ? e.top_sub : sub[sps.size() - 1];
        const uint64_t first = sub[sps.size()];
        for (auto* m: {&e.created_in, &e.truncated_in}) {
            for (auto& [oid, at]: *m) {
                if (at >= first) at = parent;
            }
        }
        for (auto& h: e.adv_xact) {
            if (h.sub >= first) h.sub = parent;
        }
        sub.resize(sps.size());
    }
    return {};
}

// Reeve's: CREATE [OR REPLACE] MODULE [name] AS 'text' (docs/reeve-design.md, 7).
Expected<void> create_module(Prepared& p, Ctx& ctx)
{
    const Stmt& s = *p.stmt;
    const RoutineRef r(s);
    const FnDef def = r.fn();
    const std::string& text = def.as.at(0);
    auto placed = [&](Error&& err) -> Unexpected {
        const int at = sql_position(err);
        if (at <= 0) return Unexpected(std::move(err));
        return Unexpected(repositioned(std::move(err), body_offset(s, Function{}, 0, uint32_t(at - 1))));
    };
    auto d = reeve::define(text);
    if (!d) return placed(std::move(d.error()));
    if (!r.schema().empty() && r.schema() != d->name) {
        return sql_error_detail_hint("42601", std::format("the text is of the module `{}`, and the statement says `{}`", d->name, std::string_view(r.schema())), {}, "the name may be left out: CREATE MODULE AS $$ .. $$");
    }
    if (auto done = reeve::define_module(*d, text, r.or_replace(), ctx); !done) return placed(std::move(done.error()));
    return {};
}

Expected<std::optional<std::string>> reeve_function(Engine& e, Session& s, ReeveFn f, std::string_view a, std::string_view b, Ctx& ctx)
{
    if (f == ReeveFn::report) return reeve::last_report(s);
    if (f == ReeveFn::with) return reeve::module_with(e.st->catalog(), a, b);
    if (transaction_read_only(e)) {
        return sql_error_detail_hint("25006", std::format("cannot execute {}() in a read-only transaction", f == ReeveFn::why ? "reeve_why" : "reeve_try"), {}, "what the code does is undone, and to do it the transaction has to write");
    }
    return pl_call(e, [&] { return f == ReeveFn::why ? reeve::why_piece(a, b, *e.st, ctx) : reeve::try_piece(a, *e.st, ctx); });
}

// DO $$ .. $$ LANGUAGE reeve.
Expected<void> do_reeve(Prepared& p, const std::string& code, Ctx& ctx)
{
    auto& e = *p.engine;
    NonAtomic na(e, !e.st->in_transaction() && !e.implicit_block && (e.fn_depth == 0 || e.pl_nonatomic));
    auto r = pl_call(e, [&] { return reeve::do_piece(code, *e.st, ctx); });
    if (r || sql_position(r.error()) <= 0) return r;
    const auto at = uint32_t(sql_position(r.error()) - 1);
    return Unexpected(repositioned(std::move(r.error()), body_offset(*p.stmt, Function{}, 0, at)));
}

Expected<void> create_function(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const RoutineRef r(s);   // B5e2
    if (r.object_kind() == "module") return create_module(p, ctx);
    LOGOS_TRY(uint64_t schema, creation_schema(st, r, false));
    LOGOS_TRY(auto f, function_of_def(s, row_types(st), &st.catalog()));
    f->schema = schema;
    if (f->language == "plpgsql") {
        LOGOS_TRY_VOID(compile_pl(*p.engine, s, *f, &p.notices));
    }
    if (f->language == "c" || f->language == "internal") {
        LOGOS_TRY_VOID(native_check(*f));
        LOGOS_TRY_VOID(function_compile(*f));
    }
    const char* what = f->kind == 'p' ? "procedure" : "function";
    const auto identity = function_identity(*f);
    FunctionP old;
    for (auto& g: st.catalog().functions(schema, f->name)) {
        if (function_identity(*g) == identity) old = g;
    }
    // format_procedure's list: the types apart by "," alone.
    std::string drop_args = function_args_text(*f, false, false, false);
    for (size_t k = drop_args.find(", "); k != std::string::npos; k = drop_args.find(", ", k)) drop_args.erase(k + 1, 1);
    for (size_t k = drop_args.find("VARIADIC "); k != std::string::npos; k = drop_args.find("VARIADIC ", k)) drop_args.erase(k, 9);
    // N-R9: format_procedure's name, a temporary function's qualified.
    const std::string shown_name = SessionCatalog::is_temp_schema(st.catalog().schema_name(schema)) ? st.catalog().schema_name(schema) + "." + f->name : f->name;
    const std::string drop_hint = std::format("Use DROP {} {}({}) first.", old && old->kind == 'p' ? "PROCEDURE" : "FUNCTION", shown_name, drop_args);
    if (old) {
        if (!r.or_replace()) {
            return sql_error("42723", std::format("{} \"{}\" already exists with same argument types", what, f->name));
        }
        LOGOS_TRY_VOID(must_own(*p.engine, old->oid, old->kind == 'p' ? "procedure" : "function", old->name));   // G7
        if (old->kind != f->kind) {
            return sql_error_detail("42809", "cannot change routine kind",
                                    std::format("\"{}\" is a {}.", old->name, old->kind == 'p' ? "procedure" : "function"));
        }
        const bool same_ret = old->ret_void == f->ret_void && old->setof == f->setof && old->ret.id == f->ret.id
                           && old->ret.elem == f->ret.elem && old->ret_rowtype == f->ret_rowtype;
        if (!same_ret && f->kind != 'p') {
            return sql_error_detail_hint("42P13", "cannot change return type of existing function", "", drop_hint);
        }
        if (f->ret.id == TypeId::record && old->ret_rowtype == 0 && f->ret_rowtype == 0 && old->ret.mod != f->ret.mod) {
            return sql_error_detail_hint("42P13", "cannot change return type of existing function", "Row type defined by OUT parameters is different.", drop_hint);
        }
        const auto oi = old->inputs(), ni = f->inputs();
        for (size_t i = 0; i < oi.size() && i < ni.size(); i++) {
            if (!oi[i]->name.empty() && oi[i]->name != ni[i]->name) {
                return sql_error_detail_hint("42P13", std::format("cannot change name of input parameter \"{}\"", oi[i]->name), "", drop_hint);
            }
        }
        size_t od = 0, nd = 0;
        for (const auto* a: oi) od += !a->def_sql.empty();
        for (const auto* a: ni) nd += !a->def_sql.empty();
        if (nd < od) return sql_error_detail_hint("42P13", "cannot remove parameter defaults from existing function", "", drop_hint);
    }
    if (f->window) {
        if (old) return sql_error_detail("42809", "cannot change routine kind", std::format("\"{}\" is a function.", old->name));
        return sql_error("0A000", "window functions in SQL are not supported");
    }
    if (f->body_kind == 'a') {
        // gram.y's routine_body_stmt: queries only (transformStmt's check).
        int shift = 0;
        LOGOS_TRY(auto stmts, fn_statements(*f, shift));
        for (const auto& b: stmts) {
            if (!b || b->kind == SK::select || b->kind == SK::insert || b->kind == SK::update || b->kind == SK::delete_ || b->kind == SK::merge) continue;
            return sql_error("0A000", std::format("{} is not yet supported in unquoted SQL function body", statement_word(*b)));
        }
    }
    LOGOS_TRY(f->refs, body_refs(st, *f));
    std::erase(f->refs, old ? old->oid : 0);
    for (uint64_t r: f->refs) {
        if (!old && SessionCatalog::is_temp_id(r)) {
            // dependency.c's notice: the first temporary object.
            std::string what = "function";
            const auto c = st.catalog().contents();
            for (const auto& q: c.sequences) {
                if (q->oid == r) what = "sequence " + q->name;
            }
            for (const auto& t: c.tables) {
                if (t->oid == r) what = "table " + t->name;
            }
            for (const auto* v: c.views) {
                if (v->oid == r) what = "view " + v->name;
            }
            notice(p, "00000", std::format("function \"{}\" will be effectively temporary", f->name),
                   std::format("It depends on temporary {}.", what));
            break;
        }
    }
    for (auto& a: f->args) {   // S8
        if (!a.def_sql.empty()) a.def_sql = default_with_schemas(st, a.def_sql);
    }
    f->sql = function_sql(*f, st.catalog().schema_name(schema));
    // Stored, then its body checked (ProcedureCreate's order: a recursive
    // call finds it); an error undoes the statement.
    const bool check = f->language == "sql" && check_bodies(*p.engine);
    auto made = f;
    if (old) {
        f->oid = old->oid;
        LOGOS_TRY_VOID(st.replace_function(std::move(f)));
    }
    else {
        LOGOS_TRY_VOID(st.create_function(std::move(f)));
    }
    p.engine->fn_bodies.erase(made->oid);
    if (check) {
        LOGOS_TRY_VOID(check_sql_body(*p.engine, *made, s));
    }
    if (made->language == "sql") {   // M3 Q5
        LOGOS_TRY(auto tree, body_tree(*p.engine, *made));
        if (tree) {
            // Q6: its dependencies the tree's objects, and its argument defaults' sequences
            // (body_refs of it without its body), in place of the body's scans.
            Function g = *made;
            g.body_kind = 0;
            g.body.clear();
            LOGOS_TRY(auto refs, body_refs(st, g));
            LOGOS_TRY(auto named, l3::refs_of(*tree, l3::DefKind::body, st.catalog().cat()));
            for (const auto& r: named) {
                if (r.rid != made->oid && std::ranges::find(refs, r.rid) == refs.end()) refs.push_back(r.rid);
            }
            LOGOS_TRY_VOID(st.set_function_def(made->oid, std::move(tree), std::move(refs)));
        }
    }
    return {};
}

Expected<void> drop_function(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const RoutineRef rt(s);   // B5e2
    const auto rt_fn_refs = rt.fn_refs();
    if (rt.object_kind() == "module") {
        const std::string name = rt_fn_refs.at(0).schema;
        if (!reeve::is_module(st.catalog(), name)) {
            if (!rt.if_exists()) return sql_error("3F000", std::format("there is no module `{}`", name));
            notice(p, "00000", std::format("there is no module `{}`, skipping", name));
            return {};
        }
        return reeve::drop_module(name, rt.cascade(), ctx);
    }
    std::vector<FunctionP> fns;
    for (const auto& r: rt_fn_refs) {
        LOGOS_TRY_VOID(schema_usage(*p.engine, r.schema));   // H-R5
        if (rt.if_exists() && !r.schema.empty() && !st.catalog().schema_oid(r.schema)) {
            // X1: pg_temp of a session with no temporary schema too (PostgreSQL's).
            notice(p, "00000", std::format("schema \"{}\" does not exist, skipping", r.schema));
            continue;
        }
        std::string missing;
        LOGOS_TRY(auto f, find_function(st, r, rt.object_kind(), missing));
        if (!f) {
            if (rt.if_exists()) {
                // IF EXISTS: "function f(integer) does not exist, skipping".
                if (missing.starts_with("could not find a ")) {
                    missing = std::format("{} {}() does not exist", rt.object_kind(), r.schema.empty() ? r.name : r.schema + "." + r.name);
                }
                else {
                    // does_not_exist_skipping's: the types as written
                    // (TypeNameListToString: the grammar's SQL types are
                    // pg_catalog's, K-R4).
                    auto written = [](const FnArgDef& a) {
                        static const std::map<std::string, std::string, std::less<>> sys{
                            {"int", "int4"}, {"integer", "int4"}, {"smallint", "int2"}, {"bigint", "int8"},
                            {"real", "float4"}, {"float", "float8"}, {"double precision", "float8"},
                            {"decimal", "numeric"}, {"dec", "numeric"}, {"numeric", "numeric"}, {"boolean", "bool"},
                            {"char", "bpchar"}, {"character", "bpchar"}, {"varchar", "varchar"}, {"character varying", "varchar"},
                            {"timestamp", "timestamp"}, {"timestamp without time zone", "timestamp"},
                            {"timestamp with time zone", "timestamptz"}, {"time", "time"}, {"time without time zone", "time"},
                            {"time with time zone", "timetz"}, {"interval", "interval"}, {"bit", "bit"}};
                        std::string n = a.type.name, dims;
                        while (n.ends_with("[]")) {
                            n.resize(n.size() - 2);
                            dims += "[]";
                        }
                        if (auto it = sys.find(n); it != sys.end()) n = "pg_catalog." + it->second;
                        else if (!a.type_schema.empty()) n = a.type_schema + "." + n;
                        return n + dims;
                    };
                    std::string args;
                    for (const auto& a: r.args) {
                        if (a.mode == 'o') continue;
                        args += (args.empty() ? "" : ",") + written(a);
                    }
                    missing = std::format("{} {}({}) does not exist", rt.object_kind(), r.schema.empty() ? r.name : r.schema + "." + r.name, args);
                }
                notice(p, "00000", missing + ", skipping");
                continue;
            }
            return sql_error("42883", missing);
        }
        if (rt.object_kind() == "function" && f->kind == 'p') {
            return sql_error("42809", std::format("{}({}) is not a function", f->name, function_args_text(*f, false, false, false)));
        }
        if (rt.object_kind() == "procedure" && f->kind != 'p') {
            return sql_error("42809", std::format("{}({}) is not a procedure", f->name, function_args_text(*f, false, false, false)));
        }
        // G7; H-R5: its schema's owner may drop it too (RemoveObjects').
        if (!owns_schema_of(*p.engine, f->schema)) {
            LOGOS_TRY_VOID(must_own(*p.engine, f->oid, f->kind == 'p' ? "procedure" : "function", f->name));
        }
        if (std::ranges::find(fns, f) == fns.end()) fns.push_back(f);
    }
    std::vector<std::string> dropped;
    for (const auto& f: fns) {
        if (!st.catalog().function(f->oid)) continue;   // a CASCADE's before
        // F5: its triggers (PostgreSQL's normal dependency): 2BP01, or dropped with CASCADE.
        {
            // (relation key, trigger, "table x"), in the triggers' order of creation (PostgreSQL's by OID).
            std::vector<std::tuple<uint64_t, std::string, std::string, std::string>> deps;
            auto of = [&](uint64_t schema, const std::string& name, const std::vector<Trigger>& list, const char* kind) {
                for (const auto& tr: list) {
                    if (tr.fn == f->oid) deps.emplace_back(st.catalog().pg_oid(tr.oid), rel_key(schema, name), tr.name, std::format("{} {}", kind, name));
                }
            };
            for (const auto& t: st.catalog().contents().tables) of(t->schema, t->name, t->triggers, "table");
            for (const auto* v: st.catalog().contents().views) of(v->schema, v->name, v->triggers, "view");
            std::ranges::sort(deps);
            std::vector<std::tuple<std::string, std::string, std::string>> trs;
            std::string why;
            for (auto& [o, k, n, rel]: deps) {
                why += std::format("{}trigger {} on {} depends on {}", why.empty() ? "" : "\n", n, rel, fn_object_shown(st, *f));
                trs.emplace_back(std::move(k), std::move(n), std::move(rel));
            }
            if (!trs.empty() && !rt.cascade()) {
                return sql_error_detail_hint("2BP01", std::format("cannot drop {} because other objects depend on it", fn_object_shown(st, *f)), why,
                                             "Use DROP ... CASCADE to drop the dependent objects too.");
            }
            for (const auto& [k, n, rel]: trs) {
                dropped.push_back(std::format("trigger {} on {}", n, rel));
                LOGOS_TRY_VOID(st.drop_trigger(k, n));
            }
        }
        // K-R5: views calling it, columns' defaults and CHECK constraints
        // calling it (PostgreSQL's normal dependencies, recorded at their
        // CREATE; found here by binding them).
        {
            auto calls = [&](auto&& bind) {
                TextPool pool;
                std::vector<SqlType> pts;
                Binder b(st, pool, pts);
                std::vector<uint64_t> used;
                b.used_fns = &used;
                bind(b);
                return std::ranges::find(used, f->oid) != used.end();
            };
            struct Dep {
                uint64_t rid;
                std::string line;            // "view v", "default value for column ...", "constraint ... on table t"
                std::string key;             // the relation's
                char kind;                   // 'v' a view, 'd' a default, 'c' a check, 't' a partitioned table (P1b), 'p' a policy
                std::string what;            // the column's or the constraint's name
            };
            std::vector<Dep> deps;
            // P1b: a partitioned table of a key expression calling it.
            for (const auto& t: st.catalog().contents().tables) {
                if (!t->part_spec) continue;
                LOGOS_TRY(auto tree, partition_tree(st, t->oid));
                if (!tree) continue;
                for (const auto& [o, node]: tree->nodes) {
                    auto v = st.catalog().table(node->key);
                    const auto& sp = v ? v->part_spec : t->part_spec;
                    if (!sp) continue;
                    const bool uses = std::ranges::any_of(sp->keys, [&](const PartKeyDef& k) {
                        return k.expr && calls([&](Binder& b) { (void)b.bind_over_table(*k.expr, *t, t->name); });
                    });
                    if (uses) deps.push_back({o, described(st, node->key), node->key, 't', {}});
                }
            }
            // M3 Q6: a definition with a tree by the tree's objects (Q-L5: under
            // check_resolutions, bound too and found alike), one without by binding it.
            const bool law = Binder::check_resolutions.load(std::memory_order_relaxed);
            auto named = [&](const logos::writ::WritCtr& def, l3::DefKind kind, const Table* t) -> Expected<bool> {
                LOGOS_TRY(auto refs, l3::refs_of(def, kind, st.catalog().cat(), t));
                return std::ranges::any_of(refs, [&](const l3::Ref& r) { return r.rid == f->oid; });
            };
            // The law's: binding a definition binds the views it reads, so it calls what
            // they call; its tree names those views (PostgreSQL's dependency is on them).
            std::map<uint64_t, bool> through_memo;
            std::function<Expected<bool> (const std::vector<l3::Ref>&)> through = [&](const std::vector<l3::Ref>& refs) -> Expected<bool> {
                for (const auto& r: refs) {
                    if (r.rid == f->oid) return true;
                    if (auto m = through_memo.find(r.rid); m != through_memo.end()) {
                        if (m->second) return true;
                        continue;
                    }
                    through_memo[r.rid] = false;
                    for (const auto* w: st.catalog().contents().views) {
                        if (w->oid != r.rid) continue;
                        LOGOS_TRY(auto wr, l3::refs_of(*w->def, l3::DefKind::query, st.catalog().cat()));
                        LOGOS_TRY(bool uses, through(wr));
                        through_memo[r.rid] = uses;
                        if (uses) return true;
                    }
                }
                return false;
            };
            auto agree = [&](const logos::writ::WritCtr& def, l3::DefKind kind, const Table* t, bool by_binding, const std::string& what) -> Expected<void> {
                LOGOS_TRY(auto refs, l3::refs_of(def, kind, st.catalog().cat(), t));
                LOGOS_TRY(bool by_tree, through(refs));
                if (by_tree == by_binding) return {};
                return sql_error("XX000", std::format("M3 Q6: {}'s tree {} function {}, its binding {}", what, by_tree ? "names" : "does not name",
                                                      f->name, by_binding ? "calls it" : "does not"));
            };
            for (const auto* v: st.catalog().contents().views) {
                LOGOS_TRY(bool uses, named(*v->def, l3::DefKind::query, nullptr));
                if (law) { LOGOS_TRY_VOID(agree(*v->def, l3::DefKind::query, nullptr, calls([&](Binder& b) { (void)b.bind_query(*v->query); }), "view " + v->name)); }
                if (uses) {
                    const auto k = rel_key(v->schema, v->name);
                    deps.push_back({v->oid, described(st, k), k, 'v', {}});
                }
            }
            // A materialized view by its tree.
            for (const auto& t: st.catalog().contents().tables) {
                if (!t->matview()) continue;
                LOGOS_TRY(bool uses, named(*t->mv_def, l3::DefKind::query, nullptr));
                if (uses) {
                    const auto k = rel_key(t->schema, t->name);
                    deps.push_back({t->oid, described(st, k), k, 'm', {}});
                }
            }
            // Other functions' argument defaults calling it.
            for (const auto& g: st.catalog().contents().functions) {
                if (g->oid == f->oid) continue;
                bool uses = false;
                for (const auto* a: g->call_args()) {
                    if (a->def_sql.empty() || uses) continue;
                    auto stmts = parse_sql("SELECT " + a->def_sql);
                    if (!stmts || stmts->size() != 1 || !statement_query(*(*stmts)[0]) || statement_query(*(*stmts)[0])->items().empty()) continue;
                    const ExprRef x = statement_query(*(*stmts)[0])->items()[0].expr();
                    uses = calls([&](Binder& b) { (void)b.bind_scalar(x); });
                }
                if (uses) deps.push_back({g->oid, fn_object(*g), std::to_string(g->oid), 'f', {}});
            }
            for (const auto& t: st.catalog().contents().tables) {
                const auto k = rel_key(t->schema, t->name);
                for (const auto& c: t->cols) {
                    if (c.default_ && calls([&](Binder& b) { (void)b.bind_scalar(*c.default_); })) {
                        deps.push_back({t->oid, std::format("default value for column {} of {}", c.name, described(st, k)), k, 'd', c.name});
                    }
                }
                for (const auto& c: t->checks) {
                    if (c.expr && calls([&](Binder& b) { (void)b.bind_over_table(*c.expr, *t, t->name); })) {
                        deps.push_back({t->oid, std::format("constraint {} on {}", c.name, described(st, k)), k, 'c', c.name});
                    }
                }
                // Its policies calling it (they were dropped past: the policy then failed
                // every read of its table).
                for (const auto& pol: t->policies) {
                    auto bound = [&] {
                        return (pol.using_expr && calls([&](Binder& b) { (void)b.bind_policy_expr(*pol.using_expr, *t); })) ||
                               (pol.check_expr && calls([&](Binder& b) { (void)b.bind_policy_expr(*pol.check_expr, *t); }));
                    };
                    bool uses = false;
                    LOGOS_TRY(uses, named(*pol.def, l3::DefKind::policy, t.get()));   // M3 Q6
                    if (law) { LOGOS_TRY_VOID(agree(*pol.def, l3::DefKind::policy, t.get(), bound(), "policy " + pol.name)); }
                    if (uses) deps.push_back({t->oid, std::format("policy {} on {}", pol.name, described(st, k)), k, 'p', pol.name});
                }
            }
            std::ranges::stable_sort(deps, {}, &Dep::rid);
            if (!deps.empty() && !rt.cascade()) {
                std::string why;
                for (const auto& d: deps) why += std::format("{}{} depends on {}", why.empty() ? "" : "\n", d.line, fn_object_shown(st, *f));
                return sql_error_detail_hint("2BP01", std::format("cannot drop {} because other objects depend on it", fn_object_shown(st, *f)), why,
                                             "Use DROP ... CASCADE to drop the dependent objects too.");
            }
            for (const auto& d: deps) {
                if (d.kind == 't' || d.kind == 'm') {   // P1b: DROP TABLE ... CASCADE of it; Q6: a materialized view's
                    auto t = st.catalog().table(d.key);
                    const View* v = t ? nullptr : st.catalog().view(d.key);
                    if (!t && !v) continue;
                    const uint64_t schema = t ? t->schema : v->schema;
                    const std::string name = t ? t->name : v->name;
                    LOGOS_TRY(auto stmts, parse_sql(std::format("DROP {} {}.{} CASCADE", d.kind == 'm' ? "MATERIALIZED VIEW" : "TABLE",
                                                                sql_ident(st.catalog().schema_name(schema)), sql_ident(name))));
                    const StmtP whole = p.stmt;
                    p.stmt = stmts.at(0);
                    const auto notices = p.notices.size();
                    auto r = run_ddl(p, ctx);
                    p.notices.resize(notices);
                    p.stmt = whole;
                    if (!r) return r;
                    dropped.push_back(d.line);
                    continue;
                }
                if (d.kind == 'v') {
                    if (!st.catalog().view(d.key)) continue;   // an earlier one's CASCADE took it
                    LOGOS_TRY_VOID(drop_relations(st, {d.key}, true, "view", &dropped, true));
                    continue;
                }
                if (d.kind == 'f') {
                    const uint64_t g = std::stoull(d.key);
                    if (!st.catalog().function(g)) continue;
                    dropped.push_back(d.line);
                    LOGOS_TRY_VOID(st.drop_function(g));
                    p.engine->fn_bodies.erase(g);
                    continue;
                }
                auto t = st.catalog().table(d.key);
                if (!t) continue;
                if (d.kind == 'p') {
                    if (std::ranges::none_of(t->policies, [&](const Policy& x) { return x.name == d.what; })) continue;
                    dropped.push_back(d.line);
                    LOGOS_TRY_VOID(st.drop_policy(d.key, d.what));
                    continue;
                }
                dropped.push_back(d.line);
                const auto table = std::format("{}.{}", sql_ident(st.catalog().schema_name(t->schema)), sql_ident(t->name));
                LOGOS_TRY_VOID(alter_by_text(st, *t, d.kind == 'd' ? std::format("ALTER TABLE {} ALTER COLUMN {} DROP DEFAULT", table, sql_ident(d.what))
                                                                   : std::format("ALTER TABLE {} DROP CONSTRAINT {}", table, sql_ident(d.what))));
            }
        }
        LOGOS_TRY_VOID(drop_dependent_functions(p, {f->oid}, rt.cascade(), fn_object(*f), dropped, fn_object(*f)));
        LOGOS_TRY_VOID(st.drop_function(f->oid));
        p.engine->fn_bodies.erase(f->oid);
    }
    cascade_notice(p, dropped);
    return {};
}
}   // namespace session_impl

namespace session_impl {

// Where a WHEN's text names `word` as a qualifier (word followed by a dot),
// outside strings and quoted names; npos nowhere.
size_t when_refers(std::string_view text, std::string_view word)
{
    char q = 0;
    for (size_t i = 0; i < text.size(); i++) {
        const char c = text[i];
        if (q) {
            if (c == q) q = 0;
            continue;
        }
        if (c == '\'' || c == '"') {
            q = c;
            continue;
        }
        if (i > 0 && (std::isalnum(uint8_t(text[i - 1])) || text[i - 1] == '_' || text[i - 1] == '.')) continue;
        if (text.size() - i < word.size()) continue;
        bool same = true;
        for (size_t k = 0; k < word.size() && same; k++) same = std::tolower(uint8_t(text[i + k])) == word[k];
        if (!same) continue;
        size_t j = i + word.size();
        if (j < text.size() && (std::isalnum(uint8_t(text[j])) || text[j] == '_' || text[j] == '$')) continue;
        while (j < text.size() && std::isspace(uint8_t(text[j]))) j++;
        // `new.col`, or `new` itself (a whole-row reference); not a function's name.
        if (j == text.size() || text[j] != '(') return i;
    }
    return std::string_view::npos;
}

// Whether a WHEN's text names `rec`.`col` (as when_refers, the column after the dot).
bool when_column(std::string_view text, std::string_view rec, std::string_view col)
{
    std::string low;
    char q = 0;
    for (char c: text) {
        if (q) {
            if (c == q) q = 0;
            low += ' ';
            continue;
        }
        if (c == '\'') {
            q = c;
            low += ' ';
            continue;
        }
        if (c == '"') continue;
        if (std::isspace(uint8_t(c))) {
            low += ' ';
            continue;
        }
        low += char(std::tolower(uint8_t(c)));
    }
    // (Spaces around a dot dropped, a word's boundary kept.)
    for (size_t at; (at = low.find(" .")) != std::string::npos;) low.erase(at, 1);
    for (size_t at; (at = low.find(". ")) != std::string::npos;) low.erase(at + 1, 1);
    const std::string pat = std::string(rec) + "." + std::string(col);
    for (size_t at = low.find(pat); at != std::string::npos; at = low.find(pat, at + 1)) {
        const bool before = at == 0 || !(std::isalnum(uint8_t(low[at - 1])) || low[at - 1] == '_' || low[at - 1] == '.');
        const size_t end = at + pat.size();
        const bool after = end == low.size() || !(std::isalnum(uint8_t(low[end])) || low[end] == '_');
        if (before && after) return true;
    }
    return false;
}

// The table a trigger statement names: 42P01, or a relation that has none.
Expected<std::shared_ptr<const Table>> trigger_table(Storage& st, const Stmt& s, std::string& key)
{
    const AttachedRef a(s);   // B5e1
    key = st.catalog().resolve(a.schema(), a.name());
    const auto shown = SessionCatalog::shown(a.schema(), a.name());
    if (auto t = key.empty() ? nullptr : st.catalog().table(key)) return std::shared_ptr<const Table>(t);
    if (!key.empty() && st.catalog().view(key)) {
        // CreateTriggerFiringOn's checks of a view's.
        if (s.kind == SK::create_trigger) {
            const auto d = AttachedRef(s).trig();   // B5e1
            if (d.timing != 'i' && d.row) {
                return sql_error_detail("42809", std::format("\"{}\" is a view", a.name()), "Views cannot have row-level BEFORE or AFTER triggers.");
            }
            if (d.events & TrigTruncate) {
                return sql_error_detail("42809", std::format("\"{}\" is a view", a.name()), "Views cannot have TRUNCATE triggers.");
            }
            if (d.referencing) {
                return sql_error_detail("42809", std::format("\"{}\" is a view", a.name()), "Triggers on views cannot have transition tables.");
            }
            if (d.timing == 'i') {
                if (!d.row) return sql_error("0A000", "INSTEAD OF triggers must be FOR EACH ROW");
                if (d.when) return sql_error("0A000", "INSTEAD OF triggers cannot have WHEN conditions");
                if (!d.update_cols.empty()) return sql_error("0A000", "INSTEAD OF triggers cannot have column lists");
            }
        }
        LOGOS_TRY(auto v, view_table(st, key));
        return std::shared_ptr<const Table>(v);
    }
    if (!key.empty() && st.catalog().external(key)) {
        return sql_error("42501", std::format("permission denied: \"{}\" is a system catalog", a.name()));
    }
    if (!key.empty()) {
        return sql_error_detail("42809", std::format("relation \"{}\" cannot have triggers", a.name()), "This operation is not supported for this kind of relation.");
    }
    return sql_error("42P01", std::format("relation \"{}\" does not exist", shown));
}

// P1c3 (docs/sql-fts-extensions-design.md): the clone of `tr` (a row
// trigger of a partitioned table) in its partition `ckey`
// (CreateTriggerFiringOn's in_partition): a trigger of the name there 42710
// unless `replace` (replaced then: a clone); its partitions' then. Its
// UPDATE OF columns by attnum (a column's identity in a tree, E4), its WHEN
// by the columns' names.
Expected<void> clone_trigger(Storage& st, const Trigger& tr, const std::string& ckey, bool replace)
{
    auto c = st.catalog().table(ckey);
    if (!c) return sql_error("XX000", "a partition not found");
    Trigger k = tr;
    k.oid = 0;
    k.parent = tr.name;
    k.when_fn = std::make_shared<TriggerWhen>();
    const std::string sql = trigger_def(st, *c, k);
    if (std::ranges::find(c->triggers, tr.name, &Trigger::name) != c->triggers.end()) {
        if (!replace) return sql_error("42710", std::format("trigger \"{}\" for relation \"{}\" already exists", tr.name, c->name));
        LOGOS_TRY_VOID(st.replace_trigger(ckey, tr.name, k, sql));
    }
    else {
        LOGOS_TRY_VOID(st.create_trigger(ckey, k, sql));
    }
    auto c2 = st.catalog().table(ckey);
    if (!c2 || !c2->part_spec) return {};
    LOGOS_TRY(auto parts, partition_keys_of(st, *c2));
    for (const auto& pk: parts) {
        LOGOS_TRY_VOID(clone_trigger(st, k, pk, replace));
    }
    return {};
}

// P1c3: a new partition `ckey` of `t` (CREATE TABLE ... PARTITION OF, ATTACH
// PARTITION): t's row triggers cloned into it (CloneRowTriggersToPartition).
Expected<void> partition_triggers_cloned(Storage& st, const Table& t, const std::string& ckey)
{
    const auto trs = t.triggers;
    for (const auto& tr: trs) {
        if (!tr.row || tr.timing == 'i') continue;
        LOGOS_TRY_VOID(clone_trigger(st, tr, ckey, false));
    }
    return {};
}

// P1c3: the clones of the trigger `name` in the partitions of `t`, down the tree, dropped.
Expected<void> drop_trigger_clones(Storage& st, const Table& t, const std::string& name)
{
    LOGOS_TRY(auto parts, partition_keys_of(st, t));
    for (const auto& pk: parts) {
        auto c = st.catalog().table(pk);
        if (!c) continue;
        auto f = std::ranges::find(c->triggers, name, &Trigger::name);
        if (f == c->triggers.end() || f->parent != name) continue;
        LOGOS_TRY_VOID(drop_trigger_clones(st, *c, name));
        LOGOS_TRY_VOID(st.drop_trigger(pk, name));
    }
    return {};
}

// P1c3: DETACH PARTITION's DropClonedTriggersFromPartition: the partition
// `ckey`'s clones of its parent's triggers (and theirs below) dropped.
Expected<void> partition_trigger_clones_dropped(Storage& st, const std::string& ckey)
{
    auto c = st.catalog().table(ckey);
    if (!c) return {};
    std::vector<std::string> names;
    for (const auto& tr: c->triggers) {
        if (!tr.parent.empty()) names.push_back(tr.name);
    }
    for (const auto& n: names) {
        LOGOS_TRY_VOID(drop_trigger_clones(st, *st.catalog().table(ckey), n));
        LOGOS_TRY_VOID(st.drop_trigger(ckey, n));
    }
    return {};
}

// P1c3: renametrig_partition: the clones of `from` in t's partitions renamed `to`.
Expected<void> rename_trigger_clones(Storage& st, const Table& t, const std::string& from, const std::string& to)
{
    LOGOS_TRY(auto parts, partition_keys_of(st, t));
    for (const auto& pk: parts) {
        auto c = st.catalog().table(pk);
        if (!c) continue;
        auto f = std::ranges::find(c->triggers, from, &Trigger::name);
        if (f == c->triggers.end() || f->parent != from) continue;
        if (std::ranges::find(c->triggers, to, &Trigger::name) != c->triggers.end()) {
            return sql_error("42710", std::format("trigger \"{}\" for relation \"{}\" already exists", to, c->name));
        }
        Trigger tr = *f;
        tr.name = to;
        tr.parent = to;
        LOGOS_TRY_VOID(st.replace_trigger(pk, from, tr, trigger_def(st, *c, tr)));
        LOGOS_TRY_VOID(rename_trigger_clones(st, *st.catalog().table(pk), from, to));
    }
    return {};
}

// P1c3: EnableDisableTrigger's recursion: the clones of `name` in t's partitions `enabled`.
Expected<void> enable_trigger_clones(Storage& st, const Table& t, const std::string& name, char enabled)
{
    LOGOS_TRY(auto parts, partition_keys_of(st, t));
    for (const auto& pk: parts) {
        auto c = st.catalog().table(pk);
        if (!c) continue;
        auto f = std::ranges::find(c->triggers, name, &Trigger::name);
        if (f == c->triggers.end() || f->parent != name) continue;
        if (f->enabled != enabled) {
            Trigger tr = *f;
            tr.enabled = enabled;
            LOGOS_TRY_VOID(st.replace_trigger(pk, name, tr, trigger_def(st, *c, tr)));
        }
        LOGOS_TRY_VOID(enable_trigger_clones(st, *st.catalog().table(pk), name, enabled));
    }
    return {};
}

Expected<void> create_trigger(Prepared& p)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const AttachedRef a(s);   // B5e1
    const TriggerDef d = a.trig();
    if (d.constraint) return sql_error("0A000", "constraint triggers are not supported yet (docs/sql-functions-design.md, F5)");
    if (d.from || d.attrs) return sql_error("42601", "FROM and DEFERRABLE are allowed for constraint triggers only");
    std::string key;
    LOGOS_TRY(auto t, trigger_table(st, s, key));
    LOGOS_TRY_VOID(not_in_use(p, *t, "CREATE TRIGGER"));
    if (d.timing == 'i' && !st.catalog().view(key)) {
        return sql_error_detail("42809", std::format("\"{}\" is a table", t->name), "Tables cannot have INSTEAD OF triggers.");
    }
    if (d.referencing && d.row && t->part_spec) {   // P1c3
        return sql_error_detail("0A000", std::format("\"{}\" is a partitioned table", t->name),
                                "ROW triggers with transition tables are not supported on partitioned tables.");
    }
    if (d.referencing) {
        // CreateTriggerFiringOn's checks of the transition relations, then refused.
        const bool one = std::popcount(unsigned(d.events)) == 1;
        bool old_seen = false, new_seen = false;
        std::string old_name, new_name;
        for (const auto& r: d.refs) {
            if (!r.table) return sql_error("0A000", "ROW variable naming in the REFERENCING clause is not supported");
            if (d.row && t->partition()) return sql_error("0A000", "ROW triggers with transition tables are not supported on partitions");   // P1c3
            if (d.timing != 'a') return sql_error("42P17", "transition table name can only be specified for an AFTER trigger");
            if (d.events & TrigTruncate) return sql_error("0A000", "TRUNCATE triggers with transition tables are not supported");
            if (!one) return sql_error("0A000", "transition tables cannot be specified for triggers with more than one event");
            if (!d.update_cols.empty()) return sql_error("0A000", "transition tables cannot be specified for triggers with column lists");
            if (r.old) {
                if (!(d.events & (TrigDelete | TrigUpdate))) {
                    return sql_error("42P17", "OLD TABLE can only be specified for a DELETE or UPDATE trigger");
                }
                if (old_seen) return sql_error("42P17", "OLD TABLE cannot be specified multiple times");
                old_seen = true;
                old_name = r.name;
            }
            else {
                if (!(d.events & (TrigInsert | TrigUpdate))) {
                    return sql_error("42P17", "NEW TABLE can only be specified for an INSERT or UPDATE trigger");
                }
                if (new_seen) return sql_error("42P17", "NEW TABLE cannot be specified multiple times");
                new_seen = true;
                new_name = r.name;
            }
        }
        if (old_seen && new_seen && old_name == new_name) {
            return sql_error("42P17", "OLD TABLE name and NEW TABLE name cannot be the same");
        }
        return sql_error_at("0A000", "transition tables (REFERENCING) are not supported yet (docs/sql-functions-design.md, F5)", d.referencing_pos);
    }
    if ((d.events & TrigTruncate) && d.row) return sql_error("0A000", "TRUNCATE FOR EACH ROW triggers are not supported");
    // CreateTriggerFiringOn's checks of WHEN.
    if (d.when) {
        constexpr size_t none = std::string_view::npos;
        const size_t n = when_refers(d.when_text, "new"), o = when_refers(d.when_text, "old");
        auto at = [&](size_t off) { return Pos(size_t(d.when_pos) + off); };
        if (!d.row && (n != none || o != none)) {
            return sql_error_at("42P17", "statement trigger's WHEN condition cannot reference column values", at(std::min(n, o)));
        }
        if ((d.events & TrigInsert) && o != none) return sql_error_at("42P17", "INSERT trigger's WHEN condition cannot reference OLD values", at(o));
        if ((d.events & TrigDelete) && n != none) return sql_error_at("42P17", "DELETE trigger's WHEN condition cannot reference NEW values", at(n));
        // NEW's system columns in a BEFORE trigger's (not yet set).
        if (d.timing == 'b' && n != none && (when_column(d.when_text, "new", "tableoid") || when_column(d.when_text, "new", "ctid")
                                              || when_column(d.when_text, "new", "xmin") || when_column(d.when_text, "new", "xmax"))) {
            return sql_error_at("0A000", "BEFORE trigger's WHEN condition cannot reference NEW system columns", at(n));
        }
    }
    // transformWhereClause's EXPR_KIND_TRIGGER_WHEN: no subqueries.
    if (d.when) {
        bool sub = false;
        std::function<void (ExprRef)> walk = [&](ExprRef e) {
            if (e.kind() == EK::subquery || e.kind() == EK::exists || e.kind() == EK::in_query) sub = true;
            for (const auto& a: e.args()) {
                if (a) walk(a);
            }
            if (e.else_()) walk(e.else_());
        };
        walk(*d.when);
        if (sub) return sql_error_at("0A000", "cannot use subquery in trigger WHEN condition", d.when_pos);
    }
    // The function: of no arguments, returning trigger.
    FnRef r;
    r.schema = d.fn_schema;
    r.name = d.fn_name;
    r.has_args = true;
    std::string missing;
    LOGOS_TRY(auto f, find_function(st, r, "function", missing));
    const uint8_t builtin = f ? 0 : builtin_trigger_function(d.fn_schema, d.fn_name);
    if (!f && !builtin) {
        return sql_error("42883", std::format("function {}() does not exist", d.fn_schema.empty() ? d.fn_name : d.fn_schema + "." + d.fn_name));
    }
    if (f && !f->trigger) return sql_error("42P17", std::format("function {} must return type trigger", f->name));
    Trigger tr;
    tr.name = d.name;
    tr.fn = f ? f->oid : 0;
    tr.builtin = builtin;
    tr.timing = d.timing;
    tr.events = d.events;
    tr.row = d.row;
    tr.when = d.when ? when_with_schemas(st, *t, d.when_text) : std::string();   // S8
    tr.args = d.args;
    for (const auto& c: d.update_cols) {
        const int i = t->find(c);
        if (i < 0) return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", c, t->name));
        const int16_t a = attnum_of(*t, size_t(i));
        if (std::ranges::find(tr.update_cols, a) != tr.update_cols.end()) {
            return sql_error("42701", std::format("column \"{}\" specified more than once", c));
        }
        tr.update_cols.push_back(a);
    }
    // WHEN compiled now: its syntax errors at CREATE (PostgreSQL's transformWhereClause).
    if (d.when) {
        auto w = std::make_shared<Function>();
        w->name = d.name;
        w->language = "plpgsql";
        w->ret = SqlType{TypeId::boolean};
        w->ret_name = "boolean";
        w->body = "BEGIN RETURN (" + tr.when + "); END";
        if (auto c = function_compile(*w); !c) return Unexpected(std::move(c.error()));
        tr.when_fn->fn = std::move(w);
    }
    const std::string sql = trigger_def(st, *t, tr);
    const Trigger made = tr;
    if (auto old = std::ranges::find(t->triggers, d.name, &Trigger::name); old != t->triggers.end()) {
        if (!a.or_replace()) return sql_error("42710", std::format("trigger \"{}\" for relation \"{}\" already exists", d.name, t->name));
        if (!old->parent.empty()) {   // P1c3: a clone
            return sql_error("42710", std::format("trigger \"{}\" for relation \"{}\" is an internal or a child trigger", d.name, t->name));
        }
        LOGOS_TRY_VOID(st.replace_trigger(key, d.name, std::move(tr), sql));
    }
    else {
        LOGOS_TRY_VOID(st.create_trigger(key, std::move(tr), sql));
    }
    // P1c3: a partitioned table's row trigger: its clone in each partition.
    if (t->part_spec && made.row && made.timing != 'i') {
        LOGOS_TRY(auto parts, partition_keys_of(st, *t));
        for (const auto& pk: parts) {
            LOGOS_TRY_VOID(clone_trigger(st, made, pk, a.or_replace()));
        }
    }
    return {};
}

Expected<void> drop_trigger(Prepared& p)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const AttachedRef a(s);   // B5e1
    std::string key;
    auto t = trigger_table(st, s, key);
    if (!t) {
        if (a.if_exists() && key.empty()) {
            notice(p, "00000", std::format("relation \"{}\" does not exist, skipping", SessionCatalog::shown(a.schema(), a.name())));
            return {};
        }
        return Unexpected(std::move(t.error()));
    }
    LOGOS_TRY_VOID(not_in_use(p, **t, "DROP TRIGGER"));
    if (std::ranges::find((*t)->triggers, a.column(), &Trigger::name) == (*t)->triggers.end()) {
        if (a.if_exists()) {
            notice(p, "00000", std::format("trigger \"{}\" for relation \"{}\" does not exist, skipping", a.column(), a.name()));
            return {};
        }
        return sql_error("42704", std::format("trigger \"{}\" for table \"{}\" does not exist", a.column(), (*t)->name));
    }
    // P1c3: a clone of its parent's: 2BP01 (its PARTITION dependency); a parent's: its clones too.
    const auto& tr = *std::ranges::find((*t)->triggers, a.column(), &Trigger::name);
    if (!tr.parent.empty()) {
        auto pt = st.catalog().table_of_rid((*t)->part_parent);
        const std::string pn = pt ? pt->name : std::string();
        return sql_error_detail_hint("2BP01", std::format("cannot drop trigger {} on table {} because trigger {} on table {} requires it", a.column(), (*t)->name, tr.parent, pn), "",
                              std::format("You can drop trigger {} on table {} instead.", tr.parent, pn));
    }
    if ((*t)->part_spec) { LOGOS_TRY_VOID(drop_trigger_clones(st, **t, a.column())); }
    return st.drop_trigger(key, a.column());
}

Expected<void> alter_trigger(Prepared& p)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const AttachedRef a(s);   // B5e1
    std::string key;
    LOGOS_TRY(auto t, trigger_table(st, s, key));
    LOGOS_TRY_VOID(not_in_use(p, *t, "ALTER TRIGGER"));
    auto it = std::ranges::find(t->triggers, a.column(), &Trigger::name);
    if (it == t->triggers.end()) return sql_error("42704", std::format("trigger \"{}\" for table \"{}\" does not exist", a.column(), t->name));
    if (std::ranges::find(t->triggers, a.target(), &Trigger::name) != t->triggers.end()) {
        return sql_error("42710", std::format("trigger \"{}\" for relation \"{}\" already exists", a.target(), t->name));
    }
    if (!it->parent.empty()) {   // P1c3: a clone's name its parent's
        auto pt = st.catalog().table_of_rid(t->part_parent);
        return sql_error_detail_hint("0A000", std::format("cannot rename trigger \"{}\" on table \"{}\"", a.column(), t->name), "",
                              std::format("Rename the trigger on the partitioned table \"{}\" instead.", pt ? pt->name : std::string()));
    }
    Trigger tr = *it;
    tr.name = a.target();
    LOGOS_TRY_VOID(st.replace_trigger(key, a.column(), tr, trigger_def(st, *t, tr)));
    if (t->part_spec) { LOGOS_TRY_VOID(rename_trigger_clones(st, *st.catalog().table(key), a.column(), a.target())); }   // P1c3
    return {};
}

// ALTER TABLE ENABLE | DISABLE TRIGGER name | ALL | USER.
Expected<void> enable_trigger(Prepared& p, const std::string& key)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const AlterRef ar(s);   // B5g3
    auto t = st.catalog().table(key);
    if (!ar.column().empty() && std::ranges::find(t->triggers, ar.column(), &Trigger::name) == t->triggers.end()) {
        return sql_error("42704", std::format("trigger \"{}\" for table \"{}\" does not exist", ar.column(), t->name));
    }
    std::vector<Trigger> todo;
    for (const auto& tr: t->triggers) {
        if (ar.column().empty() || tr.name == ar.column()) todo.push_back(tr);
    }
    for (auto& tr: todo) {
        const std::string name = tr.name;
        if (tr.enabled != ar.target()[0]) {
            tr.enabled = ar.target()[0];
            LOGOS_TRY_VOID(st.replace_trigger(key, name, tr, trigger_def(st, *st.catalog().table(key), tr)));
        }
        // P1c3: a row trigger's clones too (not under ONLY), changed or not here.
        if (t->part_spec && tr.row && !ar.only()) { LOGOS_TRY_VOID(enable_trigger_clones(st, *st.catalog().table(key), name, ar.target()[0])); }
    }
    return {};
}

Expected<void> alter_function(Prepared& p)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const RoutineRef r(s);   // B5e2
    const auto r_fn_refs = r.fn_refs();
    std::string missing;
    LOGOS_TRY_VOID(schema_usage(*p.engine, r_fn_refs[0].schema));   // H-R5
    LOGOS_TRY(auto old, find_function(st, r_fn_refs[0], r.object_kind(), missing));
    if (!old) return sql_error("42883", missing);
    if (r.object_kind() == "function" && old->kind == 'p') {
        return sql_error("42809", std::format("{}({}) is not a function", old->name, function_args_text(*old, false, false, false)));
    }
    if (r.object_kind() == "procedure" && old->kind != 'p') {
        return sql_error("42809", std::format("{}({}) is not a procedure", old->name, function_args_text(*old, false, false, false)));
    }
    if (r.alter_op() != "owner") {
        LOGOS_TRY_VOID(must_own(*p.engine, old->oid, old->kind == 'p' ? "procedure" : "function", old->name));   // G7
    }
    auto f = std::make_shared<Function>(*old);
    const char* what = f->kind == 'p' ? "procedure" : "function";
    auto taken = [&](uint64_t schema, const std::string& name) {
        Function probe = *f;
        probe.name = name;
        const auto id = function_identity(probe);
        for (auto& g: st.catalog().functions(schema, name)) {
            if (g->oid != f->oid && function_identity(*g) == id) return true;
        }
        return false;
    };
    if (r.alter_op() == "rename") {
        if (r.target() == f->name || taken(f->schema, r.target())) {   // N-R9: its own name too (IsThereFunctionInNamespace)
            return sql_error("42723", std::format("{} {}({}) already exists in schema \"{}\"", what, r.target(),
                                                  function_args_text(*f, false, false, false), st.catalog().schema_name(f->schema)));
        }
        f->name = r.target();
    }
    else if (r.alter_op() == "schema") {
        auto oid = st.catalog().schema_oid(r.target());
        if (!oid) return sql_error("3F000", std::format("schema \"{}\" does not exist", r.target()));
        // X1: into or out of the temporary schema: the function's store would change.
        if (SessionCatalog::is_temp_schema(st.catalog().schema_name(*oid)) != SessionCatalog::is_temp_id(f->oid)) {
            return sql_error("0A000", "cannot move objects into or out of temporary schemas");   // N-R9: CheckSetNamespace's
        }
        if (taken(*oid, f->name)) {
            return sql_error("42723", std::format("{} {}({}) already exists in schema \"{}\"", what, f->name,
                                                  function_args_text(*f, false, false, false), r.target()));
        }
        f->schema = *oid;
    }
    else if (r.alter_op() == "owner") {
        // G7: the new owner a role the user may become.
        LOGOS_TRY(auto to, role_of_spec(*p.engine, r.target()));
        if (st.catalog().owner_of(old->oid) == to.first) return {};
        LOGOS_TRY_VOID(must_own(*p.engine, old->oid, old->kind == 'p' ? "procedure" : "function", old->name));
        const Who me = current_who(*p.engine);
        if (!can_set_role(st, me, to.first)) return sql_error("42501", std::format("must be able to SET ROLE \"{}\"", to.second));
        return st.set_owner(old->oid, to.first);
    }
    else {
        const FnDef d = RoutineRef(s).fn();   // B5e2
        if (d.redundant) return sql_error_at("42601", "conflicting or redundant options", uint32_t(d.redundant_pos));
        if (f->kind == 'p') {
            std::optional<Pos> bad;
            for (const char* k: {"volatility", "strict", "leakproof", "parallel", "cost", "rows", "window", "support"}) {
                if (auto it = d.opt_pos.find(k); it != d.opt_pos.end() && (!bad || it->second < *bad)) bad = it->second;
            }
            if (bad) return sql_error_at("42P13", "invalid attribute in procedure definition", uint32_t(*bad));
        }
        if (d.volatility) f->volatility = d.volatility;
        if (d.strict) f->strict = *d.strict;
        if (d.definer) f->definer = *d.definer;
        if (d.leakproof) f->leakproof = *d.leakproof;
        if (!d.parallel.empty()) {
            if (d.parallel != "safe" && d.parallel != "restricted" && d.parallel != "unsafe") {
                return sql_error("22023", "parameter \"parallel\" must be SAFE, RESTRICTED, or UNSAFE");
            }
            f->parallel = d.parallel[0];
        }
        if (d.cost) {
            if (*d.cost <= 0) return sql_error("22023", "COST must be positive");
            f->cost = *d.cost;
        }
        if (d.rows) {
            if (!f->setof) return sql_error("22023", "ROWS is not applicable when function does not return a set");
            if (*d.rows <= 0) return sql_error("22023", "ROWS must be positive");
            f->rows = *d.rows;
        }
        for (const auto& [n, v]: d.set) {
            if (n == "all" && !v) {
                f->config.clear();
                continue;
            }
            std::erase_if(f->config, [&](const auto& c) { return c.first == n; });
            if (v) {
                if (*v == "\x01current") return sql_error("0A000", "SET ... FROM CURRENT is not supported yet");
                f->config.emplace_back(n, *v);
            }
        }
        if (f->volatility != 'v' && f->language == "sql") {
            // Its DML now refused at its calls (a non-volatile function's).
        }
    }
    f->sql = function_sql(*f, st.catalog().schema_name(f->schema));
    if (f->sql == old->sql) return {};
    p.engine->fn_bodies.erase(f->oid);
    return st.replace_function(std::move(f));
}

// CALL: the procedure's body run; its OUT arguments' row the result.
Expected<void> run_call(Prepared& p, Ctx& ctx)
{
    p.described = true;   // the run binds what describe_dml would
    auto& st = *p.engine->st;
    const UtilRef s(*p.stmt);   // B5a
    Binder b(st, p.plan_pool, p.param_types);
    LOGOS_TRY(auto c, compile(b.bind_call(*s.call())));
    // F6: a procedure may COMMIT when the CALL is outside a transaction block,
    // the client's or a nonatomic procedure's (PostgreSQL's ExecuteCallStmt).
    auto& e = *p.engine;
    e.nonatomic_call = !st.in_transaction() && !e.implicit_block && (e.fn_depth == 0 || e.pl_nonatomic) ? &*c->ufn : nullptr;
    auto v0 = eval(*c, RowRef{}, ctx);
    e.nonatomic_call = nullptr;
    LOGOS_TRY(auto v, std::move(v0));
    const Function& f = *c->ufn;
    std::vector<SqlType> types;
    std::vector<std::string> names;
    call_shape(f, names, types);
    if (types.empty()) return {};
    std::vector<Value> row;
    if (f.ret.id == TypeId::record && !f.cols.empty()) {
        if (v.null) row.assign(types.size(), Value{});
        else row = record_fields(v.s);
        for (size_t i = 0; i < types.size(); i++) {
            if (i >= row.size() || row[i].null) {
                if (i >= row.size()) row.resize(i + 1);
                row[i] = Value::null_of(types[i].id);
            }
        }
    }
    else {
        row.push_back(v);
    }
    p.names = names;
    p.types = types;
    p.rows = Rows(types);
    LOGOS_TRY(uint32_t n, p.rows.append(row));
    (void)n;
    return {};
}

// SET CONSTRAINTS (FK3), at the top level and in a function (K-R2: run_ddl
// took a function's as nothing).
Expected<void> set_constraints(Prepared& p)
{
    auto& st = *p.engine->st;
    const UtilRef s(*p.stmt);   // B5a
    // FK3: PostgreSQL's AfterTriggerSetState.
    // At the top level only (WarnNoTransactionBlock): a function's
    // is its statement's transaction's (K-R2).
    if (!st.in_transaction() && p.engine->nested_stmts == 0) {
        notice(p, "25P01", "SET CONSTRAINTS can only be used in transaction blocks", {}, "WARNING");
        return {};
    }
    auto& d = p.engine->fk_defer;
    const bool later = s.target() == "deferred";
    std::vector<uint64_t> named;
    if (s.object_kind() == "all") {
        d.all = later;
        d.modes.clear();
    }
    else {
        // A name: every foreign key of it in its schema, or in the search
        // path's schemas; one not deferrable, or a key's or a check's, 55000.
        for (size_t i = 0; i < s.names().size(); i++) {
            bool found = false;
            for (const auto& t: st.catalog().contents().tables) {
                const auto schema = st.catalog().schema_name(t->schema);
                const bool on_path = SessionCatalog::is_temp_schema(schema) || std::ranges::find(st.catalog().search_path(), schema) != st.catalog().search_path().end()
                                  || (schema == "pg_catalog");
                if (!s.schemas()[i].empty() ? schema != s.schemas()[i] : !on_path) continue;
                for (const auto& fk: t->fkeys) {
                    if (fk.name != s.names()[i]) continue;
                    if (!fk.deferrable) return sql_error("55000", std::format("constraint \"{}\" is not deferrable", s.names()[i]));
                    named.push_back(fk.oid);
                    found = true;
                }
                const bool other = std::ranges::any_of(t->checks, [&](const Table::Check& c) { return c.name == s.names()[i]; })
                                || std::ranges::any_of(t->uniques, [&](const UniqueKey& u) { return u.name == s.names()[i]; });
                if (other) return sql_error("55000", std::format("constraint \"{}\" is not deferrable", s.names()[i]));
            }
            if (!found) return sql_error("42704", std::format("constraint \"{}\" does not exist", s.names()[i]));
        }
        for (uint64_t oid: named) d.modes[oid] = later;
    }
    if (later) return {};
    // IMMEDIATE: the checks of those kept until now, done now.
    Ctx ctx{&st, p.run_pool, p.params, {}, {}, {}};
    EngineSession session(*p.engine);
    ctx.session = &session;
    return fk_check_deferred(st, d, ctx, [&](const ForeignKey& fk) {
        return s.object_kind() == "all" || std::ranges::find(named, fk.oid) != named.end();
    });
}
}   // namespace session_impl

}   // namespace memoria::sql

