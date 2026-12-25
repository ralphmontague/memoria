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


// The binder's scalars and relations (docs/sql-l4-design.md, "P4 and P5: the way", S3):
// what lib/analyze binds a query to, by the functions S1 and S2 gave them.
//
//   SExpr, RExpr    handles: a scalar, a relation (null: none)
//   SNode, RNode    what they point to
//   SAgg, SWin, SSrf, SUnit    an aggregate, a window function, a set-returning function, a
//                   FROM's unit over them
//   compile(x)      the row engine's: BExprP of a scalar, PlanP of a relation. What
//                   evaluates, or outlives the binder, is compiled. A scalar compiled is not
//                   changed after.
//   node_id(x)      a node's identity, while its binder lives
//
// Two representations, chosen at build time: the row engine's own nodes (compile is the
// identity), or L4's in the binder's document (MEMORIA_SQL_BIND_L4; compile lowers, and
// plans the unplanned joins). S4 leaves the second alone.

#pragma once

#include "row_planner.hpp"

#include <concepts>

namespace memoria::sql {

inline const void* node_id(const BExprP& e) noexcept { return e.get(); }
inline const void* node_id(const PlanP& p) noexcept { return p.get(); }

}   // namespace memoria::sql

#ifdef MEMORIA_SQL_BIND_L4
#include "bound_l4.hpp"
#else

namespace memoria::sql {

using SNode = BExpr;
using SExpr = BExprP;
using RNode = Plan;
using RExpr = PlanP;

inline SExpr new_scalar(BK k, const SqlType& t)
{
    auto e = std::make_shared<BExpr>();
    e->set_kind(k);
    e->set_type(t);
    return e;
}

inline Expected<BExprP> compile(SExpr e) { return e; }
inline Expected<PlanP> compile(RExpr p) { return p; }
inline Expected<std::vector<BExprP>> compile(std::vector<SExpr> es) { return es; }

// The binder's document, and its use while a function of the binder runs: none here.
struct BindScope {
    ~BindScope() {}
};
struct BindDocH {
    BindScope scope(StoreAccess&) noexcept { return {}; }
    // The node (node_id) each compiled expression was made of.
    struct Origins {
        const void* operator()(const BExpr* e) const noexcept { return e; }
    };
    Origins origins() const noexcept { return {}; }
};
inline BindScope scope_of(const SExpr&) noexcept { return {}; }

}   // namespace memoria::sql

#endif

namespace memoria::sql {

template <class E> concept ScalarHandle = std::same_as<E, SExpr> || std::same_as<E, BExprP>;

// Its first `n` arguments replaced by `f` of them (the scalar one's own: a clone).
template <class F> void map_args(BExprP& e, size_t n, F f)
{
    for (size_t i = 0; i < n; i++) e->set_arg(i, f(e->get_args()[i]));
}
// A scalar of `like`'s representation.
inline BExprP new_scalar_like(const BExprP&, BK k, const SqlType& t)
{
    auto e = std::make_shared<BExpr>();
    e->set_kind(k);
    e->set_type(t);
    return e;
}
#ifdef MEMORIA_SQL_BIND_L4
template <class F> void map_args(SExpr& e, size_t n, F f)
{
    if (!n) return;
    std::vector<SExpr> args = e.get_args();
    for (size_t i = 0; i < n; i++) args[i] = f(args[i]);
    e.set_args(args);
}
inline SExpr new_scalar_like(const SExpr& e, BK k, const SqlType& t)
{
    const BindScope in = scope_of(e);
    return new_scalar(k, t);
}
#endif

// A LATERAL unit of a block (its relation joined per row of what its frame reads).
inline bool lateral_unit(const RExpr& p) { return p && p->get_kind() == PK::lateral && !p->get_in(); }

using SAgg = AggSpecT<SExpr>;
using SWinBound = WinBoundT<SExpr>;
using SWin = WinSpecT<SExpr>;
using SSrf = SrfCallT<SExpr>;
using SUnit = UnitT<RExpr>;

}   // namespace memoria::sql
