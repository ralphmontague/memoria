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

// L4's verifier and printer (docs/sql-l4-design.md, L2).

#include "core.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <set>
#include <vector>

namespace memoria::sql::l4 {

namespace {

template <class... F> struct Over: F... { using F::operator()...; };

// A relation's common fields, whatever its kind.
struct Common {
    logos::idl::SeqRef<int64_t> types;
    std::optional<logos::idl::SeqRef<std::string_view>> names;
    std::optional<logos::idl::SeqRef<int64_t>> origins;
    std::optional<std::span<const uint8_t>> cexp;
};

Common common(ir::Rel::Ref r)
{
    return r.visit([](const auto& n) { return Common{n.types(), n.names(), n.origins(), n.cexp()}; });
}

const char* rel_kind(ir::Rel::Ref r)
{
    return r.visit(Over{
        [](const ir::Values::Ref&) { return "Values"; }, [](const ir::Get::Ref&) { return "Get"; },
        [](const ir::Filter::Ref&) { return "Filter"; }, [](const ir::Map::Ref&) { return "Map"; },
        [](const ir::Join::Ref&) { return "Join"; }, [](const ir::Reduce::Ref&) { return "Reduce"; },
        [](const ir::Distinct::Ref&) { return "Distinct"; }, [](const ir::TopK::Ref&) { return "TopK"; },
        [](const ir::Window::Ref&) { return "Window"; }, [](const ir::FlatMap::Ref&) { return "FlatMap"; },
        [](const ir::SetOp::Ref&) { return "SetOp"; }, [](const ir::LetRec::Ref&) { return "LetRec"; },
        [](const ir::Apply::Ref&) { return "Apply"; }, [](const ir::Program::Ref&) { return "Program"; }});
}

// ---- The verifier.

// Where a scalar is: its row's width, the correlation frames (innermost last), the width of
// the row an access path's keys are over (a bind join's left row; 0: none).
struct Scope {
    size_t row = 0;
    std::vector<size_t> frames;
    size_t bind = 0;
    std::optional<size_t> block;   // an unplanned block's row: its LATERAL inputs' frames are over it
};

class Verifier {
public:
    Expected<void> rel(ir::Rel::Ref r, const std::string& at, const Scope& outer)
    {
        if (!r) return fail("a relation of no kind (a node of another code, or none)", at);
        const void* id = r.id();
        if (on_path_.contains(id)) return fail("a cycle", at);
        // A node verified in the same frames is verified (a DAG's shared node once).
        auto key = std::make_tuple(id, outer.frames, outer.bind, outer.block.value_or(SIZE_MAX), bindings_);
        if (done_.contains(key)) return {};
        on_path_.insert(id);
        auto rv = rel_body(r, at, outer);
        on_path_.erase(id);
        if (!rv) return rv;
        done_.insert(std::move(key));
        return {};
    }

    Expected<void> result(ir::Result::Ref r)
    {
        if (!r) return fail("no Result", "");
        auto body = r.body();
        LOGOS_TRY_VOID(rel(body, "body", Scope{}));
        Scope s;
        s.row = width(body);
        if (auto ks = r.keys()) {
            LOGOS_TRY_VOID(scalars(*ks, s, "keys"));
            LOGOS_TRY_VOID(flags(r.desc(), ks->size(), "desc"));
            LOGOS_TRY_VOID(flags(r.nulls_first(), ks->size(), "nulls_first"));
        }
        else if (r.desc() || r.nulls_first()) return fail("desc or nulls_first without keys", "");
        if (r.ties() && !r.keys()) return fail("WITH TIES without keys", "");
        Scope none;
        if (auto l = r.limit()) { LOGOS_TRY_VOID(scalar(*l, none, "limit")); }
        if (auto o = r.offset()) { LOGOS_TRY_VOID(scalar(*o, none, "offset")); }
        return {};
    }

private:
    std::set<const void*> on_path_;
    std::set<std::tuple<const void*, std::vector<size_t>, size_t, size_t, std::map<int32_t, size_t>>> done_;
    std::map<int32_t, size_t> bindings_;   // the LetRec bindings in scope: id, width

    static Unexpected fail(std::string what, const std::string& at)
    {
        return sql_error("XX000", at.empty() ? std::format("L4: {}", what) : std::format("L4: {} (at {})", what, at));
    }

    Expected<void> flags(std::optional<std::span<const uint8_t>> f, size_t n, const std::string& at)
    {
        if (f && f->size() != n) return fail(std::format("{} flags for {} keys", f->size(), n), at);
        return {};
    }

    Expected<void> scalars(logos::idl::SeqRef<ir::Scalar> xs, const Scope& s, const std::string& at)
    {
        for (size_t i = 0; i < xs.size(); i++) { LOGOS_TRY_VOID(scalar(xs[i], s, std::format("{}[{}]", at, i))); }
        return {};
    }

    Expected<void> opt_scalars(std::optional<logos::idl::SeqRef<ir::Scalar>> xs, const Scope& s, const std::string& at)
    {
        if (xs) return scalars(*xs, s, at);
        return {};
    }

    Expected<void> opt_scalar(std::optional<ir::Scalar::Ref> x, const Scope& s, const std::string& at)
    {
        if (x) return scalar(*x, s, at);
        return {};
    }

    Expected<void> scalar(ir::Scalar::Ref x, const Scope& s, const std::string& at)
    {
        if (!x) return fail("a scalar of no kind (a node of another code, or none)", at);
        if (on_path_.contains(x.id())) return fail("a cycle", at);
        on_path_.insert(x.id());
        auto r = x.visit(Over{
            [&](const ir::Col::Ref& c) -> Expected<void> {
                if (c.i() >= s.row) return fail(std::format("Col({}) of a row of {} columns", c.i(), s.row), at);
                return {};
            },
            [&](const ir::Outer::Ref& o) -> Expected<void> {
                const size_t d = o.depth().value_or(1);
                if (d == 0 || d > s.frames.size()) {
                    return fail(std::format("Outer at depth {} with {} correlation frames", d, s.frames.size()), at);
                }
                const size_t w = s.frames[s.frames.size() - d];
                if (o.i() >= w) return fail(std::format("Outer({}) of a frame of {} columns", o.i(), w), at);
                return {};
            },
            [&](const ir::Lit::Ref&) -> Expected<void> { return {}; },
            [&](const ir::Param::Ref&) -> Expected<void> { return {}; },
            [&](const ir::Call::Ref& c) -> Expected<void> {
                const auto as = c.args();
                if (c.scoped()) {
                    if (as.size() == 0) return fail("a scoped call of no arguments", at);
                    // A domain's CHECKs: over a row of the value alone.
                    LOGOS_TRY_VOID(scalar(as[0], s, at + ".args[0]"));
                    Scope v = s;
                    v.row = 1;
                    for (size_t i = 1; i < as.size(); i++) { LOGOS_TRY_VOID(scalar(as[i], v, std::format("{}.args[{}]", at, i))); }
                }
                else {
                    LOGOS_TRY_VOID(scalars(as, s, at + ".args"));
                }
                return opt_scalars(c.items(), s, at + ".items");
            },
            [&](const ir::Case::Ref& c) -> Expected<void> {
                LOGOS_TRY_VOID(scalars(c.args(), s, at + ".args"));
                return opt_scalar(c.otherwise(), s, at + ".otherwise");
            },
            [&](const ir::Cast::Ref& c) -> Expected<void> { return scalar(c.arg(), s, at + ".arg"); },
            [&](const ir::Test::Ref& t) -> Expected<void> {
                if (t.op() < 1 || t.op() > 6) return fail(std::format("Test of op {}", t.op()), at);
                return scalars(t.args(), s, at + ".args");
            },
            [&](const ir::Sub::Ref& q) -> Expected<void> {
                if (q.op() < 1 || q.op() > 4) return fail(std::format("Sub of op {}", q.op()), at);
                LOGOS_TRY_VOID(opt_scalars(q.corr(), s, at + ".corr"));
                LOGOS_TRY_VOID(opt_scalar(q.lhs(), s, at + ".lhs"));
                LOGOS_TRY_VOID(opt_scalars(q.items(), s, at + ".items"));
                Scope in;
                in.frames = s.frames;
                in.frames.push_back(q.corr() ? q.corr()->size() : s.row);
                return rel(q.rel(), at + ".rel", in);
            },
            [&](const ir::Slot::Ref& sl) -> Expected<void> {
                if (sl.of() < 1 || sl.of() > 3) return fail(std::format("Slot of {}", sl.of()), at);
                return {};
            },
            [&](const ir::JsonExpr::Ref& j) -> Expected<void> {
                LOGOS_TRY_VOID(scalars(j.args(), s, at + ".args"));
                LOGOS_TRY_VOID(opt_scalar(j.lhs(), s, at + ".lhs"));
                return opt_scalar(j.otherwise(), s, at + ".otherwise");
            }});
        on_path_.erase(x.id());
        return r;
    }

    Expected<void> agg(ir::Agg::Ref a, const Scope& s, const std::string& at)
    {
        if (!a) return fail("an aggregate of no kind", at);
        LOGOS_TRY_VOID(opt_scalar(a.arg(), s, at + ".arg"));
        LOGOS_TRY_VOID(opt_scalar(a.arg2(), s, at + ".arg2"));
        const size_t nk = a.order() ? a.order()->size() : 0;
        LOGOS_TRY_VOID(opt_scalars(a.order(), s, at + ".order"));
        LOGOS_TRY_VOID(flags(a.desc(), nk, at + ".desc"));
        LOGOS_TRY_VOID(flags(a.nulls_first(), nk, at + ".nulls_first"));
        LOGOS_TRY_VOID(opt_scalar(a.filter(), s, at + ".filter"));
        LOGOS_TRY_VOID(opt_scalar(a.raw(), s, at + ".raw"));
        LOGOS_TRY_VOID(opt_scalar(a.raw2(), s, at + ".raw2"));
        LOGOS_TRY_VOID(opt_scalars(a.witnesses(), s, at + ".witnesses"));
        return opt_scalars(a.direct(), s, at + ".direct");
    }

    // The relation's own fields; `outer` its frames and a bind join's row.
    Expected<void> rel_body(ir::Rel::Ref r, const std::string& at0, const Scope& outer)
    {
        const std::string at = at0.empty() ? std::string(rel_kind(r)) : at0 + ":" + rel_kind(r);
        const Common c = common(r);
        const size_t w = c.types.size();
        if (c.names && c.names->size() != w) return fail(std::format("{} names of {} columns", c.names->size(), w), at);
        if (c.origins && c.origins->size() != w) return fail(std::format("{} origins of {} columns", c.origins->size(), w), at);
        if (c.cexp && c.cexp->size() != w) return fail(std::format("{} collation flags of {} columns", c.cexp->size(), w), at);

        // A scope over `row` columns, in the relation's frames.
        auto over = [&](size_t row) {
            Scope s;
            s.row = row;
            s.frames = outer.frames;
            return s;
        };
        // The input `in` verified, in the relation's frames (a bind join's row passed on).
        auto input = [&](ir::Rel::Ref in, const std::string& f, size_t bind = 0, std::optional<size_t> block = {}) -> Expected<size_t> {
            Scope s = over(0);
            s.bind = bind;
            s.block = block;
            LOGOS_TRY_VOID(rel(in, at + "." + f, s));
            return width(in);
        };
        // Its columns are its input's (`n` of them, from `from`): their types.
        auto same_types = [&](ir::Rel::Ref in, size_t from, size_t n) -> Expected<void> {
            const Common ci = common(in);
            if (ci.types.size() < n || from + n > w) return fail(std::format("{} columns over an input of {}", w, ci.types.size()), at);
            for (size_t i = 0; i < n; i++) {
                if (identity(ci.types[i]) != identity(c.types[from + i])) {
                    return fail(std::format("column {} of type {:#x}, its input's {:#x}", from + i, c.types[from + i], ci.types[i]), at);
                }
            }
            return {};
        };

        return r.visit(Over{
            [&](const ir::Program::Ref& g) -> Expected<void> {
                // Its inputs read no outer row.
                if (g.text().empty()) return fail("a Program without a text", at);
                for (size_t i = 0; i < g.inputs().size(); i++) {
                    LOGOS_TRY_VOID(rel(g.inputs()[i], std::format("{}.inputs[{}]", at, i), Scope{}));
                }
                return {};
            },
            [&](const ir::Values::Ref& v) -> Expected<void> {
                if (v.unit()) {
                    if (w != 0 || v.rows()) return fail("a unit of columns or rows", at);
                    return {};
                }
                if (!v.rows()) return fail("Values without rows", at);
                const auto rows = *v.rows();
                for (size_t i = 0; i < rows.size(); i++) {
                    auto row = rows[i];
                    if (!row) return fail("a row of no kind", at);
                    if (row.items().size() != w) return fail(std::format("row {} of {} items, of {} columns", i, row.items().size(), w), at);
                    LOGOS_TRY_VOID(scalars(row.items(), over(0), std::format("{}.rows[{}]", at, i)));
                }
                return {};
            },
            [&](const ir::Get::Ref& g) -> Expected<void> {
                const int sources = int(bool(g.table())) + int(bool(g.ext())) + int(bool(g.work())) + int(bool(g.dl()));
                if (sources != 1) return fail(std::format("a Get of {} sources", sources), at);
                if (auto wk = g.work(); wk && *wk >= 0) {
                    auto it = bindings_.find(*wk);
                    if (it == bindings_.end()) return fail(std::format("Get of binding {}, not in scope", *wk), at);
                    if (it->second != w) return fail(std::format("Get of binding {} of {} columns, {} read", *wk, it->second, w), at);
                }
                // An access path's keys: over no row, or a bind join's left row.
                const Scope k = over(outer.bind);
                LOGOS_TRY_VOID(opt_scalars(g.keys(), k, at + ".keys"));
                LOGOS_TRY_VOID(opt_scalar(g.lo(), k, at + ".lo"));
                LOGOS_TRY_VOID(opt_scalar(g.hi(), k, at + ".hi"));
                return opt_scalars(g.in_items(), k, at + ".in_items");
            },
            [&](const ir::Filter::Ref& f) -> Expected<void> {
                LOGOS_TRY(const size_t n, input(f.input(), "input", outer.bind));
                if (n != w) return fail(std::format("{} columns over an input of {}", w, n), at);
                LOGOS_TRY_VOID(same_types(f.input(), 0, n));
                return scalar(f.pred(), over(n), at + ".pred");
            },
            [&](const ir::Map::Ref& m) -> Expected<void> {
                LOGOS_TRY(const size_t n, input(m.input(), "input", outer.bind));
                const auto xs = m.scalars();
                if (xs.size() != w) return fail(std::format("{} columns of {} scalars", w, xs.size()), at);
                return scalars(xs, over(n), at + ".scalars");
            },
            [&](const ir::Join::Ref& j) -> Expected<void> {
                const auto ins = j.inputs();
                const uint8_t k = j.kind();
                if (k > 4) return fail(std::format("a join of kind {}", k), at);
                const bool block = j.unplanned() && k <= 1 && !j.pair();
                if (j.dl() && !block) return fail("a Datalog body that is no unplanned block", at);
                if (j.lits() && j.lits()->size() != ins.size()) {
                    return fail(std::format("{} literals of {} inputs", j.lits()->size(), ins.size()), at);
                }
                if (block) {
                    if (j.pred() || j.lkeys() || j.bind()) return fail("an unplanned block with a planned join's fields", at);
                }
                else {
                    if (ins.size() != 2) return fail(std::format("a join of kind {} of {} inputs", k, ins.size()), at);
                    if (j.preds()) return fail("conjuncts of a join that is no unplanned block", at);
                    if (j.unplanned() && (j.lkeys() || j.bind())) return fail("an unplanned join with a planned join's fields", at);
                }
                if (j.pair() && (!j.unplanned() || k > 1)) return fail("a pair that is no unplanned inner join", at);
                // A block's LATERAL inputs read its row.
                size_t sum = 0;
                for (size_t i = 0; i < ins.size(); i++) sum += width(ins[i]);
                std::vector<size_t> ws;
                size_t at_col = 0;
                for (size_t i = 0; i < ins.size(); i++) {
                    // A bind join's right input reads its keys over the left row.
                    LOGOS_TRY(const size_t n, input(ins[i], std::format("inputs[{}]", i), j.bind() && i == 1 ? ws[0] : 0,
                                                    block ? std::optional<size_t>(sum) : std::nullopt));
                    LOGOS_TRY_VOID(same_types(ins[i], at_col, n));
                    ws.push_back(n);
                    at_col += n;
                }
                if (sum != w) return fail(std::format("{} columns of inputs of {}", w, sum), at);
                LOGOS_TRY_VOID(opt_scalar(j.pred(), over(sum), at + ".pred"));
                LOGOS_TRY_VOID(opt_scalars(j.preds(), over(sum), at + ".preds"));
                if (ws.size() < 2) return {};
                if (bool(j.lkeys()) != bool(j.rkeys()) || (j.lkeys() && j.lkeys()->size() != j.rkeys()->size())) {
                    return fail("hash keys unpaired", at);
                }
                if (j.lkeys() && ins.size() != 2) return fail("hash keys of a join of more than two inputs", at);
                LOGOS_TRY_VOID(opt_scalars(j.lkeys(), over(ws[0]), at + ".lkeys"));
                return opt_scalars(j.rkeys(), over(ws[1]), at + ".rkeys");
            },
            [&](const ir::Reduce::Ref& g) -> Expected<void> {
                LOGOS_TRY(const size_t n, input(g.input(), "input"));
                const size_t nk = g.keys() ? g.keys()->size() : 0;
                size_t na = 0;   // an aggregate's column, and its witnesses' (Datalog's min, max)
                if (auto as = g.aggs()) {
                    for (size_t i = 0; i < as->size(); i++) na += 1 + ((*as)[i].witnesses() ? (*as)[i].witnesses()->size() : 0);
                }
                if (nk + na != w) return fail(std::format("{} columns of {} keys and {} aggregates", w, nk, na), at);
                LOGOS_TRY_VOID(opt_scalars(g.keys(), over(n), at + ".keys"));
                if (auto as = g.aggs()) {
                    for (size_t i = 0; i < as->size(); i++) { LOGOS_TRY_VOID(agg((*as)[i], over(n), std::format("{}.aggs[{}]", at, i))); }
                }
                return {};
            },
            [&](const ir::Distinct::Ref& d) -> Expected<void> {
                LOGOS_TRY(const size_t n, input(d.input(), "input"));
                if (n != w) return fail(std::format("{} columns over an input of {}", w, n), at);
                if (d.on().value_or(0) > w) return fail(std::format("DISTINCT ON {} of {} columns", *d.on(), w), at);
                LOGOS_TRY_VOID(opt_scalars(d.keys(), over(n), at + ".keys"));
                return same_types(d.input(), 0, n);
            },
            [&](const ir::TopK::Ref& t) -> Expected<void> {
                LOGOS_TRY(const size_t n, input(t.input(), "input"));
                if (n != w) return fail(std::format("{} columns over an input of {}", w, n), at);
                LOGOS_TRY_VOID(same_types(t.input(), 0, n));
                const size_t nk = t.keys() ? t.keys()->size() : 0;
                LOGOS_TRY_VOID(opt_scalars(t.keys(), over(n), at + ".keys"));
                LOGOS_TRY_VOID(flags(t.desc(), nk, at + ".desc"));
                LOGOS_TRY_VOID(flags(t.nulls_first(), nk, at + ".nulls_first"));
                if (t.ties() && nk == 0) return fail("WITH TIES without keys", at);
                LOGOS_TRY_VOID(opt_scalar(t.limit(), over(0), at + ".limit"));
                return opt_scalar(t.offset(), over(0), at + ".offset");
            },
            [&](const ir::Window::Ref& wn) -> Expected<void> {
                LOGOS_TRY(const size_t n, input(wn.input(), "input"));
                const auto sp = wn.specs();
                if (n + sp.size() != w) return fail(std::format("{} columns of an input of {} and {} window functions", w, n, sp.size()), at);
                LOGOS_TRY_VOID(same_types(wn.input(), 0, n));
                for (size_t i = 0; i < sp.size(); i++) {
                    auto f = sp[i];
                    const std::string fa = std::format("{}.specs[{}]", at, i);
                    if (!f) return fail("a window function of no kind", fa);
                    const Scope s = over(n);
                    LOGOS_TRY_VOID(opt_scalars(f.args(), s, fa + ".args"));
                    if (auto a = f.agg()) { LOGOS_TRY_VOID(agg(*a, s, fa + ".agg")); }
                    LOGOS_TRY_VOID(opt_scalars(f.partition(), s, fa + ".partition"));
                    const size_t nk = f.order() ? f.order()->size() : 0;
                    LOGOS_TRY_VOID(opt_scalars(f.order(), s, fa + ".order"));
                    LOGOS_TRY_VOID(flags(f.desc(), nk, fa + ".desc"));
                    LOGOS_TRY_VOID(flags(f.nulls_first(), nk, fa + ".nulls_first"));
                    LOGOS_TRY_VOID(opt_scalar(f.start_n(), s, fa + ".start_n"));
                    LOGOS_TRY_VOID(opt_scalar(f.end_n(), s, fa + ".end_n"));
                }
                return {};
            },
            [&](const ir::FlatMap::Ref& f) -> Expected<void> {
                LOGOS_TRY(const size_t n, input(f.input(), "input"));
                if (bool(f.srfs()) == bool(f.range())) return fail("a FlatMap of srfs and a range, or neither", at);
                const size_t added = f.srfs() ? f.srfs()->size() : 1;
                if (n + added != w) return fail(std::format("{} columns of an input of {} and {} functions", w, n, added), at);
                LOGOS_TRY_VOID(same_types(f.input(), 0, n));
                if (auto ss = f.srfs()) {
                    for (size_t i = 0; i < ss->size(); i++) {
                        auto sr = (*ss)[i];
                        if (!sr) return fail("a set-returning function of no kind", std::format("{}.srfs[{}]", at, i));
                        LOGOS_TRY_VOID(opt_scalars(sr.args(), over(n), std::format("{}.srfs[{}].args", at, i)));
                    }
                }
                return opt_scalars(f.range(), over(n), at + ".range");
            },
            [&](const ir::SetOp::Ref& so) -> Expected<void> {
                const auto ins = so.inputs();
                if (so.op() < 1 || so.op() > 3) return fail(std::format("a set operation of op {}", so.op()), at);
                if (ins.size() != 2) return fail(std::format("a set operation of {} inputs", ins.size()), at);
                for (size_t i = 0; i < 2; i++) {
                    LOGOS_TRY(const size_t n, input(ins[i], std::format("inputs[{}]", i)));
                    if (n != w) return fail(std::format("input {} of {} columns, of {}", i, n, w), at);
                }
                return {};
            },
            [&](const ir::LetRec::Ref& lr) -> Expected<void> {
                const auto bs = lr.bindings();
                if (bs.size() == 0) return fail("a LetRec of no bindings", at);
                const auto saved = bindings_;
                // The bindings' widths: their first rows'. One without a step is read by those after it alone, and a group's by its
                // steps and by those after it.
                for (size_t i = 0; i < bs.size(); i++) {
                    auto b = bs[i];
                    const std::string ba = std::format("{}.bindings[{}]", at, i);
                    if (!b) return fail("a binding of no kind", ba);
                    if (b.merge() == 2) return fail("a binding of merge lattice (not supported: A8)", ba);
                    if (b.merge() > 2) return fail(std::format("a binding of merge {}", b.merge()), ba);
                    if (!b.init()) return fail("a binding without its first rows", ba);
                    if (b.group() && ((!b.step() && !b.whole()) || !lr.body())) return fail("a binding of a group without a step, or without a body to read it", ba);
                    if (const auto cs = b.choice()) {
                        if (!b.whole() || cs->size() == 0 || (*cs)[cs->size() - 1] != -1) return fail("a binding's choice without its keys", ba);
                        for (size_t c = 0; c < cs->size(); c++) {
                            if ((*cs)[c] < -1 || (*cs)[c] >= int32_t(width(b.init()))) return fail(std::format("a binding's choice by column {}", (*cs)[c]), ba);
                        }
                    }
                    if (b.step() && !b.group()) bindings_[b.work()] = width(b.init());
                    else if (!b.step() && !lr.body()) return fail("a binding without a step, and no body", ba);
                }
                auto check = [&]() -> Expected<void> {
                    for (size_t i = 0; i < bs.size(); i++) {
                        auto b = bs[i];
                        const std::string ba = std::format("{}.bindings[{}]", at, i);
                        if (const auto g = b.group()) {
                            // Its first rows read nothing of it.
                            size_t end = i;
                            for (; end < bs.size() && bs[end].group() == g; end++) {
                                const std::string x = std::format("bindings[{}]", end);
                                LOGOS_TRY(const size_t n, input(bs[end].init(), x + ".init"));
                                if (const size_t s = bs[end].step() ? width(*bs[end].step()) : n; s != n) return fail(std::format("a binding's first rows of {} columns, its step's {}", n, s), at + "." + x);
                            }
                            for (size_t j = i; j < end; j++) bindings_[bs[j].work()] = width(bs[j].init());
                            for (size_t j = i; j < end; j++) {
                                if (bs[j].step()) { LOGOS_TRY_VOID(input(*bs[j].step(), std::format("bindings[{}].step", j))); }
                            }
                            i = end - 1;
                            continue;
                        }
                        LOGOS_TRY(const size_t ni, input(b.init(), ba.substr(at.size() + 1) + ".init"));
                        if (!b.step()) {
                            bindings_[b.work()] = ni;
                            continue;
                        }
                        LOGOS_TRY(const size_t ns, input(*b.step(), ba.substr(at.size() + 1) + ".step"));
                        if (ni != ns) return fail(std::format("a binding's first rows of {} columns, its step's {}", ni, ns), ba);
                    }
                    if (auto body = lr.body()) {
                        LOGOS_TRY(const size_t n, input(*body, "body"));
                        if (n != w) return fail(std::format("{} columns of a body of {}", w, n), at);
                        return {};
                    }
                    if (bs.size() != 1) return fail("a LetRec of bindings and no body", at);
                    if (width(bs[0].init()) != w) return fail(std::format("{} columns of a binding of {}", w, width(bs[0].init())), at);
                    return {};
                };
                auto rv = check();
                bindings_ = saved;
                return rv;
            },
            [&](const ir::Apply::Ref& a) -> Expected<void> {
                if (a.kind() != 0 && a.kind() != 2 && a.kind() != 5) return fail(std::format("an Apply of kind {}", a.kind()), at);
                const bool anti = a.kind() == 5;   // no columns of its inner
                if (a.groups() && (a.input() || a.kind() != 0 || !a.vals() || !a.none())) return fail("groups of an Apply that is no LATERAL input, or without their values", at);
                if (!a.input()) {
                    // A LATERAL input of an unplanned block: its frame over the block's row.
                    if (!outer.block) return fail("an Apply without input outside an unplanned block", at);
                    LOGOS_TRY_VOID(opt_scalars(a.corr(), over(*outer.block), at + ".corr"));
                    Scope in = over(0);
                    in.frames.push_back(a.corr() ? a.corr()->size() : *outer.block);
                    LOGOS_TRY_VOID(rel(a.inner(), at + ".inner", in));
                    const size_t ni = anti ? 0 : width(a.inner());
                    if (ni != w) return fail(std::format("{} columns of an inner of {}", w, ni), at);
                    if (!anti) { LOGOS_TRY_VOID(same_types(a.inner(), 0, ni)); }
                    if (a.pred()) return fail("a predicate of an Apply without input", at);
                    if (const auto g = a.groups()) {
                        LOGOS_TRY_VOID(opt_scalars(a.vals(), over(*outer.block), at + ".vals"));
                        LOGOS_TRY_VOID(opt_scalars(a.none(), over(0), at + ".none"));
                        LOGOS_TRY(const size_t ng, input(*g, "groups"));
                        if (ng != a.vals()->size() + w || a.none()->size() != w) {
                            return fail(std::format("groups of {} columns by {} values, and {} without a group, for {} columns", ng, a.vals()->size(), a.none()->size(), w), at);
                        }
                    }
                    return {};
                }
                LOGOS_TRY(const size_t n, input(*a.input(), "input"));
                LOGOS_TRY_VOID(opt_scalars(a.corr(), over(n), at + ".corr"));
                Scope in = over(0);
                in.frames.push_back(a.corr() ? a.corr()->size() : n);
                LOGOS_TRY_VOID(rel(a.inner(), at + ".inner", in));
                const size_t ni = anti ? 0 : width(a.inner());
                if (n + ni != w) return fail(std::format("{} columns of an input of {} and an inner of {}", w, n, ni), at);
                LOGOS_TRY_VOID(same_types(*a.input(), 0, n));
                if (!anti) { LOGOS_TRY_VOID(same_types(a.inner(), n, ni)); }
                return opt_scalar(a.pred(), over(w), at + ".pred");
            }});
    }
};

// ---- The printer.

class Printer {
public:
    explicit Printer(const Names& n): n_(n) {}

    std::string rel_tree(ir::Rel::Ref r)
    {
        count(r);
        line(r, 0);
        return std::move(out_);
    }

    std::string result(ir::Result::Ref r)
    {
        count(r.body());
        std::string head = "Result";
        if (auto ks = r.keys()) head += " order " + keys(*ks, r.desc(), r.nulls_first());
        if (auto o = r.offset()) head += " offset " + scalar(*o);
        if (auto l = r.limit()) head += " limit " + scalar(*l);
        if (r.ties()) head += " with ties";
        if (auto lk = r.locking()) head += std::format(" locking {}", *lk);
        out_ += head + "\n";
        line(r.body(), 1);
        return std::move(out_);
    }

    std::string scalar_tree(ir::Scalar::Ref s)
    {
        out_ = scalar(s) + "\n";
        const auto subs = std::exchange(subs_, {});
        for (const auto& q: subs) count(q);
        for (size_t k = 0; k < subs.size(); k++) {
            out_ += std::format("  @{}:\n", k + 1);
            line(subs[k], 2);
        }
        return std::move(out_);
    }

private:
    const Names& n_;
    std::string out_;
    std::map<const void*, int> parents_;   // a node's parents (relations named twice: labelled)
    std::map<const void*, int> labels_;
    int next_label_ = 1;
    std::vector<ir::Rel::Ref> subs_;      // the subqueries of the line being printed

    std::string type(int64_t t) const
    {
        const SqlType st = unpack(t);
        return n_.type ? n_.type(st) : type_name(st);
    }

    std::string types(logos::idl::SeqRef<int64_t> ts) const
    {
        std::string r = "(";
        for (size_t i = 0; i < ts.size(); i++) r += (i ? ", " : "") + type(ts[i]);
        return r + ")";
    }

    static std::string or_default(const std::function<std::string(uint32_t)>& f, const char* p, uint32_t i)
    {
        return f ? f(i) : std::format("{}{}", p, i);
    }

    // The relations under `r` named by two parents (a scalar's subquery counted too).
    void count(ir::Rel::Ref r)
    {
        if (!r) return;
        if (parents_[r.id()]++ > 0) return;
        for_inputs(r, [&](ir::Rel::Ref in) { count(in); });
    }

    template <class F> void for_inputs(ir::Rel::Ref r, F&& f)
    {
        r.visit(Over{
            [&](const ir::Values::Ref&) {}, [&](const ir::Get::Ref&) {},
            [&](const ir::Filter::Ref& x) { f(x.input()); }, [&](const ir::Map::Ref& x) { f(x.input()); },
            [&](const ir::Join::Ref& x) {
                for (size_t i = 0; i < x.inputs().size(); i++) f(x.inputs()[i]);
            },
            [&](const ir::Reduce::Ref& x) { f(x.input()); }, [&](const ir::Distinct::Ref& x) { f(x.input()); },
            [&](const ir::TopK::Ref& x) { f(x.input()); }, [&](const ir::Window::Ref& x) { f(x.input()); },
            [&](const ir::FlatMap::Ref& x) { f(x.input()); },
            [&](const ir::SetOp::Ref& x) {
                for (size_t i = 0; i < x.inputs().size(); i++) f(x.inputs()[i]);
            },
            [&](const ir::LetRec::Ref& x) {
                for (size_t i = 0; i < x.bindings().size(); i++) {
                    f(x.bindings()[i].init());
                    if (const auto step = x.bindings()[i].step()) f(*step);
                }
                if (auto b = x.body()) f(*b);
            },
            [&](const ir::Apply::Ref& x) {
                if (auto in = x.input()) f(*in);
                f(x.inner());
                if (auto g = x.groups()) f(*g);
            },
            [&](const ir::Program::Ref& x) {
                for (size_t i = 0; i < x.inputs().size(); i++) f(x.inputs()[i]);
            }});
    }

    std::string scalars(logos::idl::SeqRef<ir::Scalar> xs)
    {
        std::string r;
        for (size_t i = 0; i < xs.size(); i++) r += (i ? ", " : "") + scalar(xs[i]);
        return r;
    }

    std::string keys(logos::idl::SeqRef<ir::Scalar> ks, std::optional<std::span<const uint8_t>> desc,
                     std::optional<std::span<const uint8_t>> nf)
    {
        std::string r;
        for (size_t i = 0; i < ks.size(); i++) {
            r += (i ? ", " : "") + scalar(ks[i]);
            if (desc && i < desc->size() && (*desc)[i]) r += " desc";
            if (nf && i < nf->size() && (*nf)[i]) r += " nulls first";
        }
        return r;
    }

    // A scalar's details beyond its kind's: the run-time number, flags.
    template <class R> static std::string details(const R& x)
    {
        std::string r;
        if (auto f = x.index()) r += std::format(" index={}", *f);
        if (x.neg().value_or(0)) r += " not";
        if (x.flag().value_or(0)) r += " flag";
        return r.empty() ? r : "{" + r.substr(1) + "}";
    }

    std::string scalar(ir::Scalar::Ref x)
    {
        if (!x) return "?";
        return x.visit(Over{
            [&](const ir::Col::Ref& c) { return std::format("#{}", c.i()); },
            [&](const ir::Outer::Ref& o) { return std::string(o.depth().value_or(1), '^') + std::to_string(o.i()); },
            [&](const ir::Lit::Ref& l) { return or_default(n_.value, "v", l.v()) + "::" + type(l.ty()); },
            [&](const ir::Param::Ref& p) { return std::format("${}", p.n() + 1); },
            [&](const ir::Call::Ref& c) {
                std::string f = c.ufn() ? or_default(n_.ufn, "ufn", *c.ufn())
                              : c.dl()  ? std::format("dl{}", *c.dl())
                                        : or_default(n_.func, "fn", c.func().value_or(0));
                return f + details(c) + "(" + scalars(c.args()) + ")";
            },
            [&](const ir::Case::Ref& c) {
                std::string r = "CASE" + details(c) + "(" + scalars(c.args());
                if (auto e = c.otherwise()) r += " ELSE " + scalar(*e);
                return r + ")";
            },
            [&](const ir::Cast::Ref& c) { return "(" + scalar(c.arg()) + ")::" + type(c.ty()) + details(c); },
            [&](const ir::Test::Ref& t) {
                static const char* const ops[] = {"?", "IS NULL", "IS BOOL", "IS DISTINCT", "IN", "LIKE", "ANY"};
                return std::format("{}{}({})", ops[t.op() <= 6 ? t.op() : 0], details(t), scalars(t.args()));
            },
            [&](const ir::Sub::Ref& q) {
                static const char* const ops[] = {"?", "EXISTS", "SCALAR", "IN", "ARRAY"};
                subs_.push_back(q.rel());
                std::string r = std::format("{}{}(@{}", ops[q.op() <= 4 ? q.op() : 0], details(q), subs_.size());
                if (auto l = q.lhs()) r += "; " + scalar(*l);
                if (auto it = q.items()) r += "; (" + scalars(*it) + ")";
                if (auto c = q.corr()) r += "; corr " + scalars(*c);
                return r + ")";
            },
            [&](const ir::Slot::Ref& s) { return std::format("slot{}.{}", s.of(), s.index().value_or(-1)); },
            [&](const ir::JsonExpr::Ref& j) {
                std::string r = std::format("JSON{}#{}({}", details(j), j.spec(), scalars(j.args()));
                if (auto l = j.lhs()) r += " EMPTY " + scalar(*l);
                if (auto e = j.otherwise()) r += " ERROR " + scalar(*e);
                return r + ")";
            }});
    }

    std::string agg(ir::Agg::Ref a)
    {
        std::string r = (n_.agg ? n_.agg(a.func()) : std::format("agg{}", a.func())) + "(";
        if (a.distinct().value_or(0)) r += "DISTINCT ";
        if (auto x = a.arg()) r += scalar(*x);
        if (auto x = a.arg2()) r += ", " + scalar(*x);
        if (auto o = a.order()) r += " ORDER BY " + keys(*o, a.desc(), a.nulls_first());
        if (auto d = a.direct()) r += " DIRECT " + scalars(*d);
        r += ")";
        if (auto f = a.filter()) r += " FILTER " + scalar(*f);
        return r;
    }

    std::string head(ir::Rel::Ref r)
    {
        std::string h = rel_kind(r);
        h += r.visit(Over{
            [&](const ir::Values::Ref& v) -> std::string {
                if (v.unit()) return " unit";
                std::string s;
                const auto rows = *v.rows();
                for (size_t i = 0; i < rows.size(); i++) s += " (" + scalars(rows[i].items()) + ")";
                return s;
            },
            [&](const ir::Get::Ref& g) -> std::string {
                std::string s = g.table() ? " " + or_default(n_.table, "t", *g.table())
                              : g.ext()   ? " " + or_default(n_.ext, "x", *g.ext())
                              : g.dl()    ? std::format(" dl{}", *g.dl())
                                          : std::format(" work {}", g.work().value_or(0));
                if (auto i = g.index()) s += std::format(" index {}", *i);
                if (auto b = g.bind_cols()) {
                    s += " bind (";
                    for (size_t i = 0; i < b->size(); i++) s += (i ? ", " : "") + std::to_string((*b)[i]);
                    s += ")";
                }
                if (auto k = g.keys()) s += " = (" + scalars(*k) + ")";
                if (auto lo = g.lo()) s += (g.strict().value_or(0) & 1 ? " > " : " >= ") + scalar(*lo);
                if (auto hi = g.hi()) s += (g.strict().value_or(0) & 2 ? " < " : " <= ") + scalar(*hi);
                if (auto in = g.in_items()) s += " in (" + scalars(*in) + ")";
                if (auto gi = g.gin()) s += std::format(" gin {}", *gi);
                if (auto p = g.part()) s += std::format(" part {}", *p);
                if (auto p = g.pattern()) s += std::format(" pattern {}", *p);
                return s;
            },
            [&](const ir::Filter::Ref& f) -> std::string { return " " + scalar(f.pred()); },
            [&](const ir::Map::Ref& m) -> std::string { return " " + scalars(m.scalars()); },
            [&](const ir::Join::Ref& j) -> std::string {
                static const char* const kinds[] = {"inner", "cross", "left", "right", "full"};
                std::string s = std::format(" {}", j.kind() <= 4 ? kinds[j.kind()] : "?");
                if (j.unplanned()) s += j.pair() ? " pair" : j.dl() ? " datalog" : j.kind() <= 1 ? " block" : " unplanned";
                if (j.bind()) s += " bind";
                if (auto ps = j.preds()) s += " where " + scalars(*ps);
                if (auto l = j.lkeys()) s += " hash (" + scalars(*l) + ") = (" + scalars(*j.rkeys()) + ")";
                if (auto p = j.pred()) s += " on " + scalar(*p);
                return s;
            },
            [&](const ir::Reduce::Ref& g) -> std::string {
                std::string s;
                if (auto k = g.keys()) s += " keys " + scalars(*k);
                if (auto as = g.aggs()) {
                    s += " aggs ";
                    for (size_t i = 0; i < as->size(); i++) s += (i ? ", " : "") + agg((*as)[i]);
                }
                if (g.count_rows()) s += " count_rows";
                return s;
            },
            [&](const ir::Distinct::Ref& d) -> std::string {
                std::string s = d.on() ? std::format(" on {}", *d.on()) : std::string();
                if (auto k = d.keys()) s += " (" + scalars(*k) + ")";
                return s;
            },
            [&](const ir::TopK::Ref& t) -> std::string {
                std::string s;
                if (auto k = t.keys()) s += " order " + keys(*k, t.desc(), t.nulls_first());
                if (auto o = t.offset()) s += " offset " + scalar(*o);
                if (auto l = t.limit()) s += " limit " + scalar(*l);
                if (t.ties()) s += " with ties";
                if (t.presorted()) s += " presorted";
                return s;
            },
            [&](const ir::Window::Ref& wn) -> std::string {
                std::string s;
                const auto sp = wn.specs();
                for (size_t i = 0; i < sp.size(); i++) {
                    auto f = sp[i];
                    s += std::format("{} win{}(", i ? "," : "", f.func());
                    if (auto a = f.args()) s += scalars(*a);
                    if (auto a = f.agg()) s += agg(*a);
                    if (auto p = f.partition()) s += " PARTITION BY " + scalars(*p);
                    if (auto o = f.order()) s += " ORDER BY " + keys(*o, f.desc(), f.nulls_first());
                    if (auto m = f.mode(); m && *m) {
                        s += std::format(" frame {} {}", *m, f.start().value_or(0));
                        if (auto x = f.start_n()) s += " " + scalar(*x);
                        s += std::format(" {}", f.end().value_or(0));
                        if (auto x = f.end_n()) s += " " + scalar(*x);
                        if (auto e = f.exclude(); e && *e) s += std::format(" exclude {}", char(*e));
                    }
                    s += ")";
                }
                return " " + s.substr(s.starts_with(" ") ? 1 : 0);
            },
            [&](const ir::FlatMap::Ref& f) -> std::string {
                std::string s;
                if (auto ss = f.srfs()) {
                    for (size_t i = 0; i < ss->size(); i++) {
                        auto sr = (*ss)[i];
                        s += std::format("{} srf{}(", i ? "," : "", sr.kind());
                        if (auto a = sr.args()) s += scalars(*a);
                        s += ")";
                    }
                }
                if (auto rg = f.range()) {
                    s += std::string(f.series() ? " series" : f.unnest() ? " unnest" : " range") + " (" + scalars(*rg) + ")";
                }
                return s;
            },
            [&](const ir::SetOp::Ref& so) -> std::string {
                static const char* const ops[] = {"?", "union", "intersect", "except"};
                return std::format(" {}{}", ops[so.op() <= 3 ? so.op() : 0], so.all() ? " all" : "");
            },
            [&](const ir::LetRec::Ref& lr) -> std::string {
                std::string s;
                for (size_t i = 0; i < lr.bindings().size(); i++) {
                    auto b = lr.bindings()[i];
                    s += std::format("{} {}{}{} {}", i ? "," : "", b.work(), b.name() ? " " : "", b.name().value_or(""), b.merge() == 0 ? "set" : b.merge() == 1 ? "bag" : "lattice");
                    if (b.group()) s += std::format(" of group {}", *b.group());
                    if (b.whole()) s += " whole";
                    for (size_t c = 0; b.choice() && c < b.choice()->size(); c++) s += (*b.choice())[c] < 0 ? ";" : std::format("{}{}", c == 0 || (*b.choice())[c - 1] < 0 ? " key " : ",", (*b.choice())[c]);
                }
                return s;
            },
            [&](const ir::Program::Ref& g) -> std::string { return std::format(" of {} bytes", g.text().size()); },
            [&](const ir::Apply::Ref& a) -> std::string {
                std::string s = a.kind() == 2 ? " left" : a.kind() == 5 ? " anti" : " inner";
                if (!a.input()) s += " lateral";
                if (auto c = a.corr()) s += " corr " + scalars(*c);
                if (auto p = a.pred()) s += " on " + scalar(*p);
                if (auto v = a.vals()) s += " or groups by " + scalars(*v);
                return s;
            }});
        return h;
    }

    void line(ir::Rel::Ref r, int depth, std::string_view tag = {})
    {
        const std::string ind(size_t(depth) * 2, ' ');
        std::string lab;
        if (parents_[r.id()] > 1) {
            if (auto it = labels_.find(r.id()); it != labels_.end()) {
                out_ += ind + std::string(tag) + std::format("#{}\n", it->second);
                return;
            }
            labels_[r.id()] = next_label_;
            lab = std::format("#{}=", next_label_++);
        }
        const auto saved = std::exchange(subs_, {});
        const std::string h = head(r);
        const auto subs = std::exchange(subs_, saved);
        out_ += ind + std::string(tag) + lab + h + " -> " + types(common(r).types) + "\n";
        for (size_t i = 0; i < subs.size(); i++) {
            count(subs[i]);
            line(subs[i], depth + 1, std::format("@{}: ", i + 1));
        }
        if (auto lr = r.get_if<ir::LetRec::Ref>()) {
            for (size_t i = 0; i < lr->bindings().size(); i++) {
                auto b = lr->bindings()[i];
                line(b.init(), depth + 1, std::format("{} init: ", b.work()));
                if (const auto step = b.step()) line(*step, depth + 1, std::format("{} step: ", b.work()));
            }
            if (auto b = lr->body()) line(*b, depth + 1, "body: ");
            return;
        }
        for_inputs(r, [&](ir::Rel::Ref in) { line(in, depth + 1); });
    }
};

}   // namespace

size_t width(ir::Rel::Ref r) noexcept
{
    if (!r) return 0;
    return common(r).types.size();
}

int64_t type_of(ir::Scalar::Ref s) noexcept
{
    if (!s) return 0;
    return s.visit([](const auto& x) -> int64_t { return x.ty(); });
}

Expected<void> verify(ir::Rel::Ref r)
{
    Verifier v;
    return v.rel(r, "", Scope{});
}

Expected<void> verify(ir::Result::Ref r)
{
    Verifier v;
    return v.result(r);
}

std::string print(ir::Rel::Ref r, const Names& n)
{
    if (!r) return "?\n";
    Printer p(n);
    return p.rel_tree(r);
}

std::string print(ir::Result::Ref r, const Names& n)
{
    if (!r) return "?\n";
    Printer p(n);
    return p.result(r);
}

std::string print(ir::Scalar::Ref s, const Names& n)
{
    if (!s) return "?\n";
    Printer p(n);
    return p.scalar_tree(s);
}

}   // namespace memoria::sql::l4
