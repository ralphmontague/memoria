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

#include "rules.hpp"

#include "../analyze/scalar_ops.hpp"

#include <memoria/sql/collation.hpp>
#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <charconv>
#include <format>
#include <map>
#include <optional>

namespace memoria::sql::views {

namespace {

using ee::Expr;
using ee::ExprOp;
using ee::ExprPtr;
using ee::Kind;

ExprPtr node(ExprOp op, Kind kind)
{
    auto e = std::make_shared<Expr>();
    e->op = op;
    e->kind = kind;
    return e;
}

ExprPtr functor(const char* name, Kind kind, std::vector<ExprPtr> args)
{
    auto e = node(ExprOp::functor, kind);
    e->name = name;
    e->args = std::move(args);
    return e;
}

ExprPtr outside(size_t function, Kind kind, std::vector<ExprPtr> args)
{
    auto e = functor("@outside", kind, std::move(args));
    e->value = function;
    return e;
}

ExprPtr constant(Kind kind, std::string text)
{
    auto e = node(ExprOp::constant, kind);
    e->text = std::move(text);
    return e;
}

ee::Literal condition(ExprPtr cond)
{
    ee::Literal l;
    l.kind = ee::LitKind::constraint;
    l.cond = std::move(cond);
    return l;
}

// None of the mask's bits is set.
ExprPtr none_of(ExprPtr mask, Word bits)
{
    auto of = functor("band", Kind::unsigned_, {std::move(mask), constant(Kind::unsigned_, std::to_string(bits))});
    return functor("=", Kind::boolean, {std::move(of), constant(Kind::unsigned_, "0")});
}

// A float as Datalog has it: -0 is 0.
ExprPtr no_minus(ExprPtr x)
{
    return x->kind == Kind::float_ ? functor("+", Kind::float_, {x, constant(Kind::float_, "0")}) : x;
}

ExprPtr unnamed()
{
    return node(ExprOp::unnamed, Kind::number);
}

// Whether equal values of the two types have one key.
bool keys_meet(const SqlType& a, const SqlType& b) noexcept
{
    const auto group = [](TypeId t) {
        switch (t) {
            case TypeId::int2: case TypeId::int4: return TypeId::int8;
            case TypeId::float4: return TypeId::float8;
            case TypeId::varchar: return TypeId::text;
            default: return t;
        }
    };
    switch (group(a.id)) {
        case TypeId::int8: case TypeId::float8: case TypeId::text: case TypeId::numeric: case TypeId::interval: case TypeId::bpchar:
        case TypeId::boolean: case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: case TypeId::oid:
        case TypeId::uuid: case TypeId::bytea:
            return group(a.id) == group(b.id);
        default: return false;                   // looked at pair by pair
    }
}

// A column under casts that leave its cell as it is.
std::optional<int> plain(const SExpr& e)
{
    if (e->get_kind() == BK::column) {
        return e->get_index();
    }
    if (e->get_kind() == BK::cast && same_cell(e->get_args()[0]->get_type(), e->get_type())) {
        return plain(e->get_args()[0]);
    }
    return std::nullopt;
}

class BranchRule {
public:
    struct Atom {
        RowsAt is;
        std::vector<int> at;                     // a source's column among the layout's; -1: nobody reads it
    };

    BranchRule(Query& q, const Branch& b, std::vector<Atom> atoms, Host& host): q_(q), b_(b), atoms_(std::move(atoms)), host_(host)
    {
        for (size_t a = 0; a < atoms_.size(); a++) {
            for (size_t c = 0; c < atoms_[a].at.size(); c++) {
                slots_.push_back({a, c});
            }
        }
    }

    const Layout::Column& column(int slot) const
    {
        const auto& s = slots_[size_t(slot)];
        return atoms_[s.atom].is.layout.columns[size_t(atoms_[s.atom].at[s.column])];
    }

    // Whether what it gives may be NULL.
    bool may_be_null(const SExpr& e) const
    {
        if (const auto c = plain(e)) {
            return column(*c).null.has_value();
        }
        const auto args = [&] { return std::ranges::any_of(e->get_args(), [&](const SExpr& a) { return a && may_be_null(a); }); };
        switch (e->get_kind()) {
            case BK::constant: return e->get_val().null;
            case BK::is_null: case BK::is_bool: case BK::is_distinct: return false;
            case BK::cast: return args() || e->get_args()[0]->get_type().id == TypeId::jsonb;      // JSON's null
            case BK::call:
                switch (e->get_fn()) {
                    case Fn::add: case Fn::sub: case Fn::mul: case Fn::div: case Fn::mod: case Fn::neg: case Fn::concat: case Fn::eq: case Fn::ne:
                    case Fn::lt: case Fn::le: case Fn::gt: case Fn::ge: case Fn::and_: case Fn::or_: case Fn::not_: case Fn::abs: case Fn::length:
                    case Fn::lower: case Fn::upper:
                        return args();
                    case Fn::coalesce: return std::ranges::all_of(e->get_args(), [&](const SExpr& a) { return may_be_null(a); });
                    default: return true;
                }
            default: return true;
        }
    }

    // The conditions of the branch taken in; the head comes after.
    Expected<void> body()
    {
        offsets();
        std::vector<SExpr> rest;
        for (const auto& c: b_.conds) {
            if (!equality(c)) {
                rest.push_back(c);
            }
        }
        LOGOS_TRY_VOID(order(rest));
        // Those of inputs that were made relations of their own are in their rules.
        for (const auto& c: rest) {
            LOGOS_TRY_VOID(test(c));
        }
        for (const Link& l: links_) {
            if (!l.met) {
                LOGOS_TRY_VOID(test(l.whole));
            }
        }
        return {};
    }

    // The cell of an output; its NULL's bit in `bits`.
    Expected<ExprPtr> output(const SExpr& e, const Layout::Column& to)
    {
        const Kind kind = cell_kind(to.type);
        const auto null_is = [&](Scalars::Bit b) {
            if (to.null) {
                b.bit = to.null->bit;
                bits_[to.null->cell].push_back(std::move(b));
            }
        };
        if (const auto s = plain(e)) {
            const auto& c = column(*s);
            if (c.null && !pinned(*s)) {
                null_is({0, null_of(*s)});
            }
            return cell(*s);
        }
        if (e->get_kind() == BK::constant) {
            const Value v = e->get_val();
            if (v.null && to.null) {
                always_[to.null->cell] |= Word{1} << to.null->bit;
            }
            return word(kind, v.null ? host_.scalars.cells().null(kind) : host_.scalars.cells().word(e->get_type(), v));
        }
        std::vector<size_t> places;
        LOGOS_TRY(auto x, scalar(Scalars::Gives::cell, e, &places));
        if (may_be_null(e)) {
            null_is({0, {}, size_t(x->value), std::move(places)});
        }
        return x;
    }
    // A mask of the outputs.
    ExprPtr mask(size_t cell)
    {
        const Word always = always_.contains(cell) ? always_.at(cell) : 0;
        const auto bits = bits_.find(cell);
        if (bits == bits_.end()) {
            return constant(Kind::unsigned_, std::to_string(always));
        }
        const size_t fn = host_.scalars.mask(bits->second, always);
        return outside(fn, Kind::unsigned_, asked_);
    }
    // The cells that tell its rows apart.
    std::vector<ExprPtr> ids()
    {
        std::vector<ExprPtr> r;
        for (size_t a = 0; a < atoms_.size(); a++) {
            for (const size_t c: atoms_[a].is.layout.ids) {
                r.push_back(cell(a, c));
            }
        }
        return r;
    }

    ee::Rule rule(size_t relation, std::vector<ExprPtr> head)
    {
        ee::Rule r;
        r.head.rel_id = int(relation);
        r.head.args = std::move(head);
        // First of all: a cell that is a NULL's is no value for the others.
        for (auto& [mask, bits]: not_null_) {
            r.body.push_back(condition(none_of(cell(mask.first, mask.second), bits)));
        }
        std::ranges::move(tests_, std::back_inserter(r.body));
        std::ranges::move(lets_, std::back_inserter(r.body));
        for (const size_t a: order_) {
            ee::Literal l;
            l.kind = ee::LitKind::atom;
            l.atom.rel_id = int(atoms_[a].is.relation);
            l.atom.first = forced_;
            for (size_t c = 0; c < atoms_[a].is.layout.kinds.size(); c++) {
                l.atom.args.push_back(used_.contains({a, c}) ? cell(a, c) : unnamed());
            }
            if (const auto k = keys_.find(a); k != keys_.end()) {
                l.atom.args.append_range(k->second);
            }
            r.body.push_back(std::move(l));
        }
        r.vars = int(names_.size());
        r.var_names = std::move(names_);
        return r;
    }

    // A cell as the rule has it, asked for.
    ExprPtr cell(size_t atom, size_t c)
    {
        used_.insert({atom, c});
        const size_t root = find(at(atom, c));
        if (const auto p = pins_.find(root); p != pins_.end()) {
            return p->second;
        }
        auto& v = vars_[root];
        if (!v) {
            v = variable(atoms_[atom].is.layout.kinds[c]);
        }
        return v;
    }
    ExprPtr cell(int slot) { return cell(slots_[size_t(slot)].atom, column(slot).cell); }

private:
    struct Slot {
        size_t atom, column;
    };
    // An equality of two inputs' values that is not one of cells: the one side is computed, and the other's rows are found by it.
    struct Link {
        SExpr whole;
        SExpr side[2];
        std::vector<size_t> atoms[2];
        bool met{};
    };

    Query& q_;
    const Branch& b_;
    std::vector<Atom> atoms_;
    Host& host_;
    std::vector<Slot> slots_;
    std::vector<size_t> offsets_;                // of the atoms' cells, among all
    std::vector<size_t> up_;                     // which cells are one variable
    std::map<size_t, ExprPtr> vars_, pins_;      // by the first of those: its variable, or the constant it is
    std::set<std::pair<size_t, size_t>> used_;
    std::map<std::pair<size_t, size_t>, Word> not_null_;     // by an atom's mask
    std::vector<ee::Literal> tests_, lets_;
    std::vector<size_t> order_;
    bool forced_{};
    std::vector<Link> links_;
    std::map<size_t, std::vector<ExprPtr>> keys_;            // more cells of an atom
    std::vector<std::string> names_;             // the rule's variables
    // Of the head: the masks' bits, and all the arguments that are asked for them.
    std::map<size_t, std::vector<Scalars::Bit>> bits_;
    std::map<size_t, Word> always_;
    std::vector<ExprPtr> asked_;

    ExprPtr variable(Kind kind)
    {
        auto v = node(ExprOp::var, kind);
        v->var = int(names_.size());
        v->name = std::format("x{}", v->var);
        names_.push_back(v->name);
        return v;
    }

    void offsets()
    {
        offsets_.clear();
        size_t n = 0;
        for (const auto& a: atoms_) {
            offsets_.push_back(n);
            n += a.is.layout.kinds.size();
        }
        up_.resize(n);
        for (size_t i = 0; i < n; i++) {
            up_[i] = i;
        }
    }
    size_t at(size_t atom, size_t c) const { return offsets_[atom] + c; }
    size_t at(int slot) const { return at(slots_[size_t(slot)].atom, column(slot).cell); }
    size_t find(size_t i)
    {
        while (up_[i] != i) {
            i = up_[i] = up_[up_[i]];
        }
        return i;
    }
    bool pinned(int slot) { return pins_.contains(find(at(slot))); }

    ExprPtr word(Kind kind, Word w)
    {
        switch (kind) {
            case Kind::symbol: return constant(kind, std::string(host_.scalars.cells().symbols().text(w)));
            case Kind::float_: {
                char text[64];
                const auto end = std::to_chars(text, text + sizeof text, flow::real_of_word(w)).ptr;
                return constant(kind, std::string(text, end));
            }
            default: return constant(kind, std::to_string(flow::int_of_word(w)));
        }
    }

    // The bit that says that the slot is NULL, its mask among the arguments asked for the masks.
    NullBit null_of(int slot)
    {
        const NullBit n = *column(slot).null;
        return {argument(asked_, cell(slots_[size_t(slot)].atom, n.cell)), n.bit};
    }

    static size_t argument(std::vector<ExprPtr>& all, const ExprPtr& e)
    {
        for (size_t i = 0; i < all.size(); i++) {
            if (all[i] == e || (e->op == ExprOp::var && all[i]->op == ExprOp::var && all[i]->var == e->var)) {
                return i;
            }
        }
        all.push_back(e);
        return all.size() - 1;
    }

    void is_not_null(int slot)
    {
        if (const auto& n = column(slot).null) {
            not_null_[{slots_[size_t(slot)].atom, n->cell}] |= Word{1} << n->bit;
        }
    }

    // `column = constant` and `column = column` where cells say it, and the links; false: a condition like others.
    bool equality(const SExpr& e)
    {
        if (e->get_kind() == BK::is_null && e->get_negated() && e->get_args()[0]->get_type().id != TypeId::record) {
            if (const auto s = plain(e->get_args()[0])) {
                is_not_null(*s);
                return true;
            }
        }
        if (e->get_kind() != BK::call || e->get_fn() != Fn::eq || collate_nondeterministic(e->get_coll())) {
            return false;
        }
        const SExpr a = e->get_args()[0], b = e->get_args()[1];
        const bool cells = equal_as_cells(a->get_type(), b->get_type(), e->get_coll());
        const auto x = plain(a), y = plain(b);
        if (cells && x && y) {
            const size_t p = find(at(*x)), q = find(at(*y));
            const auto pinned_p = pins_.find(p), pinned_q = pins_.find(q);
            if (pinned_p != pins_.end() && pinned_q != pins_.end()) {
                return p == q || pinned_p->second->text == pinned_q->second->text;
            }
            use(*x);
            use(*y);
            is_not_null(*x);
            is_not_null(*y);
            if (p != q) {
                if (pinned_q != pins_.end()) {
                    up_[p] = q;
                }
                else {
                    up_[q] = p;
                }
            }
            return true;
        }
        for (const auto& [s, c]: {std::pair(x, b), std::pair(y, a)}) {
            if (!cells || !s || c->get_kind() != BK::constant || c->get_val().null) {
                continue;
            }
            const Kind kind = cell_kind(c->get_type());
            auto& cs = host_.scalars.cells();
            const Word w = cs.word(c->get_type(), c->get_val());
            const size_t p = find(at(*s));
            auto k = word(kind, w);
            if (w == cs.null(kind) || (pins_.contains(p) && pins_.at(p)->text != k->text)) {
                return false;
            }
            use(*s);
            pins_.emplace(p, std::move(k));
            return true;
        }
        Link l{e, {a, b}, {atoms_of(a), atoms_of(b)}, false};
        if (!keys_meet(a->get_type(), b->get_type()) || l.atoms[0].empty() || l.atoms[1].empty()
            || std::ranges::any_of(l.atoms[0], [&](size_t i) { return std::ranges::contains(l.atoms[1], i); })) {
            return false;
        }
        links_.push_back(std::move(l));
        return true;
    }
    void use(int slot) { used_.insert({slots_[size_t(slot)].atom, column(slot).cell}); }

    std::vector<size_t> atoms_of(const SExpr& e) const
    {
        std::vector<int> slots;
        slots_of(*e, slots);
        std::vector<size_t> r;
        for (const int s: slots) {
            if (!std::ranges::contains(r, slots_[size_t(s)].atom)) {
                r.push_back(slots_[size_t(s)].atom);
            }
        }
        std::ranges::sort(r);
        return r;
    }

    // The order that the atoms are met in, if there are links: each next one found by what was met before, and as few inputs as
    // can be made relations of their own. Without links the circuit orders them itself.
    Expected<void> order(std::vector<SExpr>& rest)
    {
        const size_t n = atoms_.size();
        for (size_t a = 0; a < n; a++) {
            order_.push_back(a);
        }
        if (links_.empty()) {
            return {};
        }
        std::vector<size_t> best;
        size_t least = ~size_t{0};
        for (size_t start = 0; start < n; start++) {
            std::vector<uint8_t> done(n);
            std::vector<size_t> way;
            size_t cost = 0;
            for (size_t next = start; next < n;) {
                done[next] = 1;
                way.push_back(next);
                size_t cheapest = ~size_t{0};
                next = n;
                for (size_t a = 0; a < n; a++) {
                    if (const size_t c = done[a] ? ~size_t{0} : cost_of(a, done); c < cheapest) {
                        cheapest = c;
                        next = a;
                    }
                }
                cost += next < n ? cheapest : 0;
            }
            cost += constants(way[0]) ? 0 : 1;
            if (cost < least) {
                least = cost;
                best = std::move(way);
            }
        }
        order_ = std::move(best);
        forced_ = true;
        std::vector<uint8_t> done(n);
        for (const size_t a: order_) {
            std::vector<std::pair<Link*, size_t>> keyed;         // the side of it that is this atom's
            for (Link& l: links_) {
                const auto mine = l.met ? std::nullopt : side_of(l, a, done);
                if (!mine) {
                    continue;
                }
                l.met = true;
                const SExpr &its = l.side[*mine], &other = l.side[1 - *mine];
                if (const auto s = plain(its); s && equal_as_cells(its->get_type(), other->get_type(), l.whole->get_coll())) {
                    LOGOS_TRY(auto x, scalar(Scalars::Gives::cell_or_none, other));
                    is_not_null(*s);
                    lets_.push_back(condition(functor("=", Kind::boolean, {cell(*s), std::move(x)})));
                    continue;
                }
                keyed.emplace_back(&l, *mine);
            }
            if (!keyed.empty()) {
                LOGOS_TRY_VOID(by_keys(a, keyed, rest));
            }
            done[a] = 1;
        }
        return {};
    }
    std::optional<size_t> side_of(const Link& l, size_t atom, const std::vector<uint8_t>& done) const
    {
        for (size_t s = 0; s < 2; s++) {
            if (l.atoms[s].size() == 1 && l.atoms[s][0] == atom && std::ranges::all_of(l.atoms[1 - s], [&](size_t a) { return done[a]; })) {
                return s;
            }
        }
        return std::nullopt;
    }
    bool constants(size_t atom)
    {
        return std::ranges::any_of(used_, [&](const auto& u) { return u.first == atom && pins_.contains(find(at(u.first, u.second))); });
    }
    size_t cost_of(size_t atom, const std::vector<uint8_t>& done)
    {
        size_t best = constants(atom) ? 100 : 10'000;
        for (const auto& u: used_) {
            if (u.first == atom && std::ranges::any_of(used_, [&](const auto& o) { return done[o.first] && find(at(o.first, o.second)) == find(at(u.first, u.second)); })) {
                best = 0;
            }
        }
        size_t made = 0;
        for (const Link& l: links_) {
            if (const auto s = side_of(l, atom, done)) {
                const SExpr &its = l.side[*s], &other = l.side[1 - *s];
                if (plain(its) && equal_as_cells(its->get_type(), other->get_type(), l.whole->get_coll())) {
                    best = 0;
                }
                else {
                    made = 10;
                }
            }
        }
        return made ? made : best;
    }

    // The atom's input as a relation with keys: its cells, and the values that the links ask for, computed. The conditions that are
    // of it alone go with it.
    Expected<void> by_keys(size_t a, std::span<const std::pair<Link*, size_t>> links, std::vector<SExpr>& rest)
    {
        const Layout from = atoms_[a].is.layout;
        Branch b;
        std::vector<int> map(slots_.size(), -1);
        b.from.push_back({});
        for (size_t s = 0; s < slots_.size(); s++) {
            if (slots_[s].atom == a) {
                map[s] = int(slots_[s].column);
            }
        }
        std::vector<SExpr> mine;
        std::erase_if(rest, [&](const SExpr& c) {
            const auto of = atoms_of(c);
            const bool its = of.size() == 1 && of[0] == a;
            if (its) {
                mine.push_back(remap(c, map));
            }
            return its;
        });
        b.conds = std::move(mine);
        BranchRule inner(q_, b, {atoms_[a]}, host_);
        LOGOS_TRY_VOID(inner.body());
        std::vector<ExprPtr> head;
        for (size_t c = 0; c < from.kinds.size(); c++) {
            head.push_back(inner.cell(0, c));
        }
        std::vector<Kind> kinds = from.kinds;
        for (const auto& [l, side]: links) {
            LOGOS_TRY(auto k, inner.scalar(Scalars::Gives::key, remap(l->side[side], map)));
            head.push_back(std::move(k));
            kinds.push_back(Kind::symbol);
        }
        LOGOS_TRY(const size_t relation, host_.relation(std::format("{} by keys", host_.name), kinds));
        LOGOS_TRY_VOID(host_.rule(inner.rule(relation, std::move(head))));
        atoms_[a].is.relation = relation;        // its cells have their places there
        for (const auto& [l, side]: links) {
            LOGOS_TRY(auto x, scalar(Scalars::Gives::key, l->side[1 - side]));
            auto k = variable(Kind::symbol);
            keys_[a].push_back(k);
            lets_.push_back(condition(functor("=", Kind::boolean, {k, std::move(x)})));
        }
        return {};
    }

    // `e` as a call: of the cells that it reads, and the masks that say which of them are NULL. `places`: where these are among the
    // arguments asked for the masks.
    Expected<ExprPtr> scalar(Scalars::Gives gives, const SExpr& e, std::vector<size_t>* places = nullptr)
    {
        std::vector<int> slots;
        slots_of(*e, slots);
        std::ranges::sort(slots);
        slots.erase(std::ranges::unique(slots).begin(), slots.end());
        std::vector<int> map(slots_.size(), -1);
        std::vector<Scalars::Column> row;
        std::vector<ExprPtr> args;
        for (const int s: slots) {
            map[size_t(s)] = int(args.size());
            row.push_back({column(s).type, {}});
            args.push_back(cell(s));
        }
        for (size_t i = 0; i < slots.size(); i++) {
            const int s = slots[i];
            if (const auto& n = column(s).null; n && !pinned(s)) {
                const auto m = cell(slots_[size_t(s)].atom, n->cell);
                const auto have = std::find(args.begin() + ptrdiff_t(slots.size()), args.end(), m);
                row[i].null = NullBit{size_t(have - args.begin()), n->bit};
                if (have == args.end()) {
                    args.push_back(m);
                }
            }
        }
        LOGOS_TRY(const size_t fn, host_.scalars.function(gives, remap(e, map), std::move(row), q_.pool, host_.view));
        if (places) {
            for (const auto& x: args) {
                places->push_back(argument(asked_, x));
            }
        }
        const Kind kind = gives == Scalars::Gives::truth ? Kind::boolean : gives == Scalars::Gives::key ? Kind::symbol : cell_kind(e->get_type());
        return outside(fn, kind, std::move(args));
    }

    Expected<void> test(const SExpr& e)
    {
        LOGOS_TRY(auto x, scalar(Scalars::Gives::truth, e));
        tests_.push_back(condition(std::move(x)));
        return {};
    }
};

class Maker {
public:
    Maker(Query& q, Host& host): q_(q), host_(host) {}

    Expected<RowsAt> run()
    {
        for (size_t p = 0; p < q_.parts.size(); p++) {
            LOGOS_TRY(auto made, q_.parts[p].is_program ? program(q_.parts[p]) : part(q_.parts[p], p));
            made_.push_back(std::move(made));
        }
        return std::move(made_.back());
    }

private:
    Query& q_;
    Host& host_;
    std::vector<RowsAt> made_;

    Expected<RowsAt> program(const Part& p)
    {
        std::vector<RowsAt> tables;
        for (const size_t t: p.tables) {
            tables.push_back(made_[t]);
        }
        return host_.program(p.program, tables, p.types);
    }

    // What the branch reads, only the columns that something asks for.
    Expected<std::vector<BranchRule::Atom>> atoms(const Branch& b)
    {
        std::vector<int> slots;
        for (const auto* es: {&b.conds, &b.outs}) {
            for (const auto& e: *es) {
                slots_of(*e, slots);
            }
        }
        std::vector<BranchRule::Atom> r;
        size_t first = 0;
        for (const Source& s: b.from) {
            BranchRule::Atom a;
            a.at.assign(s.types.size(), -1);
            std::vector<int> columns;
            for (size_t c = 0; c < s.types.size(); c++) {
                if (std::ranges::contains(slots, int(first + c))) {
                    a.at[c] = int(columns.size());
                    columns.push_back(int(c));
                }
            }
            first += s.types.size();
            if (s.rid) {
                LOGOS_TRY(a.is, host_.rows(s.rid, columns));
            }
            else {
                a.is = made_[s.part];
                for (size_t c = 0; c < s.types.size(); c++) {
                    a.at[c] = a.at[c] < 0 ? -1 : int(c);
                }
            }
            r.push_back(std::move(a));
        }
        return r;
    }

    Expected<RowsAt> part(const Part& p, size_t number)
    {
        std::vector<std::vector<BranchRule::Atom>> reads;
        for (const Branch& b: p.branches) {
            LOGOS_TRY(auto a, atoms(b));
            reads.push_back(std::move(a));
        }
        std::vector<bool> nullable(p.types.size());
        for (size_t i = 0; i < p.branches.size() && !p.set; i++) {
            const BranchRule b(q_, p.branches[i], reads[i], host_);
            for (size_t c = 0; c < p.types.size(); c++) {
                nullable[c] = nullable[c] || b.may_be_null(p.branches[i].outs[c]);
            }
        }
        std::vector<SqlType> types = p.types;
        for (auto& t: types) {
            t = t.id == TypeId::unknown ? SqlType{TypeId::text} : t;
        }
        RowsAt made{0, Layout::of(types, nullable)};
        Layout& l = made.layout;
        const bool one = p.branches.size() == 1;
        // The cells that tell rows apart, by their kinds: those of a branch that has fewer are filled up.
        std::map<Kind, size_t> most;
        std::vector<std::vector<ExprPtr>> heads;
        std::vector<std::vector<ExprPtr>> ids;
        std::vector<BranchRule> rules;
        rules.reserve(p.branches.size());
        for (size_t i = 0; i < p.branches.size(); i++) {
            BranchRule& r = rules.emplace_back(q_, p.branches[i], std::move(reads[i]), host_);
            LOGOS_TRY_VOID(r.body());
            std::vector<ExprPtr> head(l.shown);
            for (size_t c = 0; c < l.columns.size(); c++) {
                LOGOS_TRY(auto x, r.output(p.branches[i].outs[c], l.columns[c]));
                head[l.columns[c].cell] = p.set ? no_minus(std::move(x)) : std::move(x);
            }
            for (size_t c = 0; c < l.shown; c++) {
                head[c] = head[c] ? head[c] : r.mask(c);
            }
            std::vector<ExprPtr> own;
            if (!p.set) {
                for (auto& x: r.ids()) {
                    if (x->op == ExprOp::constant) {
                        continue;
                    }
                    const auto is_it = [&](const ExprPtr& h) { return h->op == ExprOp::var && h->var == x->var; };
                    if (const auto shown = std::ranges::find_if(head, is_it); one && shown != head.end()) {
                        if (!std::ranges::contains(l.ids, size_t(shown - head.begin()))) {
                            l.ids.push_back(size_t(shown - head.begin()));
                        }
                    }
                    else if (std::ranges::none_of(own, is_it)) {
                        own.push_back(std::move(x));
                    }
                }
            }
            std::map<Kind, size_t> n;
            for (const auto& x: own) {
                n[x->kind]++;
            }
            for (const auto& [k, count]: n) {
                most[k] = std::max(most[k], count);
            }
            heads.push_back(std::move(head));
            ids.push_back(std::move(own));
        }
        for (const auto& [k, n]: most) {
            for (size_t i = 0; i < n; i++) {
                l.ids.push_back(l.kinds.size());
                l.kinds.push_back(k);
            }
        }
        const bool numbered = !one && !p.set;
        if (numbered) {
            l.ids.push_back(l.kinds.size());
            l.kinds.push_back(Kind::number);
        }
        if (p.set) {
            l.is_set();
        }
        LOGOS_TRY(made.relation, host_.relation(number + 1 == q_.parts.size() ? host_.name : std::format("{} {}", host_.name, number + 1), l.kinds));
        for (size_t i = 0; i < rules.size(); i++) {
            auto& head = heads[i];
            for (const auto& [k, n]: most) {
                size_t have = 0;
                for (auto& x: ids[i]) {
                    if (x->kind == k) {
                        head.push_back(std::move(x));
                        x = unnamed();
                        x->kind = Kind::boolean;                 // of no cell
                        have++;
                    }
                }
                for (; have < n; have++) {
                    head.push_back(constant(k, k == Kind::symbol ? "" : "0"));
                }
            }
            if (numbered) {
                head.push_back(constant(Kind::number, std::to_string(i)));
            }
            LOGOS_TRY_VOID(host_.rule(rules[i].rule(made.relation, std::move(head))));
        }
        return made;
    }
};

}

ee::Rule taking(const RowsAt& from, std::span<const Taken> columns, size_t to, Scalars& scalars)
{
    ee::Rule r;
    r.head.rel_id = int(to);
    ee::Literal l;
    l.kind = ee::LitKind::atom;
    l.atom.rel_id = int(from.relation);
    for (size_t c = 0; c < from.layout.kinds.size(); c++) {
        l.atom.args.push_back(unnamed());
    }
    const auto cell = [&](size_t c) {
        ExprPtr& x = l.atom.args[c];
        if (x->op == ExprOp::unnamed) {
            x = node(ExprOp::var, from.layout.kinds[c]);
            x->var = r.vars++;
            x->name = std::format("x{}", x->var);
            r.var_names.push_back(x->name);
        }
        return x;
    };
    std::map<size_t, Word> not_null;
    for (const Taken& t: columns) {
        const auto& c = from.layout.columns[t.column];
        auto x = cell(c.cell);
        if (c.null && t.instead) {
            x = outside(scalars.instead(c.null->bit, t.key, t.instead), x->kind, {x, cell(c.null->cell)});
        }
        else if (c.null) {
            not_null[c.null->cell] |= Word{1} << c.null->bit;
        }
        r.head.args.push_back(no_minus(std::move(x)));
    }
    for (const auto& [mask, bits]: not_null) {
        r.body.push_back(condition(none_of(cell(mask), bits)));
    }
    r.body.push_back(std::move(l));
    return r;
}

Expected<RowsAt> rules_of(Query& q, Host& host)
{
    return Maker(q, host).run();
}

}
