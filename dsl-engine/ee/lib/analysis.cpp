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

#include <memoria/ee/analysis.hpp>

#include <algorithm>
#include <bit>
#include <format>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

namespace memoria::ee {

namespace {

enum class FClass { arith, bits, logic, cmp_eq, cmp_ord, cat, strlen, substr, ord, to_number, to_string,
                    to_unsigned, to_float, match, boolean, negate, autoinc, pack, rec_field, bits_of, lot, path, steps, len, up, common };

struct FunctorInfo {
    FClass cls;
    int min_args;
    int max_args;   // -1: any
};

const std::map<std::string, FunctorInfo, std::less<>>& functors()
{
    static const std::map<std::string, FunctorInfo, std::less<>> f{
        {"+", {FClass::arith, 2, 2}}, {"-", {FClass::arith, 2, 2}}, {"*", {FClass::arith, 2, 2}},
        {"/", {FClass::arith, 2, 2}}, {"%", {FClass::arith, 2, 2}}, {"^", {FClass::arith, 2, 2}},
        {"neg", {FClass::arith, 1, 1}}, {"min", {FClass::arith, 1, -1}}, {"max", {FClass::arith, 1, -1}},
        {"band", {FClass::bits, 2, 2}}, {"bor", {FClass::bits, 2, 2}}, {"bxor", {FClass::bits, 2, 2}},
        {"bshl", {FClass::bits, 2, 2}}, {"bshr", {FClass::bits, 2, 2}}, {"bshru", {FClass::bits, 2, 2}},
        {"bnot", {FClass::bits, 1, 1}},
        {"land", {FClass::logic, 2, 2}}, {"lor", {FClass::logic, 2, 2}}, {"lxor", {FClass::logic, 2, 2}},
        {"lnot", {FClass::logic, 1, 1}},
        {"=", {FClass::cmp_eq, 2, 2}}, {"!=", {FClass::cmp_eq, 2, 2}},
        {"<", {FClass::cmp_ord, 2, 2}}, {"<=", {FClass::cmp_ord, 2, 2}},
        {">", {FClass::cmp_ord, 2, 2}}, {">=", {FClass::cmp_ord, 2, 2}},
        {"cat", {FClass::cat, 1, -1}}, {"strlen", {FClass::strlen, 1, 1}}, {"substr", {FClass::substr, 3, 3}},
        {"ord", {FClass::ord, 1, 1}}, {"to_number", {FClass::to_number, 1, 1}},
        {"to_string", {FClass::to_string, 1, 1}}, {"to_unsigned", {FClass::to_unsigned, 1, 1}},
        {"to_float", {FClass::to_float, 1, 1}},
        {"match", {FClass::match, 2, 2}}, {"contains", {FClass::match, 2, 2}},
        {"true", {FClass::boolean, 0, 0}}, {"false", {FClass::boolean, 0, 0}},
        {"not", {FClass::negate, 1, 1}},
        // bits(w, s): the length of a code; lot(w, seed, ..): a number for a draw (docs/deem-values-design.md).
        {"bits", {FClass::bits_of, 2, 2}}, {"lot", {FClass::lot, 2, -1}},
        {"path", {FClass::path, 1, 2}}, {"steps", {FClass::steps, 1, 1}}, {"len", {FClass::len, 1, 1}}, {"up", {FClass::up, 2, 2}},
        {"common", {FClass::common, 2, 2}},
        // range(from, to[, step]): the values, one tuple each; only as `X = range(...)`.
        {"range", {FClass::arith, 2, 3}},
        {"autoinc", {FClass::autoinc, 0, 0}},
        // The records' (docs/sql-engine-design.md, 5.2.1, V7.2): the reader's lowering makes them.
        {"@pack", {FClass::pack, 0, -1}},
        {"@rf", {FClass::rec_field, 2, 2}},
        // @text(value, "type"): the text of a symbol that is a value of somebody's type (circuit/outside.hpp).
        {"@text", {FClass::cat, 2, 2}},
    };
    return f;
}

bool numeric(Kind k) noexcept { return k == Kind::number || k == Kind::unsigned_ || k == Kind::float_; }

// Every expression of a literal list, and the atoms, in order; into aggregates too.
void for_each_expr(const ExprPtr& e, const std::function<void(const ExprPtr&)>& f);
void for_each_expr(const std::vector<Literal>& body, const std::function<void(const ExprPtr&)>& f)
{
    for (const auto& l: body) {
        if (l.kind == LitKind::constraint) {
            for_each_expr(l.cond, f);
        }
        else {
            for (const auto& a: l.atom.args) {
                for_each_expr(a, f);
            }
        }
    }
}
void for_each_expr(const ExprPtr& e, const std::function<void(const ExprPtr&)>& f)
{
    if (!e) {
        return;
    }
    f(e);
    for (const auto& a: e->args) {
        for_each_expr(a, f);
    }
    for_each_expr(e->body, f);
}

void for_each_atom(std::vector<Literal>& body, const std::function<void(Atom&, LitKind)>& f);
void for_each_atom_in(const ExprPtr& e, const std::function<void(Atom&, LitKind)>& f)
{
    if (!e) {
        return;
    }
    for (const auto& a: e->args) {
        for_each_atom_in(a, f);
    }
    if (e->op == ExprOp::aggregate) {
        for_each_atom(e->body, f);
    }
}
void for_each_atom(std::vector<Literal>& body, const std::function<void(Atom&, LitKind)>& f)
{
    for (auto& l: body) {
        if (l.kind == LitKind::constraint) {
            for_each_atom_in(l.cond, f);
        }
        else {
            f(l.atom, l.kind);
            for (const auto& a: l.atom.args) {
                for_each_atom_in(a, f);
            }
        }
    }
}

class RuleChecker {
public:
    RuleChecker(const Program& p, Rule& r, const std::string& file): p_(p), r_(r), file_(file) {}

    std::optional<std::string> run()
    {
        if (auto e = lift_seeds(r_.body)) {
            return e;
        }
        number_vars();
        if (auto e = resolve_atoms()) {
            return e;
        }
        if (auto e = place_records()) {
            return e;
        }
        if (auto e = type_rule()) {
            return e;
        }
        if (auto e = check_records()) {
            return e;
        }
        if (auto e = check_grounded()) {
            return e;
        }
        return std::nullopt;
    }

private:
    std::string err(Loc l, const std::string& what) const
    {
        return std::format("{}:{}:{}: {}", file_, l.line, l.column, what);
    }

    // `_ = pick w by a, b : {..}` is `s = lot(1, a, b), _ = pick w by s : {..}`: what it is drawn by is one number, bound outside.
    std::optional<std::string> lift_seeds(std::vector<Literal>& body)
    {
        std::vector<Literal> more;
        std::optional<std::string> error;
        std::function<void(const ExprPtr&)> look = [&](const ExprPtr& e) {
            if (!e || error) {
                return;
            }
            for (const auto& a: e->args) {
                look(a);
            }
            if (e->op != ExprOp::aggregate) {
                return;
            }
            error = lift_seeds(e->body);
            if (error || e->name != "pick") {
                return;
            }
            if (e->args.size() < 2) {
                error = err(e->loc, "a pick says by what it draws: `pick w by seed : {...}`");
                return;
            }
            if (e->args.size() == 2 && e->args[1]->op == ExprOp::var && e->args[1]->name.starts_with('@')) {
                return;                                 // done
            }
            const auto made = [&](ExprOp op, std::string name) {
                auto x = std::make_shared<Expr>();
                x->op = op;
                x->loc = e->loc;
                x->name = std::move(name);
                return x;
            };
            auto one = made(ExprOp::constant, "");
            one->text = "1";
            auto lot = made(ExprOp::functor, "lot");
            lot->text = "pick .. by";                   // as errors have it
            lot->args.push_back(std::move(one));
            lot->args.insert(lot->args.end(), e->args.begin() + 1, e->args.end());
            const auto by = made(ExprOp::var, std::format("@{}:{}", e->loc.line, e->loc.column));
            Literal l;
            l.kind = LitKind::constraint;
            l.cond = made(ExprOp::functor, "=");
            l.cond->args = {by, std::move(lot)};
            more.push_back(std::move(l));
            e->args.resize(1);
            e->args.push_back(by);
        };
        for (auto& l: body) {
            if (l.kind == LitKind::constraint) {
                look(l.cond);
                continue;
            }
            for (const auto& a: l.atom.args) {
                look(a);
            }
        }
        std::ranges::move(more, std::back_inserter(body));
        return error;
    }

    void number_vars()
    {
        std::map<std::string, int> ids;
        auto visit = [&](const ExprPtr& e) {
            if (e->op == ExprOp::var) {
                auto [it, fresh] = ids.emplace(e->name, int(ids.size()));
                if (fresh) {
                    r_.var_names.push_back(e->name);
                }
                e->var = it->second;
            }
        };
        for (const auto& a: r_.head.args) {
            for_each_expr(a, visit);
        }
        for_each_expr(r_.body, visit);
        r_.vars = int(ids.size());
    }

    std::optional<std::string> resolve_atoms()
    {
        std::optional<std::string> error;
        auto resolve = [&](Atom& a, LitKind) {
            if (error) {
                return;
            }
            a.rel_id = p_.find_rel(a.rel);
            if (a.rel_id < 0 && is_dates(a.rel) && p_.find_rel(a.rel.substr(DATED.size())) >= 0) {
                const std::string of = a.rel.substr(DATED.size());
                error = err(a.loc, std::format("`{}(..)` asks since when a row of a state is there, and '{}' does not keep that: `.decl {}(..) state dated`", a.rel, of, of));
                return;
            }
            if (a.rel_id < 0) {
                std::string near;
                for (const auto& n: near_names(p_, a.rel)) {
                    near += std::format("{}'{}'", near.empty() ? "; did you mean " : " or ", n);
                }
                error = err(a.loc, std::format("relation '{}' is not declared{}{}", a.rel, near, near.empty() ? "" : "?"));
                return;
            }
            const auto& d = p_.rels[size_t(a.rel_id)];
            if (a.args.size() != d.attrs.size()) {
                error = err(a.loc, std::format("relation '{}' has {} attributes, not {}", a.rel, d.attrs.size(),
                                               a.args.size()));
            }
        };
        resolve(r_.head, LitKind::atom);
        // An aggregate is bound in the body (`c = count : {...}`): one in the
        // head's arguments was not resolved, typed nor in the dependency graph
        // (M-R13: the type check read relation -1, a segfault).
        if (!error) {
            for (const auto& a: r_.head.args) {
                bool aggregate = false;
                for_each_expr(a, [&](const ExprPtr& x) { aggregate = aggregate || x->op == ExprOp::aggregate; });
                if (aggregate) {
                    error = err(a->loc.line ? a->loc : r_.loc,
                                "an aggregate in the head; bind it in the body: x = count : { ... }");
                    break;
                }
            }
        }
        for_each_atom(r_.body, resolve);
        return error;
    }

    // ---- types

    std::optional<std::string> unify(int var, Kind k, Loc at)
    {
        auto& vk = kinds_[size_t(var)];
        if (vk && *vk != k) {
            return err(at, std::format("variable {} is a {} here and a {} elsewhere", r_.var_names[size_t(var)],
                                       to_string(k), to_string(*vk)));
        }
        if (!vk) {
            vk = k;
            changed_ = true;
        }
        return std::nullopt;
    }

    // The type of records that a variable is of where it stands in an atom, or "".
    std::string record_of(int var)
    {
        std::string type;
        const auto look = [&](const Atom& a, LitKind) {
            for (size_t i = 0; i < a.args.size(); i++) {
                if (a.args[i]->op == ExprOp::var && a.args[i]->var == var && type.empty()) {
                    type = p_.rels[size_t(a.rel_id)].attrs[i].record;
                }
            }
        };
        look(r_.head, LitKind::atom);
        for_each_atom(r_.body, look);
        return type;
    }

    // The expression's kind, given what is expected of it; nullopt while unknown.
    // In the strict pass, what stays unknown is an error.
    std::optional<Kind> type(const ExprPtr& e, std::optional<Kind> expected)
    {
        if (error_) {
            return std::nullopt;
        }
        switch (e->op) {
            case ExprOp::unnamed:
                if (expected) {
                    e->kind = *expected;
                }
                return expected;
            case ExprOp::var: {
                auto& vk = kinds_[size_t(e->var)];
                if (!vk && expected) {
                    vk = expected;
                    changed_ = true;
                }
                if (vk && expected && *vk != *expected) {
                    const std::string of = *vk == Kind::number ? record_of(e->var) : std::string();
                    error_ = err(e->loc, std::format("variable {} is {}, not a {}", e->name, of.empty() ? "a " + std::string(to_string(*vk)) : std::format("of the type '{}'", of),
                                                     to_string(*expected)));
                    return std::nullopt;
                }
                if (vk) {
                    e->kind = *vk;
                }
                else if (strict_) {
                    error_ = err(e->loc, std::format("the type of variable {} is not known", e->name));
                }
                return vk;
            }
            case ExprOp::constant: {
                Kind k = e->literal_string ? Kind::symbol
                       : e->literal_float ? Kind::float_
                       : e->literal_unsigned ? Kind::unsigned_
                       : Kind::number;
                if (k == Kind::number && expected && (*expected == Kind::unsigned_ || *expected == Kind::float_)) {
                    k = *expected;
                }
                if (k == Kind::unsigned_ && expected && *expected == Kind::float_) {
                    k = *expected;
                }
                if (expected && *expected != k && *expected != Kind::boolean) {
                    error_ = err(e->loc, std::format("{} is a {}, not a {}", e->literal_string ? "\"" + e->text + "\"" : e->text,
                                                     to_string(k), to_string(*expected)));
                    return std::nullopt;
                }
                e->kind = k;
                return k;
            }
            case ExprOp::aggregate:
                return type_aggregate(e, expected);
            case ExprOp::functor:
                return type_functor(e, expected);
        }
        return std::nullopt;
    }

    std::optional<Kind> type_aggregate(const ExprPtr& e, std::optional<Kind> expected)
    {
        type_body(e->body);
        std::optional<Kind> k;
        if (e->name == "count") {
            if (!e->args.empty()) {
                error_ = err(e->loc, "count takes no target");
                return std::nullopt;
            }
            k = Kind::number;
        }
        else {
            if (e->args.empty()) {
                error_ = err(e->loc, std::format("{} needs a target: {} X : ...", e->name, e->name));
                return std::nullopt;
            }
            const auto target_expected = e->name == "mean" ? std::optional<Kind>{} : expected;
            auto tk = type(e->args[0], target_expected);
            if (e->name == "pick") {
                type(e->args[1], Kind::number);
                if (tk && *tk != Kind::number) {
                    error_ = err(e->loc, std::format("the weight of a pick is a number, and this one is a {}", to_string(*tk)));
                    return std::nullopt;
                }
            }
            if (tk && e->name != "min" && e->name != "max" && !numeric(*tk)) {
                error_ = err(e->loc, std::format("{} of a {}", e->name, to_string(*tk)));
                return std::nullopt;
            }
            k = e->name == "mean" ? std::optional<Kind>(Kind::float_) : tk;
        }
        if (k) {
            e->kind = *k;
        }
        return k;
    }

    std::optional<Kind> type_functor(const ExprPtr& e, std::optional<Kind> expected)
    {
        auto it = functors().find(e->name);
        if (it == functors().end()) {
            error_ = err(e->loc, std::format("functor '{}' is not known", e->name));
            return std::nullopt;
        }
        const auto& fi = it->second;
        const int n = int(e->args.size());
        if (n < fi.min_args || (fi.max_args >= 0 && n > fi.max_args)) {
            error_ = err(e->loc, std::format("functor '{}' takes {} arguments, not {}", e->name,
                                             fi.max_args < 0 ? std::format("{} or more", fi.min_args)
                                                             : std::to_string(fi.min_args), n));
            return std::nullopt;
        }
        // An argument is asked its kind and then told it: once done is enough, or a functor in a functor doubles the work.
        const auto done = [&](const ExprPtr& a) { return a->args.empty() && a->body.empty() ? done_.end() : done_.find(a.get()); };
        auto all = [&](std::optional<Kind> k) {
            for (auto& a: e->args) {
                if (const auto was = done(a); strict_ || was == done_.end() || was->second != k) {
                    type(a, k);
                }
            }
        };
        // The common kind of the operands: a variable's or an expression's, else a
        // constant's other than number, else the expected one, else a number.
        auto common = [&](std::optional<Kind> hint) -> std::optional<Kind> {
            std::optional<Kind> var_k, const_k;
            const bool was = std::exchange(strict_, false), by_default = std::exchange(defaults_, false);
            for (auto& a: e->args) {
                const auto was = done(a);
                auto ak = was != done_.end() ? std::optional(was->second) : type(a, std::nullopt);
                if (!ak) {
                    continue;
                }
                if (was == done_.end() && !(a->args.empty() && a->body.empty())) {
                    done_.emplace(a.get(), *ak);
                }
                if (a->op == ExprOp::constant) {
                    if (!const_k || *const_k == Kind::number) {
                        const_k = ak;
                    }
                }
                else if (!var_k) {
                    var_k = ak;
                }
            }
            strict_ = was;
            defaults_ = by_default;
            if (var_k) return var_k;
            if (const_k && *const_k != Kind::number) return const_k;
            if (hint) return hint;
            // Only number constants: a number, once nothing else can say otherwise.
            if (strict_ || defaults_) return Kind::number;
            return std::nullopt;
        };
        auto result = [&](Kind k) -> std::optional<Kind> {
            if (expected && *expected != k) {
                error_ = err(e->loc, std::format("'{}' gives a {}, not a {}", e->name, to_string(k), to_string(*expected)));
                return std::nullopt;
            }
            e->kind = k;
            return k;
        };
        switch (fi.cls) {
            case FClass::arith:
            case FClass::bits:
            case FClass::logic: {
                auto k = common(expected && numeric(*expected) ? expected : std::nullopt);
                if (!k) {
                    return std::nullopt;
                }
                if (*k == Kind::symbol && (e->name == "+" || e->name == "min" || e->name == "max")) {
                    all(k);   // `+`: Soufflé's deprecated concatenation
                    return result(Kind::symbol);
                }
                if (!numeric(*k) || (fi.cls != FClass::arith && *k == Kind::float_)) {
                    error_ = err(e->loc, std::format("'{}' of a {}", e->name, to_string(*k)));
                    return std::nullopt;
                }
                all(k);
                return result(*k);
            }
            case FClass::cmp_eq:
            case FClass::cmp_ord: {
                auto k = common(std::nullopt);
                if (k) {
                    all(k);
                }
                else if (strict_) {
                    all(std::nullopt);
                }
                return result(Kind::boolean);
            }
            case FClass::cat:
                all(Kind::symbol);
                return result(Kind::symbol);
            case FClass::strlen:
            case FClass::ord:
                all(Kind::symbol);
                return result(Kind::number);
            case FClass::bits_of:
                all(Kind::number);
                return result(Kind::number);
            case FClass::lot:
                for (size_t i = 0; i < e->args.size(); i++) {
                    type(e->args[i], i == 0 ? std::optional(Kind::number) : std::nullopt);
                }
                return result(Kind::number);
            case FClass::path:
                all(n == 1 ? Kind::symbol : Kind::number);
                return result(Kind::unsigned_);
            case FClass::steps:
            case FClass::len:
                all(Kind::unsigned_);
                return result(fi.cls == FClass::len ? Kind::number : Kind::symbol);
            case FClass::up:
                type(e->args[0], Kind::unsigned_);
                type(e->args[1], Kind::number);
                return result(Kind::unsigned_);
            case FClass::common:
                all(Kind::unsigned_);
                return result(Kind::unsigned_);
            case FClass::substr:
                type(e->args[0], Kind::symbol);
                type(e->args[1], Kind::number);
                type(e->args[2], Kind::number);
                return result(Kind::symbol);
            case FClass::to_number:
            case FClass::to_unsigned:
            case FClass::to_float:
            case FClass::to_string: {
                type(e->args[0], std::nullopt);
                const Kind k = fi.cls == FClass::to_number ? Kind::number
                             : fi.cls == FClass::to_unsigned ? Kind::unsigned_
                             : fi.cls == FClass::to_float ? Kind::float_ : Kind::symbol;
                return result(k);
            }
            case FClass::match:
                all(Kind::symbol);
                return result(Kind::boolean);
            case FClass::boolean:
                return result(Kind::boolean);
            case FClass::autoinc:
                return result(Kind::number);
            case FClass::pack: {
                // text: the record type, when the place tells it; its fields' kinds.
                auto it = p_.records.find(e->text);
                for (size_t i = 0; i < e->args.size(); i++) {
                    type(e->args[i], it != p_.records.end() && i < it->second.size() ? std::optional(it->second[i].kind)
                                                                                     : std::nullopt);
                }
                return result(Kind::number);
            }
            case FClass::rec_field: {
                type(e->args[0], Kind::number);
                type(e->args[1], Kind::number);
                // text: the field's kind, or empty: the place's.
                for (Kind k: {Kind::number, Kind::unsigned_, Kind::float_, Kind::symbol}) {
                    if (e->text == to_string(k)) return result(k);
                }
                if (expected) return result(*expected);
                if (strict_) error_ = err(e->loc, "the type of a record's field is not known");
                return std::nullopt;
            }
            case FClass::negate:
                all(Kind::boolean);
                return result(Kind::boolean);
        }
        return std::nullopt;
    }

    void type_atom(const Atom& a)
    {
        const auto& d = p_.rels[size_t(a.rel_id)];
        for (size_t i = 0; i < a.args.size(); i++) {
            type(a.args[i], d.attrs[i].kind);
        }
    }

    // Atoms first: they fix the variables' kinds; then the constraints.
    void type_body(std::vector<Literal>& body)
    {
        for (auto& l: body) {
            if (l.kind != LitKind::constraint) {
                type_atom(l.atom);
            }
        }
        for (auto& l: body) {
            if (l.kind == LitKind::constraint) {
                type(l.cond, Kind::boolean);
            }
        }
    }

    std::optional<std::string> type_rule()
    {
        kinds_.assign(size_t(r_.vars), std::nullopt);
        // Atoms first (they fix the variables), then until nothing changes, then strict. What only number constants are given to is a
        // number once nothing says otherwise, wherever in the rule that stands: `s = to_string(n), n = 1`.
        strict_ = defaults_ = false;
        for (int pass = 0; pass <= 2 * r_.vars + 1; pass++) {        // each finds a variable's at least, or is the last of its sort
            changed_ = false;
            done_.clear();
            type_body(r_.body);
            type_atom(r_.head);
            if (error_) {
                return error_;
            }
            if (!changed_ && (defaults_ || std::ranges::all_of(kinds_, [](const auto& k) { return k.has_value(); }))) {
                break;
            }
            defaults_ = !changed_;
        }
        defaults_ = false;
        strict_ = true;
        done_.clear();
        type_body(r_.body);
        type_atom(r_.head);
        return error_;
    }

    // ---- records
    //
    // A record is a number to the engines, and means something in its type only. The reader makes records of the types that their places have,
    // where it knows the relations; here the rest is looked at.

    static bool is_pack(const Expr& e) { return e.op == ExprOp::functor && e.name == "@pack"; }

    // A record made where this type is wanted.
    std::optional<std::string> place(const ExprPtr& e, const Attr& a)
    {
        if (!is_pack(*e)) {
            return std::nullopt;
        }
        if (a.record.empty()) {
            return err(e->loc, std::format("a record, where '{}' is a {}", a.name, to_string(a.kind)));
        }
        std::string type = a.record;
        if (a.record == Program::FACT) {
            // What is in a fact the reader has looked at: it knows the relation.
            return Program::is_fact_type(e->text) ? std::nullopt : std::optional(err(e->loc, "a record where a fact is wanted: `fact r(..)`"));
        }
        if (const auto adt = p_.adts.find(a.record); adt != p_.adts.end()) {
            const auto is = [&](const std::string& b) { return "$" + b == e->text; };
            if (std::ranges::none_of(adt->second, is)) {
                return err(e->loc, std::format("{} is not of the type '{}'", e->text.empty() ? "a record" : e->text, a.record));
            }
            type = e->text;
        }
        else if (!e->text.empty() && e->text != type) {
            return err(e->loc, std::format("a record of the type '{}', where '{}' is of '{}'", e->text, a.name, type));
        }
        const auto fields = p_.records.find(type);
        if (fields == p_.records.end()) {
            return std::nullopt;                 // its type is not told here
        }
        if (fields->second.size() != e->args.size()) {
            return err(e->loc, std::format("record type '{}' has {} fields, not {}", type, fields->second.size(), e->args.size()));
        }
        e->text = type;
        for (size_t i = 0; i < e->args.size(); i++) {
            if (auto wrong = place(e->args[i], fields->second[i])) {
                return wrong;
            }
        }
        return std::nullopt;
    }

    std::optional<std::string> place_records()
    {
        std::optional<std::string> error;
        const auto atom = [&](Atom& a, LitKind) {
            for (size_t i = 0; !error && i < a.args.size(); i++) {
                error = place(a.args[i], p_.rels[size_t(a.rel_id)].attrs[i]);
            }
        };
        atom(r_.head, LitKind::atom);
        for_each_atom(r_.body, atom);
        return error;
    }

    // A variable is a record of one type in all its places, or a number in all.
    std::optional<std::string> check_records()
    {
        if (p_.records.empty() && p_.adts.empty()) {
            // Without a type of records there may still be records.
            bool some = false;
            const auto look = [&](const ExprPtr& e) { some = some || is_pack(*e); };
            for (const auto& a: r_.head.args) {
                for_each_expr(a, look);
            }
            for_each_expr(r_.body, look);
            // And facts: their type is told by no program.
            const auto of = [&](Atom& a, LitKind) {
                some = some || std::ranges::any_of(p_.rels[size_t(a.rel_id)].attrs, [](const Attr& x) { return !x.record.empty(); });
            };
            of(r_.head, LitKind::atom);
            for_each_atom(r_.body, of);
            if (!some) {
                return std::nullopt;
            }
        }
        std::vector<std::optional<std::string>> is(size_t(r_.vars));      // "": a number
        std::optional<std::string> error;
        bool more = true;
        const auto type_of = [](const Attr& a) -> std::optional<std::string> {
            return a.kind != Kind::number ? std::nullopt : std::optional(a.record);
        };
        const auto called = [](const std::string& t) { return t.empty() ? std::string("a number") : std::format("of the type '{}'", t); };
        const auto tell = [&](const Expr& var, const std::string& type) {
            auto& was = is[size_t(var.var)];
            if (!was) {
                was = type;
                more = true;
            }
            else if (*was != type && !error) {
                error = err(var.loc, std::format("variable {} is {} here and {} elsewhere", var.name, called(type), called(*was)));
            }
        };
        const auto known = [&](const Expr& e) -> std::optional<std::string> {
            if (e.op == ExprOp::var) {
                return is[size_t(e.var)];
            }
            if (e.op != ExprOp::functor || e.name != "@rf" || e.args[0]->op != ExprOp::var || e.args[1]->op != ExprOp::constant) {
                return std::nullopt;
            }
            const auto of = is[size_t(e.args[0]->var)];
            const auto* const fields = of ? p_.records.find(*of) : nullptr;
            const size_t i = size_t(std::strtoull(e.args[1]->text.c_str(), nullptr, 10));
            return fields && i < fields->second.size() ? type_of(fields->second[i]) : std::nullopt;
        };
        // What stands where this type is wanted; `where`: the attribute's name, or the field's.
        const std::function<void(const Expr&, const std::string&, const std::string&)> stands = [&](const Expr& e, const std::string& type, const std::string& where) {
            if (error) {
                return;
            }
            if (e.op == ExprOp::var) {
                return tell(e, type);
            }
            if (is_pack(e)) {
                // By the branch, if the type has some.
                const auto fields = p_.records.find(e.text.empty() ? type : e.text);
                for (size_t i = 0; fields != p_.records.end() && i < e.args.size() && i < fields->second.size(); i++) {
                    const Attr& f = fields->second[i];
                    if (const auto t = f.kind == Kind::number ? type_of(f) : std::nullopt) {
                        stands(*e.args[i], *t, f.name);
                    }
                }
                return;
            }
            if (type.empty() || p_.is_enum(type)) {
                return;
            }
            const std::string at = where.empty() ? std::format("a value of the type '{}'", type) : std::format("'{}' is of the type '{}'", where, type);
            if (e.op == ExprOp::constant && e.text != "0") {                       // 0 is nil
                error = err(e.loc, std::format("{} is a number, where {}{}", e.text, at, where.empty() ? " is asked for" : ""));
            }
            else if ((e.op == ExprOp::functor && e.name != "@rf" && e.name != "@outside") || e.op == ExprOp::aggregate) {
                error = err(e.loc, std::format("what '{}' gives is a number, where {}{}", e.name, at, where.empty() ? " is asked for" : ""));
            }
        };
        const auto atom = [&](Atom& a, LitKind) {
            for (size_t i = 0; !error && i < a.args.size(); i++) {
                const Attr& at = p_.rels[size_t(a.rel_id)].attrs[i];
                if (const auto type = at.kind == Kind::number ? type_of(at) : std::nullopt) {
                    stands(*a.args[i], *type, at.name);
                }
            }
        };
        const auto equal = [&](const ExprPtr& e) {
            if (e->op != ExprOp::functor || e->name != "=" || e->args.size() != 2) {
                return;
            }
            for (size_t i = 0; !error && i < 2; i++) {
                const Expr &x = *e->args[i], &y = *e->args[1 - i];
                if (const auto type = known(y)) {
                    Attr as;
                    as.name = y.op == ExprOp::var ? y.name : "it";
                    as.kind = Kind::number;
                    as.record = *type;
                    error = place(e->args[i], as);
                    stands(x, *type, "");
                }
            }
        };
        while (more && !error) {
            more = false;
            atom(r_.head, LitKind::atom);
            for_each_atom(r_.body, atom);
            for_each_expr(r_.body, equal);
        }
        // A record's number says nothing: there is nothing to add to it, and no order.
        const auto counted = [&](const ExprPtr& e) {
            const bool functor = e->op == ExprOp::functor && e->name != "=" && e->name != "!=" && e->name != "ord" && !e->name.starts_with("@");
            if (error || (!functor && e->op != ExprOp::aggregate)) {
                return;
            }
            for (const auto& a: e->args) {
                const auto type = is_pack(*a) ? std::optional(a->text) : known(*a);
                if (type && (is_pack(*a) || !type->empty()) && !p_.is_enum(*type)) {
                    error = err(a->loc, std::format("{} is a record, and '{}' is not of records", a->op == ExprOp::var ? "variable " + a->name : "it", e->text.empty() ? e->name : e->text));
                    return;
                }
            }
        };
        for (const auto& a: r_.head.args) {
            for_each_expr(a, counted);
        }
        for_each_expr(r_.body, counted);
        records_ = std::move(is);
        return error;
    }

    // ---- groundedness

    static void vars_of(const ExprPtr& e, std::set<int>& out)
    {
        for_each_expr(e, [&](const ExprPtr& x) {
            if (x->op == ExprOp::var) {
                out.insert(x->var);
            }
        });
    }

    // The variables an aggregate reads from outside: all of its, but its locals.
    static std::set<int> outer_vars(const ExprPtr& agg)
    {
        std::set<int> all;
        for (const auto& a: agg->args) {
            vars_of(a, all);
        }
        for_each_expr(agg->body, [&](const ExprPtr& x) {
            if (x->op == ExprOp::var) {
                all.insert(x->var);
            }
        });
        for (int l: agg->locals) {
            all.erase(l);
        }
        return all;
    }

    // The variables an expression needs bound: an aggregate's outer ones.
    static std::set<int> needed(const ExprPtr& e)
    {
        std::set<int> r;
        std::function<void(const ExprPtr&)> walk = [&](const ExprPtr& x) {
            if (!x) {
                return;
            }
            if (x->op == ExprOp::var) {
                r.insert(x->var);
            }
            else if (x->op == ExprOp::aggregate) {
                for (int v: outer_vars(x)) {
                    r.insert(v);
                }
            }
            else {
                for (const auto& a: x->args) {
                    walk(a);
                }
            }
        };
        walk(e);
        return r;
    }

    // Locals of every aggregate: its variables used nowhere else in the body
    // (Soufflé's scoping: in `Y = min Z + Y : {...}` the inner Y is the
    // aggregate's own; the head and the literal holding the aggregate do not
    // count). A local of min or max that the head uses is a witness: the
    // aggregate binds it from a tuple that gives the extremum.
    void find_locals()
    {
        std::vector<const Expr*> chain;
        visit_body(r_.body, chain);
    }

    void visit_body(std::vector<Literal>& body, std::vector<const Expr*>& chain)
    {
        for (auto& l: body) {
            if (l.kind == LitKind::constraint) {
                visit(l.cond, &l, chain);
            }
            else {
                for (const auto& a: l.atom.args) {
                    visit(a, &l, chain);
                }
            }
        }
    }

    void visit(const ExprPtr& e, const Literal* containing, std::vector<const Expr*>& chain)
    {
        if (!e) {
            return;
        }
        if (e->op != ExprOp::aggregate) {
            for (const auto& a: e->args) {
                visit(a, containing, chain);
            }
            return;
        }
        chain.push_back(e.get());
        for (const auto& a: e->args) {
            visit(a, containing, chain);
        }
        visit_body(e->body, chain);
        chain.pop_back();

        std::set<int> mine;
        for (const auto& a: e->args) {
            vars_of(a, mine);
        }
        for_each_expr(e->body, [&](const ExprPtr& x) {
            if (x->op == ExprOp::var) {
                mine.insert(x->var);
            }
        });
        std::set<int> head;
        for (const auto& a: r_.head.args) {
            vars_of(a, head);
        }
        e->locals.clear();
        e->witnesses.clear();
        for (int v: mine) {
            if (outside_count(e.get(), containing, v, chain) == 0) {
                e->locals.push_back(v);
                if ((e->name == "min" || e->name == "max" || e->name == "pick") && head.contains(v)) {
                    e->witnesses.push_back(v);
                }
            }
        }
    }

    // Occurrences of v in the body outside the aggregate `agg` and the literal
    // that holds it; into the aggregates that enclose `agg`, not into others.
    int outside_count(const Expr* agg, const Literal* containing, int v, const std::vector<const Expr*>& chain) const
    {
        int n = 0;
        std::function<void(const std::vector<Literal>&)> body;
        std::function<void(const ExprPtr&)> walk = [&](const ExprPtr& x) {
            if (!x || x.get() == agg) {
                return;
            }
            if (x->op == ExprOp::aggregate) {
                if (std::find(chain.begin(), chain.end(), x.get()) == chain.end()) {
                    return;
                }
                for (const auto& a: x->args) {
                    walk(a);
                }
                body(x->body);
                return;
            }
            if (x->op == ExprOp::var && x->var == v) {
                n++;
            }
            for (const auto& a: x->args) {
                walk(a);
            }
        };
        body = [&](const std::vector<Literal>& lits) {
            for (const auto& l: lits) {
                if (&l == containing) {
                    continue;
                }
                if (l.kind == LitKind::constraint) {
                    walk(l.cond);
                }
                else {
                    for (const auto& a: l.atom.args) {
                        walk(a);
                    }
                }
            }
        };
        body(r_.body);
        return n;
    }

    // The variables a scope's body grounds, given those bound from outside.
    static std::set<int> grounds(const std::vector<Literal>& body, std::set<int> g)
    {
        for (const auto& l: body) {
            if (l.kind == LitKind::atom) {
                for (const auto& a: l.atom.args) {
                    if (a->op == ExprOp::var) {
                        g.insert(a->var);
                    }
                }
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& l: body) {
                if (l.kind != LitKind::constraint || l.cond->name != "=") {
                    continue;
                }
                for (int side = 0; side < 2; side++) {
                    const auto& v = l.cond->args[size_t(side)];
                    const auto& other = l.cond->args[size_t(1 - side)];
                    // `_ = min x : {...}`: only the witnesses are bound. So it is if the value is known already.
                    if ((v->op == ExprOp::unnamed || (v->op == ExprOp::var && g.contains(v->var))) && other->op == ExprOp::aggregate) {
                        auto need = needed(other);
                        if (std::includes(g.begin(), g.end(), need.begin(), need.end())) {
                            for (int w: other->witnesses) {
                                changed = g.insert(w).second || changed;
                            }
                        }
                    }
                    if (v->op == ExprOp::var && !g.contains(v->var)) {
                        auto need = needed(other);
                        if (std::includes(g.begin(), g.end(), need.begin(), need.end())) {
                            g.insert(v->var);
                            if (other->op == ExprOp::aggregate) {
                                g.insert(other->witnesses.begin(), other->witnesses.end());
                            }
                            changed = true;
                        }
                    }
                }
            }
        }
        return g;
    }

    // Why `v` has no value, if some `v = e` would give it one.
    std::string waits(int v, const std::vector<Literal>& body, const std::set<int>& g) const
    {
        std::set<int> seen;
        std::string out;
        while (seen.insert(v).second) {
            int next = -1;
            bool of_aggregate = false;
            for (const auto& l: body) {
                if (l.kind != LitKind::constraint || l.cond->name != "=" || next >= 0) {
                    continue;
                }
                for (int side = 0; side < 2 && next < 0; side++) {
                    const auto& is = l.cond->args[size_t(side)];
                    const auto& other = l.cond->args[size_t(1 - side)];
                    if (is->op != ExprOp::var || is->var != v) {
                        continue;
                    }
                    for (const int w: needed(other)) {
                        if (!g.contains(w)) {
                            next = w;
                            of_aggregate = other->op == ExprOp::aggregate;
                            break;
                        }
                    }
                }
            }
            if (next < 0) {
                break;
            }
            if (seen.contains(next)) {
                return out.empty() ? ": it waits for itself" : out + ", in a circle";
            }
            out = std::format(": it waits for {}{}", r_.var_names[size_t(next)],
                              of_aggregate ? ", which is read outside the aggregate too and bound nowhere" : "");
            v = next;
        }
        return out;
    }

    // What the head takes from the row of a least or a greatest is of one of them.
    std::optional<std::string> one_witness(const std::vector<Literal>& body) const
    {
        std::set<int> taken;
        std::optional<std::string> error;
        for (const auto& l: body) {
            if (l.kind != LitKind::constraint) {
                continue;
            }
            walk_top_aggregates(l.cond, [&](const ExprPtr& e) {
                for (const int w: e->witnesses) {
                    if (!taken.insert(w).second && !error) {
                        error = err(e->loc, std::format("variable {} in the head is of two aggregates", r_.var_names[size_t(w)]));
                    }
                }
            });
        }
        return error;
    }

    std::optional<std::string> check_scope(const std::vector<Literal>& body, const std::set<int>& outer,
                                           const std::vector<ExprPtr>& results, Loc where)
    {
        const std::set<int> g = grounds(body, outer);
        auto check = [&](const ExprPtr& e, const char* what) -> std::optional<std::string> {
            for (int v: needed(e)) {
                if (!g.contains(v)) {
                    return err(e->loc.line ? e->loc : where,
                               std::format("variable {} {} is not grounded{}", r_.var_names[size_t(v)], what, waits(v, body, g)));
                }
            }
            return std::nullopt;
        };
        if (auto x = one_witness(body)) {
            return x;
        }
        for (const auto& e: results) {
            if (auto x = check(e, &results == &head_ ? "in the head" : "that the aggregate is of")) {
                return x;
            }
            bool unnamed = false;
            for_each_expr(e, [&](const ExprPtr& x) { unnamed = unnamed || x->op == ExprOp::unnamed; });
            if (unnamed && &results == &head_) {
                return err(e->loc.line ? e->loc : where, "an unnamed variable '_' in the head");
            }
        }
        // '_' stands for an atom's argument, or for the value of `_ = aggregate`
        // (its witnesses): in an expression it was taken for 0 or "" (M-R13).
        // (An aggregate's body is its own scope, checked below.)
        auto no_unnamed = [&](const ExprPtr& e) -> std::optional<std::string> {
            bool unnamed = false;
            std::function<void(const ExprPtr&)> walk = [&](const ExprPtr& x) {
                if (!x || unnamed) {
                    return;
                }
                unnamed = x->op == ExprOp::unnamed;
                for (const auto& a: x->args) {
                    walk(a);
                }
            };
            walk(e);
            if (unnamed) {
                return err(e->loc.line ? e->loc : where, "an unnamed variable '_' in an expression");
            }
            return std::nullopt;
        };
        for (const auto& l: body) {
            if (l.kind == LitKind::constraint) {
                if (auto x = check(l.cond, "in a constraint")) {
                    return x;
                }
                const auto& c = l.cond;
                const bool witness_form = c->name == "=" && c->args.size() == 2 &&
                    ((c->args[0]->op == ExprOp::unnamed && c->args[1]->op == ExprOp::aggregate) ||
                     (c->args[1]->op == ExprOp::unnamed && c->args[0]->op == ExprOp::aggregate));
                if (!witness_form) {
                    for (const auto& side: c->args) {
                        if (auto x = no_unnamed(side)) {
                            return x;
                        }
                    }
                }
            }
            else {
                for (const auto& a: l.atom.args) {
                    if (a->op == ExprOp::var || a->op == ExprOp::unnamed) {
                        continue;
                    }
                    if (auto x = no_unnamed(a)) {
                        return x;
                    }
                    if (auto x = check(a, "in an argument")) {
                        return x;
                    }
                }
                if (l.kind == LitKind::negation) {
                    for (const auto& a: l.atom.args) {
                        if (auto x = check(a, "under a negation")) {
                            return x;
                        }
                    }
                }
            }
            // Aggregates inside: their bodies with what is grounded here.
            std::optional<std::string> inner;
            auto visit = [&](const ExprPtr& e) {
                if (inner || e->op != ExprOp::aggregate) {
                    return;
                }
                // Its own variables are bound in it or nowhere: `x = max x : r(y)` binds another x than it asks for.
                std::set<int> from_outside = g;
                for (const int v: e->locals) {
                    from_outside.erase(v);
                }
                inner = check_scope(e->body, from_outside, e->args, e->loc);
                if (!inner && e->name == "pick") {
                    inner = check_drawn(*e);
                }
                if (inner || e->witnesses.empty()) {
                    return;
                }
                // What the head takes from the row of the least or the greatest is in that row, not deeper.
                const std::set<int> there = grounds(e->body, from_outside);
                for (const int v: e->witnesses) {
                    if (!there.contains(v)) {
                        inner = err(e->loc, std::format("variable {} in the head is not grounded by the aggregate that has it", r_.var_names[size_t(v)]));
                        return;
                    }
                }
            };
            if (l.kind == LitKind::constraint) {
                walk_top_aggregates(l.cond, visit);
            }
            else {
                for (const auto& a: l.atom.args) {
                    walk_top_aggregates(a, visit);
                }
            }
            if (inner) {
                return inner;
            }
        }
        return std::nullopt;
    }

    // Aggregates not nested in another aggregate.
    static void walk_top_aggregates(const ExprPtr& e, const std::function<void(const ExprPtr&)>& f)
    {
        if (!e) {
            return;
        }
        if (e->op == ExprOp::aggregate) {
            f(e);
            return;
        }
        for (const auto& a: e->args) {
            walk_top_aggregates(a, f);
        }
    }

    // What a pick gives is told of the row by what it says, and that a record's number does not.
    std::optional<std::string> check_drawn(const Expr& e) const
    {
        if (e.witnesses.empty()) {
            return err(e.loc, "a pick gives a row by the variables of its body that the head has, and that are nowhere else in the rule's body: there are none");
        }
        for (const int v: e.witnesses) {
            if (const auto i = size_t(v); i < records_.size() && records_[i] && !records_[i]->empty() && !p_.is_enum(*records_[i])) {
                return err(e.loc, std::format("variable {} is of the type '{}': what is drawn is told by what it says, and a record is a number in a table. Give its fields",
                                              r_.var_names[i], *records_[i]));
            }
        }
        return std::nullopt;
    }

    std::optional<std::string> check_grounded()
    {
        find_locals();
        head_ = r_.head.args;
        return check_scope(r_.body, {}, head_, r_.loc);
    }

    const Program& p_;
    Rule& r_;
    const std::string& file_;
    std::vector<std::optional<Kind>> kinds_;
    std::unordered_map<const Expr*, Kind> done_;    // in this pass, those that say their kind whatever is expected
    std::vector<ExprPtr> head_;
    std::vector<std::optional<std::string>> records_;       // by variable: its type of records, "" a number, if check_records looked
    bool changed_{};
    bool strict_{}, defaults_{};
    std::optional<std::string> error_;
};

// ---- strata

struct Edge {
    int to;
    bool negative;   // a negation or an aggregate
    int rule;
};

}

RelDecl dates_of(const RelDecl& state)
{
    RelDecl d;
    d.name = std::string(DATED) + state.name;
    d.attrs = state.attrs;
    d.attrs.push_back({"since", Kind::number, "number", ""});
    d.attrs.push_back({"by", Kind::symbol, "symbol", ""});
    d.loc = state.loc;
    return d;
}

bool same_declaration(const RelDecl& a, const RelDecl& b)
{
    const auto same = [](const Attr& x, const Attr& y) { return x.name == y.name && x.kind == y.kind && x.record == y.record && x.domain == y.domain; };
    return a.name == b.name && std::ranges::equal(a.attrs, b.attrs, same) && a.is == b.is && a.input == b.input && a.demand == b.demand && a.open == b.open && a.said == b.said &&
           a.dated == b.dated && a.key == b.key && a.circular == b.circular && a.best == b.best && a.hidden == b.hidden;
}

std::vector<RelDecl> relations_with(std::string_view name)
{
    static const std::array<std::vector<RelDecl>, 4> GROUPS = [] {
        const Attr of{"of", Kind::number, "fact", std::string(Program::FACT)}, fact{"fact", Kind::number, "fact", std::string(Program::FACT)},
            on{"rests_on", Kind::number, "fact", std::string(Program::FACT)};
        const auto event = [](const char* is, std::vector<Attr> attrs) {
            RelDecl d;
            d.name = is;
            d.attrs = std::move(attrs);
            d.is = RelKind::event;
            return d;
        };
        const Attr id{"id", Kind::number, "fact", std::string(Program::FACT)}, what{"what", Kind::number, "fact", std::string(Program::FACT)};
        // The texts that the program has beside its own: a state, and dated (docs/deem-program-design.md).
        RelDecl texts = event("sys_program", {{"name", Kind::symbol, "symbol", ""}, {"text", Kind::symbol, "symbol", ""}});
        texts.is = RelKind::state;
        texts.dated = true;
        const RelDecl dates = dates_of(texts);
        RelDecl budgets = event("sys_budget", {{"relation", Kind::symbol, "symbol", ""}, {"levels", Kind::number, "number", ""}});
        budgets.is = RelKind::state;
        budgets.dated = true;
        const RelDecl dates_of_budgets = dates_of(budgets);
        return std::array{std::vector<RelDecl>{event("sys_trace", {of, {"work", Kind::number, "number", ""}}),
                                    event("sys_step", {of, fact, {"rule", Kind::number, "number", ""}, on}),
                                    event("sys_end", {of, fact, {"kind", Kind::symbol, "symbol", ""}, {"place", Kind::symbol, "symbol", ""}})},
                          std::vector<RelDecl>{event("sys_suppose", {id, what, {"work", Kind::number, "number", ""}}), event("sys_supposing", {id}),
                                               event("sys_would", {id, what}), event("sys_supposed", {id, {"how", Kind::symbol, "symbol", ""}})},
                          std::vector<RelDecl>{texts, dates, event("sys_refused", {what, {"why", Kind::symbol, "symbol", ""}}),
                                               event("sys_noted", {what, {"note", Kind::symbol, "symbol", ""}})},
                          std::vector<RelDecl>{budgets, dates_of_budgets}};
    }();
    for (const auto& group: GROUPS) {
        if (std::ranges::contains(group, name, &RelDecl::name)) {
            return group;
        }
    }
    return {};
}

std::vector<std::string> near_names(const Program& program, std::string_view name)
{
    // Letters put in, left out, changed or swapped with the next: up to a third of them.
    size_t best = std::max<size_t>(1, name.size() / 3);
    std::vector<std::string> out;
    if (name.size() > 200) {
        return out;                              // the time is by both lengths
    }
    const auto letters = [](std::string_view s) {
        uint64_t m = 0;
        for (const char c: s) {
            m |= uint64_t(1) << (uint8_t(c) % 64);
        }
        return m;
    };
    const uint64_t in_name = letters(name);
    std::vector<size_t> two, one, now;
    for (const auto& r: program.rels) {
        const std::string& to = r.name;
        // A change of a letter is two in the sets of letters at most.
        if (std::max(to.size(), name.size()) - std::min(to.size(), name.size()) > best || size_t(std::popcount(in_name ^ letters(to))) > 2 * best || to == name) {
            continue;
        }
        two.clear();
        one.assign(to.size() + 1, 0);
        std::iota(one.begin(), one.end(), size_t{0});
        for (size_t i = 1; i <= name.size(); i++) {
            now.resize(to.size() + 1);
            now[0] = i;
            for (size_t j = 1; j <= to.size(); j++) {
                now[j] = std::min({one[j] + 1, now[j - 1] + 1, one[j - 1] + (name[i - 1] != to[j - 1])});
                if (i > 1 && j > 1 && name[i - 1] == to[j - 2] && name[i - 2] == to[j - 1]) {
                    now[j] = std::min(now[j], two[j - 2] + 1);
                }
            }
            two.swap(one);
            one.swap(now);
        }
        const size_t d = one[to.size()];
        if (d > best || d >= std::max(name.size(), to.size())) {
            continue;
        }
        if (d < best) {
            out.clear();
            best = d;
        }
        if (out.size() < 3) {
            out.push_back(to);
        }
    }
    return out;
}

bool is_functor(std::string_view name) noexcept
{
    return functors().contains(name);
}

Expected<void> check_rule(const Program& program, Rule& rule, const std::string& file)
{
    if (auto e = RuleChecker(program, rule, file).run()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}", *e);
    }
    return {};
}

namespace {

// What only a machine has (docs/datalog-events-design.md): a run has no steps.
std::optional<std::string> needs_steps(const Program& program)
{
    const auto at = [&](Loc l, const std::string& what) {
        return std::format("{}:{}:{}: {}: it needs steps, and this is a run", program.file_of(l), l.line, l.column, what);
    };
    for (const auto& r: program.rels) {
        if (r.is != RelKind::plain) {
            return at(r.loc, std::format("'{}' is {}", r.name, r.is == RelKind::event ? "an event" : r.is == RelKind::state ? "a state"
                                                               : r.is == RelKind::timer ? "a timer" : "an action"));
        }
        if (!r.key.empty()) {
            return at(r.loc, std::format("'{}' has a key", r.name));
        }
        if (r.circular) {
            return at(r.loc, std::format("'{}' is circular", r.name));
        }
        if (r.best) {
            return at(r.loc, std::format("'{}' keeps the {}", r.name, r.best < 0 ? "least" : "greatest"));
        }
    }
    for (const auto& r: program.rules) {
        if (!r.label.empty()) {
            return at(r.loc, std::format("the label '{}'", r.label));
        }
        if (r.head.change) {
            const bool says = r.head.change == 'm' || r.head.change == 'n';
            return at(r.loc, std::format("the rule {} `{}{}(...)`", says ? "says" : "wishes", sign_text(r.head.change), r.head.rel));
        }
        for (const auto& l: r.body) {
            if (l.kind != LitKind::constraint && l.atom.change) {
                const bool side = l.atom.change == 'm' || l.atom.change == 'g';
                return at(l.atom.loc, std::format("`{}{}(...)` asks what {}", sign_text(l.atom.change), l.atom.rel, side ? "is possible" : "changed"));
            }
        }
    }
    std::optional<std::string> fact;
    for (const auto& r: program.rels) {
        for (const auto& a: r.attrs) {
            if (a.record == Program::FACT) {
                return at(r.loc, std::format("'{}' has facts as values", r.name));
            }
        }
    }
    for (const auto& r: program.rules) {
        const auto look = [&](const ExprPtr& e) {
            if (!fact && e->op == ExprOp::functor && e->name == "@pack" && Program::is_fact_type(e->text)) {
                fact = at(e->loc, std::format("`{}(..)`", e->text));
            }
        };
        for_each_expr(r.body, look);                // in a head it is of a column that has facts
        if (fact) {
            return fact;
        }
    }
    for (const auto& b: program.budgets) {
        return at(b.loc, std::format("a budget for '{}'", b.rel));
    }
    return program.phases.size() < 2 ? std::nullopt : std::optional(at(program.phased, std::format("the phase '{}'", program.phases.back())));
}

}

Expected<Analysed> analyse(Program program)
{
    if (auto e = needs_steps(program)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}", *e);
    }
    for (auto& rel: program.rels) {
        for (auto& a: rel.attrs) {
            if (a.kind == Kind::boolean) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: attribute {} has no type", program.file_of(rel.loc),
                                  rel.loc.line, rel.loc.column, a.name);
            }
        }
    }
    for (auto& rule: program.rules) {
        if (auto e = RuleChecker(program, rule, program.file_of(rule.loc)).run()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}", *e);
        }
    }

    // The dependency graph: a rule's head on its body's relations.
    const int n = int(program.rels.size());
    const size_t nz = program.rels.size();
    std::vector<std::vector<Edge>> edges(nz);
    for (int ri = 0; ri < int(program.rules.size()); ri++) {
        auto& rule = program.rules[size_t(ri)];
        const int h = rule.head.rel_id;
        for (auto& l: rule.body) {
            if (l.kind == LitKind::constraint) {
                for_each_atom_in(l.cond, [&](Atom& a, LitKind) { edges[size_t(h)].push_back(Edge{a.rel_id, true, ri}); });
                continue;
            }
            edges[size_t(h)].push_back(Edge{l.atom.rel_id, l.kind == LitKind::negation, ri});
            for (const auto& e: l.atom.args) {
                for_each_atom_in(e, [&](Atom& a, LitKind) { edges[size_t(h)].push_back(Edge{a.rel_id, true, ri}); });
            }
        }
    }

    // Tarjan: components come out sinks first, the order of evaluation.
    std::vector<int> index(nz, -1), low(nz), comp(nz, -1);
    std::vector<bool> on(nz);
    std::vector<int> stack;
    std::vector<std::vector<int>> comps;
    int counter = 0;
    // Not by calls: relations may follow one another for as long as there are any.
    std::vector<std::pair<int, size_t>> path;       // and the next of its edges
    const auto enter = [&](int v) {
        index[size_t(v)] = low[size_t(v)] = counter++;
        stack.push_back(v);
        on[size_t(v)] = true;
        path.emplace_back(v, 0);
    };
    const auto connect = [&](int from) {
        enter(from);
        while (!path.empty()) {
            const int v = path.back().first;
            if (path.back().second < edges[size_t(v)].size()) {
                const int to = edges[size_t(v)][path.back().second++].to;
                if (index[size_t(to)] < 0) {
                    enter(to);
                }
                else if (on[size_t(to)]) {
                    low[size_t(v)] = std::min(low[size_t(v)], index[size_t(to)]);
                }
                continue;
            }
            path.pop_back();
            if (!path.empty()) {
                int& above = low[size_t(path.back().first)];
                above = std::min(above, low[size_t(v)]);
            }
            if (low[size_t(v)] == index[size_t(v)]) {
                std::vector<int> c;
                int w;
                do {
                    w = stack.back();
                    stack.pop_back();
                    on[size_t(w)] = false;
                    comp[size_t(w)] = int(comps.size());
                    c.push_back(w);
                } while (w != v);
                std::sort(c.begin(), c.end());
                comps.push_back(std::move(c));
            }
        }
    };
    for (int v = 0; v < n; v++) {
        if (index[size_t(v)] < 0) {
            connect(v);
        }
    }

    Analysed a;
    a.stratum_of = comp;
    for (const auto& c: comps) {
        Stratum s;
        s.rels = c;
        a.strata.push_back(std::move(s));
    }
    for (int v = 0; v < n; v++) {
        for (const auto& e: edges[size_t(v)]) {
            if (comp[size_t(e.to)] != comp[size_t(v)]) {
                continue;
            }
            auto& s = a.strata[size_t(comp[size_t(v)])];
            s.recursive = true;
            if (e.negative) {
                std::string names;
                for (int r: s.rels) {
                    names += (names.empty() ? "" : ", ") + program.rels[size_t(r)].name;
                }
                const auto& rule = program.rules[size_t(e.rule)];
                return make_error(ErrorCode::INVALID_ARGUMENT,
                                  "{}:{}:{}: '{}' depends on '{}' through a negation or an aggregate in a recursion "
                                  "(over {})", program.file_of(rule.loc), rule.loc.line, rule.loc.column,
                                  program.rels[size_t(v)].name, program.rels[size_t(e.to)].name, names);
            }
        }
    }
    for (int ri = 0; ri < int(program.rules.size()); ri++) {
        a.strata[size_t(comp[size_t(program.rules[size_t(ri)].head.rel_id)])].rules.push_back(ri);
    }
    a.program = std::move(program);
    return a;
}

}
